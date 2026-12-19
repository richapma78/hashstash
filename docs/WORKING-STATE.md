# Working state as rows: requirements and design

Agreed with the project owner on 2026-12-18. This file is the contract for the
change; `DESIGN.md` describes the result once it is built.

## Why

Several agents work in one store at once. Three things made them wait or redo work
although they held locks on different code:

1. **One root for the whole working state.** The uncommitted state was one namespace
   object, replaced as a whole by every save. A save based on an older root was
   refused ("working store changed"), whatever it touched, or, on paths without the
   check, silently put its older copy over another agent's change.
2. **A copy of the whole project per save.** Each save stored a new namespace object
   (0.6 MB in boneyard, 2.7 MB in MultiLaserAblation) and each lifecycle step kept
   one: 1.33 GB of a 1.5 GB store.
3. **Slow work under a lock.** The index was rebuilt inside the save's write
   transaction, one editor path asked the hub for a lock inside it, and the hub ran
   every tool call and upload under one lock per project.

SQLite itself was not the bottleneck (WAL mode: readers never wait, a writer waits
only for another write, measured at 34 ms median) and stays: one SQLite file per
project, no extra server process, no per-file databases.

## Words

* **Block**: a row of a file. There are three kinds.
  * A **definition**: a named piece of the file, as the file's language splits it.
    It is not always a function: a class, a struct, a namespace, a method, a Godot
    scene node or a resource section are definitions too, and a definition can hold
    other definitions (a class its methods). The rows do not know what a kind
    means; they store a name, a kind and what is inside. A language whose blocks
    are elements or objects (HTML, JavaScript object literals) needs only a
    splitter that names them: nothing in the storage is about functions.
  * A **text**: what stands between definitions. Imports, includes, comments, blank
    lines, the opening and closing lines of a class.
  * A **fragment**: a piece of a very large definition, stored apart.
* **Layout**: where each block stands: in which container (the file, or a
  definition) and at which position there. It is kept apart from what the block
  holds.

## Requirements

### R1. Region locks are the only thing agents wait on
* A save changes only the rows of what it changed. Two agents that change different
  definitions never refuse or overwrite each other: not in different files, not in
  the same file, not in the same class.
* A save is refused only when a row it changes no longer holds what the writer
  started from (its lock ran out and someone else changed that same definition, text
  or file). The refusal names the target and says to lock it again.
* Two agents adding a block at the same place both succeed. Their order is whatever
  the store decided, the same for every reader. Neither can depend on the other.
* Editing a block and arranging it (adding next to it, moving it) are separate
  rows and do not collide.
* A text between definitions is a block like any other: a row of its own with a
  place of its own. Two agents adding text at the same place both succeed, in an
  order the store decides, exactly as for definitions. Adding next to a text never
  rewrites that text.
* The order agents get by adding at one place is nobody's choice. Any agent can
  put it right afterwards by moving blocks (R9); that needs no lock on the blocks,
  only the short lock on the file's layout.

### R2. Storage
* The working state is rows in the project's one SQLite file:
  * `wblock`: content. One row per block. A definition is keyed by its lineage id
    and holds its text when nothing is placed inside it; a text holds its text
    and has an id made for the row; a fragment names its fragment object.
  * `wplace`: layout. One row per block: its container (a file, or the definition
    it is inside) and an order key. Nothing else: no content is in this table.
  * `wfile`: one row per file: kind, language, and for a blob its hash.
  * `wtest`, `wattach`, `wignore`: test links, notes and git-ignore rules, one row
    per link, definition and pattern.
* Order inside a container is `ORDER BY okey, block`. Order keys are strings; a new
  key can always be made between two others, so inserting writes no other row.
* The text between two blocks is a block between them, with its own order key, so
  inserting next to it leaves it and both neighbours untouched. Texts that follow
  each other read as one text; how a text is divided into rows never shows in a
  file's tree or hash.
* A definition with something placed inside it (a class) has no text of its own:
  its opening line, the lines between its members and its closing line are text
  rows placed inside it, so two agents can change the header and a member, or add
  two members, without meeting in one row.
* Versions (file, namespace and commit objects, named by hash) are built from the
  rows: a touched file's tree when it is saved, a namespace when something needs one
  (verify, commit, render, push). No save stores a copy of the whole project.
* The file, definition and namespace objects, commits, the sync protocol and
  publishing to git are unchanged. A store in the new format talks to any hub.

### R3. History
* A lifecycle step records what it changed (rows of before/after values), not a copy
  of the project. Any recorded state can be rebuilt by undoing steps, so `hs
  rollback @id`, `hs history` and `hs diff --from @id` keep working.
* Who wrote an uncommitted change (what a commit takes, section 7a of DESIGN.md) is
  recorded per target when it is written, not worked out from old states.

### R4. Migration
* `hs migrate` (and `hshub migrate`) converts a store to the new format. It keeps
  the current state and nothing of before: the project goes in as new blocks with
  a first commit (the owner, 2026-12-18). Branches, the working state (uncommitted
  changes too), locks, work items, requests, configuration and the verification
  results of the kept states stay. The commits of before, the reviews of them, the
  push list, the lifecycle history and rollback points are not carried over, and
  every object only they led to is removed from the store.
* First commits. Each commit a ref names (a branch head, the hub's head as a clone
  last saw it, the head last published) becomes one commit with the same state and
  no parents. It is made from the old commit alone (its state, its time, its id),
  so a hub and every clone of it make the same first commit, each on its own
  machine, and are in step afterwards without exchanging anything.
  * A clone that was level with the hub is level.
  * A clone with commits it never pushed keeps them as one commit on top of the
    hub's first commit, and pushes as before.
  * A clone that was behind made its first commit from an older state than the
    hub's. Its branch holds nothing of its own (it is where the hub's was at the
    last sync), so `hs pull` moves it to the hub's head. This holds for any pull:
    a branch that is where the hub's was at the last sync follows the hub's.
  * A clone that had diverged from the hub before is still diverged.
* Publishing to git is not by commit: each publish is a git commit of the rendered
  tree on top of the last one. The first publish after converting adds one commit
  to the git history that names the new first commit; the files do not change.
* Migration is explicit. This build refuses to open an older store and names the
  command; it never converts one by being run. The store is copied to
  `.hs/store.format4-backup-<date>.db` first, and the migrated working state is
  rebuilt from its rows and compared with the original before the format is marked,
  and again after the history of before is removed. Everything happens in one
  transaction: a failure leaves the store as it was. The backup is the only place
  the old history remains; deleting it is the owner's decision.
* The new format is number 7. (An unpublished build once marked stores as 5 and 6;
  those numbers are not reused, and that build now refuses the store as newer.)

### R5. Nothing slow inside a write
* No hub call inside a local write transaction: a lock is asked for, and released,
  outside it.
* Parsing, analysis and working out what changed happen before the write lock. The
  transaction holds the row writes and the index update for the touched files, not
  for the project. (Measured on boneyard: 14 ms before the lock, 14 ms under it:
  3 ms of row writes and 11 ms of index update. It was 34 ms.)
* No save hashes or stores the whole project.

### R6. Hub
* A lock, unlock, refs or coordination call never waits behind an upload, a long
  tool call or another agent's edit: uploads store objects without the project's
  state lock, and tool calls run on connections of their own.
* Releasing several locks is one hub call, not one per lock.
* Agents may work on a hub project directly over MCP, with no local store, and get
  the same row-level independence. When a push moves the branch, the hub applies
  what the head moved by to its working rows; uncommitted work on anything else stays.
* The hub stays small: one copy of a project's working state serves all its
  connections, a very large one is not held at all, and what a project holds is let
  go two minutes after its last use.

### R7. Publishing
* A publish that has nothing to publish (the head is the one already published and
  every destination has it) stops before it renders or reads anything.
* Scheduled publishing is the hub's job: `[publish] nightly = "02:00"` in a
  project's config. No operating-system task per project. A run that was missed
  because the machine was off happens after the hub has been up for a while.
* A scheduled publish runs as a separate low-priority process (CPU, disk and memory
  priority), so the hub's own memory stays small and the machine stays responsive.
* No console window appears for anything the hub starts.

### R8. Proof
* Tests with several agents saving to one store at once: different definitions in
  one file, in one class, adding at the same place, a real conflict on one
  definition, and edit against move.
* Tests that read the rows: adding at one place writes no row that was there; two
  agents changing one text, the second refused; a move changes one placement row
  and no content row, with another agent's lock on the moved block, against its
  lock on the file or the class, out of a class and back, rolled back.
* Every existing test keeps passing.
* Every file of the existing stores is converted to rows and rebuilt byte for byte.

### R9. Layout moves
* `hs layout <file>` (MCP `hs_layout`) lists a file's rows in order, each with the
  name a move takes: a definition's name, or `text:<id>`.
* `hs move <block>... --before <block> | --after <block> | --up[=n] | --down[=n]`
  (MCP `hs_move`) moves blocks within their file. Several blocks end up next to
  each other in the order given. Up or down past the first or last row of a
  definition takes the block out of it, one level up; a row inside another
  definition is reached by naming it with before or after.
* A move writes placement rows and no content row. Trees, hashes, qualified names
  and the index of the file follow from the rows, as after any save.
* A move needs no lock on what it moves and takes none: a block can be moved while
  another agent edits it, and both hold. It is refused while another agent holds a
  definition the block leaves or enters (that agent has its whole text out), or
  when it would change the qualified name of a definition another agent holds (a
  method leaving its class).
* The layout of a file has a lock of its own, `layout:<file>` (added 2026-12-19 at
  the owner's request): only its holder moves rows in that file. It works like the
  locks on blocks (key, fixed time, queue, handing on) with a short time of its own
  (`[locks] layout_seconds`, 60), and its holder releases it when the order is
  right instead of letting it run out. A single move takes it for the call and
  releases it. It is per file, never the project. It and a lock on the whole file
  exclude each other. While another agent holds it a mover is queued and nothing
  moves.
* A move does not change bytes: a block moved to another depth keeps its
  indentation. It is a step in the history like any other and can be rolled back.

### Later (agreed, not in this change)
* Prolly-tree layout for namespaces, for faster push, pull and diff.
* Hub-to-hub: a machine's hub pushing the day's commits to an upstream hub, with
  lock requests forwarded to the upstream as they are made.
* Splitters for more languages. The published source splits Python, C/C++,
  GDScript and Godot scenes and resources. A template engine for HTML and
  JavaScript was started on an earlier line of work and never landed; see the note
  at the end of this file.

## Design

### The save
Every change to the working state is the difference between two states applied to
the rows: the state the writer read (the base) and the state it produced.

1. `Repo::work_ns()` builds a `Namespace` from the rows in one read snapshot and
   remembers it as that namespace's base.
2. The writer changes the namespace with the existing edit code (parse, split,
   rebuild the file's tree), all outside any transaction.
3. `Repo::set_work_ns()` works out what changed between base and result, per block:
   content, placement, added, removed, moved; per file; per test link, note and
   ignore rule. Then, in one write transaction:
   * each change is applied to its row, after checking that the row still holds the
     base's value (or already holds the new one);
   * each touched file's tree is rebuilt from its rows and stored, which also gives
     the qualified names and the index entries of that file;
   * the step and its row changes are recorded, and the writer is noted as the
     owner of each target it changed.
4. If nobody else saved in between, the rebuilt tree must be the tree the writer
   produced. That is checked on every such save; a difference aborts the save.

A namespace that did not come from `work_ns()` has no base (a pull, a rollback, the
hub following a push). Saving it replaces the working state: the base is what the
rows hold now.

### A definition's own text
A definition's parts are text, child definitions and fragments in order. In rows: a
definition with nothing inside it is one row holding its text; one with children
holds none, and each stretch of text between its children is a text row placed in
it. `norm` and `lines` describe a definition's own text; they are stored with a
hash of the text they were computed for and recomputed only when the rows give a
different text (two agents adding methods to one class).

### Texts in a save
A namespace has no ids for texts, and several text rows that follow each other
read as one text. So when a save is applied, inside its transaction:

1. The texts of the base are found among the rows of the container: each between
   the same neighbouring definitions it had in the base, as a run of text rows that
   reads the same. One that is not there any more was changed by someone else.
2. Between two definitions that both states have in the same order, the texts of
   the base are paired with the texts of the result: equal ones first, the rest in
   order. An unpaired text of the result is new (a new row); an unpaired one of the
   base is deleted; a pair with different text is that row changed.
3. A changed text whose row is no longer as it was refuses the save (someone else
   changed that same text), unless the rows already read as the result does.
4. Where the result added definitions and its text only grew at the front or the
   back, the old text row is left alone and the addition is a new row. So adding
   at one place, even through a whole-file import, never rewrites a row another
   agent may be adding next to.

New rows and moved blocks are then given order keys as a run: right after the row
before them that stays, as the rows have it now.

### Moving
`work_rows_move` works on the rows directly, not through two namespaces: it reads
the container's rows in its transaction, makes order keys for the moved blocks at
their new place and writes their `wplace` rows. Then the file's tree is rebuilt
from the rows, as in a save. A text can only be moved this way: it has no identity
outside the rows.

### Order keys
Lowercase strings compared bytewise. `between(a, b)` returns a key strictly between
two keys (either may be absent), never ending in the lowest digit, so there is
always room. A file's first keys are evenly spaced. A new block goes right after the
sibling that precedes it in the writer's result; with none, right before the one
that follows.

### Reading a version
`work_ns_hash()` is the hash the namespace would have as an object. The object is
kept in memory for the process (so the code that loads a namespace by hash keeps
working) and written to the store only by what records it: a commit. `wstate` counts
a branch's changes, so a process that has read the rows does not read them again
until someone saves.

### What was measured
* Every real store was copied and its copy converted: the rebuilt working state has
  the hash of the original, and every file rebuilds from its rows.
* boneyard's store went from 1,579 MB to 261 MB once the old whole-project copies
  were cleaned up.
* Four agents edited four functions of one file on a hub, 160 edits in 5 seconds
  with a fifth reading throughout: none refused, none lost.

## Note: templates for more languages (not built)

What a block is comes from the file's language, and the rows take whatever the
splitter names. Today there are four splitters, each written in C++. The owner
wants templates instead: a description per language of what becomes a block,
with HTML elements and JavaScript objects among them, and with the template
also carrying the project's guidance on good practice.

What was found (2026-12-18), by compiling the template engine left over from an
earlier line of work (tree-sitter queries in a JSON file per language; never
landed, not in the hub store) and running it on sample files:

* It splits. A 60-line HTML page gave 38 blocks, six deep: every element was a
  block, `span`, `b` and `br` included. That is too fine to lock or to read by.
  A `<script>` body became a JavaScript block holding functions, classes,
  methods and top-level declarations. An object literal was one block; only its
  shorthand methods became blocks inside it.
* None of the 38 blocks was a range of whole lines. Import and render work on
  bytes and would carry them. Editing does not: `build_text`, `clean_text`,
  `add_def` and `delete_def` in src/ops/edit.cpp work by line and by leading
  indentation, and the contract in src/lang/lang.h says ranges are whole lines.
* Repeated blocks with no name of their own (`li`, `li~2`) are named by
  position, so adding one renames those after it.
* Nested functions: the Python and C++ splitters leave a function inside a
  function as text of the outer one. Only classes and namespaces hold blocks.
* Size: `[size] warn_lines` (60) warns on import, on an edit and in verify;
  `max_lines` (0 = off) refuses an edit and fails verify. Lines counted are a
  definition's own non-blank lines, without what it holds. Nothing else is
  limited.

What is proposed, for the owner to accept or change:

1. A template says which elements open a block, and nothing else does. For
   HTML: the page's parts (`head`, `body`, `header`, `nav`, `main`, `section`,
   `article`, `aside`, `footer`, `form`, `table`, `template`, `dialog`, `svg`),
   `script` and `style`, and any element with an `id`. A block is named by its
   id when it has one (`section#prices`), so adding a sibling renames nothing.
   Everything else is text of the block around it.
2. An element is a block only when it starts and ends on lines of its own.
   Otherwise it stays text. This keeps the whole-line contract, so editing
   works as it does now and no second edit path is needed.
3. Blocks nest as methods do in a class: the opening and closing tag lines of
   a block that holds blocks are text rows, like a class header.
4. A `<script>` body is split by the JavaScript template: functions, classes,
   methods and top-level declarations. In an object literal, a property whose
   value is a function, a method or another object literal is a block inside
   it; plain values are text.
5. Nested functions stay text of the outer function in every language, as
   now. A function that has grown too long is what the size warning is for.
6. A template carries guidance as well: rules of the form "this pattern, this
   message, this suggested other way". They warn and never refuse, on import,
   on an edit and in verify, as the size warning does. A project can add,
   change or switch off rules in its config, and can set a rule to refuse.
   First rules for HTML: an inline handler attribute (`onclick="..."`) and
   code in a `<script>` in the middle of the markup, each with the suggestion
   to bind in one script section or file (`addEventListener`); an inline
   `style` attribute, with the suggestion of a class.
7. Size limits can be set per kind in a template (a method, an element, a
   script), with the project's `[size]` values as the default.

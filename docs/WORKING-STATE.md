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
* Editing a definition and arranging it (adding next to it, moving it) are separate
  rows and do not collide.

### R2. Storage
* The working state is rows in the project's one SQLite file:
  * `wblock`: content. One row per definition or fragment, keyed by its lineage id.
  * `wplace`: layout. One row per block: its container (a file, or the definition it
    is inside), an order key, and the text that stands before it there.
  * `wfile`: one row per file: kind, language, the text after its last block (for a
    file with no definitions, all of its text is that), and for a blob its hash.
  * `wtest`, `wattach`, `wignore`: test links, notes and git-ignore rules, one row
    per link, definition and pattern.
* Order inside a container is `ORDER BY okey, block`. Order keys are strings; a new
  key can always be made between two others, so inserting writes no other row.
* Module-level text belongs to the placement of the block that follows it, so
  inserting a block between two others leaves both untouched.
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
  the current state: objects, commits, branches, the working state, locks, work
  items, requests, reviews, verification records, configuration. It does not carry
  over lifecycle history or rollback points. The old working-state copies they
  referred to can then be removed with `hs cleanup`.
* Commits are kept: they are what a hub and GitHub publishing sync by, and they are
  not changed by this format.
* Migration is explicit. This build refuses to open an older store and names the
  command; it never converts one by being run. The store is copied to
  `.hs/store.format4-backup-<date>.db` first, and the migrated working state is
  rebuilt from its rows and compared with the original before the format is marked.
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
* Every existing test keeps passing.
* Every file of the existing stores is converted to rows and rebuilt byte for byte.

### Later (agreed, not in this change)
* Prolly-tree layout for namespaces, for faster push, pull and diff.
* Hub-to-hub: a machine's hub pushing the day's commits to an upstream hub, with
  lock requests forwarded to the upstream as they are made.

## Design

### The save
Every change to the working state is the difference between two states applied to
the rows: the state the writer read (the base) and the state it produced.

1. `Repo::work_ns()` builds a `Namespace` from the rows in one read snapshot and
   remembers it as that namespace's base.
2. The writer changes the namespace with the existing edit code (parse, split,
   rebuild the file's tree), all outside any transaction.
3. `Repo::set_work_ns()` works out what changed between base and result, per block:
   content, placement, text before it, added, removed, moved; per file; per test
   link, note and ignore rule. Then, in one write transaction:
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

### A block's own text
A definition's parts are text, child definitions and fragments in order. In rows:
each child's placement carries the text before it, and the block carries the text
after its last child (`tail`). A definition without children is one row whose tail
is its text. `norm` and `lines` describe a definition's own text; they are stored
with a hash of the text they were computed for and recomputed only when the rows
give a different text (two agents adding methods to one class).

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

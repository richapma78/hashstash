# How hashstash works

This is the manual for people. It explains what hashstash is, the parts it is made
of, how those parts fit together, and what happens at each step when code is
changed. Read it from the top the first time; later, use the list of sections on
the right.

Other documents go deeper into one thing each:

| Document | What it is |
|---|---|
| [Install and update](INSTALL.md) | Putting the programs on Windows, macOS and Linux; running a hub; taking a newer version |
| [Working with hashstash](WORKFLOW.md) | The day-to-day contract: hubs, editing, checkouts, publishing, diagnostics |
| [Requirements](REQUIREMENTS.md) | Recording what was asked as requirements, serving them to agents, and building only from them |
| [A store in the file manager](EXPLORER.md) | Opening a store in Explorer or Finder like a folder |
| [Design](DESIGN.md) | The technical design, in full |
| [Working state as rows](WORKING-STATE.md) | Why and how the uncommitted state is stored one row per block |

On a hub's website the commands and the tools agents call are listed on their own
pages: **Help → Commands** and **Help → MCP tools**. Both are produced from the
programs themselves, so they always match what is installed.

## 1. What hashstash is for

Hashstash is version control built for many AI agents working on one codebase at
the same time, with people watching over it.

Ordinary version control tracks files. Two people who change the same file each get
a copy, and their changes are merged afterwards; when both touched the same lines,
someone has to resolve a conflict. That works for a handful of people who talk to
each other. It works badly for twenty agents that all start at once, know nothing of
each other, and often need the same file.

Hashstash is arranged so that conflicts do not come about in the first place:

1. **Code is stored per block, not per file.** A block is a function, a method, a
   class, or a piece of text between them. A file is only a list saying which blocks
   it has and in what order.
2. **An agent locks the block it is about to change**, changes it, and gives the
   lock up. Two agents changing different functions of the same file never meet.
   Two agents wanting the same function take turns, and the second one is handed
   the first one's result to work from.
3. **There is one shared copy**, kept by a *hub*. Agents do not each keep a branch
   that drifts away from the others. What an agent sees is what is there now.
4. **Ordinary source files are generated** from the store whenever something needs
   them: a compiler, a test run, or a push to GitHub.

The words are borrowed from git where the idea is the same (commit, push, pull,
clone), so the commands feel familiar.

## 2. The parts

```
   agents and people                         one machine, always on
 ┌──────────────────────┐                 ┌─────────────────────────────────┐
 │  hs  (the client)    │   HTTP: sync,   │  hshub  (the hub)               │
 │  ├ command line      │   locks, MCP    │  ├ every project's shared store │
 │  ├ MCP server        │ ◄─────────────► │  ├ the lock service             │
 │  ├ review pages      │                 │  ├ MCP endpoint per project     │
 │  └ file-manager view │                 │  ├ website: source, review, help│
 │                      │                 │  ├ hands out the client programs│
 │  a project folder    │                 │  └ publishes to git             │
 │  └ .hs/store.db      │                 └───────────────┬─────────────────┘
 └──────────────────────┘                                 │ git push
   VS Code extension, Explorer / Finder                   ▼
   (both go through hs)                               GitHub (plain source files)
```

| Part | What it does |
|---|---|
| **`hs`** | The client program. It works on a project's local store, talks to a hub, serves the tools agents call (`hs mcp`), shows review pages (`hs ui`) and shows a store in the file manager (`hs browse`). |
| **`hshub`** | The hub program. One hub holds many projects. It is the shared copy, the referee for locks, the website, and the place clients get their programs and updates from. |
| **A store** | One SQLite file, `.hs/store.db`, in a project folder (on the hub: `<hub data>/<project>/.hs/store.db`). Everything about a project is in it: code, history, locks, test results, reviews. |
| **The VS Code extension** | Shows a store as a tree of files and blocks in the editor, and edits a block under a lock. It runs `hs` to do so. |
| **GitHub (or any git host)** | Receives plain, buildable source files that the hub generates. Hashstash is the only writer to that repository. |

Both programs are one C++ library with two thin front ends, so the command line,
the tools agents call and the hub all run the same code.

There are two ways to work, and they can be mixed:

* **With a local store.** A machine clones a project from the hub (`hs clone`),
  works on its own copy, and pushes verified commits back. Locks are still decided
  by the hub, so agents on different machines do not collide.
* **Straight on the hub.** An agent connects to the hub's MCP endpoint
  (`http://<hub>:7420/mcp/<project>`) and works on the hosted copy with no local
  store at all.

## 3. How code is stored

### Objects and hashes

Every version of everything is an **object**: a piece of content stored under the
hash of that content (BLAKE3, shown as letters and digits such as `#jicwykjavn`).
An object is never changed. Changing a function makes a new object with a new hash;
the old one is still there, which is what makes history and rollback possible, and
what lets a hub and a client compare notes by exchanging hashes.

| Object | Holds |
|---|---|
| Definition | One named block: its language, kind (function, method, class, ...), its text, and what is inside it if it is a container |
| Text | Source that is not a definition: imports, comments and blank lines between definitions |
| Fragment | A piece of a large definition stored on its own |
| File | The ordered list of blocks that make up one file |
| Namespace | A whole project at one moment: every file and every name |
| Commit | A namespace, the commits before it, who, when and why |

A file that is not source code (an image, a data file) is stored whole, and is
versioned and synced like everything else.

### How a file is split

A language adapter reads each source file and decides what its blocks are:

| Files | Becomes a definition | Stays as text between them |
|---|---|---|
| Python (`.py`) | functions, classes, methods, with their decorators and the comments above | imports, constants, top-level statements |
| C and C++ (`.c`, `.h`, `.cpp`, ...) | functions, classes and structs, namespaces, templates, test-framework cases | `#include`s, forward declarations, `using` |
| GDScript (`.gd`) | `func`s, inner classes, properties with code, enums | `extends`, signals, constants, plain variables |
| Godot scenes and resources | each section: a node, a resource, a connection | the file header |
| Anything else | (stored whole) | |

Putting the blocks of a file back together in order gives exactly the file that was
imported, byte for byte. That is checked for every file on import.

A file whose text is already what the store holds for it keeps its stored blocks when
it is imported again (also through the MCP import tools): re-importing an unchanged
tree changes nothing, even when the splitter has changed since the store was made. A
newer hashstash may split some code differently; its splits apply to a file once its
text changes. `hs import <path> --resplit` splits every file anew, unchanged ones too,
for a deliberate commit that takes a new splitter's blocks (the text stays the same).

### The working state is rows

What has been changed but not yet committed is the **working state**. It is kept as
rows in the store, one row per block:

* a row for each block's **content** (its text),
* a row for each block's **place** (which file or class it is in, and where),
* a row per file, per test link, and so on.

This is what lets many agents write at once. Saving a change to one function writes
that function's row and nothing else, so an agent saving `parse_header` and another
saving `send_reply` in the same file touch different rows and neither waits for the
other. Adding a new block writes a new content row and a new place row and touches
no neighbour: positions are keys between which another key can always be made.

Content and layout being separate has a second use. Several agents that add blocks
at the same spot all succeed, and the order between them is simply the order the
store gives. If someone wants a different order, moving a block writes only its
place (`hs layout <file>` lists a file's blocks; `hs move` moves them). A move needs
no lock on the block and changes no code. It is made under the file's **layout
lock** (below), so two agents never rearrange the same file at the same moment.

### The index

As code is stored, hashstash builds an index: every name, where it is, and for each
definition which others it calls. From that it answers questions quickly — find a
name, who calls this, what does this call, what would be affected if it changed —
on the command line (`hs find`, `hs graph`), for agents (`hs_find`, `hs_context`,
`hs_graph`) and on the website.

## 4. Changing code

### Locks

To change a block, an agent first takes its **lock**.

* A lock covers one block (a definition, a fragment, or a text between
  definitions), never a whole file. Only a file that is not split into blocks, such
  as a document, is locked whole.
* A lock lasts a **fixed time** from the moment it is taken — five minutes unless
  the project says otherwise — and is never renewed or extended. An agent is told
  the real end time and must write, verify, commit and push inside it. A crashed
  agent therefore cannot hold code for long.
* Taking a lock returns a **key** and the block's **current text**.
* A write presents the key and the text it was based on. It is refused unless the
  key is still the key of the writer's lock and the stored text is still the text it
  started from. So nobody ever writes an old version over a newer one.
* If the block is locked by someone else, the agent is put in a **queue** and told
  when to look again. When its turn comes it is given the lock and the text as the
  previous holder left it.
* With a hub, the hub decides every lock, and its setting for how long locks last is
  the one that counts.

#### When a waiting agent looks again

A waiting agent is not told to sit out the whole lock, because holders usually
finish early, and waiting agents are not all told the same moment, so they do not
all ask at once.

| Place in the queue | Told to look again |
|---|---|
| Next in line | After 30 seconds. If the lock is still held and the agent is still next, after 1 minute, then 2 minutes, and so on: twice as long each time, never past the end of the lock |
| Further back | When the lock in the way has run its time, plus a few seconds picked at random |

A lock handed to an agent waits for it until the moment it was told to look again
(and two minutes at least), so following the instruction never loses a turn. An
agent with a shell runs the `hs delay` command it is given, which returns early
and takes the lock the moment it is handed over.

#### The layout lock

The order of the blocks in a file has a lock of its own, one per file:
`layout:<file>`. It works like a block lock (a key, a fixed time, a queue, handing
on), with these differences:

* While an agent holds it, only that agent can move blocks in that file. Everyone
  can still edit the blocks themselves and add new ones, and other files are not
  affected.
* It lasts **30 seconds** unless the project says otherwise (`layout_seconds`).
* Its holder **releases it as soon as the order is right** (`hs unlock
  layout:<file>`, or `--done` on the last move) and does not leave it to run out.
  A commit releases one that was forgotten.
* A single `hs move` needs no preparation: the lock is taken for that one call and
  released. For several moves in a row, take it first with `hs lock layout:<file>`.
* An agent that has the whole file locked has its layout too, and the other way
  round: the two cannot be held by different agents at once.

The times are set in one place, `.hs/config.toml` (the hub's copy of the project
when there is a hub):

```toml
[locks]
minutes = 5          # a lock on a block or a file
layout_seconds = 30  # a lock on the order of a file's blocks
retry_seconds = 30   # the first look-again of the agent next in line
```

Instead of waiting, an agent can leave a **request** on a block someone else holds:
"while you are in there, I need this", with a test that shows what is needed. The
holder sees it before committing and makes the change.

### The cycle

Every change follows the same steps, whether a person types them or an agent calls
the matching tools:

| Step | Command | Tool | What happens |
|---|---|---|---|
| Take a requirement (where the project keeps them) | `hs req next` | `hs_requirement_claim` | A piece of work (build, tests or evaluate) with its work order, locked for you while you keep it open; it becomes what you are working on |
| Say what you are working on (otherwise) | `hs work start` | `hs_work` | Locks and requests show the feature or bug they belong to |
| Understand | `hs find`, `hs context` | `hs_find`, `hs_context` | Code, notes, tests, callers, history of a block |
| Lock | `hs edit <name>` | `hs_lock` | The key, the time it lasts, the current text |
| Write | `hs update` | `hs_edit_def` | Stores the new text under the lock, with a reason |
| Test | `hs tests link` | `hs_link_tests` | Every function needs test cases linked to it |
| Verify | `hs verify` | `hs_verify` | Generates the source tree, runs the linked tests, records the result |
| See the runs pushes left out | `hs tests pending` | `hs_tests_pending` | By environment: each test still owed a run where it is for, whose push left it out, and whether it failed there |
| Say where a test should pass | `hs tests env set` | `hs_tests_env` | The environments (operating systems, and what only some machines have) a test is for; elsewhere it is not performed, and the result says so |
| Record a test that cannot pass here yet | `hs tests known add` | `hs_tests_known` | The test with its reason; verification runs it and does not count its failure |
| Build | `hs build` | `hs_build` | Generates the source tree in `.hs/build/tree` and runs the `[build]` command there |
| Run | `hs run <name> [args]` | `hs_run` | Starts a program named in `[run]` in that tree, with your arguments |
| Commit | `hs commit -m` | `hs_commit` | Records the agent's own changes, with a description |
| Push | `hs push` | `hs_push` | Sends the verified commit to the hub; the locks pass on |

A person editing by hand uses a *scratch file*: `hs edit net.parse_header` locks
the function and writes it to a small file; you edit that file in any editor;
`hs update` reads it back and stores what changed.

### Editing what is not a definition

Two things are not definitions, and `hs edit` opens them too. Each is locked and
given to you as an **exact copy** in your scratch folder, which you change in place
with any editor; `hs update` stores it.

| What | How to open it |
|---|---|
| A text between definitions: includes, imports, comments, constants, module code, the first and last lines of a class | `hs edit text:<id>`, with the id `hs layout <file>` shows |
| The text at the top of a file, before its first definition | `hs edit top:<file>` |
| The text at the end of a file, after its last definition | `hs edit end:<file>` |
| A stored file that is not split into definitions: a document, a build file, JSON | `hs edit <file>` |
| A new file that is not code | `hs new <file>` |

`top:` and `end:` give you an empty copy when the file has no text there yet, so
an include can be added to a file that starts with a function, and module code to
one that ends with one.

The same rules hold as for a definition:

* The copy is stored only under the lock it was opened with, and only if the stored
  text is still the one it was copied from. If someone changed it meanwhile, the
  update is refused and says what to do: open it again (your version is kept beside
  the new copy as `<copy>.mine`), see what changed, work your change in, update.
* A lock on a text covers that text only. Other agents keep editing the functions
  around it. A lock on a definition covers the texts inside it, and a lock on a
  whole file covers everything in it.
* If another agent holds it, you are put in the queue and told when to look again.

A text holds no definitions, and changing it may not add, remove or move any. The
update checks this by splitting the file as it would become, and refuses with the
reason. Three cases come up:

* You wrote a new function into a text. Put it in an `@hs:new` section instead
  (`hs new <file>`), so it becomes a definition with its own lock, tests and history.
* You wrote a comment directly above a definition. In most languages that comment
  belongs to the definition: write it there (`hs edit <name>`), or leave a blank
  line after it.
* You wrote after the last line of a class or namespace, in the text that closes
  it. What follows belongs outside: open the next text in `hs layout`, or
  `end:<file>`.

Line endings follow the stored file: text you write with other line endings is
converted. A file that is not text, such as an image or a PDF, is not opened:
replace it whole with `hs import`.

To give up a copy, delete it. A copy you did not change is closed by the next
`hs update` and nothing is stored. `hs status` lists what is open, and
`hs unlock <name>` lets a lock go early, with the name `hs locks` shows.

### Requirements: what the code is built from

A project can keep what it was asked to do as **requirements**, and build from them.
When a person asks an agent for something, the agent records the prompt word for
word and breaks it into requirements. Each one is a piece of work one agent can
finish, and carries what that agent needs, since it may never have seen the
conversation:

* a **statement** of what must be true when it is met,
* **checks**: things that can be tested to tell that it is met,
* a **brief**: the work order (where the code is, what to change, what to leave
  alone, how to test it),
* a **difficulty** from 1 to 5 with the reason, so the work goes to an agent that
  can do it,
* the requirements it **depends** on.

A requirement is then handed out to agents that ask for work (`hs req next`,
`hs_requirement_claim`) as **three pieces**, each on its own:

| Piece | Who | What |
|---|---|---|
| Build | any agent | Writes the code and commits it |
| Tests | the builder, or any other agent | Writes test definitions that prove each check, and names them for the check |
| Evaluate | an agent that did **neither** | Runs those tests itself on the shared branch and judges every check |

When the evaluation passes, the requirement is **implemented**: the date, who built
it, who wrote its tests, who evaluated it and the commit are recorded. When it does
not, the evaluator sends it back with what it found, and the build or the tests are
handed out again. Nothing is implemented on the word of the agent that built it.

Whichever piece an agent is given, the requirement is locked for it **for as long as
the agent keeps it open**: the claim lasts 30 minutes and every lock, save, commit
and note under it renews it. An agent that stops (a crash, a full context, a
shutdown) loses the claim when the time runs out, and the next agent that asks is
given the same piece with everything the first one left: its **scratch pad** of
notes, its commits, the tests named so far and its uncommitted changes.

| Step | Command | Tool |
|---|---|---|
| Record a prompt and its requirements | `hs req record` | `hs_requirements_record` |
| See them | `hs req`, `hs req show <id>` | `hs_requirements`, `hs_requirement` |
| Ask for work (any piece, or `--work build,tests,evaluate`) | `hs req next`, `hs req claim <id>` | `hs_requirement_claim` |
| Keep notes for whoever continues | `hs req note` | `hs_requirement_note` |
| Name the tests of a check | `hs req tests <n> <test>...` | `hs_requirement_update` `tests` |
| Finish your piece | `hs req done` | `hs_requirement_update` `done` |
| Evaluate: run the tests, judge each check, pass it or send it back | `hs req run`, `hs req check <n>`, `hs req done`, `hs req reject` | `hs_requirement_update` `run`, `check`, `done`, `reject` |
| Hand off, or ask a person | `hs req release`, `hs req block` | `hs_requirement_update` `release`, `block` |

A project can insist on it. With `[requirements] require = "block"` in its settings
nothing is locked, saved or committed by an agent that holds no requirement, and
the hub refuses a push with a commit that belongs to none: **changes happen only
where there is a requirement for them**. `"warn"` only says so; `"off"` (the default)
records without insisting. All of it is described in [Requirements](REQUIREMENTS.md).

### What a commit takes

Many agents write to the same working state, so a commit must not sweep up
everybody's half-finished work. A commit takes **only what the committing agent
wrote** (or the blocks it names). Everything else stays uncommitted for its own
author. Verification runs on exactly that state.

### Tests and verification

Each function and method is expected to have test cases linked to it. `hs verify`:

1. checks the rules (tests linked, size limits) for everything not yet pushed,
2. generates the source files into a folder of its own,
3. builds if the language needs it, and runs the linked tests — also the tests of
   the functions that call what was changed,
4. records the result against that exact state.

**A push is only accepted for a verified commit.** The results travel with the push,
so the hub and every clone show the same numbers for every function.

How tests are run is set per project in `.hs/config.toml` under `[tests]`.

### Bringing in a project that already has tests

A project that comes to hashstash with its code and tests already written (from a
folder, or from GitHub) is all new to the hub: before its first push, `hs verify`
checks everything and runs **every** test. Three things then stand between the
import and the push, and they are handled differently:

| Why a test fails | What to do |
|---|---|
| The tests are run with the wrong program (the default is `python -m pytest`, whichever `python` that is) | Set the command in `.hs/config.toml`: `[tests] python = "/path/to/venv/bin/python -m pytest -q {tests}"` |
| A package is missing | Install it where the tests run |
| The test is for another operating system, or needs something only some machines have (private data, a device, a service) | Flag it with the **environments** it should pass in |
| The test should pass on this machine and does not, for a reason that is not your change and cannot be fixed here | Record it as a **known failure**, with the reason |

Tests run in a generated copy of the stored project (`.hs/verify/tree`), not in the
folder you work in. A file that was never stored (because it is private, or
ignored on import) is not there, so a test that reads it cannot pass in `hs verify`
on any machine.

### Tests and the environments they pass in

A test can carry the environments it should pass in. A change then has to pass
the tests that are for the machine it is verified on, and only those:

```
hs tests env set "pipeline/tests/test_jobs.py:*" --env windows --reason "uses Job Objects"
hs tests env set test_browser_path --env macos,windows
hs tests env set "pipeline/tests/test_reference_*.py:*" --env private-data
hs tests env set --failing "pipeline/tests/win/**" --env windows     those that failed in the last hs verify
hs tests env                              this machine's environments, the rules, what is not run here
hs tests env clear "pipeline/tests/test_jobs.py:*"                    must pass everywhere again
```

(Agents: the tool `hs_tests_env`.) An environment is an operating system
(`macos`, `windows`, `linux`), which hashstash knows for the machine it runs on,
or a name of your own for what only some machines have (`private-data`, `gpu`,
`lab-network`). A machine says which of those it has in its own
`.hs/config.toml`:

```
[tests]
environments = ["private-data"]
```

| A test flagged | Must pass on | Elsewhere |
|---|---|---|
| (no flag) | every machine | |
| `windows` | Windows | not performed |
| `macos,windows` | macOS and Windows | not performed on Linux |
| `private-data` | any machine that declares `private-data` | not performed |
| `windows,private-data` | Windows machines that declare `private-data` | not performed |

So: one of the operating systems it names (any, if it names none), and every
other name it carries.

**A test that is not performed is named.** `hs verify` lists each one with the
reason, and the last line counts them:

```
  not run  pipeline/tests/test_jobs.py:JobTests.test_kill_tree  (for windows; this machine is macos)
Verification passed (212 tests run, 31 not performed here: for other environments).
```

The same list is in the verification that travels with the push
(`other_environments`, with the machine's `environment`), so the hub's record of a
commit says which tests the machine that pushed it could not run. Each of those is
then **owed a run** where it is for (below).

**No flag excuses a test on a machine it is for.** A test flagged `macos` and
verified on a Mac runs and must pass; a test with no flag runs everywhere. The
operating system is what the machine is: it cannot be claimed in a setting.

The flags are one stored text file, `hs-test-environments.txt`: changed under a
lock, committed, pushed and pulled like code, so every clone and the hub read the
same flags and a commit that changes one shows it. Where several rules match a
test, the most specific is its flag: its own name before a glob, a longer glob
before a shorter. Changing the flags does not mean running everything again when
the run already made covers it; flagging a test *for* this machine does, because
there is no result for it yet.

### Runs still owed after a push

A push is verified on one machine. The tests it called for that are for another
environment were not performed there, so nobody has run them against that change.
The hub keeps each one as **owed**, until a machine it is for has run it:

```
hs tests pending
3 test run(s) still owed, by the environment the tests are for (this machine: macos):
  windows: 2 test(s)
    pending pipeline/tests/test_jobs.py:JobTests.test_kill_tree
            since 2026-12-20 14:02: left out by agent-a's push #k3f9q2 from macos
    FAILED  pipeline/tests/test_jobs.py:JobTests.test_orphans
            since 2026-12-20 14:02: left out by agent-a's push #k3f9q2 from macos
            failed on windows, 2026-12-20 16:40, run by agent-w: AssertionError: 2 processes left
  private-data,windows: 1 test(s)
    ...
```

(Agents: the tool `hs_tests_pending`. On the hub's website: the project's **Owed
runs** page.) Nothing has to be started by hand:

1. **The push records them.** `hs push` says how many tests it left out; the hub
   lists each with the push, who made it and from what machine.
2. **A machine they are for runs them.** `hs status` there says that runs are owed
   to it. Its next `hs verify`, once it has that push (`hs pull`), runs them along
   with whatever it is verifying, and says what they did.
3. **Passed:** the run is no longer owed. **Failed:** it stays on the list, marked
   failed with what it said and where, and the agent that pushed is told
   (`hs inbox`).

| An owed test, run on a machine it is for | What happens |
|---|---|
| Passes, and the machine has nothing unpushed | Settled at once |
| Passes, with unpushed changes of that agent's | Settled when those are pushed: the push carries the result |
| Fails, and the agent's own change does not reach the test | **Not counted** against that agent's verification; recorded as failed; the pusher is told |
| Fails, and the agent's own change reaches the test (it is linked to what was changed, or to something that calls it) | It is one of that change's own tests: the verification fails, as for any test |
| The test no longer exists | Taken off the list |

A test is owed once however many pushes left it out; the newest push is the one
shown. Only tests that were **not performed** are tracked: a test that ran and
passed on the machine that pushed is not also owed on the other systems it is
flagged for.

### Tests known to fail

A known failure is for a test that **should pass on this machine** and cannot
yet. A test for another system, or one that needs what this machine lacks, is
flagged with its environments instead (above): it is then not run here at all.

### Tests known to fail

```
hs verify                                             run everything; see what fails
hs tests known add --failing --reason "reads sensitive/sequences, which is kept out of the store"
hs tests known add "pipeline/tests/test_layout.py:*" --reason "expects the 2023 kit catalogue; being rewritten in REQ-12"
hs tests known                                        the rules, and how many tests each covers
hs commit -m "..."      hs push
```

(Agents: the tool `hs_tests_known`.) `add --failing` records every test that
failed in the verification just made; a file all of whose tests failed gets one
rule, `<file>:*`. With globs (`hs tests known add --failing "pipeline/tests/designer/**"
--reason "..."`) it records only the failing tests they match, so tests that fail
for different causes each get their own reason. `--on` says where the test is known to fail (`macos`, `windows`,
`linux`); without it, everywhere. Each rule needs a reason someone else can check.

| | A known failure | Any other test |
|---|---|---|
| Run by `hs verify` | yes | yes |
| Fails where its rule applies | reported as known, **not counted** | fails the verification |
| Passes where its rule applies | reported: take the rule off (`hs tests known remove --passing`) | passes |
| On a platform its rule does not name | must pass | must pass |

The rules are one stored text file, `hs-known-failures.txt`: changed under a lock,
committed, pushed and pulled like code. Every clone and the hub read the same
rules, and a commit that adds one shows it in its diff, with who added it, when
and why. `hs verify` says in its last line how many known failures it did not
count, and the report on the hub lists them.

Changing the rules does not mean running everything again: where the state was
verified and only the rules changed since, the results of that run are judged by
the new rules, and the answer says whether verification passes now.

`hs tests known remove --passing` takes off every rule whose tests passed in the
last verification here. A rule that applied everywhere stays for the other
platforms, where nobody looked.

It is not a way round the tests: a test that your change broke, a package that can
be installed and a wrong test command are fixed, not recorded.

### Size limits

Blocks that grow too large are hard to review and hard to lock fairly. A project
sets a line count above which hashstash warns (60 by default) and optionally one
above which it refuses. The warning comes back with every write.

### History, rollback and reviews

Nothing is overwritten, so every step can be looked at again: `hs log` for commits,
`hs history` for each step in between, `hs rollback` to return to one without losing
the latest. Each commit carries a review flag — not reviewed, reviewed by an AI, or
reviewed by a person — shown and set on the review pages.

## 5. The hub

The hub is the one program that is always running. Start one with
`hshub serve --root <data folder>`; [Install and update](INSTALL.md) explains how to
keep one running on each system.

### What it does

* **Holds the shared copy** of every project, and accepts pushes only when they are
  verified and build on the current head.
* **Decides locks**, queues and requests for everyone, whichever machine they are on.
* **Serves the tools** for agents at `/mcp/<project>`, so an agent can work with no
  local store.
* **Serves the website** at `/ui`.
* **Hands out the client programs** and says what version it has, so every machine
  takes its programs and its updates from the hub it works with (section 8).
* **Publishes to git**, on every push or once a night.

### The website

Open `http://<hub>:7420/ui` in a browser.

| Page | Address | What is there |
|---|---|---|
| Projects | `/ui` | Every project on the hub |
| A project | `/ui/p/<project>` | An overview, with shortcuts to everything below |
| Source | `/ui/p/<project>/source` | The files as a tree; each file folded by block, with an outline, locks, line links and a raw download |
| Search | `/ui/p/<project>/search?q=…` | Files, definitions and (ticked) lines of code that match |
| A definition | `/ui/p/<project>/def?name=…` | Its code, tests, callers, what it calls, and its history |
| Commits | `/ui/p/<project>/commits` | Each commit: what changed, function by function, with test results and its review flag |
| Work | `/ui/p/<project>/work` | Work in progress: who holds which locks, who is waiting, open requests |
| Tests | `/ui/p/<project>/tests` | Test results per function |
| Owed runs | `/ui/p/<project>/pending` | By environment: the tests pushes left out because they are for another environment, since when, whose push, and whether they failed where they were run |
| Requirements | `/ui/p/<project>/requirements` | What was asked: each requirement's state and next piece of work, holder, difficulty, checks passed, who built, tested and evaluated it, date and commit; one in full with its prompt, checks with their tests and verdicts, brief, changes and scratch pad |
| Access | `/ui/p/<project>/access` | Keys: who may change the project |
| Help | `/ui/help` | This manual and the other documents, the commands, the tools, the downloads, and a search over all of it |

In the source pages, type in the filter above the file tree to narrow it, press `/`
to jump to the search box, click a line number to get a link to that line, and use
**Expand all / Collapse all** to open or fold a file's blocks. The outline on the
right follows where you are in the file.

The same review pages are available without a hub for a local store: `hs ui`.

### Who may change a project

Agents are restarted with fresh contexts all the time, so an agent's name proves
nothing. On a hub, the right to change a project comes from **keys**, with a person
at the root:

1. A person is added on the hub machine (`hshub user add <name>`) and signs in to
   the website.
2. On a project's **Access** page that person creates an *orchestrator key*, valid
   for a chosen number of days, and gives it to the agent that hands out work.
3. The orchestrator issues a *worker key* per piece of work (`hs key issue`). An
   agent that presents a worker key acts as that piece of work: its locks, requests
   and messages belong to the work, so a replacement agent carries straight on.
4. Keys expire and can be revoked. A worker key can be limited to part of the code.

Reading stays open on the local network; changing needs a key once a project has
one. A hub answers only machines on its local network, and with `--host 127.0.0.1`
only its own machine.

### Publishing to git

The hub can render a branch into an ordinary git repository and push it, so GitHub
holds plain source files that build on their own. It is set in the hub's copy of
the project (`<hub data>/<project>/.hs/config.toml`, `[publish]`): the repository,
the branch, and whether to publish after every push (`on_push`) or once a day at a
set time (`nightly`). The hub does the schedule itself; no operating-system task is
needed. A publish runs as a separate process at low priority, and stops at once when
there is nothing new.

### Files kept in hashstash and out of git

Some text files belong with the project but not on GitHub: internal notes, plans,
requirements documents, local settings, scratch tools, test data. They are stored,
edited and versioned in hashstash like everything else, and pushed to and pulled
from the hub like everything else. A rule keeps them out of what is published:

```
hs gitignore add notes/ --reason "internal notes"          a folder and all in it
hs gitignore add "*.plan.md" --reason "working plans"      a pattern, at any depth
hs gitignore add config/local.toml --reason "local"        one file
hs gitignore                                                the rules
hs gitignore remove notes/
```

(Agents: the tool `hs_git_ignore`.) Then commit. The rule is part of the project:
it is committed, pushed and pulled like code, so every clone and the hub's publisher
apply the same rules, and the commit pages show when a rule changed.

| | A file under a rule | Any other file |
|---|---|---|
| Stored, with its history, in hashstash | yes | yes |
| Edited under a lock, committed, reviewed | yes | yes |
| Pushed to the hub, pulled by other clones | yes | yes |
| Written by `hs render` (a local build may need it) | yes | yes |
| Published to git (on push, nightly, `hs publish`) | **no** | yes |

Files are brought in with `hs import <path>`, written with `hs new <file>` and
`hs edit <file>` (see [Editing what is not a definition](#editing-what-is-not-a-definition)),
or written by an agent with `hs_write_blob`; they are changed under a lock on
`file:<path>`. A file that was
published before its rule existed is removed from the branch by the next publish,
but git history already pushed still has it: change any secret that got out.
A working copy's own `.gitignore` plays no part in what is published.

## 6. Agents and the MCP server

Agents use hashstash through **MCP** (Model Context Protocol): a list of tools,
each with a description, that an agent's program can call. Hashstash serves the same
tools in two places:

| Where | Address | Works on |
|---|---|---|
| The hub | `http://<hub>:7420/mcp/<project>` | The hosted copy, no local store needed |
| The client | `hs mcp` (run by the agent's program, in a project folder) | A local store, which pushes to the hub |

The tools describe themselves, so an agent needs no extra instructions; **Help →
MCP tools** on the website lists them all. The main ones follow the cycle in
section 4.

What an agent is told, without anyone writing a prompt for it:

* **When it connects**, the server's instructions: how code is stored and found, the
  lock, write, test, verify, commit, push cycle, how to wait for another agent, how
  requirements are recorded and handed out as three pieces of work (build, tests,
  evaluate), kept open and finished, and how to set up a local client.
* **With every tool**, its description and the meaning of each argument: what the
  tool does, when to call it, and what comes back.
* **With every answer**, what to do next: a claimed requirement comes with the steps
  to work the piece it was given (build, tests or evaluate), a refused write says why
  and how to go on, a lock says how long it lasts.
* **On request**, everything else: `hs_client_setup` (installing and using a local
  client against this hub), `hs_requirements` (what there is to do and whether
  changes need a requirement here), `hs_status`, `hs_inbox`.

An agent that is given only a hub's MCP address can therefore find out what the
project needs, take a piece of work, do it and hand it in.

### An agent that wants its own local copy

An agent that reaches a hub over MCP can ask how to set itself up on its own
machine: the tool **`hs_client_setup`** answers with

* the one command that installs the client from this hub, for its system,
* where the programs are put,
* the steps: clone the project, say who you are (`HS_AGENT`), lock, edit, verify,
  commit, push,
* the configuration to add `hs mcp` to its own tools.

After that the agent works on a local store that pushes back to the hub that
advertised it. The same answer is available to anything that can make a web
request: `GET /api/client-setup?project=<project>`.

## 7. Seeing and editing the code outside hashstash

There is no checked-out folder of source files, so three things make the code
visible where people and tools expect it:

* **Generated files.** `hs render --out <folder>` writes the real source tree, for a
  build or for a tool that needs files. Only files whose content changed are
  rewritten, so builds stay incremental. Edits to generated files are not picked
  up: change code through hashstash.
* **Building and running.** `hs build` generates the working state as files in
  `.hs/build/tree` and runs the `[build]` command of `.hs/config.toml` there,
  printing its output. `hs run <name> [args...]` starts a program named in `[run]`
  in that tree, as the last build left it; what follows the name goes to the
  program as it is, and its exit code is returned. `hs run` alone lists the
  programs. Keep build output outside the tree (`../out`), which is also where a
  program should write its results. One build runs at a time and waits for running
  programs to end; several programs can run at once.

  ```toml
  [build]
  command = "cmake -S . -B ../out && cmake --build ../out"
  [run]
  app = "../out/app"
  ```
* **The file manager.** `hs browse` shows a store in Explorer or Finder as a
  read-only folder, generated as you look, without writing anything to disk. See
  [A store in the file manager](EXPLORER.md).
* **VS Code.** The extension shows the store in the editor's side bar and lets you
  edit one block at a time under a lock:
  * *Hashstash Source* lists files; opening one shows it folded by block.
  * *Edit Stored Region* takes the lock and opens the block; saving writes it to
    the store. If someone else holds it you are queued, and *Hashstash Checkouts*
    shows who holds what and who is waiting.
  * *Compare Stored Region* shows what changed in one block.
  * *Show File Layout* lists a file's blocks in order; *Move Block Up / Down*
    rearranges them.
  * *Verify*, *Commit*, *Push* run the cycle; *Browse in File Manager*, *Open
    Help* and *Check for Updates* do what they say.
  * It also offers the local MCP server to AI assistants inside VS Code.

## 8. Versions and updates

Every program can say what it is:

| Ask | Answer |
|---|---|
| `hs version` | The client's version, build, system and store format (`--json` for a program to read) |
| `hshub version` | The same for the hub |
| `hs version --check` | Whether the hub this project pushes to hands out a newer client, and the command that installs it |
| `GET /api/version` on a hub | The hub's version and everything it hands out |
| `GET /api/update?program=hs&platform=…&version=…&build=…` | Whether something newer than that is on the hub |
| MCP tool `hs_version` | The version of whatever answered the call |
| MCP tool `hs_update_check` | Whether the hub has a newer client for the caller's system |

The pattern for an upgrade is always the same:

1. **Upgrade the hub**: replace its programs and put the builds for the other
   systems in its `clients` folder.
2. **Each client asks its hub** (`hs version --check`, or `hs_update_check`).
3. **The client is updated** by running the install command the hub gives: the same
   command that installed it. It replaces the programs and nothing else.

Nothing updates by itself. A check only reports, and an update happens when a
person or an agent runs the install command.

A version is two parts: the release (`0.2.1`) and a build stamp (the date and time
it was built), so two builds of the same release can be told apart.

The store has a **format number** of its own (7 at the time of writing). A program
refuses a store of a newer format than it knows, and tells you to convert an older
one (`hs migrate`; `hshub migrate` on a hub, with the hub stopped). Converting keeps
a copy of the old file.

## 9. Looking after a hub

| Task | How |
|---|---|
| Create a project | `hshub create <project> --root <data>` |
| List projects | `hshub list --root <data>` |
| Let a person sign in | `hshub user add <name> --root <data>` |
| See what clients it hands out | `hshub clients`, or **Help → Downloads** |
| Publish now | `hshub publish <project> --root <data>` |
| Back up | Stop the hub and copy the data folder; or copy one project with `hs browse --export <file>` in a clone |
| Remove stored things for good | `hs cleanup` / `hshub cleanup`: a plan first, then applied with a reason, on the record |

Each project keeps logs of what was done to it under its `.hs/logs` folder; the
[workflow guide](WORKFLOW.md#diagnostics) explains how to read them.

## 10. When something does not work

| What you see | What it means, and what to do |
|---|---|
| A write is refused: *locked by …* | Someone else holds the block. Wait the time you are told (`hs delay …`) and lock again |
| A write is refused: *the lock ran out* | Your five minutes passed. Lock again and merge your change into the text you are given |
| A write is refused: *the original changed* | The text is no longer what you started from. Lock again, read what changed, merge |
| A push is refused: *not verified* | Run `hs verify` and fix what fails, then push |
| A project brought in with its tests cannot pass `hs verify`, so it cannot be pushed | Point `[tests]` at the right test program, install what is missing, flag the tests that are for other systems or need what this machine lacks (`hs tests env`), and record what should pass here and cannot yet with its reason (`hs tests known`). See *Bringing in a project that already has tests* |
| `hs verify` says *not run … (for windows; this machine is macos)* | The test is flagged for another environment, so it was not performed here. Nothing to do on this machine; it is run where it is for (`hs tests env`) |
| `hs verify` fails with *No module named pytest*, or every test fails the same way | The test command runs the wrong program: set `[tests] python` in `.hs/config.toml` to the Python that has the project's packages |
| A push is refused: *not a fast-forward* | The hub moved on. `hs pull`, then push |
| *store format N, this program reads M* | The program is older than the store (update it: `hs version --check`) or the store is older (`hs migrate`) |
| `hs version --check`: *hub is older than this client* | The hub has not been upgraded yet; nothing to do on the client |
| A hub page asks you to sign in | The hub has people set up: sign in, or ask whoever runs it for an account |
| A machine cannot reach the hub | It answers the local network only; check the address (`hs discover` finds hubs) and the firewall |
| Explorer says the folder does not exist | See [A store in the file manager](EXPLORER.md#when-it-does-not-open) |

## 11. Words

| Word | Meaning |
|---|---|
| Block | A piece of a file stored on its own: a definition, a text between definitions, or a fragment |
| Definition | A named block: a function, method, class, struct, scene node, ... |
| Fragment | A part of a large definition, stored and locked on its own |
| Store | The SQLite file holding everything about one project (`.hs/store.db`) |
| Working state | What is in the store now, including what is not committed yet |
| Namespace | A whole project at one moment |
| Commit | A recorded namespace, with who, when and why |
| Lineage | The identity a definition keeps through renames and moves; locks are held on it |
| Lock (checkout) | The right to change one block for a fixed time |
| Key (of a lock) | Proof that a write comes from the current holder |
| Access key | Proof that an agent may change a project on a hub |
| Requirement | One thing the project was asked to do, with the checks that tell it is met; the code is built from these |
| Prompt | A request as a person gave it, recorded word for word with the requirements it was broken into |
| Brief | A requirement's work order for the agent that takes it |
| Claim | An agent's hold on a requirement, for one piece of its work; it lasts while the agent keeps it open |
| Build, tests, evaluate | The three pieces of work a requirement is handed out as: the code, the tests that prove its checks, and the judgement of an agent that did neither |
| Evaluator | The agent that runs a requirement's tests and judges its checks; not the one that built it or wrote its tests |
| Scratch pad | The notes kept with a requirement by everyone who worked on it |
| Landed | A commit, or the requirement implemented by it, that is on the shared branch |
| Hub | The always-on program holding the shared copy, the locks and the website |
| Render | Generate ordinary source files from the store |
| Verify | Check the rules and run the linked tests on a state, and record the result |
| Publish | Render a branch into a git repository and push it |
| MCP | The protocol through which agents call hashstash's tools |

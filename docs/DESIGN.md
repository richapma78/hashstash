# hashstash design

**hashstash is a version control system for AI/SI agentic coding.** It versions code
at the level of functions, methods, classes and structs instead of files, keeps that
code in a content-addressed database,
and speaks a git-like vocabulary: `commit`, `push`, `pull`, `branch`, `merge`.
Normal source files are *generated* from the database whenever they're needed: to
build, to run, or to push to GitHub.

It is language-agnostic. Python comes first, then C and C++.

For a visual overview open [`docs/index.html`](index.html). For step-by-step use by
hand (build, edit, test, hub, publish, agents), open [`docs/guide.html`](guide.html).
This file is the technical design. For how the whole system works, written for people, read [MANUAL.md](MANUAL.md); to install it, [INSTALL.md](INSTALL.md). The current operational contract, including local verification, server checkouts, VS Code, diagnostics and dual-repository publication, is in [WORKFLOW.md](WORKFLOW.md).

## 1. Programs

| Program  | Side   | Role |
|----------|--------|------|
| `hs`     | client | The command line. Works on a project's local store (`.hs/`), syncs with a hub, and runs a local MCP server (`hs mcp`) over stdio. |
| `hshub`  | server | The shared global store: GitHub for hashstash, run on your own machine or in the cloud. Hosts many projects; serves the sync protocol, the lock service and an MCP endpoint over HTTP. |

Both are thin shells over one C++ library, `libhashstash`, so the CLI, the local MCP
server and the hub all run the same code.

## 2. Working model: the store is the source

Code lives in the database. There is no checked-out working tree of source files.

1. `hs edit net.http.parse_header` locks the definition and writes it to a scratch
   file (`.hs/scratch/<agent>/<lang file>`), or an agent locks it with the MCP tool
   `hs_lock` and calls `hs_edit_def` with the lock's key, the original text and the
   new source text.
2. `hs update` parses the scratch file, stores each changed definition under its
   new hash, and repoints its name. Nothing is ever overwritten: old hashes remain
   in history.
   What is not a definition is opened by `hs edit` as an exact copy instead of a
   section: a text between definitions (`text:<id>`, `top:<file>`, `end:<file>`)
   and a stored file that is not split (`<file>`). See "Texts and whole files from
   the command line" in section 6.
3. `hs commit -m "..."` records the last commit plus what the committing agent wrote
   (section 7a): in a store with one agent, the new namespace state.
4. `hs render` generates source files into an output folder for compilers, test
   runners, or `git`.

Compilers need files on disk. A single file can be piped in (`gcc -x c -`), but
`#include`, Python `import` and build systems all expect a real folder tree. So
`render` is the bridge, and it is incremental: only files whose content changed are
rewritten, so make, ninja and CMake rebuild the minimum. For looking rather than
building, `hs browse` shows the store in the file manager as a live, read-only
folder generated on demand (section 8a).

## 3. Data model

Every version is an immutable **object** stored by hash. The hash is BLAKE3-256 over a
canonical byte encoding, shown in base32 (`#k3v9q2mz…`, usually shortened to 10
characters). The uncommitted working state is not an object: it is rows, one per
definition (see "The working state is rows" below).

| Object | Holds |
|--------|-------|
| **Def** | One definition: language, kind (`function`, `method`, `class`, `struct`, `enum`, `typedef`, `macro`), its source text, its normalized hash, and its child crumbtrail if it is a container (a class holds its methods). |
| **Glue** | Source text that isn't a definition: imports, `#include`s, top-level statements, blank lines and comments between definitions. |
| **Fragment** | A piece of a large definition stored on its own, placed back into its parent at a crumb. |
| **Crumbtrail** | The ordered placement list for a file (or for a container's body): a sequence of Def, Glue and Fragment references. |
| **Namespace** | The tree of a project: qualified names to Def hashes, file paths to crumbtrails, plus each definition's lineage ID. |
| **Commit** | A namespace hash, parent commit hashes, author, time and message. |

### The working state is rows

Many agents write to one store at once. If the uncommitted state were one object,
every save would replace it as a whole, and two agents changing different functions
would either refuse or overwrite each other. So a branch's working state is rows in
the store's SQLite file, and a save writes only the rows of what it changed
(`src/ops/workrows.h`; the requirements are in [WORKING-STATE.md](WORKING-STATE.md)):

| Table | One row per | Holds |
|-------|-------------|-------|
| `wblock` | block: a definition (keyed by lineage id), a text between definitions, or a fragment | its content: language, kind, name; its text (a definition's when nothing is placed inside it) |
| `wplace` | block | its place and nothing else: the container (a file, or the definition it is in) and an order key |
| `wfile` | file | kind, language; a blob's hash |
| `wtest`, `wattach`, `wignore` | test link, definition with notes, ignore rule | as in a namespace |
| `wowner` | uncommitted target | the agent that last wrote it (section 7a) |
| `wstep`, `wchange` | lifecycle step; value it changed | history (section 5c) |

* **A block is what the language makes it.** A definition is a named piece of a
  file as its language adapter splits it: a function, but also a class, a struct, a
  scene node or a resource section. The rows store its name, its kind and what is
  inside it, and know nothing else about it.
* **Text between definitions is a block too.** Imports, comments, blank lines and
  the opening and closing lines of a class are text rows, each with a place of its
  own. Two agents adding text at one place both succeed, like two adding functions.
* **Content and layout are separate.** Editing a block writes its `wblock` row.
  Adding one writes a new block and a new placement and touches no neighbour: order
  keys are strings between which another can always be made. Moving one writes its
  placement and no content (`hs move`, `hs_move`; `hs layout` lists a file's rows),
  needs no lock on the block, and is how an agent puts right an order that several
  agents adding at one place left behind. So agents changing, adding and arranging
  different blocks of one file, or of one class, write different rows.
* **A save is a difference.** `Repo::work_ns()` builds a `Namespace` from the rows and
  remembers the state it was read as. The edit code works on namespaces and trees as
  everywhere else. `Repo::set_work_ns()` works out what differs between the state read
  and the state made, and applies that row by row in one transaction, each row checked
  to still hold what was read. A row someone else changed meanwhile refuses the save
  (`WriteRefused`, reason `original_changed`, naming the definition); under the locks
  that happens only to a writer whose lock ran out. A namespace that did not come from
  `work_ns()` (a pull, a rollback) replaces the state.
* **Versions come from the rows.** Each touched file's tree is rebuilt from its rows
  in the same transaction and stored, which gives the file's hash, the qualified names
  in it and its index entries. When nobody else saved in between, the rebuilt tree must
  be the one the writer made; that is checked on every such save. A namespace object
  is written only by what records one (a commit); `work_ns_hash()` hashes the state
  and keeps the object in memory for the process.
* **Order** inside a container is `ORDER BY okey, block`. Two agents adding at the same
  place both succeed; the order between them is the store's, the same for every reader.

Measured on a store of 939 files and 3,427 definitions: a save prepares for 14 ms
outside the write lock and holds it for 14 ms (3 ms of row writes, 11 ms updating the
index for the touched file); before, it held the lock for 34 ms and stored 0.6 MB.
Four agents made 160 edits to one file on a hub in five seconds, none refused. A
process keeps the state it read until someone saves (`wstate` counts the saves), up
to 60,000 files and names; a larger project is read again each time rather than held
in every process.

### Languages and what becomes a definition

| Files | Adapter | Definitions | Stays glue (module code) |
|-------|---------|-------------|--------------------------|
| `.py`, `.pyi` | python | functions, classes, methods, nested classes (decorators and comments above belong to them) | imports, constants, top-level statements |
| `.c`, `.h`, `.cpp`, `.hpp`, ... | cpp | functions, records, namespaces (as containers), templates, out-of-class `A::f` as methods, bodies written with a macro (test frameworks) as functions named after it: `TEST(Suite,Name)`, `TEST_CASE(adds_up)` (`.`, `:`, `~`, spaces and quotes become `_`; later string arguments, Catch2's tags, are left out) | `#include`s, forward declarations, `using` |
| `.gd` | gdscript | `func`s (functions at the top, methods in an inner `class`), inner classes, `_init`, properties with `set`/`get` code, enums (comments and `@annotations` above belong to them) | `extends`, `class_name`, signals, constants, plain `var`s, the file's `@tool` |
| `.tscn`, `.tres`, `.escn`, `project.godot` | godot | each section: `node` (named by its path from the scene root, as `get_node()` takes it: `Player`, `Sprite2D`, `Hurtbox/Shape`), `ext_resource` (`ext_<id>`), `sub_resource` (its id), `resource`, `connection` (`<from>/<signal>-<method>`), and the `[sections]` of `project.godot` | the `[gd_scene]` / `[gd_resource]` header, blank lines |

Everything else is stored whole as a blob (images, audio, `.import` and `.uid` files),
still versioned and synced. Godot's editor caches (`.godot/`, Godot 3's `.import/`)
are skipped on import. In scenes, `ExtResource("id")`, `SubResource("id")` and a
connection's method are recorded as calls, so the graph shows which nodes use which
resources and which script function handles a signal. The Godot adapter was checked
against Godot's demo projects: 1,133 scripts, scenes and resources, every one
rendered back byte for byte.

### Format evolution

Stored data has to keep working as hashstash changes:

* **Objects only grow.** A new field is optional, left out when empty, and ignored by
  readers that don't know it, so existing objects keep their hashes and older and
  newer versions can share a hub. (Example: `git_ignore` on namespaces.)
* **New languages and kinds are just new values** of `lang` and `kind`. Changing an
  adapter's rules later doesn't invalidate stored objects: they hold text, not parse
  trees, and files are re-split only when they are edited or imported again.
* **Stores are versioned.** Each store records its format (`kStoreVersion` in
  `src/core/store.h`). A store written by a newer hashstash is refused instead of
  misread. So is one in an older format: a store is never converted by being opened.
  `hs migrate` (in the project) or `hshub migrate --root <data>` (a hub's projects,
  with the hub stopped) converts it, after copying it to
  `.hs/store.format<N>-backup-<date>.db`. Format 7 made the working state rows;
  converting to it starts the project again from its current state as a first
  commit (docs/WORKING-STATE.md, R4): it keeps branches, the working state (rebuilt
  from the new rows and compared with the original before the format is recorded),
  locks, work items and requests, and does not carry over commits, reviews or lifecycle
  history. Formats 5 and 6 are not used: an unpublished build once marked stores with
  them.
* **If an object encoding ever has to change** in a way that changes hashes, the plan
  is an `hs upgrade` that rewrites every object into the new form, maps old hashes to
  new ones (commits, namespaces, files and definitions refer to each other by hash),
  keeps lineage ids, history, reviews and verification records attached, and keeps
  the old-to-new map so links to old hashes still resolve.

### Two hashes per definition

* The **content hash** covers the exact text, comments and formatting included. It
  is the object's identity.
* The **normalized hash** covers the token stream with whitespace and comments
  removed. When two versions share it, diffs say "formatting/comments only".

A renamed definition keeps its content hash, so rename detection is free.

### Lineage IDs

A definition's hash changes on every edit. Locks, history and "who changed this"
need an identity that doesn't, so every definition gets a **lineage ID** (a UUID) when it is
first stored. Edits and renames keep it.

### Labels and ordering

Every definition carries the labels **project → file → qualified name**. Its place
in the file is recorded by its file's crumbtrail. Rendering walks the crumbtrail in
order and writes each piece's exact text, so the generated file is byte-for-byte
the same every time.

**Round-trip guarantee:** importing a file and rendering it again gives identical
bytes. The test suite checks this against every fixture and against real projects.

### Crumbs and fragments

A definition over the size limit gets a warning and a suggestion to split it into
helper functions. That is the preferred fix. For a large function that can't be
refactored yet, it can be *fragmented*: a section is cut out, stored as a Fragment,
and replaced in the parent by a **crumb**, a one-line marker comment:

```python
    # @hs:crumb 7f3a2c9e  validate headers
```

Each fragment can be locked and edited on its own. When files are rendered, every
crumb is replaced by its fragment's text, so generated code never contains markers
(unless `render --keep-crumbs` is passed for debugging).

## 4. Index and graphs

Derived tables are maintained in each store and on the hub, keyed by content hash so
each definition is analyzed only once, ever.

* **Name index:** qualified name, short name, kind, file and language, with SQLite
  FTS5 full-text search over names, signatures and docstrings.
* **Call graph:** for every definition, the call sites and references found by
  tree-sitter queries. Each is resolved to a definition when it can be (same file,
  then imports and includes, then a unique project-wide name), or kept as external
  or unresolved.
* **Execution graph:** the call graph walked from entry points (`main`,
  `if __name__ == "__main__"`, test functions, exported API).

Queries, available to `hs graph` and MCP alike: callers, callees, reachable from X
to depth N, call paths from A to B, unused definitions, cycles, and impact (everything
that depends on X). Results come back as JSON for agents and as text for people.

## 5. Size policy

Per-project config, `.hs/config.toml`:

```toml
[size]
warn_lines  = 60     # warn above this
max_lines   = 0      # refuse above this (0 = never refuse)
```

Every update or commit that stores an oversized definition reports a warning, in the
CLI and in the MCP response:

```json
{"warnings":[{"name":"app.load_config","lines":143,"limit":60,
  "suggestion":"split into helper functions, or fragment with hs_fragment"}]}
```

## 5a. Tests per definition

Every function and method, standalone or inside a class, must have test cases
designed for it. The namespace keeps, for each definition's lineage, the **set** of
test definitions linked to it: many tests per definition, and a test may cover
several definitions (a test may build whatever higher-level objects it needs).

* A definition with no linked tests is a warning on every update, commit, verify
  and MCP response (`[tests] require = "warn"`), or an error (`"block"`).
* `hs import` and `hs tests autolink` link tests that call a definition directly;
  `hs tests link` adds more by hand.
* The **suite hash** ties a definition to its tests: BLAKE3 over the definition's
  content hash plus the content hashes of all its linked tests. It changes when the
  code or any of its tests change, and test results are recorded against it.

## 5b. Verification and the push gate

`hs verify` checks the policy (tests linked, size limits) for every definition
the hub has not seen yet, meaning changes since the branch's last pushed or pulled
commit (everything, before the first push). It then generates the source tree, runs
the linked tests (`[tests] python = "python -m pytest -q {tests}"`; for GDScript, set
`[tests] gdscript`, e.g. `godot --headless -s addons/gut/gut_cmdln.gd -gtest={file}
-gunit_test_name={tests} -gexit` for GUT, where `{file}` is the test script's `res://`
path and `{tests}` one test, or empty for the whole file; for C and C++, see below),
and records the result against the namespace hash. Commits are local; **a push only accepts verified
commits.**

* **Environments** (`ops/known.h`). A test can be flagged with the environments it
  should pass in, in one stored text file, `hs-test-environments.txt`: a JSON object
  per line, `{test, env, reason, by, since}`, `test` a qualified name or a glob,
  `env` a comma list of operating systems (`macos`, `windows`, `linux`) and other
  names. A machine's environment is its operating system (`host_platform`) plus
  the names in its `[tests] environments` (and `HS_TEST_ENV`); naming another
  system there is an error. A flagged test is for a machine that runs one of the
  systems it names (any, if none) and has every other name; the most specific
  matching rule is a test's flag (its own name, else the longest glob). Verify
  takes the tests that are not for this machine out of the run, drops their older
  results here, and lists each in the report's `other_environments` (`name`, `env`,
  `why`) beside `environment`, the machine's own; a test run by name (`run_tests`)
  gets the status `skipped`. Nothing else is left out: an unflagged test, or one
  whose flag includes this machine, runs and must pass. A file that cannot be
  parsed is a failure and leaves nothing out. Like the known failures it is an
  ordinary blob, and `carry_verification` judges an earlier run by changed flags,
  unless a test that run left out is for this machine now: then there is no result
  for it and only a run will do. The verification a push carries therefore says
  what the pushing machine could not perform.
* **Owed runs** (`ops/owed.h`). The home of a project's shared work keeps a side
  table, `test_owed` (one row per test: the environments it is for, `pending` or
  `failed`, since when, the push that last left it out, by whom, from what
  machine, and the last failing run), behind one coordination call, `owed`
  (`{op, ...}`; a home from before it throws "unknown coordination call owed" and
  nothing is known to be owed). `pushed`, called by the hub when it accepts a push
  (without a hub: by a passing verify), takes the push's verification report: every
  entry of `other_environments` is owed; every passed entry of `tests_run` is
  settled, and a failed one marked `owed` is recorded as failed. Verify asks for
  the list and adds to its run each owed test whose push is in this branch's
  history, that exists, and that is for this machine by the flags of the state
  under test. A test added only for that reason is marked `owed` in `tests_run` and
  its failure is not put among the failures; one that is among the change's own
  tests counts as always. If the state under test is the shared one (the hub's
  head as last seen; without a hub, the last commit), verify reports the results
  itself (`ran`); otherwise they reach the hub in the report of the push that
  shares the state. A first failure emits `test_failed_elsewhere` to the agent that
  pushed. Not tracked: a test that ran and passed where the push was made, for the
  other systems its flag names.
* **Known failures** (`ops/known.h`). A project that arrives with its tests written
  is all new before its first push, so its whole suite runs, and some of what is for this machine may not pass on it
  yet. The project says which and why in one stored text file,
  `hs-known-failures.txt`: a JSON object per line, `{test, on, reason, by, since}`,
  where `test` is a qualified name or a glob and `on` is empty (everywhere) or a
  list of `macos`, `windows`, `linux`. It is an ordinary blob, so locks, commits,
  merges, sync and diffs need nothing new, and an older hub or client carries it
  unchanged. Verify reads the rules from the state under test. A failing test with
  a rule that applies on this platform goes to the report's `known_failures`
  instead of `failures` (its `test_result` is still `failed`); a passing one goes
  to `known_now_passing`; a file whose tests are all known failures is run once and
  not test by test. A file that cannot be parsed is itself a failure. Writing the
  rules (`hs tests known`) calls `carry_verification`: if the state a commit takes
  differs from an already verified state only in that file, that run's results are
  judged by the new rules and kept as the new state's verification (the report
  carries `carried_from`). The hub takes the client's verification as before; with
  `verify_on_push` it runs the same code and reads the same file.

* **C and C++ tests.** `[tests] cpp_build` runs once per verify, in the generated
  tree, before any C++ test, e.g. `cmake -S . -B ../build -G Ninja && cmake --build
  ../build`. A build folder outside the tree survives between verifies, and only
  changed files are rewritten, so the build stays incremental. `[tests] cpp` then
  runs the test binary with `{tests}` replaced by one quoted argument: the tests to
  run, as the framework filters them, joined by `[tests] cpp_join` (default `:` when
  the command mentions gtest, else `,`, with a comma inside a name escaped as `\,`).
  The name comes from the test's head: GoogleTest `TEST(Suite, Name)` / `TEST_F` ->
  `Suite.Name` (`TEST_P` -> `*/Suite.Name/*`, `TYPED_TEST` -> `Suite/*.Name`), Catch2 /
  doctest `TEST_CASE("name", "[tag]")` -> `name` (`SCENARIO` -> `*Scenario: name`),
  `BOOST_AUTO_TEST_CASE(name)` or a one-argument `TEST(name)` -> `name`, and a plain
  `test_*` function -> its name. A failed build fails every C++ test, with the build
  output. Examples: GoogleTest `..\build\unit_tests.exe --gtest_filter={tests}`,
  Catch2 `..\build\unit_tests.exe {tests}`, doctest `..\build\unit_tests.exe
  -tc={tests}`. On Windows, give the binary with a folder: cmd may be set not to
  search the current one (`NoDefaultCurrentDirectoryInExePath`).
* **A test build per folder.** A project can hold several C/C++ programs with
  builds of their own. A section `[tests.path."<folder>"]` with `cpp_build`, `cpp`
  and `cpp_join` gives the tests of the files under that folder their own build and
  test command; with several, the longest matching folder wins. Every other C/C++
  test uses the commands of `[tests]`, or is left out with a warning when those are
  not set. Each build runs once per verify, before its first test, in the top of
  the generated tree like the commands of `[tests]`; a failed build fails only the
  tests that need it (`[tests.path."<folder>"] cpp_build` in the failures).
* **Impact testing.** Verify also follows the call graph upwards and runs the tests
  of every caller up to `[tests] impact_depth` levels (default 3), so changing
  `add` also runs the tests of `mul`, which calls it.
* **Where tests run.** Each Python test file runs from its own project root: the
  nearest folder with `pytest.ini`, `pyproject.toml`, `setup.cfg` or `tox.ini`, else
  the folder above its package and any `tests/` folder. Nested projects (such as
  fixtures) therefore import correctly.
* **Fresh code.** Bytecode caches in the generated tree are removed and
  `PYTHONDONTWRITEBYTECODE` is set. Python only notices a stale `.pyc` when a file's
  size or modification second changes, which a quick one-character edit may not do.
* **One line per function.** Results are summarised per function ("18/20 passed,
  2 failed"), and only failing tests are listed one by one (`-v` lists all). The same
  summary appears in `hs tests summary`, `hs show`, the review pages and MCP
  (`hs_test_summary`, `hs_show`, `hs_tests`). A function's numbers come from the
  verification of that exact state first. A test's outcome also depends on the code
  it calls, so a result from another state (say, with a broken helper) is used only
  for tests that weren't run on this one. Verification reports travel with pushes
  and pulls, so the client, the hub and every clone show the same numbers.

## 5e. Reviews and the review flag

Every commit carries a **review flag**, kept current in the `commit_review` table:

| Flag | Meaning |
|---|---|
| `unreviewed` | nobody has reviewed it |
| `ai` (AI reviewed) | only AI agents reviewed it |
| `human` (human reviewed / approved) | a person looked too; `human_approved` says whether they approved |

* **Reviews never block anything.** Commit, verify, push and pull work the same
  whatever the flag says. The flag records who looked.
* **Who counts as what.** Reviews through MCP (`hs_review`) are AI reviews. Reviews
  on the review pages are a person's. `hs review` in a terminal is a person's, unless
  it runs under an AI agent (Claude Code and others are detected; `HS_REVIEWER=human|ai`
  overrides). On a hub, `--review-token` makes the pages ask for a token before
  recording a person's review, so only people you give it to can mark commits human
  reviewed.
* **A review** has a reviewer, a verdict (`approved`, `changes_requested`, `comment`),
  a summary (required unless approving) and optional line comments. Reviews are
  append-only records keyed by id. A push sends the ones made locally, a pull fetches
  the ones made elsewhere, and a new review is sent to `origin` straight away.
* **Where approval is offered.** `[review] approval = "both"` (`local`, `hub`, `both`
  or `off`) sets where commits waiting for a person are listed: the local pages
  (`hs ui`), the hub's pages, or both.
* `hs push` reports how much of what it pushed a person has reviewed, and the hub logs
  every accepted push (`push_log`) so its pages can show each push's review state.

## 5f. Review pages

`hs ui` serves review pages for the local store on `http://127.0.0.1:7421`, and
`hshub serve` serves the same pages for every hosted project at `/ui`:

* **Overview:** commits with their verification and review flags, what is waiting for
  a person, uncommitted changes, functions with failing tests, locks and (on a hub)
  pushes with their review state.
* **Commit:** line diffs per function, module code and deleted code, each with its
  test summary, then the reviews and a form to approve, request changes or comment.
* **Tests:** every function with its summary, failing ones first.
* **Definition:** code, each linked test's result, notes, context, callers and history.

With a hub token set, a browser enters it once and keeps it in a cookie.

## 5c. Lifecycle history and rollback

Every step that changes a branch's working state is recorded: import, update,
note, context, test links, commit, verify, rollback. A step records what it changed
(the before and after of each file, name, test link, note and ignore rule it touched),
not a copy of the project, so a recorded state is rebuilt by undoing the steps after
it. `hs rollback @<id>` restores any recorded state *as a new step*, so the latest
state is never lost and the two can be compared (`hs diff --from @12 --to work`).
`[history] keep = 500` sets how many steps are kept per branch.

Commits require a description of what changed (`-m`), and each commit also stores a
generated per-definition change list.

## 5g. What is stored, and deleting it on the record

The store is for source. Paths that are not source are kept out by `[import] ignore`
in `.hs/config.toml`: patterns that work like `.gitignore` (no slash: any depth; a
folder: everything in it; `**` across folders; a later `!pattern` brings matching paths
back), and the list may span lines:

```toml
[import]
ignore = [
  "*.npz", "*.bin",
  "artifacts/**",
  "!artifacts/**/*.md",
]
```

Every way a file gets into the store checks it: folder imports skip matching paths,
and a single-file import, the MCP tools `hs_import_file`, `hs_import_files` (the whole
batch is refused and the matching files are named), `hs_write_blob` and `hs_add_def` (a
new file) refuse with the pattern that matched. Patterns match the stored path, so a
`--prefix` counts.

Ignoring a path stops new content. Content stored before stays in history until it is
deleted, and deleting stored history is never silent:

* `hs cleanup` (MCP `hs_cleanup_plan`) reports what would go, and deletes nothing:
  * **purge**: old versions of files matching `--path` patterns, or the `[import] ignore`
    patterns with `--import-ignore`;
  * **unreachable**: objects that no ref, commit, retained history step or other
    retained object refers to any more, such as states pushed out of `[history] keep`.

  Files in a current state (a branch head, a working state, a remote head) keep their
  current version. They are listed as still present: remove them the ordinary way
  (`hs rm --file`), commit and push, then plan again.
* The plan ends with a confirm token, a hash of exactly what it would delete.
  `hs cleanup apply --confirm <token> -m "why"` (MCP `hs_cleanup` with `confirm` and
  `reason`) plans again and refuses if anything differs: other options, or a store that
  changed since. It also refuses while a pull is storing objects (an `inflight/` ref
  younger than an hour), because those objects are unreferenced until the pull sets
  its refs.
* **The record.** `deletion_log` gets a row before anything is deleted, with:
  * the time and the action (`purge`, `gc` or both);
  * who ran it, and how that identity was established (see Actors below);
  * the reason and the options;
  * when it finishes: the status, the object count, the bytes freed and a sample of the
    paths.

  A lifecycle step `cleanup` names it in `hs history`. Each deleted object leaves a
  tombstone (`purged`: hash, kind, deletion id).
* **Deleting.** Objects go in batches of 64, one transaction per batch, and the plan is
  made again whenever refs or history change meanwhile, so anything a concurrent
  writer starts using is kept. The space is reused inside the store file; `--compact`
  also runs `VACUUM`, which holds the store while it runs.
* **After.**
  * Reading a deleted object says who deleted it, when and why, instead of reporting a
    corrupt store.
  * Rendering an old state skips the deleted file's content and leaves any copy on disk
    alone (`purged_paths`).
  * `hs deletions` (MCP `hs_deletions`, the hub read `deletions`) lists the records.
* **On a hub.**
  * The hub's `missing` and `reachable` reads count a tombstoned object as gone on
    purpose, not missing.
  * A pull records the hub's tombstones locally, as deletions with action `hub` that
    carry the hub's actor and reason.
  * A push whose history needs objects deleted locally and absent from the hub is
    refused, with that deletion named: clean up the hub first.
  * A pull does not reach into a client's own store: a client keeps what it already
    has until it runs its own cleanup.

### Actors and authority (where certificate authentication goes)

Whoever does something that is recorded is an `Actor` (`ops/identity.h`): a name, and
how that name was established (`method`), whether that was verified, and the role, key
id and issuer if any. The methods are:

* `declared`: `HS_AGENT` or the MCP session name. It is recorded, but nothing checked
  it.
* `access_key`: the hub checked an `X-HS-Key`. Locally, `hs` learns it from the hub's
  `whoami`; on the hub, `actor_for_request` builds it from the `Principal`.
* `hub_console`: run on the hub machine (`hshub cleanup ... --by <name>`). That machine
  is the root of trust.

Whether an actor may do something is an `Authority`'s decision. Locally the default
is `[cleanup] who = "anyone"`. Every store's own `.hs` folder can be written by whoever
runs on the machine, so a check there would be pretence; the record still says the name
was only declared. A hub uses `orchestrator`: a verified orchestrator or person key, or
the hub console. `key` accepts any verified key. A value that is none of these refuses.

Certificate authentication (client certificates checked against a trust store, mutual
TLS on the MCP and sync endpoints) is planned and not built. When it is, it fills the
same `Actor`: method `certificate`, the subject and fingerprint in `detail`, `verified`
once the trust store accepts the chain. It is read where `actor_for_request` reads keys
today (`src/server/main.cpp`), and the client side goes beside `apply_access_key`. The
authorities, the deletion records and the tools need no change. A stricter rule
("certificate") is one more case in `decide`.

## 5d. Comment regions and context

Comments about what code does are stored **beside** the code, not in its text:

* A **note** covers a line region of a definition (regions may overlap). Edits move
  the region with the code; a note whose lines were all removed is marked stale.
* A definition's **context history** records why it exists and why it changed: the
  original request (`origin`), design snippets (`design`, with a source such as
  `docs/DESIGN.md#locks`), and every change reason (`change`, recorded from
  `hs update -m` or the MCP `reason` argument).

`hs context <name>` (MCP `hs_context`) returns everything an agent needs in one
document: code, signature, notes, context history, linked tests and suite hash,
callers, callees, commit history and lock state.

Notes and context are versioned objects attached to the lineage in the namespace,
so they follow renames, roll back with history and sync with pushes.

## 6. Locks

* Locks are held per **lineage ID**, or per fragment ID inside a big definition.
* They are **hard**: the hub refuses pushes that change a definition someone else
  has locked. A local store enforces its own locks the same way.
* They last a **fixed time**: `[locks] minutes` (default 5) from the moment a lock
  is taken, so a crashed agent can't hold code forever. Once taken, a lock stays its
  holder's until that time unless it is released earlier, and **nothing renews or
  extends it**: not activity, not a write under it, not locking it again (which
  gives the same key and the same end). The time an agent is told is the real end.
  When it is up the lock goes to the first in the queue; a holder that still needs
  it locks it again, at once while nobody is waiting and otherwise from the back of
  the queue. So the window has to cover write, verify, commit and push.
* The time is set **where the lock is decided**: the hub's copy of the project
  (`<hub data>/<project>/.hs/config.toml`) when there is a hub, the local store
  otherwise. A client's own `[locks] minutes` plays no part on a hub project, and the
  hub does not use a time a client asks for. The hub reads the setting again whenever
  the file changes, so the window can be tuned without a restart; a lock already
  taken keeps the end it was given. Clients ask the hub for its times (`lock_times`)
  to work out how long a queue can take.
* `hs lock`, `hs unlock` and `hs locks` (list), with matching MCP tools.
* Opening a definition for editing (`hs edit`, MCP `hs_lock`) takes its lock.
  Edits happen in the local store; syncing with a hub carries the locks with it.
* A lock is held until the change has **landed**, not until the whole feature is
  done, so locks stay short. Without a hub that is the commit. With a hub it is the
  push: a commit keeps the locks that cover work the hub does not have, and the push
  that carries the commit releases them (handing one on earlier would give the next
  agent the old text and get the push refused). A lock whose work was rolled back is
  released at once.

### Texts and whole files from the command line

`hs edit` opens two things that are not definitions (`src/ops/edit_texts.*`): a text
between definitions, and a stored file that is not split. Neither fits a section of
a scratch file. Their blank lines and line endings count, and a document has no
comment syntax to carry a section header. So each is written out as an exact copy
under the agent's scratch folder (`text/<file>.<id>.<ext>`, `files/<path>`), and
`open.json` beside the copies keeps, for each, the hash of the text it was copied
from and the key of its lock. `hs update` stores a copy under the same two
conditions as a section: the key is the key of the agent's lock now, and the stored
text is still the one the copy was made from. A refusal leaves the copy as the
agent wrote it and says how to work the change into the new text; opening it again
puts the agent's version aside as `<copy>.mine`.

* **Naming.** `text:<id>` is a text row by the id `hs layout` shows. `top:<file>`
  and `end:<file>` are the text before the first and after the last block of a
  file, and stand for an empty new text when there is none.
* **The lock on a text.** Its target is `text:` and a hash of the file, the
  definition the text is in, and the text itself. A row's id would not do: every
  store numbers its own rows, and two stores at the same commit must ask the hub
  for the same lock. Its name is `<file>:<definition>#text:<id>`, so the rule that
  keeps overlapping regions apart applies as it does to a fragment: a lock on the
  definition the text is in, or on the whole file, covers it, and a lock on a
  neighbouring definition does not. With a hub it is kept after a commit until the
  push that carries the change, like the lock on a definition.
* **A whole file** is locked as `file:<path>`, as `hs_write_blob` does.
* **A text stays a text.** Before a text is stored, the file's language splits the
  file as it is and as it would become. The two must hold the same definitions in
  the same order, and every definition outside the text must be where and what it
  was (the ones the text is in grow or shrink by the change). Otherwise the update
  is refused and names the definition and the case: a definition written into the
  text, one swallowed by it, a comment that would attach to the definition below,
  or text written past the last line of the definition it is in. New definitions go
  in with `@hs:new`. The check is by the language's own splitting, so a function
  the language does not recognise and keeps as text can still be edited as text.
* **What is written.** Only the text's row: the file's tree is changed at that one
  place, every definition the text is in is rebuilt around it, and no other
  definition is stored again. Several texts of one file in one update are applied
  from the end of the file backwards, since where a text stands is read from the
  rows as they are. Line endings follow the stored file.
* **Not covered.** A text cannot be added between two definitions that have none
  between them (other than at the top and end of the file). The MCP tools do not
  open texts: over MCP a text between definitions is still changed by sending the
  file with `hs_import_file`.

### Writing under a lock: key, original text, new text

* Taking a lock returns its **key**, the seconds until it expires, and the **original
  text** as it is now. The key marks this hold of the lock: it is derived from the
  target, the holder and the time the lock was taken, so it stays the same for as
  long as the hold lasts and changes when the lock is lost and taken again. Nothing
  is added to the store format for it.
* Every write (`hs_edit_def`, `hs_delete_def`, `hs_editor_save`, `hs_write_blob` on
  an existing file, and each section `hs update` stores) presents the key and the
  original text it was based on. It is refused, and nothing is stored, unless the
  key is the key of a lock the caller holds on the target now (asked of the hub when
  there is one, not of the local copy) and the original is the stored text (compared
  without regard to line endings, common indentation, and blank lines at the ends).
* The refusal says what to do. Another agent holds it: lock again, which queues the
  agent and says when to look next (below). The lock ran out or the key is from an
  earlier hold: lock again. The text changed: lock again to fetch it, find out what
  changed and why, merge, and write the merged version. The writer never puts its
  old version over newer text.
* **Waiting.** An agent that finds a lock taken is queued for it (one lock request
  per agent and target; asking again keeps the place) and told its position, the
  longest it can wait (what is left on the lock, which is never extended, plus one
  window and claim time for each request ahead), when to look again, and the
  command `hs delay --retest-in <seconds> --lock <name> --agent <agent> --project
  <store>`. The delay returns when the time is up, or sooner once the lock is
  handed to the agent or free. One delay is at most `[locks] max_delay` seconds
  (default 240, since a shell tool call does not run much longer); the agent keeps
  its place and is given the rest when it tries again.
* **When to look again.** Not when the lock ends: a holder lets go as soon as its
  change is in. The agent **next in line** looks again after `[locks]
  retry_seconds` (default 30), and each time it asks again while the same hold is
  still in its way and it is still next, after twice as long (30 s, 1 min, 2 min
  ...), never past the end of the lock. An agent **further back** cannot be reached
  before those ahead have had their turn: it looks again when the lock in the way
  has run its time, plus 1 to 30 seconds picked at random (a tenth of the lock's
  window at most), so that waiting agents do not all ask at the same moment. The
  count is kept where the locks are (`Coordination::wait_for_lock`, table
  `lock_wait`), per request and per hold: a lock that changes hands starts it again.
* **Handing over.** A lock handed to a queued agent is an offer, not yet taken: its
  window starts when the agent takes it. A running `hs delay` that watches the lock
  takes it for the agent the moment it is handed over, so an agent that is waiting
  cannot lose its turn. Otherwise the offer waits for the agent until the moment it
  was told to look again plus 30 seconds, and `[locks] claim_seconds` (default 120)
  at least, so an agent that follows its instruction never loses its turn; if it
  does not take the lock by then, the lock passes to the next in the queue, so an
  agent that queued and went away does not hold the others up. A holder whose lock
  ran out locks again from the back of the queue and merges into the text as it is
  then.

### The layout lock

The order of a file's blocks is locked apart from the blocks, per file: target
`layout:<path>`, name `<path>#layout`. The name puts it under the file, so the
rule that keeps overlapping regions apart makes it and a lock on the whole file
(`file:<path>`, name `<path>`) exclude each other, while locks on the file's
definitions (`<path>:name`) and it do not meet: content and position are stored
apart (`wblock` and `wplace`), and are locked apart.

* It is a lock like the others: taken with `hs lock layout:<file>` / `hs_lock`,
  which gives its key and the layout as it is; queued for; handed on; kept on the
  hub when the project has one. Nothing new is stored for it.
* Its window is its own: `[locks] layout_seconds` (default 30), set beside
  `minutes`. The agent next in line behind one looks again after a quarter of that
  window (5 seconds at least), then twice as long each time.
* Handed to a queued agent, it waits to be taken no longer than it lasts (the
  shorter of `claim_seconds` and its window; and until the moment that agent was
  told to look again), so an agent that queued and went away holds a file's layout
  up for half a minute, not two.
* Its holder releases it by hand the moment the order is right: `hs unlock
  layout:<file>` (`hs_unlock`), or `--done` (`done: true`) on the last move. It is
  never kept for a push; a commit releases one its agent forgot.
* Every move is made under it. An agent that holds it (or holds the whole file)
  moves as often as it likes; a key given with a move must be the key of that
  hold, so moves planned under a lock that ran out are refused. An agent that does
  not hold it gets it for the one call: taken, moved, released. While another
  agent holds it the mover is queued and nothing moves.
* With a hub and separate clones the lock keeps two agents from arranging a file
  at the same time; the new order itself reaches the others with the push, as any
  change does.

### Work items, requests and events

hashstash exists so that many agents can work on one codebase at once. Waiting on a
lock is the thing to avoid, so locks carry intent and agents queue work, not themselves.

* **Work items.** Every lock is taken for a work item: `hs work start FEAT-12 --title
  "..." [--kind feature|bug|chore] [--priority N]`. Others see it on the lock
  ("locked by agent-2 for FEAT-12"). An agent without one gets an ad-hoc chore item,
  so nobody is forced through ceremony. Default priority: bug 2, feature 1, chore 0.
* **Change requests.** An agent that needs a definition someone else holds logs what
  it needs (`hs request <name> --need "..." [--test-file f --test-code file]`, MCP
  `hs_request`) and carries on. The holder is told. While the request is open, the
  holder's commit of that definition is refused (`[work] requests = "block"`, or
  `"warn"`), so it takes the work on: accept it (the requester's test code is added
  and linked to the definition, so the verify gate holds the change to both agents'
  tests), make the change, verify, and commit with `--resolves <id>`. Or decline with a
  reason, which queues the requester for the lock instead. The request is **done**
  when the resolving commit reaches the shared branch (the push is accepted by the
  hub, or the commit itself when there is no hub), and the requester is told, with
  the commit to pull.
* **Lock requests.** `hs request <name> --lock` queues for the lock. When it is released,
  or its time runs out, it goes to the first queued request (highest priority, then
  oldest). A lock released while change requests are still open goes to the first
  requester ("returned"), and the remaining requests now wait on the new holder, so
  nothing stalls on an agent that went away.
* **Events.** Each of these steps appends an event for the agent concerned
  (`request_new`, `request_accepted`, `request_declined`, `request_cancelled`,
  `request_done`, `lock_granted`). How an agent hears of them is up to the agent:
  * `hs inbox [--wait S] [--follow]` and MCP `hs_inbox` read them since the agent's
    cursor. `--wait` long-polls the hub. The exit code is 0 when something arrived and
    3 when nothing did, so a background `hs inbox --wait 600` (or a Claude Code
    Monitor on `hs inbox --follow`) wakes the agent exactly when there is news.
  * `hs mcp --channel` pushes each event into the session as a
    `notifications/claude/channel` message (Claude Code channels, a research preview,
    stdio only, enabled with `--dangerously-load-development-channels server:<name>`).
    Other MCP clients ignore it.
  * `hs subscribe <url>`: the hub posts the agent's events to a webhook, in order,
    retrying until the endpoint answers 2xx.
  * At scale, the same event log can feed a message broker (Kafka, NATS, Redis
    Streams, ActiveMQ) as one more delivery adapter. It is not needed below many
    dozens of agents.
* Identity is by agent name (`HS_AGENT`, `--as`, or one per MCP session), so an agent
  that should keep its inbox across restarts sets `HS_AGENT`. On a hub with access
  keys, the identity is the worker key's work item instead (below).
* All of this sits behind one interface (`Coordination`, `src/ops/coord.h`): SQL on a
  project store (a local project shared by several agents, or the hub's SQLite
  backend), or the hub over HTTP for a client whose project has one. Every change is
  one transaction, and nothing lives in server memory.

**Checking out with a need.** An agent should state what it needs whenever it checks
something out: `hs edit <name> --need "..." [--test-file f --test-code file]`,
`hs lock ... --need`, or `need` (with `test_file`, `test_code`) on the MCP tool
`hs_lock`. If the definition is free, the checkout just happens. If another agent
holds it, the need is logged to the holder as a change request in the same step, and
the caller is told it was queued (CLI exit code 4; MCP returns `checked_out: false`
with the request) and carries on with other work. Without a need the caller is put in
the queue for the lock itself and told how long to wait (CLI exit code 5).

The need is the whole brief for whoever makes the change, possibly an agent that never
saw the requester's work, so it must say what must change and why, the expected
behaviour (inputs and outputs, edge cases, errors) and how to tell it is done. A
description under 40 characters or 6 words is refused with that guidance. The request
also records context: the version of the definition the requester saw and its
signature, the requester's work item and title, and what else the requester has
checked out. The holder's commit of that definition is refused with every line of the
brief and the requester's test until it resolves (`--resolves`) or declines (with a
reason) each request; accepting adds the requester's test and links it.

A resolved request becomes done only when the requester's tests have passed: with a
hub, when the hub accepts the verified push; without one, when `hs verify` passes on a
branch containing the resolving commit. Until then it shows as resolved.

### Requirements: what was asked, as entries the code is built from

Full reference: [REQUIREMENTS.md](REQUIREMENTS.md). The design in short.

A work item says what an agent is doing; a requirement says what the project was
asked for and whether it is done. `ops/reqs.h` keeps, with the coordination state:

* **`req_prompt`**: a request as given (text, author, source, the recording agent).
* **`requirement`**: id, the prompt it came from, title, statement, checks (JSON:
  text, tests, met, evidence, by, time), brief, difficulty and why, kind, priority,
  depends, scope, status, holder, last holder, claim times, attempts, recorder,
  implemented (time, builder, commit), landed, the question when blocked, and
  `stages` (JSON): the piece of work the holder is doing (`work`), `built` and
  `built_by`, `tested` and `tests_by`, `evaluated_by`, `round`, `since` (the last
  recorded change before this round), `workers` (who built or tested, ever) and
  `run` (the evaluator's test results).
* **`req_note`**: the scratch pad: notes by agents (`note`) and the trail hashstash
  writes itself (`trail`).
* **`req_change`**: the commits made for a requirement (commit, agent, time,
  summary, names changed, landed), unique per requirement and commit.

These are side tables of the store, created when missing; the store format is
unchanged, and a build from before them ignores them.

**Where they live.** With the locks: the hub when there is one, else the local
store. They are reached through `Coordination::requirements(call)`, one call
`{op, ...}` served by `requirements_call` in one transaction (hub: `coord` with
`method: "req"`). The ops: `policy`, `record`, `list`, `get`, `claim`, `keep`,
`gate`, `note`, `tests`, `ran`, `check`, `change`, `done`, `reject`, `release`,
`block`, `unblock`, `drop`, `reopen`, `amend`, `land`, `unlanded`, `push_check`. A hub from before
requirements answers "unknown coordination call req"; the client then treats the
project as keeping none (the gate is off) and says so when asked for them.

**Recording** checks every requirement of a call before storing any (title,
statement, checks, brief, difficulty with its reason; dependencies exist and do not
go round), so a breakdown is stored whole or not at all.

**Three pieces of work, not three requirements.** A requirement is built, its
tests are written, and it is evaluated; each is a claim of its own on the same
record, so the pad, the changes and the history are shared and the record says who
did which. Making the tests and the evaluation child requirements was considered
and not done: a child would depend on its parent's code while the parent could not
finish before its children, every child would need a statement, checks and a brief
of its own, and "what was asked" would be mixed with "steps of the work". The piece
an open requirement needs next follows from two marks, `built` and `tested`: neither
or one missing, that piece; both set, the evaluation.

**Serving.** `claim` without an id looks at open requirements whose dependencies
are implemented and landed and whose difficulty is within the bounds asked for.
For each, the piece it would give this agent: `evaluate` when built and tested;
else `build` if the agent takes builds and it is not built; else `tests` if the
agent takes tests and they are not written (so a tests-only agent can go first).
An evaluation is not offered while a recorded change of the requirement has not
landed, nor, under `evaluator = "other"`, to an identity in `workers`. Of what can
be given: highest priority, then evaluate before tests before build, then oldest.
An agent holds one at a time; `claim` while holding one returns it (`resumed`). The
claimed requirement becomes the agent's work item (same id), so locks, requests and
events carry it, and an access key issued for that work item makes a replacement
agent the same identity.

**Who is who.** The identity compared for evaluation is the agent's name, or, with a
worker key, the key (`key:<id>`): every agent holding a key for REQ-7 acts as REQ-7,
so the name cannot tell them apart. The hub puts the key id into the call
(`bind_identity`; through the hub's MCP endpoint, from the request's `Actor`).

**Finishing a piece** is `done`. Build: a change was recorded after `since` (or
`no_change` with a reason); if every check already names tests the client found in
its store, the tests are done as well. Tests: every check names tests, and the
client found each as a test definition in its store. For both the client refuses
while the agent has uncommitted changes. Evaluate: every check carries a verdict by
this evaluator and all passed; then it is implemented, `implemented_by` the builder,
`evaluated_by` the evaluator, and landed (it was evaluated on the shared branch).

**Evaluating.** `run_requirement_tests` runs the checks' tests in the evaluator's
store through `run_tests` (ops/verify.h: exactly the named tests, on the state the
agent's commit would take; it records no verification of the state) and reports
them with `ran`, which keeps them in `run` and on the pad. `check` with `met` is
refused unless every test of the check is `passed` in `run`; a new evaluation
claim clears the verdicts and the run, so both are always this evaluator's.
`reject` (`to`: build, tests, both) clears the marks named, counts the round, sets
`since`, writes findings and verdicts on the pad and tells the builder and the
test writer. `change` is refused for an evaluator, and under `require = "block"`
so are its locks and saves.

**The claim is a lease that work renews.** It lasts `[requirements] claim_minutes`.
`gate`, asked before every lock, save, move and commit, renews it; so do `note`,
`check`, `change` and `keep`. Code locks are never renewed because others wait for
the code; a requirement spans many locks, so it is held by activity and lost by
silence. Every call first sweeps lapsed claims: the requirement is open again, the
lapse is written on its pad, and the recorder gets an event. The next claimant is
given the pad, the changes, the checks and what the last holder left uncommitted
(`work_changes` by that agent).

**The gate.** `require_requirement` is called by `Repo::set_work_ns` (every step
but notes and context), `acquire_lock`, `move_blocks` and `commit_work`. Under
`require = "block"` it throws `RequirementNeeded` when the agent holds none. Against
a hub the answer is remembered for 20 seconds per store and agent, so a burst of
writes costs one call; a refusal is never remembered. `commit_work` records the
commit under the held requirement (`change`); under `"warn"` a commit for none
carries a warning. On the hub, `push` asks `push_check` for the commits it brings
and refuses under `"block"` when one is recorded under no requirement.

**Landed.** `land`, called where requests are finished (the hub accepting a
verified push; locally `land_verified` after a passing verify), marks the recorded
changes that reached the shared branch. A requirement is offered for evaluation
only when all of its changes are marked, so an implemented requirement has landed,
and its dependents are served from then on.

**Events** (to the recorder unless noted): `requirement_implemented` and
`requirement_rejected` (also to the builder and the test writer),
`requirement_landed`, `requirement_blocked`, `requirement_lapsed`;
`requirement_unblocked` and `requirement_released` to the last holder,
`requirement_amended` to the holder.

**Access keys.** `bind_identity` forces a worker key's `req` calls to its own work
item: it claims, keeps, tests, evaluates and finishes only the requirement with that id, and
may note on any pad and record new requirements. The ops that change something need
a key on a project that requires keys; `list`, `get`, `policy` and `gate` do not.

### Access keys: who may change what

Agents are replaced and restarted with fresh contexts all the time, so an agent's
name proves nothing. On a hub, the right to change a project comes from keys, with a
person at the root:

1. **People** are added on the hub machine (`hshub user add <name>`), so whoever
   controls that machine is the root of trust. Once a hub has an account, its pages
   need signing in (name and password, a session cookie that is HttpOnly and
   SameSite=Strict, 12 hours).
2. **Orchestrator keys.** A signed-in person opens a project's *Access* page and
   creates an orchestrator key valid for a chosen number of days (1 to 366). It is shown
   once and handed to the orchestrator agent in its environment (`HS_ORCH_KEY`), not
   in a chat. `hshub key orchestrator <project> --days N` does the same on the hub
   machine.
3. **Worker keys.** The orchestrator runs `hs key issue FEAT-12 --title "..."
   [--scope "src/net/**"] [--hours 8] [--out file]` for each piece of work and gives the
   key to the agent doing it (`HS_WORK_KEY`, or the MCP tool `hs_use_key`). The work
   item is created if new. A worker key never outlives its orchestrator key.
4. **The key is the identity.** Whoever presents a worker key acts as its work item:
   the agent name, lock holder, requester and inbox all become the work item. When an
   agent is replaced, the orchestrator issues the new one a key for the same work item,
   and it carries on with the same locks, requests and events. Whatever identity a
   request names is overwritten with the key's, so one agent can't act as another.
5. **The hub enforces it.** Creating the first orchestrator key switches the project
   to requiring keys (a person can switch it off on the Access page). From then on,
   anything that changes the project needs a valid key: locking, unlocking, editing
   through the hub's MCP tools, requests, work items, subscriptions and pushes. Reading
   stays open to anyone with the hub token. A worker key's scope (comma-separated globs
   over file paths or `file:qualified.name`) limits which definitions it may lock, edit
   or change in a push.
6. **Keys end.** They expire, a person can revoke any key on the Access page, an
   orchestrator can revoke the worker keys (`hs key revoke <id>`), and revoking an
   orchestrator key stops every key it issued.

Keys are `hsk_<id>_<secret>`. The hub stores only a hash of the secret and compares it
in constant time. Passwords are salted and stretched (200,000 rounds of BLAKE3).
Secrets come from the operating system's secure generator. The client sends the key
as the `X-HS-Key` header on every hub call: `HS_WORK_KEY`, else `HS_ORCH_KEY`.
`hs key` commands meant for the orchestrator prefer `HS_ORCH_KEY`.

Limits, stated plainly. Keys protect a project on a hub. A project without a hub has
no referee: every agent on the machine can write its `.hs` folder. A key is a bearer
secret, so an agent that can read another agent's environment can use its key, and
scopes and short lifetimes are what limit the damage. A later step can bind
orchestrator keys to a key pair (challenge and signature) so a copied secret alone is
not enough.

## 7. Diffs and merges

* `hs diff` reports changes per definition: added, removed, renamed, formatting-only
  or changed. Changed definitions show a line-by-line unified diff of their text,
  like a GitHub diff but grouped by function. Added and removed definitions show
  their full text, and module-level code (imports, constants, code between
  definitions) gets its own line diff per file, with definitions shown as
  one-line placeholders.
* MCP `hs_commit` returns the line diff it committed (capped at 300 lines, the rest
  listed by name), so an agent can confirm each commit is what it intended. `hs_show`
  returns any commit in full.
* Merges are three-way per definition. A conflict only exists when both sides
  changed the *same* definition; inside it, a line-level three-way merge resolves
  most of those automatically.

## 7a. What a commit takes

A store's working namespace is shared by every agent that writes to it. A commit
takes only the committing agent's changes, or the ones of them it names
(`ops/scope.h`). Everything else stays in the working namespace, uncommitted.

* **Targets.** The difference between HEAD and the working namespace is listed
  per target: a definition's lineage id (its own text and its place), `module:<file>`
  (a file's module-level code), `file:<path>` (a new, deleted or unsplit file),
  `tests:<lineage>`, `notes:<lineage>` and `ignore:<pattern>`. Spacing alone is not
  a change.
* **Ownership.** The writer of a target is the agent of the last save whose own
  before/after difference contains it, noted when that save is made (`wowner`). A
  rollback belongs to the agent that made it. A verification run writes nothing: it
  checks a state without putting it in place. A clone (a pull into a branch with
  no commit yet) records no writer, as `hs migrate` records none: nobody there
  wrote what it brings, and the first change made there is its writer's.
* **Composition.** The committed namespace is HEAD with the taken targets applied.
  Each scope (a file's crumbtrail, a definition's parts) is aligned piece by piece
  between HEAD and the working state, a child definition matching by lineage
  whatever its text. A taken addition or removal is applied, any other piece stays
  as HEAD has it, and a child with changes of both kinds is put together the same
  way one level down. Lineage ids carry over, so nothing reads as removed and
  added again. With every change taken the result is the working namespace
  itself; with none, the commit is refused.
* **Verification** runs on that composed namespace and is recorded against its
  hash, the hash the commit then has. The hub verifies a pushed state as it is.
* **Locks.** A commit releases the locks over what it committed and keeps those
  over work that is still uncommitted.
* **Limits.** A pull still needs a working state without uncommitted changes:
  merging on pull (section 7) is the same per-definition composition, not yet
  applied there. Changes that were uncommitted when a store was converted from an
  older format have no writer on record: a commit takes them when it names them.

## 8. Sync

Like git, sync is a hash exchange. The client and hub compare commit
hashes, work out which objects the other side lacks, and transfer only those. A push
is a compare-and-swap of the branch head: it succeeds only if the hub's head is still
the one the client started from (a fast-forward), otherwise the client must pull and
merge first.

Received objects are staged until all their dependencies have arrived, so a
half-finished transfer never leaves a broken object in the store.

### Protocol

JSON over HTTP at `<hub>/api/p/<project>/<op>`, with an optional bearer token
(`hshub --token` or `HS_HUB_TOKEN` on the hub, `HS_TOKEN` on the client):

| op | purpose |
|----|---------|
| `create`, `refs` | make a project; read branch heads |
| `missing` | given hashes, return the ones the hub lacks |
| `put_objects` / `get_objects` | upload or download objects in batches (base64) |
| `reachable` | objects reachable from a head, stopping at what the client already has |
| `push` | move a branch head: compare-and-swap from `old` to `new` |
| `lock`, `unlock`, `locks` | the shared lock service |
| `put_reviews`, `reviews` | send reviews made on a client; fetch reviews after a sequence number |
| `verification` | verification reports (test results) for one namespace or a batch |

A push is accepted only when:
* the new commit's closure is complete on the hub;
* it is a fast-forward of the hub's head;
* it does not change a definition someone else holds a lock on;
* the head has passed verification (`hs verify`). The hub can also rerun the tests
  itself (`verify_on_push`).

After a push the hub refreshes its index and graphs, so `hs_graph` and the other
queries over MCP see the new code at once. `pull` downloads the reachable objects,
fast-forwards and brings the hub's locks down into the local store (`origin` column).
Merging diverged branches is the next milestone; for now `pull` refuses to proceed
when the two sides have diverged.

### Hub storage and scale

`hshub` is written against two interfaces, `HubBackend` (projects, jobs, sessions, access)
and `ProjectStore` (objects, refs, coordination, verification records, reviews, push
log), in `src/hub/backend.h`.
The first backend keeps one SQLite store per project, which suits one machine or a
small team. The interfaces are shaped for the way GitHub and similar hosts scale:

| data | small (now) | large |
|------|-------------|-------|
| objects (immutable, content-addressed) | SQLite per project | object store sharded by hash prefix (S3/GCS/Ceph, or a cluster of storage nodes like GitHub's Spokes); safe to cache and replicate anywhere because a hash never changes meaning |
| refs (branch heads) | SQLite | Postgres or another transactional database; a push is one compare-and-swap row update |
| coordination (locks, work items, requests, events) | SQLite | Postgres (the statements are portable), events optionally mirrored to a broker |
| MCP and sign-in sessions | `hub.db` | Postgres or Redis |
| people, access keys (hashes), settings | `hub.db` | Postgres |
| index and graphs | rebuilt per project | derived data: rebuilt by workers from the objects, then served from replicas or a search cluster |
| jobs (publish, verify) | `hub.db` queue | a real queue (Postgres `SKIP LOCKED`, SQS, Redis streams) feeding worker pools |

Because objects are immutable and every head move is a compare-and-swap, the HTTP
servers hold no state and can run behind a load balancer in any number. The only
thing that needs strong consistency is the ref and coordination tables.

**Workspaces.** Verify-on-push, publishing, the hub's MCP tools and the review pages
need a full project to run the ops library on. They get it from a `Workspace`
(`src/hub/workspace.h`), never from the backend directly. A backend whose storage
already is a hashstash project (SQLite) offers it through `native_repo()`. Any other
backend gets a cached workspace: a local project brought up to date from the
backend's objects, refs, verification reports, reviews and push log before each use,
with its own changes (commits and edits made through the hub's MCP tools, reviews made
on the pages) written back by compare-and-swap afterwards. `hshub serve --force-cache`
runs a SQLite hub that way, and the unit tests do too, so the path a scaled hub takes
is exercised all the time.

**Locking inside one hub server.** There is no hub-wide lock. Each project has two
(`HubService::lock_state`, `lock_publish`), and a request takes only what it changes,
for as long as it changes it:

| work | lock |
|------|------|
| object reads: `missing`, `get_objects`, `reachable`, `verification`, `reviews` (what a clone or pull asks for, batch after batch) | none: each runs on its own read-only view (`ProjectStore::reader()`, a SQLite WAL snapshot) |
| a push | none while it checks the pushed history (on a read-only view); the project's state lock only to move the branch, land requests and sync locks |
| locks, coordination, `refs` | the project's state lock, for that one step (a millisecond) |
| `put_objects` (an upload) | none: the objects are decoded and checked, then stored on a connection of their own (`ProjectStore::sink()`) |
| an MCP tool | none while it runs (the state lock only to bring the workspace up to date first): each call runs on a connection of its own (`HubService::connect`), as several `hs mcp` processes do on one local store, and saves write different rows. Connections are kept for the next call |
| MCP `hs_verify` | as any tool; the verification lock in `.hs/verify` keeps runs from sharing the build tree |
| MCP `hs_build` / `hs_run` | as any tool; the build lock in `.hs/build` is held alone by a build and shared by running programs, so a build waits for them and they for it |
| MCP `hs_render` / `hs_publish` | also the project's publish lock (one at a time per project) |
| publish jobs (after a push, or scheduled) | the project's publish lock; the publish itself runs as a separate low-priority process (`hshub publish <project> --background`) |
| webhooks | the state lock to read due events; posted without it |

So one agent's edit, test run, upload, a large clone or a publish holds up neither
the project's other agents nor other projects. Agents may work on a hub project
directly over its MCP endpoint, with no local store, as freely as on a local one;
when a push moves the branch, the hub applies what the head moved by to its working
rows, and uncommitted work on anything else stays. The HTTP server has 64 workers, so agents waiting on
event long polls (up to 60 s each) leave plenty for everyone else. A pull or clone
stores each batch of objects in its own short transaction, so the client's store stays
usable by its other agents meanwhile; commits are stored last, oldest first, so a pull
cut short leaves no commit whose history is missing, and the next pull tells the hub only
about commits its refs lead to. A cached workspace (`--force-cache`) runs everything,
`hs_verify` included, under the state lock, since its store changes only through the
workspace; so does `--verify-on-push`, which runs the tests on the pushed state in the
hub's workspace without putting that state in place.

### Publishing to git ("nightly builds")

The hub can render a branch and commit it to an ordinary git repository, so GitHub
holds plain, buildable source files:

```toml
[publish]                       # in the hub project's .hs/config.toml
git_dir = "../publish-wc"      # working copy (cloned or created on first use)
remote  = "https://github.com/you/project.git"
branch  = "nightly"
on_push = true                  # publish after every accepted push
```

`hshub publish <project>` (or `hs publish` / `hs_publish` locally) renders the tree,
replaces the files in the working copy, commits with the hashstash commit messages
since the last publish and pushes. Recommended setup: publish on every verified push
to a dedicated branch such as `nightly`. For one commit per day instead, the hub
publishes on a schedule itself:

```toml
[publish]
nightly = "02:00"               # every day at this time, by the hub's clock
```

No operating-system task is needed. A run missed because the hub was off is made up
once the hub has been up for ten minutes. Keep `main` for releases you choose to
promote.

A publish with nothing to publish stops at once: when the head is the one last
published, the working copy is at its commit and every destination has that commit
(asked with `git ls-remote`), nothing is fetched, rendered or read. The hub runs each
publish job as a process of its own at low CPU, disk and memory priority, without a
window, so a large project costs the hub no memory and the machine stays responsive.

**Keeping things out of git.** Some files belong in hashstash but not on GitHub: local
settings, internal notes, scratch tools, test data. `hs gitignore add <path|glob>
--reason "..."` (MCP `hs_git_ignore`) records a rule in the namespace itself, next to
the files and test links. It is committed, pushed and pulled like code, so every agent
and the hub's publisher see the same rules, and the review pages show when they change.
Patterns work like `.gitignore`: `secrets/` or `secrets` (a folder and everything in
it), `config/local.toml`, `*.env` (no slash: matches at any depth),
`tools/**/scratch_*.py`. Publishing leaves matching files out of the git working copy,
and a file published before it was ignored is removed from the branch on the next
publish. Git history that was already pushed still has it, so rotate any secret that
was published. `hs render` still writes everything, because a local build needs it.
A namespace without rules has no `git_ignore` key, so older hashes are unchanged.

## 8a. A store as a folder

`hs browse` serves a store to the machine's own file manager (`src/web/dav.h`,
`src/ops/browse.h`; for users, [EXPLORER.md](EXPLORER.md)).

* **WebDAV, read-only.** Explorer (the WebClient service) and Finder
  (`mount_webdav`) both open a WebDAV address as a folder with nothing installed.
  The server answers `OPTIONS`, `PROPFIND` (depth 0 and 1), `GET` and `HEAD` (with
  ranges) and refuses every method that writes with 403. It is a small HTTP/1.1
  server of its own, because the hub's HTTP library does not pass `PROPFIND` through.
* **This machine only.** It binds to 127.0.0.1, and refuses a request whose `Host`
  is not this machine's own address, so a web page elsewhere cannot reach it under a
  name that resolves here.
* **Nothing on disk.** A file's bytes are rendered from the store when read; sizes
  are remembered by content hash. The store is opened read-only and reopened every
  1.5 seconds at most, so the folder follows the working state (or `--at <ref>`) and
  holds no snapshot while nobody looks.
* **Dates.** A file as it is in the last commit carries that commit's time; one
  changed since carries the time the view was taken.
* **One server per store**, started in the background without a window, on a port
  derived from the store's path (7440 to 7479), noted in a per-user state file, and
  ended after `--idle` minutes without a request.
* **`.hashstash` files.** `hs browse --export` writes a whole store as one file with
  `VACUUM INTO` (consistent while others write, no sidecar files) and removes its
  locks; `Repo::open_store_file` opens such a file. `hs browse --link` writes a
  pointer file that names the `.hs/store.db` beside it. Anything else is refused.

## 8b. Versions, and what a hub hands out

Every program knows its release, its build stamp, the system it was built for and
the store format it reads (`src/core/version.h`): `hs version`, `hshub version`, the
MCP tool `hs_version`, `GET /api/version`.

A hub hands out client programs (`src/hub/dist.h`): its own `hs` and `hshub` for its
own system, and whatever is in its `clients` folder for the others, named
`<program>-<platform>` with a `.json` beside each saying what it is
(`cmake --build <dir> --target clients` writes both).

| Address | Gives |
|---|---|
| `GET /api/version` | the hub's version and every download |
| `GET /api/update?program=&platform=&version=&build=` | whether a newer one than that is here, and how to install it |
| `GET /api/client-setup?project=&os=` | how a new machine joins: install, clone, work, push |
| `GET /install.sh`, `/install.ps1` | the install scripts, with this hub's address in them |
| `GET /download/<file>`, `<file>.sha256` | a download and its checksum |

The MCP tools `hs_update_check` and `hs_client_setup` give the same answers, so an
agent that reaches a hub can set up a local store that pushes back to it. On a
client they ask the hub of the project's `origin`. **Nothing updates by itself:** the
order is hub first, then each client checks (`hs version --check`) and runs the
install command when it wants the newer build. Versions compare by release, then by
build stamp. On macOS and Linux programs install to `/opt/hashstash/bin`, put on the
PATH by `/etc/paths.d/hashstash` or `/etc/profile.d/hashstash.sh`
([INSTALL.md](INSTALL.md)).

## 9. Commands (`hs`)

```
Available now:
hs init [name]                   create a project store in .hs/
hs migrate [--no-backup]         convert a store made by an older hashstash to the current
                                 format (keeps a copy; the project starts again from its
                                 current state as a first commit)
hs import <path> [--prefix dir]  bring in existing source code, index it, build the graphs
hs ls [prefix]                   list definitions
hs view <name>                   show a definition
hs find <text>                   search the index
hs context <name>                code, notes, context history, tests, graph, changes
hs edit <name>...                lock and open definitions in a scratch file (each section
                                 carries its lock's key; says how long the locks last)
hs edit text:<id> | top:<file> | end:<file>
                                 lock and open a text between definitions as an exact copy
hs edit <file>                   lock and open a stored file that is not split, whole
hs new <file>[:<Class>]          add a section for new code; an empty copy for a new file
                                 that is not code
hs update [-m reason]            store edits from the scratch file and the open copies
hs rm <name>                     delete a definition
hs layout <file>                 the file's rows in order: definitions and the texts between them
hs move <block>... --before <block> | --after <block> | --up[=n] | --down[=n]
                                 move blocks within their file: only their place is written
hs status                        uncommitted changes, held locks, open edits
hs diff [name] [--from r --to r] per-definition diff
hs commit -m <msg> [name...]     description required; takes the agent's own changes, or the named ones
hs log [name]                    project or per-definition history
hs history / rollback @<id>      lifecycle steps; restore without losing the latest
hs verify [--all] [-v]           policy checks and linked tests; required before push
hs show [commit]                 per-function line diffs, test summaries, reviews
hs review [commit] approve|changes|comment [-m text]
hs reviews                       review flags of recent commits
hs ui [--port 7421]              review pages and the help in the browser
hs browse [path] [--at ref]      show a store in Explorer / Finder as a read-only folder
hs browse --list | --stop | --export <file.hashstash> | --link | --register
hs version [--json] [--check [--hub url]]
                                 what this client is; whether its hub hands out a newer one
hs tests ...                     show / link / unlink / suggest / autolink / missing / summary
hs note <name> <a>-<b> <text>    comment on a region, kept beside the code
hs why <name> <text>             record origin / design / change context
hs lock / unlock / locks          lock prints the key and the seconds it lasts; if taken,
                                 queues for it and prints the delay to run (exit 5)
hs delay --retest-in <seconds> [--lock <name> --agent <a> --project <dir>]
                                 wait for a lock; returns when the time is up, or sooner
                                 once the lock is yours or free; then try again
hs work start <id> --title ... / work / work list / work done
hs req [list] / record / show / pad / next [--work build,tests,evaluate] / claim / keep / note / tests / done / run / check / reject / release / block / unblock / change / amend / drop / reopen
hs request <name> --need ... [--test-file f --test-code file] | --lock
hs request accept|decline|cancel <id> / hs requests
hs commit ... --resolves <ids>   commit that makes requested changes
hs inbox [--wait S] [--follow]   events: requests, answers, granted locks, done
hs subscribe <url> / unsubscribe webhook delivery of your events
hs key [whoami]                  the access key you present (HS_WORK_KEY / HS_ORCH_KEY)
hs key issue <work> --title ... [--scope globs] [--hours N] [--out file]
                                 orchestrator: a worker key for one work item
hs key list / hs key revoke <id> orchestrator: the project's keys
hs graph callers|callees|reach|impact|path|unused|cycles|entry
hs render [--out dir] [--at ref] generate source files
hs build [--at ref]              generate them in .hs/build/tree and run [build] command there
hs run [<name> [args...]]        start a [run] program in that tree; no name lists them
hs mcp [--channel]               MCP server over stdio; --channel pushes events
hs remote add <name> <url> / hs remotes
hs clone <url> [dir]             copy a hub project into a new local store
hs push [remote]                 verified, fast-forward push; carries locks
hs pull [remote]                 fast-forward pull; brings hub locks down
hs publish [branch]              render and commit to the [publish] git repository
hs gitignore [list] / add <pattern> --reason ... / remove <pattern>
                                 paths kept in hashstash but never published to git
hs cleanup [plan] [--path globs] [--import-ignore] [--no-unreachable] [--sizes]
                                 what a cleanup would delete from stored history
hs cleanup apply --confirm <token> -m <why> [same options] [--compact]
                                 delete exactly that, on the record (5g)
hs deletions [-n N]              who deleted what, when, why and how they were identified

Later milestones:
hs branch / switch / merge
hs fragment <name> <lines>       cut a fragment out of a large definition
```

### Hub (`hshub`)

```
hshub serve --root <dir> [--port 7420] [--token T] [--review-token R] [--cache dir] [--force-cache]
                                  HTTP sync, locks, MCP at /mcp/<project>, review pages at /ui
hshub serve ... [--clients dir] [--source url]
                                  the folder of client programs it hands out; where its source is
hshub version [--json]            what this hub is
hshub clients [--clients dir]     what it hands out
hshub create <project> --root <dir>
hshub list --root <dir>
hshub publish <project> --root <dir> [--branch b] [--background]
hshub migrate [project...] --root <dir> [--no-backup]   convert older stores (hub stopped)
hshub user add <name> --root <dir> [--password p]   someone who can sign in to the pages
hshub key orchestrator <project> --root <dir> [--days 30] [--label l]
hshub cleanup <project> [plan|apply] --root <dir> [--path globs] [--import-ignore]
                                  [--no-unreachable] [--sizes] [--confirm T --reason why --by name] [--compact]
hshub deletions <project> --root <dir> [--limit 20]
```

`tools\install-hub.ps1 [-HubDir dir]` sets up an always-on hub on Windows from a
build: it copies `hshub.exe` and `hs.exe` into `<dir>\bin` (so rebuilding never needs
the hub stopped), keeps the data in `<dir>\data`, and starts it in the background
(`start-hub.ps1` / `stop-hub.ps1` in that folder). With `-Autostart` (or
`autostart-hub.ps1` in that folder; `-Remove` takes it away) a "hashstash hub" logon
task starts it whenever you log in, as you and with no window, and starts it again if
it stops (`run-hub.ps1`; restarts are noted in `hub-restarts.log`).

The pages at `/ui/p/<project>/access` list a project's keys, create orchestrator
keys, revoke keys, and switch key protection on or off.

## 10. MCP tools

The same tool set is served by `hs mcp` (stdio, local project) and by `hshub`
(HTTP, hosted projects). Tools describe themselves, so agents need no imported skill:

`hs_version`, `hs_update_check`, `hs_client_setup`, `hs_status`, `hs_find`, `hs_list`, `hs_view`, `hs_context`, `hs_graph`, `hs_lock`,
`hs_unlock`, `hs_locks`, `hs_work`, `hs_requirements_record`, `hs_requirements`, `hs_requirement`,
`hs_requirement_claim`, `hs_requirement_note`, `hs_requirement_update`, `hs_request`, `hs_requests`,
`hs_request_respond`, `hs_inbox`, `hs_use_key`, `hs_edit_def`, `hs_add_def`, `hs_delete_def`, `hs_layout`, `hs_move`, `hs_tests`,
`hs_link_tests`, `hs_unlink_tests`, `hs_missing_tests`, `hs_note`, `hs_why`, `hs_diff`,
`hs_verify`, `hs_commit`, `hs_show`, `hs_review`, `hs_reviews`, `hs_test_summary`,
`hs_log`, `hs_history`, `hs_rollback`, `hs_render`, `hs_build`, `hs_run`, `hs_remotes`, `hs_pull`,
`hs_push`, `hs_publish`, `hs_git_ignore`, `hs_cleanup_plan`, `hs_cleanup`, `hs_deletions`.
Coming with later milestones: `hs_fragment`, `hs_merge`.

An agent with only the local MCP server can therefore do the whole cycle: edit,
verify, commit, push and pull. The hub's MCP endpoint (`POST /mcp/<project>`,
session in the `Mcp-Session-Id` header) serves the same tools against the hosted
copy, for agents that work without a local store. On a project with access keys, only
the reading tools work without an `X-HS-Key` header, and a worker key's scope is
checked against the `name`, `names` and `file` arguments. `hs_cleanup` on a hub needs
a verified orchestrator key whether or not the project requires keys, because a
deletion record must say who deleted. `hs_cleanup_plan` and `hs_deletions` only read.
`hs_cleanup_plan` and `hs_cleanup` run on a connection of their own, as `hs_verify`
does, and `hs_cleanup` also holds the project's publish lock.

Edits through MCP require a `reason`, which becomes the definition's change context.
Responses carry warnings for definitions over the review size limit and for
definitions without tests.

## 11. Implementation

* C++20, CMake, Ninja. Windows (MinGW-w64 GCC and MSVC), Linux (GCC, Clang) and
  macOS (Apple Clang; one build for Apple and Intel processors with
  `-DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"`, macOS 11 or later). The published
  source is built and tested on macOS and Linux by `.github/workflows/build.yml`.
* Libraries, all permissively licensed and fetched by CMake:
  SQLite (storage), tree-sitter with the Python, C, C++ and GDScript grammars (parsing),
  BLAKE3 (hashing), nlohmann/json (MCP and wire format), cpp-httplib (hub and sync).
* Layout:

```
src/core/      hashing, objects, canonical encoding, store (SQLite)
src/lang/      language adapters: python, c, cpp, gdscript (tree-sitter); Godot scenes
               and resources (godot.cpp)
src/ops/       import, render, edit/update, diff, merge, locks, graph, sync, reviews,
               coordination (work items, requests, events) and work (their operations)
src/mcp/       MCP protocol and tool definitions
src/cli/       hs
src/hub/       hub service, storage interfaces, SQLite backend, workspaces, access keys
src/server/    hshub (HTTP server, job worker)
src/web/       review pages (served by hs ui and hshub), sign-in and access pages (hshub),
               help pages made from docs/ (help.cpp), the folder view of a store (dav.cpp)
tools/         hub scripts for Windows (hub/, install-hub.ps1), macOS install, launch
               agent, package and Finder scripts (macos/), fetch-clients
tests/         unit tests, round-trip fixtures, smoke.sh, mcp_smoke.py, live_hub.sh, live_python.sh,
               live_access.sh, live_install.sh (a new machine joins a hub), test_platform.cpp
```

## 12. Milestones

1. **Local core, Python.** `init`, `import`, `ls`, `view`, `find`, `render` with the
   round-trip guarantee, call graph and index, `edit`/`update`, `commit`, `log`,
   `diff`, size warnings, local locks, tests per definition, verify, lifecycle
   history and rollback, notes and context. *(done)*
2. **Agents.** `hs mcp` with the full tool set *(done)*; fragments and crumbs.
3. **Hub.** `hshub` with sync, hard locks over the network and MCP over HTTP
   *(done)*; branches and merge next.
4. **C and C++.** Adapter for functions, records, namespaces, templates and
   preprocessor blocks *(done)*; header/source pairing and overloads next.
4a. **Godot.** GDScript and text scenes, resources and project settings *(done)*;
   GUT / gdUnit4 through `[tests] gdscript`.
5. **Git bridge.** Publish rendered branches to git *(done)*; incremental mirroring.
6. **Scale.** Object store, Postgres refs and locks, queue-backed workers behind the
   same interfaces.
7. **Graphical editor.** Shows the store as readable code with live graphs, edits through the same library.

### Possible additions (not scheduled)

* **Deeper Python coverage.** Track more Python code as individual definitions: module
  constants and assignments, nested functions, `if __name__ == "__main__"` blocks, type
  aliases, `@overload` groups; plus a coverage report per language showing what is
  tracked as definitions and what stays module code.
* **Python client library.** A pip-installable `hashstash` package so Python agents and
  scripts can use a hub directly (projects, locks, edits, requests, commit, push, inbox)
  without the `hs` command.
* **Python bindings.** The C++ core callable from Python: open a local store, query
  definitions and the call graph, edit and commit.
* **3D models and other binary assets.** Beyond storing them whole: split glTF
  into meshes, materials, nodes and animations (hashed like definitions, so a change
  shows as "material Body changed"); chunked storage so a small edit to a large file
  doesn't store it all again; previews and metadata (triangles, bounds, materials)
  on the review pages; exclusive locks by default, since binaries can't be merged;
  publish to git through Git LFS.
* **Hub discovery for agents.** A hub-wide MCP endpoint (`/mcp`) with tools to list and
  create projects, registered once in an agent's user-level MCP settings so every
  session finds the hub; optionally start the hub at logon.

## License

hashstash is free for noncommercial use under the PolyForm Noncommercial License 1.0.0
(`LICENSE.md`). Commercial use needs a separate license; see `LICENSING.md`.

# Working with Hashstash

Hashstash's local content-addressed store is the working source. Files emitted for CMake, Ninja, a compiler or GitHub are generated output.

## Finding and connecting to hubs

Run `hs` with no command, or `hs discover`, to list advertised Hashstash hubs on
directly connected IPv4 networks: it asks on UDP 7420 and over multicast DNS at the
same time, so it also finds hubs whose discovery port is not 7420. With
`--discovery-port <port>` it scans only that port; `--no-mdns` leaves mDNS out.
`hs discover --json` returns their hostname,
observed IP address, HTTP URL, project-list URL and per-project MCP URL template.
A hub is listed once, however many of its addresses answered: a hub on a computer
with several network adapters (Ethernet and Wi-Fi, a virtual machine switch, a VPN)
answers on each. The URL shown is the one on the network this computer reaches the
internet by, when the hub has one there; the hub's other addresses follow as
`Also at:` (`other_urls` in the JSON).
Discovery does not send credentials, select a server, clone anything or change
an existing store's `origin`.

Choose a discovered URL and project explicitly:

```powershell
hs discover
hs clone http://MY-PC:7420/myproject myproject
cd myproject
hs pull
hs mcp
```

The hostname is the server computer's name by default. Discovery also provides
an IP URL for networks where computer-name resolution is unavailable. The URL
must include the project for cloning. Other hubs, including hubs outside the
LAN, remain accessible using an explicit URL; no remote scan is performed.

`hshub serve --root <data-directory>` enables LAN discovery by default. It listens
on IPv4 interfaces (including loopback), advertises the computer's hostname and
rejects HTTP/MCP requests from outside its directly connected subnets. It checks
the actual socket peer, not forwarded headers. Discovery uses Hashstash-specific
UDP queries to subnet broadcast addresses on port 7420 and unicast replies, which
only Hashstash clients send. TCP 7420 carries the existing UI, sync API and MCP routes.

### Finding a hub without hs (multicast DNS)

The hub also announces itself over multicast DNS (mDNS, UDP 5353), the way printers
and other network devices do, so a machine with no hs installed and no port known
can find it:

| System | Command |
|---|---|
| macOS | `dns-sd -B _hashstash._tcp`, then `dns-sd -L "<name>" _hashstash._tcp` for its host and port |
| Linux | `avahi-browse -rt _hashstash._tcp` |
| Windows | any mDNS/Bonjour browser app, or `dns-sd -B _hashstash._tcp` where Apple's Bonjour service is installed |

It is announced twice: as `_hashstash._tcp`, and as `_http._tcp` so that anything
listing web pages on the network lists it too. The name is `Hashstash hub on
<computer>`, with `(port N)` added when the HTTP port is not 7420. The TXT record
carries `path=/ui`, `api=/api/version`, `version`, `auth=token|none` (whether a token
is needed; never the token), `discovery` (the UDP discovery port), `name` (the
advertised hostname) and `id` (made anew each time the hub starts, and the same in
its UDP discovery answers: by it `hs discover` knows one hub at all its addresses).

mDNS reaches the local network only:

* It is sent to 224.0.0.251, a link-local group that routers never forward.
* The hub answers only senders inside a directly connected IPv4 subnet, the same
  rule as for HTTP; a query from anywhere else gets no reply of any kind, even if
  5353 were reachable from outside.
* On Windows its firewall rule, like the others, allows `LocalSubnet` only, on
  Private and Domain networks, with no edge traversal. Unlike the others it is not
  required: a hub upgraded without administrator rights at hand starts as before,
  and its startup output says to run `hshub firewall` once as Administrator.

It shares 5353 with the machine's own responder (mDNSResponder, Avahi, the Windows
DNS client). If it cannot, the hub says `mDNS: not available` at startup and runs
on without it. Stopped with Ctrl+C or SIGTERM, it withdraws its announcement; a
hub stopped harder (or `stop-hub.ps1`, which ends the process) drops out of
browsers within two minutes, the lifetime of its records. `--no-mdns` or
`HS_HUB_NO_MDNS=1` turns it off; `--host 127.0.0.1` turns it off with the rest of
LAN discovery.

On Windows, startup automatically installs or validates firewall rules for the
exact executable and ports. Rules allow inbound traffic from `LocalSubnet` on
Private and Domain LAN/Wi-Fi networks, exclude the Public profile, and disable
edge traversal. Creating or repairing rules needs Windows administrator consent;
startup requests it through UAC once, then ordinary starts reuse the rules.
If permission is denied or setup fails, LAN startup fails. The hub neither changes
the network's trust category nor configures UPnP, NAT or router port forwarding.
On other operating systems, administrators manage their firewall separately.

Options (command-line values override environment defaults):

| Setting | Option | Environment default |
|---|---|---|
| Listen address or resolvable hostname | `--host` | `HS_HUB_HOST`, otherwise `0.0.0.0` |
| Advertised hostname | `--name` | `HS_HUB_NAME`, otherwise this computer's name |
| HTTP/MCP port | `--port` | `HS_HUB_PORT`, otherwise `7420` |
| UDP discovery port | `--discovery-port` | `HS_HUB_DISCOVERY_PORT`, otherwise `7420` |

`--host 127.0.0.1` keeps the hub on this computer and disables discovery/firewall
setup. `--no-discovery` disables the Hashstash UDP advertisement; `--no-mdns` the
multicast DNS one. `--no-elevate` fails instead of
showing UAC, for unattended services; provision rules beforehand with an elevated
`hshub firewall`. `--no-firewall` leaves firewall setup to an administrator and
retains the application subnet restriction. `--allow-remote` explicitly removes
the HTTP subnet restriction for a separately configured remote deployment; it
does not broaden the automatic Windows firewall rules or discovery scope.

One hub process per machine uses the default UDP discovery port. For an additional
process on the same machine, choose another HTTP and discovery port and scan it
with `hs discover --discovery-port <port>`. Normal multi-project hosting needs only
one process. Discovery waits 1500 ms by default (`--wait-ms`, range 100–10000).
Guest Wi-Fi, client isolation, VLAN separation or blocked broadcasts can prevent
discovery; an explicit URL remains usable wherever the network permits access.

The project MCP address is `http://<host>:<port>/mcp/<project>`. Connecting there
acts directly on the hub's project. For local edits/builds, clone the project and
use `hs mcp` in the clone. Existing hub tokens and project keys still apply;
advertisements convey no permission to read or change a project.

Local-subnet checks cannot distinguish a LAN proxy from clients it forwards.
Keep router forwarding, tunnels and reverse proxies to this hub disabled when
the intended boundary is your home LAN.

## Setting up a machine

The programs come from the hub: `curl -fsSL http://<hub host>:7420/install.sh | sh` on macOS and Linux (to `/opt/hashstash/bin`, on the PATH), or `powershell -NoProfile -ExecutionPolicy Bypass -Command "irm http://<hub host>:7420/install.ps1 | iex"` on Windows. `hs version --check` later says whether the hub hands out a newer client; nothing updates by itself. See [INSTALL.md](INSTALL.md).

A clone carries the project, not the machine's own settings. `.hs/config.toml` (test commands, with this machine's paths) and `.mcp.json` (where `hs.exe` is) are not stored, so a fresh clone has a default config and no `.mcp.json`. With the default config `hs verify` only warns "no test command for cpp" and runs no C++ test, which looks like a pass.

`tools/setup-machine.ps1` fills that in. It finds `hs.exe`, clones the project from the hub when the folder has no store yet (or points `origin` at the hub given), adds the C++ test commands to `[tests]` where they are missing, writes the `hashstash` server into `.mcp.json` (keeping other servers), and reports which build tools are missing. It only adds what is not there, so it can be run again at any time.

```
.\tools\setup-machine.ps1 -Hub http://<hub host>:7420    # clone or connect, then set up
.\tools\setup-machine.ps1                                 # set up the clone this folder holds
.\tools\setup-machine.ps1 -Check                          # report only
```

`-Agent <name>` puts `HS_AGENT` into the MCP server's entry; `-Deps <folder>` builds with dependency sources already fetched instead of downloading them. How long a lock lasts is not a machine setting: it is set on the hub's copy of the project (see below).

## Bringing an existing project to a hub

A project that was never in hashstash (a folder of source, or a clone from GitHub) goes in like this:

```
hs init <project>                  in the project's folder
hs import .                        its files, as definitions; [import] ignore in .hs/config.toml keeps paths out
hs tests autolink                  link the tests it already has to what they call
hs commit -m "Import from ..."
hs remote add origin http://<hub host>:7420/<project>      (create it on the hub first: hshub create, or the hub's page)
hs verify                          everything is new to the hub, so every test runs
hs push
```

`hs verify` has to pass before the push, and for a project with a test suite of its own that is where the work is. Tests run in a generated copy of the stored project (`.hs/verify/tree`), with the command in `[tests]` of `.hs/config.toml`:

1. **Run the tests with the project's own Python** (or build): `[tests] python = "/abs/path/.venv/bin/python -m pytest -q {tests}"`. The default, `python -m pytest`, is whatever `python` the shell finds; *No module named pytest* for every test means it is the wrong one.
2. **Install what is missing** where the tests run, as the project's own setup says.
3. **Flag the tests that are not for this machine** with the environments they should pass in: tests for another operating system (`hs tests env set "<glob>" --env windows`), and tests that need what only some machines have, such as files kept out of the store (`--env private-data`; a machine that has them declares `[tests] environments = ["private-data"]` in its `.hs/config.toml`). `--failing "<glob>"` flags the tests that failed in the run just made. Here they are then not performed, and every `hs verify` names them and says why; they run, and must pass, on a machine they are for.
4. **Record what should pass here and cannot yet**, with the reason: `hs tests known add --failing "<glob>" --reason "..."`. Not a test your change broke.
5. `hs commit`, `hs push`. The run already made counts with the new rules, so nothing runs twice.

Do them in that order: once the first two are right, what still fails is what the rules are for. They are stored with the project (`hs-test-environments.txt`, `hs-known-failures.txt`), so every machine reads the same ones. The tests a push leaves out are owed a run where they are for: the hub lists them (`hs tests pending`, the project's Owed runs page), and `hs verify` on such a machine, after `hs pull`, runs them and reports what they did. See *Tests and the environments they pass in* and *Tests known to fail* in the [manual](MANUAL.md).

A large suite takes as long in `hs verify` as it does on its own; run it where a long command is not cut off (in the background, or from a terminal).

## Editing and coordination

Where the project keeps [requirements](REQUIREMENTS.md), work starts with one: `hs req next` (`hs_requirement_claim`) gives a requirement and the piece of it that is next (build it, write the tests of its checks, or evaluate it) and locks it for you while you keep it open. Every step below renews that claim, and the commit in step 4 is recorded under it. With `[requirements] require = "block"` steps 2 to 4 are refused for an agent that holds none, and for one that holds a requirement only to evaluate it. Keep its scratch pad current (`hs req note`). Building or writing tests: commit, name the tests of each check (`hs req tests <n> <test>...`), `hs req done`, push. Evaluating (an agent that did neither): pull, `hs req run`, `hs req check <n>` for every check, then `hs req done` if all passed or `hs req reject --to build|tests|both -m "findings"`.

1. Connect a local store to its hub. Open definitions with the local MCP tools or the VS Code extension.
2. Acquire the function or fragment checkout through the hub. If another agent owns it, queue a request and wait for the grant. The hub records holders, lease expiry, waiting order and grant notifications. A whole definition overlaps its nested definitions and fragments: different agents cannot reserve both simultaneously, and queued requests wait until overlapping reservations clear. Priority comes from work items; equal-priority requests are ordered by request ID.
   Taking the checkout (`hs_lock`, `hs_editor_checkout acquire`, `hs lock`, `hs edit`) returns three things: the lock's **key**, how many seconds the lock lasts before it expires, and the **original text** as it is now. The change must be made and written within that time.
3. Save through `hs_edit_def`, `hs_editor_save` or `hs_write_blob` with the key, the original text the change is based on, and the new text. The write is refused, and nothing is stored, unless the key is the key of the caller's current lock and the original is still the stored text. The changes update the local store, not the shared source on the hub.
   From the command line the same three things are handled for you. `hs edit <name>` writes a definition into a scratch file with its key and the hash it was opened at in the section header, and `hs update` stores it. `hs edit text:<id>` (also `top:<file>`, `end:<file>`) does this for a text between definitions, and `hs edit <file>` for a stored file that is not split: each is an exact copy to change in place, with its key and the hash of the text it was copied from kept beside it. `hs update` refuses a copy whose lock is no longer the one it was opened with, or whose stored text has changed, and says how to work the change into the new text. A text between definitions may not add, remove or move definitions: new ones go in an `@hs:new` section (`hs new`).
4. Commit locally with `hs_commit {message}` or `hs commit -m "..."`. A commit takes only what its own agent wrote; with names (`hs_commit {message, names}`, `hs commit -m "..." <name>...`) only the changes the agent considers final. See [What a commit takes](#what-a-commit-takes). With a hub, the checkouts that cover the committed work are kept until the push lands, and the push releases them; `keep_locks` keeps them past the push as well. Without a hub a commit releases them.
5. Run `hs verify` locally, with the same names as the commit. It renders the state that commit takes into `.hs/verify/tree`, runs linked and affected tests, and records results against that namespace. A per-store verification lock serializes use of the generated build tree.
6. Push the verified commit with `hs push`. The hub checks ownership and verification before accepting it, then releases the checkouts the push landed the work of; the next eligible waiter is granted ownership and notified. Checkouts kept with `keep_locks` are released with `hs_unlock {all:true}`.

A checkout lasts a fixed time from the moment it is taken: `[locks] minutes` (default 5), set on the hub's copy of the project (`<hub data>/<project>/.hs/config.toml`; the hub reads it again when the file changes), or in the local store when there is no hub. Until then it stays its holder's unless released earlier. Nothing renews or extends it: not activity, not a write, not taking it again. Agents must not continue editing after losing ownership. The fixed end lets abandoned work be recovered and tells everyone waiting how long at most.

### Waiting for a checkout

A checkout runs out at the time its holder was told when taking it, and then goes to the first agent in the queue. The holder is told when someone queues (`hs_inbox`, and in the answer of its next lock or write), and has until then to write, verify, commit and push. A holder that needs more time locks again: at once while nobody is waiting, otherwise from the back of the queue.

An agent that finds a checkout taken is put in the queue and told its position, the longest it can wait (what is left on the lock, plus one lock period and claim time for each request ahead), when to look again, and a command to run:

```
hs delay --retest-in 30 --lock "calc/ops.py:add" --agent "<agent>" --project "<store>"
```

When to look again depends on the place in the queue. The agent next in line looks again after 30 seconds (`[locks] retry_seconds`), since a holder lets go as soon as its change is in; if the checkout is still held and it is still next, after 1 minute, then 2 minutes, and so on, never past the end of the lock. An agent further back looks again when the lock in the way has run its time, plus a few seconds picked at random, so that waiting agents do not all ask at once. A checkout handed to an agent waits for it until the moment it was told to look again.

`hs delay` returns when the time is up, or sooner once the lock has been handed to the agent or is free, and says to try again immediately. A lock handed over while the delay is watching is taken for the agent there and then, and its time starts; locking it again gives its key and the text. Without `--lock` the delay only waits, and a lock handed over from the queue must then be taken (lock it again) by the moment the agent was told to look again, and within `[locks] claim_seconds` (default 120) at least; otherwise it passes to the next in the queue, so an agent that queued and went away does not hold the others up. One delay is at most `[locks] max_delay` seconds (default 240); the agent keeps its place and is told the rest when it tries again. Passing `need` when locking logs the change to the holder instead and gives up the place in the queue.

### When a write is refused

| Refusal | What happened | What the agent does |
| --- | --- | --- |
| locked | Another agent holds the lock. | Run the `hs delay` command given (the time left on that lock), then lock again. |
| not locked / earlier key | The lock ran out or was released; the key is from an earlier hold. | Lock again. If others are waiting this joins the back of the queue. |
| original changed | The stored text is not the original that was sent: it was changed without the writer. | Lock again to fetch the text as it is now, find out what changed and why (`recent_changes` in the lock answer, `hs_log`, `hs_diff`, `hs_context`), merge, and write the merged version with the new key and the new original. |

In each case the earlier change is not written over the newer text; the writer merges into the text as it is at its new checkout. With a hub, `hs_lock` also says when the hub has commits the store has not pulled (`hub_ahead`): pull first, then lock again.

Import is for bringing external source into a store. Ordinary edits do not modify rendered files and import them back. C++ definitions, module glue, changed dependencies and affected callers are indexed incrementally. Rendering preserves timestamps for unchanged files, so normal build tools rebuild only what their dependency graph requires. A full reindex or render is an explicit repair operation.

### Arranging a file

A file is rows: its definitions, and the texts between them (imports, comments, blank lines, the opening and closing lines of a class). What a row holds and where it stands are stored apart. When several agents add at the same place, each addition lands and the order among them is the store's, not anyone's choice; none of them could depend on the others. An agent that wants another order moves the rows afterwards:

```
hs layout calc/ops.py                                   # the rows in order; texts are named text:<id>
hs move calc/ops.py:mul --before calc/ops.py:add        # one definition
hs move calc/ops.py:mul text:T47e71863af436ef8 --before calc/ops.py:add   # a definition and the blank lines after it
hs move calc/ops.py:Calculator.clear --up=2             # up two rows; past the first row of its class it leaves the class
```

`hs_layout {file}` and `hs_move {blocks, before | after | up | down, key, done}` are the same over MCP. A move writes only where the blocks stand, never their text, so it needs no checkout of the blocks and takes none: a block can be moved while someone else edits it. It is refused while another agent holds the class around the place, or when it would rename a definition another agent holds.

Moves are made under the **layout lock** of their file, `layout:<file>`, so two agents never rearrange one file at once. It is per file, lasts 30 seconds (`[locks] layout_seconds`), and is released by its holder as soon as the order is right:

```
hs move calc/ops.py:mul --before calc/ops.py:add        # one move: the lock is taken for the call and released
hs lock layout:calc/ops.py                              # several moves: take it; prints its key and the layout
hs move calc/ops.py:mul --before calc/ops.py:add --key <key>
hs move calc/ops.py:sub --down --key <key> --done       # the last one releases it (or: hs unlock layout:calc/ops.py)
```

While another agent holds the layout (or the whole file), a move changes nothing: the mover is put in the queue and told when to look again, as for any checkout (exit 5). Holding the layout does not stop anyone from editing the blocks or adding new ones. It does not change bytes, so a block moved to another depth keeps its indentation. It is a history step and can be rolled back.

### What a commit takes

One store can hold several agents' uncommitted changes at once: agents on one machine sharing a local store, or agents working on the hub's project directly. A commit never takes another agent's unfinished work.

* **Unit.** What is committed or left is one change: a definition's own text, a file's module-level code, a whole file (a new or deleted one, or a file that is not split into definitions), a definition's test links and notes, a git-ignore rule.
* **Whose it is.** The agent of the last step that changed it, read from the lifecycle history. `hs status` lists the changes that are not the caller's; `hs_status` returns `yours` and `not_yours`.
* **Default.** `hs commit -m "..."` takes everything the agent wrote. In a store with one agent that is the whole working state, as before.
* **Only what is final.** With names, a commit takes just those: a definition's qualified name, or a file path for everything of the agent's in that file. The rest stays in the working state, uncommitted, and keeps its checkout.
* **Verification.** `hs verify` tests the state the commit takes (the last commit plus those changes), so a push never rests on a test run that included someone else's unfinished code. Use the same names for both.
* **New code of another agent.** A change inside another agent's uncommitted class or file (a method added to their new class) cannot be committed before it. The commit says so and leaves it; it fits once theirs is committed.
* **Abandoned work.** To take over a change another agent left behind, lock it once their lock is gone (the lock shows the text as it is now), then name it in the commit. A change with no known writer is taken when named.
* **Nothing of yours.** A commit that would take nothing is refused, and the refusal lists whose the uncommitted changes are.
* **Git.** Publication writes whole files from the committed state. A commit of one definition reaches GitHub as a change to its file, without anything else that is still uncommitted in that file.

The committed state is the last commit with the taken changes applied per definition; definitions keep their identity, so history, test links and notes follow them. The working state itself is not changed by a commit.

## Hub source browser

Start at `/ui` to see the **Projects** list, then select a project to open its
overview. The project tabs (**Source**, **Commits**, **Uncommitted**, **Tests**)
show only that selected project. Its name stays visible above the page, the
current tab is highlighted, and **All projects** returns to the project list.
The list remains the entry point even when the hub hosts only one project.
Commit history has its own `/ui/p/<project>/commits` address.

Hub browsing uses a separate read-only SQLite WAL snapshot for each request,
without the project's lock. A slow page does not hold up other
page reads or project writes; each page sees a consistent committed state.
Page reads have a cooperative ten-second work budget. A timeout releases
only that request's snapshot. Actions that save data (recording a review) take
that project's lock briefly. Clones and pulls read the same way, and an agent's
test run or a publish on the hub holds up neither the project's other agents nor
other projects (DESIGN.md, "Locking inside one hub server").

Commit counts are recorded change entries (definitions, files and metadata),
not line counts. Red and green previews show removed and added lines with
three unchanged context lines. Nested definitions have their own previews;
parents display placeholders for them. The first 150 definition previews are
listed initially; **Show all** reveals the rest. Previews with at least 400
combined old/new lines start collapsed. Use the disclosure arrow to expand;
the definition name opens full code at that commit (the parent for deletions).
Very large individual diffs show an explicit preview-limit message. The Tests
page shows 200 functions per page and supports a file/function prefix filter.

Choose **Source** within a project. The folder tree and
directory listing browse the project's stored files; they do not expose the
server computer's filesystem. Direct links use
`/ui/p/<project>/source?path=src/example.cpp`.

Text files show line numbers and nested sections for stored definitions and
fragments. Click the `[+]` / `[-]` control or the section header to expand or
collapse it. Headers show the definition's first line (its signature, not the
comment above it), the region kind, a lock badge when someone holds it, a
**details** link to the definition's own page, and its line range. **Collapse
all** gives an outline; **Expand all** restores the full view. Native disclosure
controls also work with keyboard navigation.

Finding your way:

- The **Files** tree on the left stays in view; type in **Filter files** to narrow it.
- **In this file** on the right lists the file's definitions, follows where you are
  as you scroll, and has its own filter.
- The search box (press `/`) finds files by path and definitions by name; tick
  **in code too** to search the lines of every text file. Results link to the line.
- Click a line number for a link to that line (`#L120`); `#def=<name>` in an address
  opens and scrolls to a definition.
- A folder listing says how many files each folder holds and how many definitions
  each file has. **Raw** shows a file as plain text; binary files download.
- A definition's page lists what it calls as well as what calls it, and links back
  to its place in the file.

**Help** at the top of every page opens the documentation (`/ui/help`): the manual,
install and update, this guide, the design, the `hs` and `hshub` commands, the MCP
tools, the client downloads, and a search across all of it. The pages are built
into the programs, so they match the version that serves them; `hs ui` serves the
same help without a hub.

Browsing is read-only and uses the same sign-in/access rules as the other hub
pages. Binary and empty files have explicit placeholders. Text previews are
limited to 1 MiB; larger files can be viewed in a local clone. Source and path
text is escaped for display, including HTML and script content.

## VS Code

Install the VSIX built from `extensions/vscode` (a hub can hand it out from its `clients` folder: **Help > Downloads**), then run **Hashstash: Connect Local Store**. The client is found on the PATH or where the installers put it; set `hashstash.executable` for any other place.

The **Hashstash Source** tree reads directly from the store. Definitions and fragments have folding ranges, symbols and checkout actions. **Edit Stored Region** opens a virtual draft; Save writes it to the local store with checkout and base-hash checks. It does not create a material source file. **Compare Stored Region** opens VS Code's line diff for just that region, against the last commit or previous committed version.

**Show File Layout** lists a file's rows (definitions and the texts between them) in order and moves them; **Move Block Up / Down** move the region under the cursor. A move writes only a block's place and needs no checkout. **Open Help** opens the hub's help pages, **Check for Updates** says which client is in use and whether the hub hands out a newer one (it never installs anything), and **Browse Store in File Manager** runs `hs browse`.

**Hashstash Checkouts** shows holders and the ordered waiting list. **Browse Server Store** opens a read-only view of a hub project. Editing, builds and tests use the local connection.

The extension registers a local MCP server with VS Code. **Copy MCP Configuration** provides a stdio configuration for other assistants, including Claude. Each assistant gets its own identity; it edits through the same local Hashstash API and changes appear in the source view on refresh. The human editor and assistant identities therefore compete for real checkouts.

The extension is an initial integration. It provides store views, region edits, diffs, coordination and MCP access. It does not yet provide full language-server project indexing over the virtual source tree; use generated output for compilers and tools that need filesystem paths.

## GitHub publication and source parity

The hub may publish after an accepted push with `[publish] on_push=true`: event-driven publication. It can also publish once a day with `[publish] nightly = "02:00"`; the hub keeps that schedule itself (no operating-system task), makes up a run it missed while it was off, stops at once when the head is already published everywhere, and runs each publish as a separate low-priority process.

Example hub project configuration:

```toml
[publish]
git_dir = "../generated-git"
remote = "https://github.com/owner/project.git"
mirror_remote = "https://github.com/owner/project-export.git"
branch = "nightly"
alias_branches = ["main"]
on_push = true
```

Publication captures one Hashstash commit, renders its source, compares the generated bytes with the stored entries, and stages exactly that manifest. Git clean filters and line-ending settings cannot alter it. Stored `git-ignore` rules are the explicit export exclusions; a working copy's `.gitignore` does not silently omit a stored file.

The same Git commit is pushed to the primary and mirror repositories and the configured branches. Each repository's branch updates are atomic. Remote heads are reread to verify parity; success is recorded only after every destination matches. Divergent remote history is refused before publication. Generated working copies must be dedicated to publication.

Two independent GitHub repositories cannot be updated atomically together. An outage or concurrent external push can interrupt the sequence. Hashstash reports the incomplete publication and how many destinations were verified; retry `hs publish` after resolving the problem. A successful parity check describes the verified remote state at that moment. Do not edit generated mirrors independently.

For this project, the primary repository is `richapma78/hashstash` and the generated mirror is private `richapma78/hashstash-export`. Both `main` and `nightly` are publication targets. The local store remains the source for making changes.

## Keeping non-source out, and cleaning up

List what is not source in `.hs/config.toml` under `[import] ignore` (gitignore-like
patterns, `!` exceptions, may span lines). Imports skip it, and MCP imports and writes
refuse it. Content stored before the pattern was added is removed like this:

1. Remove the files from the current state: `hs rm --file <path>`. Then commit and push.
2. `hs cleanup --import-ignore` (or `--path "artifacts/**"`) shows what would be deleted,
   with a confirm token. Add `--sizes` to measure it; that is slow on a large store.
3. `hs cleanup apply --import-ignore --confirm <token> -m "why"`. Add `--compact` to
   shrink the file. The deletion is recorded with your identity: on a hub that is the
   access key (`HS_ORCH_KEY`); locally it is the declared `HS_AGENT`.
4. On the hub: MCP `hs_cleanup_plan`, then `hs_cleanup` with an orchestrator key, or
   `hshub cleanup <project> ...` on the hub machine with `--by <name>`.
5. `hs deletions` lists every deletion: who, how they were identified, when, why, and
   what.

Clean the hub before cleaning a client whose history the hub does not have yet.
Otherwise that client cannot push, and the error names the deletion.

## Diagnostics

Logging is enabled automatically for CLI commands, MCP tool calls, store updates, transaction rollbacks, verification, subprocesses, hub transport and server requests, and publication/parity checks.

- Local records: `.hs/logs/events-<process-id>.jsonl`.
- Hub request records: `<hub-data-root>/logs/events-<process-id>.jsonl`; project operation records are in that project's `.hs/logs`.
- CLI: `hs logs --limit 100` returns recent structured events and their directory.
- MCP: `hs_diagnostics {limit:100}` returns the same local diagnostics.
- VS Code: **Hashstash: Show Diagnostics** opens the Hashstash log output and retrieves recent local records. VS Code manages its extension log files.

Each operation records its name, identity where available, trace/span IDs, elapsed milliseconds, outcome and relevant hashes, paths, counts or HTTP/exit status. The same trace ID follows an editor/MCP call through local work and hub HTTP requests. Child spans retain their parent span ID. Database rollbacks record the SQLite status without replacing the original error.

Logs exclude source bodies, tool arguments, raw subprocess commands, authorization headers and credentials; known credential forms in errors are redacted. Paths and definition names remain useful diagnostic metadata. These are local diagnostic logs, not telemetry, and are outside the source export.

Each process log rotates at 2 MiB with three backups. Diagnostic retrieval returns at most 500 events from the 20 most recently modified log files. Logging failures never fail source operations.

To investigate an issue, reproduce it once, capture `hs logs --limit 100`, and follow the failing `trace_id` through the local and hub logs. The end event contains the outcome and duration; nested events identify the failing store, build, network or publishing phase.

## Legacy-byte diff previews

JSON diff and review fields retain ordinary UTF-8 text unchanged. A text field
containing invalid UTF-8 or NUL instead has an ASCII byte preview, a companion
`<field>_encoding: "escaped-bytes"`, and exact `<field>_base64` bytes. Backslashes
are doubled and non-printing/non-ASCII bytes use `\xHH`; newlines and tabs stay
readable. This applies to added/removed definitions and unified/module diffs.
The existing line budget still applies. No character set is guessed and source
objects and their hashes are not altered by presentation. Decode the base64 field
when exact diff bytes are needed.

Whole-file binary summaries (files containing NUL) still use the existing byte-count
summary before JSON formatting; the original binary remains in the store.

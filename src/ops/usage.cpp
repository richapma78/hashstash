#include "ops/usage.h"

namespace hs {

const char* hs_usage() {
  return R"USAGE(hs - hashstash, version control for AI/SI agentic coding

Project
  hs init [name]                      create a project store (.hs/) here
  hs migrate [--no-backup]            convert this project's store, made by an older hashstash, to
                                      the current format: the project starts again from its current
                                      state as a first commit (keeps a copy of the store as it was;
                                      the commits and history of before are not carried over)
  hs import <path> [--prefix dir] [--resplit]
                                      bring in existing code: split, index, graph (an
                                      unchanged file keeps its stored split; --resplit
                                      splits it anew)
  hs render [--out dir] [--at ref] [--full]
                                      generate source files (default out: ./out); only files
                                      an update touched are regenerated (--full: all of them)
  hs build [--at ref]                 generate the source files in .hs/build/tree (only changed
                                      files are rewritten) and run the [build] command of
                                      .hs/config.toml there; prints its output
  hs run [<name> [args...]]           start a program named in [run] of .hs/config.toml in that
                                      tree, as the last build left it, with these arguments
                                      (no name: list the programs)
  hs status                           uncommitted changes, locks, open edits

Browse
  hs ls [prefix]                      list definitions
  hs view <name>                      show a definition's code
  hs find <words>                     search names, signatures, docstrings
  hs context <name>                   everything about a definition: code, notes,
                                      context history, tests, callers, changes

Edit (code lives in the store; edits happen in scratch files)
  hs edit <name>...                   lock definitions and open them for editing; says how long
                                      the locks last (store your edits within that time)
  hs edit text:<id> | top:<file> | end:<file>
                                      the same for a text between definitions (includes, imports,
                                      comments, constants, module code): opened as an exact copy
                                      to change in place. hs layout <file> lists the ids; top: and
                                      end: are the text before the first and after the last
                                      definition, empty when there is none yet. A text may not
                                      add, remove or move definitions
  hs edit <file>                      the same for a stored file that is not split into
                                      definitions (a document, a build file): the whole file
  hs new <file>[:<Class>] [--after n] add a section for new code; for a file that is not code, an
                                      empty copy to write the new file in
  hs update [-m reason]               store the edits from the scratch files and the copies: each
                                      is stored only under the lock it was opened with (its key is
                                      in the section header, a copy's beside it in open.json) and
                                      if what it was opened from is still what is stored
  hs rm <name>                        delete a definition
  hs rm --file <path>...              delete whole files (or every file under a folder)
  hs layout <file>                    the file's rows in order: definitions, and the texts between
                                      them (text:<id>)
  hs move <block>... --before <block> | --after <block> | --up[=n] | --down[=n]  [-m reason]
          [--key <key>] [--done]      move blocks within their file; only where they stand is
                                      written, not their content, so no lock on them is needed.
                                      Each move is made under the layout lock of its file: taken
                                      for the one call and released, or - for several moves -
                                      taken first with hs lock layout:<file> (--key is its key,
                                      --done releases it after the last move). While another agent
                                      holds it you are queued and told when to look again (exit 5).
                                      Past the first or last row of a class a block leaves it

Review and history
  hs diff [name] [--from ref] [--to ref] [--stat]
  hs commit -m "what changed and why" [name...] [--keep-locks] [--resolves ids]
                                      commits what you wrote, never another agent's changes;
                                      with names (definitions, or a file path) only those
  hs log [name] [-n N]
  hs history [-n N]                   lifecycle steps (import, update, commit, verify...)
  hs rollback @<id>                   restore a step's state (the latest stays in history)
  hs verify [name...] [--all] [-v]    check policy and run linked tests (one line per function)
                                      on what your commit will take (the same names)
  hs show [commit]                    a commit: per-function line diffs, test summary, reviews
  hs review [commit] approve|changes|comment [-m text]
                                      record your review (a person's, or an AI's under an agent)
  hs reviews [-n N]                   review flags of recent commits
  hs ui [--port 7421] [--no-open]     review pages and the help in the browser for this project

In the file manager (a store opened like a folder; read-only, nothing is written to disk)
  hs browse [path] [--at ref] [--no-open]
                                      show a store in Explorer / Finder: path is a project folder
                                      (default: here), a store.db, or a *.hashstash file. A small
                                      server in the background serves it to this machine only; it
                                      follows the store as it changes and stops when unused
                                      (--idle=<minutes>, default 120)
  hs browse --list | --stop [path] | --stop --all
                                      what is being served; stop serving
  hs browse --export <file.hashstash> a whole copy of this store in one file (no locks), to carry
                                      or hand over; hs browse <file> opens it
  hs browse --link                    write <project>.hashstash here: something to double-click
  hs browse --register [--folders] | --unregister
                                      Windows: open *.hashstash files with hs browse (--folders: also
                                      "Browse hashstash store" in the menu of folders)

Cleanup (deleting stored history, on the record)
  hs cleanup [plan] [--path "*.npz,artifacts/**"] [--import-ignore] [--no-unreachable] [--sizes]
                                      what would be deleted: old versions of matching files
                                      and objects nothing retained refers to (reads only)
  hs cleanup apply --confirm <token> -m "why" [same options] [--compact]
                                      delete exactly what that plan listed; recorded with who
                                      ran it, how that was established, when and why
  hs deletions [-n N]                 who deleted what, when and why

Tests (many per definition)
  hs tests <name>                     linked tests and suite hash
  hs tests link <name> <test>...      link test cases to a definition
  hs tests unlink <name> <test>...
  hs tests suggest <name>             tests that call it
  hs tests autolink                   link suggested tests wherever none are linked
  hs tests missing                    definitions with no tests
  hs tests summary [prefix] [--problems]  results per function: "18/20 passed, 2 failed"
  hs tests env                        the environments tests should pass in, and this machine's. A test
                                      for another environment is not performed here, and hs verify names
                                      it and says why; a test with no flag must pass everywhere
  hs tests env set <test|glob>... --env macos,windows,linux,<name> [--reason "..."]
                                      where these tests should pass: operating systems (any of them),
                                      and names of your own for what only some machines have (all of
                                      them; a machine declares them in [tests] environments)
  hs tests env set --failing [glob...] --env ...  the tests that failed in the last hs verify
  hs tests env clear <rule>...        take flags off: those tests must pass everywhere again
  hs tests pending                    the runs pushes left out, by the environment the tests are for:
                                      each test not performed where a push was verified is owed a run
                                      where it is for. hs verify there runs them (after hs pull):
                                      passed settles it; failed marks it and tells whoever pushed
  hs tests known                      tests this project knows to fail, and why. hs verify runs them and
                                      does not count their failure; it says when one passes again
  hs tests known add <test|glob>... --reason "..." [--on macos,windows,linux]
                                      a test that should pass on this machine and cannot yet, for a
                                      reason that is not your change (for another system or missing
                                      data: hs tests env). --on: known to fail only there
  hs tests known add --failing [glob...] --reason "..."
                                      every test that failed in the last hs verify (or those of them
                                      the globs match: one reason per cause)
  hs tests known remove <rule>... | --passing     take rules off; --passing: those whose tests passed
                                      here in the last hs verify

Notes and context
  hs note <name> <from>-<to> <text>   comment on a line region (kept beside the code)
  hs note rm <name> <id>
  hs why <name> <text> [--kind origin|design|change|note] [--source ref]

Requirements (what the project was asked to do, as entries its code is built from)
  hs req [list] [--all] [--status open|claimed|implemented|blocked|dropped]
                                      the requirements and their state; whether changes need one
  hs req record --requirements <file.json | -> --prompt "..." [--author name] [--source where]
                                      record a prompt as it was given and the requirements it breaks
                                      down into: a JSON array of {title, statement, checks: [{text,
                                      tests}], brief, difficulty (1-5), difficulty_why, kind, priority,
                                      depends, scope}. Each is a work order for an agent that never
                                      saw the conversation; one too thin to work from is refused
  hs req show [id] | hs req pad [id]  one requirement in full (default: the one you hold); its pad
  A requirement is three pieces of work, each handed out on its own: build it, write the tests
  of its checks, and evaluate it - run those tests and judge every check, by an agent that
  neither built it nor wrote its tests. It is implemented when the evaluation passes.
  hs req next [--work build,tests,evaluate] [--max-difficulty N] [--min-difficulty N] [--wait S]
                                      ask for work: take the next piece that can be done (highest
                                      priority, then nearest to done, then oldest; what it depends
                                      on landed) and lock the requirement for you; prints which
                                      piece is yours, what to do, and the whole work order with the
                                      pad and commits of whoever worked on it before (exit 3: none)
  hs req claim <id> [--work ...]      take that one
  hs req keep                         renew your claim. It lasts [requirements] claim_minutes (30)
                                      and every lock, save, commit and note under it renews it; one
                                      nobody kept open lapses and goes to the next agent that asks
  hs req note <text>                  write on its scratch pad: plan, findings, what is done, what is
                                      next - what an agent with an empty context needs to carry on
  hs req tests <n> <test>...          building or writing tests: these test definitions prove check n
  hs req done [-m summary] [--no-change]
                                      your piece is finished. Building: the code is committed.
                                      Writing tests: every check names tests that are committed.
                                      Evaluating: every check passed - the requirement is implemented,
                                      with the date, who built, tested and evaluated it, and the commit
  hs req run                          evaluating: run the tests of every check now (only your own
                                      run counts; exit 1 when one does not pass)
  hs req check <n> [--evidence "..."] evaluating: check n passes (its tests passed in your run and
  hs req check <n> --fail --evidence "..."        really show it), or fails, with what you found
  hs req reject --to build|tests|both -m "findings"
                                      evaluating: it does not pass; it is handed out again to be
                                      built or tested again, with your findings on its pad
  hs req release -m "handoff"         give it up unfinished, with a note for whoever takes it next
  hs req block -m "question"          nobody can go on until a person answers
  hs req unblock <id> -m "answer"     the answer: it is open again
  hs req change [commit]              record a commit as made for the one you hold (commits made
                                      while you hold one are recorded by themselves)
  hs req amend <id> --fields <file.json> | drop <id> -m why | reopen <id> -m why
  With [requirements] require = "block" nothing is locked, saved, moved or committed by an agent
  that holds no requirement, and a hub refuses a push with a commit not recorded under one.
  [requirements] evaluator = "any" lets the agent that built it evaluate it (one-agent projects).

Locks and work items (many agents on one codebase)
  hs work start <id> --title "..." [--kind feature|bug|chore] [--priority N] [--link url]
                                      what you are working on: locks and requests carry it
  hs work [status] | list [--all] | done [id] | abandon [id]
  hs lock <name>... | hs unlock <name>... [--force] | hs locks
                                      lock prints each lock's key and how long it lasts. A name can
                                      be layout:<file>: the order of that file's blocks (hs move),
                                      held for [locks] layout_seconds (30) and released by hand as
                                      soon as the order is right. If someone else holds what you
                                      ask for you are put in the queue for it and told when to
                                      look again and the delay to run (exit 5): after 30 seconds
                                      when you are next in line, then twice as long each time you
                                      ask again, never past the end of the lock; when the lock has
                                      run its time, plus a few random seconds, when others are
                                      ahead of you. With --need the
                                      change is logged to the holder instead (exit 4). A lock lasts
                                      a fixed time ([locks] minutes) and is never renewed: commit
                                      before it runs out, or lock it again (from the back of the
                                      queue, when others are waiting)
  hs delay --retest-in <seconds> [--lock <name> [--agent <agent>] [--project <dir>]]
                                      wait for a lock: returns when the time is up - or, given the
                                      lock waited for, as soon as it is handed to you (it is taken
                                      for you then) or free - and says to try again immediately
  hs request <name> --need "..." [--test-file f --test-code file|-]
                                      someone holds it: ask them to make your change before they
                                      commit it (your tests get linked to it), instead of waiting
  hs request <name> --lock            queue for the lock instead (yours when released)
  hs request accept|decline|cancel <id> [--reason "..."]
  hs requests [--all] [--closed]
  hs commit ... --resolves 3,4        commit that makes requested changes (required while
                                      requests are open on what you commit; [work] requests)
  hs inbox [--wait S] [--peek] [--follow]
                                      your events: new requests, answers, locks handed to you,
                                      requests done (exit 3 when there is nothing)
  hs subscribe <url> | unsubscribe <url>   have the hub post your events to a webhook

Access keys (a hub project with keys refuses changes without one)
  hs key [whoami]                     which key you present (HS_WORK_KEY / HS_ORCH_KEY)
  hs key issue <work item> --title "..." [--scope "src/**,docs/*"] [--hours 24] [--label l]
                [--out file]          orchestrator: a key for one agent's work; it acts as
                                      that work item (a fresh agent with a new key carries on)
  hs key list | hs key revoke <id>    orchestrator: the project's keys
  Orchestrator keys are made by a person on the hub's pages (Access), or hshub key orchestrator.

Call graph
  hs graph callers|callees|reach|impact <name> [--depth N]
  hs graph path <from> <to>
  hs graph unused | cycles | entry

This program
  hs version [--json]                 this client's version, build, platform and store format
  hs version --check [--hub url]      ask the hub (this project's, or the one named) whether it hands
                                      out a newer client. Nothing is updated by itself: it prints
                                      the command that installs the newer one
  hs help                             this text (the hub's pages have the full manual: /ui/help)

Hub (hshub)
  hs discover [--wait-ms 1500] [--discovery-port 7420] [--no-mdns] [--json]
                                      find advertised hubs on the local network (no credentials sent):
                                      Hashstash discovery on UDP 7420 and multicast DNS; with
                                      --discovery-port, only that port is scanned. A hub is
                                      listed once; its other addresses follow as "Also at"
  hs remote add <name> <url>          e.g. hs remote add origin http://localhost:7420/myproject
  hs clone <url> [dir]                copy a hub project
  hs push [remote] [branch]           send verified commits (and your locks) to the hub
  hs pull [remote] [branch]           fast-forward from the hub (and receive its locks)
  hs publish [branch]                 render into the [publish] git working copy, commit, push
  hs gitignore [list]                 paths kept in hashstash but never published to git
  hs gitignore add <path|glob> --reason "..."   e.g. secrets/, *.env, config/local.toml
  hs gitignore remove <pattern>       (rules are committed and synced like code)
  With remote "origin" set, locks are taken on the hub too (HS_OFFLINE=1 to skip).

Agents
  hs mcp [--channel]                  MCP server over stdio for this project; --channel also
                                      pushes your events into the session (Claude Code channels)

Global options: --as <agent>   act as this agent (or set HS_AGENT)
                --json         machine-readable output
Refs: work, head, head~N, @<history id>, <commit hash prefix>
)USAGE";
}

const char* hshub_usage() {
  return R"USAGE(hshub - hashstash hub server

  hshub serve   [--root dir] [--host 0.0.0.0] [--port 7420] [--verify-on-push] [--token secret]
                [--review-token secret] [--cache dir] [--force-cache]
                [--name hostname] [--discovery-port 7420] [--no-discovery] [--no-mdns]
                [--no-firewall] [--no-elevate] [--allow-remote]
                [--clients dir] [--source url]
  hshub firewall [--port 7420] [--discovery-port 7420] [--no-discovery] [--no-mdns]
                                                         configure Windows LAN rules (Administrator)
  hshub version [--json]                                 this program's version, build and platform
  hshub clients [--clients dir] [--json]                 the client downloads this hub hands out
  hshub create  <project> [--root dir]
  hshub list    [--root dir]
  hshub migrate [project...] [--no-backup] [--root dir]  convert stores made by an older hshub to the current
                                                         format (hub stopped; keeps a copy of each). Each project
                                                         starts again from its current state as a first commit
  hshub publish <project> [--branch main] [--background] [--root dir]
                                                         --background: at low CPU, disk and memory priority
  hshub user add <name> [--password p] [--root dir]      someone who can sign in to the pages
  hshub key orchestrator <project> [--days 30] [--label l] [--root dir]
                                                         make an orchestrator key here instead
  hshub cleanup <project> [plan] [--path "*.npz,artifacts/**"] [--import-ignore] [--no-unreachable]
                [--sizes] [--root dir]                   what a cleanup would delete (reads only)
  hshub cleanup <project> apply --confirm <token> --by <name> --reason "why" [same options] [--compact]
                                                         delete it, recorded as run on the hub machine by <name>
  hshub deletions <project> [--limit 20] [--root dir]    who deleted what from stored history, when and why

Clients use http://<host>:<port>/<project> as their remote:
  hs remote add origin http://localhost:7420/myproject
Agents can use the hub's MCP endpoint directly: http://<host>:<port>/mcp/<project>
Review pages for people: http://<host>:<port>/ui     Help: http://<host>:<port>/ui/help
The hub hands out the client programs to the machines that work with it:
  macOS, Linux:  curl -fsSL http://<host>:<port>/install.sh | sh
  Windows:       powershell -NoProfile -ExecutionPolicy Bypass -Command "irm http://<host>:<port>/install.ps1 | iex"
Its own hs and hshub are handed out for its own system; builds for other systems go in the
folder "clients" beside hshub (--clients to name another), as <program>-<platform>[.exe] with
<file>.json beside each (cmake --build <dir> --target clients makes both). A machine there is
no build for builds one from --source (HS_SOURCE_URL; default: where this source is published).
GET /api/version says what this hub is and has; GET /api/update tells a client whether a newer
one is here. Nothing updates a client by itself: upgrade the hub, then each client checks
(hs version --check) and runs the install command again.
By default the hub advertises this computer's hostname on the local IPv4 network.
HTTP, MCP and discovery accept only loopback or directly connected subnet clients.
--host overrides the listen address; --name overrides the advertised hostname.
HS_HUB_HOST / HS_HUB_NAME / HS_HUB_PORT / HS_HUB_DISCOVERY_PORT are defaults for these options.
Windows firewall rules permit only LocalSubnet on Private/Domain LAN/Wi-Fi networks.
The first LAN start requests Windows administrator consent to install those rules.
--no-elevate fails instead of prompting; --no-firewall leaves rules to the administrator.
--host 127.0.0.1 disables LAN discovery and firewall setup (local-only operation).
--allow-remote explicitly disables the HTTP subnet restriction; firewall rules remain LAN-only.
It is also announced over multicast DNS (UDP 5353) as _hashstash._tcp and as _http._tcp
(path=/ui), so any Bonjour/Avahi browser finds it with no hs and no port known, e.g.
  dns-sd -B _hashstash._tcp     avahi-browse -rt _hashstash._tcp
--no-mdns (or HS_HUB_NO_MDNS=1) leaves mDNS off; if 5353 cannot be shared it stays off.
No router forwarding or UPnP is configured. Clients find local hubs with hs discover.
With --token (or HS_HUB_TOKEN), clients must send the same token (HS_TOKEN), and the
review pages ask for it once per browser.
With --review-token (or HS_HUB_REVIEW_TOKEN), recording a person's review on the pages
needs that token too, so only people you give it to can mark commits as human reviewed.
Publishing is set per project in <root>/<project>/.hs/config.toml under [publish].
--cache sets where workspaces for non-SQLite backends are kept; --force-cache uses such a
cached workspace even with SQLite, to run exactly the way a scaled hub runs.
People sign in to the pages (accounts from "hshub user add"; this machine is the root
of trust) and create orchestrator keys per project under Access. The orchestrator
issues worker keys (hs key issue); agents send theirs as X-HS-Key (HS_WORK_KEY).
A project with keys refuses changes without one; reading stays open.
Agents get their events (requests, granted locks, finished requests) from
POST /api/p/<project>/coord {"method":"events","agent":..,"after":..,"wait":seconds},
which waits up to 60 s for one, or as webhooks (hs subscribe <url>).
)USAGE";
}

}  // namespace hs

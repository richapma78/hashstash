# Working with Hashstash

Hashstash's local content-addressed store is the working source. Files emitted for CMake, Ninja, a compiler or GitHub are generated output.

## Editing and coordination

1. Connect a local store to its hub. Open definitions with the local MCP tools or the VS Code extension.
2. Acquire the function or fragment checkout through the hub. If another agent owns it, queue a request and wait for the grant. The hub records holders, lease expiry, waiting order and grant notifications. A whole definition overlaps its nested definitions and fragments: different agents cannot reserve both simultaneously, and queued requests wait until overlapping reservations clear. Priority comes from work items; equal-priority requests are ordered by request ID.
   Taking the checkout (`hs_lock`, `hs_editor_checkout acquire`, `hs lock`, `hs edit`) returns three things: the lock's **key**, how many seconds the lock lasts before it expires, and the **original text** as it is now. The change must be made and written within that time.
3. Save through `hs_edit_def`, `hs_editor_save` or `hs_write_blob` with the key, the original text the change is based on, and the new text. The write is refused, and nothing is stored, unless the key is the key of the caller's current lock and the original is still the stored text. The changes update the local store, not the shared source on the hub.
4. Commit locally with `hs_commit {message}` or `hs commit -m "..."`. With a hub, the checkouts that cover the committed work are kept until the push lands, and the push releases them; `keep_locks` keeps them past the push as well. Without a hub a commit releases them.
5. Run `hs verify` locally. It renders the chosen namespace into `.hs/verify/tree`, runs linked and affected tests, and records results against that namespace. A per-store verification lock serializes use of the generated build tree.
6. Push the verified commit with `hs push`. The hub checks ownership and verification before accepting it, then releases the checkouts the push landed the work of; the next eligible waiter is granted ownership and notified. Checkouts kept with `keep_locks` are released with `hs_unlock {all:true}`.

Local MCP activity renews the agent's leases in a batch. The VS Code MCP bridge also heartbeats while a long operation is running. Agents must not continue editing after losing ownership. Lease expiration lets abandoned work be recovered.

### Waiting for a checkout

A checkout that another agent is waiting for is **not renewed**, by activity or by taking it again. It runs out at the time its holder was last told, and then goes to the first agent in the queue. The holder is told when someone queues (`hs_inbox`, and in the answer of its next lock or write), and has until then to write, verify, commit and push.

An agent that finds a checkout taken is put in the queue and told its position, the longest it can wait (what is left on the lock, plus one lock period and claim time for each request ahead), and a command to run:

```
hs delay --retest-in 240 --lock "calc/ops.py:add" --agent "<agent>" --project "<store>"
```

`hs delay` returns when the time is up, or sooner once the lock has been handed to the agent or is free, and says to try again immediately. Without `--lock` it only waits. A lock handed over from the queue must be taken (lock it again) within `[locks] claim_seconds` (default 120); otherwise it passes to the next in the queue, so an agent that queued and went away does not hold the others up. Passing `need` when locking logs the change to the holder instead and gives up the place in the queue.

### When a write is refused

| Refusal | What happened | What the agent does |
| --- | --- | --- |
| locked | Another agent holds the lock. | Run the `hs delay` command given (the time left on that lock), then lock again. |
| not locked / earlier key | The lock ran out or was released; the key is from an earlier hold. | Lock again. If others are waiting this joins the back of the queue. |
| original changed | The stored text is not the original that was sent: it was changed without the writer. | Lock again to fetch the text as it is now, find out what changed and why (`recent_changes` in the lock answer, `hs_log`, `hs_diff`, `hs_context`), merge, and write the merged version with the new key and the new original. |

In each case the earlier change is not written over the newer text; the writer merges into the text as it is at its new checkout. With a hub, `hs_lock` also says when the hub has commits the store has not pulled (`hub_ahead`): pull first, then lock again.

Import is for bringing external source into a store. Ordinary edits do not modify rendered files and import them back. C++ definitions, module glue, changed dependencies and affected callers are indexed incrementally. Rendering preserves timestamps for unchanged files, so normal build tools rebuild only what their dependency graph requires. A full reindex or render is an explicit repair operation.

## VS Code

Install the VSIX built from `extensions/vscode`, then run **Hashstash: Connect Local Store**. Set `hashstash.executable` if the client is not on PATH.

The **Hashstash Source** tree reads directly from the store. Definitions and fragments have folding ranges, symbols and checkout actions. **Edit Stored Region** opens a virtual draft; Save writes it to the local store with checkout and base-hash checks. It does not create a material source file. **Compare Stored Region** opens VS Code's line diff for just that region, against the last commit or previous committed version.

**Hashstash Checkouts** shows holders and the ordered waiting list. **Browse Server Store** opens a read-only view of a hub project. Editing, builds and tests use the local connection.

The extension registers a local MCP server with VS Code. **Copy MCP Configuration** provides a stdio configuration for other assistants, including Claude. Each assistant gets its own identity; it edits through the same local Hashstash API and changes appear in the source view on refresh. The human editor and assistant identities therefore compete for real checkouts.

The extension is an initial integration. It provides store views, region edits, diffs, coordination and MCP access. It does not yet provide full language-server project indexing over the virtual source tree; use generated output for compilers and tools that need filesystem paths.

## GitHub publication and source parity

The hub may publish after an accepted push with `[publish] on_push=true`. This is event-driven publication, not a nightly scheduled task.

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

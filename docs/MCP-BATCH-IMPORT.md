# Bounded MCP batch import

`hs_import_files` accepts 1-1000 external file payloads and a change reason.
Each entry has file, base, content and encoding (utf8 or canonical base64).
Aggregate decoded bytes are limited to64MiB; paths and reasons are bounded.
This complements the existing single-file256MiB endpoint. Ordinary source edits
still use stored-region edits. No caller-selected server filesystem is read.

Validate every payload, duplicate/path collision and optimistic base before
acquiring checkouts. Acquire whole-file ownership with existing coordination;
keep successful batch checkouts for review/commit. On failure release only
newly acquired checkouts, preserving prior ownership and other agents' locks.
Distributed transport failure can leave a remote lease until expiry, as with
existing coordination; it cannot authorize overwriting another owner.

Store all files with the existing parser/byte pipeline in one transaction,
fix lineage once and update/index the namespace once. Recheck bases within the
transaction. Failure must not expose a partial namespace. Return compact file
hash/kind/byte receipts and the resulting namespace, never full artifact bodies.

Verification: mixed parsed/text/binary roundtrip through MCP; exact render;
stale base and invalid late-entry rollback; duplicate/traversal/noncanonical
base64 rejection; checkout conflict and ownership-preserving cleanup;1000file
and64MiB boundaries; single history entry. Test canonical and isolated legacy
compatible builds before applying batches to the simulation store. Preserve
the original runtime and avoid silently migrating stores or replacing the hub.


## Recorded validation (2026-12-07)

The canonical-source build and an isolated compatibility build each pass the
four new cases (118 assertions) and the full C++ suite (585 assertions). An
initial test-only string/JSON comparison failed compilation; explicit string
extraction corrected it without changing the endpoint. Failed build logs remain
retained with the integration evidence.

A separate stdio MCP run imported 1,000 real recorded-frame/source files,
30,156,934 decoded bytes, in 1.565 seconds. Rendering took 1.118 seconds; SHA256
matched every original byte. Stale-base rejection preserved the namespace.
Both isolated builds advertise store format 4, as does the authoritative source
at this base revision. The canonical development store is format 6 and still
uses its existing compatible client; no runtime is globally replaced or store
format silently migrated. The format-4 compatibility client is for the existing
simulation store. This feature does not claim a general format migration.

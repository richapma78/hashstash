# Hashstash store navigation and portability requirements

Status: implementation backlog for the Hashstash project agent. Captured from user discussion on 2026-12-06 and explicitly handed off to this project. No feature implementation has been performed by the Boneyard agent. This is the authoritative requirements location; the earlier Boneyard copy is historical context.

Implementation work item: HS-EXPLORER-PORTABLE-1. Start with an Explorer navigation/breadcrumb feasibility prototype, then implement store recognition and editor routing in reviewed increments. Portable-store backend architecture remains a design decision, not a requirement to split the existing database immediately.

## Explorer entry and breadcrumbs

The primary entry is the actual store file in its normal filesystem location. Double-clicking a recognized Hashstash store enters its virtual folder/file hierarchy, like opening a ZIP archive. A separate Hashstash navigation root may be a convenience, but must not be required.

Inside a store the intended breadcrumb is:

    ... > Boneyard.hashstash > godot > modules > uikit

The leading ellipsis collapses the physical containing path. Clicking it returns to the real directory from which the user entered, with the store selected. Hovering it reveals that physical path. Clicking the store breadcrumb returns to its internal root; following breadcrumbs navigate internal folders. Back/Forward retains navigation across entering and leaving the store.

The precise ellipsis rendering and click behavior must be prototyped against Windows Explorer namespace-extension limitations before claiming it is supported. Record any platform limitation and review the alternative with the user. The extension shown above is illustrative, not a finalized format choice.

## Virtual paths and editor activation

Visible internal paths are store-relative. They must not be treated as a physical path formed by concatenating the database filename and every internal folder. Use stable store/document identifiers for editor activation and identity, keeping friendly path display separate. A URI scheme is a proposed transport, not an implemented interface.

Opening an internal file selects a locally supported native application or IDE addon according to the internal file extension/type. The addon reads and edits through Hashstash; the lightweight local service handles checkouts, keys, check-ins and notifications. Browsing alone does not take an editing lock. Preserve fragment-exclusive editing and the existing waiting queue.

Browsing must not render files into the container's parent directory. Physical exports/build outputs use an explicit destination. Ordinary applications without native support need a managed compatibility path; Explorer virtual folders alone do not provide a filesystem path usable by every application. Validate physical output paths for the target applications rather than assuming Windows long-path support makes all tools compatible.

## Store recognition and compatibility

Introduce a distinct Hashstash store extension instead of generic .db. Candidate extensions discussed: .hashstash and .hsdb; final choice remains open. .hs was also proposed but overlaps the current metadata directory name and Haskell source naming.

Validate format identity and supported schema even for the new extension. Retain legacy store.db compatibility. Inspect legacy .db contents read-only when explicitly opening/browsing with Hashstash; databases that do not match must not appear as navigable Hashstash stores. Do not broadly take over unrelated database file associations. Do not rename existing stores until the loader/migration supports both formats.

## Portability direction and unresolved architecture

User intent: a movable store/document can carry its contents and revision history, be browsed through the OS, and return to a project after independent changes. A database per logical file was raised as a possibility; it is not a selected backend architecture.

Proposed first step: portable document containers with permanent document IDs, fragments, history, recorded base revision, dependency/test references, type manifest and origin information, while retaining project-level coordination and multi-document commits. Containers may hold one or multiple related documents. This proposal needs review by the Hashstash owner.

Connected editing must retain authoritative checkout keys and waiting queues. Copying a store must not duplicate exclusive editing authority. Detached editing, if supported, creates an explicit independent history and requires reconciliation on return. Compare base, returned and current revisions: update directly if only one changed; combine nonoverlapping fragment changes; preserve both histories and request reconciliation for same-fragment divergence. Integration acquires current checkout authority and does not invalidate another editor's active checkout. Verification results remain tied to the revisions/dependencies tested; combined results need appropriate verification.

Use a consistent database snapshot/export operation for portable copies, not a raw copy of a live SQLite database that may depend on WAL sidecars. Decide self-contained packaging of configuration and dependencies before promising arbitrary copies are standalone.

## Current implementation facts

The project and hub stores use SQLite. The loader currently expects <project-root>/.hs/store.db.

The renderer combines the selected output root with stored relative file paths. Rendering to <project-root> places output above the .hs directory by explicit destination choice, not by internal parent-directory traversal. CLI hs render defaults to out unless --out selects another destination.

## Acceptance checks for future implementation

- Enter a recognized store through its actual filesystem location and browse nested folders.
- Leading ellipsis returns to the original containing directory and selects the store; store breadcrumb returns to internal root.
- Back/Forward works across the container boundary; deep virtual navigation does not become a long physical filename.
- Opening internal file types routes to compatible addons and preserves Hashstash edit authority.
- Invalid/unrelated .db files are rejected as stores without modification; old stores remain usable.
- Browsing produces no source exports; explicit exports validate destination/path compatibility.
- Portable copies retain identity/history, cannot clone editing authority, and reconcile without losing either history.

## Windows implementation references

- File-backed namespace navigation: https://learn.microsoft.com/en-us/windows/win32/shell/how-to-display-a-rooted-view-of-a-file
- Shell item identities: https://learn.microsoft.com/windows/win32/shell/namespace-intro
- Physical path limitations: https://learn.microsoft.com/en-us/windows/win32/fileio/maximum-file-path-limitation

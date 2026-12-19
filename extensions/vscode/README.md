# Hashstash for Visual Studio Code

Browse and edit code directly in a local Hashstash store, with read-only browsing of shared server stores.

## Use

1. Install the VSIX and a current `hs` client (0.2.0 or later). The client is found on the PATH, or where the installers put it (`/opt/hashstash/bin` on macOS and Linux, `%LOCALAPPDATA%\Programs\hashstash\bin` on Windows); set `hashstash.executable` for any other place.
2. Run **Hashstash: Connect Local Store** and choose the project containing `.hs`.
3. Open a stored file in **Hashstash Source**. Use its folding ranges, symbols and region actions to navigate.
4. Choose **Edit Stored Region**. A hub checkout is required; queue and wait if another agent owns it. Save writes the virtual draft into the local store.
5. Use **Compare Stored Region** for a line diff of one function or fragment.
6. Commit locally, verify, push the verified commit, then release finished checkouts.

## Arranging a file

A file is a list of rows: its definitions and the texts between them. **Hashstash: Show File Layout** lists them in order; pick a row to go to it or to move it up, down, before or after another row. **Move Block Up** and **Move Block Down** move the region under the cursor. A move writes only where a block stands, never its text, so it needs no checkout. Each move is made under the file's short layout lock, which the store takes and releases by itself; while another agent is arranging the same file nothing moves, and a message says who holds the layout and when to try again.

## Help, versions and the file manager

- **Hashstash: Open Help** opens the help pages of the hub this store pushes to (the manual, the commands, the MCP tools, the downloads).
- **Hashstash: Check for Updates** says which `hs` client is in use and asks the hub whether it hands out a newer one. Nothing is updated by itself: when there is one, the install command is offered to copy.
- **Hashstash: Browse Store in File Manager** shows the store in Explorer or Finder as a read-only folder (`hs browse`).

The **Hashstash Checkouts** view shows current holders and the ordered waiting list. Source views refresh after changes from another MCP client.

## AI assistants

The extension contributes a local MCP server to VS Code. **Hashstash: Copy MCP Configuration** produces configuration for other MCP clients. The bridge gives each assistant a separate identity. A checkout lasts a fixed time and is never renewed. Assistants must edit through Hashstash tools; builds consume generated files.

## Server browsing

**Hashstash: Browse Server Store** accepts an endpoint such as `http://localhost:7420/mcp/project`. Use **Set Server Access Credentials** for protected hubs; credentials live in VS Code SecretStorage. Server views are read-only. Connect a local store for changes and tests.

## Diagnostics

**Hashstash: Show Diagnostics** opens structured client logs and recent local store events. Trace IDs connect editor actions with local and hub operation logs. Source text and credentials are excluded.

## Development

Run `node --test test/client.test.js test/store.test.js` with `HS_TEST_BIN` pointing to a built client. The VS Code extension-host suite is `test/vscode.test.js`, run in a window and profile of its own by `node test/run-ui.js` (set `VSCODE_EXECUTABLE`); it checks live MCP refresh, folding, region diffs, virtual saves, waiting lists, file layout and moves, the version, and the read-only folder view. Set `HS_TEST_HUB` for server-view coverage.

Package with `npx @vscode/vsce package --no-dependencies`. The extension has no runtime npm dependencies. Full virtual-project language-server indexing is not yet provided.

See [the workflow guide](https://github.com/richapma78/hashstash/blob/main/docs/WORKFLOW.md) for the store, checkout, verification and publication model.

License: PolyForm Noncommercial 1.0.0; see LICENSE. Commercial use requires separate permission.

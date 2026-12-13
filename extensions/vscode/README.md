# Hashstash for Visual Studio Code

Browse and edit code directly in a local Hashstash store, with read-only browsing of shared server stores.

## Use

1. Install the VSIX and a current `hs` client. Set `hashstash.executable` if needed.
2. Run **Hashstash: Connect Local Store** and choose the project containing `.hs`.
3. Open a stored file in **Hashstash Source**. Use its folding ranges, symbols and region actions to navigate.
4. Choose **Edit Stored Region**. A hub checkout is required; queue and wait if another agent owns it. Save writes the virtual draft into the local store.
5. Use **Compare Stored Region** for a line diff of one function or fragment.
6. Commit locally, verify, push the verified commit, then release finished checkouts.

The **Hashstash Checkouts** view shows current holders and the ordered waiting list. Source views refresh after changes from another MCP client.

## AI assistants

The extension contributes a local MCP server to VS Code. **Hashstash: Copy MCP Configuration** produces configuration for other MCP clients. The bridge gives each assistant a separate identity. A checkout lasts a fixed time and is never renewed. Assistants must edit through Hashstash tools; builds consume generated files.

## Server browsing

**Hashstash: Browse Server Store** accepts an endpoint such as `http://localhost:7420/mcp/project`. Use **Set Server Access Credentials** for protected hubs; credentials live in VS Code SecretStorage. Server views are read-only. Connect a local store for changes and tests.

## Diagnostics

**Hashstash: Show Diagnostics** opens structured client logs and recent local store events. Trace IDs connect editor actions with local and hub operation logs. Source text and credentials are excluded.

## Development

Run `node --test test/client.test.js test/store.test.js` with `HS_TEST_BIN` pointing to a built client. The VS Code extension-host suite is `test/vscode.test.js`; it checks live MCP refresh, folding, region diffs, virtual saves and waiting lists. Set `HS_TEST_HUB` for server-view coverage.

Package with `npx @vscode/vsce package --no-dependencies`. The extension has no runtime npm dependencies. Full virtual-project language-server indexing is not yet provided.

See [the workflow guide](https://github.com/richapma78/hashstash/blob/main/docs/WORKFLOW.md) for the store, checkout, verification and publication model.

License: PolyForm Noncommercial 1.0.0; see LICENSE. Commercial use requires separate permission.

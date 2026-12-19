# A store in the file manager

A hashstash project has no folder of source files: the code is in the store. `hs
browse` shows a store in Windows Explorer or the macOS Finder as an ordinary folder
you can walk through, open files from, search and copy out of.

```sh
hs browse                 # the project you are in
hs browse <folder>        # a project folder (or any folder inside one)
hs browse <file>          # a .hashstash file, or a store.db
```

The folder is **read-only**, and nothing is written to disk: each file is generated
from the store at the moment it is read. It shows the store as it is now, including
uncommitted work, and follows it as agents change it. Code is changed through
hashstash, where locks apply; the folder refuses every attempt to write.

## How it works

`hs browse` starts a small server in the background that speaks WebDAV, the
protocol both Explorer and Finder can open as a folder with nothing extra installed.
It listens only on this machine's own address (`127.0.0.1`), refuses requests that
arrive under any other name, and opens the store read-only.

| System | What opens |
|---|---|
| Windows | Explorer at `\\127.0.0.1@<port>\<project>` (through Windows' built-in WebDAV client, the *WebClient* service, which Windows starts when asked) |
| macOS | The store is mounted with `mount_webdav` under `~/Library/Application Support/Hashstash/mounts/` and opened in Finder |
| Linux | `dav://127.0.0.1:<port>/<project>/` in the file manager, where it supports WebDAV |

The address is printed, and it also opens in a browser as a plain listing.

A store keeps the same port from one time to the next when it can, so a pinned
folder or a window left open works again later. The server ends by itself after two
hours without a request (`--idle=<minutes>` to change; `0` for never).

| Command | What it does |
|---|---|
| `hs browse --list` | Stores being served, and where |
| `hs browse --stop` | Stop serving this project (`--stop --all`: every one) |
| `hs browse --no-open` | Start serving, open nothing |
| `hs browse --at head` | Show the last commit instead of the working state (`head~2`, or a commit, also work) |

## One file to carry around

```sh
hs browse --export project.hashstash
```

writes the whole store to one file: a consistent copy taken while others keep
working, with no locks in it. Carry it, back it up or hand it over; `hs browse
project.hashstash` opens it as a folder like any other store. The copy is for
looking. It cannot be used to change the project it came from: editing rights stay
with the original and its hub.

`hs browse --link` writes a tiny `<project>.hashstash` file into a project folder.
It only points at the store beside it, and gives you something to double-click.

A file that is not a hashstash store of the current format is refused, with a
message that says why.

## Opening stores by double-click

### Windows

```
hs browse --register            # *.hashstash files open in Explorer as folders
hs browse --register --folders  # also: right-click a project folder → "Browse hashstash store"
hs browse --unregister          # take it back
```

This is set for your user only and needs no administrator rights. No terminal
window appears when a store is opened this way; a message box tells you if it could
not be opened.

### macOS

```sh
/opt/hashstash/share/hashstash/macos/register-browser.sh
```

makes a small application, `~/Applications/Hashstash.app`. Double-click a
`.hashstash` file, or drop a project folder on the application, and the store
opens in Finder. `register-browser.sh --remove` takes it away.

## When it does not open

| What happens | Why, and what to do |
|---|---|
| Explorer: *Windows cannot access* `\\127.0.0.1@…` | The WebClient service is disabled. Open `services.msc`, set **WebClient** to *Manual* and start it. Until then, open the printed `http://127.0.0.1:<port>/…` address in a browser |
| Explorer is slow the first time | Windows is starting the WebClient service; later opens are immediate |
| Explorer refuses to open a large file | Windows limits files read over WebDAV to about 50 MB. Use `hs render` to write real files |
| Finder: *the operation can't be completed* | Run `hs browse --stop` and try again; an old mount of the same store was left behind |
| A file's date looks recent | Files unchanged since the last commit carry that commit's time; files changed since carry the time they were last looked at |
| You need to change something | Use hashstash: `hs edit`, the MCP tools, or the VS Code extension |

## What was asked of it

The requirements this was built to are in
[EXPLORER-PORTABLE-STORES.md](EXPLORER-PORTABLE-STORES.md).

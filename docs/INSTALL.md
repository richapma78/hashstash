# Install and update

Hashstash is two programs: `hs`, the client, and `hshub`, the hub. Every machine
that works on a project needs `hs`. One machine runs `hshub`.

There are two ways to get them:

* **From a hub** — the usual way for a client. A running hub hands out the client
  for each system it has a build for, with a one-line install command. The client
  then also takes its updates from that hub.
* **From the source** — the way to set up the first hub, or a machine the hub has
  no build for.

| System | Programs are put in | How they get on the PATH |
|---|---|---|
| macOS | `/opt/hashstash/bin` | `/etc/paths.d/hashstash` (one line; every new terminal picks it up) |
| Linux | `/opt/hashstash/bin` | `/etc/profile.d/hashstash.sh` |
| Windows | `%LOCALAPPDATA%\Programs\hashstash\bin` | your user PATH |

## From a hub

Replace `HUB` with the hub's address, for example `http://studio.local:7420`.
The same commands are shown, ready to copy, on the hub's **Help → Downloads** page,
and an agent gets them from the MCP tool `hs_client_setup`.

### macOS and Linux

```sh
curl -fsSL HUB/install.sh | sh
```

It downloads the client for your system and processor, checks it against the
checksum the hub gives, puts it in `/opt/hashstash/bin` and puts that folder on the
PATH. Writing to `/opt` needs the administrator password once.

| Variant | Command |
|---|---|
| Also the hub program | `curl -fsSL HUB/install.sh \| sh -s -- --hub` |
| Into your home folder, never asking for a password | `curl -fsSL HUB/install.sh \| sh -s -- --user` (installs to `~/opt/hashstash`, adds it to your shell profile) |
| Somewhere else | `curl -fsSL HUB/install.sh \| HS_PREFIX=/some/folder sh` |
| Leave the PATH alone | add `HS_NO_PATH=1` before `sh` |

On a Mac the script also takes the "downloaded from the internet" mark off the
programs and, if they are not signed, signs them for that Mac, so they start without
a warning. If the hub has no build for your system, the script builds one from the
source instead; that needs `git` and `cmake` (on a Mac: `xcode-select --install`,
and CMake from cmake.org or `brew install cmake`).

### Windows

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -Command "irm HUB/install.ps1 | iex"
```

It needs no administrator rights. Set `HS_PREFIX` to choose another folder,
`HS_WITH_HUB=1` to take `hshub.exe` too, `HS_NO_PATH=1` to leave the PATH alone.

### Then

Open a new terminal (so the PATH is read again) and:

```sh
hs version
hs clone HUB/<project> <folder>      # a local store of a project on that hub
cd <folder>
hs status
```

Set `HS_AGENT` to a name for whoever is working (a person or an agent) before
changing anything; locks and commits are recorded under it.

## From the source

### macOS

You need the Xcode command line tools (`xcode-select --install`) and CMake 3.20 or
later. In a copy of the source:

```sh
sh tools/macos/install.sh
```

That builds `hs` and `hshub`, installs them to `/opt/hashstash` and writes
`/etc/paths.d/hashstash`. Everything else the build needs it downloads itself.

| Variant | Command |
|---|---|
| One build that runs on both Apple and Intel Macs | `sh tools/macos/install.sh --universal` |
| Also keep a hub running from your login | `sh tools/macos/install.sh --hub` |
| Only build, install nothing | `sh tools/macos/install.sh --build-only` (the programs are in `build-macos/` and run from there as they are) |
| An installer package (`.pkg`) to give to other Macs | `sh tools/macos/make-pkg.sh build-macos` |
| Remove it all again | `sh tools/macos/uninstall.sh` (projects and hub data are left alone) |

Or by hand, which is all the script does:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
sudo cmake --install build                       # to /opt/hashstash
echo /opt/hashstash/bin | sudo tee /etc/paths.d/hashstash
```

The package is unsigned unless you give `make-pkg.sh` an Apple developer identity
(`HS_CODESIGN_IDENTITY`, `HS_PKGSIGN_IDENTITY`, `HS_NOTARY_PROFILE`). An unsigned
package opens with a right-click and **Open**.

### Linux

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
sudo cmake --install build                       # to /opt/hashstash
echo 'export PATH="$PATH:/opt/hashstash/bin"' | sudo tee /etc/profile.d/hashstash.sh
```

### Windows

With CMake, Ninja and a C++20 compiler (MinGW-w64 or Visual Studio):

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
.\tools\install-hub.ps1            # an always-on hub in C:\Projects\hashstash-hub
```

## Running a hub

A hub is `hshub serve --root <data folder>`. It listens on port 7420, answers the
machines on its local network, and shows its pages at `http://<machine>:7420/ui`.

```sh
hshub create myproject --root <data folder>     # a first project
hshub user add <your name> --root <data folder> # someone who can sign in to the pages
```

### macOS: a hub that starts when you log in

```sh
/opt/hashstash/share/hashstash/macos/hub-service.sh install
```

This is the macOS way of keeping a program running: a *launch agent* of your own
user. It starts at login, is started again if it stops, and runs as you, so
publishing to git uses your own credentials.

| | |
|---|---|
| The agent | `~/Library/LaunchAgents/com.hashstash.hub.plist` |
| The hub's data | `~/Library/Application Support/Hashstash/hub` (`--root <folder>` to choose) |
| The log | `~/Library/Logs/Hashstash/hub.log` |
| Control | `hub-service.sh start`, `stop`, `restart`, `status`, `logs`, `uninstall` |
| Options | `--port 7420`, `--host 127.0.0.1` (this Mac only), `--name <hostname>` |

The first time a hub accepts connections from other machines, macOS asks whether
`hshub` may receive incoming connections: allow it.

### Windows: an always-on hub

`tools\install-hub.ps1` copies the programs to `<hub folder>\bin`, keeps the data
in `<hub folder>\data` and starts the hub with no window. `start-hub.ps1` and
`stop-hub.ps1` in that folder control it; `-Autostart` starts it at every login.

### Linux

Run `hshub serve --root <data folder>` under whatever keeps services running on the
machine (a systemd user unit, for example).

## What a hub hands out

A hub always hands out its own `hs` and `hshub` for the system it runs on. For other
systems, put builds in a folder named `clients` beside the hub program (or name
another folder with `--clients <dir>`):

```
clients/
  hs-macos-universal            hs-macos-universal.json
  hshub-macos-universal         hshub-macos-universal.json
  hs-linux-x64                  hs-linux-x64.json
  hashstash-0.2.0-macos-universal.pkg
```

Each program is named `<program>-<platform>` (`windows-x64`, `macos-arm64`,
`macos-x64`, `macos-universal`, `linux-x64`), with a small `.json` file beside it
saying what version it is. Any build makes both with:

```sh
cmake --build build --target clients      # writes build/clients/
```

The published source builds on macOS and Linux automatically (GitHub Actions) and
keeps the results; `tools/fetch-clients.ps1` (Windows) or `tools/fetch-clients.sh`
brings the latest ones into a hub's `clients` folder. Other files put there — the
macOS package, the VS Code extension — are offered as they are.

`hshub clients` lists what a hub hands out; so does its **Help → Downloads** page
and `GET /api/version`. A hub notices new files without a restart.

## Updating

Updates go from the hub outwards, and nothing updates by itself:

1. **Upgrade the hub.** Stop it, replace `hs` and `hshub`, refresh its `clients`
   folder, start it.
2. **Each client checks.** `hs version --check` asks the hub its project pushes to
   (or `--hub <address>`) and says whether a newer client is there. Agents call
   the MCP tool `hs_update_check`.
3. **Update the client** by running the install command again — the check prints
   it. It replaces the programs and touches nothing else. A running program keeps
   the file it started from, so nothing needs stopping.

`hs version` and `hshub version` say what is installed (`--json` for a program to
read). A client newer than its hub is fine: the check says the hub is older.

When a new version changes the store format, each store is converted once with
`hs migrate` (`hshub migrate` on the hub, while it is stopped). The programs say so
when it is needed, and keep a copy of the old file.

## Removing

| System | How |
|---|---|
| macOS | `sh tools/macos/uninstall.sh`, or `/opt/hashstash/share/hashstash/macos/uninstall.sh` |
| Linux | `sudo rm -rf /opt/hashstash /etc/profile.d/hashstash.sh` |
| Windows | delete `%LOCALAPPDATA%\Programs\hashstash` and take its `bin` folder out of your user PATH |

Projects, stores and a hub's data are never removed by these.

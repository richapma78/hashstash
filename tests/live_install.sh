#!/bin/sh
# Live test of how a new machine joins a hub (macOS and Linux): a hub that
# hands out this build's programs, the install script it serves, the version
# and update checks, then clone, change and push back with the installed
# client, and the read-only folder view of the clone (hs browse).
#
#   tests/live_install.sh <build folder> [<work folder>]
#
# The build folder needs hs, hshub and clients/ (cmake --build <dir> --target
# clients). Nothing is installed outside the work folder and no PATH is
# changed. Exit code: the number of failed checks.
set -u
BUILD=$(cd "$1" && pwd)
WORK="${2:-${TMPDIR:-/tmp}/hashstash-live-install}"
PORT="${HS_TEST_PORT:-7437}"
URL="http://127.0.0.1:$PORT"
failed=0
ok() { printf '  ok    %s\n' "$1"; }
bad() { printf '  FAIL  %s\n' "$1"; failed=$((failed + 1)); }
check() { if eval "$2" >/dev/null 2>&1; then ok "$1"; else bad "$1"; fi; }
has() { printf '%s' "$1" | grep -qF -- "$2"; }

rm -rf "$WORK"
mkdir -p "$WORK/data" "$WORK/home"
WORK=$(cd "$WORK" && pwd)
[ -x "$BUILD/hs" ] && [ -x "$BUILD/hshub" ] && [ -d "$BUILD/clients" ] || { echo "no hs, hshub and clients/ in $BUILD"; exit 99; }

echo "=== a hub that hands out this build"
"$BUILD/hshub" create demo --root "$WORK/data" >/dev/null 2>&1
"$BUILD/hshub" serve --root "$WORK/data" --host 127.0.0.1 --port "$PORT" --clients "$BUILD/clients" >"$WORK/hub.log" 2>&1 &
HUB_PID=$!
trap 'kill $HUB_PID 2>/dev/null; "$WORK/opt/bin/hs" browse --stop --all >/dev/null 2>&1' EXIT INT TERM
i=0
while [ $i -lt 50 ] && ! curl -fs "$URL/api/version" >/dev/null 2>&1; do sleep 0.2; i=$((i + 1)); done
version=$(curl -fs "$URL/api/version")
check "the hub answers /api/version" 'has "$version" "\"version\""'
check "it lists downloads for this build" 'has "$version" "/download/hs-"'
check "the help pages are served" 'curl -fs "$URL/ui/help/manual" | grep -q "</html>"'
check "the install page is served" 'curl -fs "$URL/ui/help/install" | grep -q "/opt/hashstash"'
setup=$(curl -fs "$URL/api/client-setup?project=demo")
check "client setup names the install script" 'has "$setup" "$URL/install.sh"'
check "client setup names the project to clone" 'has "$setup" "$URL/demo"'

echo "=== the install script, into a folder of its own"
curl -fsSL "$URL/install.sh" -o "$WORK/install.sh"
check "the script is valid sh" 'sh -n "$WORK/install.sh"'
HOME="$WORK/home" HS_NO_PATH=1 HS_PREFIX="$WORK/opt" sh "$WORK/install.sh" --hub >"$WORK/install.log" 2>&1
check "the install script succeeds" '[ $? -eq 0 ]'
[ -x "$WORK/opt/bin/hs" ] || { cat "$WORK/install.log"; }
HS="$WORK/opt/bin/hs"
check "hs is installed and runs" '"$HS" version | grep -q "store format"'
check "hshub is installed and runs" '"$WORK/opt/bin/hshub" version | grep -q "store format"'
# The same build, not necessarily the same bytes: on a Mac the script signs an unsigned program for that Mac.
check "the installed hs is the build the hub hands out" '[ "$("$HS" version)" = "$("$BUILD/hs" version)" ]'
check "no PATH file was written (HS_NO_PATH)" '! grep -rqs "$WORK/opt" "$WORK/home"'
HOME="$WORK/home" HS_NO_PATH=1 HS_PREFIX="$WORK/opt" sh "$WORK/install.sh" >>"$WORK/install.log" 2>&1
check "installing again over itself succeeds" '[ $? -eq 0 ] && "$HS" version >/dev/null'

echo "=== version and update checks"
checked=$("$HS" version --check --hub "$URL" 2>&1)
check "hs version --check: nothing newer on its own hub" 'has "$checked" "No update"'
older=$(curl -fs "$URL/api/update?program=hs&platform=$("$HS" version --json | sed -n "s/.*\"platform\": *\"\([^\"]*\)\".*/\1/p")&version=0.0.1")
check "the hub offers this build to an older client" 'has "$older" "\"update_available\": true" || has "$older" "\"update_available\":true"'
init='{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"hs_client_setup","arguments":{}}}'
mcp=$(curl -fs -X POST "$URL/mcp/demo" -H "Content-Type: application/json" -d "$init")
check "the MCP tool hs_client_setup gives the install command" 'has "$mcp" "install.sh"'
init='{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"hs_update_check","arguments":{"platform":"linux-x64","version":"0.0.1"}}}'
mcp=$(curl -fs -X POST "$URL/mcp/demo" -H "Content-Type: application/json" -d "$init")
check "the MCP tool hs_update_check answers" 'has "$mcp" "update_available"'

echo "=== a local store that pushes back to the hub"
export HS_AGENT=installer-test
mkdir -p "$WORK/seed/src" && cd "$WORK/seed"
printf 'def greet(name):\n    return "Hello " + name\n' > src/greeter.py
printf '# Demo\n\nA small project.\n' > notes.md
"$HS" init demo >/dev/null 2>&1
"$HS" remote add origin "$URL/demo" >/dev/null 2>&1
"$HS" import src --prefix src >/dev/null 2>&1
"$HS" import notes.md >/dev/null 2>&1
"$HS" commit -m "First commit" >"$WORK/commit.log" 2>&1
"$HS" verify >"$WORK/verify.log" 2>&1
check "the first commit verifies" '[ $? -eq 0 ]'
"$HS" push >"$WORK/push.log" 2>&1
check "the first push is accepted" '[ $? -eq 0 ]'
cd "$WORK"
"$HS" clone "$URL/demo" "$WORK/clone" >"$WORK/clone.log" 2>&1
check "another machine clones it" '[ -d "$WORK/clone/.hs" ]'
cd "$WORK/clone"
check "the clone has the code" '"$HS" view src/greeter.py:greet | grep -q "Hello"'
check "hs version --check finds the hub from the clone" '"$HS" version --check | grep -q "No update"'

echo "=== the clone as a folder (hs browse)"
out=$("$HS" browse --no-open --json 2>&1)
dav=$(printf '%s' "$out" | sed -n 's/.*"url": *"\([^"]*\)".*/\1/p')
check "hs browse starts a server" '[ -n "$dav" ]'
check "the folder lists the project" 'curl -fs -X PROPFIND -H "Depth: 1" "$dav" | grep -q "greeter.py\|<D:href>/demo/src/</D:href>"'
check "a file reads as stored" 'curl -fs "${dav}src/greeter.py" | grep -q "def greet"'
check "nothing can be written through it" '[ "$(curl -s -o /dev/null -w "%{http_code}" -X PUT -d x "${dav}x.txt")" = 403 ]'
check "hs browse --list shows it" '"$HS" browse --list | grep -q demo'
"$HS" browse --export "$WORK/carry.hashstash" >/dev/null 2>&1
check "hs browse --export writes one file" '[ -s "$WORK/carry.hashstash" ]'
"$HS" browse --stop >/dev/null 2>&1
check "hs browse --stop ends the server" '! curl -fs -m 2 "$dav" >/dev/null'

cd "$WORK"
echo "=== result: $failed failed"
[ "$failed" -eq 0 ] || { echo "--- install.log"; cat "$WORK/install.log"; echo "--- verify.log"; cat "$WORK/verify.log" 2>/dev/null; echo "--- push.log"; cat "$WORK/push.log" 2>/dev/null; echo "--- clone.log"; cat "$WORK/clone.log" 2>/dev/null; echo "--- hub.log"; tail -20 "$WORK/hub.log"; }
exit "$failed"

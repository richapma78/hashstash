#!/usr/bin/env bash
# Live Python walkthrough against a running hub: the flow docs/guide.html shows.
# Import, browse, link tests, verify (pytest), notes and context, push, clone,
# shared locks, edit/update/diff, the verify push gate, impact testing, rollback,
# and rendering back to files that pytest passes on.
# Usage: tests/live_python.sh <hs.exe> <work dir> [hub url] [project]
# Each run uses a new hub project (calc-<time>) unless one is given.
# With HS_HUB_ROOT set to the hub's data folder, the project's locks last one
# minute, and a lock running out and passing on is part of the walkthrough.
# Needs: python with pytest; a hub (hshub serve) at the URL.
set -u
HS="$1"; W="$2"; URL="${3:-http://127.0.0.1:7420}"; PROJECT="${4:-calc-$(date +%s)}"
SRC="$(cd "$(dirname "$0")/fixtures/sample_project" && pwd)"
run() { echo; echo "\$ hs $*"; "$HS" "$@"; echo "(exit $?)"; }
fails=0
expect() { if ! eval "$1"; then echo "!!! FAILED: $2"; fails=$((fails + 1)); fi; }

cd "$W" || exit 1
rm -rf calc-alice calc-bob calc-out
curl -s -X POST "$URL/api/p/$PROJECT/create" -d '{}'; echo
# How long a lock lasts is the hub's setting for the project; the hub reads it again when it changes.
if [ -n "${HS_HUB_ROOT:-}" ]; then printf '\n[locks]\nminutes = 1\n' >> "$HS_HUB_ROOT/$PROJECT/.hs/config.toml"; fi

mkdir calc-alice && cd calc-alice
export HS_AGENT=alice
run init "$PROJECT"
run import "$SRC"
run ls
run graph callers add
run tests missing
run commit -m "Import the calc sample"
out=$("$HS" verify); echo "$out"
expect '[[ "$out" == *"Verification passed (4 tests run)"* ]]' "first verify runs all 4 tests"
run note calc/ops.py:mul 2-4 "O(b) loop; fine for a demo, not for big numbers"
run why calc/ops.py:mul "Multiply by repeated addition so the sample has a call graph" --kind origin
run remote add origin "$URL/$PROJECT"
out=$("$HS" push 2>&1); echo "$out"
expect '[[ "$out" == Pushed* ]]' "push after verify"

echo; echo "=== bob clones and locks"
cd "$W"; export HS_AGENT=bob
run clone "$URL/$PROJECT" calc-bob
(cd calc-bob && "$HS" lock calc/ops.py:Calculator.clear)
cd "$W/calc-alice"; export HS_AGENT=alice
out=$("$HS" lock calc/ops.py:Calculator.clear 2>&1); code=$?; echo "$out"
expect '[[ $code == 5 && "$out" == *"locked by bob"* && "$out" == *"You are in the queue for the lock: position 1"* && "$out" == *"hs delay --retest-in "* ]]' "hub lock refuses alice, queues her and says how long to wait"
# Alice does not wait for this one: she gives up her place in the queue.
rid=$("$HS" requests --json | python -c "import json,sys; print([r['id'] for r in json.load(sys.stdin) if r['kind']=='lock'][0])")
run request cancel "$rid"

echo; echo "=== alice edits mul"
# hs edit says where the scratch file is (each agent has its own folder).
scratch=$("$HS" edit calc/ops.py:mul | sed -n 's/^Opened for editing in //p' | head -1)
python - "$scratch" <<'EOF'
import sys
p = sys.argv[1]
s = open(p, encoding="utf-8").read()
old = "    total = 0\n"
new = '    """Multiply a by a non-negative integer b."""\n    if b < 0:\n        raise ValueError("b must be non-negative")\n    total = 0\n'
assert old in s
open(p, "w", encoding="utf-8").write(s.replace(old, new, 1))
EOF
run update -m "Reject negative b instead of silently returning 0"
run diff
run commit -m "mul: reject negative multipliers"
out=$("$HS" push 2>&1); echo "$out"
expect '[[ "$out" == *"not verified"* ]]' "push refused before verify"
out=$("$HS" verify); echo "$out"
expect '[[ "$out" == *"Verification passed (1 test run)"* ]]' "verify runs only test_mul"
run push
out=$("$HS" context calc/ops.py:mul); echo "$out"
expect '[[ "$out" == *"lines 5-7"* ]]' "note moved with the code"

echo; echo "=== reviews: the AI checks its commit, then a person approves it"
out=$("$HS" show head); echo "$out"
expect '[[ "$out" == *"calc/ops.py:mul   [1/1 passed]"* && "$out" == *'"'"'+    if b < 0:'"'"'* ]]' "show has line diffs and the test summary"
HS_REVIEWER=ai "$HS" review head approve -m "diff matches the message; test_mul passes"
out=$("$HS" reviews); echo "$out"
expect '[[ "$out" == *"AI reviewed"* ]]' "flag: AI reviewed"
HS_REVIEWER=human "$HS" --as a-person review head approve
out=$("$HS" reviews); echo "$out"
expect '[[ "$out" == *"human approved"* ]]' "flag: human approved"
page=$(curl -s "$URL/ui/p/$PROJECT"; curl -s "$URL/ui/p/$PROJECT/commits")
expect '[[ "$page" == *"human approved"* ]]' "the hub's review pages show the approval"

echo; echo "=== bob pulls"
cd "$W/calc-bob"; export HS_AGENT=bob
out=$("$HS" pull 2>&1); echo "$out"
expect '[[ "$out" == fast-forward* ]]' "bob pulls"
"$HS" unlock calc/ops.py:Calculator.clear

echo; echo "=== a broken add is caught through its caller, then rolled back"
cd "$W/calc-alice"; export HS_AGENT=alice
# hs edit says where the scratch file is (each agent has its own folder).
scratch=$("$HS" edit calc/ops.py:add | sed -n 's/^Opened for editing in //p' | head -1)
python - "$scratch" <<'EOF'
import sys
p = sys.argv[1]
s = open(p, encoding="utf-8").read()
assert "return a + b" in s
open(p, "w", encoding="utf-8").write(s.replace("return a + b", "return a - b"))
EOF
run update -m "Experiment: subtract instead"
run commit -m "Experiment"
out=$("$HS" verify); echo "$out"
expect '[[ "$out" == *"also testing callers: calc/ops.py:mul"* && "$out" == *"FAIL  tests/test_ops.py:test_mul"* ]]' "impact testing runs test_mul"
out=$("$HS" push 2>&1); echo "$out"
expect '[[ "$out" == *"failing verification"* ]]' "push refused on failing tests"
before=$("$HS" history --json | python -c "import json,sys; print([e for e in json.load(sys.stdin) if e['step']=='update'][0]['id'] - 1)")
run rollback "@$before"
out=$("$HS" view calc/ops.py:add); echo "$out"
expect '[[ "$out" == *"return a + b"* ]]' "rollback restores add"

echo; echo "=== render and run pytest on plain files"
run render --out ../calc-out
out=$(cd ../calc-out && python -m pytest -q 2>&1 | tail -1); echo "$out"
expect '[[ "$out" == *"4 passed"* ]]' "rendered files pass pytest"

echo; echo "=== work items: alice needs a change in a function bob holds"
cd "$W/calc-bob"; export HS_AGENT=bob
run work start FEAT-12 --title "Calculator memory improvements"
run lock calc/ops.py:add
cd "$W/calc-alice"; export HS_AGENT=alice
run work start BUG-7 --kind bug --title "add crashes on None"
out=$("$HS" lock calc/ops.py:add 2>&1); echo "$out"
expect '[[ "$out" == *"locked by bob for FEAT-12"* ]]' "the lock says what it is for"
# Checking out again with a need logs it to bob in the same step (exit 4).
printf 'def test_add_none():\n    assert add(None, 2) == 2\n' > ../need_test.py
out=$("$HS" lock calc/ops.py:add --need "add must treat None as 0, so add(None, 2) returns 2 and add(None, None) returns 0" --test-file tests/test_ops.py --test-code ../need_test.py 2>&1); code=$?; echo "$out"
expect '[[ $code == 4 && "$out" == *"your need was logged"* && "$out" == *"add(None, None) returns 0"* ]]' "a blocked checkout with a need logs it"
# Alice waits for the answer in the background (a long poll on the hub).
("$HS" inbox --wait 60 > ../alice-wait.txt; echo "exit $?" >> ../alice-wait.txt) &
waiter=$!

cd "$W/calc-bob"; export HS_AGENT=bob
out=$("$HS" inbox); echo "$out"
expect '[[ "$out" == *"needs a change in calc/ops.py:add"* ]]' "bob is told about the request"
# hs edit says where the scratch file is (each agent has its own folder).
scratch=$("$HS" edit calc/ops.py:add | sed -n 's/^Opened for editing in //p' | head -1)
python - "$scratch" <<'EOF'
import sys
p = sys.argv[1]
s = open(p, encoding="utf-8").read()
assert "return a + b" in s
open(p, "w", encoding="utf-8").write(s.replace("return a + b", "return (a or 0) + (b or 0)"))
EOF
run update -m "Treat None as 0"
out=$("$HS" commit -m "add: treat None as 0" 2>&1); echo "$out"
expect '[[ "$out" == *"other agents need changes"* && "$out" == *"add(None, 2) returns 2"* ]]' "commit refused with the requester's brief"
rid=$("$HS" requests --json | python -c "import json,sys; print(json.load(sys.stdin)[0]['id'])")
run request accept "$rid"
out=$("$HS" verify); echo "$out"
expect '[[ "$out" == *"Verification passed"* ]]' "verify passes with alice's test linked"
expect '[[ "$("$HS" tests calc/ops.py:add)" == *"test_add_none"* ]]' "alice's test is linked to add"
run commit -m "add: treat None as 0 (for BUG-7)" --resolves "$rid"
run push
wait $waiter
out=$(cat ../alice-wait.txt); echo "$out"
expect '[[ "$out" == *"accepted your request"* && "$out" == *"exit 0"* ]]' "alice's long poll woke on the answer"
cd "$W/calc-alice"; export HS_AGENT=alice
out=$("$HS" inbox); echo "$out"
expect '[[ "$out" == *"done. bob made your change"* ]]' "alice is told it is done"

echo; echo "=== MCP channel: an agent session is pushed its events"
cd "$W/calc-bob"; HS_AGENT=bob "$HS" lock calc/ops.py:Calculator.apply
cd "$W/calc-alice"
out=$(python - "$HS" "$W/calc-bob" <<'EOF'
import json, os, queue, subprocess, sys, threading
hs, bob_dir = sys.argv[1], sys.argv[2]
env = dict(os.environ, HS_AGENT="alice")
p = subprocess.Popen([hs, "mcp", "--channel"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
lines = queue.Queue()
threading.Thread(target=lambda: [lines.put(l) for l in p.stdout], daemon=True).start()
def send(m):
    p.stdin.write((json.dumps(m) + "\n").encode()); p.stdin.flush()
send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2025-06-18", "clientInfo": {"name": "t"}}})
init = json.loads(lines.get(timeout=20))
print("channel capability:", "claude/channel" in init["result"]["capabilities"].get("experimental", {}))
send({"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {"name": "hs_request", "arguments": {"name": "calc/ops.py:Calculator.apply", "kind": "lock"}}})
print("request:", json.loads(lines.get(timeout=20))["result"]["isError"] is False)
subprocess.run([hs, "unlock", "calc/ops.py:Calculator.apply"], cwd=bob_dir, env=dict(os.environ, HS_AGENT="bob"), check=True)
while True:
    m = json.loads(lines.get(timeout=40))
    if m.get("method") == "notifications/claude/channel":
        print("pushed:", m["params"]["content"])
        break
p.stdin.close(); p.terminate()
EOF
); echo "$out"
expect '[[ "$out" == *"channel capability: True"* ]]' "hs mcp --channel declares claude/channel"
expect '[[ "$out" == *"pushed: hashstash:"*"you now hold the lock on calc/ops.py:Calculator.apply"* ]]' "the granted lock is pushed into the session"

echo; echo "=== waiting for a lock: queue, delay, hand-over, and writing under the key"
cd "$W/calc-bob"; export HS_AGENT=bob
run pull
out=$("$HS" lock calc/ops.py:mul); echo "$out"
expect '[[ "$out" == *"Key: lk_"* && "$out" == *"You hold this lock for"* ]]' "a lock says its key and how long it lasts"
cd "$W/calc-alice"; export HS_AGENT=alice
out=$("$HS" lock calc/ops.py:mul 2>&1); code=$?; echo "$out"
expect '[[ $code == 5 && "$out" == *"position 1"* ]]' "alice is queued behind bob"
cmd=$(echo "$out" | sed -n 's/.*Run `\(hs delay --retest-in [0-9]*\)[^`]*`.*/\1/p' | head -1)
expect '[[ "$cmd" == "hs delay --retest-in "* ]]' "the answer names the delay to run"
# Bob's lock keeps the end it was given, and he is told who gets it next.
cd "$W/calc-bob"; export HS_AGENT=bob
out=$("$HS" lock calc/ops.py:mul); echo "$out"
expect '[[ "$out" == *"That time is fixed: nothing renews or extends it"* && "$out" == *"1 other agent is waiting for it"* ]]' "a lock is not renewed, and its holder is told who waits"
# Alice waits with the delay she was given; it returns as soon as bob lets go.
cd "$W/calc-alice"; export HS_AGENT=alice
start=$(date +%s)
("$HS" delay --retest-in 60 --lock calc/ops.py:mul > ../alice-delay.txt; echo "exit $?" >> ../alice-delay.txt) &
delay=$!
sleep 2
(cd "$W/calc-bob" && HS_AGENT=bob "$HS" unlock calc/ops.py:mul)
wait $delay
took=$(( $(date +%s) - start ))
out=$(cat ../alice-delay.txt); echo "$out (after $took s)"
expect '[[ "$out" == *"The lock is yours now: it was taken for you"* && "$out" == *"Try again immediately"* && $took -lt 30 ]]' "the delay returns when the lock is handed over, and has taken it"
out=$("$HS" lock calc/ops.py:mul); echo "$out"
expect '[[ "$out" == *"Locked calc/ops.py:mul"* && "$out" == *"Key: lk_"* ]]' "alice has the lock she was handed, and gets its key"
out=$("$HS" delay --retest-in 1); echo "$out"
expect '[[ "$out" == *"The time is up. Try again immediately"* ]]' "a plain delay waits its time out"
run unlock calc/ops.py:mul

if [ -n "${HS_HUB_ROOT:-}" ]; then
echo; echo "=== a lock lasts its minute and no longer: it runs out and passes on"
# seconds_of / key_of: what "hs lock" printed.
seconds_of() { echo "$1" | sed -n 's/^Locked .* for \([0-9]*\) seconds.*/\1/p' | head -1; }
key_of() { echo "$1" | sed -n 's/.*Key: \(lk_[a-z0-9]*\).*/\1/p' | head -1; }
cd "$W/calc-bob"; export HS_AGENT=bob
out=$("$HS" lock calc/ops.py:add); echo "$out"
left=$(seconds_of "$out"); key=$(key_of "$out")
expect '[[ -n "$left" && "$left" -gt 50 && "$left" -le 60 ]]' "the lock lasts the one minute set on the hub"
sleep 3
out=$("$HS" lock calc/ops.py:add); echo "$out"
expect '[[ "$(key_of "$out")" == "$key" && "$(seconds_of "$out")" -lt "$left" ]]' "locking it again gives the same key and no more time"
cd "$W/calc-alice"; export HS_AGENT=alice
out=$("$HS" lock calc/ops.py:add 2>&1); code=$?; echo "$out"
expect '[[ $code == 5 && "$out" == *"A lock is never extended, so you wait at most"* ]]' "alice is queued, and told the longest she can wait"
start=$(date +%s)
out=$("$HS" delay --retest-in 120 --lock calc/ops.py:add); echo "$out"
took=$(( $(date +%s) - start ))
echo "(the delay took $took s)"
expect '[[ "$out" == *"The lock is yours now: it was taken for you"* && $took -ge 30 && $took -le 80 ]]' "bob's lock ran out after its minute, and the delay took it for alice"
out=$("$HS" lock calc/ops.py:add); echo "$out"
expect '[[ "$out" == *"Locked calc/ops.py:add"* && "$(key_of "$out")" != "$key" && "$(seconds_of "$out")" -gt 30 ]]' "alice holds it for her own minute, with a new key"
cd "$W/calc-bob"; export HS_AGENT=bob
out=$("$HS" lock calc/ops.py:add 2>&1); code=$?; echo "$out"
expect '[[ $code == 5 && "$out" == *"locked by alice"* ]]' "bob, whose time ran out, is behind alice now"
rid=$("$HS" requests --json | python -c "import json,sys; print([r['id'] for r in json.load(sys.stdin) if r['kind']=='lock'][0])")
run request cancel "$rid"
cd "$W/calc-alice"; export HS_AGENT=alice
run unlock calc/ops.py:add
fi

echo; echo "=== two agents in one store: a commit takes only what its agent wrote"
cd "$W"; rm -rf calc-shared calc-shared-head; mkdir calc-shared && cd calc-shared
export HS_AGENT=alice
run init shared
run import "$SRC"
run commit -m "Import the calc sample"
# edit_as <agent> <name> <old text> <new text> <reason>: one definition changed through that agent's scratch file.
edit_as() {
  local scratch
  scratch=$(HS_AGENT=$1 "$HS" edit "$2" | sed -n 's/^Opened for editing in //p' | head -1)
  python - "$scratch" "$3" "$4" <<'PY'
import sys
p, old, new = sys.argv[1:4]
s = open(p, encoding="utf-8").read()
assert old in s
open(p, "w", encoding="utf-8").write(s.replace(old, new, 1))
PY
  HS_AGENT=$1 "$HS" update -m "$5"
}
edit_as alice calc/ops.py:add "return a + b" "return b + a" "add: operands the other way round"
edit_as bob calc/ops.py:Calculator.clear "self.memory = 0" "self.memory = 0  # reset" "clear: say what it does"
out=$("$HS" status); echo "$out"
expect '[[ "$out" == *"Not yours (you are alice)"* && "$out" == *"1 of bob: calc/ops.py:Calculator.clear"* ]]' "status says which uncommitted change is another agent's"
out=$("$HS" verify); echo "$out"
expect '[[ "$out" == *"Verification passed"* ]]' "alice verifies what her commit will take"
out=$("$HS" commit -m "add: operands the other way round"); echo "$out"
taken="${out%%Left uncommitted*}"
expect '[[ "$out" == Committed* && "$taken" == *"calc/ops.py:add"* && "$taken" != *"Calculator.clear"* ]]' "alice's commit holds her change and not bob's"
expect '[[ "$out" == *"Left uncommitted"* && "$out" == *"1 of bob: calc/ops.py:Calculator.clear"* && "$out" != *"Not verified yet"* ]]' "it says what it left, and it is the state she verified"
out=$("$HS" commit -m "again" 2>&1); echo "$out"
expect '[[ "$out" == *"nothing of yours to commit"* && "$out" == *"1 of bob"* ]]' "nothing of hers is left to commit"
"$HS" render --at head --out ../calc-shared-head > /dev/null
expect 'grep -q "return b + a" ../calc-shared-head/calc/ops.py && ! grep -q "# reset" ../calc-shared-head/calc/ops.py' "the committed file has her change and not his"
out=$("$HS" commit -m "take bob's" calc/ops.py:Calculator.clear 2>&1); echo "$out"
expect '[[ "$out" == *"last written by bob"* ]]' "naming another agent's change does not take it"
export HS_AGENT=bob
out=$("$HS" commit -m "clear: say what it does" calc/ops.py:Calculator.clear); echo "$out"
expect '[[ "$out" == Committed* && "$out" == *"Calculator.clear"* && "$out" != *"Left uncommitted"* ]]' "bob commits his change by name and nothing is left"
out=$("$HS" status); echo "$out"
expect '[[ "$out" == *"No uncommitted changes"* ]]' "everything is committed"

echo
if [ $fails -eq 0 ]; then echo "live_python: all checks passed"; else echo "live_python: $fails check(s) FAILED"; exit 1; fi

#!/bin/sh
# Keeps a hashstash hub running on a Mac from your login, the way macOS runs
# such things: a launch agent of your own user.
#
#   (run with sh, or directly once installed: /opt/hashstash/share/hashstash/macos/hub-service.sh)
#   hub-service.sh install [--root <data folder>] [--port 7420] [--host 0.0.0.0] [--name <hostname>]
#   hub-service.sh start | stop | restart | status | logs
#   hub-service.sh uninstall            stops it and removes the agent; the data stays
#
# It runs as you, not as the system: it starts when you log in, publishing to
# git uses your own credentials (the login keychain), and its files are yours.
#   the agent   ~/Library/LaunchAgents/com.hashstash.hub.plist
#   the data    ~/Library/Application Support/Hashstash/hub      (--root to choose another)
#   the log     ~/Library/Logs/Hashstash/hub.log
# launchd starts the hub again if it stops. With --host 127.0.0.1 it serves
# this Mac only; otherwise also the machines on your local network (macOS asks
# once whether hshub may accept incoming connections).
set -eu

LABEL=com.hashstash.hub
PLIST="$HOME/Library/LaunchAgents/$LABEL.plist"
LOGS="$HOME/Library/Logs/Hashstash"
PREFIX="${HS_PREFIX:-/opt/hashstash}"
DOMAIN="gui/$(id -u)"

fail() { printf 'hub-service.sh: %s\n' "$*" >&2; exit 1; }
[ "$(uname -s)" = Darwin ] || fail "this script is for macOS"
loaded() { launchctl print "$DOMAIN/$LABEL" >/dev/null 2>&1; }
xml() { printf '%s' "$1" | sed -e 's/&/\&amp;/g' -e 's/</\&lt;/g' -e 's/>/\&gt;/g'; }

action="${1:-status}"
[ $# -gt 0 ] && shift
case "$action" in
  install)
    ROOT="$HOME/Library/Application Support/Hashstash/hub"
    PORT=7420
    HOST=0.0.0.0
    NAME=""
    while [ $# -gt 0 ]; do
      case "$1" in
        --root) ROOT="$2"; shift 2 ;;
        --port) PORT="$2"; shift 2 ;;
        --host) HOST="$2"; shift 2 ;;
        --name) NAME="$2"; shift 2 ;;
        *) fail "unknown option $1" ;;
      esac
    done
    HSHUB="$PREFIX/bin/hshub"
    [ -x "$HSHUB" ] || fail "$HSHUB is not there: install hashstash first (sh tools/macos/install.sh), or set HS_PREFIX"
    mkdir -p "$ROOT" "$LOGS" "$HOME/Library/LaunchAgents"
    {
      cat <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>$LABEL</string>
  <key>ProgramArguments</key>
  <array>
    <string>$(xml "$HSHUB")</string>
    <string>serve</string>
    <string>--root</string><string>$(xml "$ROOT")</string>
    <string>--port</string><string>$(xml "$PORT")</string>
    <string>--host</string><string>$(xml "$HOST")</string>
PLIST
      if [ -n "$NAME" ]; then printf '    <string>--name</string><string>%s</string>\n' "$(xml "$NAME")"; fi
      cat <<PLIST
  </array>
  <key>EnvironmentVariables</key>
  <dict>
    <key>PATH</key><string>$(xml "$PREFIX/bin"):/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin</string>
  </dict>
  <key>WorkingDirectory</key><string>$(xml "$ROOT")</string>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
  <key>ThrottleInterval</key><integer>30</integer>
  <key>ProcessType</key><string>Standard</string>
  <key>StandardOutPath</key><string>$(xml "$LOGS/hub.log")</string>
  <key>StandardErrorPath</key><string>$(xml "$LOGS/hub.log")</string>
</dict>
</plist>
PLIST
    } > "$PLIST"
    plutil -lint "$PLIST" >/dev/null || fail "the agent file did not come out right: $PLIST"
    if loaded; then launchctl bootout "$DOMAIN/$LABEL" 2>/dev/null || true; sleep 1; fi
    launchctl bootstrap "$DOMAIN" "$PLIST" || fail "launchd did not take the agent (is this a login session with a desktop?)"
    launchctl enable "$DOMAIN/$LABEL" 2>/dev/null || true
    echo "The hub is installed and starts at your login."
    echo "  pages   http://localhost:$PORT/ui      help: http://localhost:$PORT/ui/help"
    echo "  data    $ROOT"
    echo "  log     $LOGS/hub.log"
    echo "Make a project:      $HSHUB create <name> --root \"$ROOT\""
    echo "Let yourself sign in: $HSHUB user add <your name> --root \"$ROOT\""
    ;;
  start)
    [ -f "$PLIST" ] || fail "not installed: run  $0 install"
    loaded || launchctl bootstrap "$DOMAIN" "$PLIST"
    launchctl kickstart "$DOMAIN/$LABEL"
    echo "started"
    ;;
  stop)
    if loaded; then launchctl bootout "$DOMAIN/$LABEL"; echo "stopped (it starts again at your next login; uninstall to prevent that)"; else echo "not running"; fi
    ;;
  restart)
    [ -f "$PLIST" ] || fail "not installed: run  $0 install"
    if loaded; then launchctl kickstart -k "$DOMAIN/$LABEL"; else launchctl bootstrap "$DOMAIN" "$PLIST"; fi
    echo "restarted"
    ;;
  status)
    if [ ! -f "$PLIST" ]; then echo "not installed"; exit 1; fi
    if loaded; then
      launchctl print "$DOMAIN/$LABEL" | grep -E '^\s*(state|pid|last exit code) =' || true
    else
      echo "installed, not loaded (start it: $0 start)"; exit 1
    fi
    ;;
  logs)
    tail -n "${2:-60}" "$LOGS/hub.log"
    ;;
  uninstall)
    if loaded; then launchctl bootout "$DOMAIN/$LABEL" 2>/dev/null || true; fi
    rm -f "$PLIST"
    echo "The hub's agent is removed. Its data was left where it is."
    ;;
  *)
    sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
    ;;
esac

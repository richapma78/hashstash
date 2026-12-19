#!/bin/sh
# Removes hashstash from a Mac: the hub's launch agent, the programs in
# /opt/hashstash (or --prefix=<dir>), the PATH entry /etc/paths.d/hashstash
# and the installer's receipt. Projects, stores and the hub's data are not
# touched (~/Library/Application Support/Hashstash stays): delete them
# yourself if you mean to.
set -eu
PREFIX=/opt/hashstash
for arg in "$@"; do
  case "$arg" in
    --prefix=*) PREFIX="${arg#--prefix=}" ;;
    *) echo "uninstall.sh: unknown option $arg" >&2; exit 2 ;;
  esac
done
[ "$(uname -s)" = Darwin ] || { echo "uninstall.sh: this script is for macOS" >&2; exit 1; }
case "$PREFIX" in
  ""|/|/opt|/usr|/usr/local|"$HOME") echo "uninstall.sh: refusing to remove $PREFIX" >&2; exit 1 ;;
esac
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -f "$HERE/hub-service.sh" ]; then sh "$HERE/hub-service.sh" uninstall || true; fi
if [ -x "$PREFIX/bin/hs" ]; then "$PREFIX/bin/hs" browse --stop --all >/dev/null 2>&1 || true; fi
rm -rf "$HOME/Applications/Hashstash.app"
if [ -e "$PREFIX" ] && [ ! -x "$PREFIX/bin/hs" ] && [ ! -x "$PREFIX/bin/hshub" ]; then
  echo "uninstall.sh: $PREFIX does not look like a hashstash install (no bin/hs): nothing removed" >&2
  exit 1
fi
SUDO=""
if [ -e "$PREFIX" ] && [ ! -w "$(dirname "$PREFIX")" ]; then SUDO=sudo; fi
if [ -e /etc/paths.d/hashstash ]; then SUDO=sudo; fi
if [ -n "$SUDO" ]; then echo "Removing $PREFIX needs the administrator password"; fi
$SUDO rm -rf "$PREFIX"
if [ -e /etc/paths.d/hashstash ]; then sudo rm -f /etc/paths.d/hashstash; fi
if pkgutil --pkg-info com.hashstash.pkg >/dev/null 2>&1; then sudo pkgutil --forget com.hashstash.pkg >/dev/null; fi
echo "hashstash is removed. Your projects and the hub's data were left where they are."

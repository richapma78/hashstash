#!/bin/sh
# Makes the macOS installer package from a build.
#
#   tools/macos/make-pkg.sh <build folder> [<output folder>]
#
# The package installs  /opt/hashstash/bin/hs, hshub  (and share/hashstash with
# the documents and these scripts) and the one-line file /etc/paths.d/hashstash
# that puts /opt/hashstash/bin on the PATH. It starts nothing: a hub is set up
# afterwards with /opt/hashstash/share/hashstash/macos/hub-service.sh install.
#
# Signing, for a package other Macs open without a warning (needs an Apple
# developer account; without these it is made unsigned and opens with a
# right-click > Open, or after: xattr -d com.apple.quarantine <the .pkg>):
#   HS_CODESIGN_IDENTITY   "Developer ID Application: ..."   signs hs and hshub (hardened runtime)
#   HS_PKGSIGN_IDENTITY    "Developer ID Installer: ..."     signs the package
#   HS_NOTARY_PROFILE      a notarytool keychain profile     notarizes and staples it
set -eu
fail() { printf 'make-pkg.sh: %s\n' "$*" >&2; exit 1; }
[ "$(uname -s)" = Darwin ] || fail "this script is for macOS"
[ $# -ge 1 ] || fail "usage: make-pkg.sh <build folder> [<output folder>]"
BUILD=$(cd "$1" && pwd)
OUT="${2:-$BUILD}"
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
[ -x "$BUILD/hs" ] && [ -x "$BUILD/hshub" ] || fail "no hs and hshub in $BUILD: build first"
VERSION=$("$BUILD/hs" version --json | sed -n 's/.*"version": *"\([^"]*\)".*/\1/p')
[ -n "$VERSION" ] || fail "could not read the version from $BUILD/hs"
ARCHS=$(lipo -archs "$BUILD/hs")
case "$ARCHS" in
  *arm64*x86_64*|*x86_64*arm64*) KIND=universal ;;
  *arm64*) KIND=arm64 ;;
  *) KIND=x64 ;;
esac

STAGE=$(mktemp -d "${TMPDIR:-/tmp}/hashstash-pkg.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT INT TERM
cmake --install "$BUILD" --prefix "$STAGE/root/opt/hashstash" >/dev/null
mkdir -p "$STAGE/root/etc/paths.d"
printf '/opt/hashstash/bin\n' > "$STAGE/root/etc/paths.d/hashstash"
for program in hs hshub; do
  if [ -n "${HS_CODESIGN_IDENTITY:-}" ]; then
    codesign --force --options runtime --timestamp --sign "$HS_CODESIGN_IDENTITY" "$STAGE/root/opt/hashstash/bin/$program"
  else
    codesign --force --sign - "$STAGE/root/opt/hashstash/bin/$program"   # signed for this build only: enough to run
  fi
done

PKG="$OUT/hashstash-$VERSION-macos-$KIND.pkg"
set -- --root "$STAGE/root" --identifier com.hashstash.pkg --version "$VERSION" --install-location / --ownership recommended
if [ -n "${HS_PKGSIGN_IDENTITY:-}" ]; then set -- "$@" --sign "$HS_PKGSIGN_IDENTITY" --timestamp; fi
pkgbuild "$@" "$PKG" >/dev/null
if [ -n "${HS_NOTARY_PROFILE:-}" ]; then
  xcrun notarytool submit "$PKG" --keychain-profile "$HS_NOTARY_PROFILE" --wait
  xcrun stapler staple "$PKG"
fi
echo "$PKG"

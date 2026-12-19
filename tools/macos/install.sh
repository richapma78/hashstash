#!/bin/sh
# Builds hashstash from this source on a Mac and installs it.
#
#   sh tools/macos/install.sh                 build, install to /opt/hashstash, put it on the PATH
#   sh tools/macos/install.sh --hub           ... and keep a hub running from your login
#   sh tools/macos/install.sh --universal     one build for Apple and Intel Macs
#   sh tools/macos/install.sh --prefix=<dir>  install somewhere else (the PATH entry is only
#                                             made for the default place)
#   sh tools/macos/install.sh --build-only    build and stop: run from build-macos/ as it is
#
# Needs the Xcode command line tools (xcode-select --install) and CMake 3.20 or
# later (cmake.org, or: brew install cmake). Everything else the build needs it
# downloads itself. Nothing is installed outside the prefix except the one-line
# file /etc/paths.d/hashstash, which is what puts <prefix>/bin on the PATH of
# every new terminal. The built programs run from the build folder as they are:
# installing only copies them.
#
# To remove it again: sh tools/macos/uninstall.sh
set -eu

PREFIX=/opt/hashstash
WANT_HUB=0
UNIVERSAL=0
BUILD_ONLY=0
for arg in "$@"; do
  case "$arg" in
    --hub) WANT_HUB=1 ;;
    --universal) UNIVERSAL=1 ;;
    --build-only) BUILD_ONLY=1 ;;
    --prefix=*) PREFIX="${arg#--prefix=}" ;;
    -h|--help) sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "install.sh: unknown option $arg" >&2; exit 2 ;;
  esac
done

fail() { printf 'install.sh: %s\n' "$*" >&2; exit 1; }
[ "$(uname -s)" = Darwin ] || fail "this script is for macOS"
HERE=$(cd "$(dirname "$0")" && pwd)
SOURCE=$(cd "$HERE/../.." && pwd)
BUILD="$SOURCE/build-macos"

xcode-select -p >/dev/null 2>&1 || fail "the Xcode command line tools are needed: run  xcode-select --install  and try again"
command -v cmake >/dev/null 2>&1 || fail "CMake is needed: install it from https://cmake.org/download/ or with  brew install cmake"

echo "Building in $BUILD"
set -- -S "$SOURCE" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release "-DCMAKE_INSTALL_PREFIX=$PREFIX"
if [ "$UNIVERSAL" = 1 ]; then set -- "$@" "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64"; fi
cmake "$@" >"$BUILD.configure.log" 2>&1 || { tail -30 "$BUILD.configure.log" >&2; fail "configuring failed (full output: $BUILD.configure.log)"; }
cmake --build "$BUILD" --target hs hshub -j "$(sysctl -n hw.ncpu)" >"$BUILD.build.log" 2>&1 || { tail -30 "$BUILD.build.log" >&2; fail "the build failed (full output: $BUILD.build.log)"; }
"$BUILD/hs" version
"$BUILD/hshub" version
if [ "$BUILD_ONLY" = 1 ]; then
  echo "Built. Run them from here: $BUILD/hs and $BUILD/hshub"
  exit 0
fi

SUDO=""
if ! { mkdir -p "$PREFIX" 2>/dev/null && [ -w "$PREFIX" ]; }; then
  SUDO=sudo
  echo "Installing to $PREFIX needs the administrator password"
fi
$SUDO cmake --install "$BUILD" --prefix "$PREFIX" >/dev/null
if [ "$PREFIX" = /opt/hashstash ]; then
  printf '%s\n' "$PREFIX/bin" | sudo tee /etc/paths.d/hashstash >/dev/null
  echo "Installed to $PREFIX/bin, on the PATH of new terminals (/etc/paths.d/hashstash)."
else
  echo "Installed to $PREFIX/bin. Add it to your PATH:  export PATH=\"\$PATH:$PREFIX/bin\""
fi
echo "In this terminal: export PATH=\"\$PATH:$PREFIX/bin\""

if [ "$WANT_HUB" = 1 ]; then
  HS_PREFIX="$PREFIX" sh "$HERE/hub-service.sh" install
fi

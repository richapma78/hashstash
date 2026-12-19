#!/bin/sh
# Makes a small application, ~/Applications/Hashstash.app, that opens hashstash
# stores in Finder: double-click a *.hashstash file, or drop a project folder
# on it, and the store is mounted and shown as a folder (hs browse).
#
#   register-browser.sh            make it (again) and tell macOS about the file type
#   register-browser.sh --remove   take it away
#
# It is an AppleScript applet made with osacompile: no compiler, nothing
# running in the background. HS_PREFIX says where hs is (default /opt/hashstash).
set -eu
APP="$HOME/Applications/Hashstash.app"
HS="${HS_PREFIX:-/opt/hashstash}/bin/hs"
LSREGISTER=/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister
fail() { printf 'register-browser.sh: %s\n' "$*" >&2; exit 1; }
[ "$(uname -s)" = Darwin ] || fail "this script is for macOS"
if [ "${1:-}" = --remove ]; then
  [ -d "$APP" ] && "$LSREGISTER" -u "$APP" >/dev/null 2>&1 || true
  rm -rf "$APP"
  echo "Removed $APP"
  exit 0
fi
[ -x "$HS" ] || fail "$HS is not there: install hashstash first, or set HS_PREFIX"
mkdir -p "$HOME/Applications"
rm -rf "$APP"
SCRIPT=$(mktemp "${TMPDIR:-/tmp}/hashstash-browser.XXXXXX")
trap 'rm -f "$SCRIPT"' EXIT INT TERM
cat > "$SCRIPT" <<APPLESCRIPT
-- Opens hashstash stores in Finder through: hs browse
property hs : "$HS"

on browse(thePath)
  try
    do shell script quoted form of hs & " browse " & quoted form of thePath & " --shell"
  on error message
    display dialog message with title "Hashstash" buttons {"OK"} default button 1 with icon caution
  end try
end browse

on open theItems
  repeat with anItem in theItems
    browse(POSIX path of anItem)
  end repeat
end open

on run
  set chosen to choose folder with prompt "Choose a hashstash project folder to open as files"
  browse(POSIX path of chosen)
end run
APPLESCRIPT
osacompile -o "$APP" "$SCRIPT"
PLIST="$APP/Contents/Info.plist"
plutil -replace CFBundleIdentifier -string com.hashstash.browser "$PLIST"
plutil -replace CFBundleName -string Hashstash "$PLIST"
plutil -replace CFBundleDocumentTypes -json '[
  {"CFBundleTypeName": "Hashstash store", "CFBundleTypeRole": "Viewer", "LSHandlerRank": "Owner",
   "LSItemContentTypes": ["com.hashstash.store"]},
  {"CFBundleTypeName": "Folder", "CFBundleTypeRole": "Viewer", "LSHandlerRank": "None",
   "LSItemContentTypes": ["public.folder"]}
]' "$PLIST"
plutil -replace UTExportedTypeDeclarations -json '[
  {"UTTypeIdentifier": "com.hashstash.store", "UTTypeDescription": "Hashstash store",
   "UTTypeConformsTo": ["public.data"],
   "UTTypeTagSpecification": {"public.filename-extension": ["hashstash"]}}
]' "$PLIST"
# The applet was changed after it was made: sign it again for this Mac.
codesign --force --sign - "$APP" >/dev/null 2>&1 || true
"$LSREGISTER" -f "$APP" >/dev/null 2>&1 || true
echo "Made $APP"
echo "Double-click a *.hashstash file, or drop a project folder on the application, to open a store in Finder."
echo "(hs browse --link in a project folder writes <project>.hashstash there.)"

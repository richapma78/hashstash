#!/bin/sh
# Brings the latest macOS and Linux builds into a hub's "clients" folder, so the
# hub hands them out (Help > Downloads, /install.sh, hs version --check).
#
#   sh tools/fetch-clients.sh <clients folder> [<owner/repo>] [<branch>]
#
# The builds are made by the "build" workflow of the published source on GitHub
# (.github/workflows/build.yml). Needs the GitHub command line (gh), signed in.
# The hub notices the new files by itself: no restart.
set -eu
[ $# -ge 1 ] || { sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
CLIENTS="$1"
REPO="${2:-}"
BRANCH="${3:-main}"
command -v gh >/dev/null 2>&1 || { echo "fetch-clients.sh: the GitHub command line (gh) is needed: https://cli.github.com" >&2; exit 1; }
set --
if [ -n "$REPO" ]; then set -- --repo "$REPO"; fi
RUN=$(gh run list "$@" --workflow build.yml --branch "$BRANCH" --status success --limit 1 --json databaseId --jq '.[0].databaseId')
[ -n "$RUN" ] || { echo "fetch-clients.sh: no successful run of the build workflow on $BRANCH yet" >&2; exit 1; }
tmp=$(mktemp -d "${TMPDIR:-/tmp}/hashstash-clients.XXXXXX")
trap 'rm -rf "$tmp"' EXIT INT TERM
gh run download "$RUN" "$@" --dir "$tmp"
mkdir -p "$CLIENTS"
find "$tmp" -type f -exec cp {} "$CLIENTS/" \;
echo "Run $RUN -> $CLIENTS"
ls -l "$CLIENTS"

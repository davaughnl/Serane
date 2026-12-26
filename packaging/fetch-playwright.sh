#!/bin/sh
# Downloads Playwright, which browser control needs, from a serane release. It is built into serane, which runs it
# the first time --browser is used (see src/browser_helper.cpp). All of these must be set:
#   SERANE_RELEASES     where to download releases from
#   SERANE_VERSION      the release, such as 1.0.0
#   SERANE_PLAYWRIGHT   the folder to create
set -eu

file=serane-browser.tar.gz
base=$SERANE_RELEASES/download/v$SERANE_VERSION
die() { printf '%s\n' "$*" >&2; exit 1; }
download() { curl -fsSL "$base/$1" -o "$tmp/$1" || die "couldn't download $base/$1"; }
sha256() {
  if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | awk '{print $1}'
}

command -v curl >/dev/null 2>&1 || die "curl is needed"
parent=$(dirname "$SERANE_PLAYWRIGHT")
mkdir -p "$parent"
tmp=$(mktemp -d "$parent/.download-XXXXXX")  # beside the destination, so the final move is one step
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM

download "$file"
download SHA256SUMS
want=$(awk -v f="$file" '$2 == f || $2 == "*" f {print $1}' "$tmp/SHA256SUMS")
[ -n "$want" ] || die "SHA256SUMS doesn't list $file"
[ "$(sha256 "$tmp/$file")" = "$want" ] || die "$file doesn't match its checksum; not using it"

tar -xzf "$tmp/$file" -C "$tmp"
[ -f "$tmp/playwright-core/index.mjs" ] || die "$file doesn't hold playwright-core"
# Another session may have created it in the meantime.
[ -f "$SERANE_PLAYWRIGHT/index.mjs" ] || mv "$tmp/playwright-core" "$SERANE_PLAYWRIGHT"

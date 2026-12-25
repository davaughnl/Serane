#!/bin/sh
# Downloads Playwright, which browser control uses, from a serane release. Built into serane, which runs it the
# first time --browser is used (see src/browser_helper.cpp). Settings, all needed:
#   SERANE_RELEASES     where releases are downloaded from
#   SERANE_VERSION      the release, such as 1.0.0
#   SERANE_PLAYWRIGHT   the folder to make
set -eu

file=serane-browser.tar.gz
base=$SERANE_RELEASES/download/v$SERANE_VERSION
die() { printf '%s\n' "$*" >&2; exit 1; }

command -v curl >/dev/null 2>&1 || die "curl is needed"
parent=$(dirname "$SERANE_PLAYWRIGHT")
mkdir -p "$parent"
tmp=$(mktemp -d "$parent/.download-XXXXXX")  # beside its place, so moving it there is one step
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM

curl -fsSL "$base/$file" -o "$tmp/$file" || die "couldn't download $base/$file"
curl -fsSL "$base/SHA256SUMS" -o "$tmp/SHA256SUMS" || die "couldn't download $base/SHA256SUMS"
want=$(awk -v f="$file" '$2 == f || $2 == "*" f {print $1}' "$tmp/SHA256SUMS")
[ -n "$want" ] || die "SHA256SUMS doesn't list $file"
if command -v sha256sum >/dev/null 2>&1; then
  got=$(sha256sum "$tmp/$file" | awk '{print $1}')
else
  got=$(shasum -a 256 "$tmp/$file" | awk '{print $1}')
fi
[ "$got" = "$want" ] || die "$file doesn't match its checksum; not using it"

tar -xzf "$tmp/$file" -C "$tmp"
[ -f "$tmp/playwright-core/index.mjs" ] || die "$file doesn't hold playwright-core"
# Another session may have made it meanwhile.
[ -f "$SERANE_PLAYWRIGHT/index.mjs" ] || mv "$tmp/playwright-core" "$SERANE_PLAYWRIGHT"

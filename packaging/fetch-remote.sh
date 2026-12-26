#!/bin/sh
# Downloads the Linux binary that `serane ssh` copies to a server, from this version's release, and keeps it for
# next time. It is built into serane (see src/ssh.cpp). All of these must be set:
#   SERANE_RELEASES     where to download releases from
#   SERANE_VERSION      the release, such as 1.0.0
#   SERANE_REMOTE_ARCH  x86_64 or arm64
#   SERANE_REMOTE       the file to create
set -eu

file=serane-linux-$SERANE_REMOTE_ARCH.tar.gz
base=$SERANE_RELEASES/download/v$SERANE_VERSION
die() { printf '%s\n' "$*" >&2; exit 1; }
download() { curl -fsSL "$base/$1" -o "$tmp/$1" || die "couldn't download $base/$1"; }
sha256() {
  if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | awk '{print $1}'
}

command -v curl >/dev/null 2>&1 || die "curl is needed"
parent=$(dirname "$SERANE_REMOTE")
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
[ -f "$tmp/serane/bin/serane" ] || die "$file doesn't hold serane/bin/serane"
mv -f "$tmp/serane/bin/serane" "$SERANE_REMOTE"

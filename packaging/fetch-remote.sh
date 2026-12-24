#!/bin/sh
# Downloads the Linux pikachu that `pikachu ssh` copies to a server, from this version's release, and keeps it for
# the next time. Built into pikachu (see src/ssh.cpp). Settings, all needed:
#   PIKACHU_RELEASES     where releases are downloaded from
#   PIKACHU_VERSION      the release, such as 0.2.6
#   PIKACHU_REMOTE_ARCH  x86_64 or arm64
#   PIKACHU_REMOTE       the file to make
set -eu

file=pikachu-linux-$PIKACHU_REMOTE_ARCH.tar.gz
base=$PIKACHU_RELEASES/download/v$PIKACHU_VERSION
die() { printf '%s\n' "$*" >&2; exit 1; }

command -v curl >/dev/null 2>&1 || die "curl is needed"
parent=$(dirname "$PIKACHU_REMOTE")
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
[ -f "$tmp/pikachu/bin/pikachu" ] || die "$file doesn't hold pikachu/bin/pikachu"
mv -f "$tmp/pikachu/bin/pikachu" "$PIKACHU_REMOTE"

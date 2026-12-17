#!/bin/sh
# Packs a release build into pikachu-<os>-<arch>.tar.gz, the archive install.sh and the Homebrew formula download.
#
#   packaging/package.sh <build-dir> <os> <arch> <out-dir>
#
# The archive holds one folder, pikachu/, laid out as `cmake --install` makes it: bin/pikachu, and the optional
# helpers in libexec/pikachu (pikachu finds them next to its own real path, through symlinks too).
set -eu

[ $# -eq 4 ] || { echo "usage: $0 <build-dir> <os> <arch> <out-dir>" >&2; exit 2; }
build=$1 os=$2 arch=$3 out=$4
src=$(cd "$(dirname "$0")/.." && pwd)

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
cmake --install "$build" --prefix "$stage/pikachu" --strip >/dev/null
cp "$src/LICENSE" "$src/THIRD_PARTY_NOTICES.md" "$src/README.md" "$stage/pikachu/"

if [ "$os" = macos ]; then
  # Apple silicon only runs signed code, and strip can leave a binary unsigned: sign everything ad hoc.
  for f in "$stage/pikachu/bin/pikachu" "$stage/pikachu/libexec/pikachu/pikachu-computer"; do
    [ -f "$f" ] && codesign --force --sign - "$f"
  done
fi

"$stage/pikachu/bin/pikachu" --version >/dev/null 2>&1 || [ "$os-$arch" = "macos-x86_64" ] ||
  { echo "the packed pikachu doesn't run" >&2; exit 1; }

mkdir -p "$out"
name=pikachu-$os-$arch.tar.gz
tar -czf "$out/$name" -C "$stage" pikachu
echo "$out/$name"

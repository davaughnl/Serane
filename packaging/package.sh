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

# Check it runs, where this machine can run it (a Mac runs both of its builds, x86_64 under Rosetta).
case "$(uname -s)-$(uname -m)" in
  Darwin-*) host_os=macos host_arch=any ;;
  Linux-aarch64 | Linux-arm64) host_os=linux host_arch=arm64 ;;
  Linux-x86_64) host_os=linux host_arch=x86_64 ;;
  *) host_os=other host_arch=other ;;
esac
if [ "$host_os" = "$os" ] && { [ "$host_arch" = any ] || [ "$host_arch" = "$arch" ]; }; then
  run="$stage/pikachu/bin/pikachu"
  [ "$os-$arch" = macos-x86_64 ] && [ "$(uname -m)" = arm64 ] && run="arch -x86_64 $run"
  $run --version >/dev/null 2>&1 || { echo "the packed pikachu doesn't run" >&2; exit 1; }
fi

mkdir -p "$out"
name=pikachu-$os-$arch.tar.gz
tar -czf "$out/$name" -C "$stage" pikachu
echo "$out/$name"

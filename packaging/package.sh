#!/bin/sh
# Packs a release build into serane-<os>-<arch>.tar.zst (the headline download, which install.sh prefers when a
# zstd extractor is available) and serane-<os>-<arch>.tar.gz (the fallback install.sh and the Homebrew formula use).
#
#   packaging/package.sh <build-dir> <os> <arch> <out-dir>
#
# The archive holds one folder, serane/, laid out as `cmake --install` makes it: bin/serane, and the optional
# helpers in libexec/serane (serane finds them next to its own real path, through symlinks too).
set -eu

[ $# -eq 4 ] || { echo "usage: $0 <build-dir> <os> <arch> <out-dir>" >&2; exit 2; }
build=$1 os=$2 arch=$3 out=$4
src=$(cd "$(dirname "$0")/.." && pwd)

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
cmake --install "$build" --prefix "$stage/serane" --strip >/dev/null
cp "$src/LICENSE" "$src/NOTICE" "$src/THIRD_PARTY_NOTICES.md" "$src/README.md" "$stage/serane/"

if [ "$os" = macos ]; then
  # Apple silicon only runs signed code, and strip can leave a binary unsigned: sign everything ad hoc.
  for f in "$stage/serane/bin/serane" "$stage/serane/libexec/serane/serane-computer"; do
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
  run="$stage/serane/bin/serane"
  [ "$os-$arch" = macos-x86_64 ] && [ "$(uname -m)" = arm64 ] && run="arch -x86_64 $run"
  $run --version >/dev/null 2>&1 || { echo "the packed serane doesn't run" >&2; exit 1; }
fi

command -v zstd >/dev/null 2>&1 || { echo "zstd is needed to pack the .tar.zst download" >&2; exit 1; }
mkdir -p "$out"
name=serane-$os-$arch
tar -cf "$stage/$name.tar" -C "$stage" serane
zstd -19 -q -f -o "$out/$name.tar.zst" "$stage/$name.tar"
gzip -9 -c "$stage/$name.tar" > "$out/$name.tar.gz"
echo "$out/$name.tar.zst"
echo "$out/$name.tar.gz"

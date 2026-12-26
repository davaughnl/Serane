#!/bin/sh
# Packs a release build into serane-<os>-<arch>.tar.zst (the headline download, which install.sh prefers if it can
# extract zstd) and .tar.gz (install.sh's fallback, and what the Homebrew formula uses).
#
#   packaging/package.sh <build-dir> <os> <arch> <out-dir>
#
# Each holds serane/ as `cmake --install` lays it out: bin/serane, and optional helpers in libexec/serane, which
# serane finds relative to its own real path, also through symlinks.
set -eu

[ $# -eq 4 ] || { echo "usage: $0 <build-dir> <os> <arch> <out-dir>" >&2; exit 2; }
build=$1 os=$2 arch=$3 out=$4
src=$(cd "$(dirname "$0")/.." && pwd)
die() { echo "$*" >&2; exit 1; }

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
root=$stage/serane
# Only serane's own files: on CMake older than 3.28 the fetched libraries of a static build bring install rules too.
cmake --install "$build" --prefix "$root" --strip --component serane >/dev/null
cp "$src/LICENSE" "$src/NOTICE" "$src/THIRD_PARTY_NOTICES.md" "$src/README.md" "$root/"

# Apple silicon runs only signed code, and strip can leave a binary unsigned, so sign ad hoc.
if [ "$os" = macos ]; then
  for f in "$root/bin/serane" "$root/libexec/serane/serane-computer"; do
    [ -f "$f" ] || continue
    codesign --force --sign - "$f"
  done
fi

# Smoke-test the binary if this machine can run it. A Mac runs both macOS builds (x86_64 under Rosetta).
case "$(uname -s)-$(uname -m)" in
  Darwin-*) host=macos-$arch ;;
  Linux-aarch64 | Linux-arm64) host=linux-arm64 ;;
  Linux-x86_64) host=linux-x86_64 ;;
  *) host=other ;;
esac
if [ "$host" = "$os-$arch" ]; then
  run=$root/bin/serane
  [ "$host" = macos-x86_64 ] && [ "$(uname -m)" = arm64 ] && run="arch -x86_64 $run"
  $run --version >/dev/null 2>&1 || die "the packed serane doesn't run"
fi

command -v zstd >/dev/null 2>&1 || die "zstd is needed to pack the .tar.zst download"
mkdir -p "$out"
name=serane-$os-$arch
tar -cf "$stage/$name.tar" -C "$stage" serane
zstd -19 -q -f -o "$out/$name.tar.zst" "$stage/$name.tar"
gzip -9 -c "$stage/$name.tar" > "$out/$name.tar.gz"
echo "$out/$name.tar.zst"
echo "$out/$name.tar.gz"

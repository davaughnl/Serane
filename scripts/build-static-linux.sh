#!/bin/sh
# Uses Zig to build self-contained Linux binaries (static musl, with libcurl and mbedTLS built in), on macOS or Linux.
#   scripts/build-static-linux.sh             x86_64 and aarch64
#   scripts/build-static-linux.sh aarch64     just one
# Writes dist/serane-<version>-linux-<arch>.tar.gz (binary, LICENSE, NOTICE, THIRD_PARTY_NOTICES.md) and dist/SHA256SUMS.
set -eu

die() { echo "build-static-linux: $*" >&2; exit 1; }
command -v zig >/dev/null || die "needs zig (https://ziglang.org/download)"
command -v cmake >/dev/null || die "needs cmake"
generator=
command -v ninja >/dev/null && generator="-G Ninja"

root=$(cd "$(dirname "$0")/.." && pwd)
dist=$root/dist
version=$(sed -n 's/^project(serane VERSION \([0-9.]*\).*/\1/p' "$root/CMakeLists.txt")
mkdir -p "$dist"

for arch in ${*:-x86_64 aarch64}; do
  case $arch in
    x86_64 | aarch64) ;;
    *) echo "build-static-linux: unknown architecture $arch (x86_64 or aarch64)" >&2; exit 2 ;;
  esac
  build=$root/build-linux-$arch
  # shellcheck disable=SC2086
  cmake -S "$root" -B "$build" $generator -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$root/cmake/toolchains/zig-linux-musl.cmake" \
    -DSERANE_ZIG_TARGET="$arch-linux-musl" -DSERANE_STATIC=ON
  cmake --build "$build" --target serane --parallel

  name=serane-$version-linux-$arch
  rm -rf "${build:?}/$name"
  mkdir -p "$build/$name"
  cp "$build/serane" "$root/LICENSE" "$root/NOTICE" "$root/THIRD_PARTY_NOTICES.md" "$build/$name/"
  tar -C "$build" -czf "$dist/$name.tar.gz" "$name"
  echo "built $dist/$name.tar.gz ($(wc -c < "$build/serane" | tr -d ' ') byte binary)"
done

cd "$dist"
if command -v sha256sum >/dev/null; then sha256=sha256sum; else sha256="shasum -a 256"; fi
$sha256 serane-*-linux-*.tar.gz > SHA256SUMS
cat SHA256SUMS

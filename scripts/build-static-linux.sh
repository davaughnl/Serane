#!/bin/sh
# Builds self-contained Linux binaries (static, musl, libcurl and mbedTLS built in) with Zig, from macOS or Linux.
#   scripts/build-static-linux.sh             x86_64 and aarch64
#   scripts/build-static-linux.sh aarch64     one of them
# Output: dist/pikachu-<version>-linux-<arch>.tar.gz (the binary, LICENSE, THIRD_PARTY_NOTICES.md) and SHA256SUMS.
set -eu

root=$(cd "$(dirname "$0")/.." && pwd)
command -v zig >/dev/null || { echo "build-static-linux: needs zig (https://ziglang.org/download)" >&2; exit 1; }
command -v cmake >/dev/null || { echo "build-static-linux: needs cmake" >&2; exit 1; }
generator=""
command -v ninja >/dev/null && generator="-G Ninja"

version=$(sed -n 's/^project(pikachu VERSION \([0-9.]*\).*/\1/p' "$root/CMakeLists.txt")
archs=${*:-x86_64 aarch64}
dist="$root/dist"
mkdir -p "$dist"

for arch in $archs; do
  case "$arch" in
    x86_64|aarch64) ;;
    *) echo "build-static-linux: unknown architecture $arch (x86_64 or aarch64)" >&2; exit 2 ;;
  esac
  build="$root/build-linux-$arch"
  # shellcheck disable=SC2086
  cmake -S "$root" -B "$build" $generator -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$root/cmake/toolchains/zig-linux-musl.cmake" \
    -DPIKACHU_ZIG_TARGET="$arch-linux-musl" -DPIKACHU_STATIC=ON -DPIKACHU_PIXEL_UI=OFF
  cmake --build "$build" --target pikachu --parallel

  name="pikachu-$version-linux-$arch"
  stage="$build/$name"
  rm -rf "$stage" && mkdir -p "$stage"
  cp "$build/pikachu" "$root/LICENSE" "$root/THIRD_PARTY_NOTICES.md" "$stage/"
  tar -C "$build" -czf "$dist/$name.tar.gz" "$name"
  echo "built $dist/$name.tar.gz ($(wc -c < "$build/pikachu" | tr -d ' ') byte binary)"
done

cd "$dist"
if command -v sha256sum >/dev/null; then sha256sum pikachu-*-linux-*.tar.gz > SHA256SUMS
else shasum -a 256 pikachu-*-linux-*.tar.gz > SHA256SUMS; fi
cat SHA256SUMS

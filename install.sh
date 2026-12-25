#!/bin/sh
# Installs serane from a GitHub release, on macOS (13 or later) or Linux (any distribution: the binary is static).
# On Windows, run it inside WSL.
#
#   curl -fsSL https://raw.githubusercontent.com/davaughnl/Serane/master/install.sh | sh
#
# Settings, as environment variables:
#   SERANE_INSTALL_VERSION   a version such as 1.0.0 (default: the latest release)
#   SERANE_INSTALL_DIR       where it's unpacked (default: ~/.local/share/serane)
#   SERANE_BIN_DIR           where the serane link goes (default: ~/.local/bin)
#   SERANE_RELEASES          where releases are downloaded from (default: this repository's GitHub releases)
#   SERANE_INSTALL_FORMAT    zst or gz (default: zst when a zstd extractor is available, else gz; the smaller
#                            .tar.zst is the headline download, .tar.gz is the fallback every system can open)
#
# Nothing outside those two folders is touched, and nothing needs sudo. Your settings and chats in ~/.serane are
# kept. To uninstall:
#   rm -rf ~/.local/share/serane ~/.local/bin/serane
set -eu

repo=davaughnl/Serane
home=${SERANE_INSTALL_DIR:-${XDG_DATA_HOME:-$HOME/.local/share}/serane}
bin_dir=${SERANE_BIN_DIR:-$HOME/.local/bin}
releases=${SERANE_RELEASES:-https://github.com/$repo/releases}

say() { printf 'serane: %s\n' "$*"; }
die() { printf 'serane: %s\n' "$*" >&2; exit 1; }

case "$(uname -s)" in
  Darwin) os=macos ;;
  Linux) os=linux ;;
  MINGW* | MSYS* | CYGWIN*) die "serane doesn't run on Windows itself; install it inside WSL: https://learn.microsoft.com/windows/wsl/install" ;;
  *) die "this installer is for macOS and Linux" ;;
esac
case "$(uname -m)" in
  arm64 | aarch64) arch=arm64 ;;
  x86_64 | amd64) arch=x86_64 ;;
  *) die "no release for $(uname -m) yet; build from source: https://github.com/$repo#build" ;;
esac
# A shell running under Rosetta reports x86_64 on an Apple silicon Mac; take the native build there.
if [ "$os" = macos ] && [ "$arch" = x86_64 ] && [ "$(sysctl -n sysctl.proc_translated 2>/dev/null)" = 1 ]; then arch=arm64; fi

# GNU tar lists --zstd but needs the zstd program for it; bsdtar (macOS) can have zstd built in.
has_zstd() { command -v zstd >/dev/null 2>&1 || tar --version 2>/dev/null | grep -q libzstd; }

case ${SERANE_INSTALL_FORMAT:-} in
  zst) format=zst ;;
  gz) format=gz ;;
  "") if has_zstd; then format=zst; else format=gz; fi ;;
  *) die "SERANE_INSTALL_FORMAT must be zst or gz" ;;
esac
if [ "$format" = zst ] && ! has_zstd; then
  die "no zstd extractor on this machine; rerun with SERANE_INSTALL_FORMAT=gz"
fi
file=serane-$os-$arch.tar.$format
if [ -n "${SERANE_INSTALL_VERSION:-}" ]; then
  base=$releases/download/v${SERANE_INSTALL_VERSION#v}
else
  base=$releases/latest/download
fi

command -v curl >/dev/null 2>&1 || die "curl is needed"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

say "downloading $file"
if ! curl -fsSL "$base/$file" -o "$tmp/$file"; then
  # Older releases have no .tar.zst; fall back to the .tar.gz every release carries.
  [ "$format" = zst ] || die "couldn't download $base/$file"
  format=gz
  file=serane-$os-$arch.tar.gz
  say "downloading $file"
  curl -fsSL "$base/$file" -o "$tmp/$file" || die "couldn't download $base/$file"
fi
curl -fsSL "$base/SHA256SUMS" -o "$tmp/SHA256SUMS" || die "couldn't download $base/SHA256SUMS"

want=$(awk -v f="$file" '$2 == f || $2 == "*" f {print $1}' "$tmp/SHA256SUMS")
[ -n "$want" ] || die "SHA256SUMS doesn't list $file"
if command -v sha256sum >/dev/null 2>&1; then
  got=$(sha256sum "$tmp/$file" | awk '{print $1}')
else
  got=$(shasum -a 256 "$tmp/$file" | awk '{print $1}')
fi
[ "$got" = "$want" ] || die "$file doesn't match its checksum; not installing it"

if [ "$format" = zst ]; then
  if command -v zstd >/dev/null 2>&1; then
    zstd -dc "$tmp/$file" > "$tmp/serane.tar" || die "couldn't unpack $file"
    tar -xf "$tmp/serane.tar" -C "$tmp"
  else
    tar --zstd -xf "$tmp/$file" -C "$tmp"
  fi
else
  tar -xzf "$tmp/$file" -C "$tmp"
fi
[ -x "$tmp/serane/bin/serane" ] || die "$file doesn't hold serane/bin/serane"
if ! version=$("$tmp/serane/bin/serane" --version 2>/dev/null | awk '{print $2}') || [ -z "$version" ]; then
  die "the downloaded serane doesn't run on this machine"
fi

# Each version gets its own folder, and `current` points at the one in use, so an update replaces nothing in place.
mkdir -p "$home" "$bin_dir"
rm -rf "${home:?}/$version"
mv "$tmp/serane" "$home/$version"
ln -sfn "$version" "$home/current"
ln -sf "$home/current/bin/serane" "$bin_dir/serane"
say "installed serane $version in $home/$version"

case ":$PATH:" in
  *":$bin_dir:"*) say "run: serane --help" ;;
  *)
    say "$bin_dir isn't on your PATH. Add it, for example:"
    printf '    echo '\''export PATH="%s:$PATH"'\'' >> ~/.%src\n' "$bin_dir" "$(basename "${SHELL:-sh}")"
    ;;
esac

#!/bin/sh
# Installs serane from a GitHub release on macOS (13 or later) or Linux (any distribution, as the binary is static).
# On Windows, use WSL.
#
#   curl -fsSL https://raw.githubusercontent.com/davaughnl/Serane/master/install.sh | sh
#
# Optional environment variables:
#   SERANE_INSTALL_VERSION   version to install, such as 1.0.0 (default: the latest release)
#   SERANE_INSTALL_DIR       where to unpack it (default: ~/.local/share/serane)
#   SERANE_BIN_DIR           where to put the serane link (default: ~/.local/bin)
#   SERANE_RELEASES          where to download releases from (default: this repository's GitHub releases)
#   SERANE_INSTALL_FORMAT    zst (smaller, the default if a zstd extractor is available) or gz (opens everywhere)
#
# It needs no sudo and touches nothing outside those two folders. Settings and chats in ~/.serane are kept.
# To uninstall:
#   rm -rf ~/.local/share/serane ~/.local/bin/serane
set -eu

repo=davaughnl/Serane
home=${SERANE_INSTALL_DIR:-${XDG_DATA_HOME:-$HOME/.local/share}/serane}
bin_dir=${SERANE_BIN_DIR:-$HOME/.local/bin}
releases=${SERANE_RELEASES:-https://github.com/$repo/releases}
case $home in /*) ;; *) home=$PWD/$home ;; esac  # the command links into it, so a relative path would break

say() { printf 'serane: %s\n' "$*"; }
die() { printf 'serane: %s\n' "$*" >&2; exit 1; }
has() { command -v "$1" >/dev/null 2>&1; }

# Sets os and arch to the names releases use.
detect_platform() {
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
  # Under Rosetta, an Apple silicon Mac reports x86_64. Install the native build.
  if [ "$os-$arch" = macos-x86_64 ] && [ "$(sysctl -n sysctl.proc_translated 2>/dev/null)" = 1 ]; then arch=arm64; fi
}

# GNU tar knows --zstd but runs the zstd program for it; bsdtar (macOS) may have zstd built in.
has_zstd() { has zstd || tar --version 2>/dev/null | grep -q libzstd; }

choose_format() {
  case ${SERANE_INSTALL_FORMAT:-} in
    zst) has_zstd || die "no zstd extractor on this machine; rerun with SERANE_INSTALL_FORMAT=gz"; format=zst ;;
    gz) format=gz ;;
    "") if has_zstd; then format=zst; else format=gz; fi ;;
    *) die "SERANE_INSTALL_FORMAT must be zst or gz" ;;
  esac
}

download() {
  file=serane-$os-$arch.tar.$format
  say "downloading $file"
  curl -fsSL "$base/$file" -o "$tmp/$file"
}

fetch_archive() {
  download && return
  # Older releases have no .tar.zst, but every release has a .tar.gz.
  [ "$format" = zst ] || die "couldn't download $base/$file"
  format=gz
  download || die "couldn't download $base/$file"
}

sha256() {
  if has sha256sum; then sha256sum "$1"; else shasum -a 256 "$1"; fi | awk '{print $1}'
}

verify_archive() {
  curl -fsSL "$base/SHA256SUMS" -o "$tmp/SHA256SUMS" || die "couldn't download $base/SHA256SUMS"
  want=$(awk -v f="$file" '$2 == f || $2 == "*" f {print $1}' "$tmp/SHA256SUMS")
  [ -n "$want" ] || die "SHA256SUMS doesn't list $file"
  [ "$(sha256 "$tmp/$file")" = "$want" ] || die "$file doesn't match its checksum; not installing it"
}

unpack() {
  if [ "$format" = gz ]; then
    tar -xzf "$tmp/$file" -C "$tmp"
  elif has zstd; then
    zstd -dc "$tmp/$file" > "$tmp/serane.tar" || die "couldn't unpack $file"
    tar -xf "$tmp/serane.tar" -C "$tmp"
  else
    tar --zstd -xf "$tmp/$file" -C "$tmp"
  fi
}

# Sets version to what the unpacked binary says it is.
check_binary() {
  [ -x "$tmp/serane/bin/serane" ] || die "$file doesn't hold serane/bin/serane"
  if ! version=$("$tmp/serane/bin/serane" --version 2>/dev/null | awk '{print $2}') || [ -z "$version" ]; then
    die "the downloaded serane doesn't run on this machine"
  fi
}

# One folder per version, with `current` pointing at the one in use, so an update never overwrites files in place.
install_version() {
  mkdir -p "$home" "$bin_dir"
  # Moved in beside the old copy first: that can fail (a full disk), and the version in use must survive it.
  rm -rf "${home:?}/$version.new"
  mv "$tmp/serane" "$home/$version.new"
  rm -rf "${home:?}/$version"
  mv "$home/$version.new" "$home/$version"
  ln -sfn "$version" "$home/current"
  ln -sf "$home/current/bin/serane" "$bin_dir/serane"
  say "installed serane $version in $home/$version"
}

next_step() {
  case ":$PATH:" in
    *":$bin_dir:"*) say "run: serane --help" ;;
    *)
      say "$bin_dir isn't on your PATH. Add it, for example:"
      printf '    echo '\''export PATH="%s:$PATH"'\'' >> ~/.%src\n' "$bin_dir" "$(basename "${SHELL:-sh}")"
      ;;
  esac
}

main() {
  detect_platform
  choose_format

  base=$releases/latest/download
  [ -z "${SERANE_INSTALL_VERSION:-}" ] || base=$releases/download/v${SERANE_INSTALL_VERSION#v}

  has curl || die "curl is needed"
  tmp=$(mktemp -d)
  trap 'rm -rf "$tmp"' EXIT

  fetch_archive
  verify_archive
  unpack
  check_binary
  install_version
  next_step
}

# Last, so a script cut short while being piped to sh does nothing.
main

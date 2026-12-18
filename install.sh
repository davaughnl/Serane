#!/bin/sh
# Installs pikachu from a GitHub release, on macOS (13 or later) or Linux (any distribution: the binary is static).
# On Windows, run it inside WSL.
#
#   curl -fsSL https://raw.githubusercontent.com/govijr/Pikachu/master/install.sh | sh
#
# Settings, as environment variables:
#   PIKACHU_INSTALL_VERSION   a version such as 0.1.0 (default: the latest release)
#   PIKACHU_INSTALL_DIR       where it's unpacked (default: ~/.local/share/pikachu)
#   PIKACHU_BIN_DIR           where the pikachu link goes (default: ~/.local/bin)
#   PIKACHU_RELEASES          where releases are downloaded from (default: this repository's GitHub releases)
#
# Nothing outside those two folders is touched, and nothing needs sudo. Your settings and chats in ~/.pikachu are
# kept. To uninstall:
#   rm -rf ~/.local/share/pikachu ~/.local/bin/pikachu
set -eu

repo=govijr/Pikachu
home=${PIKACHU_INSTALL_DIR:-${XDG_DATA_HOME:-$HOME/.local/share}/pikachu}
bin_dir=${PIKACHU_BIN_DIR:-$HOME/.local/bin}
releases=${PIKACHU_RELEASES:-https://github.com/$repo/releases}

say() { printf 'pikachu: %s\n' "$*"; }
die() { printf 'pikachu: %s\n' "$*" >&2; exit 1; }

case "$(uname -s)" in
  Darwin) os=macos ;;
  Linux) os=linux ;;
  MINGW* | MSYS* | CYGWIN*) die "pikachu doesn't run on Windows itself; install it inside WSL: https://learn.microsoft.com/windows/wsl/install" ;;
  *) die "this installer is for macOS and Linux" ;;
esac
case "$(uname -m)" in
  arm64 | aarch64) arch=arm64 ;;
  x86_64 | amd64) arch=x86_64 ;;
  *) die "no release for $(uname -m) yet; build from source: https://github.com/$repo#build" ;;
esac
# A shell running under Rosetta reports x86_64 on an Apple silicon Mac; take the native build there.
if [ "$os" = macos ] && [ "$arch" = x86_64 ] && [ "$(sysctl -n sysctl.proc_translated 2>/dev/null)" = 1 ]; then arch=arm64; fi

file=pikachu-$os-$arch.tar.gz
if [ -n "${PIKACHU_INSTALL_VERSION:-}" ]; then
  base=$releases/download/v${PIKACHU_INSTALL_VERSION#v}
else
  base=$releases/latest/download
fi

command -v curl >/dev/null 2>&1 || die "curl is needed"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

say "downloading $file"
curl -fsSL "$base/$file" -o "$tmp/$file" || die "couldn't download $base/$file"
curl -fsSL "$base/SHA256SUMS" -o "$tmp/SHA256SUMS" || die "couldn't download $base/SHA256SUMS"

want=$(awk -v f="$file" '$2 == f || $2 == "*" f {print $1}' "$tmp/SHA256SUMS")
[ -n "$want" ] || die "SHA256SUMS doesn't list $file"
if command -v sha256sum >/dev/null 2>&1; then
  got=$(sha256sum "$tmp/$file" | awk '{print $1}')
else
  got=$(shasum -a 256 "$tmp/$file" | awk '{print $1}')
fi
[ "$got" = "$want" ] || die "$file doesn't match its checksum; not installing it"

tar -xzf "$tmp/$file" -C "$tmp"
[ -x "$tmp/pikachu/bin/pikachu" ] || die "$file doesn't hold pikachu/bin/pikachu"
if ! version=$("$tmp/pikachu/bin/pikachu" --version 2>/dev/null | awk '{print $2}') || [ -z "$version" ]; then
  die "the downloaded pikachu doesn't run on this machine"
fi

# Each version gets its own folder, and `current` points at the one in use, so an update replaces nothing in place.
mkdir -p "$home" "$bin_dir"
rm -rf "${home:?}/$version"
mv "$tmp/pikachu" "$home/$version"
ln -sfn "$version" "$home/current"
ln -sf "$home/current/bin/pikachu" "$bin_dir/pikachu"
say "installed pikachu $version in $home/$version"

case ":$PATH:" in
  *":$bin_dir:"*) say "run: pikachu --help" ;;
  *)
    say "$bin_dir isn't on your PATH. Add it, for example:"
    printf '    echo '\''export PATH="%s:$PATH"'\'' >> ~/.%src\n' "$bin_dir" "$(basename "${SHELL:-sh}")"
    ;;
esac

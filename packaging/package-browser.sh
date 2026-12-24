#!/bin/sh
# Packs Playwright into serane-browser.tar.gz, which serane downloads the first time --browser is used. It's the same
# for every system. Run `npm ci --prefix automation --ignore-scripts` first.
#
#   packaging/package-browser.sh <out-dir>
set -eu

[ $# -eq 1 ] || { echo "usage: $0 <out-dir>" >&2; exit 2; }
src=$(cd "$(dirname "$0")/.." && pwd)
[ -f "$src/automation/node_modules/playwright-core/index.mjs" ] || {
  echo "run first: npm ci --prefix automation --ignore-scripts" >&2
  exit 1
}
mkdir -p "$1"
tar -czf "$1/serane-browser.tar.gz" -C "$src/automation/node_modules" playwright-core
echo "$1/serane-browser.tar.gz"

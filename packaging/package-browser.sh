#!/bin/sh
# Packs Playwright into serane-browser.tar.gz, which serane downloads the first time --browser is used (one archive
# for every system). Run `npm ci --prefix automation --ignore-scripts` first.
#
#   packaging/package-browser.sh <out-dir>
set -eu

[ $# -eq 1 ] || { echo "usage: $0 <out-dir>" >&2; exit 2; }
modules=$(cd "$(dirname "$0")/.." && pwd)/automation/node_modules
[ -f "$modules/playwright-core/index.mjs" ] || {
  echo "run first: npm ci --prefix automation --ignore-scripts" >&2
  exit 1
}
archive=$1/serane-browser.tar.gz
mkdir -p "$1"
tar -czf "$archive" -C "$modules" playwright-core
echo "$archive"

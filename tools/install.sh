#!/bin/bash
# install.sh <folder> [cef folder]: puts libcefoff.so, cefoff-host and CEF (as a link, 1.5 GB) into a folder a program can use.
set -e
root=$(cd "$(dirname "$0")/.." && pwd)
to=${1:?usage: install.sh <folder> [cef folder]}
cef=$(realpath "${2:-$root/build/out/cef}")
[ -e "$cef/libcef.so" ] || { echo "no libcef.so in $cef" >&2; exit 1; }
[ -x "$root/build/out/cefoff-host" ] || { echo "build it first (README.md)" >&2; exit 1; }
mkdir -p "$to"
install -m 755 "$root/build/out/cefoff-host" "$root/build/out/libcefoff.so" "$to/"
ln -sfnT "$cef" "$to/cef"
echo "installed in $to (CEF: $cef)"

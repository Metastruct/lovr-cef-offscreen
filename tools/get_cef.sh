#!/bin/bash
# Fetches the CEF this is tested with (332 MB, 1.5 GB unpacked) into third_party/dist/cef.
set -e
cd "$(dirname "$0")/.."
version='156.0.14+g4fa4ab5+chromium-156.0.8078.48'
sha1=d091c82a8655113a34616c08cb340bf92310298d # from the .sha1 next to the file
dist=third_party/dist
[ ! -e $dist/cef ] || { echo "$dist/cef is there already"; exit 0; }
mkdir -p $dist
curl --fail -o $dist/cef.tar.bz2 "https://cef-builds.spotifycdn.com/cef_binary_${version//+/%2B}_linux64_minimal.tar.bz2"
echo "$sha1  $dist/cef.tar.bz2" | sha1sum -c
mkdir $dist/unpack
tar xjf $dist/cef.tar.bz2 -C $dist/unpack --strip-components=1 --no-same-owner
mv $dist/unpack $dist/cef
rm $dist/cef.tar.bz2

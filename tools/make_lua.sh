#!/bin/bash
# Writes bindings/cefoff.lua: the header's declarations plus bindings/cefoff.in.lua. Run it after changing either.
set -e
cd "$(dirname "$0")/.."
{
	echo "-- Made by tools/make_lua.sh from include/cefoff.h and bindings/cefoff.in.lua: change those, not this file."
	awk '/^@CDEF@$/ { while ((getline l < "/dev/stdin") > 0) print l; next } { print }' bindings/cefoff.in.lua \
		< <(gcc -E -P -DCEFOFF_API= include/cefoff.h | sed -n '/typedef struct cefoff cefoff;/,$p')
} > bindings/cefoff.lua

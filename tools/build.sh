#!/bin/sh
# Builds the live-test tools into build/tools with the Command Line Tools only.
set -e
cd "$(dirname "$0")/.."
out=build/tools
mkdir -p "$out"
build() { # name, extra flags...
    name=$1; shift
    src="tools/${name#hm}/${name#hm}.m"
    [ "$out/$name" -nt "$src" ] && [ "$out/$name" -nt tools/testwin/Info.plist ] && return 0
    xcrun clang -O2 -fobjc-arc -Wall -Wextra -Wno-unused-parameter -framework AppKit "$@" "$src" -o "$out/$name"
}
# The embedded Info.plist gives the bare binary a bundle id, like a real app.
build hmtestwin -Wl,-sectcreate,__TEXT,__info_plist,tools/testwin/Info.plist
build winpos
build hminput

#!/usr/bin/env bash
# Use a configured Linux Ninja build so these standalone tests compile with
# the same guest declarations as the game. No game files or audio required.
set -euo pipefail
cd "$(dirname "$0")/../.."
build_dir=${1:-build/linux}
flags=$(grep -A6 '^build CMakeFiles/Peggle2.dir/input.cpp.o:' "$build_dir/build.ninja" |
    sed -n -e 's/^  INCLUDES = //p' -e 's/^  DEFINES = //p')
test -n "$flags"
testdir=$(mktemp -d)
for name in controller button_prompts lobby board_images; do
    # Section GC keeps only the tested host paths, excluding unlinked guest calls.
    "${CXX:-clang++}" -std=c++20 -O1 -ffunction-sections -fdata-sections -Wl,--gc-sections \
        $flags "tools/tests/${name}_test.cpp" runtime/settings.cpp -lSDL2 -o "$testdir/$name"
    "$testdir/$name"
done

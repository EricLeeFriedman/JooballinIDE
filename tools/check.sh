#!/bin/sh
# check.sh - the Linux pre-push check: builds every target that builds off
# Windows (core, dump tool, core tests) with Ninja and runs CTest.
#
#   tools/check.sh            Debug, in build-linux-debug/
#   tools/check.sh --release  Release, in build-linux-release/
#   tools/check.sh --all      both
#
# It does not prove the Windows app builds: win32_*.cpp, platform_win32.cpp
# and render_d3d11.cpp are only compiled by MSVC (CI or a Windows machine).
set -e
cd "$(dirname "$0")/.."
configs=Debug
[ "$1" = "--release" ] && configs=Release
[ "$1" = "--all" ] && configs="Debug Release"
for config in $configs; do
    dir="build-linux-$(echo "$config" | tr 'A-Z' 'a-z')"
    cmake -S . -B "$dir" -G Ninja -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE="$config" > /dev/null
    if ! cmake --build "$dir" --parallel > "$dir/build.log" 2>&1; then
        grep -v '^\[' "$dir/build.log"
        echo "check.sh: $config build failed"
        exit 1
    fi
    if ! ctest --test-dir "$dir" --output-on-failure --no-tests=error > "$dir/test.log" 2>&1; then
        grep -v '^ok' "$dir/test.log"
        echo "check.sh: $config tests failed"
        exit 1
    fi
    echo "check.sh: $config build and tests passed"
done

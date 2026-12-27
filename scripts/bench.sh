#!/bin/sh
# Benchmark a release extension. Usage: scripts/bench.sh [--vs-x12] [MB per file] [files]
set -eu
compare=
if [ "${1:-}" = --vs-x12 ]; then
    compare=--vs-x12
    shift
fi
if [ "$#" -gt 2 ]; then
    echo "usage: scripts/bench.sh [--vs-x12] [MB per file] [files]" >&2
    exit 2
fi
for size in "$@"; do
    case "$size" in
        '' | *[!0-9]*) echo "expected numeric MB per file and file count" >&2; exit 2 ;;
    esac
done
cd "$(dirname "$0")/.."
run_quiet() {
    log=$(mktemp)
    if ! "$@" >"$log" 2>&1; then
        cat "$log" >&2
        rm -f "$log"
        exit 1
    fi
    rm -f "$log"
}
extension=${DUCKDB_X12_EXTENSION:-"$PWD/build/release/extension/x12_scanner/x12_scanner.duckdb_extension"}
if [ ! -f "$extension" ]; then
    if [ -n "${DUCKDB_X12_EXTENSION:-}" ]; then
        echo "extension does not exist: $extension" >&2
    else
        echo "release extension does not exist: $extension" >&2
        echo "Build it using the README's build instructions, or set DUCKDB_X12_EXTENSION." >&2
    fi
    exit 1
fi
[ -f third_party/libduckdb/duckdb.h ] || scripts/download_duckdb.sh 2.0.1
run_quiet cmake --preset release
run_quiet cmake --build --preset release --target x12_bench
cache=build/check/release/CMakeCache.txt
build_type=$(sed -n 's/^CMAKE_BUILD_TYPE:[A-Z]*=//p' "$cache")
compiler=$(sed -En 's/^set\(CMAKE_CXX_COMPILER_(ID|VERSION) "(.*)"\)$/\2/p' \
    build/check/release/CMakeFiles/*/CMakeCXXCompiler.cmake | tr '\n' ' ')
if [ "$build_type" != Release ]; then
    echo "refusing to benchmark a $build_type build" >&2
    exit 1
fi
case "$(uname -s)" in
MINGW* | MSYS* | CYGWIN*) PATH="$PWD/third_party/libduckdb:$PATH" ;; # duckdb.dll
esac
if [ "$(uname -s)" = Darwin ]; then
    cpu=$(sysctl -n machdep.cpu.brand_string 2>/dev/null) || cpu=$(uname -m)
    cores=$(sysctl -n hw.ncpu 2>/dev/null) || cores=$(getconf _NPROCESSORS_ONLN)
else
    cpu=$(sed -n 's/^model name[[:space:]]*: //p' /proc/cpuinfo | head -n 1)
    cores=$(nproc)
fi
echo "$cpu, $cores cores, $(uname -sm), ${compiler}$build_type"
build/check/release/x12_bench "$extension" "${1:-256}" "${2:-4}" ${compare:+"$compare"}

#!/bin/bash
set -euo pipefail
project_root=$(cd -- "$(dirname -- "$0")/.." && pwd)
source_root=$(cd -- "${1:?Usage: tests/run.sh PATCHED_SOURCE_DIR}" && pwd)
test_build=$(mktemp -d)
trap 'rm -rf -- "$test_build"' EXIT
cd -- "$source_root"
make -j"$(nproc)" BLAKE_SRCS= BLAKE_CFLAGS= LDLIBS=-lb2
cc -g -O1 -I. -c -Dmain=babeld_main babeld.c -o "$test_build/babeld.o"
objects=()
for object in ./*.o; do
    case "$object" in ./babeld.o|./message.o) continue ;; esac
    objects+=("$object")
done
cc -g -O1 -I. "$project_root/tests/metrics.c" "$test_build/babeld.o" \
    "${objects[@]}" rfc6234/sha224-256.o -lb2 -lrt \
    -Wl,--wrap=clock_gettime -Wl,--wrap=kernel_route -o "$test_build/metrics"
"$test_build/metrics"

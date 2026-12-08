#!/usr/bin/env bash
set -euo pipefail

build_dir=${1:-build}
nm_tool=${NM:-nm}

for object in \
    "$build_dir/CMakeFiles/bastion_daemon.dir/src/watchdog.c.o" \
    "$build_dir/CMakeFiles/bastion_daemon.dir/src/telemetry.c.o"; do
    if [[ ! -f "$object" ]]; then
        printf 'missing expected hot-path object: %s\n' "$object" >&2
        exit 1
    fi
    if "$nm_tool" -u "$object" | grep -E \
        '[[:space:]](malloc|calloc|realloc|free)(@[^[:space:]]*)?$'; then
        printf 'heap allocation symbol found in %s\n' "$object" >&2
        exit 1
    fi
done

printf 'hot-path symbol audit passed: no allocator references\n'

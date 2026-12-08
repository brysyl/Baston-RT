#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cc=${CC:-cc}

for source in \
    src/main.c \
    src/worker.c \
    src/watchdog.c \
    src/fault_handler.c \
    src/telemetry.c; do
    printf 'QNX-guarded syntax check: %s\n' "$source"
    "$cc" -std=c17 -D_POSIX_C_SOURCE=200809L -D__QNXNTO__ \
        -Wall -Wextra -Werror -pthread -fsyntax-only \
        -I"$root/tests/qnx_stubs" -I"$root/include" "$root/$source"
done

printf 'QNX ABI stub syntax checks passed (not an SDP target build)\n'

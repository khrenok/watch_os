#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# run_host_tests.sh — run every SWOS component's host unit tests, then
# smoke-compile main.cpp against the fake kernel. No ESP-IDF needed.
#
#   bash tools/run_host_tests.sh          # build + run all suites
#   TSAN=1 bash tools/run_host_tests.sh   # ... under ThreadSanitizer

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
rc=0

for t in "$ROOT"/components/*/test; do
    [ -f "$t/Makefile" ] || continue
    echo "==> $(basename "$(dirname "$t")")"
    if [ "${TSAN:-0}" = "1" ]; then
        make -C "$t" clean >/dev/null
        if ! make -C "$t" asan; then
            rc=1
        fi
    else
        make -C "$t" clean >/dev/null
        if ! make -C "$t" run; then
            rc=1
        fi
    fi
done

echo "==> main.cpp host smoke compile"
g++ -std=c++17 -Og -Wall -Wextra -Werror -fno-exceptions -fno-rtti -pthread \
    -DSWOS_HOST_TEST \
    -I"$ROOT/components/swos_rtos/include" \
    -I"$ROOT/components/swos_rtos/host" \
    -I"$ROOT/components/swos_rtos/host/stubs" \
    -I"$ROOT/components/swos_os/include" \
    -I"$ROOT/components/swos_com/include" \
    -I"$ROOT/components/swos_mem/include" \
    -I"$ROOT/components/swos_io/include" \
    -I"$ROOT/components/swos_wdg/include" \
    -I"$ROOT/components/swos_syscall/include" \
    -c "$ROOT/main/main.cpp" -o /tmp/swos_main_host.o || rc=1

echo
if [ "$rc" -eq 0 ]; then
    echo "ALL HOST TESTS PASSED"
else
    echo "HOST TESTS FAILED"
fi
exit "$rc"

#!/usr/bin/env bash
# ps3recomp - the PlayStation 5 host's memory code against a stand-in for the
# console's kernel, on this machine (Linux x86-64).
#
#   tools/ps5/test_vm.sh [host.c]
#
# Builds runtime/platform/ps5/tests/ps5_vm_test.c with the runtime's own
# console_vm.c, win32_compat.c, vm_watch.c and ps5/ps5_host.c, as a console
# build compiles them, and runs it: eight threads committing a guest arena on
# first touch, on a kernel that hands out dirty memory and is slow to return
# from a call that opens it. See the test for what the stand-in does and what
# it cannot show. Another host file can be given in place of ps5_host.c (an
# older revision, to see the test catch what it is for).
#
#   PS5_PAYLOAD_SDK   the payload SDK: its ps5platform headers are read
#   CC                the compiler (default cc)
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(cd -- "$here/../.." && pwd)
sdk=${PS5_PAYLOAD_SDK:?set PS5_PAYLOAD_SDK to the PS5 payload SDK}
[[ -f $sdk/target/include/ps5platform/kernel.h ]] || { echo "no ps5platform headers in $sdk/target/include" >&2; exit 2; }
p="$root/runtime/platform"
host=${1:-$p/ps5/ps5_host.c}
out=${TMPDIR:-/tmp}/ps5_vm_test.$$
cc=${CC:-cc}
# -idirafter: only <ps5platform/...> is taken from the SDK, every other header
# is this machine's. PS3RECOMP_PS5_HOST_TEST is what lets ps5_host.c be
# compiled where __PROSPERO__ is not defined; the shim's own files are
# compiled for the machine the test runs on.
"$cc" -std=gnu17 -O1 -g -Wall -Wextra -Wno-unused-parameter -fno-strict-aliasing \
    -DPS3RECOMP_HOST_CONSOLE=1 -DPS3RECOMP_PS5_HOST_TEST -D_GNU_SOURCE \
    -I"$root/include" -I"$p" -idirafter "$sdk/target/include" \
    "$p/ps5/tests/ps5_vm_test.c" "$host" "$p/console_vm.c" "$p/win32_compat.c" "$p/vm_watch.c" \
    -o "$out" -lpthread -ldl -lm
status=0
"$out" || status=$?
rm -f "$out"
exit $status

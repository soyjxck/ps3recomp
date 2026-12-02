#!/usr/bin/env bash
# ps3recomp - the PlayStation 4's memory code against a stand-in for the
# console's kernel, on this machine (Linux x86-64).
#
#   tools/ps4/test_vm.sh
#
# Builds runtime/platform/ps4/tests/ps4_vm_test.c with the runtime's own
# console_vm.c, win32_compat.c, vm_watch.c and ps4/ps4_host.c, as a console
# build compiles them (__ORBIS__), and runs it. See the test for what the
# stand-in does and what it cannot show.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(cd -- "$here/../.." && pwd)
out=${1:-${TMPDIR:-/tmp}/ps4_vm_test.$$}
cc=${CC:-cc}
p="$root/runtime/platform"
"$cc" -std=gnu17 -O1 -g -Wall -Wextra -Wno-unused-parameter -fno-strict-aliasing \
    -D__ORBIS__ -DPS3RECOMP_PS4_HOST_TEST -D_GNU_SOURCE -I"$root/include" -I"$p" \
    "$p/ps4/tests/ps4_vm_test.c" "$p/ps4/ps4_host.c" "$p/console_vm.c" "$p/win32_compat.c" "$p/vm_watch.c" \
    -o "$out" -lpthread -ldl -lm
PS3_CONSOLE_LOG=klog PS3_CONSOLE_GUARD=0 "$out"
status=$?
rm -f "$out"
exit $status

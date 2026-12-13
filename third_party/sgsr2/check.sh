#!/bin/sh
# Host-side check for third_party/sgsr2: regenerate the HLSL header, compare
# it with the checked-in one, and translate both shaders to SPIR-V with the
# same glslang invocation the Vulkan engine uses (rsx_shader_spirv.cpp).
#
#   third_party/sgsr2/check.sh [glslangValidator]
#
# Needs python3 and glslangValidator; spirv-dis and cc are used when present.
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
GLSLANG=${1:-glslangValidator}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/sgsr2-check.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM

fail=0

echo "== header =="
python3 "$HERE/gen_sgsr2_hlsl.py" > "$TMP/sgsr2_hlsl.h"
if cmp -s "$TMP/sgsr2_hlsl.h" "$HERE/sgsr2_hlsl.h"; then
    echo "ok: sgsr2_hlsl.h is gen_sgsr2_hlsl.py's output"
else
    echo "FAIL: sgsr2_hlsl.h differs from gen_sgsr2_hlsl.py's output" >&2
    diff -u "$HERE/sgsr2_hlsl.h" "$TMP/sgsr2_hlsl.h" || true
    fail=1
fi
if command -v cc >/dev/null 2>&1; then
    cp "$HERE/sgsr2_hlsl.h" "$TMP/sgsr2_hlsl.h"
    printf '#include "sgsr2_hlsl.h"\nint main(void) { return (int)sizeof kSgsr2ConvertHLSL + (int)sizeof kSgsr2UpscaleHLSL; }\n' > "$TMP/header.c"
    if cc -std=c99 -Wall -Wextra -Werror -fsyntax-only -I"$TMP" "$TMP/header.c"; then
        echo "ok: sgsr2_hlsl.h compiles as C"
    else
        echo "FAIL: sgsr2_hlsl.h does not compile" >&2
        fail=1
    fi
fi

echo "== shaders =="
for name in sgsr2_convert sgsr2_upscale; do
    cp "$HERE/$name.hlsl" "$TMP/$name.hlsl"
    echo "-- $name.hlsl"
    if "$GLSLANG" -D -V --target-env vulkan1.3 -S frag -e main "$TMP/$name.hlsl" -o "$TMP/$name.spv"; then
        printf 'ok: %s bytes of SPIR-V, sha256 %s\n' \
            "$(wc -c < "$TMP/$name.spv" | tr -d ' ')" \
            "$(sha256sum "$TMP/$name.spv" | cut -d' ' -f1)"
    else
        echo "FAIL: $name.hlsl did not compile" >&2
        fail=1
    fi
done

if [ "$fail" -ne 0 ]; then
    echo "FAILED" >&2
    exit 1
fi
echo "== all checks passed =="

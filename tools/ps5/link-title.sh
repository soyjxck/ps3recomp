#!/usr/bin/env bash
# ps3recomp - link a PlayStation 5 title and lay out its folder.
#
#   tools/ps5/link-title.sh --out DIR --title-id PPSA93100 --name "Title" \
#       [--version 01.000.000] [--icon icon0.png] [--flexible-mb 448..1024] [--hfr] \
#       [--download-mb 256] [--work DIR] -- OBJECT_OR_ARCHIVE...
#
# The console does not run what a linker writes. A title is linked as a
# position-independent ELF together with the whole Vulkan driver (RADV, built
# for the console by the PS5_Vulkan project) and the payload SDK's platform
# layer, then converted to the console's executable format and signed as a
# fake SELF. Every step here is PS5_Vulkan's own: its link recipe
# (tools/radv-link.sh: the driver whole, the heap and thread wraps, the C
# library names bound to the platform layer), its start-up code, its native
# tool and its libc.prx, in the order its titles use them.
#
# DIR/<TITLE_ID>/ is what goes to the console (/data/homebrew/<TITLE_ID>/,
# which the title sees as /app0/):
#
#   eboot.bin              the title
#   sce_module/libc.prx    the C library module titles load
#   sce_sys/param.json     the identity (written here)
#   sce_sys/icon0.png      the home-screen icon
#
# and DIR/<TITLE_ID>.elf is the linked ELF before conversion: keep it, crash
# addresses are symbolised against it.
#
# exit() is wrapped (to __wrap_exit, which the runtime's PS5 host defines): a
# title that exits is reported by the console as a crash; it has to ask the
# shell to close it.
#
#   PS5_PAYLOAD_SDK   the PS5 payload SDK (the fork with libps5platform)
#   PS5_VULKAN_DIR    a PS5_Vulkan checkout with its RADV release archive,
#                     native tool and libc.prx built
#   RADV_ARCHIVE      another driver archive than that checkout's
#   PS5_CLANG         the host clang the SDK's wrappers drive (default: clang)
set -euo pipefail

usage() { sed -n '3,8p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2; exit 2; }

out= title_id= name= version=01.000.000 icon= flexible_mb= hfr=0 work= download_mb=256
while [[ $# -gt 0 ]]; do
    case $1 in
        --out) out=$2; shift 2 ;;
        --title-id) title_id=$2; shift 2 ;;
        --name) name=$2; shift 2 ;;
        --version) version=$2; shift 2 ;;
        --icon) icon=$2; shift 2 ;;
        --flexible-mb) flexible_mb=$2; shift 2 ;;
        # the room /download0 is given: what a title writes when its content
        # is read-only (an image, a package) has to fit in it
        --download-mb) download_mb=$2; shift 2 ;;
        --hfr) hfr=1; shift ;;
        --work) work=$2; shift 2 ;;
        --) shift; break ;;
        *) usage ;;
    esac
done
inputs=("$@")
[[ -n $out && -n $name && ${#inputs[@]} -gt 0 ]] || usage
[[ $title_id =~ ^PPSA[0-9]{5}$ ]] || { echo "--title-id is PPSA and five digits" >&2; exit 2; }
[[ $version =~ ^[0-9]{2}\.[0-9]{3}\.[0-9]{3}$ ]] || { echo "--version is NN.NNN.NNN" >&2; exit 2; }
[[ $download_mb =~ ^[1-9][0-9]{0,4}$ ]] || { echo "--download-mb is a number of MiB, 1 or more" >&2; exit 2; }

sdk=${PS5_PAYLOAD_SDK:?set PS5_PAYLOAD_SDK to the PS5 payload SDK}
vulkan=${PS5_VULKAN_DIR:?set PS5_VULKAN_DIR to a PS5_Vulkan checkout}
archive=${RADV_ARCHIVE:-$vulkan/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a}
export PS5_CLANG=${PS5_CLANG:-$(command -v clang || true)}
tool="$vulkan/build/host/ps5-native-tool"
native="$vulkan/tooling/native"
work=${work:-$out/.link-$title_id}
app="$out/$title_id"

for file in "$archive" "$tool" "$sdk/bin/prospero-lld" "$vulkan/tools/radv-link.sh" \
        "$vulkan/runtime/libc.prx" "$native/app_crt.cpp" "${inputs[@]}"; do
    [[ -e $file ]] || { echo "missing: $file" >&2; exit 2; }
done
mkdir -p "$work/obj" "$work/stubs" "$app/sce_sys" "$app/sce_module"
cc() { PS5_PAYLOAD_SDK="$sdk" sh "$vulkan/tooling/prospero-clang18" "$@"; }

# The start-up code: floating-point state, constructors, main, then
# catchReturnFromMain (the runtime's PS5 host asks the shell to close the title).
cc -std=c++20 -O2 -fno-exceptions -fno-rtti -c "$native/app_crt.cpp" -o "$work/obj/app_crt.o"
# The driver calls the console's graphics libraries, which the SDK has no link
# stubs for: these name their imports.
stub() {
    local library=$1 source=$2
    cc -std=c11 -O2 -fPIC -c "$vulkan/$source" -o "$work/obj/${library}_stub.o"
    "$sdk/bin/prospero-lld" --shared -soname "${library}.prx" \
        -o "$work/stubs/${library}.so" "$work/obj/${library}_stub.o"
}
stub libSceAgc vendor/ps5/sdk/stubs/agc_canary_link_stub.c
stub libSceAgcDriver vendor/ps5/sdk/stubs/agc_driver_canary_link_stub.c

# shellcheck source=/dev/null
source "$vulkan/tools/radv-link.sh"
radv_link_recipe "$vulkan" "$sdk" "$archive" || exit 2

# The C library names this runtime and the ports built on it use beyond the
# driver's, which no module a title loads exports or which are refused to a
# title: the log's "is this a terminal" (isatty), and what the C++ library's
# std::filesystem stands on (realpath, getcwd), with tmpfile and umask for
# good measure. Each is bound to the platform layer's stand-in where it has
# one and the recipe has not bound it already, and kept local to the title,
# as the recipe does for its own. pathconf has no stand-in there: the
# runtime's PS5 host answers it (ps3_ps5_pathconf, runtime/platform/ps5).
standins=$("$sdk/bin/llvm-nm" --defined-only "$sdk/target/lib/libps5platform.a" 2> /dev/null |
    awk '$2 == "T" && index($3, "ps5_") == 1 { print substr($3, 5) }' | sort -u) || standins=
recipe_bound=$(printf '%s\n' "${radv_link_flags[@]}" | sed -n 's/^--defsym=\([^=]*\)=.*/\1/p')
title_flags=()
: > "$work/title-local.names"
bind() { # bind <name> <the function that answers it>
    title_flags+=("--defsym=$1=$2")
    echo "$1" >> "$work/title-local.names"
}
for libc_name in isatty realpath getcwd tmpfile umask; do
    if grep -qx "$libc_name" <<< "$recipe_bound"; then continue; fi
    if grep -qx "$libc_name" <<< "$standins"; then bind "$libc_name" "ps5_$libc_name"; fi
done
bind pathconf ps3_ps5_pathconf
{
    echo '{ local:'
    sed 's/.*/    &;/' "$work/title-local.names"
    echo '};'
} > "$work/title-local.map"
title_flags+=(--version-script "$work/title-local.map")

# Objects first, then the title's own archives as one group (they refer to
# each other), then the driver and the SDK's libraries.
objects=() archives=()
for file in "${inputs[@]}"; do
    case $file in
        # The driver archive is linked whole and carries zlib (Mesa builds its
        # own copy, the release tools/ps5/build-deps.sh pins): a second one
        # would define every function twice. The title uses the driver's.
        */libz.a | libz.a) ;;
        *.a) archives+=("$file") ;;
        *) objects+=("$file") ;;
    esac
done
group=()
(( ${#archives[@]} )) && group=(--start-group "${archives[@]}" --end-group)

"$sdk/bin/prospero-lld" "${radv_linker_script[@]}" --eh-frame-hdr "${radv_link_flags[@]}" \
    "${title_flags[@]}" --wrap=exit \
    --version-script "$native/app-symbols.map" --exclude-libs=ALL \
    -e _start -o "$work/llvm-pie.elf" \
    "$work/obj/app_crt.o" "${objects[@]}" "${group[@]}" \
    "$work/stubs/libSceAgc.so" "$work/stubs/libSceAgcDriver.so" \
    "${radv_link_inputs[@]}" \
    --as-needed "$sdk"/target/lib/*.so

# An import that only a stub library defines, and no module a title loads
# exports, links and is null at run time: its first call jumps to address 0.
# Refuse it here rather than find it on the console.
null_imports=$(comm -23 \
    <("$sdk/bin/llvm-nm" -D --undefined-only "$work/llvm-pie.elf" |
        awk '$1 == "U" { sub(/@.*/, "", $2); print $2 }' | sort -u) \
    <(for library in "$sdk"/target/lib/*.so "$work/stubs/libSceAgc.so" "$work/stubs/libSceAgcDriver.so"; do
        case ${library##*/} in libkernel_sys.so | libScePosixForWebKit.so) continue ;; esac
        "$sdk/bin/llvm-nm" -D --defined-only "$library" 2> /dev/null | awk '{ print $NF }'
    done | sort -u))
if [[ -n $null_imports ]]; then
    echo "link-title.sh: imports no module a title loads exports (null at run time):" >&2
    echo "  ${null_imports//$'\n'/ }" >&2
    exit 1
fi

"$tool" link --in "$work/llvm-pie.elf" --out "$work/eboot.elf" \
    --stub-dir "$sdk/target/lib" --stub "$work/stubs/libSceAgc.so" \
    --stub "$work/stubs/libSceAgcDriver.so" --module-sdk 0x02000009 \
    --companion-sdk 0x08050001 --file-name eboot.elf
"$tool" self --sign --in "$work/eboot.elf" --out "$app/eboot.bin" --magic 0x1D3D154F
"$tool" self --inspect --file "$app/eboot.bin" > /dev/null
cp "$work/llvm-pie.elf" "$out/$title_id.elf"

(cd "$vulkan/runtime" && sha256sum --check --strict --quiet libc.prx.sha256)
cp "$vulkan/runtime/libc.prx" "$app/sce_module/libc.prx"

# The identity, and an icon (a plain one when the title brings none).
python3 -I - "$app/sce_sys" "$title_id" "$name" "$version" "$hfr" "${flexible_mb:-0}" "${icon:-}" "$download_mb" << 'PY'
import json, re, struct, sys, zlib
sce_sys, title_id, name, version, hfr, flexible_mb, icon, download_mb = sys.argv[1:9]
label = (re.sub(r'[^A-Z0-9]', '', name.upper()) + '0' * 16)[:16]
param = {
    "ageLevel": {"default": 0},
    "applicationCategoryType": 0,
    "applicationDrmType": "free",
    "attribute": 0,
    "attribute2": 0,
    # 0x80040: the title may be shown at 119.88 Hz where the display takes it
    "attribute3": 0x80040 if hfr == "1" else 0,
    "conceptId": title_id[4:],
    "contentBadgeType": 1,
    "contentId": "UP9000-%s_00-%s" % (title_id, label),
    "contentVersion": version,
    # positive, or the title has no /download0 (its data folder when the
    # content cannot be written)
    "downloadDataSize": int(download_mb),
    "gameIntent": {"permittedIntents": [{"intentType": "launchActivity"}]},
    "localizedParameters": {"defaultLanguage": "en-US", "en-US": {"titleName": name}},
    "masterVersion": "01.00",
    "pubtools": {"creationDate": "2026-01-01 00:00:00", "loudnessSnd0": "-28.00", "toolVersion": "2.00"},
    "requiredSystemSoftwareVersion": "0x0000000000000000",
    "sdkVersion": "0x0000000000000000",
    "titleId": title_id,
    "versionFileUri": "",
}
mb = int(flexible_mb)
if mb:
    if not 2 <= mb <= 1024:
        sys.exit("--flexible-mb is 2 to 1024")
    param["kernel"] = {"flexibleMemorySize": mb << 20}
with open(sce_sys + "/param.json", "w", newline="\n") as f:
    json.dump(param, f, indent=2)
    f.write("\n")
if icon:
    with open(icon, "rb") as src, open(sce_sys + "/icon0.png", "wb") as dst:
        dst.write(src.read())
else:
    # 512x512, one flat colour: enough for the home screen to list the title
    def chunk(kind, data):
        body = kind + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body))
    row = b"\x00" + bytes((0x2a, 0x2d, 0x3a)) * 512
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 512, 512, 8, 2, 0, 0, 0)) + \
          chunk(b"IDAT", zlib.compress(row * 512, 9)) + chunk(b"IEND", b"")
    with open(sce_sys + "/icon0.png", "wb") as dst:
        dst.write(png)
PY

printf '==> %s: %s (eboot.bin %s bytes)\n' "$title_id" "$app" "$(stat -c %s "$app/eboot.bin")"

#!/usr/bin/env bash
# ps3recomp - package a PlayStation 4 title's eboot.bin as a fake PKG.
#
#   tools/ps4/title/package.sh --eboot FILE --title-id ABCD00001 --name "Title" --out DIR
#       [--version 00.01] [--label NAME] [--icon icon0.png] [--work DIR] [--add DIR]...
#       [--keep-title DIR]
#
# The package is ps4-kit's (scripts/make-pkg.sh: param.sfo with the plain
# homebrew identity its RADV runs under, the two modules every title carries
# from OpenOrbis' samples, create-gp4, PkgTool). What is added here is the
# check: eboot.bin is read back out of the finished package and compared with
# the one that went in. --add copies a folder's contents into the package
# beside eboot.bin. --keep-title leaves the package's files as a folder as
# well (the title without anything else, for a tool that packs it together
# with other files). The package's path is the last line printed.
#
# Installed on a console with GoldHEN's package installer; nothing here
# touches a console.
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source "$here/../env.sh"
eboot= title_id= name= out= version=00.01 label= icon= work= keep=
adds=()
while [[ $# -gt 0 ]]; do
    case $1 in
        --eboot) eboot=$2; shift 2 ;;
        --title-id) title_id=$2; shift 2 ;;
        --name) name=$2; shift 2 ;;
        --out) out=$2; shift 2 ;;
        --version) version=$2; shift 2 ;;
        --label) label=$2; shift 2 ;;
        --icon) icon=$2; shift 2 ;;
        --work) work=$2; shift 2 ;;
        --add) adds+=("$2"); shift 2 ;;
        --keep-title) keep=$2; shift 2 ;;
        *) sed -n '3,6p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2; exit 2 ;;
    esac
done
[[ -n $eboot && -n $title_id && -n $name && -n $out ]] || { sed -n '3,6p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2; exit 2; }
[[ -f $eboot ]] || { echo "missing: $eboot" >&2; exit 2; }
label=${label:-$title_id}
icon=${icon:-$PS4_KIT/samples/kit-test/sce_sys/icon0.png}
work=${work:-$out/.work-$title_id}

stage="$work/stage"
rm -rf "$work"
mkdir -p "$stage/sce_sys" "$out" "$work/readback"
cp "$eboot" "$stage/eboot.bin"
cp "$icon" "$stage/sce_sys/icon0.png"
for dir in "${adds[@]}"; do cp -r "$dir/." "$stage/"; done

pkg=$(NO_RIGHT_SPRX=1 OPENORBIS="$OPENORBIS" PSB="$PSB" \
      bash "$PS4_KIT/scripts/make-pkg.sh" "$stage" "$title_id" "$name" "$version" "$label" "$out" | tail -1)
[[ -f $pkg ]] || { echo "no package was made" >&2; exit 1; }

# A fake PKG's passcode is 32 zeros.
"$OPENORBIS/bin/linux/PkgTool.Core" pkg_extract --passcode 00000000000000000000000000000000 \
    "$pkg" "$work/readback" > "$work/readback.log" 2>&1 ||
    { tail -5 "$work/readback.log" >&2; echo "the package could not be read back" >&2; exit 1; }
went_in=$(sha256sum < "$stage/eboot.bin" | cut -d' ' -f1)
came_out=$(find "$work/readback" -name eboot.bin -exec sha256sum {} \; | cut -d' ' -f1)
if [[ $went_in != "$came_out" ]]; then
    echo "eboot.bin in the package differs from the one packaged ($went_in, $came_out)" >&2
    exit 1
fi
size=$(stat -c %s "$pkg")
eboot_size=$(stat -c %s "$stage/eboot.bin")
if [[ -n $keep ]]; then
    rm -rf "$keep"
    mkdir -p "$(dirname "$keep")"
    mv "$stage" "$keep"
    find "$keep" -maxdepth 1 -name '*.gp4' -delete
fi
rm -rf "$work"
echo "$title_id: eboot.bin $eboot_size bytes, read back unchanged; package $size bytes"
echo "$pkg"

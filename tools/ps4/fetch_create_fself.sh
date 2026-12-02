#!/usr/bin/env bash
# create-fself from the OpenOrbis toolchain release, in place of PacBrew's.
#
#   tools/ps4/fetch_create_fself.sh
#
# PacBrew's create-fself (built November 2024) is older than OpenOrbis
# create-fself 626d440 and d35679f (March 2025): depending on the sizes of
# the image's sections it writes the data PT_LOAD twice, and the kit's
# check-oelf.cmake refuses the result (the console would, at launch). The
# release archive is 160 MB; only the one program is taken out of it.
# PacBrew's stays beside it as create-fself.pacbrew.
set -euo pipefail
source "$(dirname "$0")/env.sh"
VER="${OPENORBIS_RELEASE:-v0.5.4}"
URL="https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain/releases/download/$VER/toolchain-llvm-18.tar.gz"
DL="$PS4_ROOT/dl/openorbis-$VER"
mkdir -p "$DL"
if [ ! -f "$DL/create-fself" ]; then
    curl -fsSL "$URL" | tar -xz -C "$DL" --wildcards --no-anchored 'bin/linux/create-fself' --transform 's|.*/||'
fi
[ -s "$DL/create-fself" ] || { echo "create-fself was not in $URL" >&2; exit 1; }
chmod +x "$DL/create-fself"
for f in "$OPENORBIS/bin/create-fself" "$OPENORBIS/bin/linux/create-fself"; do
    [ -f "$f.pacbrew" ] || cp -p "$f" "$f.pacbrew"
    cp -p "$DL/create-fself" "$f"
done
sha256sum "$DL/create-fself" "$OPENORBIS/bin/create-fself.pacbrew"

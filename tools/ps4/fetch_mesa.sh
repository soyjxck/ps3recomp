#!/usr/bin/env bash
# Mesa's sources for the kit's RADV build, as a shallow clone of the one tag
# the kit's patch series is made on (the kit's own build-mesa.sh clones all
# of Mesa's history, about 1 GB), with the series applied. Run before
# $PS4_KIT/gpu/build-mesa.sh, which then finds the tree and only builds.
#
#   tools/ps4/fetch_mesa.sh
set -euo pipefail
source "$(dirname "$0")/env.sh"
SRC="$PSB/src/mesa"
BASE_TAG="$(sed -n 's/^BASE_TAG=//p' "$PS4_KIT/gpu/build-mesa.sh")"
MESA_ORIGIN="${MESA_ORIGIN:-https://gitlab.freedesktop.org/mesa/mesa.git}"
[ -n "$BASE_TAG" ] || { echo "no BASE_TAG in the kit's build-mesa.sh" >&2; exit 1; }
if [ -d "$SRC/.git" ]; then
    echo "$SRC is there already"
    exit 0
fi
# What setup.sh --trim leaves of a tree that has been built (its include/)
# makes way for a whole one.
[ -d "$SRC" ] && rm -rf "${SRC:?}"
mkdir -p "$PSB/src"
git clone -q --depth 1 --branch "$BASE_TAG" -c advice.detachedHead=false "$MESA_ORIGIN" "$SRC"
git -C "$SRC" tag -f "$BASE_TAG" HEAD >/dev/null
git -C "$SRC" checkout -q -b ps4-kit
git -C "$SRC" -c user.name=ps4-kit -c user.email=ps4-kit@localhost am -q "$PS4_KIT"/gpu/mesa-patches/*.patch
echo "mesa: $(git -C "$SRC" log --oneline "$BASE_TAG..HEAD" | wc -l) patches on $BASE_TAG in $SRC"
# The kit's script makes a Python venv for meson unless one is there; the
# host's meson (1.4 or later, with mako and PyYAML) does as well.
if [ ! -x "$PSB/mesa-venv/bin/meson" ] && command -v meson >/dev/null; then
    mkdir -p "$PSB/mesa-venv/bin"
    ln -sfn "$(command -v meson)" "$PSB/mesa-venv/bin/meson"
fi

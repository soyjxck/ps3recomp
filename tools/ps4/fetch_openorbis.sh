#!/usr/bin/env bash
# The OpenOrbis toolchain files the PS4 build needs, from PacBrew's package
# repository, unpacked under $PS4_ROOT/pacbrew (no root, no pacman).
#
#   tools/ps4/fetch_openorbis.sh
#
# PS4_ROOT defaults to ~/ps4. Each package is checked against the SHA-256 the
# repository's database lists for it. PacBrew's clang 12 package (1.4 GB
# installed) is left out: the host's clang and lld are used instead, and
# bin/ld.lld, llvm-ar and the like in the tree are links to the host's.
set -euo pipefail
source "$(dirname "$0")/env.sh"
REPO="${PACBREW_REPO:-https://pacman.mydedibox.fr/pacbrew/packages}"
DL="$PS4_ROOT/dl/pacbrew"
DEST="$PS4_ROOT/pacbrew"
PKGS="create-fself create-gp4 headers libcxx musl orbis-lib-gen pkgtools readoelf vars zlib"
HOST_LLD="${HOST_LLD:-$(command -v ld.lld-21 || command -v ld.lld-20 || command -v ld.lld-19 || command -v ld.lld)}"

mkdir -p "$DL/db" "$DEST"
curl -fsSL -o "$DL/pacbrew.db" "$REPO/pacbrew.db"
tar -xf "$DL/pacbrew.db" -C "$DL/db"

for p in $PKGS; do
    desc="$(ls -d "$DL"/db/ps4-openorbis-"$p"-[0-9]* | head -1)/desc"
    file="$(awk '/^%FILENAME%$/ {getline; print}' "$desc")"
    sum="$(awk '/^%SHA256SUM%$/ {getline; print}' "$desc")"
    # Unpacked already: left alone (fetch_create_fself.sh replaces one of the
    # files, and a second unpacking would put PacBrew's back).
    [ -f "$DEST/.unpacked-$file" ] && continue
    [ -f "$DL/$file" ] || curl -fsSL -o "$DL/$file" "$REPO/$file"
    echo "$sum  $DL/$file" | sha256sum -c --quiet
    # Packages are plain archives of opt/pacbrew/ps4/openorbis/...; their
    # .INSTALL scripts (none of these has one that matters) are not run.
    tar -xf "$DL/$file" -C "$DEST" --exclude='.PKGINFO' --exclude='.MTREE' --exclude='.BUILDINFO' --exclude='.INSTALL'
    : > "$DEST/.unpacked-$file"
    echo "unpacked $file"
done

OO="$DEST/opt/pacbrew/ps4/openorbis"
[ -n "$HOST_LLD" ] || { echo "no ld.lld on this host" >&2; exit 1; }
mkdir -p "$OO/bin"
ln -sfn "$HOST_LLD" "$OO/bin/ld.lld"
# PacBrew's CMake file names the archiver and its friends in this folder too.
suffix="${HOST_LLD##*ld.lld}"
for tool in llvm-ar llvm-ranlib llvm-strip llvm-nm llvm-objcopy; do
    host_tool="$(command -v "$tool$suffix" || command -v "$tool" || true)"
    [ -n "$host_tool" ] || { echo "no $tool on this host" >&2; exit 1; }
    ln -sfn "$host_tool" "$OO/bin/$tool"
done
echo "OPENORBIS=$OO"
du -sh "$OO"

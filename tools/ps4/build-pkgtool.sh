#!/bin/bash
# PkgTool, the program that writes PlayStation 4 packages, built from
# LibOrbisPkg's source (LGPL-3.0, github.com/maxton/LibOrbisPkg) with two
# corrections and one verb more. A program of its own: nothing of it is linked
# into the port.
#
#   bash tools/ps4/build-pkgtool.sh <output folder> [work folder]
#
# Needs a .NET SDK (6 or later): `dotnet` on the path, or DOTNET naming it.
# Works the same from Git Bash on Windows and on Linux; the result runs where
# that SDK's runtime is installed (PkgTool.Core.exe on Windows, PkgTool.Core
# elsewhere). The work folder (default: <output folder>-work) receives the
# source, the compiler's files and what the SDK keeps for itself, so that
# nothing is written into the home folder.
#
# The corrections:
#  1. The table of PlayGo chunk hashes (four bytes for every 64 KiB of the
#     package) is given its place before the package's size is known, from
#     an estimate that leaves the table itself out of the header's rounding
#     to 512 KiB. When the table carries the header over such a boundary the
#     package is up to eight chunks longer than estimated, and the tool stops
#     with "Playgo Chunk hash file was not allocated enough space". Whether
#     that happens depends on the package's size and on how large the icon
#     and the other sce_sys entries are, in windows that repeat every 8 GiB.
#     The table gets room to spare; its real length is what is written.
#  2. Reading a compressed package back, one read of the inflater was taken
#     for a whole 64 KiB sector. Newer .NET returns less at a time, and the
#     rest of the buffer kept the previous sector. (The packages made here
#     are not compressed; this is for reading others.)
# The verb, pkg_compare (tools/ps4/pkgtool/PkgCompare.cs): every file of a
# package against the file on disk it was made from, read out of the package
# and compared without extracting anything.
set -euo pipefail
out=${1:?usage: build-pkgtool.sh <output folder> [work folder]}
work=${2:-$out-work}
dotnet=${DOTNET:-dotnet}
commit=643477263b2644e0803e0f58b8726ea4e3f3b7d4
mkdir -p "$out" "$work"
out=$(cd "$out" && pwd); work=$(cd "$work" && pwd)
src="$work/LibOrbisPkg"
[ -d "$src/.git" ] || git clone -q https://github.com/maxton/LibOrbisPkg "$src"
git -C "$src" checkout -q "$commit"
git -C "$src" checkout -q -- .

builder="$src/LibOrbisPkg/PKG/PkgBuilder.cs"
reader="$src/LibOrbisPkg/PFS/PFSCReader.cs"
sed -i 's|e.DataSize = (uint)(pkgSize / 0x10000L) \* 4;|e.DataSize = (uint)(pkgSize / 0x10000L) * 4 + 0x1000;|' "$builder"
sed -i 's|^\( *\)ds.Read(output, 0, hdr.BlockSz);|\1for (int have = 0, got; have < hdr.BlockSz \&\& (got = ds.Read(output, have, hdr.BlockSz - have)) > 0; have += got) { }|' "$reader"
grep -q '\* 4 + 0x1000;' "$builder" || { echo "the chunk hash table's sizing is not where it was: $builder" >&2; exit 1; }
grep -q 'have += got' "$reader" || { echo "the sector read is not where it was: $reader" >&2; exit 1; }
program="$src/PkgTool/Program.cs"
cp "$(dirname "$0")/pkgtool/PkgCompare.cs" "$src/PkgTool.Core/PkgCompare.cs"
sed -i 's|^\( *\)Verb.Run(Verbs, args, AppDomain.CurrentDomain.FriendlyName);|\1if (args.Length > 0 \&\& args[0] == "pkg_compare") Environment.Exit(PkgCompare.Run(args));\n\1Verb.Run(Verbs, args, AppDomain.CurrentDomain.FriendlyName);|' "$program"
grep -q 'PkgCompare.Run' "$program" || { echo "the tool's entry is not where it was: $program" >&2; exit 1; }

# the SDK's own first-run files and its package cache, out of the home folder
export DOTNET_CLI_HOME="$work/home" NUGET_PACKAGES="$work/nuget"
export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1 DOTNET_GENERATE_ASPNET_CERTIFICATE=false
export DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1
# the projects name .NET Core 3.0, which no current SDK carries: this SDK's own
major=$("$dotnet" --version | cut -d. -f1)
sed -i "s|<TargetFramework>netcoreapp3.0</TargetFramework>|<TargetFramework>net$major.0</TargetFramework>|" \
    "$src/PkgTool.Core/PkgTool.Core.csproj" "$src/LibOrbisPkg.Core/LibOrbisPkg.Core.csproj"
# PKGTOOL_RID=win-x64 (or linux-x64, osx-arm64...): one file that carries the
# .NET runtime with it, for a machine without .NET (the SDK downloads that
# runtime into the work folder). Without it: a small program that needs the
# SDK's runtime version installed.
if [ -n "${PKGTOOL_RID:-}" ]; then
    "$dotnet" publish "$src/PkgTool.Core/PkgTool.Core.csproj" -c Release -o "$out" -v quiet -r "$PKGTOOL_RID" \
        --self-contained true -p:PublishSingleFile=true -p:EnableCompressionInSingleFile=true \
        -p:DebugType=none -p:InvariantGlobalization=true 2>&1 | { grep -v 'warning' || true; } | tail -15
else
    "$dotnet" publish "$src/PkgTool.Core/PkgTool.Core.csproj" -c Release -o "$out" -v quiet 2>&1 | { grep -v 'warning' || true; } | tail -15
fi
cp "$src/LICENSE.txt" "$out/LICENSE-LibOrbisPkg.txt"
{ echo "PkgTool from LibOrbisPkg (https://github.com/maxton/LibOrbisPkg), commit"
  echo "$commit, with the changes that"
  echo "tools/ps4/build-pkgtool.sh of ps3recomp describes: the patch below, and the"
  echo "file PkgTool.Core/PkgCompare.cs after it."
  echo
  git -C "$src" diff
  echo
  echo "=== PkgTool.Core/PkgCompare.cs ==="
  cat "$src/PkgTool.Core/PkgCompare.cs"
} > "$out/SOURCE-LibOrbisPkg.txt"
ls "$out" | tr '\n' ' '; echo

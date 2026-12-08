# PlayStation 4 (homebrew)

The runtime builds as part of a homebrew title for a jailbroken PlayStation 4:
a fake package (`.pkg`) that GoldHEN's package installer installs and the home
screen starts. This page is how that build is made and what it stands on.
**Nothing here has been run on a console.** What is checked on the build
machine is said under "State"; the rest is as the projects below record it
from their own hardware runs.

The shared structure (the host interface, guest memory committed on first
touch, the thread layer, the engine's console variant, the self-test) is
described in [PS5.md](PS5.md); this page is what is the PlayStation 4's own.

## What it stands on

Not Sony's SDK.

| Project | What it gives | Licence |
| --- | --- | --- |
| [iHaiDeeZ/ps4-kit](https://github.com/iHaiDeeZ/ps4-kit) | a runtime linked into the title (heap on direct memory, `pthread_create` with lazily backed stacks, crash log, starvation guard), 34 patches that make Mesa's RADV run on the console's GPU through Sony's GNM driver, a presenter (a Vulkan swapchain on VideoOut), the toolchain and package scripts | MIT (its dlmalloc: Doug Lea's public-domain notice) |
| Mesa 26.0.8 with the kit's patches | RADV, linked into the title whole | MIT |
| [OpenOrbis PS4 Toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain) 0.5.2 as [PacBrew](https://github.com/PacBrew/pacbrew-packages) packages it, `create-fself` from 0.5.4 | the C library (musl), start-up code, link stubs of the system's modules, `create-fself`, `create-gp4`, `PkgTool` | the toolchain: GPL-3.0; musl: MIT; LibOrbisPkg (PkgTool): LGPL-3.0 |
| [LibOrbisPkg](https://github.com/maxton/LibOrbisPkg) at 6434772, built by `tools/ps4/build-pkgtool.sh` | `PkgTool` again, from source with two corrections and one verb more: for packages with a game's files in them (see [Packages](#packages)). A program of its own, never linked into a title | LGPL-3.0 |
| LLVM 21.1.6 `libc++`, `libc++abi` (built by the kit's script); `libunwind` and the compiler runtime from PacBrew's LLVM 12 package | the C++ library | Apache-2.0 with LLVM exceptions |
| glslang 15.1.0 with SPIRV-Tools | guest shaders, HLSL to SPIR-V, at run time | BSD-3-Clause, MIT, Apache-2.0 |
| zlib 1.3.1 (PacBrew's build) | frame captures | zlib |

A package also carries `sce_module/libc.prx` and `libSceFios2.prx` from
OpenOrbis' samples, which every OpenOrbis title does.

**Licence of a built title.** The start-up object (`crt1.o`, which the kit
replaces with a copy of its own made from OpenOrbis') and the system-module
stubs come from a GPL-3.0 toolchain and are linked into the title. Whether
that puts a *distributed* title under the GPL as a whole is a question to
settle before a port publishes a PlayStation 4 build, as it is on the
PlayStation 5. Building one for a console of your own is not distribution.

The other route considered was John Törnblom's `ps4-homebrew-dev` SDK with its
`pacbrew` (GPL-3.0-or-later; prebuilt, RADV as a module with `VK_KHR_display`,
PS4 Pro NEO mode, said to run on a PlayStation 5 as well). ps4-kit was taken
because its runtime was made for programs of exactly this kind: its sources
name this toolkit, the lazily backed stacks are there for its 256 MiB guest
threads, and its RADV carries the workarounds its ports (RPCS3, Xbox 360
recompilations) needed on the console's GPU. What the other route would give
that this one does not: a Pro's own GPU mode, modes other than 1080p, and a
title that might be tried on a PlayStation 5.

## Building

On Linux (WSL works): clang 19 or later with lld and the llvm tools, cmake,
ninja, meson 1.4 or later, python3 with mako and PyYAML, glslangValidator,
git, curl.

```sh
git clone https://github.com/iHaiDeeZ/ps4-kit ~/ps4/ps4-kit    # written against e06a0151
tools/ps4/setup.sh            # OpenOrbis, libc++, RADV, glslang; --trim frees 700 MB afterwards
tools/ps4/kit_test.sh         # the kit's own Vulkan sample, packaged: the toolchain's proof

PS4_BUILD=<a folder with 2 GB to spare> tools/ps4/build-titles.sh
```

`setup.sh` puts everything under `~/ps4` (`PS4_ROOT`; `tools/ps4/env.sh` names
the parts). It takes PacBrew's packages without its `pacman` and without its
clang 12 (the build machine's clang is used), checks each against the hash
the repository lists, and replaces PacBrew's `create-fself`: that one (built
November 2024) writes the data segment twice, which the kit's check refuses
and the console would at launch.

`build-titles.sh` builds and packages the runtime's own three titles
(`tools/ps4/titles/CMakeLists.txt`):

| Package | Title | |
| --- | --- | --- |
| `IV0000-RCMP00001_00-SELFTEST00000000.pkg` | ps3recomp self-test | the console self-test (see PS5.md for its screen): the first thing to run |
| `IV0000-RCMP00002_00-SELFTEST00000000.pkg` | ps3recomp self-test (large) | the same with 300 MiB of code: does a program the size of a recompiled game load? |
| `IV0000-RCMP00003_00-RSXREPLAY0000000.pkg` | ps3recomp RSX replay | `rsx_replay` on the Vulkan engine |

A port makes its own title the same way: configure with
`cmake/toolchains/ps4.cmake`, include the kit's `ps4-kit.cmake`, add this
repository, and call `ps3recomp_ps4_title()` of
`tools/ps4/title/ps4-title.cmake` on its executable; `<target>_pkg` is the
package.

## Packages

A title alone is packaged by `tools/ps4/title/package.sh` (the kit's
`make-pkg.sh` and the toolchain's PkgTool); `--keep-title DIR` leaves the
package's files as a folder as well.

A title with a game's files in it is one package too: the console mounts an
installed package at `/app0`, which is the title's content folder
(`ps3_console_content_dir()`), so a game packed beside `eboot.bin` is read
from there and nothing has to be copied to the console file by file. What
that takes, measured with LibOrbisPkg's PkgTool:

- **The tool.** `tools/ps4/build-pkgtool.sh <folder>` builds PkgTool from
  LibOrbisPkg's source with a .NET SDK, on Windows (Git Bash) or Linux;
  `PKGTOOL_RID=win-x64` makes one 38 MB file that needs no .NET on the machine
  that runs it. Three corrections go in (the script's head has them) and one
  verb, `pkg_compare` (`tools/ps4/pkgtool/PkgCompare.cs`). Two of the
  corrections are what a large package meets: a stop with "Playgo Chunk hash
  file was not allocated enough space" that some sizes hit, in windows that
  repeat every 8 GiB; and, past 8,190 files and folders, an inner image whose
  table of paths the tool's own reader refused, so that nothing of such a
  package could be listed, extracted or compared.
- **More than 8,190 files.** That table (`flat_path_table`, the console's way
  from a path to a file) then has more than one block. The tool is built here
  to write it as it writes every file, and as it did before its author added
  signing in 2018; since then it had named the table's blocks one by one.
  Which of the two a console expects of a long table is not known from
  anything but that history, and nothing can check it short of a console:
  the first thing to suspect if a title with a game in its package starts and
  finds no file.
- **Nothing is staged.** The project file (GP4) names every file by its path
  in the package and by the file on disk it is read from, anywhere on the
  disk. The only large thing written is the package: the files' sizes, each
  rounded up to 64 KiB, and 0.07% of tables.
- **Memory.** The tool maps the whole package into memory and writes it
  there. On Windows the mapped pages stay in its working set until the
  machine has none left: writing a 12 GiB package took a 32 GB machine from
  9.3 GB free to 35 MB. A hard ceiling on the tool's working set
  (`SetProcessWorkingSetSizeEx` with `QUOTA_LIMITS_HARDWS_MAX_ENABLE`, 1 GiB)
  before it starts makes the pages go back as they are written: the same
  package in 60 s instead of 51, the machine never under 9 GB free. That is
  not all of it: a page given back still has to reach the drive, and a
  29.5 GiB package written faster than the drive took it left the machine
  29 MB free at its lowest for all the ceiling. So the tool is also held
  (its threads suspended) while free memory is under 2 GiB, until the system
  has written enough out: the same package then took 5 min 24 s instead of
  3 min 43 s, and the machine did not go under 1.2 GB free. Whoever starts
  the tool for a large package has to do both. On a Windows drive seen from WSL (drvfs) the tool stops with
  "Cannot allocate memory" between 5 and 12 GiB: run it on the system the
  drive belongs to.
- **Inside the package.** What the tool knows by name in `sce_sys`
  (`param.sfo`, `icon0.png`, the other pictures) becomes an entry of the
  package itself, where the console's shell reads it, and is not a file under
  `/app0`. The tool adds `sce_sys/keystone`.
- **Checking one.** `PkgTool pkg_validate` checks every digest and signature
  of a package, the whole image's among them. `PkgTool pkg_compare <package>
  <list>` reads every file out of the package and compares it byte for byte
  with the file on disk it was made from (the list: a line a file, path in
  the package, a tab, the file), with nothing extracted: a package of tens of
  gigabytes is checked without room for a second copy.
- **A PlayStation 4 Pro.** `param.sfo` does not say the title supports NEO
  mode (`ATTRIBUTE` 0x800000): with it a Pro would give the title its own
  graphics unit, which the kit's RADV does not describe.

Not looked into: splitting a package (LibOrbisPkg writes one file), and
patch or additional-content packages. A patch package (the program and what
changed, a few hundred MB, over an installed 30 GB) is how an update would
avoid packing the game again; LibOrbisPkg has the volume type but marks its
content flags as unfinished, and nothing here has built one.

## On the console

Install a package with GoldHEN's package installer (Debug Settings, Package
Installer) and start it from the home screen. The installer takes packages
from a USB drive, which has to be exFAT for a package over 4 GiB (FAT32
holds no larger file), or, from GoldHEN 2.3 on, from `/data/pkg` on the
console's own drive, where GoldHEN's FTP server can put them (the console
then needs room for the package and for the installed title until the
package is deleted). Neither has been done with a package from here.

A title has two folders (`host_console.h`):

- `/app0/`, the content: the installed package, read-only. The program, what
  was packed with it, a game's files.
- `/data/<name>/`, the data, which FTP reaches: what the title writes (a
  port's settings, saves and caches), its own log `<name>.log` (standard
  output and standard error), the kit's `boot-trace.log` and, after a crash,
  `crash.log` (addresses relative to the program: keep the ELF of the build,
  `<build>/<target>`, to name them). A new package of the title leaves it
  alone. If a file cannot be made there and the system has mounted the title
  a `/download0/` (its `param.sfo` asks for one with `DOWNLOAD_DATA_SIZE`,
  in MiB), that is the data folder instead; the log's first line says which.

- The self-tests use `/data/selftest/`; OPTIONS ends them.
- `rsx_replay` reads its arguments from `/data/rsx_replay/rsx_replay.args`,
  one line as its command line would be, paths in full:
  `/data/rsx_replay/title.rsxcap.gz --out /data/rsx_replay/out/title --every 30`.

Settings a title reads from its environment cannot be given on a console; a
port reads them from a file of its own (and sets the few the PlayStation 4
host itself reads before it calls `ps3_console_init`: `PS3_CONSOLE_LOG=klog`,
`PS3_CONSOLE_GUARD=0`, `PS3_CONSOLE_LAZY_STACK_MB`,
`PS3_CONSOLE_SIGNAL_STACK_KB`).

On Linux, `PS3RECOMP_CONSOLE=hosttest` builds `rsx_replay` as a console runs
it (target `rsx_replay`, arguments in `$PS3_CONSOLE_DATA_DIR/rsx_replay.args`):
the draw engine through the console paths, where its frames can be compared
with a desktop's.

## A PlayStation 5 running the package

A jailbroken PlayStation 5 installs and runs PlayStation 4 fake packages
(the payload that lets it is called kstuff). Nothing from here has been
run on one, and ps4-kit's own notes do not mention the console. What reading
found:

- The other PlayStation 4 SDK (`ps4-homebrew-dev`, above) is the same idea
  as the kit's driver, RADV handing Sony's GNM driver its command buffers and
  VideoOut its images, and it describes itself and its programs as for
  jailbroken PlayStation 4 and PlayStation 5 consoles that can install fake
  packages. Its Mesa patches have no PlayStation 5 case in them. That is the
  one piece of evidence that a driver of this kind runs there; nobody has
  said so of the kit's.
- What that SDK's patches record as different on a PlayStation 5 running a
  PS4 package: the `KERN_PROC_PATHNAME` sysctl is refused; a title whose
  `param.sfo` has `CATEGORY` `gdc` is treated as a media application (ours
  is `gd`, a game); and it keeps what a title writes in `/download0` (asked
  for with `DOWNLOAD_DATA_SIZE`) rather than under `/data`.
- What follows for a title built here, none of it tried:
  - The kit's starvation guard reads the kernel's view of the threads with
    another `kern.proc` sysctl (`kern.proc.all`, a raw system call in
    `ps4_kstate.c`). If the PlayStation 5 refuses that one as well, the guard
    sees nothing and raises nobody, and the runtime's waits that spin are
    then at the mercy of how that console's scheduler treats threads of one
    priority. The kit says so in the log ("no kernel view").
  - Whether a PS4 package may write under `/data` there is not known. The
    host falls back to `/download0/` when it cannot (above), which exists
    only if the package asked for it: a package for such a console is built
    with `DOWNLOAD_DATA_SIZE` set.
  - `param.sfo` needs nothing else that could be found: the plain homebrew
    values (`CATEGORY` `gd`, `ATTRIBUTE` 2, `SYSTEM_VER` 0) are what both
    SDKs' packages carry, and without the NEO flag the console is asked for
    a base PlayStation 4's graphics unit.
  - The program is built for a Jaguar processor, whose instructions the
    newer one has as well. It would run there as a PS4 title: at 1080p, and
    presumably with what memory a PS4 title is given.

## What is the PlayStation 4's own

- **Memory** (`runtime/platform/ps4/ps4_host.c`). About 4.5 GiB of direct
  memory holds everything large; flexible memory, where the program itself is
  loaded, is a few hundred MiB. Guest memory is committed in 64 KiB units out
  of 2 MiB granules mapped inside a reserved range, as on the PlayStation 5,
  with one difference: a granule is cleared before it is mapped where the
  guest can see it, and a unit again when it is decommitted, so committing
  only opens memory that is already zero. Reservations are asked for well
  above `0x4'0000'0000` and never at an address the kernel picks: the system
  library keeps objects of its own around `0x2'0000'0000`.
- **Flexible memory and the program's size.** On a PlayStation 5 the
  program's image was charged to the title's flexible memory, and a game's
  image (448 MiB) left too little of it for the display to open. The same may
  happen here: emulators read the PlayStation 4's default as 448 MiB, and
  ps4-kit's ports measured about 720 MiB on hardware. The host writes what
  is left at the start to the log (`flexible memory left at the start`). A
  title can ask for a size of its own: `FLEXIBLE_MB` of
  `ps3recomp_ps4_title()` fills in the program's memory parameter
  (`_sceKernelMemParam`'s `flexibleMemorySize`, as a retail game asks; the
  process parameter points at it, read back from the linked program).
  Off by default: a value the system does not accept may keep the title from
  starting, and none has been tried. The heap does not depend on it: with
  `BIG_IMAGE` the kit makes it in direct memory. A recompiled game's image is
  about 420 MiB (Drakengard 3's: 418 MiB in memory, 335 MiB of it code): of
  448 MiB that leaves about 30, of 720 about 300. Which of the two a console
  gives is the first thing its log answers.
- **Threads.** The kit's `pthread_create` places the stacks: one of 8 MiB or
  more is reserved and backed with direct memory as the thread reaches down
  it, which is what a 256 MiB guest thread needs. The shared thread layer is
  told to leave both size and placing alone. The kernel gives threads of one
  priority no time slices; the kit's starvation guard runs for the waits in
  the runtime that spin. Priorities asked through the Win32 shim are not
  applied.
- **Display** (`ps4_display.c`). The kit's presenter: one output of
  1920x1080, `VK_EXT_headless_surface` and a swapchain over VideoOut. RADV
  reports Vulkan 1.3 for this GPU, which is what the engine needs.
- **Pad and sound** (`ps4_io.c`). `scePad` and `sceAudioOut`, as on the
  PlayStation 5; the touch pad's click is SELECT.
- **The processor** has no AVX2 and no FMA (`-march=btver2`): lifted code is
  built without `x86-64-v3`, and a PowerPC `fmadd` is the C library's `fma()`.
  The SPU regions (`tools/spu_regions.py`), which need both, are built as
  their stubs (`PS3RECOMP_NO_SPU_REGIONS`): every hook says no and the lifted
  SPU code runs. Check a linked program for instructions this processor lacks
  with `tools/ps4/check_isa.sh`. Jaguar does have AMD's SSE4a, which the
  compiler uses for `btver2` (`insertq` in the vector helpers): such a
  program does not run on an Intel PC, so a console's rules on Linux are
  tried with `x86-64-v2` there, which has no FMA either.
- **What software FMA costs.** The `fma()` and `fmaf()` a title links are
  OpenOrbis' musl's (`libc.a`): exact, so the results are those of the
  instruction, bit for bit, and slow. Measured on a Core i9-13900K with those
  very objects (a benchmark built without FMA): a lifted `fmadds` 12.2 ns in
  place of 0.5 ns with the instruction; an `fmaf` (a lifted SPU `fma`,
  `fms`, `fnms`) 1.6 ns for independent ones and 3.3 ns in a dependent chain,
  in place of 0.4 ns. One recompiled game (Drakengard 3, its first battle,
  counted under a console's rules on Linux built without FMA) calls `fma()`
  225,000 times and `fmaf()` 265,000 times a frame, 173,000 and 199,000 of
  them on the game's main thread: 2.3 to 2.6 ms more a frame on that thread
  on the i9, and about 12 to 21 ms on a Jaguar at a guess of five to eight
  times slower a thread. Not done: a cheaper exact path for the common case,
  where all three of an `fmadds`'s operands are single-precision values
  (musl's own `fmaf` does that in about 2 ns: a double product, exact for
  single inputs, a double sum, and a check for the one rounding case where
  that is not the fused result). It would need a test over many inputs, bit
  for bit against `fma()`, before it went into the lifter.
- **Thread-locals** are the processor's own here (not emulated as on the
  PlayStation 5). The pending tail call still lives in the guest context
  (`PS3RECOMP_CTX_TRAMPOLINE`, on for every console), so a PlayStation 4
  build takes the same lift as a PlayStation 5 one.
- **Signals.** The runtime's fault handlers sit in front of the kit's crash
  handler and pass on what is not theirs (a lazily backed stack's fault is the
  kit's). Threads are parked with SIGURG; SIGUSR1, SIGUSR2, SIGPROF and
  SIGVTALRM are the kit's.

## State

- Built on Linux (Debian 13, clang 19): the runtime library, the kit's sample
  and the three titles above, each as a package whose `eboot.bin` passes the
  kit's segment check and reads back out of the package unchanged. The large
  self-test is a 339 MB `eboot.bin` in a 341 MB package.
- PkgTool built from source on Windows (.NET 10) wrote packages of 12 GiB
  (made-up data) and 29.5 GiB (a port's title with its game, 19,407 files)
  straight to an NTFS drive; both passed `pkg_validate`, and every file read
  back identical to its source, the first by extraction, the second by
  `pkg_compare` in 1 min 48 s. Neither was installed anywhere.
- `tools/ps4/test_vm.sh` runs `console_vm.c` and `ps4_host.c` against a
  stand-in for the kernel's memory calls on Linux: an arena committed on first
  touch by eight threads at once, protection, decommit, release.
- A whole recompiled game (Drakengard 3 at 0.8.0, 2026-12-08) builds,
  links and packages: `eboot.bin` 393 MB, 71.6 million instructions, none
  that a Jaguar lacks. Under a console's rules on Linux, built without FMA,
  it plays its first battle (that port's `docs/CONSOLES.md`).
- Not known until a console runs them: whether the system loads a 339 MB
  program; every call into the system (memory, pad, sound, the presenter),
  among them whether direct memory can be made inaccessible page by page,
  which the commit-on-first-touch of guest memory stands on (if it cannot,
  the host leaves a granule open and says so once on the kernel log); speed. No PC emulator is expected to stand in: the driver hands Sony's GNM
  driver command buffers and shader code of its own making, which the
  emulators that exist translate only in the form Sony's own libraries write.
- A base PlayStation 4's processor is several times slower a thread than the
  machines this runtime's ports have run on.

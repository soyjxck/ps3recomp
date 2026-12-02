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

## On the console

Install a package with GoldHEN's package installer and start it from the home
screen. A title's folder is `/data/<name>/` (FTP reaches it): its own log
`<name>.log` (standard output and standard error), the kit's `boot-trace.log`
and, after a crash, `crash.log` (addresses relative to the program: keep the
ELF of the build, `<build>/<target>`, to name them). `/app0`, the package's
own folder, cannot be written to, which is why nothing is kept there.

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
- **Signals.** The runtime's fault handlers sit in front of the kit's crash
  handler and pass on what is not theirs (a lazily backed stack's fault is the
  kit's). Threads are parked with SIGURG; SIGUSR1, SIGUSR2, SIGPROF and
  SIGVTALRM are the kit's.

## State

- Built on Linux (Debian 13, clang 19): the runtime library, the kit's sample
  and the three titles above, each as a package whose `eboot.bin` passes the
  kit's segment check and reads back out of the package unchanged. The large
  self-test is a 339 MB `eboot.bin` in a 341 MB package.
- `tools/ps4/test_vm.sh` runs `console_vm.c` and `ps4_host.c` against a
  stand-in for the kernel's memory calls on Linux: an arena committed on first
  touch by eight threads at once, protection, decommit, release.
- Not known until a console runs them: whether the system loads a 339 MB
  program; every call into the system (memory, pad, sound, the presenter),
  among them whether direct memory can be made inaccessible page by page,
  which the commit-on-first-touch of guest memory stands on (if it cannot,
  the host leaves a granule open and says so once on the kernel log); speed. No PC emulator is expected to stand in: the driver hands Sony's GNM
  driver command buffers and shader code of its own making, which the
  emulators that exist translate only in the form Sony's own libraries write.
- A base PlayStation 4's processor is several times slower a thread than the
  machines this runtime's ports have run on.

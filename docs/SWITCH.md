# Nintendo Switch (homebrew)

The runtime builds as part of a homebrew title for a Switch that runs
unsigned code: an NSO with its NPDM, packed as a `.nsp`. This page is how that
build is made and what it stands on. It is new, and what has and has not been
run is stated where it matters: so far everything has been run in an emulator
and nothing on a console.

## What it stands on

Not Nintendo's SDK.

| Project | What it gives | Licence |
| --- | --- | --- |
| [devkitPro](https://devkitpro.org): devkitA64, libnx, newlib | the compiler, the C and C++ libraries, the system calls and services, the CMake toolchain and the packer (`nx_create_exefs`) | GCC's libraries: GPL-3.0 with the runtime library exception; libnx: ISC; newlib: BSD-style |
| `switch-zlib` (devkitPro's package) | zlib | zlib |
| glslang 15.1.0 with SPIRV-Tools | guest shaders are translated to SPIR-V at run time | glslang: BSD-3-Clause with MIT and Apache-2.0 parts; SPIRV-Tools: Apache-2.0 |
| Vulkan-Headers | what the draw engine is compiled against (`vulkan_vi.h` is the console's surface extension) | Apache-2.0 OR MIT |
| a build of Mesa's NVK for the Switch | the Vulkan driver: a static `libvulkan.a` linked into the title, which talks to the console's own GPU services | Mesa: MIT. The Switch back end depends on whose build it is (nvk-switch's and mesa-switch's are MIT): read its notices |

The driver is not built by this tree: a title is linked with whichever build
of it `PS3RECOMP_SWITCH_VULKAN_LIB` names, and with the libraries
`PS3RECOMP_SWITCH_VULKAN_DEPS` lists beside it. The title is compiled against
the Vulkan-Headers that `tools/switch/build-deps.sh` fetches, not against the
driver's headers, so changing the driver only links the title again. Builds
this tree has been linked with:

- the `nvk-switch` release of Mesa 25.0.7 (Vulkan 1.3; NVK over nxvk's
  back end), whose `NOTICE.md` lists Mesa and its Switch back end as MIT.
  `PS3RECOMP_SWITCH_VULKAN_DEPS=z`. The tests below ran with it.
- [mesa-switch](https://github.com/danfromtico/mesa-switch) (Mesa 26.2,
  NVK over its own Horizon back end, MIT) with the driver changes of the
  [nfsmw-nx](https://github.com/StevensND/nfsmw-nx) port (its
  `mesa/mesa-switch-nfsmw.patch`, MIT like the Mesa files it changes) and
  of UnleashedRecomp
  ([ChanseyIsTheBest/mesa-switch](https://github.com/ChanseyIsTheBest/mesa-switch),
  branch `unleashedrecomp-driver`, the same tree with both sets of changes):
  ZCULL on the Vulkan path, NAK scheduling for the console's memory
  latency, branch flattening, a fix of `FADD32I` with saturation on this
  GPU, operand reuse, unread varyings dropped at link, uncached memory for
  what the CPU only writes, and others. Built on Linux as nfsmw-nx's
  `mesa/linux/build.sh` does (`libvulkan.a`, one archive of every Mesa
  library it needs). `PS3RECOMP_SWITCH_VULKAN_DEPS="expat;zstd;z"`
  (devkitPro's `switch-libexpat`, `switch-libzstd`, `switch-zlib`). Its
  link stubs for Rust's standard library (`rust_switch_stubs.c`) define
  `munmap`, which `switch_host.c` defines over guest memory: make them
  weak in the archive (`objcopy --weaken-symbol=munmap ...`) or the link
  stops at a multiple definition.

Check the licence of the Switch-specific files of the build you take before
distributing a title that contains it.

## How the runtime meets the console

`runtime/platform/host_console.h` is the interface (see `docs/PS5.md` for the
shared layer); `runtime/platform/switch/` is the Switch behind it.

- **Memory.** A process has about 3.2 GB. Nothing is backed lazily: the heap
  (malloc, every thread's stack, the driver's memory) is taken whole at start
  -- a title says how much (`HEAP_MB`) -- and the rest is what the kernel maps
  on request into the alias region, 64 GB of address space. That is this
  host's reserve and commit (`svcMapPhysicalMemory`), in 64 KiB units. It
  needs an installed title whose NPDM grants the call and a system resource
  size (`npdm.json.in`); a program started through the Homebrew Menu's loader
  has neither, and gets no guest memory.
- **Faults.** On a console a data abort is handed back to the program
  (`switch_fault.S`) and is delivered as a signal, so a port's
  commit-on-fault handler would work as elsewhere. An emulator ends the
  program instead. Until the fault path has been run on hardware the default
  is therefore **explicit commits** (`switch_vm.h`): the runtime commits a
  page wherever it hands memory to the guest, and the lifted code's slow
  accessors commit a page on a first touch. `PS3_SWITCH_FAULTS=1` selects the
  fault path. With explicit commits the texture write watch is off, and the
  lifted code's inline span accessors are not used.
- **Threads.** A stack is heap memory, committed whole; there are no detached
  threads and at most 96 threads. `switch_thread.c` wraps `pthread_create`
  and its relatives at link time: a desktop-sized stack request is cut down
  (`PS3_SWITCH_STACK_KB`, default 512; `PS3_SWITCH_STACK_MAX_KB`, default
  8192) and a detached thread is joined once it has ended. Each thread may
  use every core of the process. Every 10 s the log names the busiest
  threads (`PS3_SWITCH_CPU_REPORT=<s>`, 0 for none). The tasks of the SPU
  images in `SPU_QOS_INTERACTIVE` run at priority 0x24, as the sound's
  threads do.
- **Profiling.** `PS3_SWITCH_PROFILE=<file>` samples the program 250 times a
  second. Each thread that ran since the last look is paused
  (`svcSetThreadActivity`), its pc and lr are read (`svcGetThreadContext3`),
  and it is let go. `tools/switch_profile.py <file> <the build's ELF or nm
  listing>` names the hottest functions per thread.
- **Display.** `VK_NN_vi_surface` on the default window, 1280x720 unless
  `PS3_CONSOLE_MODE=<w>x<h>` says otherwise. mesa-switch's swap chain has
  exactly three images (one may be acquired at a time) and FIFO or
  IMMEDIATE, and shows its images with no copy. NVK for the Switch (Mesa 25.0.7
  as nvk-switch builds it) frees a swap chain's images in
  `vkDestroySwapchainKHR` before the window lets go of them, while the
  system's compositor may still show the last one: on a Switch OLED the
  title ended a second or two later with no report. A title calls
  `ps3_switch_window_release()` (`switch_display.c`) before destroying a
  swap chain it hands the display on from, as a launcher does. Kept instead,
  the swap chain holds the window: the next one's `nwindowSetDimensions`
  fails (0xf59, `LibnxError_AlreadyInitialized`), Mesa falls back to copying
  through the CPU, and that path crashed. mesa-switch releases the window
  itself before it frees the images, and refuses a window someone else
  released under it to every later swap chain: with that driver linked (its
  `nouveau_horizon_runtime_get`), `ps3_switch_window_release()` does
  nothing. A released window's format is reset to 0 by libnx, not to the ~0
  it starts with, so the next surface sets it back.
- **The driver's settings.** `switch_display.c` sets, unless `<name>.env`
  already does: `MESA_SHADER_CACHE_DISABLE=true` (the engine's pipeline
  cache holds the same binaries), `NVK_I_WANT_A_BROKEN_VULKAN_DRIVER=1`
  (nvk-switch offers the console's GPU only with it) and `NVK_ZCULL=less`
  (mesa-switch with the UnleashedRecomp changes: the direction of the
  hierarchical depth test, `greater` for reverse-Z depth, `off` to
  compare). With nfsmw-nx's changes it asks for the driver's draw-path
  fast paths (exact, each checking itself against the usual path and
  turning itself off for the session on a difference) unless
  `PS3_SWITCH_NVK_FAST=0`. `PS3_SWITCH_NVMAP_MB=<8..256>` gives nvdrv more
  transfer memory than libnx's 8 MB, for a driver that runs out of it
  (`LibnxNvidiaError_SharedMemoryTooSmall`). Any of the driver's own
  variables can go in `<name>.env`: `NVK_SHADER_STATS=1` logs each compiled
  shader's registers, local memory and spills (`estadisticas de shader:`
  lines on stderr, so in the log), `NAK_TEX_LATENCY`, `NAK_MEM_LATENCY`,
  `NAK_ATTR_LATENCY` (1-1000, default 200) tune NAK's scheduler,
  `NVK_SWITCH_PERF_LOG=1` the Horizon back end's counters.
- **Depth and ZCULL.** NVK gives a depth image a ZCULL plane -- the GPU's
  hierarchical depth test, which throws hidden pixels away before they are
  shaded and keeps what it learnt from one pass to the next -- only when
  it is used as a depth attachment and otherwise only read (no
  `TRANSFER_DST`), with optimal tiling. The Vulkan engine's depth targets
  are made that way on the Switch (`RSX_DEPTH_CLEAR_PASS`, on by default
  there, `0` for the old way, `1` elsewhere): their clears are passes of
  their own, the engine copies nothing into them. The driver logs
  `[nvk] ZCULL: plano de <n> bytes para profundidad <w>x<h>` for each of
  the first eight depth sizes that got one, and `SIN plano ...` with the
  reason for one that did not.
- **Pad and sound.** libnx's `pad` (B is Cross, A Circle, Y Square, X
  Triangle) and `audout` (`switch_io.c`). For a run with no hand on the pad
  (an emulator without a controller), `PS3_CONSOLE_PAD_FILE=<path>` presses
  buttons the way the hosttest host takes them: a line `<mask> [reads]` of
  `PS3_CONSOLE_PAD_*` bits, emptied when it is taken. That is the pad a
  title's own pages read (a launcher); cellPad's `PAD_FILE` presses the
  guest's pad.
- **The process.** It runs from `sdmc:/switch/<name>/`, logs to `<name>.log`
  there and to the kernel's debug output, and reads `<name>.env` (a
  `KEY=VALUE` a line) as its environment, since a title is started with none.
- **A break.** libnx ends the program with `svcBreak` when a lock's kernel
  call fails and from `diagAbortWithResult`. Before that the program logs
  `[switch] svcBreak(...) from +0x...` with a backtrace (offsets from the
  program's start, as `nm` gives them) and, for a lock, its address and what
  it holds (`switch_host.c`, linked in with `--wrap=svcBreak`). Ryujinx then
  tries to print the thread's stack as it would for a title made with
  Nintendo's tools, fails at that for homebrew, and ends itself: with a stack
  overflow (0xC00000FD) when the thread's host stack is deep, an unhandled
  .NET exception otherwise. Neither says anything about the title; the
  break before it does.
- **Thread-locals.** devkitA64 compiles a thread-local read as a call
  (`-mtp=soft`: `__aarch64_read_tp`, which libnx implements), not one
  register read. The lifted code reads the pending tail call after every
  call it makes, so on a console it keeps that in the guest context instead
  (`PS3RECOMP_CTX_TRAMPOLINE`, set for every console).
- **SPU code.** The physics tasks' whole-function forms (`spu_regions.py`)
  build in NEON here (`spu_region_neon.h`, GCC 12 or later) when the title's
  build gives their files `SPU_REGIONS_NEON` with `-frounding-math` and
  `-ffp-contract=off`; without it they compile to empty hooks and the lifted
  code runs them. FPCR's round-toward-zero and flush-to-zero stand in for
  MXCSR's. `tools/test_spu_regions.py`'s programs, built by devkitA64 with
  the console's flags and run under qemu-aarch64 -cpu cortex-a57, end as the
  lifted code does; `PS3_SPU_REGIONS=0` runs the lifted code in a run. A title
  should compile its lifted SPU sources with `-ffp-contract=off`: otherwise
  GCC may fuse a multiply and an add into one step that rounds once, where
  the SPU rounds twice.

## Building

On Linux (WSL works) with devkitPro's `switch-dev` group and `switch-zlib`:

```sh
export DEVKITPRO=/opt/devkitpro
export SWITCH_DEPS=<a folder for the console builds of the headers and glslang>

tools/switch/build-deps.sh       # Vulkan-Headers and glslang (with SPIRV-Tools), from pinned archives

cmake -S . -B build-switch -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/switch.cmake \
      -DPS3RECOMP_SWITCH_VULKAN_LIB=<the driver>/lib/libvulkan.a \
      -DPS3RECOMP_VULKAN_INCLUDE_DIR=$SWITCH_DEPS/include
cmake --build build-switch --target ps3recomp_runtime
```

`-DPS3RECOMP_CONSOLE_VULKAN=OFF` builds the runtime without the draw engine
(no driver and no glslang needed): the null backend, for the tests that draw
nothing. `PS3RECOMP_SWITCH_VULKAN_DEPS` names the libraries the driver wants
beside it (`z` by default; mesa-switch also wants expat and zstd:
`"expat;zstd;z"`). A driver archive changed outside the build folder is not
seen by Ninja: delete the linked program to have it linked again.

Anything else built for the console has to keep the toolchain's own compiler
flags: `-mtp=soft` among them, without which thread-local storage is read
through a register libnx does not set (passing `CMAKE_CXX_FLAGS` to a
dependency's build replaces them, and the first use of a `thread_local` then
faults).

A title is an executable target passed to `ps3_switch_program()`
(`runtime/platform/switch/CMakeLists.txt`), which adds the heap size, writes
the NPDM and packs `<target>.nsp`. An emulator loads the `.nsp` as it is. A
console wants it installed as a title or laid out as an Atmosphere override,
because of the memory calls above; that step has not been done here.

## The test titles

Each keeps its files in `sdmc:/switch/<name>/` and ends its log with
`[switch] exit <status>`.

| Target | Name | What it is |
| --- | --- | --- |
| `ps3recomp_boot_smoke_nsp` | `boot_smoke` | the boot smoke test: loads `smoke.elf` (the build leaves it in `smoke/`; copy it to the title's folder), runs lifted code, a guest thread, three frames on the null backend |
| `console_selftest_nsp` | `selftest` | `tests/console_selftest`: files, float, memory, threads, sound, pad, display. `selftest.env` carries its switches; `SELFTEST_NO_FAULTS=1` where faults are not handed back |
| `rsx_replay_nsp` | `rsx_replay` | the frame replay: a capture through the draw engine and the driver, frames written as PPM. `rsx_replay.args` is its command line (`<capture> --out <prefix> --every 10`) and `rsx_replay.env` its environment: `RSX_REPLAY_SHOW=1` puts the frames on the display as well, `PS3RECOMP_SPIRV_CACHE=<folder>` keeps the translated shaders for the next run |
| `console_vkprobe_nsp` | `vkprobe` | `tests/console_vkprobe`: the image copies and shader reads the draw engine depends on, each a check with a known answer; the exit status is the number that failed |

## State

- The runtime library (with and without the draw engine) and the four titles
  build with devkitA64 (GCC 16.1), libnx 4.12 and glslang 15.1.0.
- Nothing has been run on a console. Everything below was run in the Ryujinx
  emulator (1.3.351), with explicit commits, and says as much about the
  emulator as about the port:
  - the boot smoke test passes, and so does the self-test with
    `SELFTEST_NO_FAULTS=1`: files, float, memory, 64 threads, sound, pad, and
    the display through the driver (Vulkan 1.3, 1280x720);
  - the replay draws captures of a game through the draw engine: geometry,
    textures, text and blending are right, and frames reach the display
    through the engine's swap chain. Everything that reads a depth buffer in
    a shader is missing (shadows, soft particles), so the frames do not match
    the desktop references;
  - the probe says why, and passes 8 of its 26 checks there: a texel fetch
    (`Load`) reads zero from any image where a sampler reads it right, the
    depth aspect of a depth-stencil image is a texture format the emulator
    does not know, and the shifts and masks of the depth pack helper become
    an instruction (a byte permute) it does not implement. Reading back a
    whole image the GPU wrote returns a quarter of each row; as four stripes
    it is right, which `RSX_VK_READBACK_STRIPES=4` asks of the engine.
- On this tree (the console layer of the PlayStation 5 builds, December
  2026), in Ryujinx 1.4.4 with explicit commits and a game's guest ranges
  committed up front (`PS3_SWITCH_PRECOMMIT`): the self-test passes every
  test; a game built on it shows its launcher, boots, reaches its title
  screen and menus at the emulator's 60 frames a second, and starts a new
  game and plays its first fight with its music (at about 10 frames a
  second there, which says nothing of a console). The emulator had ended
  whenever that game's native MP3 decoder worked on its state in
  thread-local storage, reporting an unmapped read of a texture descriptor
  by its GPU (and overflowing its own stack doing so); with the state in a
  heap block per thread it runs. The same work in static storage runs too,
  and a copy into those thread-locals afterwards does no harm: why the
  thread-locals matter is not known. A build whose SPU helpers are NEON (no
  `DOD3_SWITCH_EMULATOR`) ends earlier, in lifted SPU code, as with
  1.3.351. The emulator also needs a lot of memory: about 13 GB of the
  host's commit and RAM for that game.
- So the first things to run on a console are the self-test without
  `SELFTEST_NO_FAULTS` and with `PS3_SWITCH_FAULTS=1` (are faults handed
  back?), and the probe (which of those checks fail on the real GPU with
  this driver?).
- Not done: installing a title on a console, thread priorities and core
  affinity (every thread runs at the default), rumble.

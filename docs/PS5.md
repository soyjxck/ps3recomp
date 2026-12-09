# PlayStation 5 (homebrew)

The runtime builds as part of a homebrew title for a jailbroken PlayStation 5:
a folder with an `eboot.bin` that the console's home screen starts. This page
is how that build is made and what it stands on. It is new, and what has and
has not been run on a console is stated where it matters.

## What it stands on

Not Sony's SDK. Three open projects by Mihawk, and the payload SDK they build
on:

| Project | What it gives | Licence |
| --- | --- | --- |
| [ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk) | the compiler wrappers, C library and link stubs | GPL-3.0-or-later |
| PS5_PayloadSDK (mihawk-99's fork) | the platform layer `libps5platform.a`: a heap and thread stacks in direct memory, the C library functions the console lacks, the kernel calls declared | GPL-3.0-or-later |
| PS5_Mesa, PS5_Vulkan | Mesa's RADV Vulkan driver built for the console and linked into the title, the link recipe, the tool that converts and signs the executable, `libc.prx` | Mesa: MIT; PS5_Vulkan: GPL-3.0-or-later |

The simplest way to have all of it built is PS5_VulkanTemplate's
`ps5/tools/bootstrap.sh`, which clones the projects side by side and builds
the driver once. A Linux host (WSL works) with clang 18 or later, lld, cmake,
ninja, meson, glslang's tools and `libclang-rt-dev` is needed.

**Licence of a built title.** A title links the platform layer and
PS5_Vulkan's start-up code statically, so a title that is *distributed* is
under GPL-3.0 as a whole and must come with its complete corresponding source.
Building one for a console of your own is not distribution. A port whose
executable contains recompiled game code has to settle this before it
publishes a PS5 build.

## How the runtime meets the console

`runtime/platform/host_console.h` is the whole interface: what a console
supplies, and the only way the shared code reaches it. A console differs from
the desktop hosts in kind:

- **Memory.** An anonymous mapping comes out of a small budget (448 MiB
  unless the title's `param.json` asks for more, up to 1 GiB:
  `tools/ps5/link-title.sh --flexible-mb`; on the console the program's own
  image is charged to it, so a title with hundreds of MiB of code needs the
  larger figure), and
  the large pool (12 GiB of "direct memory") is physical memory a program maps
  itself. So guest memory is reserved as address space and committed 64 KiB at
  a time on first touch, as on Windows: `runtime/platform/console_vm.c` is the
  Win32 `VirtualAlloc` family with reserving and committing as two real steps,
  and a port's commit-on-fault handler works as it does on Windows. The
  console clears nothing it hands out, and a unit is committed by one thread
  while others run, so the host never lets memory be reached at a guest
  address before it is zero: it is cleared through a view of the host's own
  first, a commit only opens it, and a decommit closes it and clears it again
  (`runtime/platform/ps5/ps5_host.c`).
- **Threads.** A stack is found at once, not as it is touched. Every
  `pthread_create` goes through `runtime/platform/console_threads.c` (the
  build passes `console_threads.h` with `-include`), which cuts a
  desktop-sized request down (`PS3_CONSOLE_STACK_MB`, default 32), has the
  console place the stack in direct memory, and sets the floating-point state
  (a thread starts with denormals flushed).
- **Display.** No window: `rsx_vulkan_engine.c` has a third variant
  (`PS3RECOMP_VULKAN_ENGINE_CONSOLE`) that takes the driver's entry point and
  the surface from the console. On the PS5 that is `VK_KHR_display`, in a mode
  of 3840x2160, 2560x1440 or 1920x1080 (`PS3_CONSOLE_MODE=<w>x<h>[@<hz>]`,
  default 1920x1080@60).
- **Pad and sound.** `cellPad` and `cellAudio` have a console back end each;
  the PS5's are `scePad` and `sceAudioOut` (`runtime/platform/ps5/ps5_io.c`).
- **The process.** It runs from `/app0/`, logs to `<name>.log` in its data
  folder (standard output) and the console's kernel log (standard error; a
  port whose own messages are on standard error sends that to the file too,
  `ps3_console_log_stderr`), and ends by asking the shell to close it
  (`exit()` is wrapped at link time). The log of the run before is kept as
  `<name>.before.log`.
- **Two folders.** A title has a content folder it only reads
  (`ps3_console_content_dir`: `/app0/`, its own files and whatever was put
  beside them) and a data folder for all it writes
  (`ps3_console_data_dir`). They are the same folder for a title run from a
  folder under `/data/homebrew`, which the loader mounts writable. They are
  two when `/app0` cannot be written -- a loader mounts an image read-only,
  an installed package is read-only -- or when the content holds a file
  named `content.image` (whatever packs an image writes it): the data
  folder is then `/download0/`, the console's own place for a title's data,
  which exists when `param.json` has a `downloadDataSize`
  (`tools/ps5/link-title.sh --download-mb`, 256 by default) and is kept
  when the title is replaced by a newer build. Outside the title it is a
  file of the console's (`/user/download/<TITLE_ID>/download0.dat`), and a
  folder only while the title runs
  (`/mnt/sandbox/<TITLE_ID>_000/download0/`): that is when its log and
  saves can be fetched. None of this has been run on a console; where
  `/download0` lives is as other projects' documents say.
- **Thread-locals** are emulated by the console's compiler: an access is a
  call, and each variable is an allocation of its own on each thread, so
  nothing may assume a distance between two (`ps3_indirect_call` did).
  Lifted code looks at a pending tail call after every call it makes, so on
  a console that lives in the guest context instead
  (`PS3RECOMP_CTX_TRAMPOLINE`, which a console build defines).
- **The C library** is short of names a desktop's has, and a missing one is
  not a link error: a stub library defines it, no module a title loads
  exports it, and the call jumps to address 0. `tools/ps5/link-title.sh`
  refuses a title with such an import. What the runtime and a C++ port use
  beyond the driver's own list is bound there to the platform layer's
  stand-ins (`isatty`, `getcwd`, `realpath`, `tmpfile`, `umask`) or answered
  by the host (`pathconf`, which the C++ library's `std::filesystem` asks),
  and the runtime does without the rest on a console: no `sbrk` (the
  guest-pointer trap, which reserves the low 4 GiB, is a desktop diagnostic),
  no `timegm` (`cellRtc` counts the days itself), no `_setjmp` (the SPU
  code's jumps are `sigsetjmp` without the mask). `symlink` is bound by the
  driver's recipe to a stand-in that always fails: a port that links folders
  needs a way without.

`PS3RECOMP_CONSOLE=hosttest` builds the same console code paths on Linux
(`runtime/platform/hosttest`: memory with a console's granularity, capped
stacks placed by the host, a headless Vulkan surface), which is where they
can be debugged. `PS3_CONSOLE_STACK_REPORT=<seconds>` says there how much of
its stack each thread has used. It has no pad of its own;
`PS3_CONSOLE_PAD_FILE=<path>` gives port 0 one that a test presses by
writing a line to that file, a mask of the `PS3_CONSOLE_PAD_*` bits and
optionally for how many reads (`echo 0x4000 > pad.txt` is Cross). The file
is emptied when the line is taken. That is the pad a title's own pages read
through `ps3_console_pad_read`; the guest's pad has cellPad's `PAD_FILE`.

The Vulkan engine's temporal upscaling (`RSX_UPSCALE=taa|fsr3`,
[RSX_GRAPHICS.md](RSX_GRAPHICS.md)) is there on a console as everywhere
else, off unless asked for. What differs: FSR 3.1's two pyramid passes never
use subgroup operations (RADV's port reports subgroups the hardware does not
have: a 128-invocation wave64 workgroup counted as one subgroup), and each
surface's own motion is off unless `RSX_OBJECT_MOTION=1` (its builds and the
vertex programs' text it keeps come out of the flexible memory; at most
`RSX_OBJECT_MOTION_MAX` builds, 64). The upscaler's images are the driver's,
in direct memory. Untested on a console so far.

## Building

```sh
export PS5_PAYLOAD_SDK=<PS5_VulkanTemplate>/.deps/native/ps5-payload-sdk
export PS5_VULKAN_DIR=<PS5_Vulkan>
export PS5_DEPS=<a folder for the console builds of zlib and glslang>

tools/ps5/build-deps.sh          # zlib and glslang (with SPIRV-Tools), from pinned archives

cmake -S . -B build-ps5 -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/ps5.cmake \
      -DPS3RECOMP_VULKAN_INCLUDE_DIR=$PS5_VULKAN_DIR/.deps/native/radv-release/include
cmake --build build-ps5 --target ps3recomp_runtime
```

A title is not linked by CMake: `tools/ps5/link-title.sh` takes objects and
archives, links them with the driver through PS5_Vulkan's recipe, converts and
signs the result, and writes the title folder (`eboot.bin`,
`sce_module/libc.prx`, `sce_sys/param.json`, `sce_sys/icon0.png`). It leaves
out a `libz.a` of its own: the driver archive already carries zlib.

## A title as one file

A title folder is one way to put a title on a console. The loader that
mounts such folders (ShadowMountPlus) also mounts a single file holding the
folder as a file system: `.ffpkg` is a UFS2 image (the form that loader
recommends), `.exfat` an exFAT image, `.ffpfs`/`.ffpfsc` a PFS image, plain
or compressed. It looks for them in `/data/homebrew/` and in a `homebrew`
folder on USB and extended drives, expects `sce_sys/param.json` at the
image's root, and mounts an image read-only unless its settings say
otherwise. The PS5_Vulkan project builds `.ffpkg` images of its own titles
with UFS2Tool and has started them on consoles (its `docs/FFPKG.md`).

For the runtime an image is a content folder that cannot be written
("Two folders", above): whatever packs one puts a file named
`content.image` at its root, the host then keeps the title's data in
`/download0` whether or not the image was mounted writable, and the title
must have been linked with enough room there (`--download-mb`). A port
that reads a game from its content folder packs the game into the image
with the title; Drakengard 3's `dod3_console_package` does that
(`docs/CONSOLES.md` there), driving UFS2Tool and reading the image back
with a UFS2 reader of its own.

A jailbroken console can also install a title from a package file where its
kernel patches support that (a "debug fPKG"; other projects' documents give
firmware up to 11.60, and 12.00 to 13.60 as a beta at the end of November
2026). Open tools that build such packages exist (LibProsperoPkg and
programs around it, GPL-3.0); none is used here and none was run. An
installed package is a read-only `/app0` like an image, so nothing in the
runtime would differ.

Not run on a console: no image made here has been mounted there.

## The console self-test

`tests/console_selftest/selftest.c` checks what the runtime needs of a console
through the same doors the runtime uses, with nothing of a game involved:

```sh
tools/ps5/build-selftest.sh --runtime build-ps5 --out dist                  # dist/PPSA93101
tools/ps5/build-selftest.sh --runtime build-ps5 --out dist --big-code 300   # dist/PPSA93102
```

The second pads the program's code out to 300 MiB with a function every MiB,
to show that an executable the size of a recompiled game loads.

Copy a title folder to `/data/homebrew/<TITLE_ID>/` on the console (FTP) and
start it from the home screen. It draws a row of bars, one a test, in this
order: files, float, arena, protect, volume, threads, speed, bigcode, sound,
pad, display. Grey is not run yet, yellow running, green passed, red failed,
blue skipped. A square moves along the bottom while frames are presented, the
square above it lights (and the pad rumbles) while Cross is held, and a 440 Hz
tone plays for two seconds during the sound test. OPTIONS ends it, as do 45
seconds after the tests. The numbers are in `selftest.log` in the title's
folder and in the kernel log.

On Linux the same test runs under `PS3RECOMP_CONSOLE=hosttest`
(`cmake --build <dir> --target console_selftest`, with `SELFTEST_NO_PAD=1`).

## A profiler on the console

A console has no profiler a title can be run under, so the title samples
itself (`runtime/platform/console_prof.h`). It is off unless the data folder
holds a file `prof.txt` when the first frame is shown; its lines are `ms=2`
(sample every so many milliseconds), `window=20` (write `prof_01.txt`,
`prof_02.txt`... every so many seconds) and `ab=0` (N: every N seconds the
two busiest threads get a core each, or not, in turn, with both frame times
in the windows). `tools/console_prof.py
<the title's ELF> <prof_01.txt>...` names what is in the windows: the frame
times, then the busiest threads with their hottest functions.

## The memory code against a stand-in kernel

`hosttest` has Linux's memory under it, which arrives zeroed and cannot show
what a console's does. `tools/ps5/test_vm.sh` compiles the PlayStation 5
host's own memory code (`ps5_host.c`, with `console_vm.c` and the Win32 shim
above it) for Linux against a stand-in for the console's kernel
(`runtime/platform/ps5/tests/ps5_vm_test.c`): direct memory that is handed
out dirty, mapped only at fixed addresses inside reservations, and a kernel
that is slow to return from a call that opens memory. Eight threads touch
the same 64 KiB unit of a guest arena at the same moment, at addresses of
their own, and must read zero where they have not written and their own
value where they have; then the same for decommitted units and for pages
committed and decommitted inside a unit. A host that opens a unit before it
is clear fails it at once (the revision before this test did: thousands of
dirty reads). It needs the payload SDK for its `ps5platform` headers and
links nothing of it.

## State

- The runtime library and both self-test titles build (clang 19, payload SDK
  fork 611893f, RADV at PS5 Mesa 1ba9874).
- Under `hosttest` on Linux the self-test passes: the commit-on-fault arena
  with four threads racing, protection and decommit, 64 threads with capped
  stacks, the display path on a headless surface, the C library names above.
- The PlayStation 5 host's memory code passes `tools/ps5/test_vm.sh` (above).
- On a console (firmware 13.60, 2026-12-03) both self-test titles pass every
  test, the one with 300 MiB of code among them, and a game on this runtime,
  Drakengard 3, runs at about 60 frames a second at 1080p (that port's
  `docs/CONSOLES.md`). Those runs were from folders under `/data/homebrew`:
  no image has been mounted on a console, and `/download0` has not been
  seen there.

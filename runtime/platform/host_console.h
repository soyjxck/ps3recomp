/*
 * ps3recomp - a games console as the host.
 *
 * The desktop hosts differ in spelling: Windows has the Win32 calls, and Linux
 * and macOS reach the same things through POSIX (runtime/platform/win32_compat.c
 * is that translation). A console differs in kind:
 *
 *   - memory is not lazily backed. An anonymous mapping comes out of a small
 *     budget, and everything large is physical memory the program maps where
 *     it wants it. Guest memory is therefore reserved as address space and
 *     backed a piece at a time, as on Windows (reserve, commit on first use);
 *   - there is no window system: one display, a mode, a swapchain;
 *   - the pad and the sound go through the console's own services;
 *   - the program runs from a folder it is given, with no working directory,
 *     and ends by telling the system so.
 *
 * A console build defines PS3RECOMP_HOST_CONSOLE (set below for the targets
 * known here, or by the build) and links one implementation of the functions
 * declared here, runtime/platform/<console>/. The shared code calls nothing
 * else of the console:
 *
 *   runtime/platform/console_vm.c     VirtualAlloc and its family
 *   runtime/platform/win32_compat.c   threads (stack sizes, per-thread state)
 *   runtime/platform/vm_watch.c       page protection of the texture watch
 *   libs/video/rsx_vulkan_engine.c    the display (PS3RECOMP_VULKAN_ENGINE_CONSOLE)
 *   libs/input/cellPad.c              the pad
 *   libs/audio/cellAudio.c            the sound
 */
#ifndef PS3RECOMP_HOST_CONSOLE_H
#define PS3RECOMP_HOST_CONSOLE_H

#if !defined(PS3RECOMP_HOST_CONSOLE) && \
    (defined(__PROSPERO__) || defined(__ORBIS__) || defined(__OPENORBIS__) || defined(__SWITCH__))
#  define PS3RECOMP_HOST_CONSOLE 1
#endif

#ifdef PS3RECOMP_HOST_CONSOLE

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the process ------------------------------------------------------------ */

/* Once, first thing in main: the log, the floating-point state of the first
 * thread, whatever the console wants said before a frame is shown. */
void ps3_console_init(const char* title);

/* A title's two folders, each with a trailing slash. There is no working
 * directory to fall back on.
 *
 *   content   what the title was shipped with and what was put beside it
 *             before it ran: its own files, a game's files. Read only: it
 *             may be a package or a mounted image, and a port never writes
 *             under it.
 *   data      what the title writes: its settings, its log, saves, caches.
 *             Always writable, and what a new build of the title leaves
 *             alone.
 *
 * They are the same folder where a console gives a title one writable
 * folder for everything (a PlayStation 5 title run from a folder: "/app0/"
 * for both), and two where the content cannot be written (a PlayStation 5
 * title in a mounted image: "/app0/" and "/download0/"; a PlayStation 4
 * package: "/app0/" and a folder under "/data/"). A port asks for both and
 * never assumes which case it is in. */
const char* ps3_console_content_dir(void);
const char* ps3_console_data_dir(void);

/* Ends the title the way the console wants it ended. Does not return. */
void ps3_console_exit(int code) __attribute__((noreturn));

/* For a port whose own messages are on standard error: from here on they go
 * where a player can fetch them, the log ps3_console_init opened, in order
 * with what is written to standard output. A console whose standard error is
 * already that (or a terminal) does nothing, which is the default
 * (console_vm.c): a console defines this only when it has to move the
 * stream. */
void ps3_console_log_stderr(void);

/* ---- memory ----------------------------------------------------------------- */

#define PS3_CONSOLE_PROT_NONE   0
#define PS3_CONSOLE_PROT_READ   1
#define PS3_CONSOLE_PROT_WRITE  2
#define PS3_CONSOLE_PROT_EXEC   4

/* The unit of a protection change, and the unit memory is committed in (a
 * power of two, a multiple of the page size; 64 KiB wherever the console
 * allows, which is also what Win32 code assumes of an allocation). */
size_t ps3_console_page_size(void);
size_t ps3_console_commit_unit(void);

/* Address space nothing else is given, inaccessible. `at` is where it must be
 * (NULL: anywhere, aligned to `alignment`, a power of two). NULL on failure. */
void* ps3_console_vm_reserve(void* at, size_t bytes, size_t alignment);
/* Gives a whole reservation back; nothing in it is committed any more. */
int   ps3_console_vm_release(void* base, size_t bytes);

/* Backs whole commit units, none of them committed, with zeroed memory under
 * the protection given. Called from a fault handler: system calls only, no
 * lock a thread can hold while it touches guest memory. 0 on success. */
int   ps3_console_vm_commit(void* address, size_t bytes, int prot);
/* Takes the memory of whole committed units away again; a later commit of
 * them sees zeros. */
int   ps3_console_vm_decommit(void* address, size_t bytes);
/* Whole pages inside committed units. Called from a fault handler too. */
int   ps3_console_vm_protect(void* address, size_t bytes, int prot);
/* What the system has mapped at an address that is not one of the
 * reservations above (the program, its heap, a stack): 1 with the mapping's
 * bounds and protection, 0 when nothing is there or the console cannot say. */
int   ps3_console_vm_query(void* address, void** start, void** end, int* prot);
/* The memory behind the reservations made through the Win32 calls now, in
 * bytes (whole commit units): what the guest's address space and the
 * runtime's own arenas cost the console. Kept by console_vm.c for every
 * console; any thread. */
size_t ps3_console_vm_committed(void);
/* VirtualProtect for code that does not see the Win32 names (the guest
 * memory manager, runtime/memory/vm.h): PS3_CONSOLE_PROT_* on whole pages of
 * a reservation made through the shim, which keeps the record of every page
 * -- a protection changed behind it (mprotect) would be missed by the
 * commit-on-fault handler and by VirtualQuery. 0 on success; a range with a
 * reserved page in it is refused, as on Windows. console_vm.c, every console. */
int ps3_console_vm_shim_protect(void* address, size_t bytes, int prot);

/* The processors a title's threads run on. */
int   ps3_console_cpu_count(void);

/* ---- threads ---------------------------------------------------------------- */

/* The stack a host thread gets when `requested` bytes are asked for (0: the
 * default). Where stacks are physical memory a desktop-sized request (a guest
 * thread asks for 256 MB and touches a fraction) has to be cut down. */
size_t ps3_console_thread_stack(size_t requested);
/* A stack of that many bytes where the console has the memory for one, or
 * NULL to leave its placing to the C library. A stack is given back from the
 * thread that is still running on it, as that thread ends: the console must
 * not hand it out again at once. */
void*  ps3_console_stack_alloc(size_t bytes);
void   ps3_console_stack_free(void* stack, size_t bytes);
/* First thing on every thread the runtime starts: the floating-point state
 * the lifted code expects (IEEE, no flush-to-zero). */
void   ps3_console_thread_enter(void);

/* ---- the display (rsx_vulkan_engine.c) ---------------------------------------- */

/* vkGetInstanceProcAddr of the driver, which is linked in or loaded by the
 * platform (the engine takes every other entry point from it). */
void* ps3_console_vk_loader(void);
/* The instance extensions the surface needs; returns their number. */
int   ps3_console_vk_instance_extensions(const char** names, int capacity);
/* The size of the display's mode in pixels. */
void  ps3_console_display_size(uint32_t* width, uint32_t* height);
/* Makes the surface of the display (a VkSurfaceKHR in *surface) for an
 * instance made with those extensions. 0 on success. */
int   ps3_console_vk_create_surface(void* instance, uint64_t* surface);
/* Once a frame, on the thread that presents: system events. Nonzero when the
 * system asks the title to end. */
int   ps3_console_pump(void);
/* Before the first present, once: the console may be showing a splash screen. */
void  ps3_console_first_frame(void);

/* ---- the pad (cellPad.c) ------------------------------------------------------ */

typedef struct ps3_console_pad {
    int      connected;
    int      kind;                 /* CELL_PAD_HOST_* of cellPad.h */
    uint16_t buttons;              /* CELL_PAD_CTRL_*, as cellPad's host state */
    uint8_t  lx, ly, rx, ry;       /* 0..255, 128 at rest, y down-positive */
    uint8_t  l2, r2;               /* 0..255 */
} ps3_console_pad;

/* The buttons of ps3_console_pad, in the PS3's own layout: the first digital
 * byte in the low eight bits, the second in the high eight. */
#define PS3_CONSOLE_PAD_SELECT    0x0001
#define PS3_CONSOLE_PAD_L3        0x0002
#define PS3_CONSOLE_PAD_R3        0x0004
#define PS3_CONSOLE_PAD_START     0x0008
#define PS3_CONSOLE_PAD_UP        0x0010
#define PS3_CONSOLE_PAD_RIGHT     0x0020
#define PS3_CONSOLE_PAD_DOWN      0x0040
#define PS3_CONSOLE_PAD_LEFT      0x0080
#define PS3_CONSOLE_PAD_L2        0x0100
#define PS3_CONSOLE_PAD_R2        0x0200
#define PS3_CONSOLE_PAD_L1        0x0400
#define PS3_CONSOLE_PAD_R1        0x0800
#define PS3_CONSOLE_PAD_TRIANGLE  0x1000
#define PS3_CONSOLE_PAD_CIRCLE    0x2000
#define PS3_CONSOLE_PAD_CROSS     0x4000
#define PS3_CONSOLE_PAD_SQUARE    0x8000

/* The state of the pad on a port (0..3) now. Returns 0 when the port has no
 * pad (*pad is then at rest and not connected). Called at most every few
 * milliseconds, from any one thread at a time. */
int  ps3_console_pad_read(int port, ps3_console_pad* pad);
/* The two motors: the small one on or off, the large one 0..255. */
void ps3_console_pad_rumble(int port, int small_on, uint8_t large);

/* ---- the sound (cellAudio.c) -------------------------------------------------- */

/* One output of interleaved stereo float samples at 48 kHz. 0 on success. */
int      ps3_console_audio_open(void);
void     ps3_console_audio_close(void);
/* Queues frames (pairs of samples); never blocks, and drops what does not fit. */
void     ps3_console_audio_submit(const float* samples, uint32_t frames);
/* Frames queued and not yet handed to the device. */
uint32_t ps3_console_audio_queued(void);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_HOST_CONSOLE */
#endif /* PS3RECOMP_HOST_CONSOLE_H */

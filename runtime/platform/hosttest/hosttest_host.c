/*
 * ps3recomp - a console's rules on a Linux desktop (PS3RECOMP_CONSOLE=hosttest).
 *
 * Not a port: a stand-in for one, so the code a console build takes (the
 * console half of the Win32 shim's memory, the commit-on-fault arena, the
 * Vulkan engine without a window, the console pad and sound back ends) can be
 * built, run and debugged where there is a debugger. It keeps to what a
 * console gives and no more:
 *
 *   - memory is reserved inaccessible and committed in 64 KiB units, with
 *     16 KiB pages for protection (a console's sizes, on a 4 KiB kernel);
 *     nothing is accessible that was not committed;
 *   - a thread's stack is capped as a console's is (PS3_CONSOLE_STACK_MB,
 *     default 32), so code that only survives on a desktop's lazily backed
 *     256 MB stacks shows here;
 *   - no pad; the sound is a clock that takes samples at 48 kHz.
 *
 * The display is in hosttest_display.c.
 */
#if defined(PS3RECOMP_CONSOLE_HOSTTEST)

#if !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "../host_console.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#if defined(__x86_64__)
#include <xmmintrin.h>
#endif

/* ---- the process ------------------------------------------------------------ */

void ps3_console_init(const char* title)
{
    fprintf(stderr, "[%s] starts (a console's rules on this host)\n", title && *title ? title : "ps3recomp");
}

const char* ps3_console_data_dir(void)
{
    static char dir[1024];
    if (!dir[0]) {
        const char* e = getenv("PS3_CONSOLE_DATA_DIR");
        snprintf(dir, sizeof dir, "%s", e && *e ? e : "./");
        const size_t n = strlen(dir);
        if (n && n + 1 < sizeof dir && dir[n - 1] != '/') { dir[n] = '/'; dir[n + 1] = 0; }
    }
    return dir;
}

void ps3_console_exit(int code)
{
    fflush(NULL);
    _exit(code);
}

void ps3_console_first_frame(void) { }
int  ps3_console_pump(void) { return 0; }

int ps3_console_cpu_count(void)
{
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}

/* ---- threads ---------------------------------------------------------------- */

size_t ps3_console_thread_stack(size_t requested)
{
    static size_t cap;
    if (!cap) {
        const char* e = getenv("PS3_CONSOLE_STACK_MB");
        long mb = e ? atol(e) : 0;
        if (mb < 1 || mb > 1024) mb = 32;
        cap = (size_t)mb << 20;
    }
    if (requested == 0) return 0;
    if (requested < ((size_t)2 << 20)) requested = (size_t)2 << 20;
    return requested > cap ? cap : requested;
}

/* The C library places stacks here, and the kernel backs them as they are used. */
void* ps3_console_stack_alloc(size_t bytes) { (void)bytes; return NULL; }
void  ps3_console_stack_free(void* stack, size_t bytes) { (void)stack; (void)bytes; }

void ps3_console_thread_enter(void)
{
#if defined(__x86_64__)
    _mm_setcsr(0x1F80u);
#endif
}

/* ---- memory ----------------------------------------------------------------- */

#define HT_PAGE ((size_t)0x4000)
#define HT_UNIT ((size_t)0x10000)

size_t ps3_console_page_size(void)   { return HT_PAGE; }
size_t ps3_console_commit_unit(void) { return HT_UNIT; }

static int ht_prot(int prot)
{
    return ((prot & PS3_CONSOLE_PROT_READ)  ? PROT_READ  : 0) |
           ((prot & PS3_CONSOLE_PROT_WRITE) ? PROT_WRITE : 0) |
           ((prot & PS3_CONSOLE_PROT_EXEC)  ? PROT_EXEC  : 0);
}

void* ps3_console_vm_reserve(void* at, size_t bytes, size_t alignment)
{
    if (bytes == 0 || (bytes & (HT_UNIT - 1))) return NULL;
    if (at) {
        void* p = mmap(at, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED) return NULL;
        if (p != at) { munmap(p, bytes); return NULL; }
        return p;
    }
    /* as a console's host does: a guest address space on a 4 GiB boundary */
    if (bytes >= ((size_t)1 << 30) && alignment < ((size_t)1 << 32)) alignment = (size_t)1 << 32;
    if (alignment < HT_UNIT) alignment = HT_UNIT;
    uint8_t* raw = (uint8_t*)mmap(NULL, bytes + alignment, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (raw == MAP_FAILED) return NULL;
    uint8_t* base = (uint8_t*)(((uintptr_t)raw + alignment - 1) & ~(uintptr_t)(alignment - 1));
    if (base > raw) munmap(raw, (size_t)(base - raw));
    if (raw + bytes + alignment > base + bytes) munmap(base + bytes, (size_t)((raw + bytes + alignment) - (base + bytes)));
    return base;
}

int ps3_console_vm_release(void* base, size_t bytes) { return munmap(base, bytes); }

int ps3_console_vm_commit(void* address, size_t bytes, int prot)
{
    if (((uintptr_t)address & (HT_UNIT - 1)) || (bytes & (HT_UNIT - 1)) || bytes == 0) return -1;
    /* a decommit dropped the pages, so they read zero again */
    return mprotect(address, bytes, ht_prot(prot));
}

int ps3_console_vm_decommit(void* address, size_t bytes)
{
    if (((uintptr_t)address & (HT_UNIT - 1)) || (bytes & (HT_UNIT - 1)) || bytes == 0) return -1;
    if (mprotect(address, bytes, PROT_NONE) != 0) return -1;
    return madvise(address, bytes, MADV_DONTNEED);
}

int ps3_console_vm_protect(void* address, size_t bytes, int prot)
{
    if (((uintptr_t)address & (HT_PAGE - 1)) || (bytes & (HT_PAGE - 1))) return -1;
    return mprotect(address, bytes, ht_prot(prot));
}

int ps3_console_vm_query(void* address, void** start, void** end, int* prot)
{
    /* /proc/self/maps is sorted by address */
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    int found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
        if ((uintptr_t)address < (uintptr_t)lo) break;
        if ((uintptr_t)address >= (uintptr_t)hi) continue;
        *start = (void*)(uintptr_t)lo; *end = (void*)(uintptr_t)hi;
        *prot = (perms[0] == 'r' ? PS3_CONSOLE_PROT_READ : 0) | (perms[1] == 'w' ? PS3_CONSOLE_PROT_WRITE : 0) |
                (perms[2] == 'x' ? PS3_CONSOLE_PROT_EXEC : 0);
        found = 1;
    }
    fclose(f);
    return found;
}

/* ---- the pad and the sound ------------------------------------------------------ */

int ps3_console_pad_read(int port, ps3_console_pad* pad)
{
    (void)port;
    memset(pad, 0, sizeof *pad);
    pad->lx = pad->ly = pad->rx = pad->ry = 128;
    return 0;
}

void ps3_console_pad_rumble(int port, int small_on, uint8_t large) { (void)port; (void)small_on; (void)large; }

/* A device that plays what it is given at 48 kHz and keeps at most a sixth of
 * a second: what is queued is what was submitted less what the clock has
 * played since. */
static int      s_audio_open;
static double   s_audio_t0;
static uint64_t s_audio_submitted, s_audio_dropped_before;

static double ht_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

int ps3_console_audio_open(void)
{
    s_audio_open = 1; s_audio_t0 = ht_now(); s_audio_submitted = 0; s_audio_dropped_before = 0;
    return 0;
}

void ps3_console_audio_close(void) { s_audio_open = 0; }

uint32_t ps3_console_audio_queued(void)
{
    if (!s_audio_open) return 0;
    const uint64_t played = (uint64_t)((ht_now() - s_audio_t0) * 48000.0);
    /* a device that ran dry does not catch up: what it could have played while empty is gone */
    if (played > s_audio_submitted + s_audio_dropped_before) s_audio_dropped_before = played - s_audio_submitted;
    const uint64_t done = played - s_audio_dropped_before;
    return (uint32_t)(s_audio_submitted > done ? s_audio_submitted - done : 0);
}

void ps3_console_audio_submit(const float* samples, uint32_t frames)
{
    (void)samples;
    if (!s_audio_open) return;
    const uint32_t queued = ps3_console_audio_queued();
    const uint32_t room = queued < 8192u ? 8192u - queued : 0;
    s_audio_submitted += frames > room ? room : frames;
}

#else
typedef int ps3recomp_hosttest_host_unused;
#endif /* PS3RECOMP_CONSOLE_HOSTTEST */

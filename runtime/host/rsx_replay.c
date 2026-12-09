/*
 * rsx_replay - play a frame capture (libs/video/rsx_capture.h) back through the
 * register-file draw engine and the headless Metal backend, with no game.
 *
 *   rsx_replay <capture.rsxcap> [--out <prefix>] [--every <n>] [--last <n>]
 *              [--from <present>] [--surf <dir>]
 *
 *   --out    write presented frames as <prefix>.<present>.ppm
 *   --every  ...every n-th present (default 1)
 *   --last   ...only the last n presents (overrides --every's start)
 *   --from   ...only from this present on
 *   --surf   also dump every render target (RSX_SURF_DUMP_DIR) at the
 *            presents --out writes
 *   --hold   <present> <n>: that present's frame played n more times (the
 *            stream from the present before it), each written as
 *            <prefix>.<present>.h<k>.ppm: a scene that stands still, to see
 *            what changes from frame to frame by itself -- a temporal
 *            upscaler's sub-pixel offsets and what it makes of them
 *   --bench  <n>: the capture decompressed into memory and played n times
 *            in one process, the first to warm the caches (pipelines,
 *            textures, vertex buffers); each pass reports wall and thread
 *            CPU time per present, and the CPU spent copying the capture's
 *            pages (the replay's own work, not the engine's). The steady
 *            passes are the engine's cost on these frames, the same every
 *            run: the benchmark for walker changes. RSX_REPLAY_PROF=1
 *            (Windows) samples this thread every millisecond during the
 *            steady passes and prints its hottest functions, self and
 *            inclusive, named through the PDB
 *            (RSX_REPLAY_PROF_CALLERS=<fn>: that function's callers;
 *            RSX_REPLAY_PROF_LINES=<fn>: its own samples by source line). The
 *            bench stands in for the
 *            game's page write-watch, as the game hashes only what was
 *            written: a page record is a write (the capture records a page
 *            only when its bytes changed). RSX_REPLAY_WATCH=0 turns that
 *            off, =1 turns it on outside the bench.
 *   --fifo   the methods through the FIFO walker (cellGcmSys.c): the
 *            stream is written as command packets into guest memory and
 *            cellGcm_rsx_process_fifo reads it, as in the game; the frames
 *            are the same as without it. A capture has no packet
 *            boundaries: a run of consecutive methods becomes one
 *            incrementing packet, a run of one draw-batch method one
 *            non-incrementing packet. Guest pages are applied from the
 *            label hook, at semaphore releases put where the stream has
 *            them. Works with and without --bench.
 *            RSX_REPLAY_AB=1 with --bench: every other pass without the
 *            walker's whole packets (g_gcm_fifo_packets), the two compared
 *            at the end -- one process, so one clock, core and GPU state.
 *   --state  with --fifo: without the draws, clears, queries, pages and
 *            flips, which leaves the walker and the register file: the cost
 *            of reading the commands on its own.
 *
 * Every switch the engine and backend read from the environment works here
 * too (RSX_SKIP_FP, RSX_DRAW_TRACE_FRAME, RSX_NO_SHADOW_CMP, ...), so an
 * experiment that took a 5-minute game run takes a few seconds.
 *
 * The capture's pages go into two sparse arenas, one per RSX location, as the
 * stream reaches them; the engine's guest reads are served from there, and a
 * read touching a page the capture never recorded fails as it did live.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <zlib.h>
#ifdef _WIN32
/* Windows: the arenas are reserved address space committed a page at a time
 * as the capture fills them; the backend is the D3D12 draw-engine one,
 * headless; setenv and the clock come from the CRT and QPC. */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "../../libs/video/rsx_d3d12_engine.h"
#include "../../libs/video/rsx_vulkan_engine.h"
static int setenv(const char* k, const char* v, int overwrite)
{
    if (!overwrite && getenv(k)) return 0;
    return _putenv_s(k, v) ? -1 : 0;
}
static int unsetenv(const char* k) { return _putenv_s(k, "") ? -1 : 0; }
#else
#include <sys/mman.h>
#include "../platform/host_console.h"
#ifdef PS3RECOMP_HOST_CONSOLE
/* A games console: the arenas are reserved and committed a page at a time as
 * on Windows (there is no memory behind a mapping until it is committed), the
 * backend is the Vulkan draw engine on the console's display, and with no
 * command line the arguments are a line of text in the title's folder. */
#include "../platform/win32_compat.h"
#include "../../libs/video/rsx_vulkan_engine.h"
#define REPLAY_COMMITS_PAGES 1
#elif defined(__linux__)
/* Linux: the Vulkan draw engine, in a window of its own. */
#include "../../libs/video/rsx_vulkan_engine.h"
#endif
#endif
#ifdef _WIN32
#define REPLAY_COMMITS_PAGES 1
#endif

#include "ps3emu/ps3types.h"
#include "../ppu/ppu_memory.h"      /* vm_read32, for --fifo */
#include "../memory/vm.h"           /* VM_HLE_INJECT_BASE */
#include "../../libs/video/rsx_capture.h"
#include "../../libs/video/rsx_draw_engine.h"
#include "../../libs/video/rsx_dispatch.h"

int rsx_metal_backend_init(u32 width, u32 height, const char* title);

/* The runtime's flat guest VM. Replay never touches it: the engine reads
 * through the reader below. */
uint8_t* vm_base = NULL;
#define ARENA_BYTES 0x100000000ull
#define NPAGES      (ARENA_BYTES / RSX_CAPTURE_PAGE)

static u8* s_arena[2];
static u8* s_have[2];   /* one bit per page: the capture recorded it */
static u32* s_gen[2];   /* per page: how often the capture rewrote it */

static const u8* replay_reader(void* user, u32 location, u32 offset, u32 len)
{
    (void)user;
    if (location > 1 || !len) return NULL;
    const u64 end = (u64)offset + len;
    if (end > ARENA_BYTES) return NULL;
    for (u64 pg = offset / RSX_CAPTURE_PAGE; pg <= (end - 1) / RSX_CAPTURE_PAGE; pg++)
        if (!(s_have[location][pg >> 3] & (1u << (pg & 7)))) return NULL;
    return s_arena[location] + offset;
}

/* The write-watch over the arenas (rsx_draw_engine_set_guest_watch): the
 * stamp sums the pages' rewrite counts, weighted by position, as vm_watch_arm
 * does with its write generations. */
static u64 replay_watch(void* user, u32 location, u32 offset, u32 len, u32* unwatched)
{
    (void)user;
    *unwatched = 1;
    if (location > 1 || !len) return 0;
    const u64 end = (u64)offset + len;
    if (end > ARENA_BYTES) return 0;
    const u64 p0 = offset / RSX_CAPTURE_PAGE;
    u64 stamp = 0;
    u32 un = 0;
    for (u64 pg = p0; pg <= (end - 1) / RSX_CAPTURE_PAGE; pg++) {
        if (!(s_have[location][pg >> 3] & (1u << (pg & 7)))) un++;
        stamp += (u64)s_gen[location][pg] * (pg - p0 + 1);
    }
    *unwatched = un;
    return stamp;
}

static gzFile s_gz;
/* --bench: the stream after the first pass, decompressed, read from memory. */
static u8* s_mem;
static size_t s_mem_len, s_mem_pos;
static int rd(void* p, unsigned n)
{
    if (s_mem) {
        if (s_mem_len - s_mem_pos < n) return 0;
        memcpy(p, s_mem + s_mem_pos, n);
        s_mem_pos += n;
        return 1;
    }
    return gzread(s_gz, p, n) == (int)n;
}

#ifdef _WIN32
/* RSX_REPLAY_PROF=1: a sampling profiler over the replay thread. Every
 * millisecond the thread is suspended, its stack unwound (16 frames) and
 * resumed; a sample is kept only when the thread ran since the last one
 * (its cycle count moved), so GPU waits do not count. */
#include <dbghelp.h>
#include <timeapi.h>
#define PROF_DEPTH 16
#define PROF_MAX   400000
static HANDLE s_prof_target;
static volatile LONG s_prof_on, s_prof_stop;
static DWORD64 (*s_prof_pc)[PROF_DEPTH];
static unsigned char* s_prof_depth;
static volatile LONG s_prof_n;
static DWORD WINAPI prof_thread(LPVOID unused)
{
    (void)unused;
    timeBeginPeriod(1);
    ULONG64 last = 0;
    while (!s_prof_stop) {
        Sleep(1);
        if (!s_prof_on || s_prof_n >= PROF_MAX) continue;
        ULONG64 cyc = 0; QueryThreadCycleTime(s_prof_target, &cyc);
        if (cyc == last) continue;
        last = cyc;
        if (SuspendThread(s_prof_target) == (DWORD)-1) continue;
        CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(s_prof_target, &c)) {
            /* The unwinder the system uses for exceptions, not dbghelp's
             * StackWalk64: that one allocates, and with the thread suspended
             * holding the heap's lock the sampler waited on it for good. */
            const LONG i = s_prof_n;
            int d = 0;
            while (d < PROF_DEPTH && c.Rip) {
                s_prof_pc[i][d++] = c.Rip;
                DWORD64 image = 0;
                PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(c.Rip, &image, NULL);
                if (!fe) {   /* a leaf: the return address is on top of the stack */
                    if (!c.Rsp) break;
                    c.Rip = *(const DWORD64*)c.Rsp;
                    c.Rsp += 8;
                    continue;
                }
                void* handler_data = NULL;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c.Rip, fe, &c, &handler_data, &frame, NULL);
            }
            if (d) { s_prof_depth[i] = (unsigned char)d; s_prof_n = i + 1; }
        }
        ResumeThread(s_prof_target);
    }
    return 0;
}
typedef struct { char name[96]; unsigned self, incl; } ProfFn;
static int prof_cmp_self(const void* a, const void* b) { return (int)((const ProfFn*)b)->self - (int)((const ProfFn*)a)->self; }
static int prof_cmp_incl(const void* a, const void* b) { return (int)((const ProfFn*)b)->incl - (int)((const ProfFn*)a)->incl; }
static void prof_report(void)
{
    const LONG n = s_prof_n;
    if (!n) return;
    ProfFn* fns = (ProfFn*)calloc(8192, sizeof *fns);
    unsigned nf = 0;
    char symbuf[sizeof(SYMBOL_INFO) + 256];
    for (LONG i = 0; i < n; i++) {
        unsigned seen[PROF_DEPTH]; int ns = 0;
        for (int d = 0; d < s_prof_depth[i]; d++) {
            SYMBOL_INFO* si = (SYMBOL_INFO*)symbuf; memset(si, 0, sizeof *si);
            si->SizeOfStruct = sizeof *si; si->MaxNameLen = 255;
            DWORD64 disp = 0;
            char name[96];
            if (SymFromAddr(GetCurrentProcess(), s_prof_pc[i][d], &disp, si)) snprintf(name, sizeof name, "%s", si->Name);
            else snprintf(name, sizeof name, "?%llx", (unsigned long long)s_prof_pc[i][d] >> 12);
            unsigned k = 0;
            while (k < nf && strcmp(fns[k].name, name)) k++;
            if (k == nf) { if (nf == 8192) continue; snprintf(fns[nf].name, sizeof fns[nf].name, "%s", name); nf++; }
            if (d == 0) fns[k].self++;
            int dup = 0; for (int q = 0; q < ns; q++) if (seen[q] == k) dup = 1;
            if (!dup) { fns[k].incl++; seen[ns++] = k; }
        }
    }
    /* RSX_REPLAY_PROF_CALLERS=<name>: the callers of a function by sample
     * count (the first frame below it that is not itself). */
    const char* who = getenv("RSX_REPLAY_PROF_CALLERS");
    if (who && *who) {
        ProfFn* cl = (ProfFn*)calloc(512, sizeof *cl);
        unsigned nc = 0, tot = 0;
        for (LONG i = 0; i < n; i++) {
            int hit = -1;
            for (int d = 0; d < s_prof_depth[i] && hit < 0; d++) {
                SYMBOL_INFO* si = (SYMBOL_INFO*)symbuf; memset(si, 0, sizeof *si);
                si->SizeOfStruct = sizeof *si; si->MaxNameLen = 255;
                DWORD64 disp = 0;
                if (SymFromAddr(GetCurrentProcess(), s_prof_pc[i][d], &disp, si) && !strcmp(si->Name, who)) hit = d;
            }
            if (hit < 0) continue;
            for (int d = hit + 1; d < s_prof_depth[i]; d++) {
                SYMBOL_INFO* si = (SYMBOL_INFO*)symbuf; memset(si, 0, sizeof *si);
                si->SizeOfStruct = sizeof *si; si->MaxNameLen = 255;
                DWORD64 disp = 0;
                char name[96];
                if (SymFromAddr(GetCurrentProcess(), s_prof_pc[i][d], &disp, si)) snprintf(name, sizeof name, "%s", si->Name);
                else snprintf(name, sizeof name, "?%llx", (unsigned long long)s_prof_pc[i][d] >> 12);
                if (!strcmp(name, who)) continue;
                unsigned k = 0;
                while (k < nc && strcmp(cl[k].name, name)) k++;
                if (k == nc && nc < 512) { snprintf(cl[nc].name, sizeof cl[nc].name, "%s", name); nc++; }
                if (k < nc) cl[k].self++;
                tot++;
                break;
            }
        }
        qsort(cl, nc, sizeof *cl, prof_cmp_self);
        fprintf(stderr, "[prof] callers of %s (%u samples):\n", who, tot);
        for (unsigned k = 0; k < nc && k < 15; k++)
            fprintf(stderr, "[prof]   %5.1f%%  %s\n", tot ? 100.0 * cl[k].self / tot : 0.0, cl[k].name);
        free(cl);
    }
    /* RSX_REPLAY_PROF_LINES=<name>: that function's own samples by source
     * line (an inlined callee's lines are its own file's). */
    const char* lines = getenv("RSX_REPLAY_PROF_LINES");
    if (lines && *lines) {
        ProfFn* ln = (ProfFn*)calloc(4096, sizeof *ln);
        unsigned nl = 0, tot = 0;
        for (LONG i = 0; i < n; i++) {
            SYMBOL_INFO* si = (SYMBOL_INFO*)symbuf; memset(si, 0, sizeof *si);
            si->SizeOfStruct = sizeof *si; si->MaxNameLen = 255;
            DWORD64 disp = 0;
            if (!SymFromAddr(GetCurrentProcess(), s_prof_pc[i][0], &disp, si) || strcmp(si->Name, lines)) continue;
            IMAGEHLP_LINE64 il; memset(&il, 0, sizeof il); il.SizeOfStruct = sizeof il;
            DWORD ld = 0;
            char name[96];
            if (SymGetLineFromAddr64(GetCurrentProcess(), s_prof_pc[i][0], &ld, &il)) {
                const char* f = strrchr(il.FileName, '\\');
                snprintf(name, sizeof name, "%s:%lu", f ? f + 1 : il.FileName, (unsigned long)il.LineNumber);
            } else snprintf(name, sizeof name, "?");
            tot++;
            unsigned k = 0;
            while (k < nl && strcmp(ln[k].name, name)) k++;
            if (k == nl) { if (nl == 4096) continue; snprintf(ln[nl].name, sizeof ln[nl].name, "%s", name); nl++; }
            ln[k].self++;
        }
        qsort(ln, nl, sizeof *ln, prof_cmp_self);
        fprintf(stderr, "[prof] lines of %s (%u samples of %ld):\n", lines, tot, (long)n);
        for (unsigned k = 0; k < nl && k < 60; k++)
            fprintf(stderr, "[prof]   %5.1f%%  %s\n", tot ? 100.0 * ln[k].self / tot : 0.0, ln[k].name);
        free(ln);
    }
    qsort(fns, nf, sizeof *fns, prof_cmp_self);
    fprintf(stderr, "[prof] %ld on-CPU samples; self:\n", (long)n);
    for (unsigned k = 0; k < nf && k < 40; k++)
        fprintf(stderr, "[prof]   %5.1f%%  %s\n", 100.0 * fns[k].self / n, fns[k].name);
    qsort(fns, nf, sizeof *fns, prof_cmp_incl);
    fprintf(stderr, "[prof] inclusive:\n");
    for (unsigned k = 0; k < nf && k < 50; k++)
        fprintf(stderr, "[prof]   %5.1f%%  %s\n", 100.0 * fns[k].incl / n, fns[k].name);
    free(fns);
}
#endif

/* CPU time of this thread in TSC-rate cycles, and the time-stamp counter:
 * the bench's per-pass CPU, and the share of it the page copies took. */
#if defined(_WIN32)
#include <intrin.h>
static u64 thread_cycles(void) { ULONG64 c = 0; QueryThreadCycleTime(GetCurrentThread(), &c); return c; }
static u64 tsc_now(void) { return __rdtsc(); }
#elif defined(__x86_64__)
#include <x86intrin.h>
static u64 thread_cycles(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec; }
static u64 tsc_now(void) { return __rdtsc(); }
#define BENCH_CPU_IS_NS 1
#else
static u64 thread_cycles(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec; }
static u64 tsc_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec; }
#define BENCH_CPU_IS_NS 1
#define BENCH_TSC_IS_NS 1
#endif

static double now_s(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f; LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
#else
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
#endif
}

/* ---- --fifo: the stream as a command buffer ------------------------------
 *
 * The FIFO is one linear buffer from IO offset 0, holding every present once;
 * a pass points get at its start and the drains follow. */
u32  cellGcm_syscall_bringup(u32 local_size);
void cellGcm_syscall_iomap(u32 ea, u32 io, u32 size);
void cellGcm_syscall_set_fifo(u32 put, u32 get);
void cellGcm_rsx_process_fifo(void);
extern void (*g_gcm_label_write_hook)(void);
extern int g_gcm_fifo_packets;

#define FIFO_EA        0x10000000u
#define FIFO_MAX       0x80000000u
#define FIFO_CONTROL   (VM_HLE_INJECT_BASE + 0x2000u)   /* put, get, ref (cellGcmSys.c) */
#define FIFO_PAGE_SEM  0xFD0u                           /* the label the page releases write */
#define FIFO_PAGE_SEQ  0xC0DE0000u

enum { FEV_PAGES, FEV_FLIP, FEV_DISPBUF };
typedef struct { u32 kind, put, a, b; } FifoEvent;  /* pages: a = first, b = count; flip: a = id; dispbuf: a = index */
static FifoEvent* s_fev; static u32 s_fev_n, s_fev_cap;
static const u8** s_fpage; static u32 s_fpage_n, s_fpage_cap;   /* at the record's location byte */
static u32 (*s_fdisp)[6]; static u32 s_fdisp_n;
static u32* s_fwords; static u32 s_fw_n;
static u32 s_fseq;                          /* page groups released so far, this pass */
static u32* s_fgroup; static u32 s_fgroup_n, s_fgroup_cap;   /* event index of each page group */
static int s_fifo_state_only;
static u64 s_fpage_tsc;
static int s_fifo_bench;
static unsigned long long s_fpages_applied;

static int replay_apply_page(const u8* rec)
{
    const u8 loc = rec[0];
    u32 off; memcpy(&off, rec + 1, 4);
    if (loc > 1) return 0;
    const u64 pg = off / RSX_CAPTURE_PAGE;
#ifdef REPLAY_COMMITS_PAGES
    if (!(s_have[loc][pg >> 3] & (1u << (pg & 7))) &&
        !VirtualAlloc(s_arena[loc] + off, RSX_CAPTURE_PAGE, MEM_COMMIT, PAGE_READWRITE)) return 0;
#endif
    memcpy(s_arena[loc] + off, rec + 5, RSX_CAPTURE_PAGE);
    s_have[loc][pg >> 3] |= (u8)(1u << (pg & 7));
    s_gen[loc][pg]++;
    return 1;
}

static void fifo_label_hook(void)
{
    if (s_fseq >= s_fgroup_n ||
        vm_read32(VM_HLE_INJECT_BASE + FIFO_PAGE_SEM) != FIFO_PAGE_SEQ + s_fseq) return;   /* one of the title's */
    const u64 t0 = s_fifo_bench ? tsc_now() : 0;
    const FifoEvent* e = &s_fev[s_fgroup[s_fseq++]];
    for (u32 i = 0; i < e->b; i++) replay_apply_page(s_fpage[e->a + i]);
    s_fpages_applied += e->b;
    if (s_fifo_bench) s_fpage_tsc += tsc_now() - t0;
}

#ifdef _WIN32
/* Guest memory is committed where it is first touched. */
static LONG CALLBACK fifo_vm_fault(EXCEPTION_POINTERS* x)
{
    if (x->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !vm_base) return EXCEPTION_CONTINUE_SEARCH;
    u8* at = (u8*)x->ExceptionRecord->ExceptionInformation[1];
    if (at < vm_base || at >= vm_base + 0x100000000ull) return EXCEPTION_CONTINUE_SEARCH;
    return VirtualAlloc((void*)((uintptr_t)at & ~(uintptr_t)0xFFFF), 0x10000, MEM_COMMIT, PAGE_READWRITE)
               ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
#endif

static void fifo_put_word(u32 w)
{
    w = ((w >> 24) | ((w >> 8) & 0xFF00u) | ((w << 8) & 0xFF0000u) | (w << 24));
    memcpy(vm_base + FIFO_EA + s_fw_n * 4u, &w, 4);
    s_fw_n++;
}
static struct { u32 method, last, count, at, ni; } s_frun;
static void fifo_run_close(void)
{
    if (!s_frun.count) return;
    u32 h = (s_frun.count << 18) | (s_frun.method & 0xFFFCu) | (s_frun.ni ? 0x40000000u : 0u);
    const u32 keep = s_fw_n;
    s_fw_n = s_frun.at; fifo_put_word(h); s_fw_n = keep;
    s_frun.count = 0;
}
static void fifo_method(u32 method, u32 arg)
{
    const u32 m = method & 0x1FFCu;
    const int batch = m == 0x1814u || m == 0x1818u || m == 0x1824u;
    if (s_fifo_state_only && (batch || m == 0x1D94u || m == 0x17C8u || m == 0x1800u || m == 0x1D70u || m == 0x1D74u ||
                              method >= 0xE000u)) { fifo_run_close(); return; }
    int join = 0;
    if (s_frun.count && s_frun.count < 2047u) {
        if (batch) join = method == s_frun.last && (s_frun.ni || s_frun.count == 1u);
        else join = !s_frun.ni && method == s_frun.last + 4u && m != 0x1EFCu;
    }
    if (join) { if (batch) s_frun.ni = 1; }
    else {
        fifo_run_close();
        s_frun.method = method; s_frun.at = s_fw_n++; s_frun.ni = 0;
    }
    s_frun.last = method; s_frun.count++;
    fifo_put_word(arg);
}
static FifoEvent* fifo_event(u32 kind)
{
    if (s_fev_n == s_fev_cap) {
        s_fev_cap = s_fev_cap ? s_fev_cap * 2u : 4096u;
        s_fev = (FifoEvent*)realloc(s_fev, s_fev_cap * sizeof *s_fev);
        if (!s_fev) { fprintf(stderr, "out of memory for --fifo\n"); exit(1); }
    }
    FifoEvent* e = &s_fev[s_fev_n++];
    e->kind = kind; e->put = 0; e->a = e->b = 0;
    return e;
}
/* The records at s_mem_pos as a command buffer and a list of events. 0 when
 * the stream does not fit. */
static int fifo_build(void)
{
    size_t p = s_mem_pos;
    int in_pages = 0;
    for (;;) {
        if (p >= s_mem_len) break;
        if ((u64)s_fw_n * 4u + 0x100000u > FIFO_MAX) return 0;
        const u8 kind = s_mem[p++];
        if (kind == RSX_CAP_END) break;
        if (kind == RSX_CAP_METHOD) {
            u32 w[2]; memcpy(w, s_mem + p, 8); p += 8;
            in_pages = 0;
            fifo_method(w[0], w[1]);
        } else if (kind == RSX_CAP_PAGE) {
            if (!s_fifo_state_only) {
                if (!in_pages) {
                    fifo_run_close();
                    fifo_put_word((1u << 18) | 0x64u); fifo_put_word(FIFO_PAGE_SEM);
                    fifo_put_word((1u << 18) | 0x6Cu); fifo_put_word(FIFO_PAGE_SEQ + s_fgroup_n);
                    if (s_fgroup_n == s_fgroup_cap) {
                        s_fgroup_cap = s_fgroup_cap ? s_fgroup_cap * 2u : 4096u;
                        s_fgroup = (u32*)realloc(s_fgroup, s_fgroup_cap * sizeof *s_fgroup);
                    }
                    s_fgroup[s_fgroup_n++] = s_fev_n;
                    fifo_event(FEV_PAGES)->a = s_fpage_n;
                    in_pages = 1;
                }
                if (s_fpage_n == s_fpage_cap) {
                    s_fpage_cap = s_fpage_cap ? s_fpage_cap * 2u : 65536u;
                    s_fpage = (const u8**)realloc((void*)s_fpage, s_fpage_cap * sizeof *s_fpage);
                }
                s_fpage[s_fpage_n++] = s_mem + p;
                s_fev[s_fev_n - 1].b++;
            }
            p += 5 + RSX_CAPTURE_PAGE;
        } else if (kind == RSX_CAP_FLIP) {
            fifo_run_close(); in_pages = 0;
            u32 b; memcpy(&b, s_mem + p, 4); p += 4;
            FifoEvent* e = fifo_event(FEV_FLIP);
            e->put = s_fw_n * 4u; e->a = b;
        } else if (kind == RSX_CAP_DISPBUF) {
            fifo_run_close(); in_pages = 0;
            FifoEvent* e = fifo_event(FEV_DISPBUF);
            e->put = s_fw_n * 4u; e->a = s_fdisp_n;
            s_fdisp = realloc(s_fdisp, (s_fdisp_n + 1) * sizeof *s_fdisp);
            memcpy(s_fdisp[s_fdisp_n++], s_mem + p, 24); p += 24;
        } else break;
    }
    fifo_run_close();
    return 1;
}
static int fifo_init(void)
{
#ifdef _WIN32
    vm_base = (u8*)VirtualAlloc(NULL, 0x100000000ull, MEM_RESERVE, PAGE_READWRITE);
    if (!vm_base || !AddVectoredExceptionHandler(1, fifo_vm_fault)) return 0;
#else
    vm_base = (u8*)mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (vm_base == MAP_FAILED) return 0;
#endif
    cellGcm_syscall_bringup(0);
    cellGcm_syscall_iomap(FIFO_EA, 0, FIFO_MAX);
    g_gcm_label_write_hook = fifo_label_hook;
    return 1;
}
static void fifo_drain(u32 put)
{
    vm_write32(FIFO_CONTROL, put);
    for (int i = 0; i < 64 && vm_read32(FIFO_CONTROL + 4) != put; i++) cellGcm_rsx_process_fifo();
    if (vm_read32(FIFO_CONTROL + 4) != put) {
        fprintf(stderr, "[replay] the walker stopped at 0x%08X, put 0x%08X\n", vm_read32(FIFO_CONTROL + 4), put);
        exit(1);
    }
}

#ifdef PS3RECOMP_HOST_CONSOLE
/* <data folder>rsx_replay.args: what a command line would have said, words
 * apart by blanks, paths written out in full (there is no folder to be in). */
static int console_args(char*** argv_out)
{
    static char text[4096];
    static char* words[64];
    char path[512];
    snprintf(path, sizeof path, "%srsx_replay.args", ps3_console_data_dir());
    words[0] = (char*)"rsx_replay";
    int n = 1;
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "no %s: nothing to replay\n", path);
    } else {
        const size_t got = fread(text, 1, sizeof text - 1, f);
        fclose(f);
        text[got] = 0;
        for (char* w = strtok(text, " \t\r\n"); w && n < 63; w = strtok(NULL, " \t\r\n")) words[n++] = w;
    }
    words[n] = NULL;
    *argv_out = words;
    return n;
}
#endif

int main(int argc, char** argv)
{
    const char* cap = NULL; int fifo = 0; const char* out = NULL; const char* surf = NULL;
    long every = 1, last = 0, from = 0, bench = 0, hold = -1, hold_n = 0;
#ifdef PS3RECOMP_HOST_CONSOLE
    ps3_console_init("rsx_replay");
    argc = console_args(&argv);
#endif
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--every") && i + 1 < argc) every = atol(argv[++i]);
        else if (!strcmp(argv[i], "--last") && i + 1 < argc) last = atol(argv[++i]);
        else if (!strcmp(argv[i], "--from") && i + 1 < argc) from = atol(argv[++i]);
        else if (!strcmp(argv[i], "--surf") && i + 1 < argc) surf = argv[++i];
        else if (!strcmp(argv[i], "--bench") && i + 1 < argc) bench = atol(argv[++i]);
        else if (!strcmp(argv[i], "--hold") && i + 2 < argc) { hold = atol(argv[++i]); hold_n = atol(argv[++i]); }
        else if (!strcmp(argv[i], "--fifo")) fifo = 1;
        else if (!strcmp(argv[i], "--state")) s_fifo_state_only = 1;
        else if (argv[i][0] != '-' && !cap) cap = argv[i];
        else { fprintf(stderr, "unknown argument %s\n", argv[i]); return 2; }
    }
    if (!cap) {
        fprintf(stderr, "usage: rsx_replay <capture> [--out <prefix>] [--every n] [--last n] [--from n] [--surf dir] [--hold present n] [--bench n] [--fifo [--state]]\n");
        return 2;
    }
    if (every <= 0) every = 1;
    s_fifo_state_only = s_fifo_state_only && fifo;
    s_fifo_bench = bench > 0;

    /* First pass: how many presents, so --last can be honoured. */
    long total = 0;
    s_gz = gzopen(cap, "rb");
    if (!s_gz) { fprintf(stderr, "cannot open %s\n", cap); return 1; }
    char magic[8]; u32 hdr[4];
    if (!rd(magic, 8) || memcmp(magic, RSX_CAPTURE_MAGIC, 8) || !rd(hdr, sizeof hdr)) {
        fprintf(stderr, "%s is not an RSX capture\n", cap); return 1;
    }
    const u32 nregs = hdr[0], nvp = hdr[1], nconst = hdr[2], ndb = hdr[3];
    gzseek(s_gz, (z_off_t)(4u * (nregs + nvp + nconst + ndb * 6u)), SEEK_CUR);
    for (;;) {
        u8 kind; if (!rd(&kind, 1)) break;
        if (kind == RSX_CAP_END) break;
        if (kind == RSX_CAP_METHOD) gzseek(s_gz, 8, SEEK_CUR);
        else if (kind == RSX_CAP_PAGE) gzseek(s_gz, 5 + RSX_CAPTURE_PAGE, SEEK_CUR);
        else if (kind == RSX_CAP_FLIP) { gzseek(s_gz, 4, SEEK_CUR); total++; }
        else if (kind == RSX_CAP_DISPBUF) gzseek(s_gz, 24, SEEK_CUR);
        else { fprintf(stderr, "corrupt capture (record kind %u)\n", kind); return 1; }
    }
    gzclose(s_gz);
    if (last > 0 && last < total && total - last > from) from = total - last;

    /* The backend dumps every `every`-th present it is handed; presents
     * before `from` are skipped by turning the dump off until then. */
    setenv("PS3RECOMP_METAL_HEADLESS", "1", 1);
#ifdef PS3RECOMP_HOST_CONSOLE
    /* RSX_REPLAY_SHOW=1: on the console's display as well, through the
     * engine's swap chain (a console has no desktop to keep a window off). */
    { const char* show = getenv("RSX_REPLAY_SHOW");
      setenv("PS3RECOMP_D3D12_HEADLESS", (show && *show && *show != '0') ? "0" : "1", 1); }
#else
    setenv("PS3RECOMP_D3D12_HEADLESS", "1", 1);
#endif
    /* The regression's references predate RSX_ANISO: compare without it
     * unless asked. */
    setenv("RSX_ANISO", "1", 0);
    if (surf) {   /* the engine counts presents from 0, as the loop below does */
        char v[32];
        setenv("RSX_SURF_DUMP_DIR", surf, 1);
        snprintf(v, sizeof v, "%ld", from);  setenv("RSX_SURF_DUMP_FROM", v, 1);
        snprintf(v, sizeof v, "%ld", every); setenv("RSX_SURF_DUMP_EVERY", v, 1);
        setenv("RSX_SURF_DUMP_COUNT", "100000", 1);
    }
    if (!getenv("PS3RECOMP_MSL_CACHE")) setenv("PS3RECOMP_MSL_CACHE", "cache/msl", 1);
    if (!getenv("PS3RECOMP_RSX_ENGINE")) setenv("PS3RECOMP_RSX_ENGINE", "dispatch", 1);
    /* Frames are compared byte for byte, so every draw waits for its pipeline. */
    if (!getenv("RSX_ASYNC_SHADERS")) setenv("RSX_ASYNC_SHADERS", "0", 1);

    for (int l = 0; l < 2; l++) {
#ifdef REPLAY_COMMITS_PAGES
        s_arena[l] = (u8*)VirtualAlloc(NULL, ARENA_BYTES, MEM_RESERVE, PAGE_READWRITE);
        s_have[l] = (u8*)calloc(NPAGES / 8, 1);
        s_gen[l] = (u32*)calloc(NPAGES, sizeof(u32));
        if (!s_arena[l] || !s_have[l] || !s_gen[l]) { fprintf(stderr, "arena allocation failed\n"); return 1; }
#else
        s_arena[l] = (u8*)mmap(NULL, ARENA_BYTES, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANON, -1, 0);
        s_have[l] = (u8*)calloc(NPAGES / 8, 1);
        s_gen[l] = (u32*)calloc(NPAGES, sizeof(u32));
        if (s_arena[l] == MAP_FAILED || !s_have[l] || !s_gen[l]) { fprintf(stderr, "arena allocation failed\n"); return 1; }
#endif
    }

#ifdef _WIN32
    /* RSX_BACKEND=vulkan replays through the Vulkan backend instead. */
    const int use_vulkan = rsx_vulkan_engine_wanted();
    if (use_vulkan ? rsx_vulkan_engine_init(1280, 720, "rsx_replay") != 0
                   : rsx_d3d12_engine_init(1280, 720, "rsx_replay") != 0) {
        fprintf(stderr, "%s engine backend init failed\n", use_vulkan ? "Vulkan" : "D3D12"); return 1;
    }
#elif defined(PS3RECOMP_HOST_CONSOLE) || defined(__linux__)
    if (rsx_vulkan_engine_init(1280, 720, "rsx_replay") != 0) {
        fprintf(stderr, "Vulkan engine backend init failed\n"); return 1;
    }
#else
    if (rsx_metal_backend_init(1280, 720, "rsx_replay") != 0) {
        fprintf(stderr, "Metal backend init failed\n"); return 1;
    }
#endif
    rsx_draw_engine_set_guest_memory(replay_reader, NULL);
    { const char* w = getenv("RSX_REPLAY_WATCH");
      if (w ? w[0] != '0' : bench > 0) rsx_draw_engine_set_guest_watch(replay_watch); }

    s_gz = gzopen(cap, "rb");
    gzbuffer(s_gz, 1u << 20);
    if (bench > 0 || fifo || hold_n > 0) {
        size_t cap_bytes = 64u << 20;
        s_mem = (u8*)malloc(cap_bytes);
        for (int n; s_mem && (n = gzread(s_gz, s_mem + s_mem_len, (unsigned)(cap_bytes - s_mem_len))) > 0;) {
            s_mem_len += (size_t)n;
            if (s_mem_len == cap_bytes) { cap_bytes *= 2; s_mem = (u8*)realloc(s_mem, cap_bytes); }
        }
        gzclose(s_gz);
        if (!s_mem) { fprintf(stderr, "out of memory for --bench\n"); return 1; }
        if (bench > 0) fprintf(stderr, "[bench] %s: %.1f MB decompressed, %ld passes\n", cap, s_mem_len / 1048576.0, bench);
    }
    const double tsc_t0 = now_s(); const u64 tsc_c0 = tsc_now();
#ifdef _WIN32
    const int prof = bench > 1 && getenv("RSX_REPLAY_PROF") != NULL;
    if (prof) {
        SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME | SYMOPT_LOAD_LINES);
        SymInitialize(GetCurrentProcess(), NULL, TRUE);
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &s_prof_target,
                        THREAD_ALL_ACCESS, FALSE, 0);
        s_prof_pc = (DWORD64(*)[PROF_DEPTH])calloc(PROF_MAX, sizeof *s_prof_pc);
        s_prof_depth = (unsigned char*)calloc(PROF_MAX, 1);
        CreateThread(NULL, 0, prof_thread, NULL, 0, NULL);
    }
#endif
    const int ab = fifo && bench > 2 && getenv("RSX_REPLAY_AB") != NULL;
    double* ab_ms[2] = { NULL, NULL }; long ab_n[2] = { 0, 0 };
    if (ab) for (int k = 0; k < 2; k++) ab_ms[k] = (double*)calloc((size_t)bench, sizeof(double));
    for (long pass = 0; pass < (bench > 0 ? bench : 1); pass++) {
    if (ab) g_gcm_fifo_packets = (int)(pass & 1);
    if (s_mem) s_mem_pos = 0;
#ifdef _WIN32
    if (prof) s_prof_on = pass > 0;
#endif
    rd(magic, 8); rd(hdr, sizeof hdr);
    u32* regs = (u32*)malloc(nregs * 4u);
    u32* vp = (u32*)malloc(nvp * 4u);
    u32* cst = (u32*)malloc(nconst * 4u);
    if (!rd(regs, nregs * 4u) || !rd(vp, nvp * 4u) || !rd(cst, nconst * 4u)) {
        fprintf(stderr, "truncated header\n"); return 1;
    }
    rsx_draw_engine_seed_state(regs, nregs, vp, nvp, cst, nconst);
    for (u32 i = 0; i < ndb; i++) {
        u32 d[6]; if (!rd(d, sizeof d)) return 1;
        if (d[0]) rsx_draw_engine_set_display_buffer(i, d[1], d[2], d[3], d[4], d[5]);
    }

    if (pass == 0)
        fprintf(stderr, "[replay] %s: %ld presents; writing %s from present %ld every %ld\n",
                cap, total, out ? out : "(nothing)", from, every);
    free(regs); free(vp); free(cst);
    if (fifo && pass == 0) {
        setenv("GCM_SUBCH1_2D", "1", 0);   /* as the game these captures are of */
        if (!fifo_init() || !fifo_build()) { fprintf(stderr, "--fifo: no guest memory, or the stream does not fit\n"); return 1; }
        fprintf(stderr, "[replay] command buffer %.1f MB, %u page groups\n", s_fw_n * 4.0 / 1048576.0, s_fgroup_n);
    }
    const double t0 = now_s();
    const u64 cyc0 = thread_cycles();
    u64 page_tsc = 0;
    long presents = 0; unsigned long long methods = 0, pages = 0;
    size_t frame_start = s_mem_pos; long hold_done = 0;   /* --hold: where the frame being read began */
    if (fifo) {
        cellGcm_syscall_set_fifo(0, 0);
        s_fseq = 0; s_fpage_tsc = 0; s_fpages_applied = 0;
        for (u32 i = 0; i < s_fev_n; i++) {
            const FifoEvent* e = &s_fev[i];
            if (e->kind == FEV_PAGES) continue;
            fifo_drain(e->put);
            if (e->kind == FEV_DISPBUF) {
                const u32* d = s_fdisp[e->a];
                rsx_draw_engine_set_display_buffer(d[0], d[1], d[2], d[3], d[4], d[5]);
                continue;
            }
            const int want = out && pass == 0 && presents >= from && ((presents - from) % every) == 0;
            if (want) {
                char path[1024];
                snprintf(path, sizeof path, "%s.%06ld.ppm", out, presents);
                setenv("RSX_REPLAY_DUMP_PATH", path, 1);
            } else if (out) {
                unsetenv("RSX_REPLAY_DUMP_PATH");
            }
            if (!s_fifo_state_only) rsx_draw_engine_fifo_flip(e->a);
            presents++;
        }
        fifo_drain(s_fw_n * 4u);
        page_tsc = s_fpage_tsc; pages = s_fpages_applied; methods = s_fw_n;
    } else for (;;) {
        u8 kind; if (!rd(&kind, 1)) break;
        if (kind == RSX_CAP_END) break;
        if (kind == RSX_CAP_METHOD) {
            u32 w[2]; if (!rd(w, 8)) break;
            rsx_draw_engine_method(w[0], w[1]);
            methods++;
        } else if (kind == RSX_CAP_PAGE) {
            const u64 pt0 = bench > 0 ? tsc_now() : 0;
            u8 loc; u32 off;
            if (!rd(&loc, 1) || !rd(&off, 4) || loc > 1) break;
            const u64 pg = off / RSX_CAPTURE_PAGE;
#ifdef REPLAY_COMMITS_PAGES
            if (!(s_have[loc][pg >> 3] & (1u << (pg & 7))) &&
                !VirtualAlloc(s_arena[loc] + off, RSX_CAPTURE_PAGE, MEM_COMMIT, PAGE_READWRITE)) break;
#endif
            if (!rd(s_arena[loc] + off, RSX_CAPTURE_PAGE)) break;
            s_have[loc][pg >> 3] |= (u8)(1u << (pg & 7));
            s_gen[loc][pg]++;
            pages++;
            if (bench > 0) page_tsc += tsc_now() - pt0;
        } else if (kind == RSX_CAP_FLIP) {
            u32 b; if (!rd(&b, 4)) break;
            /* Arm the dumps for this present only when it is one we want. */
            const int held = hold_n > 0 && presents == hold && hold_done > 0;   /* a repeat of the held frame */
            const int want = out && pass == 0 && (held || (presents >= from && ((presents - from) % every) == 0));
            if (want) {
                char path[1024];
                if (held) snprintf(path, sizeof path, "%s.%06ld.h%03ld.ppm", out, presents, hold_done);
                else snprintf(path, sizeof path, "%s.%06ld.ppm", out, presents);
                setenv("RSX_REPLAY_DUMP_PATH", path, 1);
            } else {
                unsetenv("RSX_REPLAY_DUMP_PATH");
            }
            rsx_draw_engine_fifo_flip(b);
            if (s_mem && !fifo && hold_n > 0 && presents == hold && hold_done < hold_n) {
                hold_done++;
                s_mem_pos = frame_start;
            } else {
                presents++;
                frame_start = s_mem_pos;
            }
        } else if (kind == RSX_CAP_DISPBUF) {
            u32 d[6]; if (!rd(d, sizeof d)) break;
            rsx_draw_engine_set_display_buffer(d[0], d[1], d[2], d[3], d[4], d[5]);
        } else {
            fprintf(stderr, "corrupt capture (record kind %u)\n", kind); break;
        }
    }
    const double dt = now_s() - t0;
    if (bench > 0) {
        /* The TSC's rate from this run's own clock, for the cycle counts. */
        const double tsc_hz = (double)(tsc_now() - tsc_c0) / (now_s() - tsc_t0);
#ifdef BENCH_CPU_IS_NS
        const double cpu_ms = (double)(thread_cycles() - cyc0) * 1e-6;
#else
        const double cpu_ms = (double)(thread_cycles() - cyc0) * 1e3 / tsc_hz;
#endif
#ifdef BENCH_TSC_IS_NS
        const double page_ms = (double)page_tsc * 1e-6;
#else
        const double page_ms = (double)page_tsc * 1e3 / tsc_hz;
#endif
        const double np = presents ? (double)presents : 1.0;
        fprintf(stderr, "[bench] pass %ld: %ld presents, %llu methods: wall %.3f ms/present, CPU %.3f ms/present "
                "(page copies %.3f, engine %.3f)\n",
                pass, presents, methods, dt * 1e3 / np, cpu_ms / np, page_ms / np, (cpu_ms - page_ms) / np);
        if (ab && pass > 1) ab_ms[pass & 1][ab_n[pass & 1]++] = (cpu_ms - page_ms) / np;
    } else {
        fprintf(stderr, "[replay] %ld presents, %llu methods, %llu pages in %.1f s (%.1f presents/s)\n",
                presents, methods, pages, dt, dt > 0 ? presents / dt : 0.0);
    }
    }   /* passes */
    if (ab) {
        double diff = 0.0, sum[2] = { 0.0, 0.0 }; long pairs = ab_n[0] < ab_n[1] ? ab_n[0] : ab_n[1], better = 0;
        double lo[2] = { 1e9, 1e9 };
        for (int k = 0; k < 2; k++)
            for (long i = 0; i < ab_n[k]; i++) { sum[k] += ab_ms[k][i]; if (ab_ms[k][i] < lo[k]) lo[k] = ab_ms[k][i]; }
        for (long i = 0; i < pairs; i++) { diff += ab_ms[0][i] - ab_ms[1][i]; better += ab_ms[1][i] < ab_ms[0][i]; }
        if (pairs)
            fprintf(stderr, "[bench] packets off %.3f (min %.3f), on %.3f (min %.3f) ms/present; saved %.3f on average, "
                    "better in %ld of %ld pairs\n", sum[0] / ab_n[0], lo[0], sum[1] / ab_n[1], lo[1], diff / pairs, better, pairs);
        free(ab_ms[0]); free(ab_ms[1]);
    }
#ifdef _WIN32
    if (prof) { s_prof_on = 0; s_prof_stop = 1; Sleep(20); prof_report(); }
#endif
    if (!s_mem) gzclose(s_gz);
    free(s_mem);
#ifdef _WIN32
    if (use_vulkan) rsx_vulkan_engine_shutdown(); else rsx_d3d12_engine_shutdown();
#endif
#ifdef PS3RECOMP_HOST_CONSOLE
    rsx_vulkan_engine_shutdown();
    ps3_console_exit(0);
#elif defined(__linux__)
    rsx_vulkan_engine_shutdown();
#endif
    return 0;
}

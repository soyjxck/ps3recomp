/*
 * ps3recomp - the PlayStation 4's memory code on a stand-in for its kernel.
 *
 * Nobody can run a console in a test, so the kernel calls ps4_host.c makes
 * are played here by Linux ones with the console's rules:
 *
 *   - direct memory is a file in memory, filled with 0xCC before it is handed
 *     out and again when it is released (the console clears nothing, as far
 *     as this code is allowed to assume);
 *   - a reservation is an inaccessible mapping; the kernel takes an address
 *     as a hint and answers with another when the range is taken; alignments
 *     above 2 MiB are refused (the real limit is not documented: this makes
 *     ps4_host.c's fallback run);
 *   - mapping direct memory needs a fixed address inside a reservation, and
 *     the same direct memory may not be mapped twice at once.
 *
 * The test drives the code the way a title does: through console_vm.c's
 * VirtualAlloc family, with a vectored handler that commits a guest arena's
 * pages on first touch, from several threads at once.
 *
 * Built and run by tools/ps4/test_vm.sh (Linux x86-64). What it cannot say
 * is whether the real kernel behaves as the stand-in does.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../../win32_compat.h"
#include "../../host_console.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* ---- the stand-in kernel ------------------------------------------------------ */

#define DMEM_BYTES   ((size_t)1 << 30)
#define DMEM_PAGE    ((size_t)0x4000)
#define MOCK_MAPS    4096

static int      s_dmem_fd = -1;
static int64_t  s_dmem_next;                 /* a bump allocator: releases are not reused */
static pthread_mutex_t s_mock_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uintptr_t at; size_t len; int64_t start; } s_maps[MOCK_MAPS];
static unsigned s_double_maps, s_unfixed_maps, s_outside_maps, s_reserves, s_trims;
static struct { uintptr_t at; size_t len; } s_reserved[MOCK_MAPS];

static void dmem_init(void)
{
    s_dmem_fd = memfd_create("dmem", 0);
    if (s_dmem_fd < 0 || ftruncate(s_dmem_fd, (off_t)DMEM_BYTES) != 0) { perror("memfd"); exit(2); }
}

static void dmem_dirty(int64_t start, size_t len)
{
    void* p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, s_dmem_fd, start);
    if (p == MAP_FAILED) { perror("dirty"); exit(2); }
    memset(p, 0xCC, len);
    munmap(p, len);
}

static int reserved_covers(uintptr_t at, size_t len)
{
    for (int i = 0; i < MOCK_MAPS; i++)
        if (s_reserved[i].len && at >= s_reserved[i].at && at + len <= s_reserved[i].at + s_reserved[i].len) return 1;
    return 0;
}

int32_t sceKernelReserveVirtualRange(void** addr, size_t len, int32_t flags, size_t alignment)
{
    (void)flags;
    if (alignment == 0) alignment = DMEM_PAGE;
    if (alignment > ((size_t)2 << 20) || (alignment & (alignment - 1)) || (len & (DMEM_PAGE - 1))) return -1;
    /* the hint, or wherever is free above it */
    uint8_t* raw = mmap(*addr, len + alignment, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (raw == MAP_FAILED) return -1;
    const uintptr_t a = ((uintptr_t)raw + alignment - 1) & ~(uintptr_t)(alignment - 1);
    if (a > (uintptr_t)raw) munmap(raw, a - (uintptr_t)raw);
    munmap((void*)(a + len), (uintptr_t)raw + len + alignment - (a + len));
    pthread_mutex_lock(&s_mock_lock);
    for (int i = 0; i < MOCK_MAPS; i++)
        if (!s_reserved[i].len) { s_reserved[i].at = a; s_reserved[i].len = len; break; }
    s_reserves++;
    pthread_mutex_unlock(&s_mock_lock);
    *addr = (void*)a;
    return 0;
}

size_t sceKernelGetDirectMemorySize(void) { return DMEM_BYTES; }
int32_t sceKernelAvailableFlexibleMemorySize(size_t* size) { *size = (size_t)300 << 20; return 0; }

int32_t sceKernelAllocateDirectMemory(int64_t lo, int64_t hi, size_t len, size_t alignment, int32_t type, int64_t* out)
{
    (void)lo; (void)type;
    if (alignment == 0) alignment = DMEM_PAGE;
    pthread_mutex_lock(&s_mock_lock);
    const int64_t at = (s_dmem_next + (int64_t)alignment - 1) & ~((int64_t)alignment - 1);
    const int ok = at + (int64_t)len <= hi && at + (int64_t)len <= (int64_t)DMEM_BYTES;
    if (ok) s_dmem_next = at + (int64_t)len;
    pthread_mutex_unlock(&s_mock_lock);
    if (!ok) return -1;
    dmem_dirty(at, len);
    *out = at;
    return 0;
}

int32_t sceKernelMapDirectMemory(void** addr, size_t len, int32_t prot, int32_t flags, int64_t start, size_t alignment)
{
    (void)alignment;
    const uintptr_t at = (uintptr_t)*addr;
    pthread_mutex_lock(&s_mock_lock);
    if (!(flags & 0x10)) s_unfixed_maps++;
    if (!reserved_covers(at, len)) s_outside_maps++;
    int slot = -1;
    for (int i = 0; i < MOCK_MAPS; i++) {
        if (!s_maps[i].len) { if (slot < 0) slot = i; continue; }
        if (start < s_maps[i].start + (int64_t)s_maps[i].len && s_maps[i].start < start + (int64_t)len) s_double_maps++;
    }
    if (slot >= 0) { s_maps[slot].at = at; s_maps[slot].len = len; s_maps[slot].start = start; }
    pthread_mutex_unlock(&s_mock_lock);
    if (slot < 0) return -1;
    void* p = mmap((void*)at, len, prot & 7, MAP_SHARED | MAP_FIXED, s_dmem_fd, start);
    return p == MAP_FAILED ? -1 : 0;
}

static void maps_forget(uintptr_t at, size_t len)
{
    for (int i = 0; i < MOCK_MAPS; i++)
        if (s_maps[i].len && s_maps[i].at >= at && s_maps[i].at + s_maps[i].len <= at + len) s_maps[i].len = 0;
}

int32_t sceKernelMunmap(void* addr, size_t len)
{
    pthread_mutex_lock(&s_mock_lock);
    maps_forget((uintptr_t)addr, len);
    for (int i = 0; i < MOCK_MAPS; i++) {
        if (!s_reserved[i].len) continue;
        const uintptr_t a = s_reserved[i].at, e = a + s_reserved[i].len, ua = (uintptr_t)addr, ue = ua + len;
        if (ua <= a && ue >= e) s_reserved[i].len = 0;                        /* all of it */
        else if (ua <= a && ue > a) { s_reserved[i].at = ue; s_reserved[i].len = e - ue; s_trims++; }   /* its head */
        else if (ua < e && ue >= e) { s_reserved[i].len = ua - a; s_trims++; }                          /* its tail */
    }
    pthread_mutex_unlock(&s_mock_lock);
    return munmap(addr, len) == 0 ? 0 : -1;
}

int32_t sceKernelReleaseDirectMemory(int64_t start, size_t len)
{
    /* what was mapped of it is gone, and whoever gets it next finds it dirty */
    pthread_mutex_lock(&s_mock_lock);
    for (int i = 0; i < MOCK_MAPS; i++)
        if (s_maps[i].len && s_maps[i].start >= start && s_maps[i].start + (int64_t)s_maps[i].len <= start + (int64_t)len) {
            mmap((void*)s_maps[i].at, s_maps[i].len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
            s_maps[i].len = 0;
        }
    pthread_mutex_unlock(&s_mock_lock);
    dmem_dirty(start, len);
    return 0;
}

int32_t sceKernelMprotect(const void* addr, size_t len, int32_t prot)
{
    return mprotect((void*)addr, len, prot & 7) == 0 ? 0 : -1;
}

int32_t sceKernelQueryMemoryProtection(void* addr, void** start, void** end, uint32_t* prot)
{
    (void)addr; (void)start; (void)end; (void)prot;
    return -1;   /* the test asks only about its own reservations */
}

int32_t sceKernelDebugOutText(int32_t channel, const char* format, ...) { (void)channel; (void)format; return 0; }
int32_t sceKernelUsleep(uint32_t us) { usleep(us); return 0; }

/* ---- the stand-in kit --------------------------------------------------------- */

uint64_t ps4_new_thread_cores = 0x7F;
static size_t s_lazy_from;
void ps4_kit_set_lazy_thread_stacks(size_t from, size_t initial) { (void)initial; s_lazy_from = from; }
void ps4_kit_set_mmap_reserve_prot_none(int on) { (void)on; }
void ps4_diag_set_signal_stack_size(size_t bytes) { (void)bytes; }
void ps4_kit_start_starvation_guard(int a, int b, int c, int d) { (void)a; (void)b; (void)c; (void)d; }
void ps4_kit_name_thread(const char* name) { (void)name; }
void ps4_boot_trace(const char* stage) { (void)stage; }
void ps4_kit_exit(int status) { exit(status); }

/* ---- the test ----------------------------------------------------------------- */

static int s_failures;
#define CHECK(cond, ...) do { if (!(cond)) { s_failures++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
                                             fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

#define ARENA_BYTES ((size_t)1 << 32)
static uint8_t* s_arena;
static volatile LONG s_commits;

/* A title's handler (the port's vm_commit_veh): the 64 KiB block around a
 * first touch is committed and the access runs again. */
static LONG WINAPI commit_on_fault(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t fault = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    if (!s_arena || fault < (uintptr_t)s_arena || fault >= (uintptr_t)s_arena + ARENA_BYTES) return EXCEPTION_CONTINUE_SEARCH;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery((void*)fault, &mi, sizeof mi)) return EXCEPTION_CONTINUE_SEARCH;
    if (mi.State == MEM_RESERVE) {
        void* block = (void*)(fault & ~(uintptr_t)0xFFFF);
        if (!VirtualAlloc(block, 0x10000, MEM_COMMIT, PAGE_READWRITE)) return EXCEPTION_CONTINUE_SEARCH;
        InterlockedIncrement(&s_commits);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (mi.State == MEM_COMMIT && (mi.Protect & PAGE_READWRITE)) return EXCEPTION_CONTINUE_EXECUTION;   /* another thread was first */
    return EXCEPTION_CONTINUE_SEARCH;
}

/* Each thread walks the same blocks in its own order, checks that what it
 * finds is zero or another thread's mark, and leaves its mark in a byte of
 * its own. A block seen open and not yet cleared would show 0xCC. */
#define TOUCH_BLOCKS 3001   /* a prime: each thread's stride below then visits every block */
#define THREADS      8
static uint32_t s_block_at[TOUCH_BLOCKS];
static volatile LONG s_dirty_seen;

static void* toucher(void* arg)
{
    const int id = (int)(intptr_t)arg;
    for (int k = 0; k < TOUCH_BLOCKS; k++) {
        const int i = (k * (2 * id + 1) + id * 131) % TOUCH_BLOCKS;
        volatile uint8_t* p = s_arena + s_block_at[i];
        for (int off = 0; off < 0x10000; off += 0x1000)
            if (p[off + 100] == 0xCC) InterlockedIncrement(&s_dirty_seen);
        p[id] = (uint8_t)(0x10 + id);
    }
    return NULL;
}

int main(void)
{
    dmem_init();
    ps3_console_init("ps4-vm-test");
    CHECK(s_lazy_from == ((size_t)8 << 20), "lazy stacks were asked from %zu bytes", s_lazy_from);
    CHECK(ps3_console_page_size() == 0x4000 && ps3_console_commit_unit() == 0x10000, "page and unit sizes");
    CHECK(ps3_console_thread_stack((size_t)256 << 20) == ((size_t)256 << 20), "a guest thread's stack size is left alone");
    CHECK(ps3_console_cpu_count() == 7, "cpu count %d", ps3_console_cpu_count());
    CHECK(ps3_console_stack_alloc((size_t)256 << 20) == NULL, "a stack was placed here: stacks are the kit's to place");

    /* 1. A guest address space: reserved, 4 GiB aligned (the stand-in kernel
     *    refuses the alignment, so this is the reserve-more-and-trim path). */
    s_arena = (uint8_t*)VirtualAlloc(NULL, ARENA_BYTES, MEM_RESERVE, PAGE_READWRITE);
    CHECK(s_arena != NULL, "the arena was not reserved");
    if (!s_arena) return 1;
    CHECK(((uintptr_t)s_arena & (ARENA_BYTES - 1)) == 0, "the arena at %p is not 4 GiB aligned", (void*)s_arena);
    CHECK((uintptr_t)s_arena >= 0x400000000ull, "the arena at %p is among the system's low ranges", (void*)s_arena);
    CHECK(s_trims >= 1, "the alignment fallback did not run");
    MEMORY_BASIC_INFORMATION mi;
    CHECK(VirtualQuery(s_arena + 0x12345000, &mi, sizeof mi) && mi.State == MEM_RESERVE, "a fresh page is not MEM_RESERVE");

    /* 2. First touch from eight threads at once. */
    AddVectoredExceptionHandler(1, commit_on_fault);
    uint32_t seed = 12345;
    for (int i = 0; i < TOUCH_BLOCKS; i++) {
        seed = seed * 1664525u + 1013904223u;
        /* clustered, as a title's heap is, with strays: several units of one granule, and far ones */
        s_block_at[i] = (i % 25 == 0) ? (seed & 0xFFFF0000u) : ((uint32_t)(i / 40) << 21) + ((seed >> 8) & 0x1F0000u);
        if (s_block_at[i] > 0xFFFF0000u - 0x10000u) s_block_at[i] = 0x10000u;
    }
    pthread_t th[THREADS];
    for (int t = 0; t < THREADS; t++) pthread_create(&th[t], NULL, toucher, (void*)(intptr_t)t);
    for (int t = 0; t < THREADS; t++) pthread_join(th[t], NULL);
    CHECK(s_dirty_seen == 0, "%ld reads found memory that was not cleared", (long)s_dirty_seen);
    int marks_missing = 0;
    for (int i = 0; i < TOUCH_BLOCKS; i++)
        for (int t = 0; t < THREADS; t++)
            if (s_arena[s_block_at[i] + t] != (uint8_t)(0x10 + t)) marks_missing++;
    CHECK(marks_missing == 0, "%d marks were lost (a block cleared after it was written)", marks_missing);
    CHECK(s_commits > 0 && s_commits <= TOUCH_BLOCKS, "%ld commits for %d blocks", (long)s_commits, TOUCH_BLOCKS);

    /* 3. Protection inside a committed block, and what a query says. */
    uint8_t* blk = s_arena + s_block_at[1];
    DWORD old = 0;
    CHECK(VirtualProtect(blk, 0x4000, PAGE_READONLY, &old) && old == PAGE_READWRITE, "VirtualProtect to read-only");
    CHECK(VirtualQuery(blk, &mi, sizeof mi) && mi.State == MEM_COMMIT && mi.Protect == PAGE_READONLY && mi.RegionSize == 0x4000,
          "the read-only page reads back as state %lx protect %lx size %zx", (unsigned long)mi.State, (unsigned long)mi.Protect, (size_t)mi.RegionSize);
    CHECK(VirtualProtect(blk, 0x4000, PAGE_READWRITE, &old) && old == PAGE_READONLY, "VirtualProtect back");

    /* 4. Decommit and commit again: zeros, and the neighbours untouched. */
    uint8_t* a = s_arena + 0x40000000u;
    CHECK(VirtualAlloc(a, 0x30000, MEM_COMMIT, PAGE_READWRITE) == a, "an explicit commit of three blocks");
    memset(a, 0xA5, 0x30000);
    CHECK(VirtualFree(a + 0x10000, 0x10000, MEM_DECOMMIT), "decommit of the middle block");
    CHECK(VirtualQuery(a + 0x10000, &mi, sizeof mi) && mi.State == MEM_RESERVE, "the decommitted block is not MEM_RESERVE");
    CHECK(a[0xFFFF] == 0xA5 && a[0x20000] == 0xA5, "a neighbour of the decommitted block changed");
    CHECK(VirtualAlloc(a + 0x10000, 0x10000, MEM_COMMIT, PAGE_READWRITE) != NULL, "commit again");
    int nonzero = 0;
    for (int i = 0; i < 0x10000; i++) nonzero += a[0x10000 + i] != 0;
    CHECK(nonzero == 0, "%d bytes of a block committed again are not zero", nonzero);
    /* part of a block: its pages go, the block's memory stays */
    CHECK(VirtualFree(a + 0x4000, 0x4000, MEM_DECOMMIT), "decommit of one page");
    CHECK(VirtualQuery(a + 0x4000, &mi, sizeof mi) && mi.State == MEM_RESERVE && mi.RegionSize == 0x4000, "the decommitted page");
    CHECK(a[0] == 0xA5 && a[0x8000] == 0xA5, "the rest of the block changed");
    CHECK(VirtualAlloc(a + 0x4000, 0x4000, MEM_COMMIT, PAGE_READWRITE) != NULL && a[0x4000] == 0 && a[0x7FFF] == 0,
          "a page committed again is not zero");

    /* 5. A reservation at an address, taken and then refused while taken. */
    void* fixed = (void*)((uintptr_t)s_arena + ARENA_BYTES + ((size_t)64 << 20));
    void* got = VirtualAlloc(fixed, 0x100000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(got == fixed, "a reservation at %p came back as %p", fixed, got);
    if (got) { memset(got, 1, 0x100000); CHECK(!VirtualAlloc(fixed, 0x100000, MEM_RESERVE, PAGE_READWRITE), "a taken range was reserved twice"); }
    CHECK(!got || VirtualFree(got, 0, MEM_RELEASE), "release of the fixed reservation");

    /* 6. Release: the arena's address space is free again. */
    CHECK(VirtualFree(s_arena, 0, MEM_RELEASE), "release of the arena");
    void* again = mmap(s_arena, 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(again == (void*)s_arena, "the arena's range is still mapped after its release");

    CHECK(s_double_maps == 0, "%u mappings of direct memory that was mapped already", s_double_maps);
    CHECK(s_unfixed_maps == 0, "%u mappings at an address the kernel was left to choose", s_unfixed_maps);
    CHECK(s_outside_maps == 0, "%u mappings outside a reservation", s_outside_maps);

    printf("%s: %ld blocks committed on first touch by %d threads, %u reservations, %lld MiB of direct memory taken\n",
           s_failures ? "FAILED" : "ok", (long)s_commits, THREADS, s_reserves, (long long)(s_dmem_next >> 20));
    return s_failures ? 1 : 0;
}

/*
 * ps3recomp - the Win32 virtual-memory calls on a games console.
 *
 * On Linux and macOS the shim (win32_compat.c) can treat a reservation as an
 * inaccessible anonymous mapping and a commit as a protection change: the
 * kernel backs pages as they are touched. A console's anonymous mappings come
 * out of a small budget, and its large pool is physical memory the program
 * maps itself (host_console.h). So here the two Win32 steps are real: a
 * reservation is address space and a commit maps memory into it, in units
 * the console chooses, through the five ps3_console_vm_* calls.
 *
 * What this file keeps is what those calls cannot answer: which reservation
 * an address belongs to, which pages of it are committed, and with what
 * protection (VirtualQuery; the guest arena's commit-on-fault handler asks it
 * for every first touch).
 *
 * A unit holding both committed and reserved pages is mapped whole, with its
 * reserved pages inaccessible, so a reserved page faults as it does on
 * Windows. Pages are zero when committed: new memory arrives zeroed, and a
 * page decommitted inside a unit that stays mapped is zeroed on its way out.
 *
 * The guest arena's handler runs in a signal handler, so everything it can
 * reach here (VirtualQuery, the commit and protect paths) takes one spin lock
 * that is never held across an access to guest memory, and calls nothing but
 * the console's system calls. Reserving and releasing allocate, and are not
 * for a handler.
 */
#include "host_console.h"

#ifdef PS3RECOMP_HOST_CONSOLE

#include "win32_compat.h"
#include "../memory/vm_watch_hooks.h"

#include <sched.h>
#include <stdlib.h>
#include <string.h>

#ifndef ERROR_INVALID_ADDRESS
#define ERROR_INVALID_ADDRESS 487L
#endif

#define CV_REGIONS   512
#define CV_COMMITTED 0x80u   /* a page's state: 0 reserved, else this and its protection's code */

typedef struct cv_region {
    uintptr_t base;            /* 0: a free slot */
    size_t    size;            /* whole commit units */
    DWORD     alloc_protect;
    uint8_t*  page;            /* a byte a page */
    uint8_t*  unit_pages;      /* committed pages in each unit: 0 is a unit with no memory */
} cv_region;

static cv_region     s_cv[CV_REGIONS];
static volatile char s_cv_busy;
static size_t        s_cv_units;   /* units that have memory now, in every reservation */

size_t ps3_console_vm_committed(void)
{
    return __atomic_load_n(&s_cv_units, __ATOMIC_RELAXED) * ps3_console_commit_unit();
}

/* host_console.h: standard error is where it should be unless a console says
 * otherwise. */
__attribute__((weak)) void ps3_console_log_stderr(void) { }

static void cv_lock(void)   { while (__atomic_test_and_set(&s_cv_busy, __ATOMIC_ACQUIRE)) sched_yield(); }
static void cv_unlock(void) { __atomic_clear(&s_cv_busy, __ATOMIC_RELEASE); }

static size_t cv_page(void)
{
    static size_t pg;
    if (!pg) pg = ps3_console_page_size();
    return pg;
}

static size_t cv_unit(void)
{
    static size_t unit;
    if (!unit) unit = ps3_console_commit_unit();
    return unit;
}

static int cv_prot(DWORD protect)
{
    switch (protect & 0xFFu) {
    case PAGE_READONLY:          return PS3_CONSOLE_PROT_READ;
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:         return PS3_CONSOLE_PROT_READ | PS3_CONSOLE_PROT_WRITE;
    case PAGE_EXECUTE:           return PS3_CONSOLE_PROT_EXEC;
    case PAGE_EXECUTE_READ:      return PS3_CONSOLE_PROT_READ | PS3_CONSOLE_PROT_EXEC;
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY: return PS3_CONSOLE_PROT_READ | PS3_CONSOLE_PROT_WRITE | PS3_CONSOLE_PROT_EXEC;
    default:                     return PS3_CONSOLE_PROT_NONE;
    }
}

/* The protections a page can have, as a small code for its state byte. */
static const DWORD s_cv_protect[] = {
    PAGE_NOACCESS, PAGE_READONLY, PAGE_READWRITE, PAGE_EXECUTE, PAGE_EXECUTE_READ, PAGE_EXECUTE_READWRITE,
};

static uint8_t cv_code(DWORD protect)
{
    switch (protect & 0xFFu) {
    case PAGE_READONLY:          return 1;
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:         return 2;
    case PAGE_EXECUTE:           return 3;
    case PAGE_EXECUTE_READ:      return 4;
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY: return 5;
    default:                     return 0;
    }
}

/* The reservation an address is in. Call with the lock held. */
static cv_region* cv_find(uintptr_t a)
{
    for (int i = 0; i < CV_REGIONS; i++)
        if (s_cv[i].base && a >= s_cv[i].base && a - s_cv[i].base < s_cv[i].size) return &s_cv[i];
    return NULL;
}

/* Commits the pages of [a0, a0 + sz), which lies in one reservation. */
static int cv_commit(uintptr_t a0, size_t sz, DWORD protect)
{
    const size_t pg = cv_page(), unit = cv_unit();
    const int prot = cv_prot(protect);
    const uint8_t state = (uint8_t)(CV_COMMITTED | cv_code(protect));
    int ok = 1;
    cv_lock();
    cv_region* r = cv_find(a0);
    if (!r || a0 + sz > r->base + r->size) { cv_unlock(); return 0; }
    for (uintptr_t u = a0 & ~(uintptr_t)(unit - 1); ok && u < a0 + sz; u += unit) {
        const uintptr_t s0 = u > a0 ? u : a0;
        const uintptr_t s1 = u + unit < a0 + sz ? u + unit : a0 + sz;
        const size_t ui = (u - r->base) / unit;
        if (r->unit_pages[ui] == 0) {
            const int whole = s0 == u && s1 == u + unit;
            if (ps3_console_vm_commit((void*)u, unit, whole ? prot : PS3_CONSOLE_PROT_NONE) != 0) ok = 0;
            else if (!whole && prot != PS3_CONSOLE_PROT_NONE &&
                     ps3_console_vm_protect((void*)s0, s1 - s0, prot) != 0) {
                ps3_console_vm_decommit((void*)u, unit);
                ok = 0;
            }
            if (ok) __atomic_add_fetch(&s_cv_units, 1, __ATOMIC_RELAXED);
        } else if (ps3_console_vm_protect((void*)s0, s1 - s0, prot) != 0) {
            ok = 0;
        }
        if (!ok) break;
        for (uintptr_t p = s0; p < s1; p += pg) {
            uint8_t* st = &r->page[(p - r->base) / pg];
            if (!*st) r->unit_pages[ui]++;
            *st = state;
        }
    }
    cv_unlock();
    return ok;
}

/* Decommits the committed pages of [a0, a0 + sz). Call with the lock held. */
static void cv_decommit_locked(cv_region* r, uintptr_t a0, size_t sz)
{
    const size_t pg = cv_page(), unit = cv_unit();
    for (uintptr_t u = a0 & ~(uintptr_t)(unit - 1); u < a0 + sz; u += unit) {
        const uintptr_t s0 = u > a0 ? u : a0;
        const uintptr_t s1 = u + unit < a0 + sz ? u + unit : a0 + sz;
        const size_t ui = (u - r->base) / unit;
        if (r->unit_pages[ui] == 0) continue;
        unsigned leaving = 0;
        for (uintptr_t p = s0; p < s1; p += pg)
            if (r->page[(p - r->base) / pg]) leaving++;
        if (leaving == 0) continue;
        if (leaving == r->unit_pages[ui]) {
            /* the unit's last committed pages: its memory goes back */
            ps3_console_vm_decommit((void*)u, unit);
            for (uintptr_t p = u; p < u + unit; p += pg) r->page[(p - r->base) / pg] = 0;
            r->unit_pages[ui] = 0;
            __atomic_sub_fetch(&s_cv_units, 1, __ATOMIC_RELAXED);
            continue;
        }
        for (uintptr_t p = s0; p < s1; p += pg) {
            uint8_t* st = &r->page[(p - r->base) / pg];
            if (!*st) continue;
            /* The unit stays mapped: leave the page zeroed and inaccessible. */
            if (ps3_console_vm_protect((void*)p, pg, PS3_CONSOLE_PROT_READ | PS3_CONSOLE_PROT_WRITE) == 0)
                memset((void*)p, 0, pg);
            ps3_console_vm_protect((void*)p, pg, PS3_CONSOLE_PROT_NONE);
            *st = 0;
            r->unit_pages[ui]--;
        }
    }
}

LPVOID VirtualAlloc(LPVOID address, SIZE_T size, DWORD type, DWORD protect)
{
    if (size == 0) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
    const size_t pg = cv_page(), unit = cv_unit();
    uintptr_t result = 0;

    if (type & MEM_RESERVE) {
        /* A reservation is whole units, as Win32's is whole 64 KiB blocks. */
        const uintptr_t want = (uintptr_t)address & ~(uintptr_t)(unit - 1);
        const size_t bytes = ((((uintptr_t)address - want) + size) + unit - 1) & ~(unit - 1);
        uint8_t* page = (uint8_t*)calloc(bytes / pg, 1);
        uint8_t* unit_pages = (uint8_t*)calloc(bytes / unit, 1);
        void* base = page && unit_pages
            ? ps3_console_vm_reserve(address ? (void*)want : NULL, bytes, unit > 0x10000u ? unit : 0x10000u)
            : NULL;
        cv_region* r = NULL;
        if (base) {
            cv_lock();
            for (int i = 0; i < CV_REGIONS && !r; i++)
                if (!s_cv[i].base) r = &s_cv[i];
            if (r) {
                r->size = bytes; r->alloc_protect = protect;
                r->page = page; r->unit_pages = unit_pages;
                r->base = (uintptr_t)base;
            }
            cv_unlock();
            if (!r) ps3_console_vm_release(base, bytes);
        }
        if (!r) {
            free(page); free(unit_pages);
            SetLastError(address && page && unit_pages ? ERROR_INVALID_PARAMETER : ERROR_NOT_ENOUGH_MEMORY);
            return NULL;
        }
        result = (uintptr_t)base;
        if (!(type & MEM_COMMIT)) return (LPVOID)result;
        if (!address) address = base;
    }
    if (type & MEM_COMMIT) {
        if (!address) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
        const uintptr_t a0 = (uintptr_t)address & ~(uintptr_t)(pg - 1);
        const size_t    sz = (((uintptr_t)address + size + pg - 1) & ~(uintptr_t)(pg - 1)) - a0;
        vm_watch_forget_host((const void*)a0, sz, (cv_prot(protect) & PS3_CONSOLE_PROT_WRITE) != 0);
        if (!cv_commit(a0, sz, protect)) {
            if (result) VirtualFree((LPVOID)result, 0, MEM_RELEASE);
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return NULL;
        }
        return (LPVOID)(result ? result : a0);
    }
    SetLastError(ERROR_INVALID_PARAMETER);
    return NULL;
}

BOOL VirtualFree(LPVOID address, SIZE_T size, DWORD type)
{
    const size_t pg = cv_page();
    if (type & MEM_RELEASE) {
        cv_region gone;
        memset(&gone, 0, sizeof gone);
        cv_lock();
        cv_region* r = cv_find((uintptr_t)address);
        if (r && r->base == (uintptr_t)address) {
            cv_decommit_locked(r, r->base, r->size);
            gone = *r;
            r->size = 0; r->page = NULL; r->unit_pages = NULL;
            r->base = 0;
        }
        cv_unlock();
        if (!gone.base) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        vm_watch_forget_host((const void*)gone.base, gone.size, 0);
        ps3_console_vm_release((void*)gone.base, gone.size);
        free(gone.page); free(gone.unit_pages);
        return TRUE;
    }
    if (type & MEM_DECOMMIT) {
        const uintptr_t a0 = (uintptr_t)address & ~(uintptr_t)(pg - 1);
        BOOL ok = FALSE;
        cv_lock();
        cv_region* r = cv_find(a0);
        if (r) {
            /* size 0 with the reservation's base: all of it, as Win32 has it */
            size_t sz = size ? (((uintptr_t)address + size + pg - 1) & ~(uintptr_t)(pg - 1)) - a0
                             : r->base + r->size - a0;
            if (a0 + sz <= r->base + r->size) { cv_decommit_locked(r, a0, sz); ok = TRUE; }
        }
        cv_unlock();
        if (!ok) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        vm_watch_forget_host((const void*)a0, size, 0);
        return TRUE;
    }
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
}

BOOL VirtualProtect(LPVOID address, SIZE_T size, DWORD protect, DWORD* old)
{
    const size_t pg = cv_page();
    const uintptr_t a0 = (uintptr_t)address & ~(uintptr_t)(pg - 1);
    const size_t    sz = (((uintptr_t)address + size + pg - 1) & ~(uintptr_t)(pg - 1)) - a0;
    const int prot = cv_prot(protect);
    if (old) *old = PAGE_READWRITE;
    vm_watch_forget_host((const void*)a0, sz, (prot & PS3_CONSOLE_PROT_WRITE) != 0);

    cv_lock();
    cv_region* r = cv_find(a0);
    if (!r) {
        /* Not the shim's memory (the program's own data, a thread's stack):
         * the console is asked as mprotect would be. */
        cv_unlock();
        if (ps3_console_vm_protect((void*)a0, sz, prot) != 0) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        return TRUE;
    }
    BOOL ok = a0 + sz <= r->base + r->size;
    /* Win32 refuses a range with a reserved page in it. */
    for (uintptr_t p = a0; ok && p < a0 + sz; p += pg)
        if (!r->page[(p - r->base) / pg]) ok = FALSE;
    if (ok && old) *old = s_cv_protect[r->page[(a0 - r->base) / pg] & 0x7Fu];
    if (ok && ps3_console_vm_protect((void*)a0, sz, prot) != 0) ok = FALSE;
    if (ok) {
        const uint8_t state = (uint8_t)(CV_COMMITTED | cv_code(protect));
        for (uintptr_t p = a0; p < a0 + sz; p += pg) r->page[(p - r->base) / pg] = state;
    }
    cv_unlock();
    if (!ok) SetLastError(ERROR_INVALID_ADDRESS);
    return ok;
}

int ps3_console_vm_shim_protect(void* address, size_t bytes, int prot)
{
    DWORD protect = PAGE_NOACCESS, old;
    const int r = (prot & PS3_CONSOLE_PROT_READ) != 0, w = (prot & PS3_CONSOLE_PROT_WRITE) != 0,
              x = (prot & PS3_CONSOLE_PROT_EXEC) != 0;
    if (r && w && x)  protect = PAGE_EXECUTE_READWRITE;
    else if (r && w)  protect = PAGE_READWRITE;
    else if (r && x)  protect = PAGE_EXECUTE_READ;
    else if (r)       protect = PAGE_READONLY;
    else if (x)       protect = PAGE_EXECUTE;
    return VirtualProtect(address, bytes, protect, &old) ? 0 : -1;
}

SIZE_T VirtualQuery(LPCVOID address, PMEMORY_BASIC_INFORMATION mbi, SIZE_T length)
{
    if (!mbi || length < sizeof *mbi) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    const size_t pg = cv_page();
    const uintptr_t a = (uintptr_t)address & ~(uintptr_t)(pg - 1);
    memset(mbi, 0, sizeof *mbi);
    mbi->BaseAddress = (PVOID)a;

    cv_lock();
    cv_region* r = cv_find(a);
    if (r) {
        /* The run of pages in the same state from here on. */
        const size_t first = (a - r->base) / pg, count = r->size / pg;
        const uint8_t state = r->page[first];
        size_t n = first + 1;
        while (n < count && r->page[n] == state) n++;
        mbi->AllocationBase    = (PVOID)r->base;
        mbi->AllocationProtect = r->alloc_protect;
        mbi->RegionSize        = (SIZE_T)((n - first) * pg);
        mbi->State             = state ? MEM_COMMIT : MEM_RESERVE;
        mbi->Protect           = state ? s_cv_protect[state & 0x7Fu] : 0;
        mbi->Type              = MEM_PRIVATE;
        cv_unlock();
        return sizeof *mbi;
    }
    cv_unlock();

    /* Anything else in the address space: the console says what is mapped. */
    void* lo = NULL; void* hi = NULL; int prot = 0;
    if (ps3_console_vm_query((void*)a, &lo, &hi, &prot) && (uintptr_t)hi > a) {
        mbi->AllocationBase    = lo;
        mbi->RegionSize        = (SIZE_T)((uintptr_t)hi - a);
        mbi->State             = MEM_COMMIT;
        mbi->Type              = MEM_PRIVATE;
        if (!(prot & (PS3_CONSOLE_PROT_READ | PS3_CONSOLE_PROT_WRITE | PS3_CONSOLE_PROT_EXEC)))
            mbi->Protect = PAGE_NOACCESS;
        else if (prot & PS3_CONSOLE_PROT_EXEC)
            mbi->Protect = (prot & PS3_CONSOLE_PROT_WRITE) ? PAGE_EXECUTE_READWRITE
                         : (prot & PS3_CONSOLE_PROT_READ)  ? PAGE_EXECUTE_READ : PAGE_EXECUTE;
        else
            mbi->Protect = (prot & PS3_CONSOLE_PROT_WRITE) ? PAGE_READWRITE : PAGE_READONLY;
        mbi->AllocationProtect = mbi->Protect;
        return sizeof *mbi;
    }
    mbi->RegionSize = (SIZE_T)pg;
    mbi->State      = MEM_FREE;
    mbi->Protect    = PAGE_NOACCESS;
    return sizeof *mbi;
}

void GetSystemInfo(SYSTEM_INFO* si)
{
    if (!si) return;
    memset(si, 0, sizeof *si);
    int n = ps3_console_cpu_count();
    if (n < 1) n = 1;
    si->dwPageSize              = (DWORD)cv_page();
    si->dwAllocationGranularity = (DWORD)cv_unit();
    si->dwNumberOfProcessors    = (DWORD)n;
    si->dwActiveProcessorMask   = n >= 64 ? ~(DWORD_PTR)0 : (((DWORD_PTR)1 << n) - 1);
    si->lpMinimumApplicationAddress = (LPVOID)(uintptr_t)si->dwPageSize;
    si->lpMaximumApplicationAddress = (LPVOID)(uintptr_t)0x00007FFFFFFFFFFFull;
}

#define CV_PAGE_READABLE (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | \
                          PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)
#define CV_PAGE_WRITABLE (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)

static BOOL cv_range_has_access(uintptr_t p, size_t len, DWORD need)
{
    if (len == 0) return TRUE;
    uintptr_t end = p + len;
    if (end < p) return FALSE;                    /* wrapped past the top */
    while (p < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery((LPCVOID)p, &mbi, sizeof mbi) == 0) return FALSE;
        if (mbi.State != MEM_COMMIT || !(mbi.Protect & need)) return FALSE;
        uintptr_t region_end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (region_end <= p) return FALSE;        /* no progress: refuse to spin */
        p = region_end;
    }
    return TRUE;
}

BOOL IsBadReadPtr(LPCVOID p, UINT_PTR length)
{
    if (length == 0) return FALSE;
    if (!p) return TRUE;
    return cv_range_has_access((uintptr_t)p, (size_t)length, CV_PAGE_READABLE) ? FALSE : TRUE;
}

BOOL IsBadWritePtr(LPVOID p, UINT_PTR length)
{
    if (length == 0) return FALSE;
    if (!p) return TRUE;
    return cv_range_has_access((uintptr_t)p, (size_t)length, CV_PAGE_WRITABLE) ? FALSE : TRUE;
}

BOOL IsBadCodePtr(LPCVOID p)
{
    if (!p) return TRUE;
    return cv_range_has_access((uintptr_t)p, 1, CV_PAGE_READABLE) ? FALSE : TRUE;
}

#else
/* ISO C forbids an empty translation unit. */
typedef int ps3recomp_console_vm_unused;
#endif /* PS3RECOMP_HOST_CONSOLE */

/*
 * ps3recomp - the rest of POSIX the runtime calls, on Nintendo Switch homebrew
 *
 * What newlib and libnx do not have, in the form each caller here needs:
 * dlopen over a table of statically linked symbols; sigaction as a table of
 * handlers that the exception entry delivers faults to, as signals; the
 * calls that can only fail; and a few small functions.
 */
#if defined(__SWITCH__)

#include <dlfcn.h>
#include <errno.h>
#include <ifaddrs.h>
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <switch.h>

#include "switch_vm.h"

/* The functions here that newlib merely lacks are weak: a library linked into
 * the title that brings its own (a Vulkan driver's compatibility object
 * does) is not a second definition. */
#define SW_FILL __attribute__((weak))

/* ---------------------------------------------------------------------------
 * dlopen: libraries that are part of the image
 * -----------------------------------------------------------------------*/
#define DL_MAX 64
static struct { const char* lib; const char* sym; void* addr; } s_dl[DL_MAX];
static int s_dl_count;
static _Thread_local const char* t_dl_error;

void ps3_switch_dl_register(const char* library, const char* symbol, void* address)
{
    if (!library || !symbol || !address || s_dl_count >= DL_MAX) return;
    s_dl[s_dl_count].lib = library;
    s_dl[s_dl_count].sym = symbol;
    s_dl[s_dl_count].addr = address;
    __atomic_add_fetch(&s_dl_count, 1, __ATOMIC_RELEASE);
}

/* The handle is the registered library name (the first entry of it). */
void* dlopen(const char* name, int flags)
{
    (void)flags;
    const int n = __atomic_load_n(&s_dl_count, __ATOMIC_ACQUIRE);
    if (name)
        for (int i = 0; i < n; i++)
            if (strstr(name, s_dl[i].lib)) return (void*)s_dl[i].lib;
    t_dl_error = "no such library in this image";
    return NULL;
}

int dlclose(void* handle) { (void)handle; return 0; }

void* dlsym(void* handle, const char* symbol)
{
    const int n = __atomic_load_n(&s_dl_count, __ATOMIC_ACQUIRE);
    if (symbol)
        for (int i = 0; i < n; i++)
            if ((!handle || handle == RTLD_NEXT || !strcmp((const char*)handle, s_dl[i].lib)) &&
                !strcmp(symbol, s_dl[i].sym))
                return s_dl[i].addr;
    t_dl_error = "no such symbol in this image";
    return NULL;
}

const char* dlerror(void)
{
    const char* e = t_dl_error;
    t_dl_error = NULL;
    return e;
}

int dladdr(const void* addr, Dl_info* info)
{
    (void)addr;
    if (info) memset(info, 0, sizeof *info);
    return 0;
}

/* ---------------------------------------------------------------------------
 * What can only fail here
 * -----------------------------------------------------------------------*/
SW_FILL int getifaddrs(struct ifaddrs** out)
{
    if (out) *out = NULL;
    errno = ENOSYS;
    return -1;
}
SW_FILL void freeifaddrs(struct ifaddrs* list) { (void)list; }

/* ---------------------------------------------------------------------------
 * Faults as signals
 *
 * sigaction keeps a table (`sigaction` is ps3_switch_sigaction in this build:
 * include/signal.h). The exception entry (switch_fault.S) brings a fault
 * here, on the thread that took it, and the handler registered for the
 * signal the fault would have been is called with the fault's address and a
 * frame in the shape of AArch64 Linux's (include/ucontext.h): the vectored
 * exception handlers of runtime/platform/win32_compat.c sit behind it
 * unchanged. A handler that returns has dealt with the fault, and the
 * program counter and stack pointer it left in the frame are where the
 * thread goes on; one that puts the default action back has given up, as it
 * does on a desktop to let the fault end the process.
 * -----------------------------------------------------------------------*/
#define SW_NSIG 32
static struct sigaction s_action[SW_NSIG];
static volatile char    s_action_busy;

int sigaction(int sig, const struct sigaction* act, struct sigaction* old)
{
    if (sig <= 0 || sig >= SW_NSIG) { errno = EINVAL; return -1; }
    while (__atomic_test_and_set(&s_action_busy, __ATOMIC_ACQUIRE)) svcSleepThread(-1);
    if (old) *old = s_action[sig];
    if (act) s_action[sig] = *act;
    __atomic_clear(&s_action_busy, __ATOMIC_RELEASE);
    return 0;
}

static struct sigaction action_of(int sig)
{
    while (__atomic_test_and_set(&s_action_busy, __ATOMIC_ACQUIRE)) svcSleepThread(-1);
    const struct sigaction a = s_action[sig];
    __atomic_clear(&s_action_busy, __ATOMIC_RELEASE);
    return a;
}

/* What switch_fault.S saved of the interrupted thread, in the order it saved
 * it: x2-x18 as they were at the entry, x29, x30, the floating-point control
 * and status registers, then q0-q31 and x19-x28. */
typedef struct {
    uint64_t x2_x18[17];
    uint64_t x29, x30;
    uint64_t pad;
    uint64_t fpcr, fpsr;
    uint64_t pad2[2];
    uint8_t  q[32][16];
    uint64_t x19_x28[10];
} sw_saved;

/* From switch_fault.S: the kind of exception, the kernel's frame for it
 * (x0-x8, lr, sp, pc, pstate, the syndrome and the fault address) and the
 * rest of the registers. 1 to run the interrupted instruction again (at the
 * frame's pc and sp, which a handler may have moved). */
int ps3_switch_fault_handle(u32 kind, ThreadExceptionFrameA64* f, const sw_saved* saved)
{
    (void)kind;
    const unsigned ec = (f->esr >> 26) & 0x3Fu;
    const int data_abort = (ec == 0x24u || ec == 0x25u);
    const int insn_abort = (ec == 0x20u || ec == 0x21u);

    /* A page of a guest address space that is still reserved, where faults
     * are what commits them. */
    if (data_abort && ps3_switch_vm_fault((uintptr_t)f->far)) return 1;

    const int sig = (data_abort || insn_abort) ? SIGSEGV : SIGILL;
    const struct sigaction act = action_of(sig);
    if (!act.sa_handler || act.sa_handler == SIG_IGN) return 0;

    ucontext_t uc;
    memset(&uc, 0, sizeof uc);
    mcontext_t* m = &uc.uc_mcontext;
    for (int i = 0; i < 9; i++) m->regs[i] = f->cpu_gprs[i];
    for (int i = 9; i <= 18; i++) m->regs[i] = saved->x2_x18[i - 2];
    for (int i = 19; i <= 28; i++) m->regs[i] = saved->x19_x28[i - 19];
    m->regs[29] = saved->x29;
    m->regs[30] = f->lr;
    m->sp = f->sp;
    m->pc = f->elr_el1;
    m->pstate = f->pstate;
    m->fault_address = f->far;
    /* the syndrome, as the record Linux appends to a frame */
    { struct { uint32_t magic, size; uint64_t esr; } rec = { 0x45535201u, 16u, f->esr };
      memcpy(m->__reserved, &rec, sizeof rec); }

    siginfo_t si;
    memset(&si, 0, sizeof si);
    si.si_signo = sig;
    si.si_code  = sig == SIGSEGV ? SEGV_ACCERR : ILL_ILLOPC;
    si.si_addr  = (void*)(uintptr_t)(data_abort || insn_abort ? f->far : f->elr_el1);

    if (act.sa_flags & SA_SIGINFO) act.sa_sigaction(sig, &si, &uc);
    else act.sa_handler(sig);

    const struct sigaction now = action_of(sig);
    if (!now.sa_handler) return 0;          /* the default was put back: nobody took it */
    f->elr_el1 = m->pc;
    f->sp      = m->sp;
    return 1;
}

SW_FILL int pthread_kill(pthread_t thread, int sig)
{
    (void)thread; (void)sig;
    return ENOSYS;
}

/* (ppu_loader.cpp probes whether memory is readable by writing it to one,
 * and reads as before when there is none) */
SW_FILL int pipe(int fd[2])
{
    (void)fd;
    errno = ENOSYS;
    return -1;
}

/* ---------------------------------------------------------------------------
 * The system's numbers
 * -----------------------------------------------------------------------*/
SW_FILL long sysconf(int name)
{
    switch (name) {
    case _SC_PAGESIZE:
        return 0x1000;
#ifdef _SC_NPROCESSORS_CONF
    case _SC_NPROCESSORS_CONF:
#endif
    case _SC_NPROCESSORS_ONLN: {
        u64 cores = 0;
        svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
        const int n = __builtin_popcountll(cores);
        return n > 0 ? n : 1;
    }
    default:
        errno = EINVAL;
        return -1;
    }
}

SW_FILL int getpagesize(void) { return 0x1000; }

SW_FILL int posix_memalign(void** out, size_t alignment, size_t size)
{
    if (!out || alignment < sizeof(void*) || (alignment & (alignment - 1))) return EINVAL;
    void* p = memalign(alignment, size ? size : 1);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}

SW_FILL int timespec_get(struct timespec* ts, int base)
{
    if (!ts || base != 1 /* TIME_UTC */ || clock_gettime(CLOCK_REALTIME, ts) != 0) return 0;
    return base;
}

/* ---------------------------------------------------------------------------
 * Small functions
 * -----------------------------------------------------------------------*/
SW_FILL int pthread_mutex_timedlock(pthread_mutex_t* m, const struct timespec* abstime)
{
    for (;;) {
        const int rc = pthread_mutex_trylock(m);
        if (rc != EBUSY) return rc;
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        if (now.tv_sec > abstime->tv_sec ||
            (now.tv_sec == abstime->tv_sec && now.tv_nsec >= abstime->tv_nsec)) return ETIMEDOUT;
        svcSleepThread(200000);
    }
}

/* Days from 1970-01-01 to the civil date, proleptic Gregorian. */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? -3 : 9)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

SW_FILL time_t timegm(struct tm* tm)
{
    if (!tm) return (time_t)-1;
    int64_t year = (int64_t)tm->tm_year + 1900;
    int mon = tm->tm_mon;
    year += mon / 12;
    mon %= 12;
    if (mon < 0) { mon += 12; year--; }
    const int64_t days = days_from_civil(year, (unsigned)mon + 1u, 1u) + (tm->tm_mday - 1);
    return (time_t)(days * 86400 + (int64_t)tm->tm_hour * 3600 + (int64_t)tm->tm_min * 60 + tm->tm_sec);
}

/* chmod and fchmod: libnx's file systems keep no POSIX modes and answer
 * ENOSYS, and the C++ library's std::filesystem::copy_file gives the copy the
 * original's mode with fchmod, so every copy failed (a title's first
 * settings file, made from its default, among them). There is no mode to
 * set: done. A path that is not there still fails as it should. Linked in
 * with --wrap=chmod and --wrap=fchmod (this folder's CMakeLists.txt). */
int __real_chmod(const char* path, mode_t mode);
int __real_fchmod(int fd, mode_t mode);
int __wrap_chmod(const char* path, mode_t mode)
{
    const int r = __real_chmod(path, mode);
    if (r != 0 && errno == ENOSYS) {
        struct stat st;
        if (stat(path, &st) != 0) return -1;
        errno = 0;
        return 0;
    }
    return r;
}
int __wrap_fchmod(int fd, mode_t mode)
{
    const int r = __real_fchmod(fd, mode);
    if (r != 0 && errno == ENOSYS) {
        errno = 0;
        return 0;
    }
    return r;
}

/* pathconf: newlib's says -1 (not implemented) to everything, which a caller
 * sizing a buffer by it cannot use. The longest path is libnx's (FS_MAX_PATH
 * with its terminator) and the longest name FAT's; anything else stays
 * unknown. Linked in with --wrap=pathconf (this folder's CMakeLists.txt). */
long __wrap_pathconf(const char* path, int name)
{
    (void)path;
    switch (name) {
    case _PC_PATH_MAX: return FS_MAX_PATH - 1;
    case _PC_NAME_MAX: return 255;
    default: errno = EINVAL; return -1;
    }
}

#else
typedef int ps3_switch_posix_not_built_here;
#endif /* __SWITCH__ */

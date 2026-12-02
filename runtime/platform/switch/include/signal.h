/*
 * ps3recomp - <signal.h> for Nintendo Switch homebrew
 *
 * Horizon has no signals. What the runtime does with them is catch faults:
 * the vectored exception handlers of runtime/platform/win32_compat.c and the
 * guest-pointer report of runtime/ppu/ppu_loader.cpp register SIGSEGV and
 * SIGBUS handlers with sigaction. newlib's struct sigaction for this target
 * has no sa_sigaction and its siginfo_t no fault address, so `sigaction`,
 * the structure and the function both, is this header's own here: the POSIX
 * shape, kept in a table (switch_posix.c) from which the exception entry
 * (switch_fault.S) calls the handler of a fault as a signal would.
 * Nothing else is ever delivered: pthread_kill fails.
 */
#ifndef PS3RECOMP_SWITCH_SIGNAL_H
#define PS3RECOMP_SWITCH_SIGNAL_H

#include_next <signal.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef si_addr
#  define si_addr si_value.sival_ptr
#endif
#ifndef SA_SIGINFO
#  define SA_SIGINFO 0x2
#endif
#ifndef SA_ONSTACK
#  define SA_ONSTACK 0x4
#endif
#ifndef SA_RESTART
#  define SA_RESTART 0x10000000
#endif

/* si_code values the handlers tell faults apart by */
#ifndef SEGV_MAPERR
#  define SEGV_MAPERR 1
#  define SEGV_ACCERR 2
#endif
#ifndef BUS_ADRALN
#  define BUS_ADRALN 1
#  define BUS_ADRERR 2
#  define BUS_OBJERR 3
#endif
#ifndef ILL_ILLOPC
#  define ILL_ILLOPC 1
#  define ILL_PRVOPC 5
#  define ILL_PRVREG 6
#endif
#ifndef FPE_INTDIV
#  define FPE_INTDIV 1
#  define FPE_INTOVF 2
#  define FPE_FLTDIV 3
#  define FPE_FLTOVF 4
#  define FPE_FLTUND 5
#  define FPE_FLTRES 6
#  define FPE_FLTINV 7
#  define FPE_FLTSUB 8
#endif

struct ps3_switch_sigaction {
    union {
        void (*sa_handler)(int);
        void (*sa_sigaction)(int, siginfo_t*, void*);
    };
    sigset_t sa_mask;
    int      sa_flags;
};
int ps3_switch_sigaction(int sig, const struct ps3_switch_sigaction* act,
                         struct ps3_switch_sigaction* old);
#define sigaction ps3_switch_sigaction

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SWITCH_SIGNAL_H */

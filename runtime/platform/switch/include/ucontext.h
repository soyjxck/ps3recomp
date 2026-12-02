/*
 * ps3recomp - <ucontext.h> for Nintendo Switch homebrew
 *
 * Horizon has no signals and so no signal frame. A fault reaches the program
 * through runtime/platform/switch/switch_fault.S, and switch_posix.c hands it
 * to whatever handler the runtime registered with sigaction, in the shape a
 * signal has on AArch64 Linux: this ucontext_t is laid out as that one is
 * (the general registers, sp, pc, pstate, the fault address, and the
 * syndrome as an ESR record in __reserved), so the code that reads a Linux
 * arm64 frame (runtime/platform/win32_compat.c) reads this one.
 *
 * The makecontext family is not here: cellFiber switches with its own
 * routine on this host (switch_fiber.S).
 */
#ifndef PS3RECOMP_SWITCH_UCONTEXT_H
#define PS3RECOMP_SWITCH_UCONTEXT_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t fault_address;
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
    uint8_t  __reserved[64] __attribute__((aligned(16)));
} mcontext_t;

typedef struct ucontext_t {
    unsigned long      uc_flags;
    struct ucontext_t* uc_link;
    stack_t            uc_stack;
    sigset_t           uc_sigmask;
    mcontext_t         uc_mcontext;
} ucontext_t;

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SWITCH_UCONTEXT_H */

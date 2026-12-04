// AArch64, AAPCS64 2026Q3 6.1: x19-x29, SP, low v8-v15. The same registers
// on Apple and on Linux/Android; only the object format differs (Mach-O's
// leading underscore and .private_extern, ELF's .hidden and symbol types).
// Opt-in on macOS, which still defaults to ucontext (no raw register record);
// the only switch on Android, whose C library has no makecontext/swapcontext.
// x18 is reserved (Apple's, and Android's shadow call stack: not touched). FPCR
// is global, FPSR caller-saved. Only the context record is written, preserving
// both red zones. SME/MTE stacks are not qualified.
#include "host_fiber_ctx.h"
#if !defined(__aarch64__) || !(defined(__APPLE__) || defined(__linux__))
#error "host_fiber_aarch64.S implements AAPCS64 on Apple and Linux/Android only"
#endif
#if defined(__arm64e__)
#error "arm64e pointer-authenticated returns are not qualified"
#endif
#if defined(__APPLE__)
#define SYM(x) _##x
#define HIDDEN(x) .private_extern SYM(x)
#define FUNC(x)
#define END(x)
#else
#define SYM(x) x
#define HIDDEN(x) .hidden x
#define FUNC(x) .type x, %function
#define END(x) .size x, . - x
#endif
.text
.p2align 4
.globl SYM(ps3_host_ctx_switch)
HIDDEN(ps3_host_ctx_switch)
FUNC(ps3_host_ctx_switch)
SYM(ps3_host_ctx_switch):
.cfi_startproc
    stp x19, x20, [x0, #HOST_CTX_X19]
    stp x21, x22, [x0, #HOST_CTX_X21]
    stp x23, x24, [x0, #HOST_CTX_X23]
    stp x25, x26, [x0, #HOST_CTX_X25]
    stp x27, x28, [x0, #HOST_CTX_X27]
    stp x29, x30, [x0, #HOST_CTX_FP]
    mov x9, sp
    str x9, [x0, #HOST_CTX_SP]
    stp d8, d9, [x0, #HOST_CTX_D8]
    stp d10, d11, [x0, #HOST_CTX_D10]
    stp d12, d13, [x0, #HOST_CTX_D12]
    stp d14, d15, [x0, #HOST_CTX_D14]
    ldp x19, x20, [x1, #HOST_CTX_X19]
    ldp x21, x22, [x1, #HOST_CTX_X21]
    ldp x23, x24, [x1, #HOST_CTX_X23]
    ldp x25, x26, [x1, #HOST_CTX_X25]
    ldp x27, x28, [x1, #HOST_CTX_X27]
    ldp x29, x30, [x1, #HOST_CTX_FP]
    ldp d8, d9, [x1, #HOST_CTX_D8]
    ldp d10, d11, [x1, #HOST_CTX_D10]
    ldp d12, d13, [x1, #HOST_CTX_D12]
    ldp d14, d15, [x1, #HOST_CTX_D14]
    ldr x9, [x1, #HOST_CTX_SP]
    mov sp, x9
    ret
.cfi_endproc
END(ps3_host_ctx_switch)

// New contexts have x19=f and x29 pointing at a zero frame record.
.p2align 2
.globl SYM(ps3_host_fiber_trampoline)
HIDDEN(ps3_host_fiber_trampoline)
FUNC(ps3_host_fiber_trampoline)
SYM(ps3_host_fiber_trampoline):
.cfi_startproc
.cfi_undefined x30
    mov x0, x19
    bl SYM(ps3_host_fiber_start)
    brk #0xf1be
.cfi_endproc
END(ps3_host_fiber_trampoline)
#if defined(__linux__)
.section .note.GNU-stack,"",%progbits
#endif

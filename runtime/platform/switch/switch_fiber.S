// ps3recomp - cellFiber's host context switch on Nintendo Switch homebrew
//
// The register switch host_fiber_aarch64.c is built on, in the ELF spelling
// (runtime/platform/host_fiber_aarch64.S is the same thing for Apple's
// assembler and symbol names). AAPCS64: x19-x28, the frame record, the stack
// pointer and the low halves of v8-v15 belong to the callee, and that is all
// a voluntary switch has to carry. x18 is an ordinary scratch register under
// devkitA64.
#ifdef __SWITCH__
#include "../host_fiber_ctx.h"

    .text
    .p2align 4
    .global ps3_host_ctx_switch
    .hidden ps3_host_ctx_switch
    .type ps3_host_ctx_switch, %function
ps3_host_ctx_switch:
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
    .size ps3_host_ctx_switch, . - ps3_host_ctx_switch

    // A new context has x19 = the fiber and x29 pointing at a zero frame record.
    .p2align 2
    .global ps3_host_fiber_trampoline
    .hidden ps3_host_fiber_trampoline
    .type ps3_host_fiber_trampoline, %function
ps3_host_fiber_trampoline:
    .cfi_startproc
    .cfi_undefined x30
    mov x0, x19
    bl ps3_host_fiber_start
    brk #0xf1be
    .cfi_endproc
    .size ps3_host_fiber_trampoline, . - ps3_host_fiber_trampoline

#endif

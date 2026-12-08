// ps3recomp - the exception entry on Nintendo Switch homebrew
//
// When a thread of a process that handles its own exceptions takes one,
// Horizon writes the interrupted x0-x8, lr, sp, pc, pstate and the fault's
// syndrome and address into a frame in that thread's local region and
// re-enters the program at its entry point with x0 = the kind of exception
// and x1 = the frame. x9 and up are as the interrupted code left them; the
// stack pointer is not: it points at the frame, in the thread's local region
// with nothing mapped below it (seen on a console, 2026-12-08: an entry that
// pushed below it took a data abort of its own). x0-x8, sp, lr and pc are put
// back from the frame by svcReturnFromException, which then resumes there.
// libnx's start-up code branches here for that case.
//
// libnx's own entry (weak, replaced by this one) copies the state into one
// global dump and switches to one global stack, which two threads faulting
// together would share. Here each thread serves its own fault on its own
// stack: the interrupted stack pointer is taken from the frame, and every
// register the C code may change, and the rest for its record, is saved
// below it (AArch64 has no red zone; a margin is left all the same).
// ps3_switch_fault_handle (switch_posix.c) decides -- a page of a guest
// address space to commit, a handler registered as a signal's -- and the
// registers are put back before the return. A fault nobody claims is
// returned unhandled, which is what a program with no handler at all gets:
// the system's crash report.
#if defined(__SWITCH__)

    .section .text.__libnx_exception_entry, "ax", %progbits
    .global __libnx_exception_entry
    .type __libnx_exception_entry, %function
    .align 2
__libnx_exception_entry:
    cbz     x1, 9f

    // (x2 is free: the frame holds it, and the record below gets it from there)
    ldr     x2, [x1, #0x50]                 // ThreadExceptionFrameA64.sp, the interrupted stack
    sub     x2, x2, #0x100
    and     x2, x2, #-16
    mov     sp, x2
    sub     sp, sp, #0x310
    ldr     x2, [x1, #0x10]                 // the interrupted x2 (cpu_gprs[2])
    stp     x2,  x3,  [sp, #0x00]
    stp     x4,  x5,  [sp, #0x10]
    stp     x6,  x7,  [sp, #0x20]
    stp     x8,  x9,  [sp, #0x30]
    stp     x10, x11, [sp, #0x40]
    stp     x12, x13, [sp, #0x50]
    stp     x14, x15, [sp, #0x60]
    stp     x16, x17, [sp, #0x70]
    stp     x18, x29, [sp, #0x80]
    str     x30,      [sp, #0x90]
    mrs     x9, fpcr
    mrs     x10, fpsr
    stp     x9, x10,  [sp, #0xA0]
    add     x9, sp, #0xC0
    stp     q0,  q1,  [x9, #0x000]
    stp     q2,  q3,  [x9, #0x020]
    stp     q4,  q5,  [x9, #0x040]
    stp     q6,  q7,  [x9, #0x060]
    stp     q8,  q9,  [x9, #0x080]
    stp     q10, q11, [x9, #0x0A0]
    stp     q12, q13, [x9, #0x0C0]
    stp     q14, q15, [x9, #0x0E0]
    stp     q16, q17, [x9, #0x100]
    stp     q18, q19, [x9, #0x120]
    stp     q20, q21, [x9, #0x140]
    stp     q22, q23, [x9, #0x160]
    stp     q24, q25, [x9, #0x180]
    stp     q26, q27, [x9, #0x1A0]
    stp     q28, q29, [x9, #0x1C0]
    stp     q30, q31, [x9, #0x1E0]
    add     x9, sp, #0x2C0
    stp     x19, x20, [x9, #0x00]
    stp     x21, x22, [x9, #0x10]
    stp     x23, x24, [x9, #0x20]
    stp     x25, x26, [x9, #0x30]
    stp     x27, x28, [x9, #0x40]

    mov     x2, sp
    bl      ps3_switch_fault_handle        // (w0 kind, x1 frame, x2 the rest) -> w0: 1 to resume

    add     x9, sp, #0xC0
    ldp     q0,  q1,  [x9, #0x000]
    ldp     q2,  q3,  [x9, #0x020]
    ldp     q4,  q5,  [x9, #0x040]
    ldp     q6,  q7,  [x9, #0x060]
    ldp     q8,  q9,  [x9, #0x080]
    ldp     q10, q11, [x9, #0x0A0]
    ldp     q12, q13, [x9, #0x0C0]
    ldp     q14, q15, [x9, #0x0E0]
    ldp     q16, q17, [x9, #0x100]
    ldp     q18, q19, [x9, #0x120]
    ldp     q20, q21, [x9, #0x140]
    ldp     q22, q23, [x9, #0x160]
    ldp     q24, q25, [x9, #0x180]
    ldp     q26, q27, [x9, #0x1A0]
    ldp     q28, q29, [x9, #0x1C0]
    ldp     q30, q31, [x9, #0x1E0]
    ldp     x9, x10,  [sp, #0xA0]
    msr     fpcr, x9
    msr     fpsr, x10
    ldp     x2,  x3,  [sp, #0x00]
    ldp     x4,  x5,  [sp, #0x10]
    ldp     x6,  x7,  [sp, #0x20]
    ldp     x8,  x9,  [sp, #0x30]
    ldp     x10, x11, [sp, #0x40]
    ldp     x12, x13, [sp, #0x50]
    ldp     x14, x15, [sp, #0x60]
    ldp     x16, x17, [sp, #0x70]
    ldp     x18, x29, [sp, #0x80]
    ldr     x30,      [sp, #0x90]
    add     sp, sp, #0x310

    cbz     w0, 9f
    mov     w0, wzr
    svc     0x28                            // ReturnFromException(0): run the instruction again
    b       .
9:
    mov     w0, #0xf801                     // not handled
    svc     0x28
    b       .
    .size __libnx_exception_entry, . - __libnx_exception_entry

    // switch_host.c names this so that the linker takes this object, and with
    // it the entry above in place of libnx's weak one.
    .section .rodata.ps3_switch_fault_anchor, "a", %progbits
    .global ps3_switch_fault_anchor
    .type ps3_switch_fault_anchor, %object
ps3_switch_fault_anchor:
    .word 0
    .size ps3_switch_fault_anchor, . - ps3_switch_fault_anchor

#endif

/*
 * ps3recomp - CFG-safe SPU longjmp for 64-bit Windows
 *
 * spu_jmp_no_unwind zeros jmp_buf.Frame so a halt or iret restores registers
 * and does not SEH-unwind through lifted frames. ucrtbase's longjmp treats a
 * zero Frame as an invalid context when Control Flow Guard is on for the
 * process: int 0x29, fast-fail code 13 (FAST_FAIL_INVALID_SET_OF_CONTEXT),
 * and the process exits 0xc0000409. On ucrtbase 10.0.26100 that instruction
 * is at offset 0xb373c. The check runs only when the DLL's CFG check pointer
 * is not the default stub, which is how a CFG-linked image behaves, and how
 * Windows Exploit protection forces CFG onto an exe that was not linked with
 * it. The first SPU halt (SPURS bring-up, at launch) then closes the game
 * before it can write a crash report.
 *
 * Restore the registers here instead of calling that longjmp. A Frame that
 * is still set (SPU_LONGJMP_UNWIND=1) keeps the CRT longjmp, which unwinds
 * and does not take the zero-Frame check.
 */
#ifndef PS3RECOMP_SPU_LONGJMP_WIN_H
#define PS3RECOMP_SPU_LONGJMP_WIN_H

#include <setjmp.h>

#if defined(_WIN64) && defined(_MSC_VER) && (defined(__clang__) || defined(__GNUC__))

__attribute__((noinline, noreturn))
static void spu_longjmp_win(jmp_buf env, int val)
{
    if (((_JUMP_BUFFER*)env)->Frame != 0)
        longjmp(env, val);

    /* Win64 ABI jmp_buf, as in the MSVC setjmp.h _JUMP_BUFFER. r10/r11 are
     * caller-saved and not part of the buffer, so they can hold the pointer
     * and the return value across the restore. rsp is switched last. */
    register void* env_r asm("r10") = env;
    register int val_r asm("r11") = val;
    __asm__ __volatile__(
        "cld\n\t"
        "mov 0x08(%%r10), %%rbx\n\t"
        "mov 0x18(%%r10), %%rbp\n\t"
        "mov 0x20(%%r10), %%rsi\n\t"
        "mov 0x28(%%r10), %%rdi\n\t"
        "mov 0x30(%%r10), %%r12\n\t"
        "mov 0x38(%%r10), %%r13\n\t"
        "mov 0x40(%%r10), %%r14\n\t"
        "mov 0x48(%%r10), %%r15\n\t"
        "ldmxcsr 0x58(%%r10)\n\t"
        "fldcw 0x5c(%%r10)\n\t"
        "movups 0x60(%%r10), %%xmm6\n\t"
        "movups 0x70(%%r10), %%xmm7\n\t"
        "movups 0x80(%%r10), %%xmm8\n\t"
        "movups 0x90(%%r10), %%xmm9\n\t"
        "movups 0xa0(%%r10), %%xmm10\n\t"
        "movups 0xb0(%%r10), %%xmm11\n\t"
        "movups 0xc0(%%r10), %%xmm12\n\t"
        "movups 0xd0(%%r10), %%xmm13\n\t"
        "movups 0xe0(%%r10), %%xmm14\n\t"
        "movups 0xf0(%%r10), %%xmm15\n\t"
        "mov 0x50(%%r10), %%rdx\n\t"
        "mov %%r11d, %%eax\n\t"
        "test %%eax, %%eax\n\t"
        "jnz 1f\n\t"
        "mov $1, %%eax\n\t"
        "1:\n\t"
        "mov 0x10(%%r10), %%rsp\n\t"
        "jmp *%%rdx\n\t"
        :
        : "r"(env_r), "r"(val_r)
        : "memory");
    __builtin_unreachable();
}

#elif defined(_WIN32)

/* cl.exe has no GNU inline asm. The shipped game is clang-cl, which takes the
 * register restore above. This keeps a plain cl build of the runtime linking. */
__declspec(noreturn) static void spu_longjmp_win(jmp_buf env, int val)
{
    longjmp(env, val);
}

#endif

#endif

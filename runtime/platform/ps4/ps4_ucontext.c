/*
 * ps3recomp - PlayStation 4: makecontext.
 *
 * cellFiber switches host contexts with getcontext, makecontext, swapcontext
 * and setcontext. The console's kernel library has three of them (they are
 * system calls on FreeBSD); makecontext is the C library's work there, and
 * OpenOrbis' C library is musl, which has none for x86-64. This is one, for
 * the machine context the other three save and restore (FreeBSD's mcontext_t
 * for amd64, where the toolchain's headers put it for this console).
 *
 * A made context starts `function` on the stack named in uc_stack with up to
 * six integer arguments, as the System V calling convention passes them. A
 * function that returns goes on in uc_link, or ends its thread when there is
 * none: the made context's return address is a few instructions here that
 * hand the context (kept in %rbx, which a function gives back as it got it)
 * to ps4_context_ended.
 */
#if (defined(__ORBIS__) || defined(__OPENORBIS__)) && defined(__x86_64__)

#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <ucontext.h>

void ps4_context_return(void);   /* the instructions below */

__attribute__((used)) void ps4_context_ended(ucontext_t* context)
{
    if (context && context->uc_link) setcontext(context->uc_link);
    pthread_exit(NULL);
}

__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl ps4_context_return\n"
    ".type ps4_context_return, @function\n"
    "ps4_context_return:\n"
    "    movq %rbx, %rdi\n"            /* the context makecontext was given */
    "    callq ps4_context_ended\n"    /* %rsp is a multiple of 16 here: see makecontext */
    "    ud2\n"
    ".size ps4_context_return, . - ps4_context_return\n");

void makecontext(ucontext_t* context, void (*function)(void), int argc, ...)
{
    if (!context || !context->uc_stack.ss_sp || context->uc_stack.ss_size < 256) return;
    long args[6] = { 0, 0, 0, 0, 0, 0 };
    va_list list;
    va_start(list, argc);
    /* int arguments, as POSIX has them; more than six would go on the stack,
     * and nothing here asks for that. */
    for (int i = 0; i < argc && i < 6; i++) args[i] = (long)va_arg(list, int);
    va_end(list);

    /* The top of the stack, a multiple of 16, with the return address below
     * it: the function then finds %rsp where a call would have left it. */
    uint64_t* sp = (uint64_t*)(((uintptr_t)context->uc_stack.ss_sp + context->uc_stack.ss_size) & ~(uintptr_t)15);
    *--sp = (uint64_t)(uintptr_t)ps4_context_return;

    mcontext_t* m = &context->uc_mcontext;
    m->mc_rdi = args[0]; m->mc_rsi = args[1]; m->mc_rdx = args[2];
    m->mc_rcx = args[3]; m->mc_r8  = args[4]; m->mc_r9  = args[5];
    m->mc_rbx = (long)(uintptr_t)context;
    m->mc_rbp = 0;
    m->mc_rsp = (long)(uintptr_t)sp;
    m->mc_rip = (long)(uintptr_t)function;
}

#else
typedef int ps3recomp_ps4_ucontext_unused;
#endif /* __ORBIS__ */

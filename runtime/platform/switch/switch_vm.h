/*
 * ps3recomp - guest memory on Nintendo Switch homebrew: committing without
 * faults
 *
 * The shared console layer (runtime/platform/host_console.h, console_vm.c)
 * gives the Switch the desktop's model: a guest address space is a
 * reservation, and a page of it is committed when it is first touched, by
 * the fault handler of whoever reserved it. On a console that is what
 * happens here too: a data abort is handed back to the program
 * (switch_fault.S) and reaches the vectored handlers.
 *
 * An emulator ends the program at the abort instead. So there -- and by
 * default, until the fault path has been proven on hardware
 * (PS3_SWITCH_FAULTS=1 selects it) -- nothing may touch a page that is still
 * reserved, and pages are committed explicitly, by whoever is about to touch
 * them first:
 *
 *   - VirtualAlloc(MEM_COMMIT), vm_commit and mprotect, which is every place
 *     the runtime hands the guest memory;
 *   - the lifted code's slow accessors (ps3_switch_vm_demand, from vm_oob in
 *     runtime/ppu/ppu_loader.cpp): the page table the inline accessors test
 *     (g_ppu_vm_page) marks an uncommitted 64 KiB page as "take the
 *     function", so a first touch by guest code commits the page too;
 *   - the HLE's accessors (ps3_switch_vm_touch, from vm_translate in
 *     runtime/ppu/ppu_memory.h);
 *   - vm_commit_reserved from host code that writes guest memory through a
 *     pointer of its own before anything else has (the loader's segments).
 *
 * This is the one thing of the Switch the console interface has no word
 * for; the rest of it is in switch_host.c behind host_console.h.
 *
 * In this mode a commit unit that is mapped is accessible throughout: where
 * console_vm.c maps a unit to commit part of it and wants the rest left
 * inaccessible (so that it faults), the rest is left open, since no fault
 * could ever commit it. The unit, 64 KiB, is the lifted code's page.
 */
#ifndef PS3RECOMP_SWITCH_VM_H
#define PS3RECOMP_SWITCH_VM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 1 when the process can commit guest memory at all: an installed title
 * whose NPDM grants svcMapPhysicalMemory and a system resource size. 0 for a
 * program started by the Homebrew Menu's loader. */
int   ps3_switch_vm_available(void);

/* 1 when faults commit pages (PS3_SWITCH_FAULTS=1), 0 when commits are
 * explicit. Fixed at the first call. */
int   ps3_switch_vm_fault_mode(void);

/* The lifted code's slow path (vm_oob), for guest [ea, ea+n) of vm_base's
 * reservation: commit the units under it that are still reserved. Returns 1
 * when units have been committed -- here or by anyone else -- since it last
 * said so: the caller's page table then has pages to open. */
int   ps3_switch_vm_demand(uint32_t ea, uint32_t n);
/* 1 when the 64 KiB guest page `page` is committed, or the mode is
 * fault-driven (every page is then as good as committed). */
int   ps3_switch_vm_page_ready(uint32_t page);

/* Host code about to read or write guest address `ea` through a pointer of
 * its own: one test of the unit's bit, and a commit the first time. Nothing
 * in the fault mode. It covers the unit `ea` is in; a caller that goes on
 * past the end of it commits the range itself (vm_commit_reserved). */
extern const uint64_t* g_ps3_switch_vm_map;
void  ps3_switch_vm_touch_slow(uint32_t ea);
static inline void ps3_switch_vm_touch(uint32_t ea)
{
    const uint64_t* m = g_ps3_switch_vm_map;
    if (__builtin_expect(m && !((m[ea >> 22] >> ((ea >> 16) & 63u)) & 1u), 0))
        ps3_switch_vm_touch_slow(ea);
}

/* From the exception entry, in the fault mode: a data abort at host address
 * `far`. 1 when it was a page of a reservation that was still reserved, and
 * is committed now (its whole unit): the access can run again. */
int   ps3_switch_vm_fault(uintptr_t far);

/* Guest memory committed now, and the kernel calls it took. */
void  ps3_switch_vm_stats(uint64_t* committed_bytes, uint64_t* commit_calls);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SWITCH_VM_H */

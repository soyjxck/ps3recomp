/*
 * ps3recomp - what ps4-kit reads of a PlayStation 4 title before main().
 *
 * One object a title (tools/ps4/title/ps4-title.cmake compiles it with the
 * title's values). The kit's heap is made by the first allocation, in a
 * static constructor, and its crash log and boot trace are opened then too:
 * neither can be set by a call from main.
 *
 *   PS4_TITLE_DATA_DIR   "/data/<name>": the kit's crash.log and
 *                        boot-trace.log, beside the title's own log and data
 *                        (ps3_console_data_dir)
 *   PS4_TITLE_TAG        the prefix of the kit's log lines
 *   PS4_TITLE_BIG_IMAGE  the heap from direct memory first. The system loads
 *                        a program into the title's flexible memory, a pool
 *                        of a few hundred MiB; a recompiled game's image
 *                        leaves next to nothing of it, and the kit's default
 *                        (the system's flexible pool, then the title's) would
 *                        find its first choice gone. Without it the kit's
 *                        default order stands.
 *   PS4_TITLE_FLEXIBLE_MB  the title's flexible memory, asked for in the
 *                        program's process parameters (its memory parameter's
 *                        flexibleMemorySize, as a retail game asks). Without
 *                        it the system's default holds (448 MiB by the
 *                        emulators' reading; ps4-kit's ports measured about
 *                        720 MiB on hardware). Not tried on a console: a value
 *                        the system does not accept may keep the title from
 *                        starting.
 */
#include "ps4_kit.h"
#include "ps4_kit_diag.h"

#include <stdint.h>

PS4_DIAG_DATA_DIR(PS4_TITLE_DATA_DIR);

#ifdef PS4_TITLE_FLEXIBLE_MB
/* Replaces the kit's start-up code's weak one (ps4_crt1.S, all pointers
 * null): its size, then the extended page table, the flexible memory size,
 * extended memory 1, the extended GPU page table and extended memory 2. */
static uint64_t s_flexible_bytes = (uint64_t)PS4_TITLE_FLEXIBLE_MB << 20;
__attribute__((used, aligned(8)))
uint64_t* const _sceKernelMemParam[6] = { (uint64_t*)(uintptr_t)0x30, 0, &s_flexible_bytes, 0, 0, 0 };
#endif

void ps4_kit_configure_heap(ps4_kit_heap_options* options)
{
    options->log_tag = PS4_TITLE_TAG;
#ifdef PS4_TITLE_BIG_IMAGE
    options->source_order = PS4_KIT_HEAP_DIRECT_FIRST;
    /* 512 MiB to begin with: a direct mapping takes all of its size from the
     * 4.5 GiB at once, used or not, and the guest's memory and the GPU's come
     * out of the same pool. The kit adds overflow heaps when it fills. */
    options->direct_max = (size_t)512 << 20;
#endif
}

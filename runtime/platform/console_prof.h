/*
 * ps3recomp - a sampling profiler for a games console (console_prof.c).
 *
 * A console has no profiler a title can be run under, so the title samples
 * itself. It is off unless the data folder holds a file prof.txt when the
 * first frame is shown:
 *
 *   ms=2        sample every so many milliseconds
 *   window=20   write prof_01.txt, prof_02.txt... every so many seconds
 *   ab=0        N: every N seconds the two busiest threads get a core each and
 *               the others are kept off those two cores, or not, in turn; the
 *               frame times of both are in the windows
 *
 * tools/console_prof.py names what is in the windows.
 */
#ifndef PS3RECOMP_CONSOLE_PROF_H
#define PS3RECOMP_CONSOLE_PROF_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Every thread of the runtime, as it starts and ends (console_threads.c). */
void ps3_console_prof_thread_start(void* start);
void ps3_console_prof_thread_end(void);
/* Once a frame, on the thread that presents. */
void ps3_console_prof_frame(void);

/* What is left of the memory the C library's heap comes out of, and how much
 * of it there is; 0 and 0 where that is not a budget of its own
 * (console_prof.c, which a console overrides). */
void ps3_console_heap_budget(size_t* left, size_t* all);

#ifdef __cplusplus
}
#endif
#endif

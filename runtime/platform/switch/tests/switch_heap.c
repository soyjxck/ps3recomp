/*
 * ps3recomp - a Switch title's heap
 *
 * libnx takes the heap whole when the process starts: all of its memory
 * unless __nx_heap_size says less. Here it must say less, because guest
 * memory is not heap: it is what the kernel still has to map
 * (svcMapPhysicalMemory, runtime/platform/switch/switch_host.c). The heap
 * holds what malloc gives -- every thread's stack among it. The symbol has
 * to be the program's own; ps3_switch_program adds this file to each title
 * with its PS3_SWITCH_HEAP_MB.
 */
#if defined(__SWITCH__)

#include <stddef.h>

#ifndef PS3_SWITCH_HEAP_MB
#define PS3_SWITCH_HEAP_MB 256
#endif

size_t __nx_heap_size = (size_t)PS3_SWITCH_HEAP_MB << 20;

#else
typedef int ps3recomp_switch_heap_unused;
#endif /* __SWITCH__ */

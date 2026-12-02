/*
 * ps3recomp - thread creation on a games console.
 *
 * Included before everything else in every file of a console build (the
 * build passes it with -include), so that each pthread_create in the runtime
 * and in a port goes through one function, console_threads.c's. A desktop
 * backs a thread's stack as it is touched, which is why this code asks for
 * 256 MB for a guest thread without a thought; a console finds a stack at
 * once, out of a pool that can be small, and may start a thread in a
 * floating-point state the lifted code does not expect. The one function
 * cuts the request to what the console allows, has the console place the
 * stack where it has the memory, and sets the thread's state before its
 * routine runs.
 */
#ifndef PS3RECOMP_CONSOLE_THREADS_H
#define PS3RECOMP_CONSOLE_THREADS_H

#if !defined(__ASSEMBLER__)
#include "host_console.h"
#endif

#if defined(PS3RECOMP_HOST_CONSOLE) && !defined(__ASSEMBLER__)

#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif
int ps3_console_pthread_create(pthread_t* thread, const pthread_attr_t* attributes,
                               void* (*start)(void*), void* argument);
#ifdef __cplusplus
}
#endif

#ifndef PS3RECOMP_CONSOLE_THREADS_IMPLEMENTATION
#define pthread_create ps3_console_pthread_create
#endif

#endif /* PS3RECOMP_HOST_CONSOLE */
#endif /* PS3RECOMP_CONSOLE_THREADS_H */

/*
 * ps3recomp - <sys/mman.h> for Nintendo Switch homebrew (devkitA64 + libnx)
 *
 * newlib has no mmap. The runtime wants it for three things: the guest's
 * 4 GB address window (a huge PROT_NONE or MAP_NORESERVE mapping whose pages
 * are opened later), small anonymous mappings (fiber stacks), and mprotect
 * over both. runtime/platform/switch/switch_vm.c implements exactly those
 * over the kernel's own calls; see switch_vm.h for the model.
 */
#ifndef PS3RECOMP_SWITCH_SYS_MMAN_H
#define PS3RECOMP_SWITCH_SYS_MMAN_H

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PROT_NONE     0x0
#define PROT_READ     0x1
#define PROT_WRITE    0x2
#define PROT_EXEC     0x4

#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20
#define MAP_ANON      MAP_ANONYMOUS
#define MAP_NORESERVE 0x4000

#define MAP_FAILED    ((void*)-1)

#define MADV_NORMAL     0
#define MADV_RANDOM     1
#define MADV_SEQUENTIAL 2
#define MADV_WILLNEED   3
#define MADV_DONTNEED   4

void* mmap(void* addr, size_t length, int prot, int flags, int fd, off_t offset);
int   munmap(void* addr, size_t length);
int   mprotect(void* addr, size_t length, int prot);
int   madvise(void* addr, size_t length, int advice);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SWITCH_SYS_MMAN_H */

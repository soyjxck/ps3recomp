/*
 * ps3recomp - the PlayStation 4 system calls the files of this folder use.
 *
 * Declared here by hand, under names of our own bound to the system's
 * symbols. The toolchain is OpenOrbis, whose headers give some of these
 * other prototypes or none, and a declaration that shares no name with
 * theirs cannot clash with them. What is listed is what libkernel,
 * libSceUserService, libScePad, libSceAudioOut and libSceSystemService
 * export. The PlayStation 5 has every one of these under the same name
 * (runtime/platform/ps5 calls them): the two folders differ in what the
 * consoles do, not in what the calls are named.
 */
#ifndef PS3RECOMP_PS4_SYS_H
#define PS3RECOMP_PS4_SYS_H

#if defined(__ORBIS__) || defined(__OPENORBIS__)

#include <stddef.h>
#include <stdint.h>

#define PS4_SYM(name) __asm__(#name)

/* --- libkernel: memory ------------------------------------------------------- */
#define PS4_PAGE             ((size_t)0x4000)   /* 16 KiB */
#define PS4_PROT_CPU_READ    0x01
#define PS4_PROT_CPU_WRITE   0x02
#define PS4_PROT_CPU_EXEC    0x04
#define PS4_MAP_FIXED        0x0010
#define PS4_MEMORY_WB_ONION  0                  /* ordinary write-back memory */

int32_t ps4_reserve_virtual_range(void** addr, size_t len, int32_t flags, size_t alignment)
            PS4_SYM(sceKernelReserveVirtualRange);
int32_t ps4_allocate_direct_memory(int64_t search_start, int64_t search_end, size_t len, size_t alignment,
                                   int32_t memory_type, int64_t* start_out)
            PS4_SYM(sceKernelAllocateDirectMemory);
int32_t ps4_map_direct_memory(void** addr, size_t len, int32_t prot, int32_t flags, int64_t start,
                              size_t alignment)
            PS4_SYM(sceKernelMapDirectMemory);
int32_t ps4_release_direct_memory(int64_t start, size_t len) PS4_SYM(sceKernelReleaseDirectMemory);
size_t  ps4_direct_memory_size(void) PS4_SYM(sceKernelGetDirectMemorySize);
/* What is left of the title's flexible memory (its program's image, small
 * stacks and anonymous mappings come out of it). */
int32_t ps4_available_flexible_memory_size(size_t* size) PS4_SYM(sceKernelAvailableFlexibleMemorySize);
int32_t ps4_munmap(void* addr, size_t len) PS4_SYM(sceKernelMunmap);
int32_t ps4_mprotect(const void* addr, size_t len, int32_t prot) PS4_SYM(sceKernelMprotect);
int32_t ps4_query_memory_protection(void* addr, void** start, void** end, uint32_t* prot)
            PS4_SYM(sceKernelQueryMemoryProtection);

/* --- libkernel: the rest ----------------------------------------------------- */
int32_t ps4_debug_out_text(int32_t channel, const char* format, ...) PS4_SYM(sceKernelDebugOutText);
int32_t ps4_usleep(uint32_t microseconds) PS4_SYM(sceKernelUsleep);

/* --- libSceUserService ------------------------------------------------------- */
#define PS4_USER_ID_SYSTEM 0xFF
int32_t ps4_user_service_initialize(const void* params) PS4_SYM(sceUserServiceInitialize);
int32_t ps4_user_service_get_initial_user(int32_t* user_id) PS4_SYM(sceUserServiceGetInitialUser);

/* --- libScePad --------------------------------------------------------------- */
int32_t ps4_pad_init(void) PS4_SYM(scePadInit);
int32_t ps4_pad_open(int32_t user_id, int32_t port_type, int32_t index, const void* params) PS4_SYM(scePadOpen);
int32_t ps4_pad_get_handle(int32_t user_id, int32_t port_type, int32_t index) PS4_SYM(scePadGetHandle);
int32_t ps4_pad_read_state(int32_t handle, void* sample) PS4_SYM(scePadReadState);
int32_t ps4_pad_set_vibration(int32_t handle, const void* motors) PS4_SYM(scePadSetVibration);

/* --- libSceAudioOut ---------------------------------------------------------- */
int32_t ps4_audio_out_init(void) PS4_SYM(sceAudioOutInit);
int32_t ps4_audio_out_open(int32_t user_id, int32_t port_type, int32_t index, uint32_t frames,
                           uint32_t sample_rate, uint32_t format) PS4_SYM(sceAudioOutOpen);
int32_t ps4_audio_out_close(int32_t port) PS4_SYM(sceAudioOutClose);
/* Blocks until the system has taken the block before this one. */
int32_t ps4_audio_out_output(int32_t port, const void* samples) PS4_SYM(sceAudioOutOutput);

#endif /* __ORBIS__ */
#endif /* PS3RECOMP_PS4_SYS_H */

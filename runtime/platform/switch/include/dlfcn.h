/*
 * ps3recomp - <dlfcn.h> for Nintendo Switch homebrew
 *
 * A homebrew program is one statically linked image: there is no dynamic
 * loader. The runtime's dlopen users are optional libraries looked up at run
 * time (the Vulkan loader, FFmpeg). Here a "library" is a name the program
 * registered with the symbols it linked in statically
 * (ps3_switch_dl_register, runtime/platform/switch/switch_posix.c), so those
 * call sites work unchanged when the library is part of the image and fail
 * the ordinary way -- dlopen returns NULL -- when it is not.
 */
#ifndef PS3RECOMP_SWITCH_DLFCN_H
#define PS3RECOMP_SWITCH_DLFCN_H

#ifdef __cplusplus
extern "C" {
#endif

#define RTLD_LAZY    0x0001
#define RTLD_NOW     0x0002
#define RTLD_LOCAL   0x0000
#define RTLD_GLOBAL  0x0100
#define RTLD_DEFAULT ((void*)0)
#define RTLD_NEXT    ((void*)-1)

typedef struct {
    const char* dli_fname;
    void*       dli_fbase;
    const char* dli_sname;
    void*       dli_saddr;
} Dl_info;

void*       dlopen(const char* name, int flags);
int         dlclose(void* handle);
void*       dlsym(void* handle, const char* symbol);
const char* dlerror(void);
int         dladdr(const void* addr, Dl_info* info);

/* Make `symbol` of the library whose file name contains `library` (the part
 * before any ".so", so "libvulkan" answers "libvulkan.so.1") resolve to
 * `address`. Call before the first dlopen of it. */
void ps3_switch_dl_register(const char* library, const char* symbol, void* address);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SWITCH_DLFCN_H */

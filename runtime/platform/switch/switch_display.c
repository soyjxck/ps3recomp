/*
 * ps3recomp - Nintendo Switch homebrew as the host: the display, for the
 * Vulkan engine (runtime/platform/host_console.h)
 *
 * The console has no Vulkan driver of its own. A homebrew title links one
 * into itself: Mesa's NVK built for the Switch, a static library whose entry
 * point is the driver's own vk_icdGetInstanceProcAddr, with no loader in
 * between. It is named weakly here, so a title built without the driver
 * links all the same and is told there is none.
 *
 * There is no window system either: the one display is reached through
 * VK_NN_vi_surface, as a surface over libnx's default window, which is a
 * layer of 1280x720 unless it is given other dimensions (the system scales
 * it to the screen, 1920x1080 docked). PS3_CONSOLE_MODE=<width>x<height>
 * asks for them, up to 1920x1080: it is the size of the swap chain, not of
 * what the engine renders, which its own scale decides.
 */
#if defined(__SWITCH__)

#include "../host_console.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <switch.h>

#if defined(PS3RECOMP_HAVE_VULKAN)
#define VK_USE_PLATFORM_VI_NN
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#else
/* A build with no Vulkan headers: the few names this file needs of them. */
typedef struct VkInstance_T* VkInstance;
typedef uint64_t VkSurfaceKHR;
typedef int VkResult;
typedef void (*PFN_vkVoidFunction)(void);
typedef struct VkViSurfaceCreateInfoNN {
    int         sType;
    const void* pNext;
    uint32_t    flags;
    void*       window;
} VkViSurfaceCreateInfoNN;
typedef VkResult (*PFN_vkCreateViSurfaceNN)(VkInstance, const VkViSurfaceCreateInfoNN*, const void*, VkSurfaceKHR*);
#define VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN 1000062000
#define VK_KHR_SURFACE_EXTENSION_NAME "VK_KHR_surface"
#define VK_NN_VI_SURFACE_EXTENSION_NAME "VK_NN_vi_surface"
#define VK_SUCCESS 0
#define VKAPI_ATTR
#define VKAPI_CALL
#endif

/* The driver's, when one is linked into the title. */
extern VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char* name)
    __attribute__((weak));

/* libnx's: the transfer memory nvdrv keeps the bookkeeping of every GPU
 * allocation (NvMap handle) in, 8 MB unless a program says otherwise before
 * the driver opens nvdrv. */
extern u32 __nx_nv_transfermem_size;

/* The draw-path fast paths of mesa-switch with nfsmw-nx's driver changes:
 * cheaper command emission, fewer constant-buffer rebinds, dynamic state by
 * dirty groups, the pipeline prefetch, and dynamic uniform buffers written to
 * the root table by differences (the draw engine's two constant buffers are
 * dynamic ones). Each leaves the same commands in the push buffer and checks
 * itself against the usual path (its first uses, then one in 1,024 or 4,096);
 * one that ever differs goes back to it for the session and says so on
 * stderr. With the UnleashedRecomp changes they run only for a program that
 * asks (pedido > 0; nfsmw-nx's own build runs them unless refused), through
 * two structures the driver exports, version 1: nvk_switch_dibujo (584
 * bytes, its five requests at offset 384, 40 bytes apart) and nvk_switch_set4
 * (the request at offset 4). Asked for unless PS3_SWITCH_NVK_FAST=0; the
 * driver's own NVK_SWITCH_DIBUJO=0 and NVK_SWITCH_DYN_UBO_DELTA=0 turn them
 * off as well. */
extern int32_t nvk_switch_dibujo[] __attribute__((weak));
extern int32_t nvk_switch_set4[] __attribute__((weak));
static void nvk_fast_paths(void)
{
    static int done;
    if (done) return;
    done = 1;
    const char* e = getenv("PS3_SWITCH_NVK_FAST");
    const int want = !(e && e[0] == '0');
    const int draw = nvk_switch_dibujo && nvk_switch_dibujo[0] == 1;
    const int set4 = nvk_switch_set4 && nvk_switch_set4[0] == 1;
    if (!nvk_switch_dibujo && !nvk_switch_set4) return;   /* a driver without them */
    /* (1 asks; 0 refuses, which nfsmw-nx's own build, that runs them for a
     * program that says nothing, needs to hear) */
    if (draw)
        for (int m = 0; m < 5; m++) nvk_switch_dibujo[(384 + 40 * m) / 4] = want;
    if (set4) nvk_switch_set4[1] = want;
    fprintf(stderr, "[display] NVK fast paths: %s (draw contract %s, set 4 contract %s)\n",
            want ? "requested" : "not requested (PS3_SWITCH_NVK_FAST=0)",
            draw ? "v1" : nvk_switch_dibujo ? "of another version" : "absent",
            set4 ? "v1" : nvk_switch_set4 ? "of another version" : "absent");
}

void* ps3_console_vk_loader(void)
{
    if (!&vk_icdGetInstanceProcAddr) return NULL;
    /* The drivers read these when the instance and the device are made; a
     * variable already set (<title>.env) is left as it is.
     *  - nvk-switch (Mesa 25.0.7) offers the console's Maxwell, a GPU NVK is
     *    not conformant on, only where NVK_I_WANT_A_BROKEN_VULKAN_DRIVER is
     *    set (mesa-switch skips that check on the Switch).
     *  - Mesa's shader cache on disk stands down for the engine's pipeline
     *    cache, which holds the same binaries.
     *  - NVK_ZCULL (mesa-switch with the UnleashedRecomp changes): the
     *    direction of the hierarchical depth test. The game's depth tests
     *    are LEQUAL (every depth-tested pipeline of the shipped list), the
     *    LESS direction; "off" turns ZCULL off to compare. */
    setenv("NVK_I_WANT_A_BROKEN_VULKAN_DRIVER", "1", 0);
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
    setenv("NVK_ZCULL", "less", 0);
    /* PS3_SWITCH_NVMAP_MB: more of that transfer memory, for a driver that
     * runs out of it (nvdrv's LibnxNvidiaError_SharedMemoryTooSmall, 0x235C,
     * seen by nfsmw-nx at about 4,000 live allocations); libnx's otherwise. */
    const char* e = getenv("PS3_SWITCH_NVMAP_MB");
    const unsigned mb = e ? (unsigned)strtoul(e, NULL, 10) : 0;
    if (mb >= 8 && mb <= 256) {
        __nx_nv_transfermem_size = (u32)mb << 20;
        fprintf(stderr, "[display] nvdrv's transfer memory: %u MB (PS3_SWITCH_NVMAP_MB)\n", mb);
    }
    nvk_fast_paths();
    return (void*)vk_icdGetInstanceProcAddr;
}

int ps3_console_vk_instance_extensions(const char** names, int capacity)
{
    if (capacity < 2) return -1;
    names[0] = VK_KHR_SURFACE_EXTENSION_NAME;
    names[1] = VK_NN_VI_SURFACE_EXTENSION_NAME;
    return 2;
}

void ps3_console_display_size(uint32_t* width, uint32_t* height)
{
    unsigned w = 0, h = 0;
    const char* e = getenv("PS3_CONSOLE_MODE");
    *width = 1280; *height = 720;
    if (e && sscanf(e, "%ux%u", &w, &h) == 2 && w >= 320 && h >= 240 && w <= 1920 && h <= 1080) { *width = w; *height = h; }
}

int ps3_console_vk_create_surface(void* instance_handle, uint64_t* surface_out)
{
    const VkInstance instance = (VkInstance)instance_handle;
    if (!&vk_icdGetInstanceProcAddr) return -1;
    const PFN_vkCreateViSurfaceNN create =
        (PFN_vkCreateViSurfaceNN)vk_icdGetInstanceProcAddr(instance, "vkCreateViSurfaceNN");
    if (!create) { fprintf(stderr, "[display] the driver has no vkCreateViSurfaceNN\n"); return -1; }

    NWindow* window = nwindowGetDefault();
    uint32_t w, h;
    ps3_console_display_size(&w, &h);
    /* A window an earlier swap chain let go of (ps3_switch_window_release) has
     * its format at 0, where libnx's own start leaves ~0 (take the first
     * buffer's): _nwindowDisconnect zeroes it, and nwindowConfigureBuffer
     * then gives every buffer of the next swap chain format 0. */
    if (!window->slots_configured && window->format == 0) window->format = ~0u;
    const Result rc = nwindowSetDimensions(window, w, h);
    if (R_FAILED(rc)) fprintf(stderr, "[display] the window did not take %ux%u (0x%x)\n", (unsigned)w, (unsigned)h, (unsigned)rc);

    VkViSurfaceCreateInfoNN info;
    memset(&info, 0, sizeof info);
    info.sType = VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN;
    info.window = window;
    VkSurfaceKHR surface = 0;
    const VkResult r = create(instance, &info, NULL, &surface);
    if (r != VK_SUCCESS || !surface) { fprintf(stderr, "[display] vkCreateViSurfaceNN: %d\n", (int)r); return -1; }
    fprintf(stderr, "[display] %ux%u over the default window\n", (unsigned)w, (unsigned)h);
    *surface_out = (uint64_t)surface;
    return 0;
}

/* Before a swap chain on the default window is destroyed (the launcher's,
 * when the game's renderer is to have the display): the window lets go of its
 * buffers first. The driver's vkDestroySwapchainKHR (NVK for the Switch, Mesa
 * 25.0.7 as built by nvk-switch) frees the images and only then releases the
 * window, while the system's compositor may still be showing the last of
 * them; on a Switch OLED the title then ended a second or two later with no
 * crash report. Later Mesa ports release first ("the compositor may still
 * reference the last presented image", mesa-switch's wsi_common_switch.c).
 * Kept, the swap chain held the window, and the game's could not have it
 * (nwindowSetDimensions: 0xf59, LibnxError_AlreadyInitialized). The caller
 * has waited for the GPU and presents nothing more on that swap chain.
 *
 * mesa-switch's swap chain does it itself, in that order (a buffer still out
 * cancelled, the window released, then the images freed), and one that finds
 * the window already let go of cannot cancel into it: it takes the window for
 * one whose buffers it no longer knows and refuses it to every later swap
 * chain. With that driver (its Horizon backend's symbol is linked) this does
 * nothing. */
extern void nouveau_horizon_runtime_get(void) __attribute__((weak));   /* mesa-switch's */
void ps3_switch_window_release(void)
{
    if (&nouveau_horizon_runtime_get) return;
    NWindow* window = nwindowGetDefault();
    if (!nwindowIsValid(window) || !window->slots_configured) return;
    const Result rc = nwindowReleaseBuffers(window);
    /* a few frames for the compositor to take the layer's last buffer off the screen */
    svcSleepThread(50000000);
    fprintf(stderr, "[display] the window let go of its buffers%s (0x%x)\n", R_SUCCEEDED(rc) ? "" : ": FAILED",
            (unsigned)rc);
}

#else
typedef int ps3recomp_switch_display_unused;
#endif /* __SWITCH__ */

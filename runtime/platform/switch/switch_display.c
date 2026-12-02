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

void* ps3_console_vk_loader(void)
{
    if (!&vk_icdGetInstanceProcAddr) return NULL;
    /* NVK offers a GPU it is not conformant on -- the console's Maxwell is
     * one -- only where this is set, and names no device otherwise. Its own
     * shader cache on disk stands down for the engine's (a variable already
     * set is left as it is). */
    setenv("NVK_I_WANT_A_BROKEN_VULKAN_DRIVER", "1", 0);
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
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

#else
typedef int ps3recomp_switch_display_unused;
#endif /* __SWITCH__ */

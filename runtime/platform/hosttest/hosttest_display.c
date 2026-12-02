/*
 * ps3recomp - a console's rules on a Linux desktop: the display.
 *
 * A console has one display and no window. The stand-in is a surface with no
 * display behind it at all (VK_EXT_headless_surface), which the software
 * driver every Linux test machine has provides: frames are presented and
 * dropped. The loader is the system's, opened once.
 *
 * PS3_CONSOLE_MODE=<width>x<height> is the size, as on a console (default
 * 1920x1080).
 */
#if defined(PS3RECOMP_CONSOLE_HOSTTEST) && defined(PS3RECOMP_HAVE_VULKAN)

#include "../host_console.h"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static PFN_vkGetInstanceProcAddr s_loader;

void* ps3_console_vk_loader(void)
{
    if (!s_loader) {
        void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) { fprintf(stderr, "[display] libvulkan.so.1 not found: %s\n", dlerror()); return NULL; }
        s_loader = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    }
    return (void*)s_loader;
}

int ps3_console_vk_instance_extensions(const char** names, int capacity)
{
    if (capacity < 2) return -1;
    names[0] = VK_KHR_SURFACE_EXTENSION_NAME;
    names[1] = VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME;
    return 2;
}

void ps3_console_display_size(uint32_t* width, uint32_t* height)
{
    unsigned w = 0, h = 0;
    const char* e = getenv("PS3_CONSOLE_MODE");
    *width = 1920; *height = 1080;
    if (e && sscanf(e, "%ux%u", &w, &h) == 2 && w >= 320 && h >= 240) { *width = w; *height = h; }
}

int ps3_console_vk_create_surface(void* instance_handle, uint64_t* surface_out)
{
    const VkInstance instance = (VkInstance)instance_handle;
    if (!ps3_console_vk_loader()) return -1;
    const PFN_vkCreateHeadlessSurfaceEXT create =
        (PFN_vkCreateHeadlessSurfaceEXT)s_loader(instance, "vkCreateHeadlessSurfaceEXT");
    if (!create) { fprintf(stderr, "[display] the driver has no vkCreateHeadlessSurfaceEXT\n"); return -1; }
    VkHeadlessSurfaceCreateInfoEXT info;
    memset(&info, 0, sizeof info);
    info.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    const VkResult r = create(instance, &info, NULL, &surface);
    if (r != VK_SUCCESS || !surface) { fprintf(stderr, "[display] vkCreateHeadlessSurfaceEXT: %d\n", (int)r); return -1; }
    *surface_out = (uint64_t)surface;
    return 0;
}

#else
typedef int ps3recomp_hosttest_display_unused;
#endif /* PS3RECOMP_CONSOLE_HOSTTEST && PS3RECOMP_HAVE_VULKAN */

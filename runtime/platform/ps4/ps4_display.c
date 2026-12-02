/*
 * ps3recomp - the PlayStation 4 as the host: the display.
 *
 * The Vulkan driver is Mesa's RADV as ps4-kit builds it for the console's
 * GPU, linked into the title whole. It has no window system code of its own:
 * the kit's presenter (gpu/ps4_vk_wsi.cpp, linked by ps4_kit_link_mesa) puts
 * VK_EXT_headless_surface and VK_KHR_swapchain on top of it and shows a
 * swapchain's images through VideoOut. Every Vulkan entry point is therefore
 * taken from the presenter's vkGetInstanceProcAddr, not the driver's.
 *
 * What the engine has to live with, from the presenter's own notes: one
 * output of 1920x1080 (the system scales it for a 720p television), in
 * R8G8B8A8_UNORM or B8G8R8A8_UNORM; binary semaphores are dropped from every
 * submit (there is one queue, in order); the first flip takes the system's
 * splash screen away. The PlayStation 5's display is another thing
 * altogether (VK_KHR_display in the driver itself, ps5/ps5_display.c).
 */
#if (defined(__ORBIS__) || defined(__OPENORBIS__)) && defined(PS3RECOMP_HAVE_VULKAN)

#include "../host_console.h"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

/* ps4-kit, gpu/ps4_vk_wsi.h: its C entry point. */
void* ps4kit_vk_get_instance_proc_addr(void);

void* ps3_console_vk_loader(void) { return ps4kit_vk_get_instance_proc_addr(); }

int ps3_console_vk_instance_extensions(const char** names, int capacity)
{
    if (capacity < 2) return -1;
    names[0] = VK_KHR_SURFACE_EXTENSION_NAME;
    names[1] = VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME;
    return 2;
}

void ps3_console_display_size(uint32_t* width, uint32_t* height)
{
    *width = 1920;
    *height = 1080;
}

int ps3_console_vk_create_surface(void* instance, uint64_t* surface)
{
    *surface = 0;
    const PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)ps4kit_vk_get_instance_proc_addr();
    if (!get) return -1;
    const PFN_vkCreateHeadlessSurfaceEXT create =
        (PFN_vkCreateHeadlessSurfaceEXT)get((VkInstance)instance, "vkCreateHeadlessSurfaceEXT");
    if (!create) return -2;
    VkHeadlessSurfaceCreateInfoEXT info;
    info.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
    info.pNext = NULL;
    info.flags = 0;
    VkSurfaceKHR made = VK_NULL_HANDLE;
    const VkResult result = create((VkInstance)instance, &info, NULL, &made);
    if (result != VK_SUCCESS) return (int)result;
    *surface = (uint64_t)made;
    return 0;
}

/* The shell sends a title no event it has to answer to stay alive. */
int ps3_console_pump(void) { return 0; }

/* The presenter's first flip hides the splash screen. */
void ps3_console_first_frame(void) { }

#else
typedef int ps3recomp_ps4_display_unused;
#endif /* __ORBIS__ */

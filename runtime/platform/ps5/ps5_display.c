/*
 * ps3recomp - the PlayStation 5 as the host: the display, for the Vulkan engine.
 *
 * The driver is RADV, built for the console and linked into the title: there
 * is no loader, and every command comes from the driver's own
 * vk_icdGetInstanceProcAddr. There is no window system either: the console's
 * one display is reached through VK_KHR_display, as a plane surface the size
 * of one of its modes (3840x2160, 2560x1440 or 1920x1080, which the console
 * scales to the screen; 59.94 Hz, and 119.88 Hz where the title's param.json
 * declares it and the display takes it). The modes come largest first, each
 * size's fast mode before its 59.94 Hz one.
 *
 * PS3_CONSOLE_MODE=<width>x<height>[@<hertz>] picks the mode (default
 * 1920x1080@60): it is the size of the swap chain, not of what the engine
 * renders, which its own scale decides.
 */
#if defined(__PROSPERO__) && defined(PS3RECOMP_HAVE_VULKAN)

#include "../host_console.h"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char* name);

static uint32_t s_mode_w, s_mode_h, s_mode_mhz;

/* What was asked for, until the surface says what the display gave. */
static void display_wanted(uint32_t* w, uint32_t* h, uint32_t* mhz)
{
    unsigned ww = 0, wh = 0, hz = 0;
    const char* e = getenv("PS3_CONSOLE_MODE");
    *w = 1920; *h = 1080; *mhz = 60000;
    if (e && sscanf(e, "%ux%u@%u", &ww, &wh, &hz) >= 2 && ww >= 640 && wh >= 360) {
        *w = ww; *h = wh;
        if (hz >= 24 && hz <= 240) *mhz = hz * 1000u;
    }
}

void* ps3_console_vk_loader(void) { return (void*)vk_icdGetInstanceProcAddr; }

int ps3_console_vk_instance_extensions(const char** names, int capacity)
{
    if (capacity < 2) return -1;
    names[0] = VK_KHR_SURFACE_EXTENSION_NAME;
    names[1] = VK_KHR_DISPLAY_EXTENSION_NAME;
    return 2;
}

void ps3_console_display_size(uint32_t* width, uint32_t* height)
{
    if (s_mode_w && s_mode_h) { *width = s_mode_w; *height = s_mode_h; return; }
    uint32_t mhz;
    display_wanted(width, height, &mhz);
}

int ps3_console_vk_create_surface(void* instance_handle, uint64_t* surface_out)
{
    const VkInstance instance = (VkInstance)instance_handle;
#define GET(name) const PFN_##name name = (PFN_##name)vk_icdGetInstanceProcAddr(instance, #name); \
                  if (!name) { fprintf(stderr, "[display] the driver has no " #name "\n"); return -1; }
    GET(vkEnumeratePhysicalDevices)
    GET(vkGetPhysicalDeviceDisplayPropertiesKHR)
    GET(vkGetDisplayModePropertiesKHR)
    GET(vkCreateDisplayPlaneSurfaceKHR)
#undef GET
    /* Which plane: asked where the driver answers, the first one where it does not. */
    const PFN_vkGetPhysicalDeviceDisplayPlanePropertiesKHR vkGetPhysicalDeviceDisplayPlanePropertiesKHR =
        (PFN_vkGetPhysicalDeviceDisplayPlanePropertiesKHR)vk_icdGetInstanceProcAddr(instance, "vkGetPhysicalDeviceDisplayPlanePropertiesKHR");
    const PFN_vkGetDisplayPlaneSupportedDisplaysKHR vkGetDisplayPlaneSupportedDisplaysKHR =
        (PFN_vkGetDisplayPlaneSupportedDisplaysKHR)vk_icdGetInstanceProcAddr(instance, "vkGetDisplayPlaneSupportedDisplaysKHR");

    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t n = 1;
    VkResult r = vkEnumeratePhysicalDevices(instance, &n, &phys);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0 || !phys) {
        fprintf(stderr, "[display] no physical device (%d)\n", (int)r);
        return -1;
    }

    VkDisplayPropertiesKHR display;
    n = 1;
    r = vkGetPhysicalDeviceDisplayPropertiesKHR(phys, &n, &display);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0) {
        fprintf(stderr, "[display] no display (%d)\n", (int)r);
        return -1;
    }

    VkDisplayModePropertiesKHR modes[32];
    n = 32;
    r = vkGetDisplayModePropertiesKHR(phys, display.display, &n, modes);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0) {
        fprintf(stderr, "[display] no display modes (%d)\n", (int)r);
        return -1;
    }
    /* The mode of the size asked for whose refresh is nearest; failing the
     * size, the smallest there is (the last: they come largest first). */
    uint32_t want_w, want_h, want_mhz;
    display_wanted(&want_w, &want_h, &want_mhz);
    int pick = -1;
    uint32_t best = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) {
        const VkDisplayModeParametersKHR* p = &modes[i].parameters;
        fprintf(stderr, "[display] mode %u: %ux%u at %u.%03u Hz\n", i, p->visibleRegion.width,
                p->visibleRegion.height, p->refreshRate / 1000u, p->refreshRate % 1000u);
        if (p->visibleRegion.width != want_w || p->visibleRegion.height != want_h) continue;
        const uint32_t d = p->refreshRate > want_mhz ? p->refreshRate - want_mhz : want_mhz - p->refreshRate;
        if (d < best) { best = d; pick = (int)i; }
    }
    if (pick < 0) pick = (int)n - 1;
    const VkDisplayModeParametersKHR mode = modes[pick].parameters;

    /* A plane that can show this display. */
    VkDisplayPlanePropertiesKHR planes[8];
    uint32_t plane_count = 0, plane = 0, stack_index = 0;
    memset(planes, 0, sizeof planes);
    if (vkGetPhysicalDeviceDisplayPlanePropertiesKHR) {
        plane_count = 8;
        r = vkGetPhysicalDeviceDisplayPlanePropertiesKHR(phys, &plane_count, planes);
        if (r != VK_SUCCESS && r != VK_INCOMPLETE) plane_count = 0;
    }
    for (uint32_t i = 0; vkGetDisplayPlaneSupportedDisplaysKHR && i < plane_count; i++) {
        VkDisplayKHR shown[4];
        uint32_t shown_count = 4;
        if (vkGetDisplayPlaneSupportedDisplaysKHR(phys, i, &shown_count, shown) < 0) continue;
        int ok = 0;
        for (uint32_t k = 0; k < shown_count && k < 4; k++) ok |= shown[k] == display.display;
        if (ok) { plane = i; break; }
    }
    if (plane < plane_count) stack_index = planes[plane].currentStackIndex;
    fprintf(stderr, "[display] %u planes; plane %u, stack index %u\n", plane_count, plane, stack_index);

    VkDisplaySurfaceCreateInfoKHR info;
    memset(&info, 0, sizeof info);
    info.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR;
    info.displayMode = modes[pick].displayMode;
    info.planeIndex = plane;
    info.planeStackIndex = stack_index;
    info.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    info.globalAlpha = 1.0f;
    info.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    info.imageExtent = mode.visibleRegion;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    r = vkCreateDisplayPlaneSurfaceKHR(instance, &info, NULL, &surface);
    if (r != VK_SUCCESS || !surface) {
        fprintf(stderr, "[display] vkCreateDisplayPlaneSurfaceKHR: %d\n", (int)r);
        return -1;
    }
    s_mode_w = mode.visibleRegion.width; s_mode_h = mode.visibleRegion.height; s_mode_mhz = mode.refreshRate;
    fprintf(stderr, "[display] %ux%u at %u.%03u Hz (mode %d of %u)\n", s_mode_w, s_mode_h,
            s_mode_mhz / 1000u, s_mode_mhz % 1000u, pick, n);
    *surface_out = (uint64_t)surface;
    return 0;
}

#else
typedef int ps3recomp_ps5_display_unused;
#endif /* __PROSPERO__ && PS3RECOMP_HAVE_VULKAN */

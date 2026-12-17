/*
 * ps3recomp - the register-file draw engine's Vulkan backend (Windows for now)
 *
 * rsx_draw_engine.c decodes the NV4097 register file and drives a backend
 * through rsx_draw_backend. This is that interface over Vulkan 1.3, written
 * against rsx_d3d12_engine.c: the same record stream, object table, staging
 * arena, submit bookkeeping and per-target internal-resolution rule, so the
 * two read side by side. What differs is only how the records are encoded.
 *
 * Shape:
 *   - bind_* calls accumulate into s_pending; draw/clear/snapshot/upload
 *     calls append an EngRecord. Nothing touches a command buffer until a
 *     submit.
 *   - Vertices, indices, constants and texture rows go into host-visible
 *     chunks, chained as a submit fills them (the "stage").
 *   - A submit records one command buffer on one of ENG_FRAMES slots. Draws
 *     into the same targets share a dynamic-rendering instance; anything that
 *     needs a layout change or a transfer ends it first. Barriers are
 *     conservative (all commands to all commands): correct first.
 *   - The records are encoded as they come, a batch at a time, on a thread of
 *     their own (the encoder), while the walker goes on; what is left is
 *     encoded at the submit, which waits for the encoder first.
 *   - Completion is a timeline semaphore (the D3D12 fence's twin).
 *   - Shaders: the decompilers' HLSL through glslang (rsx_shader_spirv.cpp),
 *     with the fixed binding plan in rsx_shader_spirv.h; one descriptor set,
 *     its two constant buffers dynamic uniform buffers into the stage. Sets
 *     are kept from frame to frame, by what is in them (eng_set_get).
 *   - vulkan-1.dll is loaded at run time: a machine without a Vulkan driver
 *     still runs D3D12.
 *   - D3D clip space is kept by a negative viewport height (Vulkan 1.1).
 *
 * Switches: RSX_BACKEND=vulkan selects it; RSX_VK_VALIDATION=1 turns the
 * Khronos validation layer on; RSX_SCALE, RSX_SCALE_MIN, RSX_DISPLAY,
 * RSX_WINDOW and RSX_VSYNC as the D3D12 backend (exclusive full screen is
 * borderless here); RSX_HDR and the rest of its settings as the D3D12
 * backend too (eng_read_hdr), in scRGB or, where the driver offers no scRGB,
 * HDR10. RSX_VK_STATS=<n>: every n presents (1: 60), the driver calls a frame
 * came to, by name, and the time spent encoding, submitting and waiting
 * (rsx_vulkan_stats.inc). RSX_VK_REBIND=1 sets everything on every draw and
 * writes a descriptor set for each change, as the engine once did.
 * RSX_VK_ENCODER=0: no encoder thread, all of it encoded at the submit, as
 * with MSAA, HDR or the scene-feedback switches below that look ahead.
 * RSX_UPSCALE=taa|fsr3 and RSX_UPSCALE_QUALITY: the scene drawn smaller than
 * the frame and rebuilt at its size by the engine's own accumulation or by
 * AMD's FSR 3.1, as on Direct3D 12 (rsx_vulkan_upscale.inc); =fsr or =sgsr2:
 * FSR 1.0 or Qualcomm's SGSR2 in the present path instead (rsx_vulkan_fsr.inc,
 * rsx_vulkan_sgsr2.inc). RSX_DYNRES=1 (rsx_dynres.h): the internal scale set
 * while the title runs.
 * RSX_DEPTH_DONT_CARE=1 only reports, once a second, what the depth stores
 * of a frame could have skipped; =2 skips them, but only when the records of
 * the same submit show a whole depth+stencil clear before anything reads the
 * image again (it turns the encoder thread off). Off by default.
 *
 * The scene-feedback copies (a draw that samples the target it draws into
 * samples a snapshot of it; Drakengard 3's Chapter 5 bosses ask for 200 to
 * 560 a frame) are not made: target and snapshot change images and the draws
 * in between are drawn again as copies of their pixels
 * (rsx_vulkan_snapshot_swap.inc). RSX_SNAP_INCR=0: copied whole each time.
 * The switches of the copies themselves, all off unless set to 1
 * (rsx_vulkan_snapshot_rect.inc, _channels.inc); those that look at vertices
 * turn the above off, and none applies with MSAA or HDR on:
 *   RSX_SNAPSHOT_DIRTY_RECTS      a later copy in a submit covers only what
 *                                 the draws since the last one could write
 *                                 (their scissors; the reviewed vertex
 *                                 program's own bounds)
 *   RSX_SNAPSHOT_BOUNDS_BOX       those bounds from the vertices' box first
 *   RSX_SNAPSHOT_ALPHA_REUSE      no copy for a reviewed soft-particle draw
 *                                 that reads the snapshot's alpha alone,
 *                                 while nothing has changed that alpha
 *   RSX_SNAPSHOT_READER_CULL      no copy for a draw wholly behind the eye
 *   RSX_SNAPSHOT_SCOPED_BARRIERS  the copy's dependencies on its two images
 *                                 only, not on everything before it
 *   RSX_SNAPSHOT_IMAGE_BARRIERS   image barriers' stages from their layouts
 *   RSX_SNAPSHOT_CPU_SHADOW       the stage keeps a CPU copy of what draws
 *                                 stage; on by itself with the three
 *                                 switches that look at vertices and
 *                                 constants (the first, third and fourth)
 * The reviewed programs are three of Drakengard 3's particle programs, known
 * by the text the translator makes of them (eng_snap_vs_hash,
 * eng_snap_fp_kind): a change to that text turns the second to fourth off
 * without a word, so the log says once when one is met with a switch on.
 * To look: RSX_SNAPSHOT_STATS=1 (a line a second: copies asked, reused, in
 * part, whole), RSX_SNAPSHOT_CHANNEL_STATS=1 (copies and reuses a submit),
 * RSX_SNAPSHOT_FIND=<folder> (the particle pipelines, their programs' text).
 */
#if (defined(_WIN32) || defined(__linux__) || defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)) && defined(PS3RECOMP_HAVE_VULKAN)

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <io.h>
#elif defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
/* A games console (runtime/platform/host_console.h): no window but one
 * display in a mode, a driver that is linked in or loaded by the platform,
 * no keyboard and no mouse. The platform makes the surface; the rest of the
 * engine is the same. */
#include "win32_compat.h"
#include "host_console.h"
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <strings.h>
#include <unistd.h>
#define _stricmp strcasecmp
#define _access access
#define _strdup strdup
#define _aligned_free free
#else
/* Linux: the window is SDL3's (SDL_Vulkan_CreateSurface picks X11 or
 * Wayland), libvulkan.so.1 is opened at run time as vulkan-1.dll is on
 * Windows, and the Win32 locks and clocks come from the toolkit's shim. */
#include "win32_compat.h"
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#if defined(__ANDROID__)
#include <android/native_window.h>
#include <vulkan/vulkan_android.h>
#include <dirent.h>
#endif
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <dlfcn.h>
#include <pthread.h>
#include <strings.h>
#include <sys/resource.h>   /* the warm-up's threads under the game's (setpriority) */
#include <sys/syscall.h>
#include <unistd.h>
#define _stricmp strcasecmp
#define _access access
#define _strdup strdup
#define _aligned_free free   /* the draw engine's buffer_wrap blocks: posix_memalign off Windows */
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../runtime/platform/mingw_timespec_get.h"   /* timespec_get where the C library has none */

#include "rsx_draw_engine.h"
#include "rsx_depth_bias.h"
#include "rsx_vp_decompiler.h"   /* the point-size blocks of a vertex program's text */
#include "rsx_texture_layout.h"
#include "rsx_bc_decode.h"      /* BC textures on a GPU without them */
#include "rsx_dynres.h"         /* RSX_DYNRES: the scale, set while the title runs */
#include "rsx_shader_spirv.h"
#include "rsx_vulkan_engine.h"
#include "rsx_warmup.h"
#include "rsx_host_mouse.h"
#include "rsx_present_pace.h"
#include "rsx_present_passes.h"
#include "rsx_hdr_display.h"
#ifdef PS3RECOMP_VK_FSR3
#include "rsx_vulkan_fsr3.h"   /* RSX_UPSCALE=fsr3 (rsx_vulkan_upscale.inc) */
#endif

#define ENG_MAX_OBJECTS   4096
#define ENG_MAX_PIPES     8192
#define ENG_MAX_RECORDS   8192
#define ENG_MAX_VIEWS     256
#define ENG_MAX_MODULES   4096
#define ENG_MAX_SAMPLERS  256
#define ENG_MAX_BUFS      16384
#define ENG_ALIGN         256u
#define ENG_STAGE_MAX     (384u << 20)
#define ENG_STAGE_CHUNK   (16u << 20)
#define ENG_UBO_RANGE     16384u      /* both constant blocks; the stage keeps this much slack */
#define ENG_FRAMES        4
#define ENG_PARTS         16u         /* command buffers a submit may be handed over in (eng_split) */
#define ENG_INFLIGHT      2
#define ENG_QUERIES_PER_SLOT 16384u
#define ENG_VIS_SLOTS     16384u
#define ENG_MAX_REPORTS   4096
#define ENG_MAX_SUBMITS   16
#define ENG_STAGE_POOL    64
#define ENG_STAGE_GPU     16          /* chunks in the card's memory, at most */
#define ENG_STAGE_KEEP    8           /* chunks kept however long they go unused */
#define ENG_STAGE_IDLE    600u        /* submits a chunk beyond those is kept unused */
static VkFormat s_depth_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
#define ENG_DEPTH_FMT     s_depth_fmt

/* RSX_DEPTH_CLEAR_PASS: the depth targets made without TRANSFER_DST, their
 * clears done as depth attachments (a pass whose load clears, or a clear in
 * one) instead of vkCmdClearDepthStencilImage. Their only writes are then
 * depth-attachment writes, which is what NVK asks of a depth image before it
 * gives it a ZCULL plane (nvk_image.c: depth attachment and read-only uses,
 * optimal tiling): the GPU's hierarchical depth test, which throws hidden
 * pixels away before they are shaded and keeps what it learnt across passes.
 * This engine makes no copies into a depth target, so nothing else needs the
 * bit. On by default on the Switch (NVK), off elsewhere; 0 or 1 overrides. */
static int s_depth_clear_pass;
/* Windows AMD (amdvlk): depth images without hierarchical compression.
 * A scissored shadow-map clear goes through vkCmdClearAttachments, which
 * does not update that plane; the depth test then sees the previous tile,
 * so characters, the ground and props flicker with black spots, and a later
 * pass can fault the device (a submit that never finishes, then
 * VK_ERROR_DEVICE_LOST). 0 unless the device offers the control and the
 * vendor is AMD. RSX_AMD_PLAIN_DEPTH=0/1 overrides. */
static int s_amd_plain_depth;
/* AMD's D32 depth-bias unit is not 2^-24. When the device can force the
 * UNORM representation, polygon-offset units match Z24 (rsx_depth_bias.h).
 * AMD only: NVIDIA's own unit over [0.5, 1) already is. */
static int s_bias_unorm;
static VkImageUsageFlags eng_depth_usage(void)
{
    return VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
           (s_depth_clear_pass ? 0u : (VkImageUsageFlags)VK_IMAGE_USAGE_TRANSFER_DST_BIT);
}

/* ---- the loader ------------------------------------------------------------ */

/* The one entry point that names the window system: the Win32 surface on
 * Windows; on Linux SDL_Vulkan_CreateSurface makes it (X11 or Wayland). */
#ifdef _WIN32
#define VK_PLATFORM_SURFACE_FN(X) X(vkCreateWin32SurfaceKHR)
#else
#define VK_PLATFORM_SURFACE_FN(X)
#endif
#define VK_GLOBAL_FNS(X) \
    X(vkCreateInstance) X(vkEnumerateInstanceExtensionProperties) X(vkEnumerateInstanceLayerProperties) \
    X(vkEnumerateInstanceVersion)
#define VK_INSTANCE_FNS(X) \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceFormatProperties) X(vkCreateDevice) \
    X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties) \
    VK_PLATFORM_SURFACE_FN(X) X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)
#define VK_DEVICE_FNS(X) \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkQueueSubmit) X(vkQueueWaitIdle) \
    X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) \
    X(vkQueuePresentKHR) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkResetCommandPool) \
    X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCreateSemaphore) \
    X(vkDestroySemaphore) X(vkWaitSemaphores) X(vkGetSemaphoreCounterValue) X(vkAllocateMemory) \
    X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) X(vkCreateBuffer) X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkCreateImage) X(vkDestroyImage) \
    X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateSampler) X(vkDestroySampler) X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkCreateDescriptorSetLayout) \
    X(vkDestroyDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
    X(vkResetDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) \
    X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) X(vkCreatePipelineCache) \
    X(vkDestroyPipelineCache) X(vkGetPipelineCacheData) X(vkCreateQueryPool) X(vkDestroyQueryPool) \
    X(vkCreateRenderPass) X(vkDestroyRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) \
    X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) \
    X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) \
    X(vkCmdCopyImage) X(vkCmdCopyImageToBuffer) X(vkCmdBlitImage) X(vkCmdClearColorImage) \
    X(vkCmdClearDepthStencilImage) X(vkCmdClearAttachments) X(vkCmdBindPipeline) \
    X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdDraw) \
    X(vkCmdDrawIndexed) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetStencilReference) \
    X(vkCmdSetDepthBias) \
    X(vkCmdSetPrimitiveTopology) X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkCmdResetQueryPool) \
    X(vkCmdCopyQueryPoolResults) X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults) X(vkCmdCopyBuffer)

#ifdef _WIN32
static HMODULE s_vk_dll;
#else
static void* s_vk_dll;   /* libvulkan.so.1, or the custom driver's loader */
#endif
#if defined(__ANDROID__)
static int s_vk_custom;              /* the driver came from files/drivers/<name> */
static PFN_vkCreateAndroidSurfaceKHR s_vk_android_surface;
#endif
static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
#define VK_DECL(n) static PFN_##n n;
VK_GLOBAL_FNS(VK_DECL) VK_INSTANCE_FNS(VK_DECL) VK_DEVICE_FNS(VK_DECL)
static PFN_vkCreateDebugUtilsMessengerEXT vkCreateDebugUtilsMessengerEXT;
static PFN_vkDestroyDebugUtilsMessengerEXT vkDestroyDebugUtilsMessengerEXT;

#include "rsx_vulkan_stats.inc"

/* ---- internal resolution (as rsx_d3d12_engine.c) ---------------------------- */

static float s_scale = 1.0f;
/* "two sizes" (rsx_vulkan_upscale.inc): with an upscaler on, RSX_SCALE is
 * the frame's size (s_out_scale) and s_scale the scene's within it; s_split:
 * any of this is in effect; s_up_mode: the upscaler, as this engine has it. */
static float s_out_scale = 1.0f;
static int s_split, s_up_mode;
static int eng_object_motion_wanted(void);   /* rsx_vulkan_upscale.inc */
extern volatile int g_rsx_display_reload;   /* rsx_draw_engine.c */
extern float g_rsx_backend_scale;           /* rsx_draw_engine.c */
/* Colour and depth targets made without a seed, zeroed before anything else
 * in the next list (eng_encode_records). A D3D12 committed resource arrives
 * zeroed and the title relies on it: its 322x182 bloom targets have a
 * one-pixel border it never draws, which the blur passes then sample. Here
 * the memory is a recycled sub-allocation; its leftovers (NaNs, 59328.0)
 * spread through the blur into coloured blocks at the bottom-left of the
 * frame and a wrong top row -- the 'shadows' capture's 12 differing frames. */
static u32 s_clear_new[ENG_MAX_OBJECTS]; static u32 s_clear_new_n;
static void eng_clear_new(u32 handle) { if (handle && s_clear_new_n < ENG_MAX_OBJECTS) s_clear_new[s_clear_new_n++] = handle; }
/* Those the encoder makes (eng_fallback_depth): zeroed in the next list. */
static u32 s_clear_late[16]; static u32 s_clear_late_n;
static u32 s_scale_min = 64;
static u32 sc_dim(u32 v) { u32 r = (u32)((float)v * s_scale + 0.5f); return v && !r ? 1u : r; }
static u32 sc_pos(u32 v) { return (u32)((float)v * s_scale + 0.5f); }
static void sc_rect(u32* x, u32* y, u32* w, u32* h)
{
    const u32 x0 = sc_pos(*x), y0 = sc_pos(*y), x1 = sc_pos(*x + *w), y1 = sc_pos(*y + *h);
    *x = x0; *y = y0; *w = x1 - x0; *h = y1 - y0;
}
static int eng_scales(u32 w, u32 h) { return s_scale != 1.0f && w >= s_scale_min && h >= s_scale_min; }
static void eng_read_scale(void)
{
    const char* m = getenv("RSX_SCALE_MIN");
    if (m && *m) s_scale_min = (u32)atoi(m);
    const char* e = getenv("RSX_SCALE");
    s_scale = 1.0f;
    if (e && *e) {
        const float f = (float)atof(e);
        if (f >= 0.25f && f <= 8.0f) s_scale = f;
        else fprintf(stderr, "[RSX vulkan] RSX_SCALE=%s ignored (0.25 to 8)\n", e);
    }
    /* The frame's size, and the scene's within it (rsx_vulkan_upscale.inc):
     * the temporal upscalers this engine has -- its own accumulation (taa),
     * Qualcomm's SGSR2 (sgsr2, on Android), and FSR 3.1 where it is built in
     * (fsr3; xess and dlss, the Direct3D 12 engine's libraries, mean it too) --
     * or a scene fraction below 1 alone (RSX_UPSCALE_QUALITY), which the
     * composite enlarges. HDR wins: its highlight plane is the composite's own
     * size. FSR 1.0 runs in this engine's present path (rsx_vulkan_fsr.inc),
     * not in the record stream's upscaler: it keeps the scene where it is and
     * enlarges the frame at present, whole. */
    s_out_scale = s_scale;
    int asked = rsx_upscale_mode();
#ifndef __ANDROID__
    /* FSR 1.0 and SGSR2 have been tried on phones only:
     * elsewhere fsr stays off, as before them (the Direct3D 12 engine has its
     * own FSR 1.0), and sgsr2 too */
    if (asked == RSX_UPSCALE_FSR1 || asked == RSX_UPSCALE_SGSR2) {
        static int said;
        if (!said++)
            fprintf(stderr, "[RSX vulkan] RSX_UPSCALE: %s is Android's here; off\n",
                    asked == RSX_UPSCALE_FSR1 ? "FSR 1.0" : "SGSR2");
        asked = RSX_UPSCALE_OFF;
    }
#endif
    s_up_mode = asked;
    { static int said_mode = -1;
      const int present_up = asked == RSX_UPSCALE_FSR1;
      if (present_up) s_up_mode = RSX_UPSCALE_OFF;
      if (s_up_mode == RSX_UPSCALE_XESS || s_up_mode == RSX_UPSCALE_DLSS) s_up_mode = RSX_UPSCALE_FSR3;
#ifndef PS3RECOMP_VK_FSR3
      if (s_up_mode == RSX_UPSCALE_FSR3) s_up_mode = RSX_UPSCALE_TAA;
#endif
      if (asked != s_up_mode && !present_up && said_mode != asked) {
          said_mode = asked;
          fprintf(stderr, "[RSX vulkan] RSX_UPSCALE: %s here\n",
                  s_up_mode == RSX_UPSCALE_FSR3 ? "XeSS and DLSS are the Direct3D 12 engine's; FSR 3.1"
                  : "FSR 3.1 is not built in; the engine's own accumulation");
      }
    }
    const char* hdr = getenv("RSX_HDR");
    const int hdr_on = hdr && *hdr && hdr[0] != '0';
    const float frac = rsx_render_fraction();
    /* RSX_DYNRES: the controller's rung, an absolute scale, over the top
     * above (which stays the ladder's maximum). 0 when it is off. A step
     * remakes the targets, so it is not combined with an upscaler: dynamic
     * resolution alone is the combination the port offers. */
    const float d = rsx_dynres_scale();
    const int present_up = asked == RSX_UPSCALE_FSR1;
    s_scale = s_out_scale;
    s_split = 0;
    if (hdr_on) {
        /* The highlight plane is the composite's own size: no scene fraction
         * and no upscaler (the present path's included), as before. Dynamic
         * resolution still applies, as a plain scale of the frame. */
        if (s_up_mode != RSX_UPSCALE_OFF || (present_up && frac < 0.999f)) {
            static int said;
            if (!said++) fprintf(stderr, "[RSX vulkan] upscaling stays off while HDR is on (RSX_HDR)\n");
        }
        s_up_mode = RSX_UPSCALE_OFF;
        if (d > 0.0f) s_scale = d;
    } else if (d > 0.0f) {
        if (s_up_mode != RSX_UPSCALE_OFF) {
            static int said;
            if (!said++) fprintf(stderr, "[RSX vulkan] RSX_DYNRES is on: no upscaler (dynamic resolution alone)\n");
            s_up_mode = RSX_UPSCALE_OFF;
        }
        s_scale = d;
    } else if (frac < 0.999f || s_up_mode >= RSX_UPSCALE_TAA) {
        s_scale = s_out_scale * frac;
        /* The record stream's upscaler makes `out` from the scene, at the
         * frame's size; FSR 1.0 enlarges the frame at present, so for it
         * the scene is the frame and the two sizes stay one. */
        s_split = !present_up;
    }
    /* each surface's own motion (rsx_vulkan_upscale.inc, "object motion") */
    g_rsx_motion_on = s_split && s_up_mode >= RSX_UPSCALE_TAA && eng_object_motion_wanted();
}

/* ---- types ------------------------------------------------------------------ */

typedef enum { OBJ_NONE = 0, OBJ_TEXTURE, OBJ_COLOR, OBJ_DEPTH, OBJ_SNAPSHOT, OBJ_VIEW } EngObjKind;

/* A sub-allocation of a memory block. */
typedef struct { int block; VkDeviceSize off, size; } MemAlloc;

typedef struct {
    VkImage img;
    MemAlloc mem;
    VkImageView view;          /* sampled view: the crossbar, cube or 2D; depth aspect for a depth target */
    VkImageView att;           /* attachment view (identity; depth+stencil for a depth target) */
    EngObjKind kind;
    u32 alias;                 /* OBJ_VIEW: the surface it views */
    VkFormat fmt;
    u32 w, h, mips, faces;     /* host pixels */
    u32 gw, gh;                /* guest pixels */
    u32 vid;                   /* names `view` in a descriptor set's key: never used twice */
    u32 iid;                   /* names `img` (OBJ_VIEW: the image `view` is of): never used twice */
    VkImageLayout layout;      /* the owner's */
    int retired;
    VkComponentSwizzle sample_alpha; /* logical alpha's physical component for a view */
    /* OBJ_VIEW: its mapping, and its view of the other image its surface
     * changes places with (eng_view_follow). */
    VkComponentMapping map;
    VkImageView view2; u32 vid2, iid2;
    /* MSAA: the multisampled twin a 3D pass draws into (eng_ms_*), resolved
     * into this image at the end of every such pass. ms_stale: this image
     * was written another way, so the twin is refreshed before its next pass. */
    VkImage ms_img;
    MemAlloc ms_mem;
    VkImageView ms_att;
    VkImageLayout ms_layout;
    int ms_stale;
    /* A BC1-3 texture on a GPU without BC compression (s_has_bc): the image
     * is RGBA8 and each upload is decoded into it (1, 2 or 3; 0 otherwise). */
    int bc_src;
    /* Deferred whole-target clears (Opt E): folded into render_begin as
     * LOAD_OP_CLEAR, or flushed before any non-render-begin read/copy/blit. */
    u8 pend_clear_c;
    float pend_clear_rgba[4];
    u8 pend_clear_ds;
    u8 pend_clear_ds_flags;
    float pend_clear_d;
    u8 pend_clear_s;
    /* "two sizes" (rsx_vulkan_upscale.inc), set as the records are made. A
     * display buffer's frame-size image (`out`), and: disp, it has been
     * presented; out_draw, this frame's draws go to `out`; out_cur, `out`
     * holds the newest whole image; res_fresh, this image was drawn or
     * cleared since the last present; res_full, by a draw with every channel
     * enabled. A view's same view of its surface's `out` (view_out). is_out:
     * the object is such a frame-size image. */
    u32 out, view_out;
    u8 disp, out_draw, out_cur, res_fresh, res_full, is_out;
    /* A rescale (RSX_SCALE) gave it a new, empty image: 1 until something
     * draws into it. A present of one still 1 is a black frame. */
    u8 fresh;
} EngObj;

typedef struct {
    VkShaderModule vs, fs, fs1;           /* fs1: WPOS undivided (see eng_pso_for) */
    char* ps_plain;
    u8 fs_live;   /* fs reads the scale from fp_alpha.w (eng_fp_module_at): a rescale leaves it */
    VkPipeline pso[3], pso1[3];
    VkPipeline psoms[3]; int failedms[3];   /* the MSAA build (s_ms_n samples) */
    int failed[3], failed1[3];
    rsx_be_render_state rs;
    u32 nattr, stride, rt_count, layout_mask;
    VkFormat rt_fmt;
    u32 cube_mask;                         /* fragment units the program declares TextureCube */
    int no_depth;                          /* drawn without a depth attachment (the helpers) */
    int conservative;                      /* every pixel a primitive touches (eng_copy_pso) */
    int live;
    /* A fragment program whose text names rsx_hdr_plane writes the HDR
     * highlight plane at its second output (eng_hdr_plane_*): the build with
     * that second attachment, for a pass into one target while HDR is on. */
    int hdr_plane;
    int snapshot_linear_position; /* exact, reviewed DOD3 vertex program */
    int snapshot_alpha_kind; /* reviewed particle FP: readers 1/2, alpha-preserving writer 3 */
    VkPipeline psoh[3]; int failedh[3];
    u8 building[3], building1[3];          /* pso / pso1 being built by some thread (s_pipe_cond) */
    u16 copy_slot;                         /* its copy pipeline in s_cp, plus one (eng_copy_pso) */
    /* "two sizes": the build for a draw into a display buffer's frame-size
     * image, WPOS divided by the frame's scale (eng_pso_out). */
    VkShaderModule fs2; VkPipeline pso2[3]; int failed2[3];
    /* object motion (rsx_vulkan_upscale.inc): the vertex program's text (its
     * module's, kept while object motion is on), and the build that draws
     * the surface's own motion, per topology class (VEL_*). */
    const char* vs_text;
    VkPipeline vel_pso[3]; u8 vel_state[3];
} EngPipeline;

/* text: a vertex program's HLSL, kept while object motion is on (eng_module) */
typedef struct { u64 hash; VkShaderModule mod; int building; char* text; } EngModule;
typedef struct { u64 key; float bias; VkSampler smp; } EngSampler;
typedef struct { u32 surface, remap, format, view; } EngView;

typedef enum {
    ENG_REC_DRAW, ENG_REC_CLEAR_COLOR, ENG_REC_CLEAR_DS, ENG_REC_DEPTH_RESOLVE,
    ENG_REC_COLOR_COPY, ENG_REC_CLEAR_DS_RECT, ENG_REC_UPLOAD,
    /* "two sizes" and the temporal upscalers (rsx_vulkan_upscale.inc) */
    ENG_REC_RES_TO_OUT,         /* a display buffer (rt[0]) enlarged into its frame-size image (resolve_dst) */
    ENG_REC_UPSCALE,            /* the same by the upscaler, from this frame's scene, depth and motion */
    ENG_REC_VELOCITY            /* a draw again, into the surfaces' own motion (object motion) */
} EngRecKind;

typedef struct {
    EngRecKind kind;
    u32 rt[RSX_BE_MAX_COLOR_TARGETS];
    u32 nrt;
    u32 depth;
    u32 pipeline;
    rsx_topology topology;
    u32 vb_off, stride, vertex_count;
    u32 ib_off, index_count;
    u32 vs_cb_off, vs_cb_bytes;
    u32 ps_cb_off, ps_cb_bytes;
    u32 tex[RSX_BE_MAX_TEXTURES];
    int samp[RSX_BE_MAX_TEXTURES];
    u32 vtex[RSX_BE_MAX_VERTEX_TEXTURES];
    int vsamp[RSX_BE_MAX_VERTEX_TEXTURES];
    float vp[4];
    u32   sc[4];
    u32   stencil_ref;
    /* Polygon offset, in D32 units (rsx_depth_bias.h). Dynamic, like the
     * stencil reference: both 0 when the offset is off. */
    float depth_bias, depth_slope;
    float clear_rgba[4];
    u32   clear_flags;
    float clear_depth;
    u8    clear_stencil;
    u32   resolve_dst;
    u32   resolve_packed;
    u32   vis;
    u32   vbuf;
    u32   clear_rect[4];
    u32   up_off, up_layer, up_mip, up_w, up_h, up_row_texels, up_rows_texels;
    u32 bmask;         /* the units bound: bits 0..15 fragment, 16..19 vertex */
    u32 bind_seq;      /* another number whenever a unit's texture or sampler changed */
    /* object motion: this frame's vertex constants and the last frame's,
     * staged as one block (eng_bind_vs_constants_prev); vsp_bytes 0: none */
    u32 vsp_off, vsp_bytes;
    u8 view;           /* a draw of the title's view that writes depth (g_rsx_view_draw) */
    u8 eds_cull, eds_front, eds_depth_test, eds_depth_write, eds_depth_func;
} EngRecord;

typedef struct {
    VkBuffer buf; MemAlloc mem; u8* mapped;
    u8* cpu_copy;      /* optional cached CPU copy of eng_stage_copy writes */
    u32 cap;
    int gpu;          /* in the card's memory */
    u32 id;           /* names the buffer in a descriptor set's key: never used twice */
    u32 base, used;   /* in a chain: where it starts in the records' offsets, and its fill */
    u64 fence;        /* the submit that last used it */
    u32 seq;          /* and that submit's number */
    int in_use;       /* 1: handed to a submit that may still be running; 2: in the chain being built */
} EngStage;

typedef struct { u32 slot, index; } EngVisReport;
typedef struct {
    u64 fence;
    u32 q_slot, q_count;
    u32* q_vis;
    EngVisReport* reports; u32 n_reports;
    int waited;        /* a fence's: the walker waits for it */
    int live;
} EngSubmit;

/* rsx_vulkan_upscale.inc, as the records are made */
static void eng_two_draw(void);
static void eng_two_clear(void);
static void eng_two_release(u32 handle);
static void eng_vel_note(void);
static void eng_vel_pass_check(const EngRecord* r, int is_draw);
static float eng_mip_bias(void);

/* ---- state ------------------------------------------------------------------ */

typedef enum { DISP_WINDOWED = 0, DISP_BORDERLESS, DISP_FULLSCREEN } EngDisplayMode;
static EngDisplayMode s_display = DISP_WINDOWED;
static int s_active, s_headless, s_ready, s_vsync = 1;
#ifdef _WIN32
static HWND s_hwnd; static int s_window_closed;
#elif defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
static void* s_hwnd; static int s_window_closed;         /* no window: non-null once the display is taken */
#else
static SDL_Window* s_hwnd; static int s_window_closed;   /* the SDL window off Windows; the name kept */
#endif
static u32 s_width, s_height, s_win_w, s_win_h;

static VkInstance s_inst;
static VkDebugUtilsMessengerEXT s_dbg;
static VkPhysicalDevice s_phys;
static VkPhysicalDeviceProperties s_props;
static VkPhysicalDeviceMemoryProperties s_memprops;
static VkDevice s_dev;
static VkQueue s_queue; static u32 s_qfam;
static VkSurfaceKHR s_surface;
static VkSwapchainKHR s_swap;
static VkImage s_swap_img[8]; static u32 s_swap_n;
static VkImageView s_swap_view[8];   /* for the port's overlay (rsx_overlay_set) to draw into */
static VkFormat s_swap_fmt; static VkExtent2D s_swap_ext;
#if defined(__ANDROID__)   /* the chain left for the compositor to turn, and the window size it was made for (eng_swapchain_create) */
static int s_swap_unturned, s_swap_win_w, s_swap_win_h;
#endif
#if !defined(_WIN32) && !defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)
static int s_fg_resume;
#endif
#ifdef __ANDROID__
static int s_fg_turbo_pending;
__attribute__((weak)) void dod3_android_on_background(void);
__attribute__((weak)) void dod3_android_on_background(void) {}
__attribute__((weak)) void dod3_android_on_foreground(void);
__attribute__((weak)) void dod3_android_on_foreground(void) {}
__attribute__((weak)) void dod3_android_on_focus_gained(void);
__attribute__((weak)) void dod3_android_on_focus_gained(void) {}
#endif
/* The swap chain's surface: a new one is made beside the one in use, and the
 * old chain is handed over as oldSwapchain (on the same surface) or destroyed
 * after draining our timeline fences via fence_wait(s_fence_value)
 * (rsx_vulkan_encode.inc, eng_swapchain_create_ex). s_surface_lost and
 * s_chain_stale say which of the two a present has to remake; frames are
 * still rendered and submitted while they are set. */
static VkSurfaceKHR s_surface_new;
static int s_surface_lost, s_chain_stale;
static double s_surface_next_try;
static VkPipelineCache s_pipeline_cache;
static u32 s_pc_dirty;
static char s_pc_path[1100];
/* Pipeline cache reader-writer lock (SRWLOCK on Windows; pthread_rwlock_t on
 * POSIX/Android via win32_compat.h): shared around vkCreateGraphicsPipelines
 * and vkGetPipelineCacheData so warmup threads and background saves run in
 * parallel; exclusive around vkDestroyPipelineCache. */
static SRWLOCK s_pc_lock = SRWLOCK_INIT;
static VkImageLayout s_swap_layout[8];
static VkSemaphore s_sem_acq[ENG_FRAMES], s_sem_done[8];
static VkSemaphore s_timeline; static u64 s_fence_value;
static VkCommandPool s_pool[ENG_FRAMES]; static VkCommandBuffer s_cmdbuf[ENG_FRAMES][ENG_PARTS], s_precmd[ENG_FRAMES][ENG_PARTS]; static u64 s_slot_fence[ENG_FRAMES];
static VkCommandPool s_aux_pool; static VkCommandBuffer s_aux_cmd;
static VkQueryPool s_tspool[ENG_FRAMES];   /* RSX_VK_STATS: a submit's first and last timestamp */
static VkQueryPool s_qpool[ENG_FRAMES]; static VkBuffer s_qbuf[ENG_FRAMES]; static MemAlloc s_qmem[ENG_FRAMES]; static u64* s_qmap[ENG_FRAMES];
static VkDescriptorSetLayout s_dsl; static VkPipelineLayout s_pl;
static VkBuffer s_zero_buf; static MemAlloc s_zero_mem;
static VkPipeline s_depth_pso, s_depth_pack_pso;
static VkShaderModule s_helper_vs, s_helper_ps_depth, s_helper_ps_pack;
/* Pipelines are built by several threads at once (the draw engine's workers,
 * the walker for the odd one). s_pipe_lock guards the tables and what is in
 * them, s_mod_lock the shader modules; neither is held while a program is
 * translated or a pipeline compiled. Who meets a build in progress waits for
 * it on the condition. s_pipe_gen counts what makes a build in progress out
 * of date (a new internal resolution): it is thrown away and made again. */
static SRWLOCK s_pipe_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_pipe_cond = CONDITION_VARIABLE_INIT;
static SRWLOCK s_mod_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_mod_cond = CONDITION_VARIABLE_INIT;
static u32 s_pipe_gen;
static SRWLOCK s_mem_lock = SRWLOCK_INIT;
static SRWLOCK s_obj_lock = SRWLOCK_INIT;   /* an object's slot being taken: the walker and the encoder make them */
static int s_has_maint5, s_query_precise, s_has_conservative;
static int s_has_dyn_rendering = 1;
static int s_has_dyn_topo = 1;
static SRWLOCK s_rp_lock = SRWLOCK_INIT;
static int s_has_eds = 0;
static PFN_vkCmdSetCullMode s_vkCmdSetCullMode;
static PFN_vkCmdSetFrontFace s_vkCmdSetFrontFace;
static PFN_vkCmdSetDepthTestEnable s_vkCmdSetDepthTestEnable;
static PFN_vkCmdSetDepthWriteEnable s_vkCmdSetDepthWriteEnable;
static PFN_vkCmdSetDepthCompareOp s_vkCmdSetDepthCompareOp;
static int s_has_mirror_clamp = 0;
static int s_has_independent_blend = 0;
static int s_r32f_linear = 1, s_rgba32f_linear = 1;
static int s_low_vram = 0;

static VkCommandBuffer s_cmd; static u32 s_slot;
static EngObj s_obj[ENG_MAX_OBJECTS];
static u32 s_obj_count, s_obj_free[ENG_MAX_OBJECTS], s_obj_free_count;
static u32 s_null_tex, s_null_cube;
static EngPipeline s_pipe[ENG_MAX_PIPES]; static u32 s_pipe_count;
static EngModule s_mod[ENG_MAX_MODULES]; static u32 s_mod_count;
static EngSampler s_samp[ENG_MAX_SAMPLERS]; static u32 s_samp_count;
static VkSampler s_point_sampler, s_linear_sampler;
static u32 s_ms_n = 1;                      /* MSAA samples in use */
static VkShaderModule s_helper_ps_copy;     /* a target into its MSAA twin */
static VkPipeline s_fxaa_pso, s_area_pso;   /* rsx_present_passes.h */
static u32 s_aa_obj, s_area_obj;            /* their targets: frame-sized, window-sized */
int rsx_aa_mode(void);                      /* rsx_draw_engine.c */

/* ---- HDR output ----------------------------------------------------------------
 * RSX_HDR=1, as the D3D12 engine: where the display under the window has HDR
 * on (rsx_hdr_display.c), the swap chain is scRGB (FP16, linear light, the
 * sRGB primaries, 1.0 at 80 nits) -- or, where the driver offers no scRGB,
 * HDR10 (10 bits, the PQ curve, the BT.2020 primaries) -- and the present
 * pass (kPresentHdrHLSL) decodes the frame to linear light, scales it to the
 * paper white (RSX_HDR_WHITE=<nits>, else 203; RSX_HDR_WHITE=windows:
 * Windows' SDR white level for that display) and shows the HDR colour the
 * title's composite left in the plane (eng_hdr_plane_*) where the frame
 * still shows that pixel, rolled off toward the peak (RSX_HDR_PEAK=<nits>,
 * else the display's). RSX_HDR_HUE (0 to 1, default 0.5): how much of the
 * plane's own hue bright colours keep. RSX_HDR_GAMMA=srgb: the sRGB curve
 * instead of a 2.2 power; RSX_HDR_HIGHLIGHTS=0: no plane; RSX_HDR_DEBUG=1:
 * the plane shown. Read again when the settings page changes it (eng_display_reload);
 * Windows' HDR switch and the display under the window are checked as the
 * game runs (eng_hdr_poll). */
static int s_hdr_want;                          /* RSX_HDR */
static int s_hdr_on;                            /* the swap chain is HDR */
static int s_hdr_pq;                            /* ... HDR10 (else scRGB) */
static int s_has_hdr_metadata;                  /* VK_EXT_hdr_metadata */
static int s_hdr_force;                         /* the display's HDR changed: a new swap chain */
static float s_hdr_white_set, s_hdr_peak_set;   /* nits; 0 = the default (white) / the display's (peak);
                                                   white -1 = Windows' SDR white level */
static int s_hdr_srgb;                          /* RSX_HDR_GAMMA=srgb */
static int s_hdr_highlights = 1;                /* RSX_HDR_HIGHLIGHTS=0: no HDR plane */
static float s_hdr_hue = 0.5f;                  /* RSX_HDR_HUE */
static float s_hdr_sat = 1.0f, s_hdr_contrast = 1.0f;   /* RSX_HDR_SATURATION, RSX_HDR_CONTRAST */
static float s_hdr_white = 203.0f, s_hdr_peak = 1000.0f;   /* in use, nits */
static VkShaderModule s_present_hdr_ps;         /* kPresentHdrHLSL */
static VkPipeline s_present_hdr_pso;            /* ... into the swap chain's format (eng_hdr_pso) */
static u32 s_hdr_obj;                           /* its target: window-sized, in that format */
static VkBuffer s_hdr_cb; static MemAlloc s_hdr_cb_mem;   /* its constants: 256 bytes a frame slot */

static void eng_read_hdr(void)
{
    const char* e = getenv("RSX_HDR");
    s_hdr_want = e && *e && e[0] != '0';
    e = getenv("RSX_HDR_WHITE");
    s_hdr_white_set = e && !_stricmp(e, "windows") ? -1.0f : e && *e ? (float)atof(e) : 0.0f;
    e = getenv("RSX_HDR_PEAK");
    s_hdr_peak_set = e && *e ? (float)atof(e) : 0.0f;
    e = getenv("RSX_HDR_GAMMA");
    s_hdr_srgb = e && !_stricmp(e, "srgb");
    e = getenv("RSX_HDR_HIGHLIGHTS");
    s_hdr_highlights = !(e && e[0] == '0');
    e = getenv("RSX_HDR_HUE");
    s_hdr_hue = e && *e ? (float)atof(e) : 0.5f;
    s_hdr_hue = s_hdr_hue < 0.0f ? 0.0f : s_hdr_hue > 1.0f ? 1.0f : s_hdr_hue;
    e = getenv("RSX_HDR_SATURATION");
    s_hdr_sat = e && *e ? (float)atof(e) : 1.0f;
    s_hdr_sat = s_hdr_sat < 0.0f ? 0.0f : s_hdr_sat > 2.0f ? 2.0f : s_hdr_sat;
    e = getenv("RSX_HDR_CONTRAST");
    s_hdr_contrast = e && *e ? (float)atof(e) : 1.0f;
    s_hdr_contrast = s_hdr_contrast < 0.5f ? 0.5f : s_hdr_contrast > 2.0f ? 2.0f : s_hdr_contrast;
}

/* The paper white and the peak from the settings, else the defaults and the
 * display's. */
static void eng_hdr_levels(const rsx_hdr_display* d)
{
    s_hdr_white = s_hdr_white_set > 0.0f ? s_hdr_white_set
                : s_hdr_white_set < 0.0f && d->white > 0.0f ? d->white : 203.0f;
    s_hdr_peak = s_hdr_peak_set > 0.0f ? s_hdr_peak_set : d->peak > 0.0f ? d->peak : 1000.0f;
    if (s_hdr_peak < s_hdr_white) s_hdr_peak = s_hdr_white;   /* a paper white above the peak is the peak's */
}
static EngView s_view[ENG_MAX_VIEWS]; static u32 s_view_count;
static EngRecord s_rec[ENG_MAX_RECORDS]; static u32 s_rec_count, s_dropped;
static EngRecord s_pending;
static VkBuffer s_buf[ENG_MAX_BUFS]; static MemAlloc s_buf_mem[ENG_MAX_BUFS]; static u32 s_buf_bytes[ENG_MAX_BUFS], s_buf_cap[ENG_MAX_BUFS];
static u32 s_buf_count, s_buf_free[ENG_MAX_BUFS], s_buf_free_count; static u8 s_buf_retired[ENG_MAX_BUFS];
static u64 s_buf_retired_fence[ENG_MAX_BUFS];
static EngStage s_stage[ENG_STAGE_POOL];
static int s_chain[ENG_STAGE_POOL]; static u32 s_chain_n;   /* the chunks of the submit being built */
static u32 s_chain_enc;             /* ... as many as what is being encoded names */
static EngSubmit s_sub[ENG_MAX_SUBMITS];
/* Taken to look for a free record, to set one live, and to deliver: the walker
 * delivers, and so does the query fence's thread (eng_qa_main). */
static SRWLOCK s_sub_lock = SRWLOCK_INIT;
static u32 s_submit_seq;
static u32 s_vs_cb_seq = ~0u, s_vs_cb_off, s_vs_cb_bytes;
static u64 s_vis_count[ENG_VIS_SLOTS]; static u32 s_vis_next, s_vis_cur;
static EngVisReport s_vis_pending[ENG_MAX_REPORTS]; static u32 s_vis_npending;
static u32 s_q_vis[ENG_QUERIES_PER_SLOT]; static u32 s_q_used;
static u32 s_q_last[ENG_FRAMES];   /* the queries a slot's last submit used: reset before its next */
#define ENG_Q_SCALED 0x80000000u
#define ENG_Q_OUT    0x40000000u   /* a pass into a frame-size image ("two sizes"): counted at the frame's scale */
#define ENG_Q_MS_SHIFT 28          /* log2 of an MSAA pass's samples: its count is of samples */
#define ENG_Q_INDEX 0x0FFFFFFFu
static u32 s_fallback_depth[8]; static u32 s_fallback_n;
static u32 s_retired[ENG_MAX_OBJECTS]; static u32 s_retired_count; static u64 s_retired_fence[ENG_MAX_OBJECTS];

static u64 eng_q_count(u32 qv, u64 c)
{
    if ((qv & ENG_Q_SCALED) && s_scale != 1.0f) c = (u64)((double)c / ((double)s_scale * (double)s_scale) + 0.5);
    if ((qv & ENG_Q_OUT) && s_out_scale != 1.0f) c = (u64)((double)c / ((double)s_out_scale * (double)s_out_scale) + 0.5);
    { const u32 ms = (qv >> ENG_Q_MS_SHIFT) & 3u; if (ms) c = (c + (1u << ms) / 2) >> ms; }
    return c;
}

static u64 fnv1a64(const void* data, size_t n, u64 h)
{
    const u8* p = (const u8*)data;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

#define VKCHECK(call, what) do { VkResult _r = (call); if (_r != VK_SUCCESS) { \
    fprintf(stderr, "[rsx engine/vulkan] %s failed: %d\n", what, (int)_r); return -1; } } while (0)

/* ---- formats and state tables ------------------------------------------------ */

static VkFormat eng_vkfmt(rsx_be_format f)
{
    switch (f) {
    case RSX_BE_FMT_R8:              return VK_FORMAT_R8_UNORM;
    case RSX_BE_FMT_R8G8:            return VK_FORMAT_R8G8_UNORM;
    case RSX_BE_FMT_R8G8B8A8:        return VK_FORMAT_R8G8B8A8_UNORM;
    case RSX_BE_FMT_BC1:             return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case RSX_BE_FMT_BC2:             return VK_FORMAT_BC2_UNORM_BLOCK;
    case RSX_BE_FMT_BC3:             return VK_FORMAT_BC3_UNORM_BLOCK;
    case RSX_BE_FMT_R16:             return VK_FORMAT_R16_UNORM;
    case RSX_BE_FMT_R16G16:          return VK_FORMAT_R16G16_UNORM;
    case RSX_BE_FMT_R16G16F:         return VK_FORMAT_R16G16_SFLOAT;
    case RSX_BE_FMT_R16G16B16A16F:   return VK_FORMAT_R16G16B16A16_SFLOAT;
    case RSX_BE_FMT_R32F:            return VK_FORMAT_R32_SFLOAT;
    case RSX_BE_FMT_R32G32B32A32F:   return VK_FORMAT_R32G32B32A32_SFLOAT;
    default:                         return VK_FORMAT_R8_UNORM;
    }
}
static int fmt_is_bc(VkFormat f) { return f == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || f == VK_FORMAT_BC2_UNORM_BLOCK || f == VK_FORMAT_BC3_UNORM_BLOCK; }
/* The device samples BC1-3 (textureCompressionBC). Without it -- Arm's Mali,
 * most of Android's GPUs but Adreno -- a BC texture is made RGBA8 and its
 * uploads decoded on the CPU (rsx_bc_decode.h): four to eight times the
 * memory, the same picture. RSX_VK_NO_BC=1 decodes on any GPU (a test). */
static int s_has_bc = 1;
static u32 eng_bpp(VkFormat f)   /* bytes per texel, or per 4x4 block for BC */
{
    switch (f) {
    case VK_FORMAT_R8_UNORM: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_UNORM: return 2;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R32_SFLOAT: return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return 8;
    case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC3_UNORM_BLOCK: return 16;
    default: return 4;
    }
}

static VkComponentSwizzle swz(u8 s)
{
    switch (s) {
    case 0: return VK_COMPONENT_SWIZZLE_R;
    case 1: return VK_COMPONENT_SWIZZLE_G;
    case 2: return VK_COMPONENT_SWIZZLE_B;
    case 3: return VK_COMPONENT_SWIZZLE_A;
    case 4: return VK_COMPONENT_SWIZZLE_ZERO;
    default: return VK_COMPONENT_SWIZZLE_ONE;
    }
}
/* The crossbar's selectors arrive in A,R,G,B order (as eng_mapping in the
 * D3D12 backend). */
static VkComponentMapping eng_mapping(u32 remap, u32 rsx_fmt)
{
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_fmt & 0x9Fu, sel);
    VkComponentMapping m = { swz(sel[1]), swz(sel[2]), swz(sel[3]), swz(sel[0]) };
    return m;
}
static const VkComponentMapping k_identity = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                               VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };

static VkCompareOp gcm_cmp(u32 f)
{
    switch (f) {
    case 0x0200: return VK_COMPARE_OP_NEVER;
    case 0x0201: return VK_COMPARE_OP_LESS;
    case 0x0202: return VK_COMPARE_OP_EQUAL;
    case 0x0203: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 0x0204: return VK_COMPARE_OP_GREATER;
    case 0x0205: return VK_COMPARE_OP_NOT_EQUAL;
    case 0x0206: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default:     return VK_COMPARE_OP_ALWAYS;
    }
}
static VkBlendFactor gcm_blend_factor(u32 f, int alpha)
{
    switch (f & 0xFFFFu) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return alpha ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return alpha ? VK_BLEND_FACTOR_DST_ALPHA : VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: case 0x8003: return VK_BLEND_FACTOR_CONSTANT_COLOR;   /* as the D3D12 backend */
    case 0x8002: case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    default:     return VK_BLEND_FACTOR_ONE;
    }
}
static VkBlendOp gcm_blend_op(u32 e)
{
    switch (e & 0xFFFFu) {
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default:     return VK_BLEND_OP_ADD;
    }
}
static VkStencilOp gcm_stencil_op(u32 op)
{
    switch (op) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;
    }
}
static VkSamplerAddressMode gcm_wrap(u32 w)
{
    switch (w & 0xFu) {
    case 1:  return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case 6: case 7: case 8: return s_has_mirror_clamp ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}
static VkPrimitiveTopology topo_vk(rsx_topology t)
{
    switch (t) {
    case RSX_TOPOLOGY_POINTS:         return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case RSX_TOPOLOGY_LINES:          return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case RSX_TOPOLOGY_LINE_STRIP:     return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case RSX_TOPOLOGY_TRIANGLE_STRIP: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    default:                          return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}
static int topo_class(rsx_topology t)
{
    switch (t) {
    case RSX_TOPOLOGY_POINTS: return 0;
    case RSX_TOPOLOGY_LINES: case RSX_TOPOLOGY_LINE_STRIP: return 1;
    default: return 2;
    }
}

/* ---- memory ------------------------------------------------------------------ *
 * Blocks of device memory, sub-allocated first fit with a sorted free list.
 * Images and buffers never share a block (bufferImageGranularity); a request
 * over half a block gets one of its own. Host-visible blocks stay mapped. */

#define MEM_BLOCKS 512
typedef struct { VkDeviceSize off, size; } MemRange;
typedef struct {
    VkDeviceMemory mem; u32 type; int image; VkDeviceSize size; u8* mapped;
    MemRange* fr; u32 nfr, frcap;
    int dedicated;
} MemBlock;
static MemBlock s_blk[MEM_BLOCKS]; static u32 s_nblk;

static int mem_type(u32 bits, VkMemoryPropertyFlags want)
{
    for (u32 i = 0; i < s_memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (s_memprops.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

static int blk_take(MemBlock* b, VkDeviceSize size, VkDeviceSize align, VkDeviceSize* out)
{
    for (u32 i = 0; i < b->nfr; i++) {
        const VkDeviceSize start = (b->fr[i].off + align - 1) & ~(align - 1);
        const VkDeviceSize end = b->fr[i].off + b->fr[i].size;
        if (start + size > end) continue;
        const VkDeviceSize lead = start - b->fr[i].off, tail = end - (start + size);
        if (lead && tail) {   /* split in two */
            if (b->nfr == b->frcap) {
                b->frcap = b->frcap ? b->frcap * 2 : 16;
                b->fr = (MemRange*)realloc(b->fr, b->frcap * sizeof(MemRange));
            }
            memmove(&b->fr[i + 2], &b->fr[i + 1], (b->nfr - i - 1) * sizeof(MemRange));
            b->fr[i].size = lead;
            b->fr[i + 1].off = start + size; b->fr[i + 1].size = tail;
            b->nfr++;
        } else if (lead) { b->fr[i].size = lead; }
        else if (tail) { b->fr[i].off = start + size; b->fr[i].size = tail; }
        else { memmove(&b->fr[i], &b->fr[i + 1], (b->nfr - i - 1) * sizeof(MemRange)); b->nfr--; }
        *out = start;
        return 1;
    }
    return 0;
}

static void blk_give(MemBlock* b, VkDeviceSize off, VkDeviceSize size)
{
    u32 i = 0;
    while (i < b->nfr && b->fr[i].off < off) i++;
    if (b->nfr == b->frcap) {
        b->frcap = b->frcap ? b->frcap * 2 : 16;
        b->fr = (MemRange*)realloc(b->fr, b->frcap * sizeof(MemRange));
    }
    memmove(&b->fr[i + 1], &b->fr[i], (b->nfr - i) * sizeof(MemRange));
    b->fr[i].off = off; b->fr[i].size = size; b->nfr++;
    if (i + 1 < b->nfr && b->fr[i].off + b->fr[i].size == b->fr[i + 1].off) {
        b->fr[i].size += b->fr[i + 1].size;
        memmove(&b->fr[i + 1], &b->fr[i + 2], (b->nfr - i - 2) * sizeof(MemRange)); b->nfr--;
    }
    if (i > 0 && b->fr[i - 1].off + b->fr[i - 1].size == b->fr[i].off) {
        b->fr[i - 1].size += b->fr[i].size;
        memmove(&b->fr[i], &b->fr[i + 1], (b->nfr - i - 1) * sizeof(MemRange)); b->nfr--;
    }
}

#define HOST_MEM (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
#define GPU_MEM  (HOST_MEM | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)   /* the card's own, in the CPU's sight */
#define READ_MEM (HOST_MEM | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)    /* what the CPU reads */
static int mem_alloc(const VkMemoryRequirements* req, VkMemoryPropertyFlags want, int image, MemAlloc* out)
{
    int type = mem_type(req->memoryTypeBits, want);
    /* A driver for a GPU that shares the system's memory may name one memory
     * type for everything and not call it device-local (NVK on the Switch's
     * Tegra): what was wanted on the device goes where there is memory. */
    if (type < 0 && (want & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        type = mem_type(req->memoryTypeBits, want & ~(VkMemoryPropertyFlags)VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type < 0) {
        /* A driver whose memory types do not include what was asked: said once, with what it has. */
        static int said = 0;
        if (!said && ++said) {
            fprintf(stderr, "[rsx engine/vulkan] no memory type with properties 0x%x among types 0x%x; the device has:",
                    (unsigned)want, (unsigned)req->memoryTypeBits);
            for (u32 i = 0; i < s_memprops.memoryTypeCount; i++)
                fprintf(stderr, " %u:0x%x(heap %u)", i, (unsigned)s_memprops.memoryTypes[i].propertyFlags,
                        (unsigned)s_memprops.memoryTypes[i].heapIndex);
            fprintf(stderr, "\n");
        }
        return 0;
    }
    const int host = (want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    /* (what the CPU reads is little: query counts, a frame grabbed) */
    const VkDeviceSize bsize = (want & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? (VkDeviceSize)1 << 20
                             : host || !image ? (VkDeviceSize)(s_low_vram ? 16 : 64) << 20
                                              : (VkDeviceSize)(s_low_vram ? 64 : 256) << 20;
    AcquireSRWLockExclusive(&s_mem_lock);
    int ok = 0;
    if (req->size <= bsize / 2) {
        for (u32 b = 0; b < s_nblk && !ok; b++) {
            MemBlock* m = &s_blk[b];
            if (!m->mem || m->dedicated || m->type != (u32)type || m->image != image) continue;
            if (host && !m->mapped) continue;   /* (a device of one kind of memory: a block of copied buffers) */
            VkDeviceSize off;
            if (blk_take(m, req->size, req->alignment ? req->alignment : 1, &off)) {
                out->block = (int)b; out->off = off; out->size = req->size; ok = 1;
            }
        }
    }
    if (!ok) {
        u32 b;
        for (b = 0; b < s_nblk; b++) if (!s_blk[b].mem) break;
        if (b == s_nblk) { if (s_nblk >= MEM_BLOCKS) { ReleaseSRWLockExclusive(&s_mem_lock); return 0; } s_nblk++; }
        MemBlock* m = &s_blk[b];
        memset(m, 0, sizeof *m);
        const int dedicated = req->size > bsize / 2;
        VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        ai.allocationSize = dedicated ? req->size : bsize;
        ai.memoryTypeIndex = (u32)type;
        if (vkAllocateMemory(s_dev, &ai, NULL, &m->mem) != VK_SUCCESS) {
            m->mem = VK_NULL_HANDLE;
            ReleaseSRWLockExclusive(&s_mem_lock);
            static int n = 0;
            if (want != GPU_MEM && n < 8 && ++n)   /* (that one has another memory to turn to) */
                fprintf(stderr, "[rsx engine/vulkan] out of device memory (%llu bytes)\n", (unsigned long long)ai.allocationSize);
            return 0;
        }
        m->type = (u32)type; m->image = image; m->size = ai.allocationSize; m->dedicated = dedicated;
        if (host) vkMapMemory(s_dev, m->mem, 0, VK_WHOLE_SIZE, 0, (void**)&m->mapped);
        if (dedicated) { out->block = (int)b; out->off = 0; out->size = req->size; ok = 1; }
        else {
            blk_give(m, 0, bsize);
            VkDeviceSize off;
            ok = blk_take(m, req->size, req->alignment ? req->alignment : 1, &off);
            out->block = (int)b; out->off = off; out->size = req->size;
        }
    }
    ReleaseSRWLockExclusive(&s_mem_lock);
    return ok;
}

static void mem_free(MemAlloc* a)
{
    if (!a->size) return;
    AcquireSRWLockExclusive(&s_mem_lock);
    MemBlock* m = &s_blk[a->block];
    if (m->dedicated) {
        if (m->mapped) vkUnmapMemory(s_dev, m->mem);
        vkFreeMemory(s_dev, m->mem, NULL);
        free(m->fr);
        memset(m, 0, sizeof *m);
    } else {
        blk_give(m, a->off, a->size);
        if (s_low_vram && m->nfr == 1 && m->fr[0].off == 0 && m->fr[0].size == m->size) {
            u32 empty_other = 0;
            for (u32 b = 0; b < s_nblk; b++) {
                const MemBlock* o = &s_blk[b];
                if (o == m || !o->mem || o->dedicated) continue;
                if (o->type == m->type && o->image == m->image && (o->mapped != NULL) == (m->mapped != NULL) &&
                    o->nfr == 1 && o->fr[0].off == 0 && o->fr[0].size == o->size) {
                    empty_other++;
                    break;
                }
            }
            if (empty_other >= 1) {
                if (m->mapped) vkUnmapMemory(s_dev, m->mem);
                vkFreeMemory(s_dev, m->mem, NULL);
                free(m->fr);
                memset(m, 0, sizeof *m);
            }
        }
    }
    ReleaseSRWLockExclusive(&s_mem_lock);
    memset(a, 0, sizeof *a);
}

static u8* mem_ptr(const MemAlloc* a) { return s_blk[a->block].mapped ? s_blk[a->block].mapped + a->off : NULL; }

static VkBuffer make_buffer(VkDeviceSize bytes, VkBufferUsageFlags usage, VkMemoryPropertyFlags want, MemAlloc* mem)
{
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = bytes; bi.usage = usage; bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer b = VK_NULL_HANDLE;
    if (vkCreateBuffer(s_dev, &bi, NULL, &b) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(s_dev, b, &req);
    if (!mem_alloc(&req, want, 0, mem)) { vkDestroyBuffer(s_dev, b, NULL); return VK_NULL_HANDLE; }
    vkBindBufferMemory(s_dev, b, s_blk[mem->block].mem, mem->off);
    return b;
}

/* ---- where the GPU reads from ------------------------------------------------
 *
 * The vertex buffers the engine keeps across frames were in the PC's memory,
 * as everything a submit stages: the card read every draw's vertices over
 * PCIe, 10 to 40 MB a frame of Drakengard 3, and stood still for them. Now
 * they are in the card's own memory, as the D3D12 engine's: written there
 * directly where all of it is in the CPU's sight (resizable BAR), else copied
 * there once, by a command buffer submitted ahead of the one whose draws read
 * them (eng_pre_copies). They are written and never read by the CPU.
 *
 * What a submit stages stays in the PC's memory on such a card.
 * RSX_STAGE_HEAP=gpu puts it in the card's, up to ENG_STAGE_GPU chunks, the
 * larger blocks written by the encoder (eng_late_copy): 1 to 6 ms less of the
 * GPU's frame in replays (RTX 4090), where most of it is after the query
 * fence, and the walker's between 0.4 ms shorter and 1.8 longer.
 *
 * The directly written vertex buffers stop at RSX_GPU_HEAP_MB (1024; an eighth of the heap
 * if that is less) and where the driver gives no more: what comes after is in
 * the PC's memory. RSX_GPU_HEAP=0: all as before. RSX_VB_HEAP=upload|gpu|copy
 * and RSX_STAGE_HEAP=upload|gpu set the kept buffers and the stage by hand.
 *
 * A device that shares the PC's memory has one kind and is left as it was,
 * but for a console: on the PlayStation 5 every allocation is the same direct
 * memory, CPU-cached and coherent both ways (its driver, winsys/ps5), so the
 * choice decides nothing for the GPU -- but a block of the host's heap is
 * filled with zeroes and flushed, line by line, 64 MB of it, where it is
 * made, and one of the device's is not. So both are in the device's there. */
enum { VB_HOST, VB_GPU, VB_COPY };
static int s_vb_where = VB_HOST, s_stage_gpu, s_shared_mem;
static u64 s_gpu_bytes, s_gpu_limit;      /* kept buffers written directly, and as much as there may be */

static int eng_heap_of(VkMemoryPropertyFlags want)
{
    const int t = mem_type(~0u, want);
    return t < 0 ? -1 : (int)s_memprops.memoryTypes[t].heapIndex;
}
static void eng_where_init(void)
{
    const int heap = eng_heap_of(GPU_MEM);
    const u64 size = heap < 0 ? 0 : (u64)s_memprops.memoryHeaps[heap].size;
    u64 card = 0;
    for (u32 h = 0; h < s_memprops.memoryHeapCount; h++)
        if ((s_memprops.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && s_memprops.memoryHeaps[h].size > card)
            card = s_memprops.memoryHeaps[h].size;
    s_shared_mem = s_props.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    const int direct = heap >= 0 && size >= card / 2;   /* (a window of 256 MB is other things' too) */
    const char* e = getenv("RSX_GPU_HEAP");
    int on = !(e && *e == '0');
    s_vb_where = VB_HOST; s_stage_gpu = 0;
#ifdef PS3RECOMP_VULKAN_ENGINE_CONSOLE
    if (on && direct) { s_vb_where = VB_GPU; s_stage_gpu = 1; }
#else
    if (on && !s_shared_mem) s_vb_where = direct ? VB_GPU : VB_COPY;
#endif
    e = getenv("RSX_VB_HEAP");
    if (e && *e) s_vb_where = *e == 'g' && heap >= 0 ? VB_GPU : *e == 'c' ? VB_COPY : *e == 'u' ? VB_HOST : s_vb_where;
    e = getenv("RSX_STAGE_HEAP");
    if (e && *e) s_stage_gpu = *e == 'g' && heap >= 0;
    e = getenv("RSX_GPU_HEAP_MB");
    s_gpu_limit = (u64)(e && *e ? atoi(e) : 1024) << 20;
    if (!(e && *e) && s_gpu_limit > size / 8) s_gpu_limit = size / 8;
    if (s_shared_mem) s_gpu_limit = ~0ull;              /* the same memory either way */
    s_gpu_bytes = 0;
    fprintf(stderr, "[rsx engine/vulkan] %s: vertex buffers %s, staging %s\n",
            s_shared_mem ? "shared memory" : direct ? "all of the card's memory in sight" : "part of the card's memory in sight",
            s_vb_where == VB_GPU ? "in the card's memory" : s_vb_where == VB_COPY ? "copied to the card's memory" : "in the PC's memory",
            s_stage_gpu ? "in the card's memory" : "in the PC's memory");
}
/* The small constant buffers beside the stage: in its memory, not a block of
 * their own. */
static VkBuffer make_constants(VkDeviceSize bytes, MemAlloc* mem)
{
    const VkBuffer b = s_stage_gpu ? make_buffer(bytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, GPU_MEM, mem) : VK_NULL_HANDLE;
    return b ? b : make_buffer(bytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, HOST_MEM, mem);
}
/* A kept vertex buffer; *gpu: how many bytes of the card's it counts for. */
static VkBuffer make_kept_buffer(u32 cap, MemAlloc* mem, u32* gpu)
{
    const VkBufferUsageFlags use = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    *gpu = 0;
    if (s_vb_where == VB_COPY) {
        const VkBuffer b = make_buffer(cap, use | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, mem);
        /* (that memory may happen to be in sight: written by copies all the same) */
        if (b) return b;
    }
    if (s_vb_where == VB_GPU && s_gpu_bytes + cap <= s_gpu_limit) {
        const VkBuffer b = make_buffer(cap, use, GPU_MEM, mem);
        if (b) { *gpu = cap; s_gpu_bytes += cap; return b; }
        s_gpu_limit = s_gpu_bytes;   /* no more to be had: not asked for again */
        fprintf(stderr, "[rsx engine/vulkan] no more of the card's memory for vertex buffers (%.0f MB there): the PC's\n",
                (double)s_gpu_bytes / 1048576.0);
    }
    return make_buffer(cap, use, HOST_MEM, mem);
}

/* ---- timeline ---------------------------------------------------------------- */

extern double g_rsx_frame_gpu_wait_ms;   /* rsx_draw_engine.c */
static int fence_done(u64 v)
{
    if (!v) return 1;
    u64 cur = 0;
    vkGetSemaphoreCounterValue(s_dev, s_timeline, &cur);
    return cur >= v;
}
/* RSX_VK_FENCE_POLL=<us>: how long a wait looks at the timeline again and
 * again before it sleeps between looks, fifty microseconds at a time, rather
 * than leave the wait to the driver. 0: the driver's wait alone, the default
 * where it wakes as the GPU is done. On a console the default is 2000: a
 * driver there has no interrupt to wait for, and the PlayStation 5's sleeps a
 * millisecond at a time once it has looked for 1.5 ms, so what the GPU needs
 * 2 ms for cost 2.5 or more at every query fence. */
#ifdef PS3RECOMP_VULKAN_ENGINE_CONSOLE
#define ENG_FENCE_POLL_US 2000
#else
#define ENG_FENCE_POLL_US 0
#endif
static void eng_pause(void)
{
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}
static int fence_poll(u64 v, LARGE_INTEGER q0, LARGE_INTEGER qf)
{
    static int us = -1;
    if (us < 0) { const char* e = getenv("RSX_VK_FENCE_POLL"); us = e && *e ? atoi(e) : ENG_FENCE_POLL_US; }
    if (us <= 0) return 0;
    for (;;) {
        if (fence_done(v)) return 1;
        LARGE_INTEGER q; QueryPerformanceCounter(&q);
        const double t = (double)(q.QuadPart - q0.QuadPart) * 1e6 / (double)qf.QuadPart;
        if (t > 1e6) return 0;               /* a second: the wait that knows a lost device */
        if (t < (double)us) { for (int k = 0; k < 16; k++) eng_pause(); continue; }
#ifdef _WIN32
        Sleep(0);
#else
        { struct timespec ts = { 0, 50000 }; nanosleep(&ts, NULL); }
#endif
    }
}
static void fence_waited(LARGE_INTEGER q0, LARGE_INTEGER qf)
{
    LARGE_INTEGER q1; QueryPerformanceCounter(&q1);
    const double ms = (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
    g_rsx_frame_gpu_wait_ms += ms;
    s_stats_wait += ms;
}
static void fence_wait(u64 v)
{
    if (fence_done(v)) return;
    LARGE_INTEGER qf, q0; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0);
    if (fence_poll(v, q0, qf)) { fence_waited(q0, qf); return; }
    VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
    wi.semaphoreCount = 1; wi.pSemaphores = &s_timeline; wi.pValues = &v;
    for (int tries = 0; tries < 5; tries++) {
        const VkResult r = vkWaitSemaphores(s_dev, &wi, 2000000000ull);
        if (r == VK_SUCCESS) { fence_waited(q0, qf); return; }
        fprintf(stderr, "[rsx engine/vulkan] submit %llu stuck %ds (result %d)\n", (unsigned long long)v, 2 * (tries + 1), (int)r);
        if (r == VK_ERROR_DEVICE_LOST) { s_ready = 0; return; }
    }
}

/* ---- object table ------------------------------------------------------------ */

static EngObj* eng_obj(u32 handle)
{
    if (!handle || handle > __atomic_load_n(&s_obj_count, __ATOMIC_RELAXED)) return NULL;
    EngObj* o = &s_obj[handle - 1];
    return o->kind ? o : NULL;
}
/* (the encoder changes a target's image for another, eng_snap_swap, while the
 * walker asks only whether there is one) */
static int obj_made(const EngObj* o) { return o && __atomic_load_n(&o->img, __ATOMIC_RELAXED) != VK_NULL_HANDLE; }
static EngObj* eng_owner(u32 handle)
{
    EngObj* o = eng_obj(handle);
    if (o && o->kind == OBJ_VIEW) o = eng_obj(o->alias);
    return obj_made(o) ? o : NULL;
}
/* RSX_DEPTH_DONT_CARE: the object slot a handle names (a view follows its
 * surface), whether or not it has an image yet. Records of a submit name the
 * same slot even after an object was released, because release only retires
 * while records live; the scan can then tell that a record touches a target
 * whose image is not made. */
static u32 eng_dc_slot(u32 handle)
{
    EngObj* o = eng_obj(handle);
    if (o && o->kind == OBJ_VIEW) o = eng_obj(o->alias);
    return o ? (u32)(o - s_obj) + 1u : 0u;
}
static int eng_obj_scaled(u32 handle)
{
    const EngObj* o = eng_owner(handle);
    return o && o->gw && o->gh && (o->w != o->gw || o->h != o->gh);
}
static VkImageAspectFlags obj_aspect(const EngObj* o)
{
    return o->kind == OBJ_DEPTH ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : VK_IMAGE_ASPECT_COLOR_BIT;
}

static u32 s_vid;   /* under s_obj_lock */
static u32 eng_vid(void)
{
    AcquireSRWLockExclusive(&s_obj_lock);
    const u32 v = ++s_vid;
    ReleaseSRWLockExclusive(&s_obj_lock);
    return v;
}

static u32 eng_obj_add(EngObjKind kind)
{
    u32 slot;
    AcquireSRWLockExclusive(&s_obj_lock);
    if (s_obj_free_count) slot = s_obj_free[--s_obj_free_count];
    else {
        if (s_obj_count >= ENG_MAX_OBJECTS) {
            static unsigned long n = 0;
            if (n++ % 10000 == 0) fprintf(stderr, "[rsx engine/vulkan] object table full (%u)\n", s_obj_count);
            ReleaseSRWLockExclusive(&s_obj_lock);
            return 0;
        }
        slot = s_obj_count;
    }
    memset(&s_obj[slot], 0, sizeof s_obj[slot]);
    s_obj[slot].kind = kind;
    s_obj[slot].vid = s_obj[slot].iid = ++s_vid;
    if (kind == OBJ_VIEW) s_obj[slot].iid = 0;   /* its view is made when it is first used */
    if (slot == s_obj_count) __atomic_store_n(&s_obj_count, slot + 1, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&s_obj_lock);
    return slot + 1;
}

static VkImageView make_view(VkImage img, VkFormat fmt, VkImageViewType type, VkImageAspectFlags aspect,
                             u32 mips, u32 layers, VkComponentMapping map)
{
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = img; vi.viewType = type; vi.format = fmt; vi.components = map;
    vi.subresourceRange.aspectMask = aspect;
    vi.subresourceRange.levelCount = mips; vi.subresourceRange.layerCount = layers;
    VkImageView v = VK_NULL_HANDLE;
    if (vkCreateImageView(s_dev, &vi, NULL, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    return v;
}

/* Chain a "no hierarchical compression" control onto a depth image. `comp`
 * has to outlive vkCreateImage. No-op unless s_amd_plain_depth. */
static void eng_depth_nocompress(VkImageCreateInfo* ii, VkImageCompressionControlEXT* comp)
{
    if (!s_amd_plain_depth || !ii || !comp) return;
    if (!(ii->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) return;
    memset(comp, 0, sizeof *comp);
    comp->sType = VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT;
    comp->flags = VK_IMAGE_COMPRESSION_DISABLED_EXT;
    comp->pNext = ii->pNext;
    ii->pNext = comp;
}

/* An image of the given use, bound to device memory, in its object. */
static u32 eng_image(EngObjKind kind, VkFormat fmt, u32 w, u32 h, u32 mips, u32 faces, VkImageUsageFlags usage)
{
    if (!s_dev || !w || !h) return 0;
    if (!mips) mips = 1;
    if (!faces) faces = 1;
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = fmt;
    ii.extent.width = w; ii.extent.height = h; ii.extent.depth = 1;
    ii.mipLevels = mips; ii.arrayLayers = faces; ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL; ii.usage = usage; ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (faces == 6) ii.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    VkImageCompressionControlEXT comp;
    eng_depth_nocompress(&ii, &comp);
    VkImage img = VK_NULL_HANDLE;
    if (vkCreateImage(s_dev, &ii, NULL, &img) != VK_SUCCESS) {
        static int n = 0;
        if (n < 16 && ++n) fprintf(stderr, "[rsx engine/vulkan] image %ux%u fmt %d failed\n", w, h, (int)fmt);
        return 0;
    }
    VkMemoryRequirements req; vkGetImageMemoryRequirements(s_dev, img, &req);
    MemAlloc mem;
    if (!mem_alloc(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 1, &mem)) { vkDestroyImage(s_dev, img, NULL); return 0; }
    vkBindImageMemory(s_dev, img, s_blk[mem.block].mem, mem.off);
    const u32 handle = eng_obj_add(kind);
    if (!handle) { vkDestroyImage(s_dev, img, NULL); mem_free(&mem); return 0; }
    EngObj* o = &s_obj[handle - 1];
    o->img = img; o->mem = mem; o->fmt = fmt; o->w = w; o->h = h; o->gw = w; o->gh = h;
    o->mips = mips; o->faces = faces; o->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return handle;
}

/* ---- classic VkRenderPass + VkFramebuffer cache (when !s_has_dyn_rendering) ---- */

typedef struct {
    u32 nrt;
    VkFormat color_fmt[RSX_BE_MAX_COLOR_TARGETS];
    u8 color_load[RSX_BE_MAX_COLOR_TARGETS];
    VkImageLayout color_init;
    VkImageLayout color_final;
    VkFormat depth_fmt;
    u8 depth_load;
    u8 depth_store_dc;
    VkImageLayout depth_init;
    VkImageLayout depth_final;
    VkSampleCountFlagBits samples;
} EngRpKey;

typedef struct {
    EngRpKey key;
    VkRenderPass rp;
} EngRpEntry;

typedef struct {
    VkRenderPass rp;
    u32 nviews;
    VkImageView views[RSX_BE_MAX_COLOR_TARGETS + 1];
    u32 width;
    u32 height;
} EngFbKey;

typedef struct {
    EngFbKey key;
    VkFramebuffer fb;
} EngFbEntry;

static EngRpEntry* s_rp_cache;
static u32 s_rp_cache_n, s_rp_cache_cap;
static EngFbEntry* s_fb_cache;
static u32 s_fb_cache_n, s_fb_cache_cap;

static VkRenderPass eng_get_rp(u32 nrt, const VkFormat* color_fmts, const u8* color_loads,
                               VkImageLayout color_init, VkImageLayout color_final,
                               VkFormat depth_fmt, u8 depth_load, int depth_store_dc,
                               VkImageLayout depth_init, VkImageLayout depth_final,
                               VkSampleCountFlagBits samples)
{
    if (nrt > RSX_BE_MAX_COLOR_TARGETS || !s_dev || !vkCreateRenderPass) return VK_NULL_HANDLE;
    EngRpKey key;
    memset(&key, 0, sizeof key);
    key.nrt = nrt;
    for (u32 i = 0; i < nrt; i++) {
        key.color_fmt[i] = color_fmts[i];
        key.color_load[i] = color_loads ? color_loads[i] : (u8)VK_ATTACHMENT_LOAD_OP_LOAD;
    }
    key.color_init = nrt ? color_init : VK_IMAGE_LAYOUT_UNDEFINED;
    key.color_final = nrt ? color_final : VK_IMAGE_LAYOUT_UNDEFINED;
    key.depth_fmt = depth_fmt;
    key.depth_load = (depth_fmt != VK_FORMAT_UNDEFINED) ? depth_load : (u8)VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    key.depth_store_dc = (depth_fmt != VK_FORMAT_UNDEFINED && depth_store_dc) ? 1 : 0;
    key.depth_init = (depth_fmt != VK_FORMAT_UNDEFINED) ? depth_init : VK_IMAGE_LAYOUT_UNDEFINED;
    key.depth_final = (depth_fmt != VK_FORMAT_UNDEFINED) ? depth_final : VK_IMAGE_LAYOUT_UNDEFINED;
    key.samples = samples;

    AcquireSRWLockExclusive(&s_rp_lock);
    for (u32 i = 0; i < s_rp_cache_n; i++) {
        if (memcmp(&s_rp_cache[i].key, &key, sizeof key) == 0) {
            const VkRenderPass rp = s_rp_cache[i].rp;
            ReleaseSRWLockExclusive(&s_rp_lock);
            return rp;
        }
    }

    const int has_depth = (depth_fmt != VK_FORMAT_UNDEFINED);
    const u32 att_count = nrt + (has_depth ? 1u : 0u);
    if (!att_count) {
        ReleaseSRWLockExclusive(&s_rp_lock);
        return VK_NULL_HANDLE;
    }
    VkAttachmentDescription att[RSX_BE_MAX_COLOR_TARGETS + 1];
    VkAttachmentReference cref[RSX_BE_MAX_COLOR_TARGETS];
    VkAttachmentReference dref;
    memset(att, 0, sizeof att);
    for (u32 i = 0; i < nrt; i++) {
        att[i].format = key.color_fmt[i];
        att[i].samples = samples;
        att[i].loadOp = (VkAttachmentLoadOp)key.color_load[i];
        att[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att[i].initialLayout = key.color_init;
        att[i].finalLayout = key.color_final;
        cref[i].attachment = i;
        cref[i].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    if (has_depth) {
        const u32 di = nrt;
        att[di].format = depth_fmt;
        att[di].samples = samples;
        att[di].loadOp = (VkAttachmentLoadOp)key.depth_load;
        att[di].storeOp = key.depth_store_dc ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
        att[di].stencilLoadOp = (VkAttachmentLoadOp)key.depth_load;
        att[di].stencilStoreOp = key.depth_store_dc ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
        att[di].initialLayout = key.depth_init;
        att[di].finalLayout = key.depth_final;
        dref.attachment = di;
        dref.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    }
    VkSubpassDescription sub;
    memset(&sub, 0, sizeof sub);
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = nrt;
    sub.pColorAttachments = nrt ? cref : NULL;
    sub.pDepthStencilAttachment = has_depth ? &dref : NULL;

    VkRenderPassCreateInfo rci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rci.attachmentCount = att_count;
    rci.pAttachments = att;
    rci.subpassCount = 1;
    rci.pSubpasses = &sub;
    VkRenderPass rp = VK_NULL_HANDLE;
    if (vkCreateRenderPass(s_dev, &rci, NULL, &rp) != VK_SUCCESS) {
        ReleaseSRWLockExclusive(&s_rp_lock);
        return VK_NULL_HANDLE;
    }
    if (s_rp_cache_n == s_rp_cache_cap) {
        const u32 cap = s_rp_cache_cap ? s_rp_cache_cap * 2u : 64u;
        EngRpEntry* p = (EngRpEntry*)realloc(s_rp_cache, (size_t)cap * sizeof *p);
        if (!p) {
            ReleaseSRWLockExclusive(&s_rp_lock);
            vkDestroyRenderPass(s_dev, rp, NULL);
            return VK_NULL_HANDLE;
        }
        s_rp_cache = p;
        s_rp_cache_cap = cap;
    }
    s_rp_cache[s_rp_cache_n].key = key;
    s_rp_cache[s_rp_cache_n++].rp = rp;
    ReleaseSRWLockExclusive(&s_rp_lock);
    return rp;
}

static VkFramebuffer eng_get_fb(VkRenderPass rp, u32 nviews, const VkImageView* views, u32 w, u32 h)
{
    if (!rp || !nviews || nviews > RSX_BE_MAX_COLOR_TARGETS + 1 || !w || !h || !s_dev || !vkCreateFramebuffer)
        return VK_NULL_HANDLE;
    EngFbKey key;
    memset(&key, 0, sizeof key);
    key.rp = rp;
    key.nviews = nviews;
    for (u32 i = 0; i < nviews; i++) {
        if (!views[i]) return VK_NULL_HANDLE;
        key.views[i] = views[i];
    }
    key.width = w;
    key.height = h;

    AcquireSRWLockExclusive(&s_rp_lock);
    for (u32 i = 0; i < s_fb_cache_n; i++) {
        if (memcmp(&s_fb_cache[i].key, &key, sizeof key) == 0) {
            const VkFramebuffer fb = s_fb_cache[i].fb;
            ReleaseSRWLockExclusive(&s_rp_lock);
            return fb;
        }
    }
    VkFramebufferCreateInfo fbci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    fbci.renderPass = rp;
    fbci.attachmentCount = nviews;
    fbci.pAttachments = key.views;
    fbci.width = w;
    fbci.height = h;
    fbci.layers = 1;
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (vkCreateFramebuffer(s_dev, &fbci, NULL, &fb) != VK_SUCCESS) {
        ReleaseSRWLockExclusive(&s_rp_lock);
        return VK_NULL_HANDLE;
    }
    if (s_fb_cache_n == s_fb_cache_cap) {
        const u32 cap = s_fb_cache_cap ? s_fb_cache_cap * 2u : 128u;
        EngFbEntry* p = (EngFbEntry*)realloc(s_fb_cache, (size_t)cap * sizeof *p);
        if (!p) {
            ReleaseSRWLockExclusive(&s_rp_lock);
            vkDestroyFramebuffer(s_dev, fb, NULL);
            return VK_NULL_HANDLE;
        }
        s_fb_cache = p;
        s_fb_cache_cap = cap;
    }
    s_fb_cache[s_fb_cache_n].key = key;
    s_fb_cache[s_fb_cache_n++].fb = fb;
    ReleaseSRWLockExclusive(&s_rp_lock);
    return fb;
}

static void eng_fb_invalidate_view(VkImageView view)
{
    if (!view || !s_dev || !vkDestroyFramebuffer) return;
    AcquireSRWLockExclusive(&s_rp_lock);
    u32 k = 0;
    for (u32 i = 0; i < s_fb_cache_n; i++) {
        int hit = 0;
        for (u32 v = 0; v < s_fb_cache[i].key.nviews; v++) {
            if (s_fb_cache[i].key.views[v] == view) { hit = 1; break; }
        }
        if (hit) {
            if (s_fb_cache[i].fb) vkDestroyFramebuffer(s_dev, s_fb_cache[i].fb, NULL);
        } else {
            s_fb_cache[k++] = s_fb_cache[i];
        }
    }
    s_fb_cache_n = k;
    ReleaseSRWLockExclusive(&s_rp_lock);
}

static void eng_rp_fb_destroy_all(void)
{
    if (!s_dev) return;
    AcquireSRWLockExclusive(&s_rp_lock);
    if (vkDestroyFramebuffer) {
        for (u32 i = 0; i < s_fb_cache_n; i++)
            if (s_fb_cache[i].fb) vkDestroyFramebuffer(s_dev, s_fb_cache[i].fb, NULL);
    }
    free(s_fb_cache);
    s_fb_cache = NULL; s_fb_cache_n = s_fb_cache_cap = 0;
    if (vkDestroyRenderPass) {
        for (u32 i = 0; i < s_rp_cache_n; i++)
            if (s_rp_cache[i].rp) vkDestroyRenderPass(s_dev, s_rp_cache[i].rp, NULL);
    }
    free(s_rp_cache);
    s_rp_cache = NULL; s_rp_cache_n = s_rp_cache_cap = 0;
    ReleaseSRWLockExclusive(&s_rp_lock);
}

static void eng_obj_destroy(EngObj* o)
{
    if (o->ms_att) { eng_fb_invalidate_view(o->ms_att); vkDestroyImageView(s_dev, o->ms_att, NULL); }
    if (o->ms_img) { vkDestroyImage(s_dev, o->ms_img, NULL); mem_free(&o->ms_mem); }
    if (o->view) { eng_fb_invalidate_view(o->view); vkDestroyImageView(s_dev, o->view, NULL); }
    if (o->view2) { eng_fb_invalidate_view(o->view2); vkDestroyImageView(s_dev, o->view2, NULL); }
    if (o->att) { eng_fb_invalidate_view(o->att); vkDestroyImageView(s_dev, o->att, NULL); }
    if (o->img) vkDestroyImage(s_dev, o->img, NULL);
    mem_free(&o->mem);
    memset(o, 0, sizeof *o);
}

/* The submit an object or buffer released now may still be drawn by: the
 * last one made, or -- with records waiting that may name it -- the next. */
static u32 s_copy_n;   /* copies waiting for the next submit */
static u64 eng_retire_fence(void) { return s_fence_value + (s_rec_count || s_copy_n ? 1 : 0); }

static void eng_collect_retired(void)
{
    u32 k = 0;
    for (u32 i = 0; i < s_retired_count; i++) {
        const u32 h = s_retired[i];
        if (s_rec_count || !fence_done(s_retired_fence[i])) { s_retired[k] = h; s_retired_fence[k] = s_retired_fence[i]; k++; continue; }
        eng_obj_destroy(&s_obj[h - 1]);
        s_obj_free[s_obj_free_count++] = h - 1;
    }
    s_retired_count = k;
}

static void eng_obj_release(void* user, u32 handle)
{
    (void)user;
    EngObj* o = eng_obj(handle);
    if (!o || o->retired) return;
    o->retired = 1;
    for (u32 i = 0; i < s_view_count; i++)
        if (s_view[i].surface == handle) {
            eng_obj_release(NULL, s_view[i].view);
            s_view[i] = s_view[--s_view_count];
            i--;
        }
    eng_two_release(handle);   /* its frame-size image ("two sizes") */
    if (s_retired_count < ENG_MAX_OBJECTS) {
        s_retired[s_retired_count] = handle;
        s_retired_fence[s_retired_count] = eng_retire_fence();
        s_retired_count++;
    }
}

/* ---- staging -------------------------------------------------------------------
 * What a submit's records read -- constants, vertices without a buffer of
 * their own, texture rows -- is staged in host-visible chunks, chained as
 * they fill; a record holds offsets into the chain. Nothing staged is ever
 * read back: the memory is write-combined on the drivers that matter, and
 * one arena grown by copying it into a larger one took 0.15 to 0.3 s and
 * more over what a level's first frame stages. */

static void eng_submit(u32 present_surface, int wait);

/* Bounds inspection must not read write-combined upload memory. Preserve
 * cached copies only for stage_copy data (constants/vertices/indices); row
 * uploads reserve directly and never need CPU inspection. The flag is fixed
 * for the process, and allocation failure retains the original safe path.
 * On with RSX_SNAPSHOT_CPU_SHADOW=1, and with any switch that inspects:
 * without the copy those have nothing to read (eng_snap_data). */
static int eng_stage_cpu_copy_enabled(void)
{
    static int enabled=-1;
    if(enabled<0) {
        static const char* const names[]={"RSX_SNAPSHOT_CPU_SHADOW","RSX_SNAPSHOT_DIRTY_RECTS",
                                          "RSX_SNAPSHOT_ALPHA_REUSE","RSX_SNAPSHOT_READER_CULL"};
        enabled=0;
        for(u32 i=0;i<sizeof names/sizeof names[0];i++) {const char* e=getenv(names[i]);if(e && !strcmp(e,"1")) enabled=1;}
    }
    return enabled;
}
static int eng_stage_make(EngStage* s, u32 cap)
{
    u32 there = 0;
    for (int i = 0; i < ENG_STAGE_POOL; i++) there += s_stage[i].buf && s_stage[i].gpu;
    int gpu = s_stage_gpu && (s_shared_mem || (cap <= ENG_STAGE_CHUNK && there < ENG_STAGE_GPU));   /* (a level load's large ones are no draw's) */
    s->buf = make_buffer((VkDeviceSize)cap + ENG_UBO_RANGE,
                         VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                         VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         gpu ? GPU_MEM : HOST_MEM, &s->mem);
    if (!s->buf && gpu) gpu = 0, s->buf = make_buffer((VkDeviceSize)cap + ENG_UBO_RANGE,
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, HOST_MEM, &s->mem);
    if (!s->buf) return 0;
    s->mapped = mem_ptr(&s->mem);
    s->cap = cap; s->gpu = gpu;
    { static u32 id; s->id = ++id; }
    if(s->mapped && eng_stage_cpu_copy_enabled()) s->cpu_copy=(u8*)malloc(cap);
    return s->mapped != NULL;
}
static void eng_stage_free(EngStage* s)
{
    free(s->cpu_copy);
    if (s->buf) vkDestroyBuffer(s_dev, s->buf, NULL);
    mem_free(&s->mem);
    memset(s, 0, sizeof *s);
}

/* A free chunk of `need` bytes or more: the smallest there is, else a new
 * one, in an empty slot or in place of the smallest free one. -1 when every
 * chunk is in use. */
static int eng_stage_pick(u32 need)
{
    int best = -1, empty = -1, least = -1;
    for (int i = 0; i < ENG_STAGE_POOL; i++) {
        EngStage* s = &s_stage[i];
        if (s->in_use == 1 && fence_done(s->fence)) s->in_use = 0;
        if (s->in_use) continue;
        if (!s->buf) { if (empty < 0) empty = i; }
        else if (s->cap >= need) { if (best < 0 || s->cap < s_stage[best].cap) best = i; }
        else if (least < 0 || s->cap < s_stage[least].cap) least = i;
    }
    if (best >= 0) return best;
    if (empty < 0) {
        if (least < 0) return -1;
        eng_stage_free(&s_stage[least]);
        empty = least;
    }
    u32 cap = ENG_STAGE_CHUNK;
    while (cap < need) cap *= 2u;
    if (!eng_stage_make(&s_stage[empty], cap)) { eng_stage_free(&s_stage[empty]); return -1; }
    return empty;
}

static int eng_stage_reserve(u32 bytes, u32* out_off)
{
    if (bytes > ENG_STAGE_MAX) return 0;
    for (int tries = 0; tries < 2; tries++) {
        EngStage* s = s_chain_n ? &s_stage[s_chain[s_chain_n - 1]] : NULL;
        const u32 start = s ? (s->used + ENG_ALIGN - 1u) & ~(ENG_ALIGN - 1u) : 0;
        if (s && (u64)start + bytes <= s->cap) {
            *out_off = s->base + start;
            s->used = start + bytes;
            return 1;
        }
        /* The chain's next chunk. */
        const u32 base = s ? s->base + s->cap : 0;
        int i = -1;
        if ((u64)base + bytes <= ENG_STAGE_MAX && s_chain_n < ENG_STAGE_POOL) i = eng_stage_pick(bytes);
        if (i < 0) {
            /* More than a submit stages, or every chunk in flight: submit
             * and wait rather than drop the rest of the frame. */
            if (!s_rec_count) return 0;
            eng_submit(0, 1);
            continue;
        }
        s = &s_stage[i];
        s->base = base; s->used = bytes; s->in_use = 2;
        s_chain[s_chain_n++] = i;
        *out_off = base;
        return 1;
    }
    return 0;
}

/* Where to write a reservation just made: it is in the chain's last chunk. */
static u8* eng_stage_ptr(u32 off)
{
    const EngStage* s = &s_stage[s_chain[s_chain_n - 1]];
    return s->mapped + (off - s->base);
}

/* Into the stage by way of the encoder: a copy in ordinary memory here, the
 * write to the stage's write-combined memory there (eng_late_copies), before
 * anything that reads it is handed to the GPU. The vertex constants are some
 * 8 KB a draw, 7 MB a frame of Drakengard 3's battles. A ring of bytes and
 * one of copies; with no room in either, or no encoder, the caller writes
 * the stage itself. Below ENG_LATE_MIN the write is as cheap as the copy.
 * RSX_VK_LATE_COPY=0 or 1: off or on. On but for Windows with the stage in
 * the PC's memory, where it measured no gain (NVIDIA); with RADV it took 3 to
 * 8% off the walker's frame. */
#ifdef _WIN32
#define ENG_LATE_DEFAULT s_stage_gpu
#else
#define ENG_LATE_DEFAULT 1
#endif
#define ENG_LATE_MIN   1024u
#define ENG_LATE_MAX   (64u << 10)
#define ENG_LATE_RING  (1u << 20)
#define ENG_LATE_COPIES 2048u
typedef struct { u8* dst; u32 src, n, end; void* own; } EngLateCopy;   /* own: the block to copy and free, not the ring's */
static u8* s_late_ring; static int s_late_on = -1;
static u32 s_late_head, s_late_tail;                  /* bytes ever taken (the walker's), ever given back (the encoder's) */
static EngLateCopy s_late[ENG_LATE_COPIES];
static u32 s_late_made, s_late_done, s_late_fed;      /* copies ever made, done (the encoder's), fed */
static int eng_encoder_usable(void);                  /* rsx_vulkan_encode.inc */
static int eng_late_copy(u8* dst, const void* src, u32 n)
{
    if (n < ENG_LATE_MIN || n > ENG_LATE_MAX || !eng_encoder_usable()) return 0;
    if (s_late_on < 0) {
        const char* e = getenv("RSX_VK_LATE_COPY");
        s_late_on = (e && *e ? e[0] != '0' : ENG_LATE_DEFAULT) && (s_late_ring = (u8*)malloc(ENG_LATE_RING + 64u)) != NULL;
    }
    if (!s_late_on || s_late_made - __atomic_load_n(&s_late_done, __ATOMIC_ACQUIRE) >= ENG_LATE_COPIES) return 0;
    const u32 take = (n + 63u) & ~63u, at = s_late_head & (ENG_LATE_RING - 1u);
    const u32 skip = at + take > ENG_LATE_RING ? ENG_LATE_RING - at : 0u;
    if (s_late_head - __atomic_load_n(&s_late_tail, __ATOMIC_ACQUIRE) + skip + take > ENG_LATE_RING) return 0;
    const u32 from = skip ? 0u : at;
    memcpy(s_late_ring + from, src, n);
    s_late_head += skip + take;
    EngLateCopy* c = &s_late[s_late_made % ENG_LATE_COPIES];
    c->dst = dst; c->src = from; c->n = n; c->end = s_late_head; c->own = NULL;
    s_late_made++;
    return 1;
}
/* The same for a block that is the engine's to keep and free: nothing is
 * copied here. */
static int eng_late_take(u8* dst, void* block, u32 n)
{
    if (!eng_encoder_usable() || s_late_made - __atomic_load_n(&s_late_done, __ATOMIC_ACQUIRE) >= ENG_LATE_COPIES) return 0;
    EngLateCopy* c = &s_late[s_late_made % ENG_LATE_COPIES];
    c->dst = dst; c->src = 0; c->n = n; c->end = s_late_head; c->own = block;
    s_late_made++;
    return 1;
}
/* What is written is there for the GPU: write-combined memory keeps a core's
 * writes to itself until this. */
static void eng_store_fence(void)
{
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
    __builtin_ia32_sfence();
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
/* The copies fed up to `upto`, made. The encoder, or the walker while the
 * encoder is idle. */
static void eng_late_copies(u32 upto)
{
    if (s_late_done == upto) return;
    for (u32 k = s_late_done; k != upto; k++) {
        const EngLateCopy* c = &s_late[k % ENG_LATE_COPIES];
        memcpy(c->dst, c->own ? (const u8*)c->own : s_late_ring + c->src, c->n);
        if (c->own) _aligned_free(c->own);
        __atomic_store_n(&s_late_tail, c->end, __ATOMIC_RELEASE);
        __atomic_store_n(&s_late_done, k + 1u, __ATOMIC_RELEASE);
    }
    eng_store_fence();
}

static int eng_stage_copy(const void* src, u32 bytes, u32* out_off)
{
    if (!bytes) { *out_off = 0; return 1; }
    if (!eng_stage_reserve(bytes, out_off)) return 0;
    EngStage* s=&s_stage[s_chain[s_chain_n-1]];
    if(s->cpu_copy) {
        u8* copy=s->cpu_copy+(*out_off-s->base);
        memcpy(copy,src,bytes);
        /* Use this exact byte snapshot for both consumers, even if the
         * caller's source changes while the upload is being prepared. */
        memcpy(eng_stage_ptr(*out_off),copy,bytes);
    } else if (!eng_late_copy(eng_stage_ptr(*out_off), src, bytes)) memcpy(eng_stage_ptr(*out_off),src,bytes);
    return 1;
}

/* The chunk a record's offset is in (the encoding side's). */
static const EngStage* eng_stage_at(u32 off)
{
    for (u32 k = __atomic_load_n(&s_chain_enc, __ATOMIC_ACQUIRE); k-- > 0;) {
        const EngStage* s = &s_stage[s_chain[k]];
        if (off >= s->base) return s;
    }
    return NULL;
}

/* The chain is the submit's: its chunks are free again when that is done. */
static void eng_stage_submitted(u64 fence)
{
    for (u32 k = 0; k < s_chain_n; k++) {
        EngStage* s = &s_stage[s_chain[k]];
        s->fence = fence; s->seq = s_submit_seq; s->in_use = fence ? 1 : 0;
    }
    s_chain_n = 0; s_chain_enc = 0;
    /* A load leaves more chunks than a frame of play stages, and larger
     * ones: what no submit has used for a while is let go, one a submit. */
    u32 have = 0; int old = -1;
    for (int i = 0; i < ENG_STAGE_POOL; i++) {
        const EngStage* s = &s_stage[i];
        if (!s->buf) continue;
        have++;
        if (!s->in_use && s_submit_seq - s->seq > ENG_STAGE_IDLE && (old < 0 || s->cap > s_stage[old].cap)) old = i;
    }
    const u32 keep = s_low_vram ? 3u : ENG_STAGE_KEEP;
    if (old >= 0 && (have > keep || s_stage[old].cap > ENG_STAGE_CHUNK)) eng_stage_free(&s_stage[old]);
}

/* ---- buffers the engine keeps (vertex cache) -------------------------------------- */

static u32 buf_class(u32 bytes) { u32 c = 65536u; while (c < bytes) c <<= 1; return c; }
#define ENG_BUF_POOL 256
static u32 s_buf_gpu[ENG_MAX_BUFS];       /* what each counts for in s_gpu_bytes */
static struct { VkBuffer buf; MemAlloc mem; u32 cap, gpu; } s_buf_pool[ENG_BUF_POOL];
static u32 s_buf_pool_n;

/* Copies from the stage into kept buffers the CPU does not see, before
 * anything the GPU is given with them (eng_pre_copies). */
#define ENG_MAX_COPIES 4096
static struct { VkBuffer dst; u32 from, bytes; } s_copy[ENG_MAX_COPIES];
static u32 s_copy_n, s_copy_fed;          /* the walker's; those the encoder may make */
static int eng_copy_later(VkBuffer dst, const void* data, u32 bytes)
{
    u32 from;
    if (s_copy_n >= ENG_MAX_COPIES || !eng_stage_copy(data, bytes, &from)) return 0;
    /* (the stage may have submitted: counted from there on) */
    s_copy[s_copy_n].dst = dst; s_copy[s_copy_n].from = from; s_copy[s_copy_n].bytes = bytes;
    s_copy_n++;
    return 1;
}
static u32 eng_buffer_wrap(void* user, void* data, u32 bytes)
{
    (void)user;
    if (!s_dev || !data || !bytes) return 0;
    u32 slot;
    if (s_buf_free_count) slot = s_buf_free[s_buf_free_count - 1];
    else if (s_buf_count < ENG_MAX_BUFS) slot = s_buf_count;
    else return 0;
    const u32 cap = buf_class(bytes);
    VkBuffer b = VK_NULL_HANDLE; MemAlloc mem; memset(&mem, 0, sizeof mem);
    u32 gpu = 0;
    for (u32 i = 0; i < s_buf_pool_n; i++) {
        if (s_buf_pool[i].cap != cap) continue;
        b = s_buf_pool[i].buf; mem = s_buf_pool[i].mem; gpu = s_buf_pool[i].gpu;
        s_buf_pool[i] = s_buf_pool[--s_buf_pool_n];
        break;
    }
    if (!b) b = make_kept_buffer(cap, &mem, &gpu);
    if (!b) return 0;
    u8* at = mem_ptr(&mem);
    if (!at) {
        if (!eng_copy_later(b, data, bytes)) { vkDestroyBuffer(s_dev, b, NULL); mem_free(&mem); return 0; }
        _aligned_free(data);
    } else if (!eng_late_take(at, data, bytes)) {
        memcpy(at, data, bytes);
        _aligned_free(data);
    }
    s_stats_kept += bytes; s_stats_kept_n++;
    if (s_buf_free_count) s_buf_free_count--; else s_buf_count++;
    s_buf[slot] = b; s_buf_mem[slot] = mem; s_buf_bytes[slot] = bytes; s_buf_cap[slot] = cap; s_buf_retired[slot] = 0;
    s_buf_gpu[slot] = gpu;
    return slot + 1;
}
static void eng_buffer_release(void* user, u32 h)
{
    (void)user;
    if (!h || h > s_buf_count || !s_buf[h - 1] || s_buf_retired[h - 1]) return;
    s_buf_retired[h - 1] = 1;
    s_buf_retired_fence[h - 1] = eng_retire_fence();
}
static void eng_collect_retired_buffers(void)
{
    if (s_rec_count) return;
    for (u32 i = 0; i < s_buf_count; i++) {
        if (!s_buf_retired[i] || !fence_done(s_buf_retired_fence[i])) continue;
        if (s_buf_pool_n < ENG_BUF_POOL) {
            s_buf_pool[s_buf_pool_n].buf = s_buf[i]; s_buf_pool[s_buf_pool_n].mem = s_buf_mem[i];
            s_buf_pool[s_buf_pool_n].cap = s_buf_cap[i]; s_buf_pool[s_buf_pool_n].gpu = s_buf_gpu[i]; s_buf_pool_n++;
        } else {
            vkDestroyBuffer(s_dev, s_buf[i], NULL); mem_free(&s_buf_mem[i]);
            s_gpu_bytes -= s_buf_gpu[i]; s_buf_gpu[i] = 0;
        }
        s_buf[i] = VK_NULL_HANDLE; s_buf_retired[i] = 0;
        memset(&s_buf_mem[i], 0, sizeof s_buf_mem[i]);
        s_buf_free[s_buf_free_count++] = i;
    }
}

/* ---- window ---------------------------------------------------------------------- */

#ifdef _WIN32
static RECT s_mon_rect;   /* the display the window is on (eng_screen_size) */

static LRESULT CALLBACK eng_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    /* The mouse, for a port played with it (rsx_host_mouse.h); and Escape,
     * which closes the window unless such a port wants the key. */
    { intptr_t r = 0;
      if (rsx_host_mouse_message(hwnd, msg, (uintptr_t)wp, (intptr_t)lp, &r)) return (LRESULT)r; }
    switch (msg) {
    case WM_CLOSE:   s_window_closed = 1; DestroyWindow(hwnd); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) { s_window_closed = 1; DestroyWindow(hwnd); }
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static HWND eng_create_window(u32 width, u32 height, const char* title)
{
    WNDCLASSEXA wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = eng_wndproc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hIcon = LoadIconA(GetModuleHandle(NULL), MAKEINTRESOURCEA(101));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = "ps3recomp_vulkan_engine";
    RegisterClassExA(&wc);
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    if (s_display != DISP_WINDOWED)
        return CreateWindowExA(0, wc.lpszClassName, title ? title : "ps3recomp (Vulkan)", WS_POPUP | WS_VISIBLE,
                               s_mon_rect.left, s_mon_rect.top, (int)width, (int)height, NULL, NULL,
                               GetModuleHandle(NULL), NULL);
    RECT wr = {0, 0, (LONG)width, (LONG)height};
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
    return CreateWindowExA(0, wc.lpszClassName, title ? title : "ps3recomp (Vulkan)", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                           CW_USEDEFAULT, CW_USEDEFAULT, wr.right - wr.left, wr.bottom - wr.top,
                           NULL, NULL, GetModuleHandle(NULL), NULL);
}

/* The display the window is on, as a rectangle of the desktop: what a
 * borderless window covers. Before there is a window it is the one
 * RSX_WINDOW_AT=<x>,<y> names by a point of the desktop (a port's launcher:
 * where its own window was), else the primary. */
static void eng_screen_size(u32* w, u32* h)
{
    HMONITOR m;
    if (s_hwnd) {
        m = MonitorFromWindow(s_hwnd, MONITOR_DEFAULTTONEAREST);
    } else {
        POINT at = {0, 0};
        DWORD how = MONITOR_DEFAULTTOPRIMARY;
        const char* e = getenv("RSX_WINDOW_AT");
        int x, y;
        if (e && sscanf(e, "%d,%d", &x, &y) == 2) { at.x = x; at.y = y; how = MONITOR_DEFAULTTONEAREST; }
        m = MonitorFromPoint(at, how);
    }
    MONITORINFO mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    if (m && GetMonitorInfoA(m, &mi)) {
        s_mon_rect = mi.rcMonitor;
    } else {
        s_mon_rect.left = s_mon_rect.top = 0;
        s_mon_rect.right = GetSystemMetrics(SM_CXSCREEN);
        s_mon_rect.bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    *w = (u32)(s_mon_rect.right - s_mon_rect.left);
    *h = (u32)(s_mon_rect.bottom - s_mon_rect.top);
}
#elif defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)   /* a console: the display, no window */

static void eng_screen_size(u32* w, u32* h)
{
    uint32_t dw = 0, dh = 0;
    ps3_console_display_size(&dw, &dh);
    *w = dw ? dw : 1920; *h = dh ? dh : 1080;
}

static void* eng_create_window(u32 width, u32 height, const char* title)
{
    (void)width; (void)height; (void)title;
    return (void*)(uintptr_t)1;
}

/* rsx_vulkan_engine.h: no keyboard and no mouse (rsx_host_mouse.c has the
 * mouse's stand-ins); the title always has the display. */
int rsx_vulkan_engine_key_down(unsigned scancode) { (void)scancode; return 0; }
int rsx_vulkan_engine_mouse_button_down(unsigned button) { (void)button; return 0; }
int rsx_vulkan_engine_window_focused(void) { return 1; }
int rsx_vulkan_engine_cursor(float* x, float* y, unsigned* buttons) { (void)x; (void)y; (void)buttons; return 0; }

#else   /* Linux: an SDL3 window */

/* What the window was sent, for the port's keyboard and mouse
 * (rsx_vulkan_engine.h): keys by SDL scancode -- a place on the keyboard,
 * whatever the layout prints on it, as the Metal backend's virtual keycodes
 * are -- the mouse's buttons and the focus. Written by the pump (the
 * window's thread), read from any. Let go when the focus goes, so nothing
 * stays held behind another window. */
static volatile unsigned char s_key_down[SDL_SCANCODE_COUNT];
static volatile LONG s_mouse_buttons;   /* bit b: 0 left, 1 right, 2 middle, 3, 4 */
static volatile LONG s_focused;
/* The mouse of rsx_host_mouse.h, as rsx_host_mouse.c has it on Windows:
 * relative motion and the wheel's notches, counted only while captured. */
static volatile LONG s_m_want, s_m_held, s_m_dx, s_m_dy, s_m_wheel;
static volatile LONG s_m_free;   /* RSX_MOUSE_FREE_*: the cursor while not held */
/* SDL 3 reports motion and the wheel as floats: what has not made a whole
 * count yet waits here for the next event (the pump's own). */
static float s_m_frac_x, s_m_frac_y, s_m_frac_wheel;
static volatile LONG s_escape_closes = 1;
/* Where the cursor is over the window, in millionths of its width and
 * height from the top left, and whether it is over it at all
 * (rsx_vulkan_engine_cursor): from the motion while the cursor is free. */
static volatile LONG s_cur_x, s_cur_y, s_cur_in;
#ifdef __ANDROID__
/* The touch screen's pointer. SDL relays every finger as a mouse, marked
 * SDL_TOUCH_MOUSEID: the on-screen pad reads the touches themselves, but the
 * photo mode's panel has no mouse on a phone and takes this one. */
static volatile LONG s_touch_x, s_touch_y, s_touch_buttons, s_touch_seen;
#endif

static int eng_sdl_video(void)
{
    static int ok = -1;
    if (ok < 0) {
        ok = SDL_InitSubSystem(SDL_INIT_VIDEO) ? 1 : 0;   /* true is success in SDL 3 */
        if (!ok) fprintf(stderr, "[RSX vulkan] SDL video: %s\n", SDL_GetError());
    }
    return ok;
}

static void eng_screen_size(u32* w, u32* h)
{
    /* the display the window is on, else the primary one; 0 is no display */
    const SDL_DisplayMode* dm = NULL;
    if (eng_sdl_video()) {
        SDL_DisplayID d = s_hwnd ? SDL_GetDisplayForWindow(s_hwnd) : 0;
        if (!d) d = SDL_GetPrimaryDisplay();
        if (d) dm = SDL_GetDesktopDisplayMode(d);   /* SDL's own: not ours to free */
    }
    if (dm && dm->w > 0 && dm->h > 0) {
        *w = (u32)dm->w; *h = (u32)dm->h;
    } else {
        *w = 1920; *h = 1080;
    }
}

static bool SDLCALL eng_sdl_lifecycle_watch(void* userdata, SDL_Event* ev)
{
    (void)userdata;
    if (!ev) return true;
    switch (ev->type) {
#ifdef __ANDROID__
    case SDL_EVENT_DID_ENTER_BACKGROUND:
        __atomic_store_n(&s_fg_turbo_pending, 0, __ATOMIC_RELEASE);
        dod3_android_on_background();
        break;
#endif
    case SDL_EVENT_DID_ENTER_FOREGROUND:
        __atomic_store_n(&s_fg_resume, 1, __ATOMIC_RELEASE);
#ifdef __ANDROID__
        __atomic_store_n(&s_fg_turbo_pending, 1, __ATOMIC_RELEASE);
#endif
        break;
    default:
        break;
    }
    return true;
}

static SDL_Window* eng_create_window(u32 width, u32 height, const char* title)
{
    if (!eng_sdl_video()) return NULL;
    SDL_DisableScreenSaver();   /* SetThreadExecutionState's counterpart */
    /* Shown (SDL 3 shows a window unless told not to), centred, in the
     * display's own pixels. Full screen with no mode chosen is the desktop's
     * mode in a borderless window (SDL 2's FULLSCREEN_DESKTOP). */
    SDL_WindowFlags flags = SDL_WINDOW_VULKAN | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    flags |= s_display != DISP_WINDOWED ? SDL_WINDOW_FULLSCREEN : SDL_WINDOW_RESIZABLE;
    SDL_Window* w = NULL;
    const SDL_PropertiesID props = SDL_CreateProperties();
    if (props) {
        SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title ? title : "ps3recomp (Vulkan)");
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED);
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED);
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, (Sint64)width);
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, (Sint64)height);
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, (Sint64)flags);
        w = SDL_CreateWindowWithProperties(props);
        SDL_DestroyProperties(props);
    }
    if (!w) fprintf(stderr, "[RSX vulkan] SDL_CreateWindow: %s\n", SDL_GetError());
    else {
        s_focused = (SDL_GetWindowFlags(w) & SDL_WINDOW_INPUT_FOCUS) != 0;
        SDL_AddEventWatch(eng_sdl_lifecycle_watch, NULL);
    }
    return w;
}

/* On the window's thread: the port's cursor for the window's height
 * (rsx_host_mouse_cursor), made again when its images or the height call for
 * another size; NULL: none, the system's arrow. */
static SDL_Cursor* eng_port_cursor(void)
{
    static SDL_Cursor* made;
    static int made_gen = -1, made_k = -1;
    int w = 0, h = 0, gen = 0;
    RsxCursorImage im;
    SDL_GetWindowSizeInPixels(s_hwnd, &w, &h);
    const int k = rsx_host_mouse_cursor_images(h, &im, &gen);
    if (k < 0) {
        if (made) { SDL_SetCursor(SDL_GetDefaultCursor()); SDL_DestroyCursor(made); made = NULL; }
        made_k = -1;
        return NULL;
    }
    if (gen != made_gen || k != made_k) {
        SDL_Surface* sf = SDL_CreateSurfaceFrom(im.w, im.h, SDL_PIXELFORMAT_RGBA32, (void*)im.rgba, im.w * 4);
        SDL_Cursor* c = sf ? SDL_CreateColorCursor(sf, im.hot_x, im.hot_y) : NULL;
        if (sf) SDL_DestroySurface(sf);
        if (!c) fprintf(stderr, "[RSX vulkan] the port's cursor: %s\n", SDL_GetError());
        else fprintf(stderr, "[RSX vulkan] the port's cursor, %d pixels (the window %d tall)\n", im.h, h);
        if (made) { if (SDL_GetCursor() == made) SDL_SetCursor(c ? c : SDL_GetDefaultCursor()); SDL_DestroyCursor(made); }
        made = c;
        made_gen = gen;
        made_k = k;
    }
    return made;
}

/* On the window's thread: take the cursor (relative mode: hidden, held in
 * the window, motion unaccelerated) while it is asked for and the window has
 * the focus, give it back otherwise. */
static void eng_mouse_apply(void)
{
    if (!s_hwnd) return;
    const int hold = s_m_want && s_focused && !(SDL_GetWindowFlags(s_hwnd) & SDL_WINDOW_MINIMIZED);
    if (SDL_GetWindowRelativeMouseMode(s_hwnd) != (hold != 0)) SDL_SetWindowRelativeMouseMode(s_hwnd, hold != 0);
    if (hold && !s_m_held) {   /* what the mouse did while it was someone else's is not ours */
        InterlockedExchange(&s_m_dx, 0);
        InterlockedExchange(&s_m_dy, 0);
        InterlockedExchange(&s_m_wheel, 0);
        s_m_frac_x = s_m_frac_y = s_m_frac_wheel = 0.0f;
    }
    InterlockedExchange(&s_m_held, hold ? 1 : 0);
    /* The cursor over the window: hidden while it has the focus, taken or not
     * -- a pad player has no use for it, and on a Steam Deck the trackpad
     * moves it whether or not the game reads the mouse -- unless the port
     * asks for it while free (its menus take the pointer). */
    static int shown = -1;
    const int show = !s_focused || (!hold && s_m_free == RSX_MOUSE_FREE_SHOWN);
    if (show != shown) { if (show) SDL_ShowCursor(); else SDL_HideCursor(); shown = show; }
    /* its shape: the port's while free and shown for its menus, else the system's */
    SDL_Cursor* port = s_focused && !hold && s_m_free == RSX_MOUSE_FREE_SHOWN ? eng_port_cursor() : NULL;
    SDL_Cursor* want = port ? port : SDL_GetDefaultCursor();
    if (want && SDL_GetCursor() != want) SDL_SetCursor(want);
}

/* The whole counts of a float amount; the rest stays in *frac. */
static int eng_whole(float* frac, float amount)
{
    *frac += amount;
    const int n = (int)*frac;
    *frac -= (float)n;
    return n;
}

static void eng_sdl_event(const SDL_Event* e)
{
    switch (e->type) {
    case SDL_EVENT_QUIT: s_window_closed = 1; break;
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED: s_window_closed = 1; break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
        s_focused = 1;
#ifdef __ANDROID__
        dod3_android_on_focus_gained();
#endif
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        s_focused = 0;
        memset((void*)s_key_down, 0, sizeof s_key_down);
        InterlockedExchange(&s_mouse_buttons, 0);
#ifdef __ANDROID__
        InterlockedExchange(&s_touch_buttons, 0);
        InterlockedExchange(&s_touch_seen, 0);
#endif
        break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        if ((unsigned)e->key.scancode < SDL_SCANCODE_COUNT)
            s_key_down[e->key.scancode] = e->type == SDL_EVENT_KEY_DOWN;
        /* Escape closes the window unless the port wants the key (Alt+F4 always does) */
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_ESCAPE && s_escape_closes)
            s_window_closed = 1;
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        /* A finger is not a mouse button. SDL sends a mouse button for every
         * touch it relays, marked with SDL_TOUCH_MOUSEID, and the port's
         * on-screen pad reads the touches themselves: taken for the mouse's,
         * a tap anywhere presses whatever Mouse1 is bound to (the pad's
         * square), so every touch outside the pad attacked. The photo mode's
         * panel is the one place a finger is a mouse (Android has no other):
         * its own state is kept apart. */
        /* SDL's 1 left, 2 middle, 3 right, 4 and 5 the side buttons */
        static const int map[6] = { -1, 0, 2, 1, 3, 4 };
        const int b = e->button.button < 6 ? map[e->button.button] : -1;
        if (b < 0) break;
        if (e->button.which == SDL_TOUCH_MOUSEID) {
#ifdef __ANDROID__
            if (s_hwnd) {
                int ww = 0, wh = 0;
                SDL_GetWindowSize(s_hwnd, &ww, &wh);
                if (ww > 0 && wh > 0) {
                    InterlockedExchange(&s_touch_x, (LONG)(e->button.x / (float)ww * 1e6f));
                    InterlockedExchange(&s_touch_y, (LONG)(e->button.y / (float)wh * 1e6f));
                }
            }
            LONG t = s_touch_buttons;
            t = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN ? (t | (1 << b)) : (t & ~(1 << b));
            InterlockedExchange(&s_touch_buttons, t);
            InterlockedExchange(&s_touch_seen, 1);
#endif
            break;
        }
#ifdef __ANDROID__
        InterlockedExchange(&s_touch_seen, 0);   /* a real mouse's: it is the panel's now */
#endif
        LONG m = s_mouse_buttons;
        m = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN ? (m | (1 << b)) : (m & ~(1 << b));
        InterlockedExchange(&s_mouse_buttons, m);
        break;
    }
    case SDL_EVENT_MOUSE_MOTION:
        if (e->motion.which == SDL_TOUCH_MOUSEID) {   /* a finger's, as above */
#ifdef __ANDROID__
            if (s_hwnd) {
                int ww = 0, wh = 0;
                SDL_GetWindowSize(s_hwnd, &ww, &wh);
                if (ww > 0 && wh > 0) {
                    InterlockedExchange(&s_touch_x, (LONG)(e->motion.x / (float)ww * 1e6f));
                    InterlockedExchange(&s_touch_y, (LONG)(e->motion.y / (float)wh * 1e6f));
                    InterlockedExchange(&s_touch_seen, 1);
                }
            }
#endif
            break;
        }
#ifdef __ANDROID__
        InterlockedExchange(&s_touch_seen, 0);   /* a real mouse's: it is the panel's now */
#endif
        if (s_m_held) {
            InterlockedExchangeAdd(&s_m_dx, eng_whole(&s_m_frac_x, e->motion.xrel));
            InterlockedExchangeAdd(&s_m_dy, eng_whole(&s_m_frac_y, e->motion.yrel));
        } else if (s_hwnd) {   /* the cursor, free, over the window (motion comes only then) */
            int ww = 0, wh = 0;
            SDL_GetWindowSize(s_hwnd, &ww, &wh);
            if (ww > 0 && wh > 0) {
                InterlockedExchange(&s_cur_x, (LONG)(e->motion.x / (float)ww * 1e6f));
                InterlockedExchange(&s_cur_y, (LONG)(e->motion.y / (float)wh * 1e6f));
                InterlockedExchange(&s_cur_in, 1);
            }
        }
        break;
    case SDL_EVENT_WINDOW_MOUSE_ENTER: InterlockedExchange(&s_cur_in, 1); break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE: InterlockedExchange(&s_cur_in, 0); break;
    case SDL_EVENT_MOUSE_WHEEL:
        if (e->wheel.which == SDL_TOUCH_MOUSEID) break;    /* a finger's, as above */
        if (s_m_held || (s_focused && s_m_free != RSX_MOUSE_FREE_DEFAULT)) {
            const float y = e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e->wheel.y : e->wheel.y;
            InterlockedExchangeAdd(&s_m_wheel, eng_whole(&s_m_frac_wheel, y));
        }
        break;
    }
}

int rsx_vulkan_engine_key_down(unsigned scancode)
{
    return scancode < SDL_SCANCODE_COUNT && s_key_down[scancode];
}
int rsx_vulkan_engine_mouse_button_down(unsigned button) { return button < 5 && (s_mouse_buttons >> button) & 1; }
int rsx_vulkan_engine_window_focused(void) { return s_hwnd && s_focused; }
int rsx_vulkan_engine_cursor(float* x, float* y, unsigned* buttons)
{
#ifdef __ANDROID__
    /* A finger over the photo mode's panel: the panel's own mouse (see the
     * touch state above). A real mouse, if one is plugged in, uses the
     * window's below. */
    if (s_hwnd && s_touch_seen) {
        *x = (float)s_touch_x / 1e6f;
        *y = (float)s_touch_y / 1e6f;
        *buttons = (unsigned)s_touch_buttons;
        return 1;
    }
#endif
    if (!s_hwnd || !s_focused || s_m_held || !s_cur_in) return 0;
    *x = (float)s_cur_x / 1e6f;
    *y = (float)s_cur_y / 1e6f;
    *buttons = (unsigned)s_mouse_buttons;
    return 1;
}

/* rsx_host_mouse.h: the engine's window has them on Linux (rsx_host_mouse.c
 * leaves them to it). Requests are applied at the next pump. */
void rsx_host_mouse_capture(int on) { InterlockedExchange(&s_m_want, on ? 1 : 0); }
int rsx_host_mouse_captured(void) { return (int)s_m_held; }
void rsx_host_mouse_take_motion(int* dx, int* dy)
{
    *dx = (int)InterlockedExchange(&s_m_dx, 0);
    *dy = (int)InterlockedExchange(&s_m_dy, 0);
}
int rsx_host_mouse_take_wheel(void) { return (int)InterlockedExchange(&s_m_wheel, 0); }
void rsx_host_window_escape_closes(int on) { InterlockedExchange(&s_escape_closes, on ? 1 : 0); }
void rsx_host_mouse_free(int mode)
{
    InterlockedExchange(&s_m_free, mode >= RSX_MOUSE_FREE_DEFAULT && mode <= RSX_MOUSE_FREE_HIDDEN ? mode : 0);
}
int rsx_host_mouse_pointer(float* x, float* y, unsigned* buttons)
{
    unsigned b = 0;
    if (!rsx_vulkan_engine_cursor(x, y, &b)) return 0;
    *buttons = b & 7u;
    return 1;
}
void rsx_host_mouse_attach(void* hwnd) { (void)hwnd; }
int rsx_host_mouse_message(void* hwnd, unsigned msg, uintptr_t wp, intptr_t lp, intptr_t* result)
{
    (void)hwnd; (void)msg; (void)wp; (void)lp; (void)result;
    return 0;
}
#endif

/* ---- shaders and pipelines ---------------------------------------------------------- */

/* Shaders declare SignedZeroInfNanPreserve (SPIR-V float controls) where the
 * device keeps it (shaderSignedZeroInfNanPreserveFloat32): NaN, infinities and
 * signed zeros as IEEE says. Our programs rely on that: the fragment programs'
 * NaN guard is `x == x`, the game's own arithmetic runs into NaN and infinity
 * as the RSX defined them. A driver that compiles with fast math may fold the
 * guard and reorder the rest -- MoltenVK does unless a shader asks for this
 * mode (the Android emulator on a Mac, through gfxstream): the blood on Zero's
 * white dress came out as black blotches (red on Metal, which turns fast math
 * off for itself, and on the Deck's RADV). Added here, as the module is made,
 * so the SPIR-V cache stays the same on every device. RSX_VK_PRESERVE_NAN=0
 * leaves it out, =1 adds it whatever the device says (a test). */
static int s_zin_preserve;
static u32 eng_spv_preserve_nan(const u32* in, u32 n, u32** out)
{
    *out = NULL;
    if (n < 5 || in[0] != 0x07230203u) return 0;
    u32 caps_end = 5, modes_at = 0, nentry = 0, entries[8];
    for (u32 i = 5; i < n;) {
        const u32 wc = in[i] >> 16, op = in[i] & 0xFFFFu;
        if (!wc || i + wc > n) return 0;
        if (op == 17u) { if (in[i + 1] == 4466u) return 0; caps_end = i + wc; }        /* OpCapability (already there) */
        if (op == 15u && nentry < 8) entries[nentry++] = in[i + 2];                      /* OpEntryPoint */
        if (op == 15u || op == 16u || op == 331u) modes_at = i + wc;                     /* ... OpExecutionMode(Id) */
        else if (modes_at && op != 15u && op != 16u && op != 331u) break;
        i += wc;
    }
    if (!nentry || !modes_at) return 0;
    static const char ext[] = "SPV_KHR_float_controls";                                /* 22 + NUL: 6 words */
    const int need_ext = in[1] < 0x00010400u;                                           /* core from SPIR-V 1.4 */
    const u32 add = 2u + (need_ext ? 7u : 0u) + 4u * nentry;
    u32* w = (u32*)malloc((size_t)(n + add) * 4u);
    if (!w) return 0;
    u32 o = 0;
    memcpy(w, in, caps_end * 4u); o = caps_end;
    w[o++] = (2u << 16) | 17u; w[o++] = 4466u;                                           /* OpCapability SignedZeroInfNanPreserve */
    if (need_ext) {
        w[o++] = (7u << 16) | 10u;                                                       /* OpExtension */
        memset(&w[o], 0, 24); memcpy(&w[o], ext, sizeof ext); o += 6;
    }
    memcpy(&w[o], &in[caps_end], (modes_at - caps_end) * 4u); o += modes_at - caps_end;
    for (u32 k = 0; k < nentry; k++) {                                                   /* OpExecutionMode %main SignedZeroInfNanPreserve 32 */
        w[o++] = (4u << 16) | 16u; w[o++] = entries[k]; w[o++] = 4461u; w[o++] = 32u;
    }
    memcpy(&w[o], &in[modes_at], (n - modes_at) * 4u); o += n - modes_at;
    *out = w;
    return o;
}

static VkShaderModule eng_module_build(const char* hlsl, int stage, const char* what)
{
    u32* words = NULL; char log[2048];
    const u32 n = rsx_hlsl_to_spirv(hlsl, stage, &words, log, sizeof log);
    if (!n) {
        static int k = 0;
        if (k < 32 && ++k) fprintf(stderr, "[rsx engine/vulkan] %s: HLSL -> SPIR-V failed: %.900s\n", what, log);
        return VK_NULL_HANDLE;
    }
    u32* pres = NULL;
    const u32 np = s_zin_preserve ? eng_spv_preserve_nan(words, n, &pres) : 0;
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    mi.codeSize = (size_t)(np ? np : n) * 4u; mi.pCode = np ? pres : words;
    VkShaderModule m = VK_NULL_HANDLE;
    const VkResult r = vkCreateShaderModule(s_dev, &mi, NULL, &m);
    free(words); free(pres);
    return r == VK_SUCCESS ? m : VK_NULL_HANDLE;
}

/* A shader module for the HLSL text, translated once whatever references it:
 * a thread that meets a translation in progress waits for that one (many of a
 * title's pipelines share a vertex program). A failed one stays in the table
 * without a module and is tried again by the next that asks. */
static VkShaderModule eng_module(const char* hlsl, int stage, const char* what)
{
    const u64 hash = fnv1a64(hlsl, strlen(hlsl), 1469598103934665603ull ^ (u64)stage);
    EngModule* e = NULL;
    AcquireSRWLockExclusive(&s_mod_lock);
    for (u32 i = 0; i < s_mod_count && !e; i++) if (s_mod[i].hash == hash) e = &s_mod[i];
    while (e && e->building) SleepConditionVariableSRW(&s_mod_cond, &s_mod_lock, INFINITE, 0);
    if (e && e->mod) { const VkShaderModule m = e->mod; ReleaseSRWLockExclusive(&s_mod_lock); return m; }
    if (!e && s_mod_count < ENG_MAX_MODULES) { e = &s_mod[s_mod_count++]; e->hash = hash; e->mod = VK_NULL_HANDLE; }
    if (e) e->building = 1;
    ReleaseSRWLockExclusive(&s_mod_lock);
    const VkShaderModule m = eng_module_build(hlsl, stage, what);
    /* object motion's builds start from the vertex program's text (rsx_vulkan_upscale.inc) */
    char* keep = m && e && stage == RSX_SPV_STAGE_VERTEX && g_rsx_motion_on && !e->text ? _strdup(hlsl) : NULL;
    if (e) {
        AcquireSRWLockExclusive(&s_mod_lock);
        e->mod = m; e->building = 0;
        if (keep && !e->text) { e->text = keep; keep = NULL; }
        WakeAllConditionVariable(&s_mod_cond);
        ReleaseSRWLockExclusive(&s_mod_lock);
    }
    free(keep);
    return m;
}
/* The text a vertex module was made from, when kept (object motion). */
static const char* eng_module_text(VkShaderModule mod)
{
    const char* t = NULL;
    AcquireSRWLockExclusive(&s_mod_lock);
    for (u32 i = 0; i < s_mod_count && !t; i++) if (s_mod[i].mod == mod) t = s_mod[i].text;
    ReleaseSRWLockExclusive(&s_mod_lock);
    return t;
}

/* Which fragment units a program declares as TextureCube ("TextureCube
 * rsx_tex<u>"), so an empty unit gets a cube-shaped null. */
static u32 eng_cube_mask(const char* ps)
{
    u32 m = 0;
    for (const char* q = ps; (q = strstr(q, "TextureCube")) != NULL; q += 11) {
        const char* t = strstr(q, "rsx_tex");
        if (!t || t - q > 24) continue;
        const int u = atoi(t + 7);
        if (u >= 0 && u < 16) m |= 1u << u;
    }
    return m;
}

/* samples: 1, or s_ms_n for the MSAA builds. plane: with the HDR highlight
 * plane as one more attachment (eng_pso_plane). Any thread; of p it reads what
 * does not change once the pipeline is in the table. */
static VkPipeline eng_build_pso(const EngPipeline* p, int cls, VkShaderModule fs, VkSampleCountFlagBits samples, int plane)
{
    VkPipelineShaderStageCreateInfo st[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
                                              { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = p->vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";

    VkVertexInputBindingDescription vb = { 0, p->stride, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[RSX_DSP_NUM_VERTEX_ATTR];
    for (u32 s = 0; s < p->nattr; s++) {   /* location = layout slot (the Metal path's rule) */
        va[s].location = s; va[s].binding = 0; va[s].format = VK_FORMAT_R32G32B32A32_SFLOAT; va[s].offset = s * 16u;
    }
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = p->nattr ? 1 : 0; vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = p->nattr; vi.pVertexAttributeDescriptions = va;

    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = cls == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : cls == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                                                   : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vps.viewportCount = 1; vps.scissorCount = 1;

    const rsx_be_render_state* rs = &p->rs;
    VkPipelineRasterizationStateCreateInfo rz = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rz.polygonMode = VK_POLYGON_MODE_FILL; rz.lineWidth = 1.0f;
    rz.cullMode = VK_CULL_MODE_NONE;
    if (rs->cull_enable && rs->cull_face)
        rz.cullMode = rs->cull_face == 0x0404u ? VK_CULL_MODE_FRONT_BIT
                    : rs->cull_face == 0x0405u ? VK_CULL_MODE_BACK_BIT
                    : rs->cull_face == 0x0408u ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_NONE;
    /* D3D's winding carries over unchanged under the negative viewport. */
    rz.frontFace = rs->front_face == 0x0901u ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    VkPipelineRasterizationConservativeStateCreateInfoEXT rzc = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT };
    rzc.conservativeRasterizationMode = VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT;
    if (p->conservative) rz.pNext = &rzc;
    /* Polygon offset is dynamic (the draw's own factor and bias). Helpers
     * have no depth attachment, so they do not take the state: an unset
     * dynamic depth bias is undefined on a pipeline that lists it. AMD's
     * D32 unit is not 2^-24; FORCE_UNORM makes one unit that step. */
    VkDepthBiasRepresentationInfoEXT brep = { VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT };
    if (!p->no_depth) {
        rz.depthBiasEnable = VK_TRUE;
        if (s_bias_unorm) {
            brep.depthBiasRepresentation = VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT;
            if (p->conservative) rzc.pNext = &brep;
            else rz.pNext = &brep;
        }
    }

    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = samples;

    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = rs->depth_test ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = (rs->depth_test && rs->depth_write) ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp = rs->depth_test ? gcm_cmp(rs->depth_func) : VK_COMPARE_OP_ALWAYS;
    if (rs->stencil_enable) {
        ds.stencilTestEnable = VK_TRUE;
        ds.front.compareOp = gcm_cmp(rs->s_func);
        ds.front.failOp = gcm_stencil_op(rs->s_fail);
        ds.front.depthFailOp = gcm_stencil_op(rs->s_zfail);
        ds.front.passOp = gcm_stencil_op(rs->s_zpass);
        ds.front.compareMask = rs->s_func_mask & 0xFFu;
        ds.front.writeMask = rs->s_write_mask & 0xFFu;
        ds.back = ds.front;
        if (rs->stencil_two_sided) {
            ds.back.compareOp = gcm_cmp(rs->bs_func);
            ds.back.failOp = gcm_stencil_op(rs->bs_fail);
            ds.back.depthFailOp = gcm_stencil_op(rs->bs_zfail);
            ds.back.passOp = gcm_stencil_op(rs->bs_zpass);
        }
    }

    VkColorComponentFlags wm = 0;
    if ((rs->color_mask >>  0) & 0xFF) wm |= VK_COLOR_COMPONENT_B_BIT;
    if ((rs->color_mask >>  8) & 0xFF) wm |= VK_COLOR_COMPONENT_G_BIT;
    if ((rs->color_mask >> 16) & 0xFF) wm |= VK_COLOR_COMPONENT_R_BIT;
    if ((rs->color_mask >> 24) & 0xFF) wm |= VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendAttachmentState ba = {0};
    ba.colorWriteMask = wm;
    if (rs->blend_enable) {
        ba.blendEnable = VK_TRUE;
        ba.srcColorBlendFactor = gcm_blend_factor(rs->sf_rgb, 0);
        ba.dstColorBlendFactor = gcm_blend_factor(rs->df_rgb, 0);
        ba.colorBlendOp = gcm_blend_op(rs->eq_rgb);
        ba.srcAlphaBlendFactor = gcm_blend_factor(rs->sf_a, 1);
        ba.dstAlphaBlendFactor = gcm_blend_factor(rs->df_a, 1);
        ba.alphaBlendOp = gcm_blend_op(rs->eq_a);
    }
    VkPipelineColorBlendAttachmentState bas[RSX_BE_MAX_COLOR_TARGETS];
    VkFormat fmts[RSX_BE_MAX_COLOR_TARGETS];
    u32 natt = p->rt_count;
    for (u32 r = 0; r < natt; r++) { bas[r] = ba; fmts[r] = p->rt_fmt; }
    if (plane && natt < RSX_BE_MAX_COLOR_TARGETS) {   /* the plane: written whole, never blended */
        if (s_has_independent_blend != 0) {
            memset(&bas[natt], 0, sizeof bas[natt]);
            bas[natt].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                       VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        } else {
            bas[natt] = natt ? bas[0] : ba;
        }
        fmts[natt++] = VK_FORMAT_R32G32_UINT;   /* packed (rsx_draw_backend.hdr_plane_packed) */
    }
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = natt; cb.pAttachments = bas;

    VkDynamicState dyn[12] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                               VK_DYNAMIC_STATE_STENCIL_REFERENCE };
    u32 ndyn = 3;
    if (!p->no_depth) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
    if (s_has_dyn_topo) dyn[ndyn++] = VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY;
    if (s_has_eds) {
        dyn[ndyn++] = VK_DYNAMIC_STATE_CULL_MODE_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_FRONT_FACE_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT;
    }
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = ndyn; dy.pDynamicStates = dyn;

    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    ri.colorAttachmentCount = natt; ri.pColorAttachmentFormats = fmts;
    ri.depthAttachmentFormat = p->no_depth ? VK_FORMAT_UNDEFINED : ENG_DEPTH_FMT;
    ri.stencilAttachmentFormat = ri.depthAttachmentFormat;

    VkGraphicsPipelineCreateInfo gi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    if (s_has_dyn_rendering) {
        gi.pNext = &ri;
    } else {
        u8 cloads[RSX_BE_MAX_COLOR_TARGETS];
        for (u32 r = 0; r < natt; r++) cloads[r] = (u8)VK_ATTACHMENT_LOAD_OP_LOAD;
        gi.renderPass = eng_get_rp(natt, fmts, cloads,
                                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                   ri.depthAttachmentFormat,
                                   (u8)VK_ATTACHMENT_LOAD_OP_LOAD, 0,
                                   VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                   VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                   samples);
        if (!gi.renderPass) return VK_NULL_HANDLE;
    }
    gi.stageCount = 2; gi.pStages = st;
    gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia; gi.pViewportState = &vps;
    gi.pRasterizationState = &rz; gi.pMultisampleState = &ms; gi.pDepthStencilState = &ds;
    gi.pColorBlendState = &cb; gi.pDynamicState = &dy; gi.layout = s_pl;
    VkPipeline pso = VK_NULL_HANDLE;
    AcquireSRWLockShared(&s_pc_lock);
    const VkResult r = vkCreateGraphicsPipelines(s_dev, s_pipeline_cache, 1, &gi, NULL, &pso);
    ReleaseSRWLockShared(&s_pc_lock);
    if (r != VK_SUCCESS) {
        static int n = 0;
        if (n < 16 && ++n) fprintf(stderr, "[rsx engine/vulkan] pipeline failed: %d\n", (int)r);
        return VK_NULL_HANDLE;
    }
    __atomic_add_fetch(&s_pc_dirty, 1u, __ATOMIC_RELEASE);
    return pso;
}

/* A fragment program at an internal resolution: `scale`, s_scale for the
 * scene's targets (eng_fp_module), s_out_scale for a display buffer's
 * frame-size image (eng_pso_out). WPOS (input.position) arrives in host
 * pixels at a raised internal resolution: divided back, as the D3D12 backend
 * does, by a literal baked into the text -- at 1.0 the text is the
 * translator's own, the one the shipped SPIR-V caches hold -- and a rescale
 * rebuilds the program. With dynamic resolution on (RSX_DYNRES: the scale
 * moves while the title runs) a scene program (`live_ok`) whose text has the
 * PSConstants block takes the scale from fp_alpha.w instead, the row the
 * draw engine writes at every draw, at any scale, 1.0 included, so a step
 * does not rebuild it (*live_out 1). A frame-size image's program always
 * bakes: fp_alpha.w is the scene's scale. */
static VkShaderModule eng_fp_module_at(const char* ps_hlsl, float scale, int live_ok, int* live_out)
{
    VkShaderModule fs = VK_NULL_HANDLE;
    /* The constant block means fp_alpha.w exists (rsx_fp_decompiler.c). */
    const int live = live_ok && rsx_dynres_active() && strstr(ps_hlsl, "fp_alpha") != NULL;
    if (live_out) *live_out = 0;
    if ((live || scale != 1.0f) && strstr(ps_hlsl, "input.position")) {
        const char* needle = "input.position";
        const char* repl = live ? "(input.position*float4(fp_alpha.w, fp_alpha.w, 1.0, 1.0))"
                                : "(input.position*RSX_WPOS)";
        const size_t nl = strlen(needle), rl = strlen(repl), src_len = strlen(ps_hlsl);
        size_t n = 0;
        for (const char* q = ps_hlsl; (q = strstr(q, needle)) != NULL; q += nl) n++;
        char head[96]; size_t hl = 0;
        if (!live) {
            snprintf(head, sizeof head, "static const float4 RSX_WPOS = float4(%.8f, %.8f, 1.0, 1.0);\n",
                     1.0 / (double)scale, 1.0 / (double)scale);
            hl = strlen(head);
            static int logged;
            if (!logged && live_ok && rsx_dynres_active()) {
                logged = 1;
                fprintf(stderr, "[RSX vulkan] WPOS baked at x%.2f (program has no fp_alpha)\n", (double)scale);
            }
        }
        char* text = (char*)malloc(src_len + n * (rl - nl) + hl + 1);
        if (text) {
            char* d = text;
            if (hl) { memcpy(d, head, hl); d += hl; }
            for (const char* q = ps_hlsl;;) {
                const char* hit = strstr(q, needle);
                if (!hit) { strcpy(d, q); break; }
                memcpy(d, q, (size_t)(hit - q)); d += hit - q;
                memcpy(d, repl, rl); d += rl;
                q = hit + nl;
            }
            fs = eng_module(text, RSX_SPV_STAGE_FRAGMENT, "fp");
            free(text);
            if (fs && live_out) *live_out = live;
        }
    }
    if (!fs) fs = eng_module(ps_hlsl, RSX_SPV_STAGE_FRAGMENT, "fp");
    return fs;
}
static VkShaderModule eng_fp_module(const char* ps_hlsl, int* live_out)
{
    return eng_fp_module_at(ps_hlsl, s_scale, 1, live_out);
}

/* The programs the snapshot switches know are recognised by the text the
 * translator made of them when they were looked at (its length and FNV-1a).
 * That text has grown since: every vertex program now carries the point-size
 * blocks (rsx_vp_decompiler.h). A vertex program's text less those blocks is
 * the text that was looked at, so it is hashed without them. */
static u64 eng_snap_vs_hash(const char* hlsl, size_t* len_out)
{
    static const char* const cut[] = { RSX_VP_HLSL_PSIZE_MEMBER, RSX_VP_HLSL_PSIZE_ROW, RSX_VP_HLSL_PSIZE_FUNC,
                                       RSX_VP_HLSL_PSIZE_STORE("o[6].x") };
    static size_t cut_len[4];
    if (!cut_len[0]) for (u32 k = 0; k < 4; k++) cut_len[k] = strlen(cut[k]);
    u64 h = 1469598103934665603ull;
    size_t n = 0;
    for (const char* p = hlsl; *p;) {
        u32 k = 0;
        if (*p == '#') for (; k < 4; k++) if (!strncmp(p, cut[k], cut_len[k])) break;
        if (*p == '#' && k < 4) { p += cut_len[k]; continue; }
        h ^= (u8)*p++;
        h *= 1099511628211ull;
        n++;
    }
    *len_out = n;
    return h;
}

/* The fragment programs: two soft-particle readers (1, 2) and a writer that
 * leaves alpha as it is (3). The first of each pair is the text of the
 * translator they were looked at with; the second, the same program as the
 * translator writes it since it clamps a source operand to its precision. */
static int eng_snap_fp_kind(size_t len, u64 hash)
{
    static const struct { size_t len; u64 hash; int kind; } known[] = {
        { 5373, 0x6913a23a6ffb37ceull, 1 }, { 5442, 0x852f3fc5e0383977ull, 2 }, { 3119, 0xb05289fbe01da8fcull, 3 },
    };
    for (u32 i = 0; i < sizeof known / sizeof known[0]; i++)
        if (known[i].len == len && known[i].hash == hash) return known[i].kind;
    return 0;
}

/* RSX_SNAPSHOT_FIND=<folder>: every pipeline on the reviewed vertex program
 * or on one of the fragment programs is named in the log, and its fragment
 * program's text is written there (ps_<length>_<hash>.hlsl), to look at. */
static void eng_snap_find(const EngPipeline* p, const char* vs, size_t vs_len, u64 vs_hash, const char* ps, size_t ps_len,
                          u64 ps_hash, u32 stride, u32 mask, u32 count)
{
    static const char* dir = (const char*)1;
    if (dir == (const char*)1) { dir = getenv("RSX_SNAPSHOT_FIND"); if (dir && !*dir) dir = NULL; }
    if (!dir) return;
    const int particle_layout = stride == 64 && mask == 293 && count == 4;
    if (!p->snapshot_linear_position && !p->snapshot_alpha_kind && !particle_layout) return;
    fprintf(stderr, "[snapshot-find] vs %zu/%016llx (as written %zu)%s, ps %zu/%016llx kind %d; blend %d sf_a %u df_a %u "
                    "eq_a %x mask %08x depth_write %d\n",
            vs_len, (unsigned long long)vs_hash, strlen(vs), p->snapshot_linear_position ? " REVIEWED" : "", ps_len,
            (unsigned long long)ps_hash, p->snapshot_alpha_kind, (int)p->rs.blend_enable, (unsigned)p->rs.sf_a,
            (unsigned)p->rs.df_a, (unsigned)p->rs.eq_a, (unsigned)p->rs.color_mask, (int)p->rs.depth_write);
    char path[1024];
    snprintf(path, sizeof path, "%s/ps_%zu_%016llx%s.hlsl", dir, ps_len, (unsigned long long)ps_hash,
             p->snapshot_linear_position ? "_on_reviewed_vs" : "");
    FILE* f = fopen(path, "wb");
    if (f) { fwrite(ps, 1, ps_len, f); fclose(f); }
    if (p->snapshot_linear_position || particle_layout) {
        snprintf(path, sizeof path, "%s/vs_%zu_%016llx%s.hlsl", dir, vs_len, (unsigned long long)vs_hash,
                 p->snapshot_linear_position ? "_reviewed" : "");
        f = fopen(path, "wb");
        if (f) { fwrite(vs, 1, strlen(vs), f); fclose(f); }
    }
}

/* The pipeline's entry in the table, its programs translated: an equal one
 * that is there already (the list built ahead, RSX_GUEST_PREWARM, has no keys
 * of the draw engine's to be found by), else a new one. */
static u32 eng_pipeline_entry(const char* vs_hlsl, const char* ps_hlsl, const rsx_be_render_state* rs,
                              const rsx_vertex_layout_plan* layout, u32 vertex_stride,
                              rsx_be_format rt_fmt, u32 rt_count)
{
    if (!s_dev || !vertex_stride) return 0;
    rsx_be_render_state rs_norm;
    if (s_has_eds) {
        rs_norm = *rs;
        rs_norm.cull_enable = rs_norm.cull_face = rs_norm.front_face = 0;
        rs_norm.depth_test = rs_norm.depth_write = rs_norm.depth_func = 0;
        rs = &rs_norm;
    }
    if (!rt_count) rt_count = 1;
    if (rt_count > RSX_BE_MAX_COLOR_TARGETS) rt_count = RSX_BE_MAX_COLOR_TARGETS;
    VkShaderModule vs = eng_module(vs_hlsl, RSX_SPV_STAGE_VERTEX, "vp");
    if (!vs) return 0;
    const int wp = strstr(ps_hlsl, "input.position") != NULL;
    const u32 nattr = layout->count < RSX_DSP_NUM_VERTEX_ATTR ? layout->count : RSX_DSP_NUM_VERTEX_ATTR;
    const VkFormat fmt = eng_vkfmt(rt_fmt);
    VkShaderModule fs;
    int fs_live = 0;
    for (;;) {
        const u32 gen = __atomic_load_n(&s_pipe_gen, __ATOMIC_ACQUIRE);
        fs = eng_fp_module(ps_hlsl, &fs_live);
        if (!fs) return 0;
        AcquireSRWLockExclusive(&s_pipe_lock);
        if (gen == s_pipe_gen) break;   /* else made for another resolution: again */
        ReleaseSRWLockExclusive(&s_pipe_lock);
    }
    for (u32 i = 0; i < s_pipe_count; i++) {
        const EngPipeline* q = &s_pipe[i];
        if (q->vs == vs && q->fs == fs && q->nattr == nattr && q->stride == vertex_stride && q->rt_fmt == fmt &&
            q->rt_count == rt_count && q->layout_mask == layout->mask && !memcmp(&q->rs, rs, sizeof *rs)) {
            s_pipe[i].live = 1;
            ReleaseSRWLockExclusive(&s_pipe_lock);
            return i + 1;
        }
    }
    if (s_pipe_count >= ENG_MAX_PIPES) { ReleaseSRWLockExclusive(&s_pipe_lock); return 0; }
    EngPipeline* p = &s_pipe[s_pipe_count];
    memset(p, 0, sizeof *p);
    p->vs = vs; p->fs = fs; p->fs_live = (u8)fs_live;
    p->layout_mask = layout->mask;
    if (wp) p->ps_plain = _strdup(ps_hlsl);   /* untransformed: the unscaled pass's program (and the rescale's, where it bakes) */
    p->rs = *rs;
    p->nattr = nattr;
    p->stride = vertex_stride;
    p->rt_fmt = fmt;
    p->rt_count = rt_count;
    p->cube_mask = eng_cube_mask(ps_hlsl);
    p->hdr_plane = strstr(ps_hlsl, "rsx_hdr_plane") != NULL;
    p->vs_text = g_rsx_motion_on ? eng_module_text(vs) : NULL;   /* (object motion's builds: rsx_vulkan_upscale.inc) */
    size_t vs_len = 0;
    const u64 vs_hash = eng_snap_vs_hash(vs_hlsl, &vs_len);
    p->snapshot_linear_position = vertex_stride == 64 && layout->mask == 293 &&
        layout->count == 4 && layout->attrs[0] == 0 && vs_len == 13949 && vs_hash == 0x703b54230ab7e48dull;
    const size_t ps_len=strlen(ps_hlsl);
    const u64 ps_hash=fnv1a64(ps_hlsl,ps_len,1469598103934665603ull);
    p->snapshot_alpha_kind = eng_snap_fp_kind(ps_len, ps_hash);
    if ((p->snapshot_linear_position || p->snapshot_alpha_kind) && eng_stage_cpu_copy_enabled()) {
        static u8 said[4];
        static const char* const what[4] = { "vertex program", "soft-particle reader (1)", "soft-particle reader (2)",
                                             "alpha-keeping writer" };
        const int met[2] = { p->snapshot_linear_position ? 0 : -1, p->snapshot_alpha_kind ? p->snapshot_alpha_kind : -1 };
        for (int k = 0; k < 2; k++)
            if (met[k] >= 0 && met[k] < 4 && !said[met[k]]) {
                said[met[k]] = 1;
                fprintf(stderr, "[rsx engine/vulkan] scene-feedback switches: the reviewed %s is in use\n", what[met[k]]);
            }
    }
    eng_snap_find(p, vs_hlsl, vs_len, vs_hash, ps_hlsl, ps_len, ps_hash, vertex_stride, layout->mask, layout->count);
    p->live = 1;
    const u32 h = s_pipe_count + 1;
    __atomic_store_n(&s_pipe_count, h, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&s_pipe_lock);
    return h;
}

/* ---- the pipeline list and the warm-up ---------------------------------------------
 *
 * Every pipeline built is listed in <PS3RECOMP_SPIRV_CACHE>/pipelines.list,
 * a line each: its two programs by the names of their translations in the
 * cache (rsx_hlsl_to_spirv_cache_name), then what eng_pipeline_create is
 * given besides them -- the vertex stride, the target format and count, the
 * vertex layout and the render state. No program text: the cache's files
 * hold that, and the list only names them. A Linux release ships the list
 * with its cache (tools/spirv_cache_linux.sh writes both from the
 * maintainers' guest list), and a player's sessions add what it lacks. A
 * program whose translation is not in the cache as given (a fragment
 * program rewritten for a raised RSX_SCALE) leaves its pipeline out.
 *
 * At start (rsx_vulkan_engine_init, once the draw engine is up) the listed
 * pipelines are built on low-priority threads while the game boots, through
 * eng_pipeline_create as a draw's would be, so they meet in
 * eng_pipeline_entry's table and the driver's cache. On a Steam Deck the
 * 1,897 of Drakengard 3's sweep took 8.2 s with an empty driver cache and
 * 0.5 s with a warm one, and after them the start and the first battle
 * built nothing in play (with an empty driver cache and no warm-up, 137
 * builds of 20 ms or more). eng_warmup_progress feeds the "Preparing
 * shaders" bar. RSX_VK_PIPELINE_LIST=0 neither lists nor warms up,
 * RSX_VK_WARMUP=0 lists without warming up, RSX_VK_WARMUP_THREADS=<n> (two
 * thirds of the processors). On Windows too (RSX_BACKEND=vulkan), with
 * Win32 threads at the lowest priority, as the D3D12 engine's prewarm has:
 * the warm-up was first written on POSIX threads alone. */
#define ENG_PL_VERSION 1
#define ENG_PL_SET     32768u   /* the listed lines' hashes; a power of two */
#define ENG_PL_LINE    1200
static SRWLOCK s_pl_lock = SRWLOCK_INIT;
static int s_pl_state;          /* 0: not opened yet, 1: listing, -1: off */
static FILE* s_pl_out;
static u64* s_pl_set;
static u32 s_pl_n;

static int eng_pl_path(char* buf, size_t n)
{
    const char* off = getenv("RSX_VK_PIPELINE_LIST");
    const char* d = getenv("PS3RECOMP_SPIRV_CACHE");
    if ((off && off[0] == '0') || !d || !*d) return 0;
    snprintf(buf, n, "%s/pipelines.list", d);
    return 1;
}
/* The first line: a list of another layout is not read, and is started again. */
static void eng_pl_header(char* buf, size_t n)
{
    snprintf(buf, n, "# ps3recomp Vulkan pipeline list %d: %u render-state words, %u vertex attributes",
             ENG_PL_VERSION, (unsigned)(sizeof(rsx_be_render_state) / 4u), (unsigned)RSX_DSP_NUM_VERTEX_ATTR);
}
/* 1 when the hash was not in the set and now is. Under s_pl_lock. */
static int eng_pl_set_add(u64 h)
{
    if (!h) h = 1;
    if (!s_pl_set || s_pl_n + 1u >= ENG_PL_SET / 2u) return 0;   /* full enough: list no more */
    for (u32 i = (u32)(h ^ (h >> 31)) & (ENG_PL_SET - 1u);; i = (i + 1u) & (ENG_PL_SET - 1u)) {
        if (s_pl_set[i] == h) return 0;
        if (!s_pl_set[i]) { s_pl_set[i] = h; s_pl_n++; return 1; }
    }
}
static int eng_pl_line(char* buf, size_t n, const char* vs, const char* ps, const rsx_be_render_state* rs,
                       const rsx_vertex_layout_plan* l, u32 stride, rsx_be_format rt_fmt, u32 rt_count)
{
    int k = snprintf(buf, n, "%s %s %u %u %u %x %u %u ", vs, ps, stride, (unsigned)rt_fmt, rt_count,
                     l->mask, l->stride, (unsigned)l->count);
    for (u32 i = 0; i < RSX_DSP_NUM_VERTEX_ATTR; i++)
        k += snprintf(buf + k, n - (size_t)k, "%02x", l->attrs[i]);
    k += snprintf(buf + k, n - (size_t)k, " ");
    for (u32 i = 0; i < RSX_DSP_NUM_VERTEX_ATTR; i++)
        k += snprintf(buf + k, n - (size_t)k, "%02x", (u8)l->slot_by_attr[i]);
    const u32* w = (const u32*)rs;
    for (u32 i = 0; i < sizeof *rs / 4u; i++) k += snprintf(buf + k, n - (size_t)k, " %x", w[i]);
    return k > 0 && (size_t)k < n - 1;
}
static int eng_pl_parse(const char* line, char vs[24], char ps[24], rsx_be_render_state* rs,
                        rsx_vertex_layout_plan* l, u32* stride, u32* rt_fmt, u32* rt_count)
{
    unsigned mask, lstride, count;
    int pos = 0;
    if (sscanf(line, "%20s %20s %u %u %u %x %u %u %n", vs, ps, stride, rt_fmt, rt_count, &mask, &lstride,
               &count, &pos) != 8 || !pos || count > RSX_DSP_NUM_VERTEX_ATTR)
        return 0;
    memset(l, 0, sizeof *l);
    memset(rs, 0, sizeof *rs);
    l->mask = mask; l->stride = lstride; l->count = (u8)count;
    const char* p = line + pos;
    for (u32 i = 0; i < RSX_DSP_NUM_VERTEX_ATTR; i++, p += 2) {
        unsigned b;
        if (sscanf(p, "%2x", &b) != 1) return 0;
        l->attrs[i] = (u8)b;
    }
    if (*p++ != ' ') return 0;
    for (u32 i = 0; i < RSX_DSP_NUM_VERTEX_ATTR; i++, p += 2) {
        unsigned b;
        if (sscanf(p, "%2x", &b) != 1) return 0;
        l->slot_by_attr[i] = (s8)(u8)b;
    }
    u32* w = (u32*)rs;
    for (u32 i = 0; i < sizeof *rs / 4u; i++) {
        unsigned v;
        int m = 0;
        if (sscanf(p, " %x%n", &v, &m) != 1 || !m) return 0;
        w[i] = v; p += m;
    }
    return 1;
}
/* Reads the list: into the set, and into *lines (malloc'd strings) when
 * asked -- the lines new to the set, or with every set, all of them. 1 when
 * it is of this layout. */
static int eng_pl_read(const char* path, const char* head, char*** lines, u32* nlines, int every)
{
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    char line[ENG_PL_LINE];
    int keep = 0;
    if (fgets(line, sizeof line, f)) { line[strcspn(line, "\r\n")] = 0; keep = !strcmp(line, head); }
    u32 cap = 0;
    while (keep && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0] || line[0] == '#') continue;
        const int fresh = eng_pl_set_add(fnv1a64(line, strlen(line), 1469598103934665603ull));
        if ((!fresh && !every) || !lines) continue;
        if (*nlines == cap) {
            char** grown = (char**)realloc(*lines, (cap = cap ? cap * 2u : 1024u) * sizeof(char*));
            if (!grown) break;
            *lines = grown;
        }
        if (((*lines)[*nlines] = _strdup(line)) != NULL) (*nlines)++;
    }
    fclose(f);
    return keep;
}
/* The list opened to add to, the first time (lines: what it holds, for the
 * warm-up). Under s_pl_lock. */
static void eng_pl_open_locked(char*** lines, u32* nlines)
{
    char path[1100], head[160];
    if (s_pl_state) {
        /* Opened already, by a pipeline built before the warm-up started (a
         * guest prewarm's): the warm-up still gets what the list holds. */
        if (s_pl_state > 0 && lines && eng_pl_path(path, sizeof path)) {
            eng_pl_header(head, sizeof head);
            fflush(s_pl_out);
            eng_pl_read(path, head, lines, nlines, 1);
        }
        return;
    }
    s_pl_state = -1;
    if (!eng_pl_path(path, sizeof path)) return;
    if (!(s_pl_set = (u64*)calloc(ENG_PL_SET, sizeof(u64)))) return;
    eng_pl_header(head, sizeof head);
    const int keep = eng_pl_read(path, head, lines, nlines, 0);
    if (!(s_pl_out = fopen(path, keep ? "a" : "w"))) return;
    if (!keep) { fprintf(s_pl_out, "%s\n", head); fflush(s_pl_out); }
    s_pl_state = 1;
}
static void eng_pl_record(const char* vs_hlsl, const char* ps_hlsl, const rsx_be_render_state* rs,
                          const rsx_vertex_layout_plan* layout, u32 stride, rsx_be_format rt_fmt, u32 rt_count)
{
    if (__atomic_load_n(&s_pl_state, __ATOMIC_ACQUIRE) < 0) return;
    char vs[24], ps[24], line[ENG_PL_LINE];
    if (!rsx_hlsl_to_spirv_cache_name(vs_hlsl, RSX_SPV_STAGE_VERTEX, vs, sizeof vs) ||
        !rsx_hlsl_to_spirv_cache_name(ps_hlsl, RSX_SPV_STAGE_FRAGMENT, ps, sizeof ps) ||
        !eng_pl_line(line, sizeof line, vs, ps, rs, layout, stride, rt_fmt, rt_count))
        return;
    const u64 h = fnv1a64(line, strlen(line), 1469598103934665603ull);
    AcquireSRWLockExclusive(&s_pl_lock);
    eng_pl_open_locked(NULL, NULL);
    if (s_pl_state > 0 && eng_pl_set_add(h)) { fprintf(s_pl_out, "%s\n", line); fflush(s_pl_out); }
    ReleaseSRWLockExclusive(&s_pl_lock);
}

static VkPipeline eng_pso_for(u32 pipeline, int cls, int unscaled);
static u32 eng_pipeline_create(void* user, const char* vs_hlsl, const char* ps_hlsl,
                               const rsx_be_render_state* rs, const rsx_vertex_layout_plan* layout,
                               u32 vertex_stride, rsx_be_format rt_fmt, u32 rt_count)
{
    (void)user;
    const u32 h = eng_pipeline_entry(vs_hlsl, ps_hlsl, rs, layout, vertex_stride, rt_fmt, rt_count);
    /* The triangle pipeline here, on the engine's build thread, not at the
     * first draw on the walker (RSX_PSO_PREWARM=0: on first use). */
    { static int warm = -1;
      if (warm < 0) { const char* e = getenv("RSX_PSO_PREWARM"); warm = !(e && e[0] == '0'); }
      if (h && warm) eng_pso_for(h, 2, 0); }
    if (h) eng_pl_record(vs_hlsl, ps_hlsl, rs, layout, vertex_stride, rt_fmt, rt_count);
    return h;
}

#define ENG_WU_MAX_THREADS 16
static char** s_wu_lines;
static u32 s_wu_total, s_wu_next, s_wu_built, s_wu_failed, s_wu_threads_left;
static int s_wu_running, s_wu_quit;
/* 1 from the warm-up's start until the pipeline cache's saver has written
 * what it built (rsx_vulkan_encode.inc): a port that waits for the warm-up
 * (rsx_warmup_set_blocking) waits for that too. */
static int s_wu_save_wait;
static struct timespec s_wu_t0;
#ifdef _WIN32
static HANDLE s_wu_threads[ENG_WU_MAX_THREADS];
#else
static pthread_t s_wu_threads[ENG_WU_MAX_THREADS];
#endif
static int s_wu_nthreads;
static int eng_warmup_progress(rsx_warmup_state* out);
static void eng_warmup_skip(void);
static void* eng_warmup_thread(void* arg)
{
    (void)arg;
#if defined(__linux__) && !defined(PS3RECOMP_VULKAN_ENGINE_CONSOLE)   /* a console's branch above has no sys/resource.h */
    pthread_setname_np(pthread_self(), "vk warm-up");
    /* under the game's own threads: the boot goes on at its pace (a port
     * that waits for the warm-up runs nothing else meanwhile) */
    if (!rsx_warmup_blocking()) (void)setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
#endif
    /* RSX_WARMUP_DELAY_US=<n>: a test's -- n us more per entry, a slow warm-up
     * (a warm driver cache makes one take half a second) for the port's bar */
    const char* dly = getenv("RSX_WARMUP_DELAY_US");
    const long delay_us = dly ? atol(dly) : 0;
    for (;;) {
        if (__atomic_load_n(&s_wu_quit, __ATOMIC_ACQUIRE)) break;   /* skipped: the rest when first drawn */
        const u32 i = __atomic_fetch_add(&s_wu_next, 1u, __ATOMIC_ACQ_REL);
        if (i >= s_wu_total) break;
        if (delay_us > 0) Sleep((DWORD)(delay_us / 1000 > 0 ? delay_us / 1000 : 1));
        char vsn[24], psn[24];
        rsx_be_render_state rs;
        rsx_vertex_layout_plan l;
        u32 stride, fmt, cnt;
        int ok = 0;
        if (eng_pl_parse(s_wu_lines[i], vsn, psn, &rs, &l, &stride, &fmt, &cnt)) {
            int st_v = -1, st_f = -1;
            char* vs = rsx_hlsl_to_spirv_cache_text(vsn, &st_v);
            char* ps = rsx_hlsl_to_spirv_cache_text(psn, &st_f);
            if (vs && ps && st_v == RSX_SPV_STAGE_VERTEX && st_f == RSX_SPV_STAGE_FRAGMENT)
                ok = eng_pipeline_create(NULL, vs, ps, &rs, &l, stride, (rsx_be_format)fmt, cnt) != 0;
            free(vs);
            free(ps);
        }
        __atomic_add_fetch(ok ? &s_wu_built : &s_wu_failed, 1u, __ATOMIC_ACQ_REL);
        free(s_wu_lines[i]);
        s_wu_lines[i] = NULL;
    }
    if (__atomic_sub_fetch(&s_wu_threads_left, 1u, __ATOMIC_ACQ_REL) == 0) {
        struct timespec t1;
        timespec_get(&t1, TIME_UTC);
        fprintf(stderr, "[rsx engine/vulkan] warm-up: %u of %u listed pipelines built in %.2f s (%u not)%s\n",
                __atomic_load_n(&s_wu_built, __ATOMIC_ACQUIRE), s_wu_total,
                (double)(t1.tv_sec - s_wu_t0.tv_sec) + (double)(t1.tv_nsec - s_wu_t0.tv_nsec) / 1e9,
                __atomic_load_n(&s_wu_failed, __ATOMIC_ACQUIRE),
                __atomic_load_n(&s_wu_quit, __ATOMIC_ACQUIRE) ? ", skipped: the rest when first drawn" : "");
        /* every thread is past its last use of the lines (a skip leaves some unread) */
        for (u32 k = 0; k < s_wu_total; k++) free(s_wu_lines[k]);
        free(s_wu_lines);
        s_wu_lines = NULL;
        __atomic_store_n(&s_wu_running, 0, __ATOMIC_RELEASE);
    }
    return NULL;
}
#ifdef _WIN32
static DWORD WINAPI eng_warmup_thread_win(LPVOID arg)
{
    /* under the game's own threads, as the D3D12 engine's prewarm, unless
     * the game waits for it */
    if (!rsx_warmup_blocking()) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    eng_warmup_thread(arg);
    return 0;
}
#endif
static void eng_warmup_start(void)
{
    const char* off = getenv("RSX_VK_WARMUP");
    char** lines = NULL;
    u32 n = 0;
    AcquireSRWLockExclusive(&s_pl_lock);
    eng_pl_open_locked(off && off[0] == '0' ? NULL : &lines, &n);
    ReleaseSRWLockExclusive(&s_pl_lock);
    if (!n) { free(lines); return; }
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const long cpus = (long)si.dwNumberOfProcessors;
#else
    const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    /* two thirds of the cores beside the game; all but one (the window's and
     * the present's) while the game waits for it */
    long threads = rsx_warmup_blocking() ? cpus - 1 : cpus * 2 / 3;
    { const char* e = getenv("RSX_VK_WARMUP_THREADS"); if (e && *e) threads = atol(e); }
    if (threads < 1) threads = 1;
    if (threads > 16) threads = 16;
    s_wu_lines = lines;
    s_wu_total = n;
    timespec_get(&s_wu_t0, TIME_UTC);
    __atomic_store_n(&s_wu_threads_left, (u32)threads, __ATOMIC_RELEASE);
    __atomic_store_n(&s_wu_running, 1, __ATOMIC_RELEASE);
    s_wu_nthreads = 0;
    for (long t = 0; t < threads; t++) {
#ifdef _WIN32
        /* the encoder thread's stack: glslang may run on it (a fragment
         * program rewritten for a raised RSX_SCALE is not in the cache) */
        HANDLE th = CreateThread(NULL, 32u << 20, eng_warmup_thread_win, NULL, 0, NULL);
        if (th) SetThreadDescription(th, L"vk warm-up");
        s_wu_threads[s_wu_nthreads] = th;
        const int made = th != NULL;
#else
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
        const int made = pthread_create(&s_wu_threads[s_wu_nthreads], &attr, eng_warmup_thread, NULL) == 0;
        pthread_attr_destroy(&attr);
#endif
        if (made) s_wu_nthreads++;
        else __atomic_sub_fetch(&s_wu_threads_left, 1u, __ATOMIC_ACQ_REL);
    }
    if (!s_wu_nthreads) {   /* no thread: no warm-up, the list's pipelines built when first drawn */
        for (u32 k = 0; k < n; k++) free(lines[k]);
        free(lines);
        s_wu_lines = NULL;
        s_wu_total = 0;
        __atomic_store_n(&s_wu_running, 0, __ATOMIC_RELEASE);
        return;
    }
    rsx_warmup_register(eng_warmup_progress, eng_warmup_skip);
    fprintf(stderr, "[rsx engine/vulkan] warm-up: %u listed pipelines, on %d thread(s)%s\n", n, s_wu_nthreads,
            rsx_warmup_blocking() ? ", the game waiting for them" : "");
}
/* rsx_warmup.h's answers: the "Preparing shaders" bar's. */
static int eng_warmup_progress(rsx_warmup_state* out)
{
    if (!s_wu_total || !out) return 0;
    out->total = s_wu_total;
    out->built = __atomic_load_n(&s_wu_built, __ATOMIC_ACQUIRE);
    out->failed = __atomic_load_n(&s_wu_failed, __ATOMIC_ACQUIRE);
    out->running = __atomic_load_n(&s_wu_running, __ATOMIC_ACQUIRE) ||
                   __atomic_load_n(&s_wu_save_wait, __ATOMIC_ACQUIRE);   /* built, not yet saved */
    return 1;
}
static void eng_warmup_skip(void)
{
    if (!__atomic_load_n(&s_wu_running, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&s_wu_quit, 1, __ATOMIC_ACQ_REL)) return;
    fprintf(stderr, "[rsx engine/vulkan] warm-up: skip asked at %u of %u\n",
            __atomic_load_n(&s_wu_built, __ATOMIC_ACQUIRE) + __atomic_load_n(&s_wu_failed, __ATOMIC_ACQUIRE),
            s_wu_total);
}
/* Before the device goes: the bar's answers taken back, and the builders
 * stopped and waited for (each finishes the build it is in). */
static void eng_warmup_stop(void)
{
    rsx_warmup_register(NULL, NULL);
    __atomic_store_n(&s_wu_quit, 1, __ATOMIC_RELEASE);
    for (int t = 0; t < s_wu_nthreads; t++) {
#ifdef _WIN32
        WaitForSingleObject(s_wu_threads[t], INFINITE);
        CloseHandle(s_wu_threads[t]);
        s_wu_threads[t] = NULL;
#else
        pthread_join(s_wu_threads[t], NULL);
#endif
    }
    s_wu_nthreads = 0;
}
static void eng_pipeline_release(void* user, u32 pipeline)
{
    (void)user;
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (pipeline && pipeline <= s_pipe_count) s_pipe[pipeline - 1].live = 0;   /* kept: lists may name it */
    ReleaseSRWLockExclusive(&s_pipe_lock);
}

extern double g_rsx_frame_pso_ms;   /* rsx_draw_engine.c */
static DWORD s_walker_tid;
static VkPipeline eng_pso_for(u32 pipeline, int cls, int unscaled)
{
    if (!pipeline || pipeline > __atomic_load_n(&s_pipe_count, __ATOMIC_RELAXED)) return VK_NULL_HANDLE;
    EngPipeline* p = &s_pipe[pipeline - 1];
    const int alt = unscaled && p->ps_plain && s_scale != 1.0f;
    VkPipeline* slot = alt ? &p->pso1[cls] : &p->pso[cls];
    int* failed = alt ? &p->failed1[cls] : &p->failed[cls];
    u8* building = alt ? &p->building1[cls] : &p->building[cls];
    { const VkPipeline have = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
      if (have) return have; }
    if (__atomic_load_n(failed, __ATOMIC_ACQUIRE) || !p->vs) return VK_NULL_HANDLE;
    LARGE_INTEGER q0, q1, qf; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0);
    VkPipeline pso = VK_NULL_HANDLE;
    AcquireSRWLockExclusive(&s_pipe_lock);
    for (;;) {
        while (*building) SleepConditionVariableSRW(&s_pipe_cond, &s_pipe_lock, INFINITE, 0);
        pso = *slot;
        if (pso || *failed) break;
        *building = 1;
        const u32 gen = s_pipe_gen;
        VkShaderModule fs = alt ? p->fs1 : p->fs;
        ReleaseSRWLockExclusive(&s_pipe_lock);
        if (alt && !fs) fs = eng_module(p->ps_plain, RSX_SPV_STAGE_FRAGMENT, "fp (WPOS undivided)");
        pso = fs ? eng_build_pso(p, cls, fs, VK_SAMPLE_COUNT_1_BIT, 0) : VK_NULL_HANDLE;
        AcquireSRWLockExclusive(&s_pipe_lock);
        *building = 0;
        WakeAllConditionVariable(&s_pipe_cond);
        if (gen != s_pipe_gen && !alt) {   /* the resolution changed under it: with the new program */
            if (pso) vkDestroyPipeline(s_dev, pso, NULL);
            pso = VK_NULL_HANDLE;
            continue;
        }
        if (alt && fs) p->fs1 = fs;
        if (pso) __atomic_store_n(slot, pso, __ATOMIC_RELEASE);
        else __atomic_store_n(failed, 1, __ATOMIC_RELEASE);
        break;
    }
    ReleaseSRWLockExclusive(&s_pipe_lock);
    QueryPerformanceCounter(&q1);
    if (GetCurrentThreadId() == s_walker_tid)
        g_rsx_frame_pso_ms += (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
    return pso;
}

/* ---- samplers ---------------------------------------------------------------------- */

/* RSX_ANISO=<1..16> (default 16): anisotropic filtering for the textures the
 * title filters linearly and mipmaps -- the world's ground and walls, which
 * the RSX's own trilinear blurs at a glancing angle. Only for a guest
 * texture with a real mip chain bound to a linear, mipmapped sampler: render
 * targets, their views and snapshots (shadow maps, packed depth, post-process
 * inputs) carry data that spreading samples corrupts -- 16x over them put red
 * and cyan speckle on the ground and the cloth. 1 is off. */
static int s_has_aniso;
#ifdef _WIN32
extern int g_rsx_aniso;   /* rsx_d3d12_engine.c */
#else
int g_rsx_aniso;          /* 0 until read from RSX_ANISO; the port's settings page sets it live */
#endif
static int eng_aniso(void)
{
    int a = g_rsx_aniso;
    if (a <= 0) {
        const char* e = getenv("RSX_ANISO");
        a = (e && *e) ? atoi(e) : 16;
        g_rsx_aniso = a;
    }
    return a < 1 ? 1 : a > 16 ? 16 : a;
}

/* A guest texture with a mip chain (not a target, view or snapshot). */
static int eng_aniso_tex(u32 handle)
{
    const EngObj* o = eng_obj(handle);
    return o && o->kind == OBJ_TEXTURE && o->mips > 1;
}
static int eng_sampler_slot(const rsx_be_sampler_desc* d, int aniso_ok, VkFormat tex_fmt)
{
    /* under a temporal upscaler the title's mipmapped textures are sharpened
     * by a negative LOD bias (rsx_vulkan_upscale.inc, eng_mip_bias) */
    float bias = aniso_ok && d->mip_present ? eng_mip_bias() : 0.0f;
    if (bias < -s_props.limits.maxSamplerLodBias) bias = -s_props.limits.maxSamplerLodBias;
    const int force_nearest = (tex_fmt == VK_FORMAT_R32_SFLOAT && !s_r32f_linear) ||
                              (tex_fmt == VK_FORMAT_R32G32B32A32_SFLOAT && !s_rgba32f_linear);
    const int min_lin = force_nearest ? 0 : d->min_linear;
    const int mag_lin = force_nearest ? 0 : d->mag_linear;
    const int mip_lin = force_nearest ? 0 : d->mip_linear;
    aniso_ok = aniso_ok && eng_aniso() > 1 && min_lin && mag_lin && d->mip_present;
    const u64 key = ((u64)(aniso_ok ? eng_aniso() : 0) << 56) | (u64)min_lin | ((u64)mag_lin << 1)
                  | ((u64)mip_lin << 2) | ((u64)d->mip_present << 3)
                  | ((u64)d->wrap_s << 4) | ((u64)d->wrap_t << 8) | ((u64)d->wrap_r << 12)
                  | ((u64)(u32)(d->min_lod * 256.0f) << 16)
                  | ((u64)(u32)(d->max_lod * 256.0f) << 32);
    for (u32 i = 0; i < s_samp_count; i++) if (s_samp[i].key == key && s_samp[i].bias == bias) return (int)i;
    if (s_samp_count >= ENG_MAX_SAMPLERS) return -1;
    VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.minFilter = min_lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.magFilter = mag_lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mip_lin ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = gcm_wrap(d->wrap_s); si.addressModeV = gcm_wrap(d->wrap_t); si.addressModeW = gcm_wrap(d->wrap_r);
    si.minLod = d->min_lod;
    si.maxLod = d->mip_present ? d->max_lod : 0.0f;
    si.mipLodBias = bias;
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    si.maxAnisotropy = 1.0f;
    if (s_has_aniso && aniso_ok) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = (float)eng_aniso();
        if (si.maxAnisotropy > s_props.limits.maxSamplerAnisotropy) si.maxAnisotropy = s_props.limits.maxSamplerAnisotropy;
    }
    si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    VkSampler s = VK_NULL_HANDLE;
    if (vkCreateSampler(s_dev, &si, NULL, &s) != VK_SUCCESS) return -1;
    s_samp[s_samp_count].key = key; s_samp[s_samp_count].bias = bias; s_samp[s_samp_count].smp = s;
    return (int)s_samp_count++;
}

/* ---- resources ------------------------------------------------------------------------ */

/* A BC texture kept as RGBA8 (EngObj.bc_src): `rows` rows of blocks, each
 * `row_bytes` long, decoded into the staging buffer as 4*rows rows of texels. */
static void eng_upload_decoded(EngObj* o, u32 handle, u32 layer, u32 mip, u32 w, u32 h, const void* src, u32 row_bytes,
                               u32 rows)
{
    const u32 bx = row_bytes / (u32)rsx_bc_block_bytes(o->bc_src);
    if (!bx) return;
    const u32 pitch = bx * 16u;   /* 4 texels of 4 bytes a block */
    const u64 bytes = (u64)pitch * rows * 4u;
    u32 off;
    if (bytes > 0xFFFFFFFFull || !eng_stage_reserve((u32)bytes, &off)) return;
    rsx_bc_decode(o->bc_src, (const u8*)src, row_bytes, bx, rows, eng_stage_ptr(off), pitch);
    EngRecord* r = &s_rec[s_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_UPLOAD;
    r->depth = handle;
    r->up_off = off; r->up_layer = layer; r->up_mip = mip;
    r->up_w = w < bx * 4u ? w : bx * 4u;
    r->up_h = h < rows * 4u ? h : rows * 4u;
    r->up_row_texels = bx * 4u;
    r->up_rows_texels = rows * 4u;
}

static void eng_upload_rows(u32 handle, u32 layer, u32 mip, u32 w, u32 h, const void* src, u32 row_bytes, u32 rows)
{
    EngObj* o = eng_obj(handle);
    if (!o || s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    if (o->bc_src) { eng_upload_decoded(o, handle, layer, mip, w, h, src, row_bytes, rows); return; }
    const u32 bpp = eng_bpp(o->fmt);
    const int bc = fmt_is_bc(o->fmt);
    /* A row of texels (or of 4x4 blocks) the buffer can describe in texels. */
    u32 row_units = (row_bytes + bpp - 1u) / bpp;
    const u32 pitch = row_units * bpp;
    u32 off;
    if (!eng_stage_reserve(pitch * rows, &off)) return;
    u8* dst = eng_stage_ptr(off);
    if (pitch == row_bytes) memcpy(dst, src, (size_t)row_bytes * rows);
    else for (u32 y = 0; y < rows; y++) memcpy(dst + (size_t)y * pitch, (const u8*)src + (size_t)y * row_bytes, row_bytes);
    EngRecord* r = &s_rec[s_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_UPLOAD;
    r->depth = handle;
    r->up_off = off; r->up_layer = layer; r->up_mip = mip; r->up_w = w; r->up_h = h;
    r->up_row_texels = bc ? row_units * 4u : row_units;
    r->up_rows_texels = bc ? rows * 4u : rows;
}

static u32 eng_texture_create(void* user, rsx_be_format fmt, u32 w, u32 h, u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    (void)user;
    VkFormat vf = eng_vkfmt(fmt);
    int bc_src = 0;
    if (fmt_is_bc(vf) && !s_has_bc) {
        bc_src = fmt == RSX_BE_FMT_BC1 ? 1 : fmt == RSX_BE_FMT_BC2 ? 2 : 3;
        vf = VK_FORMAT_R8G8B8A8_UNORM;
    }
    const u32 handle = eng_image(OBJ_TEXTURE, vf, w, h, mips, faces,
                                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (!handle) return 0;
    EngObj* o = &s_obj[handle - 1];
    o->bc_src = bc_src;
    o->view = make_view(o->img, vf, o->faces == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D,
                        VK_IMAGE_ASPECT_COLOR_BIT, o->mips, o->faces, eng_mapping(remap, rsx_fmt));
    return handle;
}
static void eng_texture_upload(void* user, u32 handle, u32 face, u32 mip, u32 w, u32 h, const void* src, u32 row_bytes, u32 rows)
{
    (void)user;
    EngObj* o = eng_obj(handle);
    if (!o || !o->img || !src || !row_bytes || !rows) return;
    eng_upload_rows(handle, face, mip, w, h, src, row_bytes, rows);
}

static u32 eng_color_target_create(void* user, rsx_be_format fmt, u32 w, u32 h, const void* seed, u32 seed_row_bytes)
{
    (void)user;
    if (!w || !h) return 0;
    const VkFormat vf = eng_vkfmt(fmt);
    const int scaled = eng_scales(w, h);
    const u32 sw = scaled ? sc_dim(w) : w, sh = scaled ? sc_dim(h) : h;
    const u32 handle = eng_image(OBJ_COLOR, vf, sw, sh, 1, 1,
                                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (!handle) return 0;
    EngObj* o = &s_obj[handle - 1];
    o->gw = w; o->gh = h;
    o->view = make_view(o->img, vf, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
    o->att = make_view(o->img, vf, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
    if (!seed || !seed_row_bytes) eng_clear_new(handle);
    if (seed && seed_row_bytes) {
        if (sw == w && sh == h) eng_upload_rows(handle, 0, 0, w, h, seed, seed_row_bytes, h);
        else {
            const u32 bpp = eng_bpp(vf);
            u8* big = (u8*)malloc((size_t)sw * bpp * sh);
            if (big) {
                for (u32 y = 0; y < sh; y++) {
                    const u8* srow = (const u8*)seed + (size_t)((u64)y * h / sh) * seed_row_bytes;
                    u8* drow = big + (size_t)y * sw * bpp;
                    for (u32 x = 0; x < sw; x++)
                        memcpy(drow + (size_t)x * bpp, srow + (size_t)((u64)x * w / sw) * bpp, bpp);
                }
                eng_upload_rows(handle, 0, 0, sw, sh, big, sw * bpp, sh);
                free(big);
            }
        }
    }
    return handle;
}

static u32 eng_surface_view(void* user, u32 surface, u32 remap, u32 rsx_format)
{
    (void)user;
    EngObj* o = eng_obj(surface);
    if (!obj_made(o)) return 0;
    for (u32 i = 0; i < s_view_count; i++)
        if (s_view[i].surface == surface && s_view[i].remap == remap && s_view[i].format == rsx_format)
            return s_view[i].view;
    if (s_view_count >= ENG_MAX_VIEWS) return 0;
    const u32 handle = eng_obj_add(OBJ_VIEW);
    if (!handle) return 0;
    EngObj* v = &s_obj[handle - 1];
    o = eng_obj(surface);
    v->alias = surface; v->fmt = o->fmt; v->w = o->w; v->h = o->h; v->gw = o->gw; v->gh = o->gh; v->mips = 1; v->faces = 1;
    v->map = eng_mapping(remap, rsx_format);
    v->sample_alpha = v->map.a;
    s_view[s_view_count].surface = surface; s_view[s_view_count].remap = remap;
    s_view[s_view_count].format = rsx_format; s_view[s_view_count].view = handle;
    s_view_count++;
    return handle;
}

static u32 eng_depth_target_create_host(u32 w, u32 h, u32 gw, u32 gh, int late)
{
    const u32 handle = eng_image(OBJ_DEPTH, ENG_DEPTH_FMT, w, h, 1, 1, eng_depth_usage());
    if (!handle) return 0;
    EngObj* o = &s_obj[handle - 1];
    o->gw = gw; o->gh = gh;
    o->view = make_view(o->img, ENG_DEPTH_FMT, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT, 1, 1, k_identity);
    o->att = make_view(o->img, ENG_DEPTH_FMT, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 1, 1, k_identity);
    if (!late) eng_clear_new(handle);
    else if (s_clear_late_n < 16) s_clear_late[s_clear_late_n++] = handle;
    return handle;
}
static u32 eng_depth_target_create(void* user, u32 w, u32 h)
{
    (void)user;
    if (!eng_scales(w, h)) return eng_depth_target_create_host(w, h, w, h, 0);
    return eng_depth_target_create_host(sc_dim(w), sc_dim(h), w, h, 0);
}
static u32 eng_fallback_depth(u32 w, u32 h)
{
    for (u32 i = 0; i < s_fallback_n; i++) {
        EngObj* o = eng_obj(s_fallback_depth[i]);
        if (o && o->w == w && o->h == h) return s_fallback_depth[i];
    }
    const u32 d = eng_depth_target_create_host(w, h, w, h, 1);
    if (d && s_fallback_n < 8) s_fallback_depth[s_fallback_n++] = d;
    return d;
}

static u32 eng_read_handle(u32 h);   /* rsx_vulkan_upscale.inc */
static u32 eng_color_snapshot(void* user, u32 surface)
{
    (void)user;
    /* "two sizes": a display buffer whose frame is in its frame-size image
     * is copied from that image (rsx_vulkan_upscale.inc) */
    if (s_split) surface = eng_read_handle(surface);
    EngObj* t = eng_obj(surface);
    if (!obj_made(t) || s_rec_count >= ENG_MAX_RECORDS) return 0;
    static struct { u32 surface, snap; } pool[32]; static u32 npool;
    u32 dst = 0, slot = npool;
    for (u32 i = 0; i < npool; i++) if (pool[i].surface == surface) { slot = i; break; }
    if (slot < npool) {
        EngObj* d = eng_obj(pool[slot].snap);
        if (obj_made(d) && d->w == t->w && d->h == t->h && d->fmt == t->fmt) dst = pool[slot].snap;
    }
    if (!dst) {
        dst = eng_image(OBJ_SNAPSHOT, t->fmt, t->w, t->h, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        if (!dst) return 0;
        t = eng_obj(surface);
        EngObj* d = &s_obj[dst - 1];
        d->gw = t->gw; d->gh = t->gh;
        d->view = make_view(d->img, d->fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
        d->att = make_view(d->img, d->fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
        if (slot == npool) { if (npool >= 32) return 0; npool++; }
        pool[slot].surface = surface; pool[slot].snap = dst;
    }
    EngRecord* r = &s_rec[s_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_COLOR_COPY; r->depth = surface; r->resolve_dst = dst;
    return dst;
}

static u32 eng_depth_snapshot_common(u32 depth, u32 w, u32 h, int packed)
{
    EngObj* z = eng_obj(depth);
    if (!z || !z->img || !(packed ? s_depth_pack_pso : s_depth_pso) || s_rec_count >= ENG_MAX_RECORDS) return 0;
    const u32 gw = w, gh = h;
    if (eng_obj_scaled(depth)) { w = sc_dim(w); h = sc_dim(h); }
    const VkFormat f = packed ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R32_SFLOAT;
    const u32 dst = eng_image(OBJ_SNAPSHOT, f, w, h, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (!dst) return 0;
    EngObj* d = &s_obj[dst - 1];
    d->gw = gw; d->gh = gh;
    d->view = make_view(d->img, f, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
    d->att = make_view(d->img, f, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
    EngRecord* rec = &s_rec[s_rec_count++];
    memset(rec, 0, sizeof *rec);
    rec->kind = ENG_REC_DEPTH_RESOLVE; rec->depth = depth; rec->resolve_dst = dst; rec->resolve_packed = packed;
    return dst;
}
static u32 eng_depth_snapshot(void* user, u32 depth, u32 w, u32 h) { (void)user; return eng_depth_snapshot_common(depth, w, h, 0); }
static u32 eng_depth_snapshot_rgba8(void* user, u32 depth, u32 w, u32 h) { (void)user; return eng_depth_snapshot_common(depth, w, h, 1); }

/* ---- occlusion queries -------------------------------------------------------------- */

static u32 eng_query_begin(void* user)
{
    (void)user;
#ifdef __ANDROID__
    static int skip_occ = -1;
    if (skip_occ < 0) { const char* e = getenv("RSX_SKIP_OCCLUSION"); skip_occ = (e && *e && e[0] != '0') ? 1 : 0; }
    if (skip_occ) return 0;
#endif
    const u32 slot = s_vis_next++ % ENG_VIS_SLOTS;
    s_vis_count[slot] = 0;
    return slot + 1;
}
static void eng_query_set(void* user, u32 query) { (void)user; s_vis_cur = query; }
static void eng_query_report(void* user, u32 query, u32 report_index)
{
    (void)user;
    if (!query || s_vis_npending >= ENG_MAX_REPORTS) return;
    s_vis_pending[s_vis_npending].slot = query - 1;
    s_vis_pending[s_vis_npending].index = report_index;
    s_vis_npending++;
}

/* ---- recording ---------------------------------------------------------------------- */

/* RSX_VK_SUBMIT_EVERY=<n> (default 0, off): hand the GPU what is recorded
 * every n records, so it runs the frame while the walker records the rest --
 * the D3D12 engine's eng_submit_early (RSX_SUBMIT_EVERY, on at 256 there: 95
 * -> 109 fps in Drakengard 3's heaviest parts). The encoder does it
 * (eng_split): the walker has no part in it. Without the encoder (MSAA, HDR,
 * RSX_VK_ENCODER=0) the walker makes the submit itself, where a draw begins,
 * before anything of it is staged: a submit closes the stage chain, and the
 * vertex constants' reuse (eng_reuse_vs_constants) sees the new submit and
 * stages them again. Off here: on a Steam Deck (RADV, a GPU about half busy)
 * the walker's submits at 256 measured -0.04 +/- 2.20 fps over 24 pairs in
 * the chapter 1 battle, with twice the frames over 25 ms; the encoder's have
 * not been measured there. Its own setting, apart from D3D12's, so neither
 * engine's default moves the other's; main.cpp's DOD3_AB=earlysubmit switches
 * it in a run on Linux. */
int g_vk_submit_every = -1;
static void eng_submit_early(void)
{
    if (g_vk_submit_every < 0) {
        const char* e = getenv("RSX_VK_SUBMIT_EVERY");
        g_vk_submit_every = e ? atoi(e) : 0;
    }
    if (g_vk_submit_every <= 0 || s_rec_count < (u32)g_vk_submit_every || eng_encoder_usable()) return;
    eng_submit(0, 0);
}

static void eng_encoder_feed(void);   /* rsx_vulkan_encode.inc */
static void eng_bind_targets(void* user, const u32* surfaces, u32 count, u32 depth)
{
    (void)user;
    eng_submit_early();
    if (count > RSX_BE_MAX_COLOR_TARGETS) count = RSX_BE_MAX_COLOR_TARGETS;
    for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS; i++) s_pending.rt[i] = (i < count) ? surfaces[i] : 0;
    s_pending.nrt = count;
    s_pending.depth = depth;
}
static void eng_bind_pipeline(void* user, u32 pipeline) { (void)user; s_pending.pipeline = pipeline; }
/* The block is 512 rows and a tail, 8 KB a draw, and went to the stage twice
 * (here to the late ring, there to the stage); a vertex program reads only
 * the rows g_rsx_vs_rows names (16 in 3 runs at the median) and the tail, so
 * only those are written, straight to the stage: a few hundred bytes. The
 * block keeps its full size and offsets; the rows not written hold whatever
 * the stage held, and nothing reads them. s_vs_cb_sig is the set the last
 * block holds (0: all of them), which another program may reuse only when it
 * reads the same set or the block holds all. The Metal backend's the same. */
static u64 s_vs_cb_sig;
static const void* s_vs_data; static u32 s_vs_data_bytes;   /* what the last bind_vs_constants was given (object motion) */
static void eng_bind_vs_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    s_vs_data = data; s_vs_data_bytes = bytes;
    if (bytes > ENG_UBO_RANGE) bytes = ENG_UBO_RANGE;
    const u32 body = RSX_DSP_NUM_CONSTANTS * 16u;
    const rsx_vs_rows* rows = &g_rsx_vs_rows;
    u64 sig = 0;
    if (rows->n && bytes > body && !eng_stage_cpu_copy_enabled()) {
        if (eng_stage_reserve(bytes, &s_pending.vs_cb_off)) {
            u8* const dst = eng_stage_ptr(s_pending.vs_cb_off);
            const u8* const src = (const u8*)data;
            for (u32 k = 0; k < rows->n; k++)
                memcpy(dst + (size_t)rows->lo[k] * 16u, src + (size_t)rows->lo[k] * 16u, (size_t)rows->cnt[k] * 16u);
            memcpy(dst + body, src + body, bytes - body);
            sig = rows->sig;
        } else
            bytes = 0;
    } else if (!eng_stage_copy(data, bytes, &s_pending.vs_cb_off)) bytes = 0;
    s_pending.vs_cb_bytes = bytes;
    s_stats_vs += bytes; s_stats_vs_n++;
    s_vs_cb_seq = s_submit_seq;
    s_vs_cb_off = s_pending.vs_cb_off;
    s_vs_cb_bytes = bytes;
    s_vs_cb_sig = sig;
}
static int eng_reuse_vs_constants(void* user)
{
    (void)user;
    if (s_vs_cb_seq != s_submit_seq || !s_vs_cb_bytes) return 0;
    if (s_vs_cb_sig && s_vs_cb_sig != g_rsx_vs_rows.sig) return 0;   /* another program's rows */
    s_pending.vs_cb_off = s_vs_cb_off;
    s_pending.vs_cb_bytes = s_vs_cb_bytes;
    return 1;
}
static void eng_bind_ps_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (bytes > ENG_UBO_RANGE) bytes = ENG_UBO_RANGE;
    if (!eng_stage_copy(data, bytes, &s_pending.ps_cb_off)) bytes = 0;
    s_pending.ps_cb_bytes = bytes;
    s_stats_fs += bytes;
}
/* The sampler of a unit, from what the unit had last: most draws bind the
 * samplers of the one before. */
static struct { rsx_be_sampler_desc d; int aniso, slot, force_nearest; float bias; } s_samp_last[RSX_BE_MAX_TEXTURES + RSX_BE_MAX_VERTEX_TEXTURES];
static int eng_sampler_of(u32 unit, u32 tex, const rsx_be_sampler_desc* d, int aniso_ok)
{
    const EngObj* o = eng_owner(tex);
    const VkFormat tex_fmt = o ? o->fmt : VK_FORMAT_UNDEFINED;
    const int force_nearest = (tex_fmt == VK_FORMAT_R32_SFLOAT && !s_r32f_linear) ||
                              (tex_fmt == VK_FORMAT_R32G32B32A32_SFLOAT && !s_rgba32f_linear);
    const int aniso = (aniso_ok && !force_nearest) ? eng_aniso() : -1;   /* (never 0, which is nothing had yet) */
    const float bias = aniso_ok ? eng_mip_bias() : 0.0f;
    if (s_samp_last[unit].aniso == aniso && s_samp_last[unit].force_nearest == force_nearest &&
        s_samp_last[unit].bias == bias && !memcmp(&s_samp_last[unit].d, d, sizeof *d))
        return s_samp_last[unit].slot;
    const int slot = eng_sampler_slot(d, aniso_ok, tex_fmt);
    s_samp_last[unit].d = *d; s_samp_last[unit].aniso = slot >= 0 ? aniso : 0;
    s_samp_last[unit].force_nearest = force_nearest;
    s_samp_last[unit].slot = slot;
    s_samp_last[unit].bias = bias;
    return slot;
}
/* Units first..first+n-1 from mask: what is not in it is bound to nothing. */
static void eng_bind_units(u32 first, u32 n, u32* tex, int* samp, const u32* textures,
                           const rsx_be_sampler_desc* samplers, u32 mask, int aniso)
{
    const u32 all = (1u << n) - 1u, was = (s_pending.bmask >> first) & all;
    mask &= all;
    int changed = was != mask;
    for (u32 m = was & ~mask; m; m &= m - 1u) { const u32 u = (u32)__builtin_ctz(m); tex[u] = 0; samp[u] = -1; }
    for (u32 m = mask; m; m &= m - 1u) {
        const u32 u = (u32)__builtin_ctz(m);
        const int s = eng_sampler_of(first + u, textures[u], &samplers[u], aniso && eng_aniso_tex(textures[u]));
        if (tex[u] != textures[u] || samp[u] != s) { tex[u] = textures[u]; samp[u] = s; changed = 1; }
    }
    s_pending.bmask = (s_pending.bmask & ~(all << first)) | (mask << first);
    if (changed) s_pending.bind_seq++;
}
static void eng_bind_textures(void* user, const u32* textures, const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    eng_bind_units(0, RSX_BE_MAX_TEXTURES, s_pending.tex, s_pending.samp, textures, samplers, mask, 1);
}
static void eng_bind_vertex_textures(void* user, const u32* textures, const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    eng_bind_units(RSX_BE_MAX_TEXTURES, RSX_BE_MAX_VERTEX_TEXTURES, s_pending.vtex, s_pending.vsamp, textures, samplers, mask, 0);
}
static void eng_set_viewport(void* user, float x, float y, float w, float h)
{ (void)user; s_pending.vp[0] = x; s_pending.vp[1] = y; s_pending.vp[2] = w; s_pending.vp[3] = h; }
static void eng_set_scissor(void* user, u32 x, u32 y, u32 w, u32 h)
{ (void)user; s_pending.sc[0] = x; s_pending.sc[1] = y; s_pending.sc[2] = w; s_pending.sc[3] = h; }
static void eng_set_stencil_ref(void* user, u32 ref) { (void)user; s_pending.stencil_ref = ref; }
/* Polygon offset. Units converted for D32 (rsx_depth_bias.h); the slope is
 * scaled by the target's pixel scale when the draw is encoded. */
static void eng_set_depth_bias(void* user, float slope, float units, u32 depth_bits)
{
    (void)user;
    s_pending.depth_slope = slope;
    s_pending.depth_bias = rsx_d32_depth_bias_units(units, depth_bits);
}
static void eng_set_render_state(void* user, const rsx_be_render_state* rs)
{
    (void)user;
    if (!rs) return;
    u8 cull = (u8)VK_CULL_MODE_NONE;
    if (rs->cull_enable && rs->cull_face) {
        cull = rs->cull_face == 0x0404u ? (u8)VK_CULL_MODE_FRONT_BIT
             : rs->cull_face == 0x0405u ? (u8)VK_CULL_MODE_BACK_BIT
             : rs->cull_face == 0x0408u ? (u8)VK_CULL_MODE_FRONT_AND_BACK : (u8)VK_CULL_MODE_NONE;
    }
    s_pending.eds_cull = cull;
    s_pending.eds_front = rs->front_face == 0x0901u ? (u8)VK_FRONT_FACE_COUNTER_CLOCKWISE : (u8)VK_FRONT_FACE_CLOCKWISE;
    s_pending.eds_depth_test = rs->depth_test ? 1 : 0;
    s_pending.eds_depth_write = (rs->depth_test && rs->depth_write) ? 1 : 0;
    s_pending.eds_depth_func = (u8)(rs->depth_test ? gcm_cmp(rs->depth_func) : VK_COMPARE_OP_ALWAYS);
}

static void eng_draw(void* user, rsx_topology topology, const void* vertices, u32 vertex_count,
                     u32 stride, const u32* indices, u32 index_count)
{
    (void)user;
    if (!vertex_count || !stride) return;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    u32 vb_off = 0, ib_off = 0;
    if (!eng_stage_copy(vertices, vertex_count * stride, &vb_off)) return;
    s_stats_vtx += (u64)vertex_count * stride + (indices ? (u64)index_count * 4u : 0u);
    if (indices && index_count && !eng_stage_copy(indices, index_count * (u32)sizeof(u32), &ib_off)) return;
    EngRecord* r = &s_rec[s_rec_count++];
    *r = s_pending;
    s_pending.vsp_bytes = 0;   /* (this draw's alone) */
    r->kind = ENG_REC_DRAW; r->topology = topology; r->vbuf = 0;
    r->vb_off = vb_off; r->stride = stride; r->vertex_count = vertex_count;
    r->ib_off = ib_off; r->index_count = indices ? index_count : 0;
    r->vis = s_vis_cur;
    r->view = (u8)g_rsx_view_draw;
    eng_vel_note();   /* (object motion; rsx_vulkan_upscale.inc) */
    eng_two_draw();   /* ("two sizes") */
    eng_encoder_feed();
}
static void eng_draw_buffer(void* user, rsx_topology topology, u32 buffer, u32 vb_off,
                            u32 vertex_count, u32 stride, u32 ib_off, u32 index_count)
{
    (void)user;
    if (!vertex_count || !stride || !buffer || buffer > s_buf_count || !s_buf[buffer - 1]) return;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    EngRecord* r = &s_rec[s_rec_count++];
    *r = s_pending;
    s_pending.vsp_bytes = 0;   /* (this draw's alone) */
    r->kind = ENG_REC_DRAW; r->topology = topology; r->vbuf = buffer;
    r->vb_off = vb_off; r->stride = stride; r->vertex_count = vertex_count;
    r->ib_off = ib_off; r->index_count = index_count;
    r->vis = s_vis_cur;
    r->view = (u8)g_rsx_view_draw;
    eng_vel_note();   /* (object motion; rsx_vulkan_upscale.inc) */
    eng_two_draw();   /* ("two sizes") */
    eng_encoder_feed();
}
static void eng_clear_color(void* user, u32 surface, const float rgba[4])
{
    (void)user;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    EngRecord* r = &s_rec[s_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_CLEAR_COLOR; r->rt[0] = surface; r->nrt = 1;
    memcpy(r->clear_rgba, rgba, sizeof r->clear_rgba);
    eng_vel_pass_check(r, 0);
    eng_two_clear();
}
static void eng_clear_depth_stencil(void* user, u32 depth, u32 flags, float depth_value, u8 stencil)
{
    (void)user;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    EngRecord* r = &s_rec[s_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_CLEAR_DS; r->depth = depth; r->clear_flags = flags;
    r->clear_depth = depth_value; r->clear_stencil = stencil;
    eng_vel_pass_check(r, 0);
    eng_two_clear();
}
static void eng_clear_depth_stencil_rect(void* user, u32 depth, u32 flags, float depth_value, u8 stencil,
                                         u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    if (!w || !h) return;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    if (eng_obj_scaled(depth)) sc_rect(&x, &y, &w, &h);
    EngRecord* r = &s_rec[s_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_CLEAR_DS_RECT; r->depth = depth; r->clear_flags = flags;
    r->clear_depth = depth_value; r->clear_stencil = stencil;
    r->clear_rect[0] = x; r->clear_rect[1] = y; r->clear_rect[2] = w; r->clear_rect[3] = h;
    eng_vel_pass_check(r, 0);
    eng_two_clear();
}

#include "rsx_vulkan_encode.inc"

#elif defined(_WIN32)   /* built without the Vulkan SDK: the entry points say so */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rsx_vulkan_engine.h"

int rsx_vulkan_engine_wanted(void)
{
    const char* b = getenv("RSX_BACKEND");
    return b && !_stricmp(b, "vulkan");
}
int rsx_vulkan_engine_init(u32 width, u32 height, const char* title)
{
    (void)width; (void)height; (void)title;
    fprintf(stderr, "[RSX vulkan] this build has no Vulkan backend (configured without the Vulkan SDK)\n");
    return -1;
}
void rsx_vulkan_engine_shutdown(void) {}
int rsx_vulkan_engine_active(void) { return 0; }
int rsx_vulkan_engine_pump_messages(void) { return 0; }

#endif /* _WIN32 */

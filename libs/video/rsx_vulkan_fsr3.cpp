/*
 * ps3recomp - AMD FSR 3.1 for the Vulkan engine (RSX_UPSCALE=fsr3): see
 * rsx_vulkan_fsr3.h. The FidelityFX SDK 1.1.4's upscaler context
 * (third_party/fidelityfx_vk, MIT) on the SDK's Vulkan backend, driven
 * directly, without the ffx-api DLL layer.
 *
 * Ported from TotK Recomp (https://github.com/valentderah/totk-pc-recomp @
 * a08476d1, MIT, Copyright (c) 2026 Valiantsin Dzerakh), runtime/vk_fsr3.cpp,
 * and its blob lookup in runtime/vk_fg.cpp; those are ported from Savage Wind
 * (https://github.com/Revivedx/SavageWindRecomp @ bf6146c1, MIT, Copyright
 * (c) 2026 Revivedx and the Savage Wind Recomp contributors, Copyright (c)
 * 2026 Peiikai), runtime/nvn/vulkan/fsr3.cpp and framegen.cpp: the context
 * with the three images FSR 3.1 has the application own (dilated depth and
 * motion, the previous frame's nearest depth; made by the backend for a
 * context of their own, as the SDK's ffx_fsr3.cpp does), the resource
 * wrapping, the dispatch parameters, the 16-bit blob choice, and the guard
 * on the backend's per-frame rings (wait_ring).
 *
 * What differs here:
 *   - the input is SDR: the frame's 8-bit colour decoded to linear light, as
 *     the Direct3D 12 engine gives FSR (rsx_temporal_passes.h's ps_up_in);
 *     the shaders are built for it (third_party/fidelityfx_vk/gen_ffx_shaders.py);
 *   - one context per scene and frame size (they change only with the
 *     settings), not one per output size with the largest render size;
 *   - the two pyramid passes without wave operations unless the device has
 *     quad operations in compute (rsx_vk_fsr3_device.wave): the PlayStation
 *     5's RADV port reports subgroups it does not have;
 *   - no Vulkan loader is linked: the instance-level calls the backend makes
 *     directly are forwarded through the engine's vkGetInstanceProcAddr
 *     (rsx_ffx_* below; third_party/fidelityfx_vk/ffx_compat.h renames them);
 *   - the fence is the engine's timeline.
 *
 * Everything is recorded into the engine's command buffer by the encoder
 * (rsx_vulkan_upscale.inc), which binds everything again after it.
 * RSX_FSR3_DEBUG=1: the SDK's checks of the inputs, in the log.
 * RSX_FSR3_VIEW=1: FSR's own debug view of its inputs and state. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <malloc.h>
#endif

#include <bit>      /* (std::popcount in ffx_util.h, which includes nothing for it) */
#include <mutex>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include <ffx_shader_blobs.h>

#include "rsx_vulkan_fsr3.h"

/* the shaders: third_party/fidelityfx_vk/gen_ffx_shaders.py, in place of the
 * SDK's FidelityFX_SC permutation tables */
#include "ffx_fsr3upscaler_vk.h"
#ifdef _WIN32
#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_opticalflow.h>
#include "ffx_shaders_vk.h"
#ifdef PS3RECOMP_DLSS
#define NOMINMAX
#include <windows.h>
#include <nvsdk_ngx_helpers_vk.h>
#endif
#endif

namespace {

enum { FU_PERM_HDR = 1 << 1, FU_PERM_LOW_RES_MV = 1 << 2, FU_PERM_JITTER_MV = 1 << 3, FU_PERM_DEPTH_INVERTED = 1 << 4,
       FU_PERM_FP16 = 1 << 7 };   /* ffx_fsr3upscaler_private.h's Fs3UpscalerShaderPermutationOptions */

struct State {
    bool live, failed;
    rsx_vk_fsr3_device dev;
    FfxFsr3UpscalerContext ctx;
    FfxInterface iface;
    void* scratch;
    FfxUInt32 shared_id;
    FfxResourceInternal shared[3];
    uint32_t w, h, ow, oh;
    /* the timeline values of the last dispatches: the backend reuses its
     * descriptor sets, constant buffers and image views after
     * FFX_MAX_QUEUED_FRAMES dispatches (wait_ring) */
    uint64_t ring[FFX_MAX_QUEUED_FRAMES];
    uint32_t n;
    uint64_t waits;
};
State F;

/* The instance-level functions the backend calls directly, and its one
 * direct vkCreateBuffer (ffx_compat.h). */
struct Fns {
    PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extensions;
    PFN_vkGetPhysicalDeviceFeatures features;
    PFN_vkGetPhysicalDeviceFeatures2 features2;
    PFN_vkGetPhysicalDeviceMemoryProperties memory_properties;
    PFN_vkGetPhysicalDeviceProperties properties;
    PFN_vkGetPhysicalDeviceProperties2 properties2;
    PFN_vkCreateBuffer create_buffer;
    PFN_vkGetDeviceProcAddr get_device_proc;
};
Fns V;

void log_line(const char* what)
{
    fprintf(stderr, "[rsx engine/vulkan] fsr3: %s\n", what);
}

int knob(const char* name)
{
    const char* e = getenv(name);
    return e && *e && *e != '0';
}

/* The backend asks for a few functions unchecked: vkGetBufferMemoryRequirements2KHR
 * (core since 1.1 without the suffix). The debug labels it checks for. */
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL device_proc(VkDevice d, const char* name)
{
    PFN_vkVoidFunction f = V.get_device_proc ? V.get_device_proc(d, name) : nullptr;
    if (f) return f;
    if (V.get_device_proc && !strcmp(name, "vkGetBufferMemoryRequirements2KHR"))
        return V.get_device_proc(d, "vkGetBufferMemoryRequirements2");
    return nullptr;
}

/* The backend's scratch memory holds its context, whose members the compiler
 * aligns past malloc's 16 bytes. */
void* scratch_alloc(size_t n)
{
#ifdef _WIN32
    void* p = _aligned_malloc(n, 256);
#else
    void* p = nullptr;
    if (posix_memalign(&p, 256, n) != 0) p = nullptr;
#endif
    if (p) memset(p, 0, n);
    return p;
}

void scratch_free(void* p)
{
#ifdef _WIN32
    _aligned_free(p);
#else
    free(p);
#endif
}

void message(FfxMsgType type, const wchar_t* msg)
{
    static int n;
    if (n++ >= 32) return;   /* (the debug checks repeat every frame) */
    char buf[512];
    size_t i = 0;
    for (; msg && msg[i] && i + 1 < sizeof buf; i++) buf[i] = (msg[i] > 0 && msg[i] < 128) ? (char)msg[i] : '?';
    buf[i] = 0;
    fprintf(stderr, "[rsx engine/vulkan] fsr3: SDK %s: %s\n", type == FFX_MESSAGE_TYPE_ERROR ? "error" : "warning", buf);
}

/* The SDK's objects: the device is idle or the context never recorded anything. */
void destroy()
{
    if (F.live) {
        for (int i = 0; i < 3; i++) F.iface.fpDestroyResource(&F.iface, F.shared[i], F.shared_id);
        F.iface.fpDestroyBackendContext(&F.iface, F.shared_id);
        ffxFsr3UpscalerContextDestroy(&F.ctx);
    }
    scratch_free(F.scratch);
    F.scratch = nullptr;
    F.live = false;
}

#define TRY(x, what)                                                                                                   \
    do {                                                                                                               \
        FfxErrorCode e_ = (x);                                                                                         \
        if (e_ != FFX_OK) {                                                                                            \
            fprintf(stderr, "[rsx engine/vulkan] fsr3: %s failed (%#x) for %ux%u -> %ux%u: FSR 3.1 off for this run\n", \
                    what, (unsigned)e_, w, h, ow, oh);                                                                 \
            return false;                                                                                              \
        }                                                                                                              \
    } while (0)

bool create(uint32_t w, uint32_t h, uint32_t ow, uint32_t oh)
{
    enum { CONTEXTS = FFX_FSR3UPSCALER_CONTEXT_COUNT + 1 };   /* (+ the shared images') */
    const size_t n = (ffxGetScratchMemorySizeVK(F.dev.physical, CONTEXTS) + 255) & ~(size_t)255;
    if (!(F.scratch = scratch_alloc(n))) {
        fprintf(stderr, "[rsx engine/vulkan] fsr3: no memory for the backend (%zu bytes): FSR 3.1 off for this run\n", n);
        return false;
    }
    VkDeviceContext dc = { F.dev.device, F.dev.physical, device_proc };   /* (ffxGetDeviceVK keeps a copy) */
    FfxFsr3UpscalerContextDescription cd = {};
    TRY(ffxGetInterfaceVK(&cd.backendInterface, ffxGetDeviceVK(&dc), F.scratch, n, CONTEXTS), "the backend");
    /* SDR, render-size motion without the jitter, standard depth (the
     * defaults; the shaders are built for exactly these) */
    cd.flags = knob("RSX_FSR3_DEBUG") ? FFX_FSR3UPSCALER_ENABLE_DEBUG_CHECKING : 0;
    cd.maxRenderSize = { w, h };
    cd.maxUpscaleSize = { ow, oh };
    cd.fpMessage = message;
    TRY(ffxFsr3UpscalerContextCreate(&F.ctx, &cd), "context creation");
    F.iface = cd.backendInterface;
    F.live = true;   /* (from here destroy() takes the context down) */
    FfxFsr3UpscalerSharedResourceDescriptions sd = {};
    TRY(ffxFsr3UpscalerGetSharedResourceDescriptions(&F.ctx, &sd), "the shared images' descriptions");
    TRY(F.iface.fpCreateBackendContext(&F.iface, FFX_EFFECT_SHAREDRESOURCES, nullptr, &F.shared_id), "the shared context");
    const FfxCreateResourceDescription* rd[3] = { &sd.dilatedDepth, &sd.dilatedMotionVectors, &sd.reconstructedPrevNearestDepth };
    for (int i = 0; i < 3; i++) TRY(F.iface.fpCreateResource(&F.iface, rd[i], F.shared_id, &F.shared[i]), "a shared image");
    F.w = w; F.h = h; F.ow = ow; F.oh = oh; F.n = 0;
    memset(F.ring, 0, sizeof F.ring);
    FfxEffectMemoryUsage mu = {};
    ffxFsr3UpscalerContextGetGpuMemoryUsage(&F.ctx, &mu);
    fprintf(stderr, "[rsx engine/vulkan] fsr3: FSR 3.1 context %ux%u -> %ux%u (%s floats, pyramids %s), "
                    "%.1f MiB of GPU memory, %.1f MiB of backend scratch\n",
            w, h, ow, oh, F.dev.fp16 ? "16-bit" : "32-bit", F.dev.wave ? "with quad operations" : "without wave operations",
            (double)mu.totalUsageInBytes / 1048576.0, (double)n / 1048576.0);
    return true;
}
#undef TRY

/* An image of the engine as the SDK sees it, in the state it is in. */
FfxResource res(VkImage img, VkFormat f, uint32_t w, uint32_t h, bool write, const wchar_t* name)
{
    VkImageCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = f;
    ci.extent = { w, h, 1 };
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | (write ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
    return ffxGetResourceVK((void*)img, ffxGetImageResourceDescriptionVK(img, ci, write ? FFX_RESOURCE_USAGE_UAV
                            : FFX_RESOURCE_USAGE_READ_ONLY), name, write ? FFX_RESOURCE_STATE_UNORDERED_ACCESS
                            : FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ);
}

/* The backend writes a dispatch's descriptor sets and constants into rings
 * FFX_MAX_QUEUED_FRAMES deep and destroys the image views of the dispatch
 * that many back at the end of each one, without knowing the GPU. With the
 * engine's two frames in flight that dispatch is long done; should it not be,
 * its submission is waited for here (counted). A wait that does not finish
 * returns false: the dispatch must not run, since the SDK would destroy views
 * that submission still reads. */
bool wait_ring(uint64_t fence)
{
    if (F.n >= FFX_MAX_QUEUED_FRAMES - 1) {
        const uint64_t back = F.ring[(F.n + 1) % FFX_MAX_QUEUED_FRAMES];   /* the dispatch FFX_MAX_QUEUED_FRAMES - 1 back */
        if (back && F.dev.fence_done && F.dev.fence_done() < back) {
            if (!F.waits++)
                fprintf(stderr, "[rsx engine/vulkan] fsr3: waiting for the submission of a dispatch %d back (more frames "
                                "in flight than the SDK's rings hold)\n", FFX_MAX_QUEUED_FRAMES - 1);
            if (!F.dev.fence_wait || !F.dev.fence_wait(back)) {
                fprintf(stderr, "[rsx engine/vulkan] fsr3: the submission %llu of a dispatch %d back did not finish: "
                                "FSR 3.1 off for this run\n", (unsigned long long)back, FFX_MAX_QUEUED_FRAMES - 1);
                return false;
            }
        }
    }
    F.ring[F.n % FFX_MAX_QUEUED_FRAMES] = fence;
    return true;
}

}  // namespace

/* ---- the SDK's blob lookup (ffx_shader_blobs.h), for the upscaler only ---- */

extern "C" FfxErrorCode ffxGetPermutationBlobByIndex(FfxEffect effect, FfxPass pass, FfxBindStage, uint32_t options,
                                                     FfxShaderBlob* out)
{
#ifdef _WIN32
    if (effect == FFX_EFFECT_FRAMEINTERPOLATION && (unsigned)pass < FFX_FRAMEINTERPOLATION_PASS_COUNT) {
        memcpy(out, &ffx_fi_blobs[(options & (1u << 2)) != 0][pass], sizeof *out);
        return FFX_OK;
    }
    if (effect == FFX_EFFECT_OPTICALFLOW && (unsigned)pass < FFX_OPTICALFLOW_PASS_COUNT) {
        memcpy(out, &ffx_of_blobs[pass], sizeof *out);
        return FFX_OK;
    }
#endif
    const uint32_t passes = (uint32_t)(sizeof ffx_fu_blobs[0] / sizeof ffx_fu_blobs[0][0]);
    if (effect != FFX_EFFECT_FSR3UPSCALER || (uint32_t)pass >= passes || !ffx_fu_blobs[0][pass].data) {
        fprintf(stderr, "[rsx engine/vulkan] fsr3: no shader for effect %d pass %d\n", (int)effect, (int)pass);
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    /* the one permutation built (gen_ffx_shaders.py): SDR, render-size motion
     * without the jitter, standard depth */
    if ((options & (FU_PERM_HDR | FU_PERM_JITTER_MV | FU_PERM_DEPTH_INVERTED)) || !(options & FU_PERM_LOW_RES_MV)) {
        fprintf(stderr, "[rsx engine/vulkan] fsr3: pass %d asked for permutation %#x, not built\n", (int)pass, options);
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    /* the 16-bit version where the SDK asks for it (the device reports
     * shaderFloat16) and the engine enabled what its SPIR-V declares (Float16,
     * Int16); the pyramids with quad operations where the device has them.
     * luma_pyramid and shading_change_pyramid only implement FP32 SPD callbacks
     * (SpdLoadSourceImageH / SpdLoadH / SpdStoreH are empty stubs), so keep
     * those two passes on the 32-bit blobs even when FP16 is enabled. */
    const int spd_pass = pass == FFX_FSR3UPSCALER_PASS_LUMA_PYRAMID ||
                         pass == FFX_FSR3UPSCALER_PASS_SHADING_CHANGE_PYRAMID;
    const int half = !spd_pass && (options & FU_PERM_FP16) && F.dev.fp16;
    const FfxShaderBlob* b = &ffx_fu_blobs[half][pass];
    if (F.dev.wave && (!half || F.dev.wave_fp16) && ffx_fu_wave_blobs[half][pass].data) b = &ffx_fu_wave_blobs[half][pass];
    memcpy((void*)out, b, sizeof(FfxShaderBlob));
    return FFX_OK;
}

extern "C" FfxErrorCode ffxIsWave64(FfxEffect, uint32_t, bool& wave64)
{
    wave64 = false;   /* (no wave64 blobs: the backend then asks for no subgroup size) */
    return FFX_OK;
}

/* The backend's hook into its frame interpolation swap chain, which is not built. */
FfxErrorCode ffxSetFrameGenerationConfigToSwapchainVK(FfxFrameGenerationConfig const*) { return FFX_OK; }

/* ---- the forwarders (ffx_compat.h) ---- */

extern "C" {
VKAPI_ATTR VkResult VKAPI_CALL rsx_ffx_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice p, const char* layer,
                                                                            uint32_t* n, VkExtensionProperties* e)
{
    if (V.enumerate_device_extensions) return V.enumerate_device_extensions(p, layer, n, e);
    if (n) *n = 0;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL rsx_ffx_vkGetPhysicalDeviceFeatures(VkPhysicalDevice p, VkPhysicalDeviceFeatures* f)
{
    if (V.features) V.features(p, f);
    else memset(f, 0, sizeof *f);
}
VKAPI_ATTR void VKAPI_CALL rsx_ffx_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice p, VkPhysicalDeviceFeatures2* f)
{
    if (V.features2) V.features2(p, f);
}
VKAPI_ATTR void VKAPI_CALL rsx_ffx_vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties* m)
{
    if (V.memory_properties) V.memory_properties(p, m);
    else memset(m, 0, sizeof *m);
}
VKAPI_ATTR void VKAPI_CALL rsx_ffx_vkGetPhysicalDeviceProperties(VkPhysicalDevice p, VkPhysicalDeviceProperties* o)
{
    if (V.properties) V.properties(p, o);
    else memset(o, 0, sizeof *o);
}
VKAPI_ATTR void VKAPI_CALL rsx_ffx_vkGetPhysicalDeviceProperties2(VkPhysicalDevice p, VkPhysicalDeviceProperties2* o)
{
    if (V.properties2) V.properties2(p, o);
}
VKAPI_ATTR VkResult VKAPI_CALL rsx_ffx_vkCreateBuffer(VkDevice d, const VkBufferCreateInfo* ci, const VkAllocationCallbacks* a,
                                                      VkBuffer* b)
{
    return V.create_buffer ? V.create_buffer(d, ci, a, b) : VK_ERROR_INITIALIZATION_FAILED;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL rsx_ffx_vkGetDeviceProcAddr(VkDevice d, const char* name)
{
    return device_proc(d, name);
}
}

/* ---- the engine's side (rsx_vulkan_fsr3.h) ---- */

#ifdef _WIN32
#include "rsx_vulkan_windows.inc"
#endif
extern "C" int rsx_vk_fsr3_built(void) { return 1; }

extern "C" void rsx_vk_fsr3_set_device(const rsx_vk_fsr3_device* d)
{
    if (F.live || F.scratch) destroy();   /* (a context of another device: its GPU is idle, as release needs) */
    memset((void*)&F, 0, sizeof F);   /* (a value-initialised State would be a 1 MB temporary on the stack) */
    memset(&V, 0, sizeof V);
    if (!d || !d->get_instance_proc || !d->instance || !d->device) return;
    F.dev = *d;
    const PFN_vkGetInstanceProcAddr gi = d->get_instance_proc;
#define LOAD(field, name) V.field = (PFN_##name)gi(d->instance, #name)
    LOAD(enumerate_device_extensions, vkEnumerateDeviceExtensionProperties);
    LOAD(features, vkGetPhysicalDeviceFeatures);
    LOAD(features2, vkGetPhysicalDeviceFeatures2);
    LOAD(memory_properties, vkGetPhysicalDeviceMemoryProperties);
    LOAD(properties, vkGetPhysicalDeviceProperties);
    LOAD(properties2, vkGetPhysicalDeviceProperties2);
#undef LOAD
    V.get_device_proc = d->get_device_proc ? d->get_device_proc
                                           : (PFN_vkGetDeviceProcAddr)gi(d->instance, "vkGetDeviceProcAddr");
    V.create_buffer = V.get_device_proc ? (PFN_vkCreateBuffer)V.get_device_proc(d->device, "vkCreateBuffer") : nullptr;
}

extern "C" int rsx_vk_fsr3_dispatch(const rsx_vk_fsr3_frame* f)
{
    if (F.failed || !f || !F.dev.device || !V.get_device_proc) return 0;
    if (!f->w || !f->h || f->w > f->ow || f->h > f->oh) {
        fprintf(stderr, "[rsx engine/vulkan] fsr3: a %ux%u scene for a %ux%u frame: FSR 3.1 off for this run\n",
                f->w, f->h, f->ow, f->oh);
        F.failed = true;
        return 0;
    }
#ifdef _WIN32
    if (f->generate) fg_prepare(f);
#ifdef PS3RECOMP_DLSS
    if (f->dlss && !N.failed) {
        if (dlss_run(f)) return 1;
        N.failed = true;
        log_line("DLSS unavailable, falling back to FSR 3.1");
    }
#endif
#endif
    bool fresh = false;
    if (!F.live || f->w != F.w || f->h != F.h || f->ow != F.ow || f->oh != F.oh) {
        if (F.live) {
            /* what the old context recorded is submitted (one upscale a
             * submit): every submission so far finished first */
            const uint64_t last = f->fence ? f->fence - 1 : 0;
            if (last && F.dev.fence_wait && !F.dev.fence_wait(last)) { F.failed = true; return 0; }
            destroy();
        }
        if (!create(f->w, f->h, f->ow, f->oh)) {
            destroy();
            F.failed = true;
            return 0;
        }
        fresh = true;
    }
    if (!wait_ring(f->fence)) {
        F.failed = true;
        return 0;
    }
    FfxFsr3UpscalerDispatchDescription dd = {};
    dd.commandList = ffxGetCommandListVK(f->cb);
    dd.color = res(f->color, VK_FORMAT_R16G16B16A16_SFLOAT, f->w, f->h, false, L"FSR3_Color");
    dd.depth = res(f->depth, VK_FORMAT_R32_SFLOAT, f->w, f->h, false, L"FSR3_Depth");
    dd.motionVectors = res(f->motion, VK_FORMAT_R16G16_SFLOAT, f->w, f->h, false, L"FSR3_MotionVectors");
    dd.output = res(f->out, VK_FORMAT_R16G16B16A16_SFLOAT, f->ow, f->oh, true, L"FSR3_Output");
    dd.dilatedDepth = F.iface.fpGetResource(&F.iface, F.shared[0]);
    dd.dilatedMotionVectors = F.iface.fpGetResource(&F.iface, F.shared[1]);
    dd.reconstructedPrevNearestDepth = F.iface.fpGetResource(&F.iface, F.shared[2]);
    /* (no reactive or transparency mask, no exposure: the SDK's defaults, zero and exposure 1) */
    dd.jitterOffset = { f->jx, f->jy };
    dd.motionVectorScale = { (float)f->w, (float)f->h };   /* the motion is in UV */
    dd.renderSize = { f->w, f->h };
    dd.upscaleSize = { f->ow, f->oh };
    dd.enableSharpening = f->sharpness > 0.0f;
    dd.sharpness = f->sharpness > 1.0f ? 1.0f : f->sharpness;
    dd.frameTimeDelta = f->dt_ms > 0.0f ? f->dt_ms : 16.7f;
    dd.preExposure = 1.0f;
    dd.reset = f->reset != 0 || fresh;   /* (a new context has no history) */
    /* the view's planes and field of view, as the Direct3D 12 engine gives
     * them (Unreal Engine 3's units are centimetres) */
    dd.cameraNear = f->z_near > 0.0f ? f->z_near : 1.0f;
    dd.cameraFar = f->z_far > dd.cameraNear ? f->z_far : dd.cameraNear * 10000.0f;
    dd.cameraFovAngleVertical = f->fov_y > 0.0f ? f->fov_y : 1.0f;
    dd.viewSpaceToMetersFactor = 0.01f;
    static int view = -1;   /* RSX_FSR3_VIEW=1: FSR's own debug view of its inputs and state */
    if (view < 0) view = knob("RSX_FSR3_VIEW");
    if (view) dd.flags |= FFX_FSR3UPSCALER_DISPATCH_DRAW_DEBUG_VIEW;
    const FfxErrorCode e = ffxFsr3UpscalerContextDispatch(&F.ctx, &dd);
    F.n++;
    if (e != FFX_OK) {
        fprintf(stderr, "[rsx engine/vulkan] fsr3: dispatch failed (%#x) at %ux%u -> %ux%u: FSR 3.1 off for this run\n",
                (unsigned)e, f->w, f->h, f->ow, f->oh);
        F.failed = true;
        return 0;
    }
    { static int said;
      if (!said++) log_line("upscaling with FSR 3.1 (FidelityFX SDK 1.1.4)"); }
    return 1;
}

extern "C" void rsx_vk_fsr3_release(void)
{
#ifdef _WIN32
    fg_destroy();
#ifdef PS3RECOMP_DLSS
    dlss_destroy();
#endif
#endif
    if (F.waits)
        fprintf(stderr, "[rsx engine/vulkan] fsr3: %llu dispatches waited for an earlier one's submission\n",
                (unsigned long long)F.waits);
    if (F.live || F.scratch) destroy();
    F.live = false;
    F.failed = false;
    F.n = 0;
    F.waits = 0;
}

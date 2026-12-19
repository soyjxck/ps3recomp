/*
 * ps3recomp - AMD FSR 3.1 for the Vulkan engine (rsx_vulkan_engine.c,
 * RSX_UPSCALE=fsr3; rsx_vulkan_fsr3.cpp).
 *
 * The FidelityFX SDK 1.1.4's upscaler (third_party/fidelityfx_vk, MIT) on the
 * SDK's own Vulkan backend, compiled in: no DLL, no Vulkan loader, the
 * shaders SPIR-V made ahead of time. A plain C interface (the SDK is C++);
 * the engine includes <vulkan/vulkan.h> (with VK_NO_PROTOTYPES) before this.
 * Built where the engine's CMake block adds it (PS3RECOMP_VK_FSR3). */
#ifndef PS3RECOMP_RSX_VULKAN_FSR3_H
#define PS3RECOMP_RSX_VULKAN_FSR3_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The engine's device, once it is made. */
typedef struct rsx_vk_fsr3_device {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    PFN_vkGetInstanceProcAddr get_instance_proc;
    PFN_vkGetDeviceProcAddr get_device_proc;
    int fp16;              /* shaderFloat16 and shaderInt16 enabled: the 16-bit shaders where the SDK asks for them */
    int wave;              /* the two pyramid passes may use subgroup quad operations (else their shared-memory ones) */
    int wave_fp16;         /* ... in 16-bit floats too (shaderSubgroupExtendedTypes enabled) */
    uint64_t (*fence_done)(void);      /* the last submission the GPU has finished */
    int (*fence_wait)(uint64_t value); /* wait for that one; 0 when it did not finish */
} rsx_vk_fsr3_device;

/* One upscale, recorded into cb (no rendering open). Every image is level 0,
 * layer 0: color (linear light, RGBA16F), depth (R32F, standard Z) and motion
 * (RG16F: where the pixel was minus where it is, in UV, without the jitter)
 * at w x h in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; out (RGBA16F, storage)
 * at ow x oh in VK_IMAGE_LAYOUT_GENERAL. They are left in those layouts. */
typedef struct rsx_vk_fsr3_frame {
    VkCommandBuffer cb;
    VkImage color, depth, motion, out;
    uint32_t w, h, ow, oh;
#ifdef _WIN32
    VkImageView color_view, depth_view, motion_view, out_view;
    int dlss, generate;
#endif
    float jx, jy;                    /* the jitter the scene was drawn with, scene pixels (x right, y down) */
    float dt_ms;                     /* since the last upscaled frame */
    int reset;                       /* no usable history (a cut, a new size, the first frame) */
    float sharpness;                 /* FSR's own sharpening (RCAS), 0..1; 0 leaves its pass out */
    float fov_y, z_near, z_far;      /* the view's vertical field of view (radians) and planes; 0 unknown */
    uint64_t fence;                  /* the timeline value the submission of cb will signal */
} rsx_vk_fsr3_frame;

/* 1 when built in. */
int  rsx_vk_fsr3_built(void);
/* The device to make contexts on; again after a new device. */
void rsx_vk_fsr3_set_device(const rsx_vk_fsr3_device* d);
/* Records the upscale. The context is made at the first call and made again
 * when a size changes (waiting for the GPU first). It binds pipelines and
 * descriptor sets of its own. 0 when it failed (logged): FSR stays off for
 * the run. */
int  rsx_vk_fsr3_dispatch(const rsx_vk_fsr3_frame* f);
#ifdef _WIN32
int rsx_vk_interpolate(VkCommandBuffer cb, VkImage current, VkImage hudless, VkImage output,
                       uint32_t w, uint32_t h, uint64_t fence);
void rsx_vk_interpolation_gap(void);
#endif
/* Everything let go, before the device goes; harmless when nothing was made.
 * The GPU must be idle. */
void rsx_vk_fsr3_release(void);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_VULKAN_FSR3_H */

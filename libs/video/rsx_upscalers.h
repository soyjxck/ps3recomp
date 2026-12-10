/* The vendors' temporal upscalers behind one interface, for the Direct3D 12
 * engine (rsx_upscalers_d3d12.cpp; RSX_UPSCALE=fsr3 | xess | dlss).
 *
 * Each library is found at run time beside the executable and used only if it
 * is there and takes the device:
 *   FSR   amd_fidelityfx_loader_dx12.dll + amd_fidelityfx_upscaler_dx12.dll
 *         (AMD FidelityFX SDK; FSR 3.1 on any GPU, the newer version a driver
 *         offers where there is one)
 *   XeSS  libxess.dll (Intel; any GPU with Shader Model 6.4)
 *   DLSS  nvngx_dlss.dll (NVIDIA RTX; only in a build configured with the
 *         DLSS SDK, PS3RECOMP_DLSS_SDK)
 * None of them is part of this repository. */
#ifndef PS3RECOMP_RSX_UPSCALERS_H
#define PS3RECOMP_RSX_UPSCALERS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A frame for the upscaler. The resources are ID3D12Resource*: colour, depth
 * (R32_FLOAT, standard Z) and motion (R16G16_FLOAT, where the pixel was minus
 * where it is, in UV, without sub-pixel offsets) at the scene's size and in
 * a shader-resource state; output at the frame's size in the unordered-access
 * state. The jitter is the sub-pixel offset the scene was drawn with, in
 * scene pixels: the picture is moved right and down by it. */
typedef struct rsx_up_frame {
    void*    list;                 /* ID3D12GraphicsCommandList*, open */
    void*    color;
    void*    depth;
    void*    motion;
    void*    output;
    uint32_t render_w, render_h, out_w, out_h;
    float    jitter_x, jitter_y;
    float    frame_ms;             /* since the last frame */
    int      reset;                /* nothing earlier belongs to this picture */
    float    fov_y, z_near, z_far; /* the view's vertical field of view (radians) and planes; 0 unknown */
    float    sharpness;            /* 0 none to 1: for a library with a sharpening pass of its own */
} rsx_up_frame;
/* hdr (rsx_up_open): the colour is linear light that goes past 1 (an HDR
 * picture, 1 at SDR white), always in RGBA16F; else it is limited to 1. */

/* rsx_up_open's flags. */
#define RSX_UP_LINEAR    1u   /* colour in and out is linear light in RGBA16F; else the frame's own 8-bit encoding */
#define RSX_UP_SHARPENS  2u   /* it sharpens by itself (rsx_up_frame.sharpness) */

/* The library for `mode` (RSX_UPSCALE_FSR3, _XESS, _DLSS) ready for these
 * sizes on this device (ID3D12Device*): loaded and its context made, or made
 * again when a size changed (the GPU must not be using the old one: the
 * caller waits first when rsx_up_needs_idle says so). Returns 1 and the
 * flags, or 0 with a line on stderr the first time. */
int  rsx_up_open(int mode, void* device, uint32_t render_w, uint32_t render_h,
                 uint32_t out_w, uint32_t out_h, int hdr, uint32_t* flags);
/* Whether rsx_up_open would have to destroy a context the GPU may be using. */
int  rsx_up_needs_idle(int mode, uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h, int hdr);
/* The upscale, recorded into the frame's list. It leaves the list's
 * descriptor heaps, root signatures and pipeline state changed. 1 if done. */
int  rsx_up_run(int mode, const rsx_up_frame* f);
/* Everything destroyed (the GPU idle). */
void rsx_up_close(void);
/* A name for the log and a settings page: "FSR 3.1.6", "XeSS 2.0.2", ... after
 * a successful open, else the library's plain name. */
const char* rsx_up_name(int mode);

/* ---- frame generation (RSX_FRAMEGEN=fsr; =dlss: Streamline, below) ----------
 * AMD's, through the FidelityFX API: amd_fidelityfx_framegeneration_dx12.dll
 * beside the loader. The library owns the window's swap chain: a proxy that
 * the engine presents into as into any other, and that shows a frame of its
 * own making between each two. It works on any GPU, with any upscaler. */

/* The window's swap chain made by the library instead of DXGI: device
 * (ID3D12Device*), queue (ID3D12CommandQueue*), factory (IDXGIFactory*), hwnd,
 * desc (const DXGI_SWAP_CHAIN_DESC1*). *swapchain receives an
 * IDXGISwapChain4* the caller owns. 0 (and a line on stderr) when the
 * library is not there or refuses: the caller makes an ordinary one. */
int  rsx_fg_swapchain(void* device, void* queue, void* factory, void* hwnd, const void* desc, void** swapchain);

/* What the library is told before each present. With enabled = 0 the frame
 * is shown alone (a frame with no view: a menu, a movie). */
typedef struct rsx_fg_frame {
    void*    list;                  /* ID3D12GraphicsCommandList*, open: the frame's own */
    void*    depth;                 /* as rsx_up_frame's */
    void*    motion;
    void*    hudless;               /* the back buffer's picture without the title's interface (same size and
                                       format, a shader-resource state), or NULL */
    uint32_t render_w, render_h;    /* depth's and motion's size */
    uint32_t display_w, display_h;  /* the swap chain's */
    uint32_t format;                /* its DXGI_FORMAT */
    int      hdr;                   /* it is scRGB */
    int      enabled;
    int      rect[4];               /* the picture's place in the window (x, y, w, h); w = 0: all of it */
    float    jitter_x, jitter_y, frame_ms;
    int      reset;
    float    fov_y, z_near, z_far;
    float    cam_pos[3], cam_right[3], cam_up[3], cam_fwd[3];   /* world space */
} rsx_fg_frame;
/* 1 when the library took the frame (it will generate one unless enabled = 0). */
int  rsx_fg_frame_begin(const rsx_fg_frame* f);
/* Its contexts destroyed: before the swap chain's last reference is released,
 * with the GPU idle. */
void rsx_fg_close(void);

/* ---- NVIDIA Streamline: DLSS Frame Generation (RSX_FRAMEGEN=dlss) and Reflex
 * (RSX_REFLEX=on|boost), rsx_streamline_d3d12.cpp ------------------------------
 * NVIDIA's sl.interposer.dll and its plugins beside the executable, on an
 * NVIDIA GPU: DLSS Frame Generation needs a GeForce RTX 40 or 50 (more than
 * one frame between two on a 50: RSX_FRAMEGEN_MULT=2..6, or auto for the
 * display's refresh rate), Windows 10 2004 or later and hardware-accelerated
 * GPU scheduling; Reflex runs on any GeForce. While Streamline runs, the
 * queue the frames are presented from and the swap chain are its proxies.
 *
 * rsx_sl_start: after the device is made, before its queue (device: the
 * native ID3D12Device*). 1 when Streamline runs: the queue and the swap chain
 * then come from rsx_sl_queue and rsx_sl_swapchain, and every present is
 * marked with rsx_sl_present(0) before and (1) after.
 * rsx_sl_swapchain: the proxy swap chain (desc: DXGI_SWAP_CHAIN_DESC1*,
 * fullscreen_desc: DXGI_SWAP_CHAIN_FULLSCREEN_DESC* or NULL); frames are
 * generated on it when rsx_sl_fg_on says so (not with an scRGB picture).
 * rsx_sl_frame: as rsx_fg_frame_begin, before each present.
 * rsx_sl_stop: before the swap chain and the device are released. */
int  rsx_sl_start(void* device, int want_fg);
int  rsx_sl_queue(const void* desc, void** queue);
int  rsx_sl_swapchain(void* queue, void* factory, void* hwnd, const void* desc, const void* fullscreen_desc, void** swapchain);
int  rsx_sl_fg_on(void);
int  rsx_sl_frame(const rsx_fg_frame* f);
void rsx_sl_present(int end);
void rsx_sl_stop(void);
const char* rsx_sl_name(void);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_UPSCALERS_H */

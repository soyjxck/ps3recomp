/*
 * ps3recomp - the register-file draw engine's D3D12 backend (Windows)
 *
 * rsx_draw_engine.c (libs/video/rsx_draw_engine.h) decodes the NV4097
 * register file and drives a backend through rsx_draw_backend: resources by
 * handle, pipelines from the decompilers' HLSL plus render state, and one
 * record per draw or clear. This file is that interface over Direct3D 12,
 * written against rsx_metal_backend.m's s_engine_backend, whose record
 * stream and object tables it mirrors so the two can be read side by side.
 *
 * Shape:
 *   - bind_* calls accumulate into s_pending; draw/clear/snapshot calls
 *     append an EngRecord. Nothing touches a command list until a submit.
 *   - Vertices, indices and constants are copied into one UPLOAD-heap arena
 *     per submit (the "stage"); texture rows go through the same arena and a
 *     copy record ordered with the draws.
 *   - A submit opens a command list on one of ENG_FRAMES allocator slots,
 *     walks the records emitting barriers from per-object state tracking,
 *     resolves the occlusion queries and signals a fence. Each slot owns a
 *     region of the shader-visible SRV heap and a sampler heap of its own,
 *     so a slot is reused only once its fence has passed.
 *   - A windowed present keeps at most ENG_INFLIGHT submits queued; every
 *     other submit (query fence, guest reference, headless) waits.
 *
 * Handles are 1-based indices into one object table (textures, colour and
 * depth targets, snapshots and views alike), because the engine binds all of
 * them through bind_textures. Pipelines have their own table.
 *
 * PS3RECOMP_D3D12_HEADLESS=1 renders without a window (tools/rsx_replay);
 * PS3RECOMP_RSX_ENGINE=vtable keeps the old rsx_state path in
 * rsx_d3d12_backend.c instead of this one.
 */
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <io.h>
#include <direct.h>

#include "rsx_draw_engine.h"
#include "rsx_texture_layout.h"
#include "rsx_d3d12_engine.h"
#include "rsx_host_mouse.h"
#include "rsx_present_pace.h"
#include "rsx_hdr_display.h"
#include "rsx_warmup.h"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "synchronization.lib")

/* COM through C: obj->lpVtbl->Method(obj, ...). */
#define CALL(o, m, ...) ((o)->lpVtbl->m((o), __VA_ARGS__))
#define CALL0(o, m)     ((o)->lpVtbl->m((o)))
#define RELEASE(p)      do { if (p) { (p)->lpVtbl->Release(p); (p) = NULL; } } while (0)

#define ENG_MAX_OBJECTS   4096
#define ENG_HELPER_CONSTANTS 32  /* the helper passes' root constants (b0) */
#define ENG_HELPER_SRVS 4        /* and their textures, t0..t3 */
#define ENG_MAX_PIPES     4096
#define ENG_MAX_RECORDS   8192
#define ENG_MAX_VIEWS     256
#define ENG_MAX_BLOBS     4096
#define ENG_MAX_SAMPLERS  256
#define ENG_MAX_BUFS      16384
/* Where a reservation in the stage starts. Texture uploads are copied out of
 * the stage with CopyTextureRegion, whose placed footprint has to start on
 * D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT (512) -- constant buffers need only
 * 256. A device that reports UnrestrictedBufferTextureCopyPitchSupported
 * (Windows 11's runtime with a current driver) takes any offset, so 256 went
 * unnoticed there; on Windows 10 the copy made the whole command list fail
 * to close (E_INVALIDARG), and the engine stopped drawing for the rest of
 * the session on the first loading screen. */
#define ENG_ALIGN         512u
#define ENG_STAGE_MAX     (384u << 20)
#define ENG_STAGE_CHUNK   (16u << 20)
#define ENG_FRAMES        4           /* allocator slots */
#define ENG_INFLIGHT      2           /* windowed presents queued at most */
#define ENG_SRV_PER_SLOT  16384u      /* shader-visible SRV descriptors per slot */
#define ENG_SMP_PER_SLOT  2048u       /* the D3D12 sampler-heap maximum */
#define ENG_SRV_TABLE     (RSX_BE_MAX_TEXTURES + RSX_BE_MAX_VERTEX_TEXTURES) /* 20 */
#define ENG_QUERIES_PER_SLOT 16384u
#define ENG_VIS_SLOTS     16384u
#define ENG_MAX_REPORTS   4096
#define ENG_SRV_NULL      ENG_MAX_OBJECTS   /* CPU SRV heap slot for the null texture */
#define ENG_DEPTH_FMT     DXGI_FORMAT_D32_FLOAT_S8X24_UINT
#define ENG_DEPTH_RES_FMT DXGI_FORMAT_R32G8X24_TYPELESS
#define ENG_DEPTH_SRV_FMT DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS
#define ENG_SHADER_READ   (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)

typedef enum { OBJ_NONE = 0, OBJ_TEXTURE, OBJ_COLOR, OBJ_DEPTH, OBJ_SNAPSHOT, OBJ_VIEW } EngObjKind;

typedef struct {
    ID3D12Resource* res;        /* NULL for a view: see alias            */
    EngObjKind kind;
    u32 alias;                  /* OBJ_VIEW: the surface handle it views */
    DXGI_FORMAT fmt;
    u32 w, h, mips, faces;      /* host pixels                           */
    u32 gw, gh;                 /* guest pixels; w,h = gw,gh * the scale  */
    D3D12_RESOURCE_STATES state;
    int has_rtv, has_dsv;       /* RTV/DSV written at slot handle-1      */
    int retired;
    u32 heap;                   /* a placed texture: its heap + 1, and    */
    u64 heap_off, heap_size;    /* its range there (see the texture heaps) */
    /* MSAA (see eng_ms_*): the multisampled twin a 3D pass draws into, made
     * at the pass's first use; `res` stays the single-sampled one that every
     * read uses. ms_dirty: the twin has draws `res` lacks, in host pixels
     * [ms_x0,ms_x1) x [ms_y0,ms_y1). ms_stale: `res` was written another
     * way (a pass without depth, an upload), so the twin is refreshed from
     * it (a depth twin: cleared) before its next pass. */
    ID3D12Resource* ms;
    D3D12_RESOURCE_STATES ms_state;
    int ms_dirty, ms_stale;
    int ms_znewer;              /* a depth twin has passes `res` lacks */
    u32 zc_flags; float zc_depth; u8 zc_stencil;   /* a clear `res` has not had yet (eng_ms_clear_due) */
    u32 ms_x0, ms_y0, ms_x1, ms_y1;
    /* A display buffer while the scene is drawn smaller than the frame (see
     * "two sizes" below): `out` is the frame at its full size, `res` the
     * scene-sized image the passes before the composite use. disp: it has
     * been presented, so it is a display buffer. out_draw: this frame's
     * draws go to `out` (from its first draw with every channel enabled and
     * no depth or stencil test to its present). out_cur: `out` holds the
     * newest whole image, and is what
     * a present and a readback take. res_fresh: `res` was drawn or cleared
     * since the last present, so a texture read before out_draw means it.
     * res_full: a draw with every channel enabled went into `res` this frame
     * (one tested against a depth target), so `res` holds part of the
     * picture: it is carried into `out` when the frame moves there other
     * than at the composite, and it is the frame if the frame never does. */
    ID3D12Resource* out;
    D3D12_RESOURCE_STATES out_state;
    u32 out_w, out_h;
    u8 disp, out_draw, out_cur, res_fresh, res_full;
} EngObj;

/* ---- internal resolution --------------------------------------------------
 *
 * RSX_SCALE=<factor> (1 = the title's own 1280x720; 2 = 2560x1440; 3 = 4K).
 * Render targets, depth targets and their snapshots are created `factor`
 * times the size the guest asked for; viewports, scissors and clear
 * rectangles are scaled to match; everything a shader samples is addressed
 * in normalised coordinates and needs nothing. What crosses back into the
 * guest's world is scaled down: a readback is resampled to the guest size,
 * an occlusion count is divided by factor^2, and a fragment program's WPOS
 * is divided back to guest pixels (a title computes screen UVs from it).
 * Guest textures (uploaded pixels) are never scaled.
 *
 * RSX_DISPLAY=windowed|borderless|fullscreen: a bordered window of
 * RSX_WINDOW=<w>x<h> (default 1280x720); a borderless window the size of
 * the primary display; or exclusive full screen at the display's current
 * mode. (RSX_FULLSCREEN=1 is the old spelling of borderless.) The present blit resamples the surface to
 * the window whatever the two sizes are.
 *
 * RSX_SCALE_MIN=<n> (default 64): a target smaller than n in either
 * dimension stays at the guest size. Drakengard 3 builds its 256x16
 * colour-grading table in a render target, texel by texel from WPOS; scaled,
 * the table came out wrong (its whites 75% grey) and tone mapping then put
 * olive blotches on dark surfaces. So the scale is per target, and so is
 * everything that follows from it, from the target a pass draws into:
 * viewports, scissors and clear rectangles (recorded in guest pixels, scaled
 * at encoding), occlusion counts, depth-snapshot sizes, and WPOS -- a pass
 * into an unscaled target uses a second pipeline state whose fragment program
 * does not divide it (EngPipeline.ps_plain, built on first use). As the
 * Metal engine does (rsx_metal_backend.m, eng_obj_fx). */
static float s_scale = 1.0f;
static u32 s_scale_min = 64;
/* ---- two sizes ---------------------------------------------------------------
 *
 * With an upscaler on (RSX_UPSCALE, RSX_UPSCALE_QUALITY) the scene is drawn
 * smaller than the frame: RSX_SCALE stays the frame's size (s_out_scale), and
 * every target is made at s_scale = RSX_SCALE x rsx_render_fraction() as
 * above. A display buffer then has two images. `res`, at the scene's size, is
 * what the passes before the title's composite use it for (Drakengard 3: the
 * depth pre-pass's colour attachment, and the shadow mask in its red
 * channel). `out` (EngObj.out), at the frame's size, is the frame: the first
 * draw of a frame into a display buffer with every colour channel enabled
 * that tests no depth or stencil moves the buffer's draws to `out` until its
 * present. (A draw tested against a depth target is a pass of the scene and
 * stays in `res`: in Drakengard 3's foggy stages each character's shadow is
 * projected into the buffer through a stencil-tested volume with every
 * channel enabled.) When that draw is the composite -- unblended, without
 * depth, reading a target of the scene's size -- it is drawn into `res` as
 * before and the upscaler makes `out` from it; otherwise (a menu, a movie) it
 * is drawn into `out` directly, like every draw after it: the title's
 * interface is drawn at the frame's size whatever the scene's. s_split: any
 * of this is in effect. */
static float s_out_scale = 1.0f;
static int s_split;
static int s_up_mode;                            /* rsx_upscale_mode() as last applied */
extern int g_rsx_motion_on;                      /* rsx_draw_engine.c */
float rsx_render_fraction(void);                 /* rsx_draw_engine.c */
/* RSX_FRAMEGEN=fsr (rsx_framegen_mode): the window's swap chain is the
 * FidelityFX library's (rsx_upscalers.h), which shows a frame of its own
 * making between each two presented. s_fg_want: asked for; s_fg_on: the
 * swap chain in use is the library's. It is given the frame's depth, motion
 * and view before each present (eng_framegen_frame), so a temporal upscaler
 * runs while it is on: FSR at the frame's own size when none is chosen. Not
 * in exclusive full screen, nor headless. */
int rsx_framegen_mode(void);                     /* rsx_draw_engine.c */
static int s_fg_want, s_fg_on;
/* RSX_FRAMEGEN=dlss: NVIDIA's DLSS Frame Generation through Streamline
 * (rsx_upscalers.h) where it runs, else FSR's as above. s_sl_on: Streamline
 * runs (also for RSX_REFLEX alone): the queue and the swap chain are its
 * proxies, and each present is marked for it. s_fg_kind: whose frames the
 * swap chain makes (1 FSR, 2 DLSS). */
static int s_fg_dlss_want, s_sl_on, s_fg_kind;
static int eng_reshade_on(void);                 /* RSX_RESHADE: see "ReShade" below */
int g_rsx_reshade_depth = 1;                     /* its depth passes, while it is on; a host's A/B may switch them */
extern volatile int g_rsx_display_reload;   /* rsx_draw_engine.c */
static u32 s_win_w, s_win_h;                 /* the window and swap chain */
typedef enum { DISP_WINDOWED = 0, DISP_BORDERLESS, DISP_FULLSCREEN } EngDisplayMode;
static EngDisplayMode s_display = DISP_WINDOWED;
static u32 sc_dim(u32 v) { u32 r = (u32)((float)v * s_scale + 0.5f); return v && !r ? 1u : r; }
static u32 sc_pos(u32 v) { return (u32)((float)v * s_scale + 0.5f); }
/* [x, x+w) in guest pixels -> host pixels, as the two ends rounded, so
 * neighbouring rectangles still meet. */
static void sc_rect(u32* x, u32* y, u32* w, u32* h)
{
    const u32 x0 = sc_pos(*x), y0 = sc_pos(*y), x1 = sc_pos(*x + *w), y1 = sc_pos(*y + *h);
    *x = x0; *y = y0; *w = x1 - x0; *h = y1 - y0;
}
/* Whether a target of this guest size is created at the internal resolution. */
static int eng_scales(u32 w, u32 h) { return s_scale != 1.0f && w >= s_scale_min && h >= s_scale_min; }
static void eng_read_scale(void)
{
    const char* m = getenv("RSX_SCALE_MIN");
    if (m && *m) s_scale_min = (u32)atoi(m);
    const char* e = getenv("RSX_SCALE");
    s_scale = 1.0f;
    if (e && *e) {
        const float f = (float)atof(e);
        if (f >= 0.5f && f <= 8.0f) s_scale = f;
        else fprintf(stderr, "[RSX d3d12] RSX_SCALE=%s ignored (0.5 to 8)\n", e);
    }
    /* The frame's size, and the scene's within it. */
    s_out_scale = s_scale;
    s_up_mode = rsx_upscale_mode();
    s_fg_want = rsx_framegen_mode() != 0;
    s_fg_dlss_want = rsx_framegen_mode() == 2;
    /* ReShade cannot see into the frame generation library's swap chain: it
     * is DXGI's own while ReShade is there. */
    if (s_fg_want && eng_reshade_on()) {
        static int said;
        if (!said++) fprintf(stderr, "[RSX d3d12] ReShade: frame generation off (RSX_FRAMEGEN asks for it; ReShade needs the game's own swap chain)\n");
        s_fg_want = 0;
    }
    if (s_fg_want && s_up_mode < RSX_UPSCALE_TAA) s_up_mode = RSX_UPSCALE_FSR3;   /* its inputs are a temporal upscaler's */
    const float frac = rsx_render_fraction();
    s_split = 0;
    if (frac < 0.999f || s_up_mode >= RSX_UPSCALE_TAA) {
        s_scale = s_out_scale * frac;
        s_split = 1;
    }
    g_rsx_motion_on = s_up_mode >= RSX_UPSCALE_TAA;   /* each surface's own motion (eng_velocity_draw) */
}
/* The same for a display buffer's full-size image. */
static u32 out_dim(u32 v) { u32 r = (u32)((float)v * s_out_scale + 0.5f); return v && !r ? 1u : r; }

typedef struct {
    ID3DBlob* vs; ID3DBlob* ps;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;   /* everything but the topology class */
    D3D12_INPUT_ELEMENT_DESC il[RSX_DSP_NUM_VERTEX_ATTR];
    ID3D12PipelineState* pso[3];               /* by topology class: point, line, triangle */
    int failed[3];
    int live;
    /* A fragment program that reads WPOS, at RSX_SCALE != 1: its text as
     * the decompiler gave it (WPOS not divided), and that build's states,
     * for passes into a target kept at the guest size. NULL otherwise. */
    char* ps_plain;
    ID3DBlob* ps1;
    ID3D12PipelineState* pso1[3];
    int failed1[3];
    /* ... and for a draw into a display buffer's full-size image (EngObj.out),
     * the build that divides WPOS by the frame's scale, on first use. */
    ID3DBlob* ps2;
    ID3D12PipelineState* pso2[3];
    int failed2[3];
    u32 vs_blocks;   /* the vertex constants its vertex program reads (eng_vs_blocks) */
    /* Object motion (eng_velocity_draw): the vertex program's text, kept
     * while a temporal upscaler is on, and the build that runs it on this
     * frame's and the last frame's constants, by topology class. */
    char* vs_text;
    ID3D12PipelineState* vel_pso[3];
    int vel_failed[3], vel_asked[3];
    /* The same geometry with the snapshot-copy pixel shader (see
     * eng_encode_copy_draw), by topology class, for one target format. */
    ID3D12PipelineState* copy_pso[3];
    DXGI_FORMAT copy_fmt[3];
    int copy_failed[3];
    /* The same reading the target's multisampled twin (eng_ms_*): for a
     * snapshot taken while the twin holds draws the target lacks, instead
     * of a resolve of the whole twin first. */
    ID3D12PipelineState* copy_pso_ms[3];
    DXGI_FORMAT copy_fmt_ms[3];
    int copy_failed_ms[3];
    /* The MSAA build (s_ms_n samples), for passes into MSAA twins. */
    ID3D12PipelineState* psoms[3];
    int failedms[3];
    /* A fragment program whose text names rsx_hdr_plane writes the HDR
     * highlight plane at SV_TARGET1 (eng_hdr_plane_*): the build with that
     * second target, for a pass into one target while HDR is on. */
    int hdr_plane;
    ID3D12PipelineState* psoh[3];
    int failedh[3];
} EngPipeline;
static const char kSnapCopyHLSL[] =
    "Texture2D rsx_tex[16] : register(t0);\n"
    "struct PSInput { float4 position : SV_POSITION; };\n"
    "float4 main(PSInput input) : SV_Target0 { return rsx_tex[0].Load(int3((int2)input.position.xy, 0)); }\n";
static ID3DBlob* s_snap_copy_ps;
/* The same from a multisampled twin, the samples averaged: what a resolve
 * of the pixel would give. Built for the sample count in use (eng_ms_apply). */
static const char kSnapCopyMsHLSL[] =
    "Texture2DMS<float4, %u> rsx_tex_ms : register(t0);\n"
    "struct PSInput { float4 position : SV_POSITION; };\n"
    "float4 main(PSInput input) : SV_Target0 {\n"
    "  int2 p = (int2)input.position.xy; float4 c = 0;\n"
    "  [unroll] for (int s = 0; s < %u; s++) c += rsx_tex_ms.Load(p, s);\n"
    "  return c / %u; }\n";
static ID3DBlob* s_snap_copy_ms_ps;
/* RSX_MS_TWIN=0 (read on first use; the host A/B, DOD3_AB=mstwin, flips it):
 * snapshots resolve the whole twin first and passes without a real depth
 * target draw single-sampled, as before. */
int g_rsx_ms_twin = -1;
static u64 s_snap_incr_n, s_snap_full_n, s_snap_copy_draws;   /* RSX_GPU_TIME */
int g_rsx_snap_incr = -1;   /* RSX_SNAP_INCR (see eng_encode_records) */


typedef struct { u64 hash; ID3DBlob* blob; } EngBlob;
typedef struct { u64 key; } EngSampler;   /* the descriptor lives at CPU sampler slot i+1 */
typedef struct { u32 surface, remap, format, view; } EngView;

typedef enum {
    ENG_REC_DRAW, ENG_REC_CLEAR_COLOR, ENG_REC_CLEAR_DS, ENG_REC_DEPTH_RESOLVE,
    ENG_REC_COLOR_COPY, ENG_REC_CLEAR_DS_RECT, ENG_REC_UPLOAD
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
    float clear_rgba[4];
    u32   clear_flags;
    float clear_depth;
    u8    clear_stencil;
    u32   resolve_dst;
    u32   resolve_packed;
    u32   vis;
    u32   vbuf;
    u32   clear_rect[4];
    /* ENG_REC_UPLOAD: stage offset, subresource and footprint. */
    u32   up_off, up_sub, up_w, up_h, up_pitch;
    /* The draw's vertex constants of the last frame (bind_vs_constants_prev),
     * staged; vsp_bytes 0: none. */
    u32   vsp_off, vsp_bytes;
    /* A draw of the title's view that writes depth (g_rsx_view_draw). */
    u8    view;
} EngRecord;

/* One UPLOAD-heap chunk, mapped for its whole life. What a submit stages is
 * a chain of them (see staging). */
typedef struct {
    ID3D12Resource* res;
    u8* mapped;
    D3D12_GPU_VIRTUAL_ADDRESS va;
    u32 cap;
    u32 base, used;   /* in a chain: where it starts in the records' offsets, and its fill */
    u64 fence;        /* the submit that last used it */
    u32 seq;          /* and that submit's number */
    int in_use;       /* 1: handed to a submit that may still be running; 2: in the chain being built */
} EngStage;
#define ENG_STAGE_POOL 64
#define ENG_STAGE_KEEP 8      /* chunks kept however long they go unused */
#define ENG_STAGE_IDLE 600u   /* submits a chunk beyond those is kept unused */


typedef struct { u32 slot, index; } EngVisReport;

/* A submit the GPU may still be running. */
typedef struct {
    u64 fence;
    u32 q_slot, q_count;             /* its queries, in allocator slot q_slot's region */
    u32* q_vis;                      /* vis counter per query */
    EngVisReport* reports; u32 n_reports;
    int live;
} EngSubmit;
#define ENG_MAX_SUBMITS 16

/* ---- state ---------------------------------------------------------------- */

static int s_active, s_headless, s_ready;
static HWND s_hwnd; static int s_window_closed;
/* Exclusive full screen is dropped by DXGI when the window loses focus and
 * does not come back on its own: set by WM_ACTIVATEAPP, acted on before the
 * next present (SetFullscreenState and the ResizeBuffers it requires must
 * not run inside the message handler). */
static int s_fs_restore;
static u32 s_width, s_height;
static ID3D12Device* s_dev;
static ID3D12CommandQueue* s_queue;
static IDXGISwapChain3* s_swap;
static ID3D12Resource* s_backbuf[3];
static ID3D12DescriptorHeap* s_backbuf_rtv_heap;
static ID3D12Resource* s_offscreen;              /* headless present target */
static ID3D12Fence* s_fence; static HANDLE s_fence_event; static u64 s_fence_value;
static ID3D12CommandAllocator* s_alloc[ENG_FRAMES]; static u64 s_alloc_fence[ENG_FRAMES];
static ID3D12GraphicsCommandList* s_list; static int s_list_open; static u32 s_slot;
static ID3D12CommandAllocator* s_calloc[ENG_FRAMES]; static u64 s_calloc_fence[ENG_FRAMES];   /* eng_copy_list */
static ID3D12GraphicsCommandList* s_clist;
static ID3D12DescriptorHeap* s_srv_cpu;          /* ENG_MAX_OBJECTS + 1 */
static ID3D12DescriptorHeap* s_rtv_cpu;
static ID3D12DescriptorHeap* s_dsv_cpu;
static ID3D12DescriptorHeap* s_smp_cpu;          /* ENG_MAX_SAMPLERS + 1 */
static ID3D12DescriptorHeap* s_srv_gpu;          /* ENG_FRAMES * ENG_SRV_PER_SLOT */
static ID3D12DescriptorHeap* s_smp_gpu[ENG_FRAMES];
static u32 s_srv_step, s_rtv_step, s_dsv_step, s_smp_step;
static u32 s_srv_used, s_smp_used;               /* within the current slot's region */
static ID3D12QueryHeap* s_qheap; static ID3D12Resource* s_qread; static u32 s_q_used;
/* RSX_GPU_TIME=1: a timestamp at the start and end of every command list.
 * Every 5 s: submits a second, the GPU's busy time, the mean GPU time of a
 * submit the walker waits on and of one it does not, and how long a list sat
 * in the queue before the GPU started it -- is a synchronous wait GPU work,
 * or latency? */
static ID3D12QueryHeap* s_tsheap; static ID3D12Resource* s_tsread; static u64 s_ts_freq;
static struct { u64 fence; int kind; LARGE_INTEGER cpu_exec; u32 tr; } s_ts_slot[ENG_FRAMES];
static int s_submit_kind;   /* 0 present / other, 1 waited on */
static u64 s_gt_draws, s_gt_bar_calls, s_gt_bars, s_gt_pso, s_gt_queries, s_gt_copies;

/* RSX_GPU_TIME=2: also a timestamp wherever the recorded work changes target
 * (a "pass": the draws into one set of targets, a clear, a copy, a depth
 * resolve, the uploads), and every 5 s the passes that took the most GPU
 * time, by kind, target size and format. Where the GPU time of a frame goes
 * at 4K, which scales differently from the walker's. */
#define ENG_PASS_MAX 1024u
typedef struct { u8 kind; u8 nrt; u16 w, h; u32 fmt; u32 draws; } EngPassDesc;
static EngPassDesc s_pass[ENG_FRAMES][ENG_PASS_MAX]; static u32 s_pass_n[ENG_FRAMES];
static ID3D12QueryHeap* s_pheap; static ID3D12Resource* s_pread;
static ID3D12RootSignature* s_rootsig;
static ID3D12RootSignature* s_helper_rootsig;
static ID3D12PipelineState* s_blit_pso, *s_depth_pso, *s_depth_pack_pso;
static ID3D12PipelineState* s_depth_ms_pso, *s_depth_pack_ms_pso;   /* MSAA depth reads */
static ID3DBlob* s_helper_vs_blob; static ID3DBlob* s_helper_blit_blob; /* kept: MSAA refresh pipelines */
static ID3D12PipelineState* s_zcopy_ms_pso;   /* MSAA depth twin -> its single-sampled target */
static ID3D12PipelineState* s_present_pso, *s_fxaa_pso;   /* rsx_present_passes.h */
static ID3D12PipelineState* s_present_hdr_pso;   /* kPresentHdrHLSL: into an scRGB back buffer (RSX_HDR) */
static ID3D12PipelineState* s_overlay_hdr_pso;   /* kOverlayHdrHLSL: the host overlay over it (eng_overlay_draw) */
int rsx_aa_mode(void);                                    /* rsx_draw_engine.c */
/* RSX_UPSCALE=fsr: FidelityFX Super Resolution 1.0 (AMD, MIT, third_party/fsr1)
 * on a frame smaller than its place in the window: EASU enlarges it to that
 * size, RCAS sharpens it (RSX_FSR_SHARPNESS: stops of less sharpening, 0 the
 * most, default 0.25), and the present blit is then one tap. After FXAA, if
 * that is on. Not with an HDR back buffer, whose present reads the frame's
 * own pixels against the HDR plane. */
int rsx_upscale_mode(void);                               /* rsx_draw_engine.c */
static ID3D12PipelineState* s_easu_pso, *s_rcas_pso;
/* The temporal upscalers' passes (rsx_temporal_passes.h; "temporal" below). */
static ID3D12PipelineState* s_motion_pso, *s_taa_pso, *s_taa_out_pso, *s_up_in_pso, *s_motion_show_pso;
static ID3D12PipelineState* s_fg_cover_pso, *s_fg_take_pso;   /* frame generation: eng_fg_cover */
static ID3D12PipelineState* s_up_in_hdr_pso, *s_up_out_hdr_pso;   /* the same with an HDR back buffer */
static ID3DBlob* s_vel_ps;   /* kVelocityPS: an "again" draw's pixel shader (object motion) */
static ID3D12Resource* s_null_tex;
static SRWLOCK s_pipe_lock = SRWLOCK_INIT;
static int s_vsync = 1;
/* Windowed and borderless presents go through the compositor, which holds a
 * flip-model swap chain to the display's refresh even at sync interval 0
 * unless the chain allows tearing. With vsync off and the system supporting
 * it (DXGI_FEATURE_PRESENT_ALLOW_TEARING), the chain is created with the
 * flag and presents carry it, so the frame rate is not capped at the
 * refresh. Exclusive full screen does not need it. */
static int s_tearing = 0;

static EngObj s_obj[ENG_MAX_OBJECTS];
static u32 s_obj_count, s_obj_free[ENG_MAX_OBJECTS], s_obj_free_count;
static EngPipeline s_pipe[ENG_MAX_PIPES]; static u32 s_pipe_count;
static EngBlob s_blob[ENG_MAX_BLOBS]; static u32 s_blob_count;
static EngSampler s_samp[ENG_MAX_SAMPLERS]; static u32 s_samp_count;
#define ENG_SAMP_HASH 1024u              /* 2^10: the shift in eng_sampler_slot */
static u16 s_samp_hash[ENG_SAMP_HASH];   /* sampler + 1 by its key; at most a quarter full */
static EngView s_view[ENG_MAX_VIEWS]; static u32 s_view_count;
static u32 s_rec_count, s_dropped;   /* records in the batch being recorded (s_wb) */
static EngRecord s_pending;
static ID3D12Resource* s_buf[ENG_MAX_BUFS]; static u32 s_buf_bytes[ENG_MAX_BUFS];
static u32 s_buf_count, s_buf_free[ENG_MAX_BUFS], s_buf_free_count; static u8 s_buf_retired[ENG_MAX_BUFS];
static EngStage s_stage[ENG_STAGE_POOL];
static EngSubmit s_sub[ENG_MAX_SUBMITS];
/* Taken to look for a free record, to set one live, and to deliver: the walker
 * delivers, and so does the query fence's thread (eng_qa_main). */
static SRWLOCK s_sub_lock = SRWLOCK_INIT;
static u32 s_submit_seq;
/* What one submit is made of: its records, and the stage chunks they point
 * into. The walker records one batch at a time (s_wb); the encoder's is s_eb.
 * Without the encoder thread there is one batch, both. See "the encoder
 * thread". */
#define ENG_BATCHES 4
#define ENG_MAX_COPIES 4096
typedef struct {
    EngRecord* rec;                    /* [ENG_MAX_RECORDS] */
    int chain[ENG_STAGE_POOL];         /* the stage chunks, */
    volatile LONG chain_n;             /* and how many */
    struct { u32 page, off, from, bytes; } copy[ENG_MAX_COPIES];   /* stage -> vertex page, before the list */
    volatile LONG copy_n;
    u64 fence;                         /* what the submit signals; known from the start */
    u32 seq;                           /* s_submit_seq while it was recorded */
    int wait;                          /* the walker waits for it (RSX_GPU_TIME) */
    EngSubmit* sub;
    volatile LONG pub;                 /* records handed to the encoder */
    volatile LONG closed;              /* and no more come: submit it */
} EngBatch;
static EngRecord s_batch_rec[ENG_BATCHES][ENG_MAX_RECORDS];
static EngBatch s_batch[ENG_BATCHES];
static EngBatch* s_wb = &s_batch[0];
static EngBatch* s_eb = &s_batch[0];
static int s_enc_on;                   /* the encoder thread is in use */
static DWORD s_enc_tid;
static HANDLE s_enc_event;             /* its own fence waits */
static u32 s_vs_cb_seq = ~0u, s_vs_cb_off, s_vs_cb_bytes;
static u64 s_vis_count[ENG_VIS_SLOTS]; static u32 s_vis_next, s_vis_cur;
static EngVisReport s_vis_pending[ENG_MAX_REPORTS]; static u32 s_vis_npending;
static u32 s_q_vis[ENG_QUERIES_PER_SLOT];     /* vis counter per query of the list being encoded */
/* Set on a query whose pass drew into a scaled target: its count is in host
 * pixels and is divided by the scale squared when read. */
#define ENG_Q_SCALED 0x80000000u
/* ... and in an MSAA pass a count is of samples: log2 of the sample count
 * in bits 28-29, divided out when read. */
#define ENG_Q_MS_SHIFT 28
#define ENG_Q_INDEX 0x0FFFFFFFu
static u64 eng_q_count(u32 qv, u64 c)
{
    if ((qv & ENG_Q_SCALED) && s_scale != 1.0f) c = (u64)((double)c / ((double)s_scale * (double)s_scale) + 0.5);
    const u32 ms = (qv >> ENG_Q_MS_SHIFT) & 3u;
    if (ms) c = (c + (1u << ms) / 2) >> ms;
    return c;
}
static u32 s_clear_argb;
static u32 s_fallback_depth[8]; static u32 s_fallback_n;
static u32 s_present_center;                  /* last presented centre pixel, headless */
static u32 s_stat_tex, s_stat_snap, s_stat_snap_reused, s_stat_buf, s_stat_rt;   /* created since the last RSX_OBJ_STATS line */

/* Released depth-snapshot textures, kept for the next request of the same
 * size and format: a committed D3D12 resource costs the walker a kernel
 * round trip to create and another to free, and this title asks for a few
 * snapshots a frame. */
#define ENG_SNAP_POOL 64
static struct { ID3D12Resource* res; DXGI_FORMAT fmt; u32 w, h; u64 fence; D3D12_RESOURCE_STATES state; } s_snap_pool[ENG_SNAP_POOL];
static u32 s_snap_pool_n;

/* ---- small helpers -------------------------------------------------------- */

static u64 fnv1a64(const void* data, u32 n, u64 h)
{
    const u8* p = (const u8*)data;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static DXGI_FORMAT eng_dxgi(rsx_be_format f)
{
    switch (f) {
    case RSX_BE_FMT_R8:              return DXGI_FORMAT_R8_UNORM;
    case RSX_BE_FMT_R8G8:            return DXGI_FORMAT_R8G8_UNORM;
    case RSX_BE_FMT_R8G8B8A8:        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case RSX_BE_FMT_BC1:             return DXGI_FORMAT_BC1_UNORM;
    case RSX_BE_FMT_BC2:             return DXGI_FORMAT_BC2_UNORM;
    case RSX_BE_FMT_BC3:             return DXGI_FORMAT_BC3_UNORM;
    case RSX_BE_FMT_R16:             return DXGI_FORMAT_R16_UNORM;
    case RSX_BE_FMT_R16G16:          return DXGI_FORMAT_R16G16_UNORM;
    case RSX_BE_FMT_R16G16F:         return DXGI_FORMAT_R16G16_FLOAT;
    case RSX_BE_FMT_R16G16B16A16F:   return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case RSX_BE_FMT_R32F:            return DXGI_FORMAT_R32_FLOAT;
    case RSX_BE_FMT_R32G32B32A32F:   return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default:                         return DXGI_FORMAT_R8_UNORM;
    }
}

static u32 eng_bpp(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8_UNORM: return 1;
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R16_UNORM: return 2;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32_FLOAT: return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    default: return 4;
    }
}

/* The crossbar's selectors arrive in A,R,G,B order; RSX_REMAP_ZERO/ONE are
 * 4 and 5, which are D3D12's FORCE_VALUE_0/1. */
static UINT eng_mapping(u32 remap, u32 rsx_fmt)
{
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_fmt & 0x9Fu, sel);
    return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(sel[1], sel[2], sel[3], sel[0]);
}

static D3D12_COMPARISON_FUNC gcm_cmp(u32 f)
{
    switch (f) {
    case 0x0200: return D3D12_COMPARISON_FUNC_NEVER;
    case 0x0201: return D3D12_COMPARISON_FUNC_LESS;
    case 0x0202: return D3D12_COMPARISON_FUNC_EQUAL;
    case 0x0203: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
    case 0x0204: return D3D12_COMPARISON_FUNC_GREATER;
    case 0x0205: return D3D12_COMPARISON_FUNC_NOT_EQUAL;
    case 0x0206: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    default:     return D3D12_COMPARISON_FUNC_ALWAYS;
    }
}
static D3D12_BLEND gcm_blend_factor(u32 f, int alpha)
{
    switch (f & 0xFFFFu) {
    case 0x0000: return D3D12_BLEND_ZERO;
    case 0x0001: return D3D12_BLEND_ONE;
    case 0x0300: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
    case 0x0301: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
    case 0x0302: return D3D12_BLEND_SRC_ALPHA;
    case 0x0303: return D3D12_BLEND_INV_SRC_ALPHA;
    case 0x0304: return D3D12_BLEND_DEST_ALPHA;
    case 0x0305: return D3D12_BLEND_INV_DEST_ALPHA;
    case 0x0306: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
    case 0x0307: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
    case 0x0308: return D3D12_BLEND_SRC_ALPHA_SAT;
    case 0x8001: return D3D12_BLEND_BLEND_FACTOR;
    case 0x8002: return D3D12_BLEND_INV_BLEND_FACTOR;
    case 0x8003: return D3D12_BLEND_BLEND_FACTOR;
    case 0x8004: return D3D12_BLEND_INV_BLEND_FACTOR;
    default:     return D3D12_BLEND_ONE;
    }
}
static D3D12_BLEND_OP gcm_blend_op(u32 e)
{
    switch (e & 0xFFFFu) {
    case 0x8007: return D3D12_BLEND_OP_MIN;
    case 0x8008: return D3D12_BLEND_OP_MAX;
    case 0x800A: return D3D12_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D12_BLEND_OP_REV_SUBTRACT;
    default:     return D3D12_BLEND_OP_ADD;
    }
}
static D3D12_STENCIL_OP gcm_stencil_op(u32 op)
{
    switch (op) {
    case 0x0000: return D3D12_STENCIL_OP_ZERO;
    case 0x1E01: return D3D12_STENCIL_OP_REPLACE;
    case 0x1E02: return D3D12_STENCIL_OP_INCR_SAT;
    case 0x1E03: return D3D12_STENCIL_OP_DECR_SAT;
    case 0x150A: return D3D12_STENCIL_OP_INVERT;
    case 0x8507: return D3D12_STENCIL_OP_INCR;
    case 0x8508: return D3D12_STENCIL_OP_DECR;
    default:     return D3D12_STENCIL_OP_KEEP;
    }
}
static D3D12_TEXTURE_ADDRESS_MODE gcm_wrap(u32 w)
{
    switch (w & 0xFu) {
    case 1:  return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    case 2:  return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    case 4:  return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    case 6: case 7: case 8: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
    default: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    }
}
static D3D_PRIMITIVE_TOPOLOGY topo_d3d(rsx_topology t)
{
    switch (t) {
    case RSX_TOPOLOGY_POINTS:         return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    case RSX_TOPOLOGY_LINES:          return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    case RSX_TOPOLOGY_LINE_STRIP:     return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
    case RSX_TOPOLOGY_TRIANGLE_STRIP: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    default:                          return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
}
static int topo_class(rsx_topology t)   /* index into EngPipeline.pso */
{
    switch (t) {
    case RSX_TOPOLOGY_POINTS: return 0;
    case RSX_TOPOLOGY_LINES: case RSX_TOPOLOGY_LINE_STRIP: return 1;
    default: return 2;
    }
}

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle(ID3D12DescriptorHeap* heap, u32 step, u32 slot)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    CALL(heap, GetCPUDescriptorHandleForHeapStart, &h);
    h.ptr += (SIZE_T)slot * step;
    return h;
}
static D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle(ID3D12DescriptorHeap* heap, u32 step, u32 slot)
{
    D3D12_GPU_DESCRIPTOR_HANDLE h;
    CALL(heap, GetGPUDescriptorHandleForHeapStart, &h);
    h.ptr += (UINT64)slot * step;
    return h;
}
static D3D12_CPU_DESCRIPTOR_HANDLE obj_srv(u32 handle) { return cpu_handle(s_srv_cpu, s_srv_step, handle ? handle - 1 : ENG_SRV_NULL); }
static D3D12_CPU_DESCRIPTOR_HANDLE obj_rtv(u32 handle) { return cpu_handle(s_rtv_cpu, s_rtv_step, handle - 1); }
static D3D12_CPU_DESCRIPTOR_HANDLE obj_dsv(u32 handle) { return cpu_handle(s_dsv_cpu, s_dsv_step, handle - 1); }
/* The MSAA twins' views, at the same slots in heaps of their own. */
static ID3D12DescriptorHeap* s_rtv_ms; static ID3D12DescriptorHeap* s_dsv_ms; static ID3D12DescriptorHeap* s_srv_ms;
static D3D12_CPU_DESCRIPTOR_HANDLE obj_rtv_ms(u32 handle) { return cpu_handle(s_rtv_ms, s_rtv_step, handle - 1); }
static D3D12_CPU_DESCRIPTOR_HANDLE obj_dsv_ms(u32 handle) { return cpu_handle(s_dsv_ms, s_dsv_step, handle - 1); }
static D3D12_CPU_DESCRIPTOR_HANDLE obj_srv_ms(u32 handle) { return cpu_handle(s_srv_ms, s_srv_step, handle - 1); }
/* A display buffer's full-size image (EngObj.out), likewise; a view of the
 * buffer has its SRV of that image at its own slot. */
static ID3D12DescriptorHeap* s_rtv_out; static ID3D12DescriptorHeap* s_srv_out;
static D3D12_CPU_DESCRIPTOR_HANDLE obj_rtv_out(u32 handle) { return cpu_handle(s_rtv_out, s_rtv_step, handle - 1); }
static D3D12_CPU_DESCRIPTOR_HANDLE obj_srv_out(u32 handle) { return cpu_handle(s_srv_out, s_srv_step, handle - 1); }

static EngObj* eng_obj(u32 handle)
{
    if (!handle || handle > s_obj_count) return NULL;
    EngObj* o = &s_obj[handle - 1];
    return o->kind ? o : NULL;
}
/* The object that owns the memory: a view resolves to its surface. */
static EngObj* eng_owner(u32 handle)
{
    EngObj* o = eng_obj(handle);
    if (o && o->kind == OBJ_VIEW) o = eng_obj(o->alias);
    return o && o->res ? o : NULL;
}
/* Whether a target (or the surface a view aliases) is at the internal
 * resolution: then its pass's guest-pixel coordinates are scaled. */
static int eng_obj_scaled(u32 handle)
{
    const EngObj* o = eng_owner(handle);
    return o && o->gw && o->gh && (o->w != o->gw || o->h != o->gh);
}

static ID3D12Resource* make_buffer(D3D12_HEAP_TYPE type, u64 bytes, D3D12_RESOURCE_STATES st)
{
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = type;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = NULL;
    if (FAILED(CALL(s_dev, CreateCommittedResource, &hp, D3D12_HEAP_FLAG_NONE, &bd, st, NULL,
                    &IID_ID3D12Resource, (void**)&r)))
        return NULL;
    return r;
}

static ID3D12Resource* make_texture(DXGI_FORMAT fmt, u32 w, u32 h, u32 mips, u32 faces,
                                    D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st,
                                    const D3D12_CLEAR_VALUE* cv)
{
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = h; td.DepthOrArraySize = (UINT16)(faces ? faces : 1);
    td.MipLevels = (UINT16)(mips ? mips : 1); td.Format = fmt; td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; td.Flags = flags;
    ID3D12Resource* r = NULL;
    HRESULT hr = CALL(s_dev, CreateCommittedResource, &hp, D3D12_HEAP_FLAG_NONE, &td, st, cv,
                      &IID_ID3D12Resource, (void**)&r);
    if (FAILED(hr)) {
        static int n = 0;
        if (n < 16 && ++n) fprintf(stderr, "[rsx engine/d3d12] texture %ux%u fmt %d failed: 0x%08lX\n", w, h, (int)fmt, (long)hr);
        return NULL;
    }
    return r;
}

/* ---- where the GPU reads from ------------------------------------------------
 *
 * The vertex buffers the engine keeps across frames used to be in UPLOAD
 * heaps, which are the PC's memory: the card read every draw's vertices over
 * PCIe, 10 to 40 MB a frame, and its pipeline stood still for them -- in a
 * heavy scene of Drakengard 3 most of the GPU's frame, whatever the
 * resolution, and most of what the walker waited for at the query fence. Now
 * they are in the card's own memory: written there directly where the device
 * has GPU upload heaps (resizable BAR and a runtime that knows them), else
 * copied there once, by a list executed before the batch's own
 * (eng_copy_list). On a device that shares the PC's memory, and with
 * RSX_GPU_HEAP=0, as before; RSX_VB_HEAP=upload|gpu|copy sets it by hand.
 *
 * What a submit stages (constants, other vertices) stays in the PC's memory.
 * RSX_STAGE_HEAP=gpu puts it in the card's: 0.1 to 0.5 ms less of the GPU's
 * frame, 0 to 0.3 ms more of the walker's, which writes it, and the frame as
 * a whole about the same. */
enum { VB_HOST, VB_GPU, VB_COPY };
#define ENG_HEAP_GPU_UPLOAD ((D3D12_HEAP_TYPE)5)   /* D3D12_HEAP_TYPE_GPU_UPLOAD, not in older headers */
static int s_vb_where = VB_HOST, s_stage_gpu;

static void eng_where_init(void)
{
    struct { BOOL depth_bias, gpu_upload; } o16 = {0};   /* D3D12_FEATURE_D3D12_OPTIONS16 */
    D3D12_FEATURE_DATA_ARCHITECTURE arch = {0};
    const int up = SUCCEEDED(CALL(s_dev, CheckFeatureSupport, (D3D12_FEATURE)45, &o16, sizeof o16)) && o16.gpu_upload;
    const int uma = SUCCEEDED(CALL(s_dev, CheckFeatureSupport, D3D12_FEATURE_ARCHITECTURE, &arch, sizeof arch)) && arch.UMA;
    const char* e = getenv("RSX_GPU_HEAP");
    const int on = !(e && *e == '0') && !uma;
    s_vb_where = !on ? VB_HOST : up ? VB_GPU : VB_COPY;
    e = getenv("RSX_VB_HEAP");
    if (e && *e) s_vb_where = *e == 'g' && up ? VB_GPU : *e == 'c' ? VB_COPY : *e == 'u' ? VB_HOST : s_vb_where;
    e = getenv("RSX_STAGE_HEAP");
    if (e && *e) s_stage_gpu = *e == 'g' && up;
    fprintf(stderr, "[rsx engine/d3d12] GPU upload heaps %s%s: vertex buffers %s, staging %s\n", up ? "yes" : "no",
            uma ? ", shared memory" : "", s_vb_where == VB_GPU ? "in the card's memory" : s_vb_where == VB_COPY ? "copied to the card's memory"
            : "in the PC's memory", s_stage_gpu ? "in the card's memory" : "in the PC's memory");
}
/* A buffer the CPU writes and the GPU reads; *gpu: in the card's memory, and
 * cleared if it could not be. */
static ID3D12Resource* make_write_buffer(u64 bytes, int* gpu)
{
    if (*gpu) {
        ID3D12Resource* r = make_buffer(ENG_HEAP_GPU_UPLOAD, bytes, D3D12_RESOURCE_STATE_COMMON);
        if (r) return r;
        static int n = 0;
        if (n < 4 && ++n) fprintf(stderr, "[rsx engine/d3d12] no GPU upload heap of %llu bytes: the PC's memory instead\n", (unsigned long long)bytes);
        *gpu = 0;
    }
    return make_buffer(D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
}

/* ---- memory blocks ----------------------------------------------------------
 * A committed resource is a heap of its own, and the driver's allocation
 * behind each one is what a level's first frame waited on: several hundred
 * textures and as many vertex buffers at 0.3 to 3 ms apiece. Both now come
 * out of blocks made a few at a time, sub-allocated first fit with a sorted
 * free list (as the memory blocks of rsx_vulkan_engine.c). */
typedef struct { u64 off, size; } MemRange;
typedef struct { MemRange* fr; u32 nfr, frcap, live; } MemList;   /* a block's free ranges, and how many it has out */

static int mem_room(MemList* m)
{
    if (m->nfr < m->frcap) return 1;
    const u32 cap = m->frcap ? m->frcap * 2 : 16;
    MemRange* fr = (MemRange*)realloc(m->fr, cap * sizeof(MemRange));
    if (!fr) return 0;
    m->fr = fr; m->frcap = cap;
    return 1;
}

static int mem_take(MemList* m, u64 size, u64 align, u64* out)
{
    for (u32 i = 0; i < m->nfr; i++) {
        const u64 start = (m->fr[i].off + align - 1) & ~(align - 1);
        const u64 end = m->fr[i].off + m->fr[i].size;
        if (start + size > end) continue;
        const u64 lead = start - m->fr[i].off, tail = end - (start + size);
        if (lead && tail) {   /* split in two */
            if (!mem_room(m)) return 0;
            memmove(&m->fr[i + 2], &m->fr[i + 1], (m->nfr - i - 1) * sizeof(MemRange));
            m->fr[i].size = lead;
            m->fr[i + 1].off = start + size; m->fr[i + 1].size = tail;
            m->nfr++;
        } else if (lead) { m->fr[i].size = lead; }
        else if (tail) { m->fr[i].off = start + size; m->fr[i].size = tail; }
        else { memmove(&m->fr[i], &m->fr[i + 1], (m->nfr - i - 1) * sizeof(MemRange)); m->nfr--; }
        *out = start;
        m->live++;
        return 1;
    }
    return 0;
}

static void mem_give(MemList* m, u64 off, u64 size)
{
    u32 i = 0;
    while (i < m->nfr && m->fr[i].off < off) i++;
    if (m->live) m->live--;
    if (!mem_room(m)) return;   /* the range is lost to its block, no more */
    memmove(&m->fr[i + 1], &m->fr[i], (m->nfr - i) * sizeof(MemRange));
    m->fr[i].off = off; m->fr[i].size = size; m->nfr++;
    if (i + 1 < m->nfr && m->fr[i].off + m->fr[i].size == m->fr[i + 1].off) {
        m->fr[i].size += m->fr[i + 1].size;
        memmove(&m->fr[i + 1], &m->fr[i + 2], (m->nfr - i - 2) * sizeof(MemRange)); m->nfr--;
    }
    if (i > 0 && m->fr[i - 1].off + m->fr[i - 1].size == m->fr[i].off) {
        m->fr[i - 1].size += m->fr[i].size;
        memmove(&m->fr[i], &m->fr[i + 1], (m->nfr - i - 1) * sizeof(MemRange)); m->nfr--;
    }
}

/* A new block: all of it free. */
static void mem_fresh(MemList* m, u64 size)
{
    m->nfr = 0; m->live = 0;
    mem_give(m, 0, size);
}

/* ---- texture heaps ----------------------------------------------------------
 * A texture is placed in a 64 MB heap: placing one in a heap that exists
 * takes some tens of microseconds. One over half a heap, or that the device
 * will not place, is committed as before. RSX_TEX_HEAPS=0 commits them all.
 *
 * A placed texture holds what its range held before until it is written;
 * every texture here has all its levels uploaded before a draw reads it. */
#define TEX_HEAP_BYTES ((u64)64 << 20)
#define TEX_HEAPS      256
typedef struct { ID3D12Heap* heap; MemList m; } TexHeap;
static TexHeap s_theap[TEX_HEAPS]; static u32 s_ntheap;
int g_eng_tex_heaps = 1;

/* The texture, placed; NULL when it is to be committed instead. */
static ID3D12Resource* make_placed_texture(DXGI_FORMAT fmt, u32 w, u32 h, u32 mips, u32 faces,
                                           D3D12_RESOURCE_STATES st, u32* heap, u64* off, u64* size)
{
    *heap = 0;
    if (!g_eng_tex_heaps) return NULL;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = h; td.DepthOrArraySize = (UINT16)(faces ? faces : 1);
    td.MipLevels = (UINT16)(mips ? mips : 1); td.Format = fmt; td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    D3D12_RESOURCE_ALLOCATION_INFO ai = {0};
    CALL(s_dev, GetResourceAllocationInfo, &ai, 0, 1, &td);
    if (!ai.SizeInBytes || ai.SizeInBytes > TEX_HEAP_BYTES / 2 || !ai.Alignment) return NULL;
    u32 i; u64 o = 0;
    for (i = 0; i < s_ntheap; i++)
        if (s_theap[i].heap && mem_take(&s_theap[i].m, ai.SizeInBytes, ai.Alignment, &o)) break;
    if (i == s_ntheap) {
        for (i = 0; i < s_ntheap; i++) if (!s_theap[i].heap) break;
        if (i == TEX_HEAPS) return NULL;
        TexHeap* t = &s_theap[i];
        D3D12_HEAP_DESC hd = {0};
        hd.SizeInBytes = TEX_HEAP_BYTES; hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
        if (FAILED(CALL(s_dev, CreateHeap, &hd, &IID_ID3D12Heap, (void**)&t->heap))) { t->heap = NULL; return NULL; }
        if (i == s_ntheap) s_ntheap++;
        mem_fresh(&t->m, TEX_HEAP_BYTES);
        if (!mem_take(&t->m, ai.SizeInBytes, ai.Alignment, &o)) return NULL;
    }
    ID3D12Resource* r = NULL;
    if (FAILED(CALL(s_dev, CreatePlacedResource, s_theap[i].heap, o, &td, st, NULL,
                    &IID_ID3D12Resource, (void**)&r))) {
        mem_give(&s_theap[i].m, o, ai.SizeInBytes);
        return NULL;
    }
    *heap = i + 1; *off = o; *size = ai.SizeInBytes;
    return r;
}

/* A placed texture's range goes back to its heap, once the texture itself is
 * released. One empty heap is kept for the next textures; a second is let go. */
static void theap_done(u32 heap, u64 off, u64 size)
{
    if (!heap) return;
    TexHeap* t = &s_theap[heap - 1];
    mem_give(&t->m, off, size);
    if (t->m.live) return;
    for (u32 i = 0; i < s_ntheap; i++)
        if (&s_theap[i] != t && s_theap[i].heap && !s_theap[i].m.live) { RELEASE(t->heap); t->m.nfr = 0; break; }
}

/* Bounded fence wait: a device removal leaves the fence unsignaled forever,
 * and an INFINITE wait here would freeze the whole emulation (see
 * rsx_d3d12_backend.c's wait_for_gpu). */
/* RSX_SYNC_STATS=1: every 5 s, the waits for the GPU that actually blocked,
 * by the source line that waited, with their count and time -- the walker's
 * stalls on the real GPU, which the render thread waits behind. */
static int s_sync_stats = -1;
static struct { int line; unsigned long long n; double ms; } s_sync_rec[32];
static void sync_stats_add(int line, double ms)
{
    int i;
    for (i = 0; i < 32 && s_sync_rec[i].line && s_sync_rec[i].line != line; i++) {}
    if (i == 32) return;
    s_sync_rec[i].line = line; s_sync_rec[i].n++; s_sync_rec[i].ms += ms;
    static ULONGLONG last;
    const ULONGLONG now = GetTickCount64();
    if (!last) last = now;
    if (now - last >= 5000) {
        const double secs = (now - last) / 1000.0;
        last = now;
        fprintf(stderr, "[sync-stats] GPU waits that blocked, per second:");
        for (int k = 0; k < 32 && s_sync_rec[k].line; k++) {
            if (s_sync_rec[k].n)
                fprintf(stderr, " line %d %.0f/s %.1f ms/s;", s_sync_rec[k].line,
                        s_sync_rec[k].n / secs, s_sync_rec[k].ms / secs);
            s_sync_rec[k].n = 0; s_sync_rec[k].ms = 0;
        }
        fputc('\n', stderr);
    }
}

extern double g_rsx_frame_gpu_wait_ms;   /* rsx_draw_engine.c: blocking GPU waits since the last present */
static volatile u64 s_fence_exec;        /* the last batch executed (see fence_signal) */
static int tr_on(void); static double tr_now(void); static void tr_wait(u64 v, int line, double t0);
static void eng_gpu_lost(const char* where);   /* below, with DRED */
static void fence_wait_at(u64 v, int line)
{
    if (!v || CALL0(s_fence, GetCompletedValue) >= v) return;
    const double tr0 = tr_on() ? tr_now() : 0.0;
    if (s_sync_stats < 0) s_sync_stats = getenv("RSX_SYNC_STATS") ? 1 : 0;
    static int hl = -1;
    if (hl < 0) hl = getenv("RSX_HITCH_LOG") ? 1 : 0;
    LARGE_INTEGER qf, q0, q1;
    if (s_sync_stats || hl) { QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0); }
    const int enc = s_enc_tid && GetCurrentThreadId() == s_enc_tid;
    const HANDLE ev = enc ? s_enc_event : s_fence_event;
    CALL(s_fence, SetEventOnCompletion, v, ev);
    for (int tries = 0; tries < 5; tries++) {
        if (WaitForSingleObject(ev, 2000) != WAIT_TIMEOUT) {
            if (tr0 != 0.0 && !enc) tr_wait(v, line, tr0);
            if (s_sync_stats || hl) {
                QueryPerformanceCounter(&q1);
                const double ms = (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
                if (s_sync_stats) sync_stats_add(line, ms);
                if (!enc) g_rsx_frame_gpu_wait_ms += ms;
            }
            return;
        }
        HRESULT rr = CALL0(s_dev, GetDeviceRemovedReason);
        /* Not submitted yet: the encoder is at it (a first frame's pipeline
         * states can be many seconds of driver compiles). */
        if (!enc && s_enc_on && s_ready && rr == S_OK && v > s_fence_exec) { tries--; continue; }
        fprintf(stderr, "[rsx engine/d3d12] fence %llu stuck %ds (completed %llu, removed=0x%08lX)\n",
                (unsigned long long)v, 2 * (tries + 1),
                (unsigned long long)CALL0(s_fence, GetCompletedValue), (long)rr);
        if (rr != S_OK) { eng_gpu_lost("a fence wait"); s_ready = 0; return; }
    }
}
#define fence_wait(v) fence_wait_at((v), __LINE__)
static int fence_done(u64 v) { return !v || CALL0(s_fence, GetCompletedValue) >= v; }
/* A batch's fence value is fixed when it is opened, so that what is released
 * while it is recorded can wait for it: ENG_FENCE_STEP after the last one's.
 * The values between are the other signals' -- a flush inside a batch, a wait
 * for an idle GPU -- made by whoever has the queue (s_fence_exec: the last
 * batch executed). */
#define ENG_FENCE_STEP ((u64)1 << 20)
static u32 s_fence_sub;
static u64 fence_signal(void)
{
    const u64 v = s_fence_exec + ++s_fence_sub;
    CALL(s_queue, Signal, s_fence, v);
    return v;
}

/* RSX_SUBMIT_TRACE=<ms>: every frame that took longer is printed, submit by
 * submit, in milliseconds from the frame's start: when its records began, when
 * its list was begun, executed, and the GPU ran it, and each wait of the
 * walker's with what it waited for. 0: every frame. Every 5 s the means. */
static double s_tr_ms = -2.0;                 /* -2 not read, -1 off */
typedef struct { u32 seq, frame, recs, queries, draws; int wait; double rec, enc, exec, done, gpu0, gpu1; } EngTrSub;
typedef struct { u32 frame; int line; u64 fence; double t0, t1; } EngTrWait;
static EngTrSub s_trs[256]; static EngTrWait s_trw[256]; static u32 s_trw_n;
static double s_trf[16]; static u32 s_tr_frame;
static double s_tr_first;                     /* the batch's first record */
static double tr_now(void)
{
    static double k; LARGE_INTEGER q;
    if (k == 0.0) { QueryPerformanceFrequency(&q); k = 1000.0 / (double)q.QuadPart; }
    QueryPerformanceCounter(&q);
    return (double)q.QuadPart * k;
}
static int tr_on(void)
{
    if (s_tr_ms == -2.0) { const char* e = getenv("RSX_SUBMIT_TRACE"); s_tr_ms = e && *e ? atof(e) : -1.0; }
    return s_tr_ms >= 0.0;
}
static void tr_wait(u64 v, int line, double t0)
{
    EngTrWait* w = &s_trw[s_trw_n++ % 256];
    w->frame = s_tr_frame; w->line = line; w->fence = v; w->t0 = t0; w->t1 = tr_now();
}
/* The frame three presents ago, whose GPU times are all in by now. */
static void tr_present(void)
{
    static double last; static u32 nf; static double sum_ms, sum_gpu, sum_wait, sum_idle, sum_queue, sum_wake; static u32 sum_sub, sum_draws;
    const double now = tr_now();
    s_trf[s_tr_frame++ % 16] = now;
    if (s_tr_frame < 8) { last = now; return; }
    const u32 f = s_tr_frame - 4;             /* presents counted here: the frame that ended at s_trf[f] */
    const double a = s_trf[(f - 1) % 16], b = s_trf[f % 16], took = b - a;
    const int show = took > s_tr_ms;
    EngTrSub* sub[64]; u32 n = 0;
    for (u32 i = 0; i < 256; i++) if (s_trs[i].seq && s_trs[i].frame == f && n < 64) sub[n++] = &s_trs[i];
    for (u32 i = 1; i < n; i++) for (u32 j = i; j > 0 && sub[j]->seq < sub[j - 1]->seq; j--) { EngTrSub* t = sub[j]; sub[j] = sub[j - 1]; sub[j - 1] = t; }
    double gpu = 0, idle = 0, prev = 0, wait = 0; u32 draws = 0;
    for (u32 i = 0; i < n; i++) {
        if (sub[i]->gpu1 > sub[i]->gpu0) { gpu += sub[i]->gpu1 - sub[i]->gpu0; if (i && prev && sub[i]->gpu0 > prev) idle += sub[i]->gpu0 - prev; prev = sub[i]->gpu1; }
        draws += sub[i]->draws;
    }
    if (show) fprintf(stderr, "[trace] frame %u: %.1f ms, %u submits, %u draws, GPU %.1f ms (between its lists idle %.1f)\n", f, took, n, draws, gpu, idle);
    for (u32 i = 0; show && i < n; i++)
        fprintf(stderr, "[trace]   #%u %4u recs %4u draws %3u q%s: records %6.2f, list %6.2f, exec %6.2f (done %6.2f), GPU %6.2f..%6.2f (%.2f)\n",
                sub[i]->seq, sub[i]->recs, sub[i]->draws, sub[i]->queries, sub[i]->wait ? " W" : "  ", sub[i]->rec - a, sub[i]->enc - a, sub[i]->exec - a,
                sub[i]->done - a, sub[i]->gpu0 - a, sub[i]->gpu1 - a, sub[i]->gpu1 - sub[i]->gpu0);
    for (u32 i = 0; i < 256; i++) {
        const EngTrWait* w = &s_trw[i];
        if (w->frame != f || w->t1 <= w->t0) continue;
        wait += w->t1 - w->t0;
        for (u32 k = 0; k < n; k++) if (sub[k]->wait && sub[k]->exec <= w->t0 + 0.01 && w->t0 - sub[k]->exec < 1.0) {
            if (sub[k]->gpu0 > w->t0) sum_queue += sub[k]->gpu0 - w->t0;
            if (w->t1 > sub[k]->gpu1) sum_wake += w->t1 - sub[k]->gpu1;
        }
        if (show) fprintf(stderr, "[trace]   wait %6.2f..%6.2f (%.2f) at line %d for fence %llu\n", w->t0 - a, w->t1 - a, w->t1 - w->t0, w->line, (unsigned long long)(w->fence >> 20));
    }
    nf++; sum_ms += took; sum_gpu += gpu; sum_wait += wait; sum_idle += idle; sum_sub += n; sum_draws += draws;
    if (now - last >= 5000.0) {
        fprintf(stderr, "[trace] mean of %u frames: %.2f ms, %.1f submits, %.0f draws, GPU %.2f ms, idle between a frame's lists %.2f, walker waits %.2f (the query list not yet started %.2f, woken after its end %.2f)\n",
                nf, sum_ms / nf, (double)sum_sub / nf, (double)sum_draws / nf, sum_gpu / nf, sum_idle / nf, sum_wait / nf, sum_queue / nf, sum_wake / nf);
        last = now; nf = 0; sum_ms = sum_gpu = sum_wait = sum_idle = sum_queue = sum_wake = 0; sum_sub = sum_draws = 0;
    }
}

/* ---- object table ---------------------------------------------------------- */

/* The table's free slots: the encoder makes an object too (eng_fallback_depth). */
static SRWLOCK s_obj_lock = SRWLOCK_INIT;
static u32 eng_obj_add(ID3D12Resource* res, EngObjKind kind, DXGI_FORMAT fmt, u32 w, u32 h,
                       u32 mips, u32 faces, D3D12_RESOURCE_STATES st)
{
    if (!res && kind != OBJ_VIEW) return 0;
    u32 slot;
    AcquireSRWLockExclusive(&s_obj_lock);
    if (s_obj_free_count) slot = s_obj_free[--s_obj_free_count];
    else {
        if (s_obj_count >= ENG_MAX_OBJECTS) {
            ReleaseSRWLockExclusive(&s_obj_lock);
            static unsigned long n = 0;
            if (n++ % 10000 == 0)
                fprintf(stderr, "[rsx engine/d3d12] object table full (%u): texture creation FAILS (#%lu)\n", s_obj_count, n);
            if (res) res->lpVtbl->Release(res);
            return 0;
        }
        slot = s_obj_count++;
    }
    ReleaseSRWLockExclusive(&s_obj_lock);
    EngObj* o = &s_obj[slot];
    memset(o, 0, sizeof *o);
    o->res = res; o->kind = kind; o->fmt = fmt; o->w = w; o->h = h;
    o->gw = w; o->gh = h;       /* a scaled object sets its guest size after */
    o->mips = mips ? mips : 1; o->faces = faces ? faces : 1; o->state = st;
    return slot + 1;
}

/* Retired objects are released only once no submitted list can still name
 * them: every submit the GPU may be running must have completed. Records
 * resolve handles at encode time, so nothing is recycled while records wait. */
static u32 s_retired[ENG_MAX_OBJECTS]; static u32 s_retired_count;
static u64 s_retired_fence[ENG_MAX_OBJECTS];

/* The submit an object or buffer released now may still be drawn by: the
 * last one made, or -- with records waiting that may name it -- the next. */
static u64 eng_retire_fence(void) { return s_fence_value + (s_rec_count ? ENG_FENCE_STEP : 0); }

static void eng_collect_retired(void)
{
    u32 k = 0;
    if (s_rec_count || !s_retired_count) return;
    const u64 done = CALL0(s_fence, GetCompletedValue);
    for (u32 i = 0; i < s_retired_count; i++) {
        const u32 h = s_retired[i];
        if (s_retired_fence[i] > done) { s_retired[k] = h; s_retired_fence[k] = s_retired_fence[i]; k++; continue; }
        EngObj* o = &s_obj[h - 1];
        if (o->kind == OBJ_SNAPSHOT && o->has_rtv && s_snap_pool_n < ENG_SNAP_POOL) {
            s_snap_pool[s_snap_pool_n].res = o->res; s_snap_pool[s_snap_pool_n].fmt = o->fmt;
            s_snap_pool[s_snap_pool_n].w = o->w; s_snap_pool[s_snap_pool_n].h = o->h;
            s_snap_pool[s_snap_pool_n].fence = s_retired_fence[i];
            s_snap_pool[s_snap_pool_n].state = o->state;
            s_snap_pool_n++;
            o->res = NULL;
        }
        RELEASE(o->res);
        RELEASE(o->ms);
        RELEASE(o->out);
        theap_done(o->heap, o->heap_off, o->heap_size);
        memset(o, 0, sizeof *o);
        AcquireSRWLockExclusive(&s_obj_lock);
        s_obj_free[s_obj_free_count++] = h - 1;
        ReleaseSRWLockExclusive(&s_obj_lock);
    }
    s_retired_count = k;
}

static void eng_enc_drain(void);
static struct { u32 surface, snap; } s_snapshots[32];
static u32 s_snapshot_count;

static void eng_obj_release(void* user, u32 handle)
{
    (void)user;
    EngObj* o = eng_obj(handle);
    if (!o || o->retired) return;
    /* A target's draws look at `retired` (eng_ms_ok): those recorded so far
     * are encoded first. Rare; textures and snapshots are not asked. */
    if (o->kind == OBJ_COLOR || o->kind == OBJ_DEPTH) eng_enc_drain();
    o->retired = 1;
    /* Retire the copy through the normal GPU fence path before the
     * surface handle can be assigned to a different resource. */
    for (u32 i = 0; i < s_snapshot_count; ++i) {
        if (s_snapshots[i].surface != handle) continue;
        u32 snap = s_snapshots[i].snap;
        s_snapshots[i] = s_snapshots[--s_snapshot_count];
        eng_obj_release(NULL, snap);
        break;
    }
    /* Any view cut from this object stops being valid with it. */
    for (u32 i = 0; i < s_view_count; i++)
        if (s_view[i].surface == handle) {
            eng_obj_release(NULL, s_view[i].view);
            s_view[i] = s_view[--s_view_count];
            i--;
        }
    if (s_retired_count < ENG_MAX_OBJECTS) {
        s_retired[s_retired_count] = handle;
        s_retired_fence[s_retired_count] = eng_retire_fence();
        s_retired_count++;
    }
}

/* Write the object's SRV at its CPU slot. */
static void eng_write_srv(u32 handle, ID3D12Resource* res, DXGI_FORMAT fmt, u32 mips, u32 faces, UINT mapping)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
    sd.Format = fmt;
    sd.Shader4ComponentMapping = mapping;
    if (faces == 6) {
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        sd.TextureCube.MipLevels = mips;
    } else {
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = mips;
    }
    CALL(s_dev, CreateShaderResourceView, res, &sd, obj_srv(handle));
}
/* The same of a display buffer's full-size image, at the handle's slot in
 * the heap of those. */
static void eng_write_srv_out(u32 handle, ID3D12Resource* res, DXGI_FORMAT fmt, UINT mapping)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
    sd.Format = fmt;
    sd.Shader4ComponentMapping = mapping;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    CALL(s_dev, CreateShaderResourceView, res, &sd, obj_srv_out(handle));
}

/* ---- staging ---------------------------------------------------------------
 * What a submit's records read -- constants, vertices without a buffer of
 * their own, texture rows -- is staged in UPLOAD-heap chunks, chained as they
 * fill; a record holds offsets into the chain. Nothing staged is ever read
 * back: the memory is write-combined, and one arena grown by copying it into
 * a larger one took 0.4 to 0.9 s over the 110 MB a level's first frame
 * stages (and left every arena of the pool that size afterwards). */

static void eng_submit(u32 present_surface, int wait);
static EngRecord* eng_rec_new(void);   /* the next record of the batch being recorded */

static void eng_stage_free(EngStage* s)
{
    if (s->res) { CALL(s->res, Unmap, 0, NULL); RELEASE(s->res); }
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
        if (!s->res) { if (empty < 0) empty = i; }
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
    EngStage* s = &s_stage[empty];
    int gpu = s_stage_gpu && cap <= ENG_STAGE_CHUNK;   /* (a level load's large ones are no draw's) */
    s->res = make_write_buffer(cap, &gpu);
    if (!s->res) return -1;
    D3D12_RANGE nr = {0, 0};
    if (FAILED(CALL(s->res, Map, 0, &nr, (void**)&s->mapped))) { RELEASE(s->res); return -1; }
    s->va = CALL0(s->res, GetGPUVirtualAddress);
    s->cap = cap;
    return empty;
}

/* Buffer <-> texture copies (CopyTextureRegion from a placed footprint)
 * want the footprint's offset on D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT
 * (512) and its row pitch on D3D12_TEXTURE_DATA_PITCH_ALIGNMENT (256),
 * unless the device reports UnrestrictedBufferTextureCopyPitchSupported
 * (D3D12_OPTIONS13: the runtimes of Agility SDK 1.602 on, which Windows
 * 11's own is and Windows 10's is not). On a device without it a copy that
 * breaks the rule makes its whole command list fail to close.
 *
 * RSX_D3D12_STRICT_COPY=1 holds a device that relaxes the rule to it all the
 * same: a list with such a copy is failed as that runtime fails it, so that
 * a machine with the relaxation can show what one without it does.
 * RSX_D3D12_STAGE_ALIGN=<n> sets the stage's alignment (512; 256 was the
 * old one, which broke the rule). */
static u32 s_stage_align = ENG_ALIGN;
static int s_copy_relaxed = 1, s_copy_strict_test, s_list_bad_copy;
static u32 s_bad_copies;

static void eng_check_copy(u64 offset, u32 row_pitch, const char* what)
{
    if (s_copy_relaxed && !s_copy_strict_test) return;
    if (!(offset & 511u) && !(row_pitch & 255u)) return;
    s_list_bad_copy = 1;
    if (s_bad_copies++ < 8)
        fprintf(stderr, "[rsx engine/d3d12] %s copy at offset %llu, row pitch %u: off the alignment this device requires\n",
                what, (unsigned long long)offset, row_pitch);
}

static int eng_stage_reserve(u32 bytes, u32* out_off)
{
    if (bytes > ENG_STAGE_MAX) return 0;
    for (int tries = 0; tries < 2; tries++) {
        EngStage* s = s_wb->chain_n ? &s_stage[s_wb->chain[s_wb->chain_n - 1]] : NULL;
        const u32 start = s ? (s->used + s_stage_align - 1u) & ~(s_stage_align - 1u) : 0;
        if (s && (u64)start + bytes <= s->cap) {
            *out_off = s->base + start;
            s->used = start + bytes;
            return 1;
        }
        /* The chain's next chunk. */
        const u32 base = s ? s->base + s->cap : 0;
        int i = -1;
        if ((u64)base + bytes <= ENG_STAGE_MAX && s_wb->chain_n < ENG_STAGE_POOL) i = eng_stage_pick(bytes);
        if (i < 0) {
            /* More than a submit stages, or every chunk in flight: submit
             * and wait rather than drop the rest of the frame. */
            if (!s_rec_count) return 0;
            eng_submit(0, 1);
            continue;
        }
        s = &s_stage[i];
        s->base = base; s->used = bytes; s->in_use = 2;
        s_wb->chain[s_wb->chain_n] = i;
        WriteRelease(&s_wb->chain_n, s_wb->chain_n + 1);   /* (the encoder may be looking) */
        *out_off = base;
        return 1;
    }
    return 0;
}

/* Where to write a reservation just made: it is in the chain's last chunk. */
static u8* eng_stage_ptr(u32 off)
{
    const EngStage* s = &s_stage[s_wb->chain[s_wb->chain_n - 1]];
    return s->mapped + (off - s->base);
}

static int eng_stage_copy(const void* src, u32 bytes, u32* out_off)
{
    if (!bytes) { *out_off = 0; return 1; }
    if (!eng_stage_reserve(bytes, out_off)) return 0;
    memcpy(eng_stage_ptr(*out_off), src, bytes);
    return 1;
}

/* The chunk a record's offset is in (a record of the batch being encoded). */
static const EngStage* eng_stage_at(u32 off)
{
    for (u32 k = (u32)ReadAcquire(&s_eb->chain_n); k-- > 0;) {
        const EngStage* s = &s_stage[s_eb->chain[k]];
        if (off >= s->base) return s;
    }
    return NULL;
}

/* The chain is the submit's: its chunks are free again when that is done.
 * (The chain itself is emptied when the batch is opened again.) */
static void eng_stage_submitted(u64 fence)
{
    for (u32 k = 0; k < (u32)s_wb->chain_n; k++) {
        EngStage* s = &s_stage[s_wb->chain[k]];
        s->fence = fence; s->seq = s_submit_seq; s->in_use = fence ? 1 : 0;
    }
    /* A load leaves more chunks than a frame of play stages, and larger
     * ones: what no submit has used for a while is let go, one a submit. */
    u32 have = 0; int old = -1;
    for (int i = 0; i < ENG_STAGE_POOL; i++) {
        const EngStage* s = &s_stage[i];
        if (!s->res) continue;
        have++;
        if (!s->in_use && s_submit_seq - s->seq > ENG_STAGE_IDLE && (old < 0 || s->cap > s_stage[old].cap)) old = i;
    }
    if (old >= 0 && (have > ENG_STAGE_KEEP || s_stage[old].cap > ENG_STAGE_CHUNK)) eng_stage_free(&s_stage[old]);
}

/* ---- buffers the engine keeps across frames (vertex cache) ------------------ */

/* Retired vertex buffers are kept and reused, by size class (powers of two
 * from 64 KiB). Creating a committed resource is a kernel allocation
 * (NtGdiDdDDICreateAllocation) and releasing one a kernel free, each a
 * millisecond or more on the thread that walks the FIFO; Drakengard 3's
 * vertex cache turns over a few hundred of these a minute, and the slow
 * frames at 60 fps caught the walker inside those calls. The pool is bounded;
 * past it, buffers are released as before. */
#define ENG_BUF_POOL        256
#define ENG_BUF_POOL_BYTES  ((u64)512 << 20)
static struct { ID3D12Resource* res; u32 cap; } s_buf_pool[ENG_BUF_POOL];
static u32 s_buf_pool_n; static u64 s_buf_pool_bytes;
static u32 s_buf_cap[ENG_MAX_BUFS];
static u32 buf_class(u32 bytes) { u32 c = 65536u; while (c < bytes) c <<= 1; return c; }
int g_eng_buf_pool = 1;   /* RSX_BUF_POOL=0 turns the pool off; a host may switch it in a run */

/* Better than a buffer each, pooled or not: a buffer is a range of a 32 MB
 * UPLOAD-heap page that stays mapped, so making one is the copy and no call
 * into the driver at all. (A level's first frame stores some hundreds: 150
 * to 370 ms of committed buffers, measured in a replay of one.) Only an
 * entry over half a page still gets a buffer of its own, and the pool above.
 * RSX_VB_PAGES=0: a buffer each, as before. */
#define VB_PAGE_BYTES ((u32)32 << 20)
#define VB_PAGES      64
typedef struct { ID3D12Resource* res; u8* mapped; D3D12_GPU_VIRTUAL_ADDRESS va; MemList m; } VbPage;
static VbPage s_vpage[VB_PAGES];
static u32 s_buf_page[ENG_MAX_BUFS];   /* the page + 1 a buffer is a range of, else 0 */
static u32 s_buf_off[ENG_MAX_BUFS];    /* and where in it; s_buf_cap is the range's size */
int g_eng_vb_pages = 1;

static u32 vb_page_take(u32 size, u32* off)
{
    u64 o = 0;
    int empty = -1;
    for (u32 i = 0; i < VB_PAGES; i++) {
        if (!s_vpage[i].res) { if (empty < 0) empty = (int)i; continue; }
        if (mem_take(&s_vpage[i].m, size, 256, &o)) { *off = (u32)o; return i + 1; }
    }
    if (empty < 0) return 0;
    VbPage* pg = &s_vpage[empty];
    pg->mapped = NULL;
    if (s_vb_where == VB_COPY) pg->res = make_buffer(D3D12_HEAP_TYPE_DEFAULT, VB_PAGE_BYTES, D3D12_RESOURCE_STATE_COMMON);
    if (!pg->res) {
        int gpu = s_vb_where == VB_GPU;
        pg->res = make_write_buffer(VB_PAGE_BYTES, &gpu);
        if (!pg->res) return 0;
        D3D12_RANGE nr = {0, 0};
        if (FAILED(CALL(pg->res, Map, 0, &nr, (void**)&pg->mapped))) { RELEASE(pg->res); return 0; }
    }
    pg->va = CALL0(pg->res, GetGPUVirtualAddress);
    mem_fresh(&pg->m, VB_PAGE_BYTES);
    if (!mem_take(&pg->m, size, 256, &o)) return 0;
    *off = (u32)o;
    return (u32)empty + 1;
}

/* One empty page is kept for the next buffers; a second is let go. */
static void vb_page_done(u32 page, u32 off, u32 size)
{
    VbPage* pg = &s_vpage[page - 1];
    mem_give(&pg->m, off, size);
    if (pg->m.live) return;
    for (u32 i = 0; i < VB_PAGES; i++)
        if (&s_vpage[i] != pg && s_vpage[i].res && !s_vpage[i].m.live) {
            if (pg->mapped) CALL(pg->res, Unmap, 0, NULL);
            RELEASE(pg->res);
            pg->mapped = NULL; pg->m.nfr = 0;
            break;
        }
}

/* Data for a page the CPU does not write: staged, and copied there before
 * the batch's draws. A new range is named by no draw yet submitted, so one
 * copy before the list is in time for all of the batch's. */
static int eng_page_copy(u32 page, u32 off, const void* data, u32 bytes)
{
    u32 from;
    if (s_wb->copy_n >= ENG_MAX_COPIES || !eng_stage_copy(data, bytes, &from)) return 0;
    /* (the stage may have submitted: the batch is asked after it) */
    const LONG n = s_wb->copy_n;
    if (n >= ENG_MAX_COPIES) return 0;
    s_wb->copy[n].page = page; s_wb->copy[n].off = off; s_wb->copy[n].from = from; s_wb->copy[n].bytes = bytes;
    WriteRelease(&s_wb->copy_n, n + 1);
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
    /* D3D12 cannot read the engine's memory in place; it is copied into
     * upload-heap memory and, ownership being ours, freed here. */
    const u32 size = (bytes + 4095u) & ~4095u;
    u32 off = 0;
    u32 page = g_eng_vb_pages && size <= VB_PAGE_BYTES / 2 ? vb_page_take(size, &off) : 0;
    if (page) {
        if (s_vpage[page - 1].mapped) memcpy(s_vpage[page - 1].mapped + off, data, bytes);
        else if (!eng_page_copy(page, off, data, bytes)) { vb_page_done(page, off, size); page = 0; off = 0; }
    }
    if (page) {
        _aligned_free(data);
        s_stat_buf++;
        if (s_buf_free_count) s_buf_free_count--; else s_buf_count++;
        s_buf[slot] = s_vpage[page - 1].res; s_buf_bytes[slot] = bytes; s_buf_retired[slot] = 0;
        s_buf_page[slot] = page; s_buf_off[slot] = off; s_buf_cap[slot] = size;
        return slot + 1;
    }
    const u32 cap = buf_class(bytes);
    ID3D12Resource* b = NULL;
    for (u32 i = 0; i < s_buf_pool_n; i++) {
        if (s_buf_pool[i].cap != cap) continue;
        b = s_buf_pool[i].res;
        s_buf_pool_bytes -= cap;
        s_buf_pool[i] = s_buf_pool[--s_buf_pool_n];
        break;
    }
    if (!b) b = make_buffer(D3D12_HEAP_TYPE_UPLOAD, cap, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!b) return 0;
    s_buf_cap[slot] = cap;
    void* m = NULL; D3D12_RANGE nr = {0, 0};
    if (FAILED(CALL(b, Map, 0, &nr, &m))) { RELEASE(b); return 0; }
    memcpy(m, data, bytes);
    CALL(b, Unmap, 0, NULL);
    _aligned_free(data);
    s_stat_buf++;
    if (s_buf_free_count) s_buf_free_count--; else s_buf_count++;
    s_buf[slot] = b; s_buf_bytes[slot] = bytes; s_buf_retired[slot] = 0;
    s_buf_page[slot] = 0; s_buf_off[slot] = 0;
    return slot + 1;
}

static u64 s_buf_retired_fence[ENG_MAX_BUFS];
static u32 s_buf_ret[ENG_MAX_BUFS], s_buf_ret_n;   /* the retired ones */
static void eng_collect_retired_buffers(void)
{
    if (s_rec_count || !s_buf_ret_n) return;
    const u64 done = CALL0(s_fence, GetCompletedValue);
    u32 keep = 0;
    for (u32 k = 0; k < s_buf_ret_n; k++) {
        const u32 i = s_buf_ret[k];
        if (s_buf_retired_fence[i] > done) { s_buf_ret[keep++] = i; continue; }
        s_buf_retired[i] = 0;
        if (s_buf_page[i]) {
            vb_page_done(s_buf_page[i], s_buf_off[i], s_buf_cap[i]);
            s_buf[i] = NULL; s_buf_page[i] = 0;
        } else if (g_eng_buf_pool && s_buf_pool_n < ENG_BUF_POOL && s_buf_pool_bytes + s_buf_cap[i] <= ENG_BUF_POOL_BYTES) {
            s_buf_pool[s_buf_pool_n].res = s_buf[i]; s_buf_pool[s_buf_pool_n].cap = s_buf_cap[i];
            s_buf_pool_n++; s_buf_pool_bytes += s_buf_cap[i];
            s_buf[i] = NULL;
        } else {
            RELEASE(s_buf[i]);
        }
        s_buf_free[s_buf_free_count++] = i;
    }
    s_buf_ret_n = keep;
}
static void eng_buffer_release(void* user, u32 h)
{
    (void)user;
    if (!h || h > s_buf_count || !s_buf[h - 1] || s_buf_retired[h - 1]) return;
    s_buf_retired[h - 1] = 1;
    s_buf_retired_fence[h - 1] = eng_retire_fence();
    s_buf_ret[s_buf_ret_n++] = h - 1;   /* (once each: at most the table) */
}

/* ---- window ---------------------------------------------------------------- */

/* The display the window is on: borderless and full screen cover that one,
 * and a window is centred on it. With several displays the primary is only
 * where a window starts by default -- moved to another (Win+Shift+arrow), or
 * started from a launcher that sat on another, the window's mode is laid out
 * for the one it is on, at that display's size and place on the desktop.
 * Before there is a window, the display is the one RSX_WINDOW_AT=<x>,<y>
 * names by a point of the desktop (a port's launcher: where its own window
 * was), else the primary. */
static HMONITOR s_monitor;      /* the display the mode was laid out for */
static RECT s_mon_rect;         /* its rectangle on the desktop */
static volatile LONG s_moved;   /* the window moved or the displays changed: look again (the pump) */

static HMONITOR eng_monitor(RECT* rc)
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
        *rc = mi.rcMonitor;
    } else {
        rc->left = rc->top = 0;
        rc->right = GetSystemMetrics(SM_CXSCREEN);
        rc->bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    return m;
}

/* Where a window of this outer size sits centred on the display. */
static void eng_centred(int w, int h, int* x, int* y)
{
    *x = s_mon_rect.left + ((s_mon_rect.right - s_mon_rect.left) - w) / 2;
    *y = s_mon_rect.top + ((s_mon_rect.bottom - s_mon_rect.top) - h) / 2;
    if (*x < s_mon_rect.left) *x = s_mon_rect.left;
    if (*y < s_mon_rect.top) *y = s_mon_rect.top;
}

static LRESULT CALLBACK eng_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    /* The mouse, for a port played with it (rsx_host_mouse.h); and Escape,
     * which closes the window unless such a port wants the key. */
    { intptr_t r = 0;
      if (rsx_host_mouse_message(hwnd, msg, (uintptr_t)wp, (intptr_t)lp, &r)) return (LRESULT)r; }
    switch (msg) {
    case WM_CLOSE:   s_window_closed = 1; DestroyWindow(hwnd); return 0;
    case WM_ACTIVATEAPP:
        if (wp && s_display == DISP_FULLSCREEN) s_fs_restore = 1;
        break;
    case WM_WINDOWPOSCHANGED:
    case WM_DISPLAYCHANGE:
        s_moved = 1;
        break;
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
    /* The executable's icon resource (id 101 in the port's app.rc), when it
     * has one; the default application icon otherwise. */
    wc.hIcon = LoadIconA(GetModuleHandle(NULL), MAKEINTRESOURCEA(101));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = "ps3recomp_d3d12_engine";
    RegisterClassExA(&wc);
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    if (s_display != DISP_WINDOWED) {
        /* A popup over the display: for borderless that is the whole of it
         * (no mode switch, so alt-tab and the flip model behave as in a
         * window); for exclusive full screen DXGI takes it from here. */
        return CreateWindowExA(0, "ps3recomp_d3d12_engine", title ? title : "ps3recomp (D3D12)",
                               WS_POPUP | WS_VISIBLE, s_mon_rect.left, s_mon_rect.top, (int)width, (int)height,
                               NULL, NULL, GetModuleHandle(NULL), NULL);
    }
    RECT wr = {0, 0, (LONG)width, (LONG)height};
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
    /* Where the system would put it, unless a launcher said which display. */
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    if (getenv("RSX_WINDOW_AT")) eng_centred(wr.right - wr.left, wr.bottom - wr.top, &x, &y);
    return CreateWindowExA(0, "ps3recomp_d3d12_engine", title ? title : "ps3recomp (D3D12)",
                           WS_OVERLAPPEDWINDOW | WS_VISIBLE, x, y,
                           wr.right - wr.left, wr.bottom - wr.top,
                           NULL, NULL, GetModuleHandle(NULL), NULL);
}

/* ---- helper shaders: present blit, depth resolve, depth pack --------------- */

#include "rsx_present_passes.h"
#include "rsx_temporal_passes.h"
#include "rsx_upscalers.h"
#include "../../third_party/fsr1/fsr1_hlsl.h"   /* kFsr1FfxA, kFsr1FfxFsr1 */

static const char kHelperHLSL[] =
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut vs_main(uint vid : SV_VertexID) {\n"
    "    float2 p = float2((vid << 1) & 2, vid & 2);\n"
    "    VSOut o; o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0); o.uv = float2(p.x, 1.0 - p.y); return o;\n"
    "}\n"
    "Texture2D<float4> src : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "float4 ps_blit(VSOut i) : SV_Target { return src.Sample(smp, i.uv); }\n"
    /* Depth copies are texel for texel from the top-left corner: a copy
     * smaller than its depth target is the region the title's texture covers. */
    "Texture2D<float> dsrc : register(t0);\n"
    "float ps_depth(VSOut i) : SV_Target { return dsrc.Load(int3(i.pos.xy, 0)); }\n"
    /* The depth as the RSX's D24S8 word reads through an A8R8G8B8 texture:
     * A = depth[23:16], R = depth[15:8], G = depth[7:0], B = stencil (0). */
    "float4 ps_pack(VSOut i) : SV_Target {\n"
    "    uint v = uint(saturate(dsrc.Load(int3(i.pos.xy, 0))) * 16777215.0 + 0.5);\n"
    "    return float4(float((v >> 8) & 255u), float(v & 255u), 0.0, float((v >> 16) & 255u)) / 255.0;\n"
    "}\n"
    /* The same from an MSAA depth twin: its first sample. */
    "Texture2DMS<float> dms : register(t0);\n"
    "float ps_depth_ms(VSOut i) : SV_Target { return dms.Load(int2(i.pos.xy), 0); }\n"
    /* ... and as depth: the twin's first sample into the single-sampled
     * depth target, for a pass that is not multisampled. */
    "float ps_zcopy_ms(VSOut i) : SV_Depth { return dms.Load(int2(i.pos.xy), 0); }\n"
    "float4 ps_pack_ms(VSOut i) : SV_Target {\n"
    "    uint v = uint(saturate(dms.Load(int2(i.pos.xy), 0)) * 16777215.0 + 0.5);\n"
    "    return float4(float((v >> 8) & 255u), float(v & 255u), 0.0, float((v >> 16) & 255u)) / 255.0;\n"
    "}\n";

static ID3DBlob* eng_compile(const char* src, u32 len, const char* entry, const char* target, const char* what)
{
    ID3DBlob* b = NULL; ID3DBlob* e = NULL;
    HRESULT hr = D3DCompile(src, len, what, NULL, NULL, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS, 0, &b, &e);
    if (FAILED(hr)) {
        static int n = 0;
        if (n < 32 && ++n)
            fprintf(stderr, "[rsx engine/d3d12] %s compile failed: %.900s\n", what,
                    e ? (const char*)CALL0(e, GetBufferPointer) : "no diagnostic");
        RELEASE(e);
        return NULL;
    }
    RELEASE(e);
    return b;
}

static ID3D12PipelineState* eng_helper_pso(ID3DBlob* vs, ID3DBlob* ps, DXGI_FORMAT rt)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_helper_rootsig;
    pd.VS.pShaderBytecode = CALL0(vs, GetBufferPointer); pd.VS.BytecodeLength = CALL0(vs, GetBufferSize);
    pd.PS.pShaderBytecode = CALL0(ps, GetBufferPointer); pd.PS.BytecodeLength = CALL0(ps, GetBufferSize);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = rt;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&pso);
    if (FAILED(hr)) fprintf(stderr, "[rsx engine/d3d12] helper pipeline failed: 0x%08lX\n", (long)hr);
    return pso;
}
/* As eng_helper_pso, laid over the target with premultiplied alpha (ONE,
 * INV_SRC_ALPHA). */
static ID3D12PipelineState* eng_helper_pso_over(ID3DBlob* vs, ID3DBlob* ps, DXGI_FORMAT rt)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_helper_rootsig;
    pd.VS.pShaderBytecode = CALL0(vs, GetBufferPointer); pd.VS.BytecodeLength = CALL0(vs, GetBufferSize);
    pd.PS.pShaderBytecode = CALL0(ps, GetBufferPointer); pd.PS.BytecodeLength = CALL0(ps, GetBufferSize);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    D3D12_RENDER_TARGET_BLEND_DESC* b = &pd.BlendState.RenderTarget[0];
    b->BlendEnable = TRUE;
    b->SrcBlend = D3D12_BLEND_ONE; b->DestBlend = D3D12_BLEND_INV_SRC_ALPHA; b->BlendOp = D3D12_BLEND_OP_ADD;
    b->SrcBlendAlpha = D3D12_BLEND_ONE; b->DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA; b->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b->LogicOp = D3D12_LOGIC_OP_NOOP;
    b->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = rt;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&pso);
    if (FAILED(hr)) fprintf(stderr, "[rsx engine/d3d12] helper pipeline (over) failed: 0x%08lX\n", (long)hr);
    return pso;
}

/* ---- the pipeline-state list ------------------------------------------------
 *
 * The bytecode cache (eng_shader) saves the HLSL compile, but a pipeline
 * state is the driver's compile of that bytecode for one GPU -- tens of
 * milliseconds the first time a machine meets it -- and while the build runs
 * the draw that wanted it is skipped. The states themselves cannot travel;
 * the list of them can. Every guest pipeline state the engine builds is
 * written once to <PS3RECOMP_DXBC_CACHE>/pipelines.bin as a canonical record
 * (the programs by their DXBC checksum, the description's values, a sample
 * count above one masked to one with a flag), and at start-up workers at the
 * lowest priority build every state the list names, in the order the list
 * met them, so that a draw that first needs one finds it built. A title
 * ships the list its own play-throughs recorded; a player's sessions add
 * what they meet. The approach of UnleashedRecomp's precompiled pipelines
 * (recorded in development, built behind the boot logos, the user's options
 * masked out of the record), DXVK's state cache and RPCS3's pipeline cache.
 *
 * PS3RECOMP_PSO_LIST=0 neither records nor builds ahead; PS3RECOMP_PSO_PREWARM=0
 * records only. Neither runs with RSX_ASYNC_SHADERS=0 (the replays).
 *
 * The builds ahead are the engine's warm-up (rsx_warmup.h): a port's bar
 * reads how far they have got, and its skip stops them where they are. */
#define PSO_REC_WORDS 184
#define PSO_REC_MSAA  1u           /* w[0]: the state is also built multisampled */
#define PSO_TAB_SIZE  32768u       /* power of two */
typedef struct { u32 w[PSO_REC_WORDS]; } EngPsoRec;
typedef struct { u64 hash; EngPsoRec* rec; ID3D12PipelineState* pso; } EngPsoSlot;
static const char kPsoMagic[8] = { 'R', 'S', 'X', 'P', 'S', 'O', 0, 1 };
static EngPsoSlot* s_pso_tab;
static u32 s_pso_n;
static SRWLOCK s_pso_lock = SRWLOCK_INIT;
static FILE* s_pso_file;
static EngPsoRec** s_pso_list;     /* the records as the file had them, in order */
static u32 s_pso_list_n;
static volatile LONG s_pso_next, s_pso_done, s_pso_built, s_pso_had, s_pso_missing, s_pso_quit;
static volatile LONG s_pso_failed;    /* entries whose build failed */
static volatile LONG s_pso_live;      /* builders not yet returned */
static volatile LONG s_pso_skipped;   /* the warm-up was skipped (rsx_warmup_skip) */
static HANDLE s_pso_threads[16];
static u32 s_pso_nthreads;
static LARGE_INTEGER s_pso_t0;

/* A DXBC container's identity: the checksum in its header. */
static int pso_dxbc_id(const void* code, SIZE_T n, u32* out)
{
    const u8* b = (const u8*)code;
    if (!b || n < 20 || memcmp(b, "DXBC", 4)) return 0;
    memcpy(out, b + 4, 16);
    return 1;
}

/* The description's values as words; 0 for a state the list does not hold
 * (another root signature, stages beyond VS/PS, an input element other than
 * the guest layout's). */
static int pso_encode(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, EngPsoRec* r)
{
    memset(r, 0, sizeof *r);
    if (pd->pRootSignature != s_rootsig || pd->DS.BytecodeLength || pd->HS.BytecodeLength ||
        pd->GS.BytecodeLength || pd->StreamOutput.NumEntries || pd->CachedPSO.CachedBlobSizeInBytes ||
        pd->InputLayout.NumElements > 16)
        return 0;
    u32* w = r->w;
    u32 k = 1;
    if (!pso_dxbc_id(pd->VS.pShaderBytecode, pd->VS.BytecodeLength, w + k)) return 0;
    k += 4;
    if (!pso_dxbc_id(pd->PS.pShaderBytecode, pd->PS.BytecodeLength, w + k)) return 0;
    k += 4;
    w[k++] = pd->InputLayout.NumElements;
    for (u32 i = 0; i < 16; i++, k += 3) {
        if (i >= pd->InputLayout.NumElements) continue;
        const D3D12_INPUT_ELEMENT_DESC* e = &pd->InputLayout.pInputElementDescs[i];
        if (strcmp(e->SemanticName, "ATTR") || e->InputSlot ||
            e->InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA || e->InstanceDataStepRate)
            return 0;
        w[k] = e->SemanticIndex; w[k + 1] = (u32)e->Format; w[k + 2] = e->AlignedByteOffset;
    }
    const D3D12_BLEND_DESC* bd = &pd->BlendState;
    w[k++] = (u32)bd->AlphaToCoverageEnable; w[k++] = (u32)bd->IndependentBlendEnable;
    for (int i = 0; i < 8; i++) {
        const D3D12_RENDER_TARGET_BLEND_DESC* t = &bd->RenderTarget[i];
        w[k++] = (u32)t->BlendEnable; w[k++] = (u32)t->LogicOpEnable;
        w[k++] = (u32)t->SrcBlend; w[k++] = (u32)t->DestBlend; w[k++] = (u32)t->BlendOp;
        w[k++] = (u32)t->SrcBlendAlpha; w[k++] = (u32)t->DestBlendAlpha; w[k++] = (u32)t->BlendOpAlpha;
        w[k++] = (u32)t->LogicOp; w[k++] = t->RenderTargetWriteMask;
    }
    w[k++] = pd->SampleMask;
    const D3D12_RASTERIZER_DESC* rd = &pd->RasterizerState;
    w[k++] = (u32)rd->FillMode; w[k++] = (u32)rd->CullMode; w[k++] = (u32)rd->FrontCounterClockwise;
    w[k++] = (u32)rd->DepthBias;
    memcpy(&w[k++], &rd->DepthBiasClamp, 4); memcpy(&w[k++], &rd->SlopeScaledDepthBias, 4);
    w[k++] = (u32)rd->DepthClipEnable; w[k++] = (u32)rd->MultisampleEnable; w[k++] = (u32)rd->AntialiasedLineEnable;
    w[k++] = rd->ForcedSampleCount; w[k++] = (u32)rd->ConservativeRaster;
    const D3D12_DEPTH_STENCIL_DESC* ds = &pd->DepthStencilState;
    w[k++] = (u32)ds->DepthEnable; w[k++] = (u32)ds->DepthWriteMask; w[k++] = (u32)ds->DepthFunc;
    w[k++] = (u32)ds->StencilEnable; w[k++] = ds->StencilReadMask; w[k++] = ds->StencilWriteMask;
    const D3D12_DEPTH_STENCILOP_DESC* f[2] = { &ds->FrontFace, &ds->BackFace };
    for (int i = 0; i < 2; i++) {
        w[k++] = (u32)f[i]->StencilFailOp; w[k++] = (u32)f[i]->StencilDepthFailOp;
        w[k++] = (u32)f[i]->StencilPassOp; w[k++] = (u32)f[i]->StencilFunc;
    }
    w[k++] = (u32)pd->IBStripCutValue; w[k++] = (u32)pd->PrimitiveTopologyType; w[k++] = pd->NumRenderTargets;
    for (int i = 0; i < 8; i++) w[k++] = (u32)pd->RTVFormats[i];
    w[k++] = (u32)pd->DSVFormat; w[k++] = pd->SampleDesc.Count; w[k++] = pd->SampleDesc.Quality;
    w[k++] = pd->NodeMask; w[k++] = (u32)pd->Flags;
    return k <= PSO_REC_WORDS;
}

/* The description back from a record; the programs and the input elements
 * are the caller's. */
static void pso_decode(const EngPsoRec* r, ID3DBlob* vs, ID3DBlob* ps, D3D12_INPUT_ELEMENT_DESC* il,
                       D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd)
{
    const u32* w = r->w;
    u32 k = 9;
    memset(pd, 0, sizeof *pd);
    pd->pRootSignature = s_rootsig;
    pd->VS.pShaderBytecode = CALL0(vs, GetBufferPointer); pd->VS.BytecodeLength = CALL0(vs, GetBufferSize);
    pd->PS.pShaderBytecode = CALL0(ps, GetBufferPointer); pd->PS.BytecodeLength = CALL0(ps, GetBufferSize);
    pd->InputLayout.NumElements = w[k++];
    pd->InputLayout.pInputElementDescs = pd->InputLayout.NumElements ? il : NULL;
    for (u32 i = 0; i < 16; i++, k += 3) {
        memset(&il[i], 0, sizeof il[i]);
        il[i].SemanticName = "ATTR"; il[i].SemanticIndex = w[k]; il[i].Format = (DXGI_FORMAT)w[k + 1];
        il[i].AlignedByteOffset = w[k + 2]; il[i].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
    }
    D3D12_BLEND_DESC* bd = &pd->BlendState;
    bd->AlphaToCoverageEnable = (BOOL)w[k++]; bd->IndependentBlendEnable = (BOOL)w[k++];
    for (int i = 0; i < 8; i++) {
        D3D12_RENDER_TARGET_BLEND_DESC* t = &bd->RenderTarget[i];
        t->BlendEnable = (BOOL)w[k++]; t->LogicOpEnable = (BOOL)w[k++];
        t->SrcBlend = (D3D12_BLEND)w[k++]; t->DestBlend = (D3D12_BLEND)w[k++]; t->BlendOp = (D3D12_BLEND_OP)w[k++];
        t->SrcBlendAlpha = (D3D12_BLEND)w[k++]; t->DestBlendAlpha = (D3D12_BLEND)w[k++];
        t->BlendOpAlpha = (D3D12_BLEND_OP)w[k++]; t->LogicOp = (D3D12_LOGIC_OP)w[k++];
        t->RenderTargetWriteMask = (UINT8)w[k++];
    }
    pd->SampleMask = w[k++];
    D3D12_RASTERIZER_DESC* rd = &pd->RasterizerState;
    rd->FillMode = (D3D12_FILL_MODE)w[k++]; rd->CullMode = (D3D12_CULL_MODE)w[k++];
    rd->FrontCounterClockwise = (BOOL)w[k++]; rd->DepthBias = (INT)w[k++];
    memcpy(&rd->DepthBiasClamp, &w[k++], 4); memcpy(&rd->SlopeScaledDepthBias, &w[k++], 4);
    rd->DepthClipEnable = (BOOL)w[k++]; rd->MultisampleEnable = (BOOL)w[k++]; rd->AntialiasedLineEnable = (BOOL)w[k++];
    rd->ForcedSampleCount = w[k++]; rd->ConservativeRaster = (D3D12_CONSERVATIVE_RASTERIZATION_MODE)w[k++];
    D3D12_DEPTH_STENCIL_DESC* ds = &pd->DepthStencilState;
    ds->DepthEnable = (BOOL)w[k++]; ds->DepthWriteMask = (D3D12_DEPTH_WRITE_MASK)w[k++];
    ds->DepthFunc = (D3D12_COMPARISON_FUNC)w[k++]; ds->StencilEnable = (BOOL)w[k++];
    ds->StencilReadMask = (UINT8)w[k++]; ds->StencilWriteMask = (UINT8)w[k++];
    D3D12_DEPTH_STENCILOP_DESC* f[2] = { &ds->FrontFace, &ds->BackFace };
    for (int i = 0; i < 2; i++) {
        f[i]->StencilFailOp = (D3D12_STENCIL_OP)w[k++]; f[i]->StencilDepthFailOp = (D3D12_STENCIL_OP)w[k++];
        f[i]->StencilPassOp = (D3D12_STENCIL_OP)w[k++]; f[i]->StencilFunc = (D3D12_COMPARISON_FUNC)w[k++];
    }
    pd->IBStripCutValue = (D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)w[k++];
    pd->PrimitiveTopologyType = (D3D12_PRIMITIVE_TOPOLOGY_TYPE)w[k++]; pd->NumRenderTargets = w[k++];
    for (int i = 0; i < 8; i++) pd->RTVFormats[i] = (DXGI_FORMAT)w[k++];
    pd->DSVFormat = (DXGI_FORMAT)w[k++]; pd->SampleDesc.Count = w[k++]; pd->SampleDesc.Quality = w[k++];
    pd->NodeMask = w[k++]; pd->Flags = (D3D12_PIPELINE_STATE_FLAGS)w[k++];
}

/* w[0] is the record's flags, not its identity. */
static u64 pso_hash(const EngPsoRec* r)
{
    return fnv1a64(r->w + 1, (u32)sizeof r->w - 4u, 1469598103934665603ull);
}

/* The slot holding r, or the empty one it would go in (NULL: the table is
 * full). Under s_pso_lock. */
static EngPsoSlot* pso_slot(const EngPsoRec* r, u64 h)
{
    for (u32 i = (u32)(h ^ (h >> 31)) & (PSO_TAB_SIZE - 1u), n = 0; n < PSO_TAB_SIZE; i = (i + 1u) & (PSO_TAB_SIZE - 1u), n++) {
        EngPsoSlot* s = &s_pso_tab[i];
        if (!s->rec) return s_pso_n + 1u < PSO_TAB_SIZE ? s : NULL;
        if (s->hash == h && !memcmp(s->rec->w + 1, r->w + 1, sizeof r->w - 4u)) return s;
    }
    return NULL;
}

/* r into the table (a copy) unless it is there; its slot, or NULL. Under the lock. */
static EngPsoSlot* pso_put(const EngPsoRec* r, int* added)
{
    const u64 h = pso_hash(r);
    EngPsoSlot* s = pso_slot(r, h);
    *added = 0;
    if (!s || s->rec) return s;
    EngPsoRec* c = (EngPsoRec*)malloc(sizeof *c);
    if (!c) return NULL;
    *c = *r;
    s->hash = h; s->rec = c; s->pso = NULL;
    s_pso_n++;
    *added = 1;
    return s;
}

static void pso_append(const EngPsoRec* r)
{
    if (!s_pso_file) return;
    if (fwrite(r->w, sizeof r->w, 1, s_pso_file) == 1) fflush(s_pso_file);
}

/* CreateGraphicsPipelineState for a guest pipeline, through the list: a state
 * built ahead is handed out (a reference of its own), and a new one is built
 * and recorded. */
static HRESULT eng_create_pso(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, ID3D12PipelineState** out)
{
    EngPsoRec r;
    const int listed = s_pso_tab && pso_encode(pd, &r);
    if (listed) {
        AcquireSRWLockShared(&s_pso_lock);
        EngPsoSlot* s = pso_slot(&r, pso_hash(&r));
        ID3D12PipelineState* got = s && s->rec ? s->pso : NULL;
        if (got) CALL0(got, AddRef);
        ReleaseSRWLockShared(&s_pso_lock);
        if (got) { *out = got; return S_OK; }
    }
    const HRESULT hr = CALL(s_dev, CreateGraphicsPipelineState, pd, &IID_ID3D12PipelineState, (void**)out);
    if (!listed || FAILED(hr)) return hr;
    /* The state as built, so that the same description is not built twice,
     * then the canonical record: a multisampled build is listed as its
     * single-sampled form with the flag, the sample count being the player's. */
    AcquireSRWLockExclusive(&s_pso_lock);
    int added;
    EngPsoSlot* s = pso_put(&r, &added);
    if (s && !s->pso) { s->pso = *out; CALL0(*out, AddRef); }
    if (pd->SampleDesc.Count > 1) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC one = *pd;
        one.SampleDesc.Count = 1; one.SampleDesc.Quality = 0; one.RasterizerState.MultisampleEnable = FALSE;
        if (pso_encode(&one, &r)) {
            s = pso_put(&r, &added);
            if (s && (added || !(s->rec->w[0] & PSO_REC_MSAA))) {
                s->rec->w[0] |= PSO_REC_MSAA;
                pso_append(s->rec);
            }
        }
    } else if (added) {
        pso_append(&r);
    }
    ReleaseSRWLockExclusive(&s_pso_lock);
    return hr;
}

/* The programs the list names, by checksum: the bytecode cache's files (read
 * on first use) and the engine's own snapshot-copy shader. */
typedef struct { u32 id[4]; char* path; ID3DBlob* blob; } PsoProg;
static PsoProg* s_pso_prog;
static u32 s_pso_prog_n;
static SRWLOCK s_pso_prog_lock = SRWLOCK_INIT;

static ID3DBlob* pso_program(const u32* id)
{
    ID3DBlob* b = NULL;
    AcquireSRWLockExclusive(&s_pso_prog_lock);
    for (u32 i = 0; i < s_pso_prog_n; i++) {
        PsoProg* p = &s_pso_prog[i];
        if (memcmp(p->id, id, 16)) continue;
        if (!p->blob && p->path) {
            FILE* f = fopen(p->path, "rb");
            if (f) {
                fseek(f, 0, SEEK_END); const long n = ftell(f); fseek(f, 0, SEEK_SET);
                if (n > 0 && SUCCEEDED(D3DCreateBlob((SIZE_T)n, &p->blob)) &&
                    fread(CALL0(p->blob, GetBufferPointer), 1, (size_t)n, f) != (size_t)n)
                    RELEASE(p->blob);
                fclose(f);
            }
            free(p->path); p->path = NULL;
        }
        b = p->blob;
        break;
    }
    ReleaseSRWLockExclusive(&s_pso_prog_lock);
    return b;
}

/* The cache's files by name, each with no checksum yet (pso_programs_read
 * fills them in), and the engine's own program after them. */
static u32 s_pso_files;   /* of s_pso_prog, the first ones: the cache's files */

static void pso_programs_scan(const char* dir)
{
    char pat[1024];
    snprintf(pat, sizeof pat, "%s/*.dxbc", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    u32 cap = 0;
    for (BOOL more = h != INVALID_HANDLE_VALUE; more; more = FindNextFileA(h, &fd)) {
        if (s_pso_prog_n == cap) {
            cap = cap ? cap * 2 : 2048;
            PsoProg* np = (PsoProg*)realloc(s_pso_prog, cap * sizeof *np);
            if (!np) break;
            s_pso_prog = np;
        }
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, fd.cFileName);
        PsoProg* p = &s_pso_prog[s_pso_prog_n++];
        memset(p->id, 0, sizeof p->id); p->path = _strdup(path); p->blob = NULL;
    }
    if (h != INVALID_HANDLE_VALUE) FindClose(h);
    s_pso_files = s_pso_prog_n;
    /* The engine's own program (eng_copy_pso_build's), compiled at start-up. */
    u32 id[4];
    if (!s_snap_copy_ps ||
        !pso_dxbc_id(CALL0(s_snap_copy_ps, GetBufferPointer), CALL0(s_snap_copy_ps, GetBufferSize), id))
        return;
    PsoProg* np = (PsoProg*)realloc(s_pso_prog, (s_pso_prog_n + 1u) * sizeof *np);
    if (!np) return;
    s_pso_prog = np;
    PsoProg* p = &s_pso_prog[s_pso_prog_n++];
    memcpy(p->id, id, 16); p->path = NULL; p->blob = s_snap_copy_ps; CALL0(s_snap_copy_ps, AddRef);
}

/* Build one listed state (and its multisampled form when the player has
 * MSAA on) unless something built it first. */
static void pso_build(const EngPsoRec* rec)
{
    ID3DBlob* vs = pso_program(rec->w + 1);
    ID3DBlob* ps = pso_program(rec->w + 5);
    if (!vs || !ps) { InterlockedIncrement(&s_pso_missing); return; }
    for (int ms = 0; ms < 2; ms++) {
        D3D12_INPUT_ELEMENT_DESC il[16];
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
        pso_decode(rec, vs, ps, il, &pd);
        if (ms) {
            /* The count asked for, not s_ms_n: the engine applies it at its
             * first frame, after these builds have begun. */
            const int m = rsx_aa_mode();
            const u32 n = (m == 2 || m == 4 || m == 8) ? (u32)m : 1u;
            if (!(rec->w[0] & PSO_REC_MSAA) || n <= 1) break;
            pd.SampleDesc.Count = n; pd.SampleDesc.Quality = 0; pd.RasterizerState.MultisampleEnable = TRUE;
        }
        EngPsoRec r;
        if (!pso_encode(&pd, &r)) continue;
        AcquireSRWLockShared(&s_pso_lock);
        EngPsoSlot* s = pso_slot(&r, pso_hash(&r));
        const int have = s && s->rec && s->pso;
        ReleaseSRWLockShared(&s_pso_lock);
        if (have) { InterlockedIncrement(&s_pso_had); continue; }
        ID3D12PipelineState* pso = NULL;
        if (FAILED(CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&pso))) {
            if (!ms) InterlockedIncrement(&s_pso_failed);
            continue;
        }
        AcquireSRWLockExclusive(&s_pso_lock);
        int added;
        s = pso_put(&r, &added);
        if (s && !s->pso) { s->pso = pso; pso = NULL; InterlockedIncrement(&s_pso_built); }
        ReleaseSRWLockExclusive(&s_pso_lock);
        RELEASE(pso);   /* another thread's build won */
    }
}

/* The cache's programs found by the builders, not by the thread that starts
 * the engine: on a first start every file's first open is slow (an
 * antivirus reads it), and the shipped 1,718 read there one after another
 * took 6 to 8 s, during which the game's start waited behind a black
 * window. The first builder lists the files by name (quick); then every
 * builder reads headers, a file at a time, until all are read, and only
 * then builds. A file that is not DXBC keeps a zero checksum, which no
 * record names. */
static char s_pso_dir[1024];
static INIT_ONCE s_pso_scan_once = INIT_ONCE_STATIC_INIT;
static volatile LONG s_pso_read_next, s_pso_read_left;
static HANDLE s_pso_read_done;   /* set once every header is read */
static LARGE_INTEGER s_pso_read_t0;

static BOOL CALLBACK pso_scan(PINIT_ONCE once, PVOID param, PVOID* ctx)
{
    (void)once; (void)param; (void)ctx;
    QueryPerformanceCounter(&s_pso_read_t0);
    pso_programs_scan(s_pso_dir);
    s_pso_read_done = CreateEventW(NULL, TRUE, FALSE, NULL);
    s_pso_read_left = (LONG)s_pso_files;
    if (!s_pso_files && s_pso_read_done) SetEvent(s_pso_read_done);
    return TRUE;
}

static void pso_programs_read(void)
{
    for (;;) {
        const LONG i = InterlockedIncrement(&s_pso_read_next) - 1;
        if (i >= (LONG)s_pso_files) break;
        PsoProg* p = &s_pso_prog[i];
        if (!s_pso_quit) {   /* after a skip the rest are only counted off */
            u8 head[20];
            size_t got = 0;
            FILE* f = fopen(p->path, "rb");
            if (f) { got = fread(head, 1, sizeof head, f); fclose(f); }
            if (got != sizeof head || !pso_dxbc_id(head, sizeof head, p->id)) { free(p->path); p->path = NULL; }
        }
        if (InterlockedDecrement(&s_pso_read_left) == 0) {
            u32 n = 0;
            for (u32 k = 0; k < s_pso_files; k++) n += s_pso_prog[k].path != NULL;
            LARGE_INTEGER t1, f; QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f);
            fprintf(stderr, "[rsx engine/d3d12] pipeline list: %u programs in the cache, read in %.1f s\n", n,
                    (double)(t1.QuadPart - s_pso_read_t0.QuadPart) / (double)f.QuadPart);
            SetEvent(s_pso_read_done);
        }
    }
    if (s_pso_read_done) WaitForSingleObject(s_pso_read_done, INFINITE);
}

static DWORD WINAPI pso_prewarm_worker(LPVOID arg)
{
    (void)arg;
    /* under the game's threads, unless the game waits for the list */
    if (!rsx_warmup_blocking()) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    InitOnceExecuteOnce(&s_pso_scan_once, pso_scan, NULL, NULL);
    pso_programs_read();
    /* RSX_WARMUP_DELAY_US=<n>: a test's -- n us more per entry, a slow warm-up
     * (a warm driver cache makes one take a second) for the port's bar */
    const char* dly = getenv("RSX_WARMUP_DELAY_US");
    const DWORD delay_ms = dly ? (DWORD)(atol(dly) / 1000) : 0;
    for (;;) {
        if (s_pso_quit) break;
        const LONG i = InterlockedIncrement(&s_pso_next) - 1;
        if (i >= (LONG)s_pso_list_n) break;
        if (delay_ms) Sleep(delay_ms);
        pso_build(s_pso_list[i]);
        if (InterlockedIncrement(&s_pso_done) == (LONG)s_pso_list_n) {
            LARGE_INTEGER t1, f; QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f);
            fprintf(stderr, "[rsx engine/d3d12] pipeline list: %ld states built ahead in %.1f s (%ld were built already, "
                            "%ld entries named a program the cache does not have)\n",
                    (long)s_pso_built, (double)(t1.QuadPart - s_pso_t0.QuadPart) / (double)f.QuadPart,
                    (long)s_pso_had, (long)s_pso_missing);
        }
    }
    /* The last builder out after a skip says where the list was left. */
    if (InterlockedDecrement(&s_pso_live) == 0 && s_pso_skipped) {
        LARGE_INTEGER t1, f; QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f);
        fprintf(stderr, "[rsx engine/d3d12] pipeline list: skipped after %ld of %u states (%.1f s); the rest are built "
                        "when first drawn\n",
                (long)s_pso_done, s_pso_list_n, (double)(t1.QuadPart - s_pso_t0.QuadPart) / (double)f.QuadPart);
    }
    return 0;
}

/* The warm-up's answers (rsx_warmup.h). Every entry the builders took is
 * done when its build returns; the ones it gave up on are the failed. It
 * runs until the last entry is done, or after a skip until the builders
 * are out (at the lowest priority a builder may wait a while to see that
 * there is nothing left). */
static int eng_warmup_progress(rsx_warmup_state* out)
{
    const u32 n = s_pso_list_n;
    if (!n) return 0;
    const LONG done = s_pso_done;
    const u32 failed = (u32)(s_pso_missing + s_pso_failed);
    out->total = n;
    out->failed = failed;
    out->built = (u32)done > failed ? (u32)done - failed : 0;
    out->running = s_pso_live > 0 && (u32)done < n;
    return 1;
}

static void eng_warmup_skip(void)
{
    if (s_pso_live <= 0 || s_pso_quit || InterlockedExchange(&s_pso_skipped, 1)) return;
    InterlockedExchange(&s_pso_quit, 1);
    fprintf(stderr, "[rsx engine/d3d12] pipeline list: skip asked at %ld of %u states\n", (long)s_pso_done, s_pso_list_n);
}

/* The list read and its builds started; from eng_init_device, once the root
 * signature and the snapshot-copy shader exist. */
static void eng_pso_list_init(void)
{
    const char* on = getenv("PS3RECOMP_PSO_LIST");
    const char* dir = getenv("PS3RECOMP_DXBC_CACHE");
    const char* async = getenv("RSX_ASYNC_SHADERS");
    if ((on && on[0] == '0') || !dir || !*dir || (async && async[0] == '0')) return;
    s_pso_tab = (EngPsoSlot*)calloc(PSO_TAB_SIZE, sizeof *s_pso_tab);
    if (!s_pso_tab) return;
    _mkdir(dir);
    char path[1024];
    snprintf(path, sizeof path, "%s/pipelines.bin", dir);
    FILE* f = fopen(path, "rb");
    u32 cap = 0, bad = 0;
    if (f) {
        char head[16];
        u32 words = 0;
        if (fread(head, 1, sizeof head, f) == sizeof head && !memcmp(head, kPsoMagic, 8) &&
            (memcpy(&words, head + 8, 4), words == PSO_REC_WORDS)) {
            EngPsoRec r;
            while (fread(r.w, sizeof r.w, 1, f) == 1) {
                /* A second header in the middle: a list written by a build
                 * that wrote one per session. Step over it and go on. */
                if (!memcmp(r.w, kPsoMagic, 8)) {
                    if (fseek(f, -(long)(sizeof r.w - 16u), SEEK_CUR) != 0) break;
                    continue;
                }
                int added;
                EngPsoSlot* s = pso_put(&r, &added);
                if (!s) break;
                if (!added) { s->rec->w[0] |= r.w[0]; continue; }   /* a later line adds a flag */
                if (s_pso_list_n == cap) {
                    cap = cap ? cap * 2 : 4096;
                    EngPsoRec** nl = (EngPsoRec**)realloc(s_pso_list, cap * sizeof *nl);
                    if (!nl) break;
                    s_pso_list = nl;
                }
                s_pso_list[s_pso_list_n++] = s->rec;
            }
        } else {
            bad = 1;   /* another layout: kept aside, a new list started */
        }
        fclose(f);
    }
    if (bad) {
        char old[1100];
        snprintf(old, sizeof old, "%s.old", path);
        remove(old); rename(path, old);
    }
    s_pso_file = fopen(path, "ab");
    /* Opened to append, the position is 0 until the first write: the size
     * says whether the file is new. */
    if (s_pso_file && fseek(s_pso_file, 0, SEEK_END) == 0 && ftell(s_pso_file) == 0) {
        char head[16] = { 0 };
        const u32 words = PSO_REC_WORDS;
        memcpy(head, kPsoMagic, 8); memcpy(head + 8, &words, 4);
        fwrite(head, 1, sizeof head, s_pso_file); fflush(s_pso_file);
    }
    const char* pw = getenv("PS3RECOMP_PSO_PREWARM");
    if (!s_pso_list_n || (pw && pw[0] == '0')) return;
    snprintf(s_pso_dir, sizeof s_pso_dir, "%s", dir);   /* the builders find the programs (pso_scan) */
    SYSTEM_INFO si; GetSystemInfo(&si);
    /* two thirds of the cores beside the game, all but one while it waits
     * (rsx_warmup_set_blocking). The driver keeps what is built in its own
     * shader cache, written by itself: nothing for the engine to save. */
    u32 n = rsx_warmup_blocking() ? si.dwNumberOfProcessors - 1u : si.dwNumberOfProcessors * 2u / 3u;
    if (n < 1) n = 1;
    if (n > 16) n = 16;
    QueryPerformanceCounter(&s_pso_t0);
    for (u32 t = 0; t < n; t++) {
        InterlockedIncrement(&s_pso_live);
        HANDLE th = CreateThread(NULL, 1u << 20, pso_prewarm_worker, NULL, 0, NULL);
        if (!th) { InterlockedDecrement(&s_pso_live); break; }
        SetThreadDescription(th, L"rsx pipeline prewarm");
        s_pso_threads[s_pso_nthreads++] = th;
    }
    if (s_pso_nthreads) rsx_warmup_register(eng_warmup_progress, eng_warmup_skip);
    fprintf(stderr, "[rsx engine/d3d12] pipeline list: %u states to build ahead on %u threads%s\n", s_pso_list_n,
            s_pso_nthreads, rsx_warmup_blocking() ? ", the game waiting for them" : "");
}

/* The builds stopped and the table's references dropped (eng_shutdown). */
static void eng_pso_list_shutdown(void)
{
    rsx_warmup_register(NULL, NULL);
    InterlockedExchange(&s_pso_quit, 1);
    for (u32 t = 0; t < s_pso_nthreads; t++) { WaitForSingleObject(s_pso_threads[t], INFINITE); CloseHandle(s_pso_threads[t]); }
    s_pso_nthreads = 0;
    InitOnceInitialize(&s_pso_scan_once);
    if (s_pso_read_done) { CloseHandle(s_pso_read_done); s_pso_read_done = NULL; }
    s_pso_read_next = s_pso_read_left = 0;
    s_pso_files = 0;
    if (s_pso_file) { fclose(s_pso_file); s_pso_file = NULL; }
    for (u32 i = 0; s_pso_tab && i < PSO_TAB_SIZE; i++) { RELEASE(s_pso_tab[i].pso); free(s_pso_tab[i].rec); }
    free(s_pso_tab); s_pso_tab = NULL; s_pso_n = 0;
    free(s_pso_list); s_pso_list = NULL; s_pso_list_n = 0;
    for (u32 i = 0; i < s_pso_prog_n; i++) { RELEASE(s_pso_prog[i].blob); free(s_pso_prog[i].path); }
    free(s_pso_prog); s_pso_prog = NULL; s_pso_prog_n = 0;
}

static int eng_make_root_signatures(void)
{
    /* The draw root signature, matching the decompilers' register plan:
     *   b0 VS constants (VPConst), b1 PS constants (PSConstants),
     *   t0-t15 / s0-s15 fragment units, t16-t19 / s0-s3 vertex units. */
    D3D12_DESCRIPTOR_RANGE r_ps_srv = {0}, r_ps_smp = {0}, r_vs_srv = {0}, r_vs_smp = {0};
    r_ps_srv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;     r_ps_srv.NumDescriptors = RSX_BE_MAX_TEXTURES;
    r_ps_smp.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; r_ps_smp.NumDescriptors = RSX_BE_MAX_TEXTURES;
    r_vs_srv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;     r_vs_srv.NumDescriptors = RSX_BE_MAX_VERTEX_TEXTURES; r_vs_srv.BaseShaderRegister = 16;
    r_vs_smp.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; r_vs_smp.NumDescriptors = RSX_BE_MAX_VERTEX_TEXTURES;
    D3D12_ROOT_PARAMETER p[7] = {0};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[0].Descriptor.ShaderRegister = 0; p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[1].DescriptorTable.NumDescriptorRanges = 1; p[1].DescriptorTable.pDescriptorRanges = &r_ps_srv; p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[2].DescriptorTable.NumDescriptorRanges = 1; p[2].DescriptorTable.pDescriptorRanges = &r_ps_smp; p[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[3].DescriptorTable.NumDescriptorRanges = 1; p[3].DescriptorTable.pDescriptorRanges = &r_vs_srv; p[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[4].Descriptor.ShaderRegister = 1; p[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    p[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[5].DescriptorTable.NumDescriptorRanges = 1; p[5].DescriptorTable.pDescriptorRanges = &r_vs_smp; p[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    /* b2, vertex: the last frame's vertex constants, for an "again" draw (object motion) */
    p[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[6].Descriptor.ShaderRegister = 2; p[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_ROOT_SIGNATURE_DESC rd = {0};
    rd.NumParameters = 7; rd.pParameters = p;
    rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* sig = NULL; ID3DBlob* err = NULL;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
        fprintf(stderr, "[rsx engine/d3d12] root signature: %s\n", err ? (const char*)CALL0(err, GetBufferPointer) : "?");
        RELEASE(err); return -1;
    }
    HRESULT hr = CALL(s_dev, CreateRootSignature, 0, CALL0(sig, GetBufferPointer), CALL0(sig, GetBufferSize),
                      &IID_ID3D12RootSignature, (void**)&s_rootsig);
    RELEASE(sig);
    if (FAILED(hr)) return -1;

    /* The helper passes: one texture; s0 point/clamp, s1 linear/clamp (the
     * present passes, rsx_present_passes.h); ENG_HELPER_CONSTANTS 32-bit
     * root constants at b0 (eng_helper_constants). */
    D3D12_DESCRIPTOR_RANGE hr_srv = {0};
    hr_srv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; hr_srv.NumDescriptors = ENG_HELPER_SRVS;   /* t1..t3: eng_helper_tex */
    D3D12_ROOT_PARAMETER hp[2] = {0};
    hp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; hp[0].DescriptorTable.NumDescriptorRanges = 1;
    hp[0].DescriptorTable.pDescriptorRanges = &hr_srv; hp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    hp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    hp[1].Constants.ShaderRegister = 0; hp[1].Constants.Num32BitValues = ENG_HELPER_CONSTANTS;
    hp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss = {0};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX; ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC hs[2] = { ss, ss };
    hs[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR; hs[1].ShaderRegister = 1;
    D3D12_ROOT_SIGNATURE_DESC hd = {0};
    hd.NumParameters = 2; hd.pParameters = hp; hd.NumStaticSamplers = 2; hd.pStaticSamplers = hs;
    if (FAILED(D3D12SerializeRootSignature(&hd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) { RELEASE(err); return -1; }
    hr = CALL(s_dev, CreateRootSignature, 0, CALL0(sig, GetBufferPointer), CALL0(sig, GetBufferSize),
              &IID_ID3D12RootSignature, (void**)&s_helper_rootsig);
    RELEASE(sig);
    return FAILED(hr) ? -1 : 0;
}

static ID3D12DescriptorHeap* eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE type, u32 n, int visible)
{
    D3D12_DESCRIPTOR_HEAP_DESC d = {0};
    d.Type = type; d.NumDescriptors = n;
    d.Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ID3D12DescriptorHeap* h = NULL;
    if (FAILED(CALL(s_dev, CreateDescriptorHeap, &d, &IID_ID3D12DescriptorHeap, (void**)&h))) return NULL;
    return h;
}

/* ---- HDR output ------------------------------------------------------------
 * RSX_HDR=1: where Windows has HDR on for the display the window is on, the
 * swap chain is FP16 in scRGB (linear light, the sRGB primaries, 1.0 at 80
 * nits) and the present pass (kPresentHdrHLSL) decodes the frame -- the
 * title's SDR picture -- to linear light and scales it to the paper white:
 * RSX_HDR_WHITE=<nits>, else 203 (BT.2408's reference white, where HDR games
 * put it), or with RSX_HDR_WHITE=windows Windows' own SDR white level for
 * that display (Settings > Display > HDR, SDR content brightness).
 * RSX_HDR_PEAK=<nits> (else the display's peak) caps it; RSX_HDR_HUE (0 to
 * 1, default 0.5) is how much of the HDR plane's own hue bright colours keep
 * (kPresentHdrHLSL). The decode is a 2.2 power -- what an
 * SDR display shows the frame with, so what the title was graded on;
 * Windows composes an SDR window on an HDR desktop with the sRGB curve
 * instead, which lifts its shadows -- or with RSX_HDR_GAMMA=srgb that curve.
 * Without HDR on in Windows, or without RSX_HDR, the swap chain is the 8-bit
 * one it always was. All of it is read again when the settings page changes
 * it; Windows' HDR switch and the display under the window are checked as
 * the game runs (eng_hdr_poll). */
static int s_hdr_want;                          /* RSX_HDR */
static int s_hdr_on;                            /* the swap chain is scRGB */
static int s_hdr_force;                         /* the display's HDR changed: a new swap chain */
static float s_hdr_white_set, s_hdr_peak_set;   /* nits; 0 = the default (white) / the display's (peak);
                                                   white -1 = Windows' SDR white level */
static int s_hdr_srgb;                          /* RSX_HDR_GAMMA=srgb */
static int s_hdr_highlights = 1;                /* RSX_HDR_HIGHLIGHTS=0: no HDR plane */
static float s_hdr_hue = 0.5f;                  /* RSX_HDR_HUE */
static float s_hdr_white = 203.0f, s_hdr_peak = 1000.0f;   /* in use, nits */
typedef rsx_hdr_display EngHdrDisplay;          /* rsx_hdr_display.h */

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
}

/* The display the window is on: is HDR on for it in Windows, its peak, and
 * its SDR white level (rsx_hdr_display.c). */
static EngHdrDisplay eng_hdr_display(void) { return rsx_hdr_display_query(s_hwnd); }

/* The paper white and the peak from the settings, else the defaults and the
 * display's. */
static void eng_hdr_levels(const EngHdrDisplay* d)
{
    s_hdr_white = s_hdr_white_set > 0.0f ? s_hdr_white_set
                : s_hdr_white_set < 0.0f && d->white > 0.0f ? d->white : 203.0f;
    s_hdr_peak = s_hdr_peak_set > 0.0f ? s_hdr_peak_set : d->peak > 0.0f ? d->peak : 1000.0f;
    if (s_hdr_peak < s_hdr_white) s_hdr_peak = s_hdr_white;   /* a paper white above the peak is the peak's */
}

/* ---- device ---------------------------------------------------------------- */

/* The swap chain over s_hwnd at s_win_w x s_win_h for s_display: flip
 * model, three buffers; tearing allowed whenever the system supports it
 * outside exclusive full screen, so v-sync can be switched off while
 * running. At start-up and again when the display settings change. */
static int eng_swapchain_create(IDXGIFactory4* factory)
{
    HRESULT hr;
    /* RSX_HDR: scRGB FP16 on a display Windows has HDR on for. */
    s_hdr_on = 0;
    EngHdrDisplay hd = { 0, 0, 0.0f, 0.0f };
    if (s_hdr_want && s_present_hdr_pso) {   /* (at start-up the pass is built after: eng_init_device asks again) */
        hd = eng_hdr_display();
        eng_hdr_levels(&hd);
        s_hdr_on = hd.hdr;
        if (!s_hdr_on)
            fprintf(stderr, "[rsx engine/d3d12] HDR: %s; the picture stays SDR\n",
                    hd.found ? "Windows has HDR off for this display (Settings > Display > Use HDR)"
                             : "the display under the window was not found");
    }
    DXGI_SWAP_CHAIN_DESC1 sd = {0};
    sd.Width = s_win_w; sd.Height = s_win_h;
    sd.Format = s_hdr_on ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    s_tearing = 0;
    if (s_display != DISP_FULLSCREEN) {
        IDXGIFactory5* f5 = NULL;
        if (SUCCEEDED(CALL(factory, QueryInterface, &IID_IDXGIFactory5, (void**)&f5))) {
            BOOL allow = FALSE;
            if (SUCCEEDED(CALL(f5, CheckFeatureSupport, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof allow)) && allow)
                s_tearing = 1;
            RELEASE(f5);
        }
        if (s_tearing) sd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
    IDXGISwapChain1* sc1 = NULL;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsd = {0};
    fsd.Windowed = TRUE;
    if (s_display == DISP_FULLSCREEN) {
        /* Exclusive: the swap chain owns the output, at the mode its
         * size names. ALLOW_MODE_SWITCH lets that be a different mode
         * from the desktop's (RSX_WINDOW). */
        sd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        fsd.Windowed = FALSE;
        fsd.RefreshRate.Numerator = 0; fsd.RefreshRate.Denominator = 0;
        fsd.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
        fsd.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;
    }
    /* RSX_FRAMEGEN: the library's swap chain where it can be had (a window
     * or a borderless one), else DXGI's as ever. */
    s_fg_on = 0; s_fg_kind = 0;
    hr = E_FAIL;
    if (s_sl_on) {
        /* Streamline's proxy swap chain, in any display mode: its DLSS frames
         * where they run (not with an scRGB picture), Reflex either way */
        void* sl_swap = NULL;
        if (rsx_sl_swapchain(s_queue, factory, s_hwnd, &sd, s_display == DISP_FULLSCREEN ? &fsd : NULL, &sl_swap) && sl_swap) {
            sc1 = (IDXGISwapChain1*)sl_swap;
            hr = S_OK;
            if (rsx_sl_fg_on()) { s_fg_on = 1; s_fg_kind = 2; }
        } else fprintf(stderr, "[rsx engine/d3d12] Streamline made no swap chain: DXGI's, without its frames\n");
    }
    if (FAILED(hr) && s_fg_want && !s_sl_on && s_display != DISP_FULLSCREEN) {
        /* FSR's (asked for, or DLSS's stand-in where Streamline does not run) */
        void* fg_swap = NULL;
        if (rsx_fg_swapchain(s_dev, s_queue, factory, s_hwnd, &sd, &fg_swap) && fg_swap) {
            sc1 = (IDXGISwapChain1*)fg_swap;
            s_fg_on = 1; s_fg_kind = 1;
            hr = S_OK;
        }
    }
    if (FAILED(hr))
        hr = CALL(factory, CreateSwapChainForHwnd, (IUnknown*)s_queue, s_hwnd, &sd, &fsd, NULL, &sc1);
    if (FAILED(hr) && s_display == DISP_FULLSCREEN) {
        /* The output refused the mode: fall back to a borderless window
         * of the same size rather than no window at all. */
        fprintf(stderr, "[rsx engine/d3d12] exclusive full screen refused (0x%08lX); borderless instead\n", (long)hr);
        s_display = DISP_BORDERLESS;
        sd.Flags &= ~(UINT)DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        {
            IDXGIFactory5* f5 = NULL; BOOL allow = FALSE;
            if (SUCCEEDED(CALL(factory, QueryInterface, &IID_IDXGIFactory5, (void**)&f5))) {
                if (SUCCEEDED(CALL(f5, CheckFeatureSupport, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof allow)) && allow)
                    s_tearing = 1;
                RELEASE(f5);
            }
            if (s_tearing) sd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }
        hr = CALL(factory, CreateSwapChainForHwnd, (IUnknown*)s_queue, s_hwnd, &sd, NULL, NULL, &sc1);
    }
    if (FAILED(hr)) { fprintf(stderr, "[rsx engine/d3d12] swap chain failed: 0x%08lX\n", (long)hr); return -1; }
    CALL(factory, MakeWindowAssociation, s_hwnd, DXGI_MWA_NO_ALT_ENTER);
    hr = CALL(sc1, QueryInterface, &IID_IDXGISwapChain3, (void**)&s_swap);
    RELEASE(sc1);
    if (FAILED(hr)) return -1;
    if (s_hdr_on) {
        UINT support = 0;
        const DXGI_COLOR_SPACE_TYPE cs = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        if (FAILED(CALL(s_swap, CheckColorSpaceSupport, cs, &support)) ||
            !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) || FAILED(CALL(s_swap, SetColorSpace1, cs)))
            fprintf(stderr, "[rsx engine/d3d12] HDR: the swap chain refused scRGB; left in FP16's default\n");
        fprintf(stderr, "[rsx engine/d3d12] HDR: scRGB FP16, paper white %.0f nits (%s), peak %.0f nits (%s), %s decode, highlight hue %.2f\n",
                s_hdr_white, s_hdr_white_set > 0.0f ? "RSX_HDR_WHITE"
                           : s_hdr_white_set < 0.0f && hd.white > 0.0f ? "Windows' SDR white level" : "default",
                s_hdr_peak, s_hdr_peak_set > 0.0f ? "RSX_HDR_PEAK" : hd.peak > 0.0f ? "the display's" : "default",
                s_hdr_srgb ? "sRGB" : "2.2", s_hdr_hue);
    }
    if (!s_backbuf_rtv_heap) s_backbuf_rtv_heap = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, 0);
    if (!s_backbuf_rtv_heap) return -1;
    s_rtv_step = CALL(s_dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (u32 i = 0; i < 3; i++) {
        if (FAILED(CALL(s_swap, GetBuffer, i, &IID_ID3D12Resource, (void**)&s_backbuf[i]))) return -1;
        CALL(s_dev, CreateRenderTargetView, s_backbuf[i], NULL, cpu_handle(s_backbuf_rtv_heap, s_rtv_step, i));
    }
    return 0;
}

/* D3D12_DBG=1: the debug layer, and its errors and warnings on stderr at
 * each present (without this they reach an attached debugger only): the
 * first three of each kind, so that one repeated every frame does not bury
 * the rest. */
static ID3D12InfoQueue* s_infoq;
static int eng_debug_fresh(int id)
{
    static struct { int id; unsigned n; } seen[64];
    static unsigned lim;   /* D3D12_DBG_LIMIT=<n>: that many of each kind */
    if (!lim) { const char* e = getenv("D3D12_DBG_LIMIT"); lim = e && atoi(e) > 0 ? (unsigned)atoi(e) : 3u; }
    for (int i = 0; i < 64; i++) {
        if (seen[i].n && seen[i].id != id) continue;
        seen[i].id = id;
        if (seen[i].n >= lim) return 0;
        seen[i].n++;
        return 1;
    }
    return 0;
}
static void eng_debug_drain(void)
{
    if (!s_infoq) return;
    const UINT64 n = CALL0(s_infoq, GetNumStoredMessages);
    for (UINT64 i = 0; i < n; i++) {
        SIZE_T len = 0;
        CALL(s_infoq, GetMessage, i, NULL, &len);
        D3D12_MESSAGE* m = len ? (D3D12_MESSAGE*)malloc(len) : NULL;
        if (m && SUCCEEDED(CALL(s_infoq, GetMessage, i, m, &len)) && m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING &&
            eng_debug_fresh((int)m->ID)) {
            fprintf(stderr, "[d3d12 debug] %s\n", m->pDescription);
        }
        free(m);
    }
    if (n) CALL0(s_infoq, ClearStoredMessages);
}

/* ---- the GPU lost (device removed) -------------------------------------------
 * A hung or reset GPU ends the device for good: every call after fails, and a
 * player's log said only "Present failed: 0x887A0005 (removed 0x887A0007)"
 * (0.8.3, an RX 7800 XT with MSAA x8, in an intro cutscene). DRED (Device
 * Removed Extended Data) is asked for before the device is made: the
 * runtime then keeps the GPU's progress through each command list
 * (auto-breadcrumbs) and the allocations a page fault touched, and the first
 * time the device is found removed the log gets what it means, the last
 * operations each command list reached and the fault's address and
 * objects. RSX_D3D12_DRED=0 leaves it off; =faults keeps the page faults
 * only (no breadcrumbs). */
static int s_dred_on;
static void eng_dred_enable(void)
{
    const char* e = getenv("RSX_D3D12_DRED");
    if (e && e[0] == '0') return;
    const int crumbs = !(e && !_stricmp(e, "faults"));
    ID3D12DeviceRemovedExtendedDataSettings* st = NULL;
    if (FAILED(D3D12GetDebugInterface(&IID_ID3D12DeviceRemovedExtendedDataSettings, (void**)&st)) || !st) return;
    if (crumbs) CALL(st, SetAutoBreadcrumbsEnablement, D3D12_DRED_ENABLEMENT_FORCED_ON);
    CALL(st, SetPageFaultEnablement, D3D12_DRED_ENABLEMENT_FORCED_ON);
    RELEASE(st);
    s_dred_on = 1 + crumbs;
    fprintf(stderr, "[rsx engine/d3d12] DRED on: %s kept for a lost GPU's report (RSX_D3D12_DRED=0 turns it off)\n",
            crumbs ? "the command lists' progress and page faults" : "page faults");
}

static const char* eng_removed_text(HRESULT r)
{
    switch ((unsigned long)r) {
    case 0x887A0006ul: return "the GPU stopped responding (DXGI_ERROR_DEVICE_HUNG: a command ran too long or was malformed)";
    case 0x887A0007ul: return "the GPU was reset (DXGI_ERROR_DEVICE_RESET: Windows reset it after it stopped responding, a driver timeout)";
    case 0x887A0005ul: return "the GPU went away (DXGI_ERROR_DEVICE_REMOVED: a driver update or crash, or the card removed)";
    case 0x887A0020ul: return "the driver failed (DXGI_ERROR_DRIVER_INTERNAL_ERROR)";
    case 0x8007000Eul: return "out of memory (E_OUTOFMEMORY)";
    default: return "the device was removed";
    }
}

static const char* eng_dred_op(D3D12_AUTO_BREADCRUMB_OP op)
{
    switch (op) {
    case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "SetMarker";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BeginEvent";
    case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "EndEvent";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DrawInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DrawIndexedInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "ExecuteIndirect";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "Dispatch";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "CopyResource";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return "ResolveSubresource";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "ClearRenderTargetView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: return "ClearUnorderedAccessView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "ClearDepthStencilView";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: return "ExecuteBundle";
    case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "Present";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: return "ResolveQueryData";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION: return "BeginSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION: return "EndSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCEREGION: return "ResolveSubresourceRegion";
    default: return "other";
    }
}

/* Once: what the removal means, and DRED's record of where the GPU was. */
static void eng_gpu_lost(const char* where)
{
    static volatile LONG said;
    if (!s_dev || InterlockedExchange(&said, 1)) return;
    const HRESULT r = CALL0(s_dev, GetDeviceRemovedReason);
    if (r == S_OK) { said = 0; return; }
    fprintf(stderr, "[rsx engine/d3d12] GPU LOST at %s: %s (0x%08lX). The picture cannot come back in this run: "
                    "restart the game. A lower MSAA or resolution may avoid it; a driver update may too.\n",
            where, eng_removed_text(r), (unsigned long)r);
    if (!s_dred_on) { fprintf(stderr, "[rsx engine/d3d12] (DRED was off: RSX_D3D12_DRED)\n"); fflush(stderr); return; }
    ID3D12DeviceRemovedExtendedData1* dred = NULL;
    if (FAILED(CALL(s_dev, QueryInterface, &IID_ID3D12DeviceRemovedExtendedData1, (void**)&dred)) || !dred) {
        fprintf(stderr, "[dred] not available\n");
        fflush(stderr);
        return;
    }
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 bc = {0};
    if (s_dred_on > 1 && SUCCEEDED(CALL(dred, GetAutoBreadcrumbsOutput1, &bc))) {
        /* The command lists the GPU had not finished: last < count. */
        int shown = 0;
        for (const D3D12_AUTO_BREADCRUMB_NODE1* nd = bc.pHeadAutoBreadcrumbNode; nd && shown < 8; nd = nd->pNext) {
            const UINT last = nd->pLastBreadcrumbValue ? *nd->pLastBreadcrumbValue : 0;
            if (last >= nd->BreadcrumbCount) continue;   /* finished */
            shown++;
            fprintf(stderr, "[dred] unfinished command list %s on %s: %u of %u operations done; around it:",
                    nd->pCommandListDebugNameA ? nd->pCommandListDebugNameA : "(unnamed)",
                    nd->pCommandQueueDebugNameA ? nd->pCommandQueueDebugNameA : "(unnamed queue)",
                    last, nd->BreadcrumbCount);
            if (nd->pCommandHistory) {
                const UINT first = last > 6 ? last - 6 : 0, end = last + 3 < nd->BreadcrumbCount ? last + 3 : nd->BreadcrumbCount - 1;
                for (UINT i = first; i <= end; i++)
                    fprintf(stderr, " %s%s", i == last ? ">" : "", eng_dred_op(nd->pCommandHistory[i]));
            }
            fputc(10, stderr);
        }
        if (!shown) fprintf(stderr, "[dred] every command list it saw was finished\n");
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT1 pf = {0};
    if (SUCCEEDED(CALL(dred, GetPageFaultAllocationOutput1, &pf)) && pf.PageFaultVA) {
        fprintf(stderr, "[dred] page fault at GPU address 0x%016llX\n", (unsigned long long)pf.PageFaultVA);
        const D3D12_DRED_ALLOCATION_NODE1* lists[2] = { pf.pHeadExistingAllocationNode, pf.pHeadRecentFreedAllocationNode };
        static const char* const kind[2] = { "existing", "freed" };
        for (int l = 0; l < 2; l++) {
            int k = 0;
            for (const D3D12_DRED_ALLOCATION_NODE1* a = lists[l]; a && k < 8; a = a->pNext, k++)
                fprintf(stderr, "[dred]   %s allocation: type %u, %s\n", kind[l], (unsigned)a->AllocationType,
                        a->ObjectNameA ? a->ObjectNameA : "(unnamed)");
        }
    }
    RELEASE(dred);
    fflush(stderr);
}

static int eng_init_device(u32 width, u32 height)
{
    HRESULT hr;
    eng_dred_enable();
    if (getenv("D3D12_DBG")) {
        ID3D12Debug* dbg = NULL;
        if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12Debug, (void**)&dbg)) && dbg) {
            CALL0(dbg, EnableDebugLayer);
            fprintf(stderr, "[rsx engine/d3d12] debug layer enabled\n");
            /* D3D12_DBG=2: GPU-based validation as well (slow): what the
             * shaders read and the state each resource is in when they do. */
            if (atoi(getenv("D3D12_DBG")) >= 2) {
                ID3D12Debug1* dbg1 = NULL;
                if (SUCCEEDED(CALL(dbg, QueryInterface, &IID_ID3D12Debug1, (void**)&dbg1)) && dbg1) {
                    CALL(dbg1, SetEnableGPUBasedValidation, TRUE); RELEASE(dbg1);
                    fprintf(stderr, "[rsx engine/d3d12] GPU-based validation enabled\n");
                }
            }
            RELEASE(dbg);
        }
    }
    IDXGIFactory4* factory = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&factory))) return -1;
    /* RSX_D3D12_WARP=1: Microsoft's software adapter, for tests: it holds the
     * renderer to the letter of the API where a vendor's driver forgives. */
    { const char* e = getenv("RSX_D3D12_WARP");
      if (e && e[0] == '1') {
        IDXGIAdapter* warp = NULL;
        if (SUCCEEDED(CALL(factory, EnumWarpAdapter, &IID_IDXGIAdapter, (void**)&warp)) && warp) {
            if (SUCCEEDED(D3D12CreateDevice((IUnknown*)warp, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&s_dev)))
                fprintf(stderr, "[rsx engine/d3d12] adapter: WARP (RSX_D3D12_WARP)\n");
            RELEASE(warp);
        }
      } }
    if (!s_dev) {
        IDXGIFactory6* f6 = NULL;
        if (SUCCEEDED(CALL(factory, QueryInterface, &IID_IDXGIFactory6, (void**)&f6))) {
            DXGI_GPU_PREFERENCE pref = getenv("CELLMARK_IGPU") ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
                                                                : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
            IDXGIAdapter1* ad = NULL;
            for (UINT i = 0; CALL(f6, EnumAdapterByGpuPreference, i, pref, &IID_IDXGIAdapter1, (void**)&ad) != DXGI_ERROR_NOT_FOUND; i++) {
                DXGI_ADAPTER_DESC1 desc; CALL(ad, GetDesc1, &desc);
                if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                    SUCCEEDED(D3D12CreateDevice((IUnknown*)ad, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&s_dev))) {
                    /* (the driver's version: what a report about one vendor's picture needs first) */
                    LARGE_INTEGER drv; drv.QuadPart = 0;
                    if (FAILED(CALL(ad, CheckInterfaceSupport, &IID_IDXGIDevice, &drv))) drv.QuadPart = 0;
                    fprintf(stderr, "[rsx engine/d3d12] adapter: %ls (%llu MB), driver %u.%u.%u.%u\n", desc.Description,
                            (unsigned long long)(desc.DedicatedVideoMemory >> 20),
                            (unsigned)HIWORD(drv.HighPart), (unsigned)LOWORD(drv.HighPart),
                            (unsigned)HIWORD(drv.LowPart), (unsigned)LOWORD(drv.LowPart));
                    RELEASE(ad); break;
                }
                RELEASE(ad);
            }
            RELEASE(f6);
        }
    }
    if (!s_dev && FAILED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&s_dev))) {
        RELEASE(factory); return -1;
    }
    if (getenv("D3D12_DBG") && FAILED(CALL(s_dev, QueryInterface, &IID_ID3D12InfoQueue, (void**)&s_infoq))) s_infoq = NULL;
    {   /* D3D12_FEATURE_DATA_D3D12_OPTIONS13, spelt out for SDKs older than it */
        struct { BOOL unrestricted_copy_pitch, unrestricted_vertex_alignment, flip_y, flip_z, copy_between_dimensions,
                      alpha_blend_factor; } o13;
        memset(&o13, 0, sizeof o13);
        s_copy_relaxed = SUCCEEDED(CALL(s_dev, CheckFeatureSupport, (D3D12_FEATURE)42, &o13, sizeof o13)) && o13.unrestricted_copy_pitch;
        const char* e = getenv("RSX_D3D12_STRICT_COPY");
        s_copy_strict_test = e && e[0] == '1';
        e = getenv("RSX_D3D12_STAGE_ALIGN");
        if (e && atoi(e) >= 256 && !(atoi(e) & (atoi(e) - 1))) s_stage_align = (u32)atoi(e);
        fprintf(stderr, "[rsx engine/d3d12] relaxed copy alignment: %s%s, stage alignment %u\n",
                s_copy_relaxed ? "yes" : "no", s_copy_strict_test ? " (held to the strict rule: RSX_D3D12_STRICT_COPY)" : "",
                s_stage_align);
    }
    eng_where_init();
    D3D12_COMMAND_QUEUE_DESC qd = {0}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    /* Streamline (DLSS Frame Generation, Reflex): started before the queue,
     * which it must see made (its proxy device's). Not with ReShade, which
     * needs the game's own swap chain, nor headless; not for Reflex alone
     * while FSR makes the frames (each needs the swap chain to be its own). */
    s_sl_on = 0;
    {   const char* rf = getenv("RSX_REFLEX");
        int reflex = rf && *rf && strcmp(rf, "0") && _stricmp(rf, "off");
        if (reflex && s_fg_want && !s_fg_dlss_want) {
            fprintf(stderr, "[rsx engine/d3d12] Reflex: off while FSR generates the frames (RSX_FRAMEGEN=fsr)\n");
            reflex = 0;
        }
        if (!s_headless && !eng_reshade_on() && ((s_fg_want && s_fg_dlss_want) || reflex))
            s_sl_on = rsx_sl_start(s_dev, s_fg_want && s_fg_dlss_want); }
    if (!(s_sl_on && rsx_sl_queue(&qd, (void**)&s_queue)) &&
        FAILED(CALL(s_dev, CreateCommandQueue, &qd, &IID_ID3D12CommandQueue, (void**)&s_queue))) { RELEASE(factory); return -1; }

    if (!s_headless && eng_swapchain_create(factory) != 0) { RELEASE(factory); return -1; }
    RELEASE(factory);

    if (FAILED(CALL(s_dev, CreateFence, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&s_fence))) return -1;
    s_fence_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    for (u32 i = 0; i < ENG_FRAMES; i++)
        if (FAILED(CALL(s_dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&s_alloc[i]))) return -1;
    if (FAILED(CALL(s_dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_alloc[0], NULL,
                    &IID_ID3D12GraphicsCommandList, (void**)&s_list))) return -1;
    CALL0(s_list, Close); s_list_open = 0;

    s_srv_step = CALL(s_dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    s_rtv_step = CALL(s_dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    s_dsv_step = CALL(s_dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    s_smp_step = CALL(s_dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    s_srv_cpu = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, ENG_MAX_OBJECTS + 1, 0);
    s_rtv_cpu = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, ENG_MAX_OBJECTS, 0);
    s_dsv_cpu = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, ENG_MAX_OBJECTS, 0);
    s_rtv_ms = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, ENG_MAX_OBJECTS, 0);
    s_dsv_ms = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, ENG_MAX_OBJECTS, 0);
    s_srv_ms = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, ENG_MAX_OBJECTS, 0);
    s_rtv_out = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, ENG_MAX_OBJECTS, 0);
    s_srv_out = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, ENG_MAX_OBJECTS, 0);
    s_smp_cpu = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, ENG_MAX_SAMPLERS + 1, 0);
    s_srv_gpu = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, ENG_FRAMES * ENG_SRV_PER_SLOT, 1);
    if (!s_srv_cpu || !s_rtv_cpu || !s_dsv_cpu || !s_smp_cpu || !s_srv_gpu) return -1;
    for (u32 i = 0; i < ENG_FRAMES; i++)
        if (!(s_smp_gpu[i] = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, ENG_SMP_PER_SLOT, 1))) return -1;

    /* Sampler slot 0: the default for an unbound unit. */
    {
        D3D12_SAMPLER_DESC sd = {0};
        sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sd.MaxLOD = D3D12_FLOAT32_MAX; sd.MaxAnisotropy = 1;
        CALL(s_dev, CreateSampler, &sd, cpu_handle(s_smp_cpu, s_smp_step, 0));
    }
    /* The null texture: 1x1 transparent black at CPU SRV slot ENG_SRV_NULL. */
    s_null_tex = make_texture(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 1, D3D12_RESOURCE_FLAG_NONE, ENG_SHADER_READ, NULL);
    if (!s_null_tex) return -1;
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
        CALL(s_dev, CreateShaderResourceView, s_null_tex, &sd, obj_srv(0));
    }
    if (!getenv("RSX_NO_QUERIES")) {
        D3D12_QUERY_HEAP_DESC qh = {0};
        qh.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION; qh.Count = ENG_FRAMES * ENG_QUERIES_PER_SLOT;
        if (FAILED(CALL(s_dev, CreateQueryHeap, &qh, &IID_ID3D12QueryHeap, (void**)&s_qheap))) s_qheap = NULL;
        if (s_qheap) s_qread = make_buffer(D3D12_HEAP_TYPE_READBACK, (u64)ENG_FRAMES * ENG_QUERIES_PER_SLOT * 8u, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!s_qread) { RELEASE(s_qheap); }
    }
    if (getenv("RSX_GPU_TIME") || tr_on()) {
        D3D12_QUERY_HEAP_DESC th = {0};
        th.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; th.Count = ENG_FRAMES * 2;
        if (SUCCEEDED(CALL(s_dev, CreateQueryHeap, &th, &IID_ID3D12QueryHeap, (void**)&s_tsheap)))
            s_tsread = make_buffer(D3D12_HEAP_TYPE_READBACK, (u64)ENG_FRAMES * 16u, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!s_tsread || FAILED(CALL(s_queue, GetTimestampFrequency, &s_ts_freq)) || !s_ts_freq) { RELEASE(s_tsheap); RELEASE(s_tsread); }
        if (s_tsheap && getenv("RSX_GPU_TIME") && atoi(getenv("RSX_GPU_TIME")) >= 2) {
            D3D12_QUERY_HEAP_DESC ph = {0};
            ph.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; ph.Count = ENG_FRAMES * (ENG_PASS_MAX + 1u);
            if (SUCCEEDED(CALL(s_dev, CreateQueryHeap, &ph, &IID_ID3D12QueryHeap, (void**)&s_pheap)))
                s_pread = make_buffer(D3D12_HEAP_TYPE_READBACK, (u64)ENG_FRAMES * (ENG_PASS_MAX + 1u) * 8u, D3D12_RESOURCE_STATE_COPY_DEST);
            if (!s_pread) RELEASE(s_pheap);
        }
    }
    if (eng_make_root_signatures() != 0) return -1;
    s_snap_copy_ps = eng_compile(kSnapCopyHLSL, sizeof kSnapCopyHLSL - 1, "main", "ps_5_0", "snapshot copy ps");
    {
        ID3DBlob* vs = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "vs_main", "vs_5_0", "helper vs");
        ID3DBlob* pb = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "ps_blit", "ps_5_0", "helper blit");
        ID3DBlob* pd = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "ps_depth", "ps_5_0", "helper depth");
        ID3DBlob* pp = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "ps_pack", "ps_5_0", "helper pack");
        if (vs && pb) s_blit_pso = eng_helper_pso(vs, pb, DXGI_FORMAT_R8G8B8A8_UNORM);
        { ID3DBlob* pvs = eng_compile(kPresentHLSL, sizeof kPresentHLSL - 1, "vs_main", "vs_5_0", "present vs");
          ID3DBlob* pa = eng_compile(kPresentHLSL, sizeof kPresentHLSL - 1, "ps_blit_area", "ps_5_0", "present blit");
          ID3DBlob* pf = eng_compile(kPresentHLSL, sizeof kPresentHLSL - 1, "ps_fxaa", "ps_5_0", "present fxaa");
          if (pvs && pa) s_present_pso = eng_helper_pso(pvs, pa, DXGI_FORMAT_R8G8B8A8_UNORM);
          if (pvs && pf) s_fxaa_pso = eng_helper_pso(pvs, pf, DXGI_FORMAT_R8G8B8A8_UNORM);
          if (!s_motion_pso) {
              ID3DBlob* tvs = eng_compile(kTemporalHLSL, sizeof kTemporalHLSL - 1, "vs_main", "vs_5_0", "temporal vs");
              ID3DBlob* tm = eng_compile(kTemporalHLSL, sizeof kTemporalHLSL - 1, "ps_motion", "ps_5_0", "temporal motion");
              ID3DBlob* tt = eng_compile(kTemporalHLSL, sizeof kTemporalHLSL - 1, "ps_taa", "ps_5_0", "temporal accumulation");
              ID3DBlob* to = eng_compile(kTemporalHLSL, sizeof kTemporalHLSL - 1, "ps_taa_out", "ps_5_0", "temporal output");
              if (tvs && tm) s_motion_pso = eng_helper_pso(tvs, tm, DXGI_FORMAT_R16G16_FLOAT);
              if (tvs && tt) s_taa_pso = eng_helper_pso(tvs, tt, DXGI_FORMAT_R16G16B16A16_FLOAT);
              if (tvs && to) s_taa_out_pso = eng_helper_pso(tvs, to, DXGI_FORMAT_R8G8B8A8_UNORM);
              if (!s_vel_ps) s_vel_ps = eng_compile(kVelocityPS, sizeof kVelocityPS - 1, "main", "ps_5_0", "object motion ps");
              ID3DBlob* ti = eng_compile(kTemporalHLSL, sizeof kTemporalHLSL - 1, "ps_up_in", "ps_5_0", "upscaler input");
              if (tvs && ti) s_up_in_pso = eng_helper_pso(tvs, ti, DXGI_FORMAT_R16G16B16A16_FLOAT);
              RELEASE(ti);
              if (s_fg_want) {
                  ID3DBlob* cv = eng_compile(kTemporalHLSL, sizeof kTemporalHLSL - 1, "ps_cover", "ps_5_0", "interface cover");
                  ID3DBlob* ct = eng_compile(kTemporalHLSL, sizeof kTemporalHLSL - 1, "ps_cover_take", "ps_5_0", "interface cover taken");
                  if (tvs && cv && !s_fg_cover_pso) s_fg_cover_pso = eng_helper_pso(tvs, cv, DXGI_FORMAT_R16_FLOAT);
                  if (tvs && ct && !s_fg_take_pso) s_fg_take_pso = eng_helper_pso(tvs, ct, DXGI_FORMAT_R8G8B8A8_UNORM);
                  RELEASE(cv); RELEASE(ct);
              }
              {   /* the HDR pair: in as one target, out as the frame and the plane together */
                  ID3DBlob* hi = eng_compile(kTemporalHLSL, sizeof kTemporalHLSL - 1, "ps_up_in_hdr", "ps_5_0", "upscaler input (HDR)");
                  ID3DBlob* ho = eng_compile(kTemporalHLSL, sizeof kTemporalHLSL - 1, "ps_up_out_hdr", "ps_5_0", "upscaler output (HDR)");
                  if (tvs && hi && !s_up_in_hdr_pso) s_up_in_hdr_pso = eng_helper_pso(tvs, hi, DXGI_FORMAT_R16G16B16A16_FLOAT);
                  if (tvs && ho && !s_up_out_hdr_pso) {
                      D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
                      pd.pRootSignature = s_helper_rootsig;
                      pd.VS.pShaderBytecode = CALL0(tvs, GetBufferPointer); pd.VS.BytecodeLength = CALL0(tvs, GetBufferSize);
                      pd.PS.pShaderBytecode = CALL0(ho, GetBufferPointer); pd.PS.BytecodeLength = CALL0(ho, GetBufferSize);
                      pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                      pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                      pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                      pd.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                      pd.BlendState.IndependentBlendEnable = TRUE;
                      pd.SampleMask = UINT_MAX;
                      pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                      pd.NumRenderTargets = 2;
                      pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; pd.RTVFormats[1] = DXGI_FORMAT_R32G32_UINT;
                      pd.SampleDesc.Count = 1;
                      if (FAILED(CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&s_up_out_hdr_pso)))
                          s_up_out_hdr_pso = NULL;
                  }
                  RELEASE(hi); RELEASE(ho);
              }
              if (getenv("RSX_TEMPORAL_SHOW")) {
                  ID3DBlob* ts = eng_compile(kTemporalHLSL, sizeof kTemporalHLSL - 1, "ps_motion_show", "ps_5_0", "motion shown");
                  if (tvs && ts) s_motion_show_pso = eng_helper_pso(tvs, ts, DXGI_FORMAT_R8G8B8A8_UNORM);
                  RELEASE(ts);
              }
              RELEASE(tvs); RELEASE(tm); RELEASE(tt); RELEASE(to);
          }
          if (pvs && !s_easu_pso) {   /* RSX_UPSCALE=fsr: its two passes over the FidelityFX headers' text */
              static const char kHead[] = "#define A_GPU 1\n#define A_HLSL 1\n";
              static const char kMid[] =
                  "cbuffer FsrConstants : register(b0) { uint4 fc0; uint4 fc1; uint4 fc2; uint4 fc3; };\n"
                  "Texture2D<float4> src : register(t0);\n"
                  "SamplerState smp : register(s1);\n"
                  "#define FSR_EASU_F 1\n"
                  "AF4 FsrEasuRF(AF2 p) { return src.GatherRed(smp, p, ASU2(0, 0)); }\n"
                  "AF4 FsrEasuGF(AF2 p) { return src.GatherGreen(smp, p, ASU2(0, 0)); }\n"
                  "AF4 FsrEasuBF(AF2 p) { return src.GatherBlue(smp, p, ASU2(0, 0)); }\n"
                  "#define FSR_RCAS_F 1\n"
                  "AF4 FsrRcasLoadF(ASU2 p) { return src.Load(int3(p, 0)); }\n"
                  "void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}\n";
              static const char kTail[] =
                  "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
                  "float4 ps_easu(VSOut i) : SV_Target {\n"
                  "    AF3 c; FsrEasuF(c, AU2(i.pos.xy), fc0, fc1, fc2, fc3); return float4(c, 1.0);\n"
                  "}\n"
                  "float4 ps_rcas(VSOut i) : SV_Target {\n"
                  "    AF1 r, g, b; FsrRcasF(r, g, b, AU2(i.pos.xy), fc0); return float4(r, g, b, 1.0);\n"
                  "}\n";
              const char* part[5] = { kHead, kFsr1FfxA, kMid, kFsr1FfxFsr1, kTail };
              const size_t len[5] = { sizeof kHead - 1, sizeof kFsr1FfxA - 1, sizeof kMid - 1, sizeof kFsr1FfxFsr1 - 1,
                                      sizeof kTail - 1 };
              size_t n = 0;
              for (int i = 0; i < 5; i++) n += len[i];
              char* text = (char*)malloc(n + 1);
              if (text) {
                  char* w = text;
                  for (int i = 0; i < 5; i++) { memcpy(w, part[i], len[i]); w += len[i]; }
                  *w = 0;
                  ID3DBlob* pe = eng_compile(text, (u32)n, "ps_easu", "ps_5_0", "fsr easu");
                  ID3DBlob* pr = eng_compile(text, (u32)n, "ps_rcas", "ps_5_0", "fsr rcas");
                  if (pe && pr) {
                      s_easu_pso = eng_helper_pso(pvs, pe, DXGI_FORMAT_R8G8B8A8_UNORM);
                      s_rcas_pso = eng_helper_pso(pvs, pr, DXGI_FORMAT_R8G8B8A8_UNORM);
                  }
                  RELEASE(pe); RELEASE(pr);
                  free(text);
              }
          }
          RELEASE(pvs); RELEASE(pa); RELEASE(pf); }
        { ID3DBlob* hvs = eng_compile(kPresentHdrHLSL, sizeof kPresentHdrHLSL - 1, "vs_main", "vs_5_0", "present hdr vs");
          ID3DBlob* hps = eng_compile(kPresentHdrHLSL, sizeof kPresentHdrHLSL - 1, "ps_blit_area_hdr", "ps_5_0", "present hdr");
          if (hvs && hps && !s_present_hdr_pso) s_present_hdr_pso = eng_helper_pso(hvs, hps, DXGI_FORMAT_R16G16B16A16_FLOAT);
          RELEASE(hvs); RELEASE(hps);
          /* RSX_HDR: the swap chain was made before this pass existed; the
           * first message pump makes it again, scRGB where HDR is on. */
          if (s_hdr_want && !s_headless) {
              if (s_present_hdr_pso) { s_hdr_force = 1; g_rsx_display_reload = 1; }
              else fprintf(stderr, "[rsx engine/d3d12] HDR: its present pass did not build; the picture stays SDR\n");
          } }
        { ID3DBlob* ovs = eng_compile(kOverlayHdrHLSL, sizeof kOverlayHdrHLSL - 1, "vs_main", "vs_5_0", "overlay hdr vs");
          ID3DBlob* ops = eng_compile(kOverlayHdrHLSL, sizeof kOverlayHdrHLSL - 1, "ps_overlay_hdr", "ps_5_0", "overlay hdr");
          if (ovs && ops && !s_overlay_hdr_pso) s_overlay_hdr_pso = eng_helper_pso_over(ovs, ops, DXGI_FORMAT_R16G16B16A16_FLOAT);
          RELEASE(ovs); RELEASE(ops); }
        if (vs && pd) s_depth_pso = eng_helper_pso(vs, pd, DXGI_FORMAT_R32_FLOAT);
        if (vs && pp) s_depth_pack_pso = eng_helper_pso(vs, pp, DXGI_FORMAT_R8G8B8A8_UNORM);
        { ID3DBlob* pdm = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "ps_depth_ms", "ps_5_0", "helper depth ms");
          ID3DBlob* ppm = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "ps_pack_ms", "ps_5_0", "helper pack ms");
          if (vs && pdm) s_depth_ms_pso = eng_helper_pso(vs, pdm, DXGI_FORMAT_R32_FLOAT);
          if (vs && ppm) s_depth_pack_ms_pso = eng_helper_pso(vs, ppm, DXGI_FORMAT_R8G8B8A8_UNORM);
          ID3DBlob* pz = eng_compile(kHelperHLSL, sizeof kHelperHLSL - 1, "ps_zcopy_ms", "ps_5_0", "helper zcopy ms");
          if (vs && pz) {
              D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
              pd.pRootSignature = s_helper_rootsig;
              pd.VS.pShaderBytecode = CALL0(vs, GetBufferPointer); pd.VS.BytecodeLength = CALL0(vs, GetBufferSize);
              pd.PS.pShaderBytecode = CALL0(pz, GetBufferPointer); pd.PS.BytecodeLength = CALL0(pz, GetBufferSize);
              pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
              pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
              pd.SampleMask = UINT_MAX;
              pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
              pd.NumRenderTargets = 0;
              pd.DSVFormat = ENG_DEPTH_FMT;
              pd.DepthStencilState.DepthEnable = TRUE;
              pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
              pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
              pd.SampleDesc.Count = 1;
              if (FAILED(CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&s_zcopy_ms_pso)))
                  s_zcopy_ms_pso = NULL;
          }
          RELEASE(pdm); RELEASE(ppm); RELEASE(pz); }
        s_helper_vs_blob = vs; s_helper_blit_blob = pb;   /* kept */
        RELEASE(pd); RELEASE(pp);
        if (!s_blit_pso) return -1;
    }
    eng_pso_list_init();
    if (s_headless) {
        s_offscreen = make_texture(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 1,
                                   D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL);
        if (!s_offscreen) return -1;
        s_backbuf_rtv_heap = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, 0);
        CALL(s_dev, CreateRenderTargetView, s_offscreen, NULL, cpu_handle(s_backbuf_rtv_heap, s_rtv_step, 0));
    }
    return 0;
}

/* ---- the engine backend: lifecycle ----------------------------------------- */

static int eng_init(void* user, u32 width, u32 height)
{
    (void)user; (void)width; (void)height;
    return s_dev ? 0 : -1;
}

static void eng_enc_stop(void);
static void eng_qa_stop(void);
static void eng_shutdown(void* user)
{
    (void)user;
    eng_enc_stop();
    if (s_queue && s_fence) fence_wait(fence_signal());
    eng_qa_stop();   /* the GPU is idle: what it holds lands, then it ends */
    eng_pso_list_shutdown();
    for (u32 i = 0; i < s_obj_count; i++) { RELEASE(s_obj[i].res); memset(&s_obj[i], 0, sizeof s_obj[i]); }
    s_snapshot_count = 0;
    s_obj_count = s_obj_free_count = s_retired_count = 0;
    for (u32 i = 0; i < s_ntheap; i++) { RELEASE(s_theap[i].heap); free(s_theap[i].m.fr); memset(&s_theap[i], 0, sizeof s_theap[i]); }
    s_ntheap = 0;
    for (u32 i = 0; i < s_pipe_count; i++) {
        RELEASE(s_pipe[i].vs); RELEASE(s_pipe[i].ps);
        for (int k = 0; k < 3; k++) { RELEASE(s_pipe[i].pso[k]); RELEASE(s_pipe[i].psoh[k]); }
    }
    s_pipe_count = 0;
    for (u32 i = 0; i < s_blob_count; i++) RELEASE(s_blob[i].blob);
    s_blob_count = s_samp_count = s_view_count = s_rec_count = 0;
    memset(s_samp_hash, 0, sizeof s_samp_hash);
    for (u32 i = 0; i < s_buf_count; i++) { if (s_buf_page[i]) s_buf[i] = NULL; else RELEASE(s_buf[i]); }
    memset(s_buf_page, 0, sizeof s_buf_page);
    for (u32 i = 0; i < VB_PAGES; i++) {
        if (s_vpage[i].mapped) CALL(s_vpage[i].res, Unmap, 0, NULL);
        RELEASE(s_vpage[i].res);
        free(s_vpage[i].m.fr); memset(&s_vpage[i], 0, sizeof s_vpage[i]);
    }
    for (u32 i = 0; i < s_buf_pool_n; i++) RELEASE(s_buf_pool[i].res);
    s_buf_pool_n = 0; s_buf_pool_bytes = 0;
    s_buf_count = s_buf_free_count = s_buf_ret_n = 0; memset(s_buf_retired, 0, sizeof s_buf_retired);
    for (int i = 0; i < ENG_STAGE_POOL; i++) eng_stage_free(&s_stage[i]);
    for (int i = 0; i < ENG_BATCHES; i++) s_batch[i].chain_n = s_batch[i].copy_n = 0;
    for (int i = 0; i < ENG_MAX_SUBMITS; i++) { free(s_sub[i].q_vis); free(s_sub[i].reports); memset(&s_sub[i], 0, sizeof s_sub[i]); }
    s_vs_cb_seq = ~0u; s_vis_npending = 0; s_fallback_n = 0;
    for (u32 i = 0; i < s_snap_pool_n; i++) RELEASE(s_snap_pool[i].res);
    s_snap_pool_n = 0;
    s_active = 0;
}

/* ---- resources ------------------------------------------------------------- */

static u32 eng_texture_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                              u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    (void)user;
    if (!s_dev || !w || !h) return 0;
    const DXGI_FORMAT df = eng_dxgi(fmt);
    u32 heap = 0; u64 heap_off = 0, heap_size = 0;
    ID3D12Resource* t = make_placed_texture(df, w, h, mips, faces, D3D12_RESOURCE_STATE_COPY_DEST, &heap, &heap_off, &heap_size);
    if (!t) t = make_texture(df, w, h, mips, faces, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL);
    s_stat_tex++;
    const u32 handle = eng_obj_add(t, OBJ_TEXTURE, df, w, h, mips, faces, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!handle) { if (t) theap_done(heap, heap_off, heap_size); return 0; }   /* eng_obj_add released it */
    s_obj[handle - 1].heap = heap; s_obj[handle - 1].heap_off = heap_off; s_obj[handle - 1].heap_size = heap_size;
    eng_write_srv(handle, t, df, mips ? mips : 1, faces, eng_mapping(remap, rsx_fmt));
    return handle;
}

/* Rows go into the stage; the copy is a record, ordered with the draws. */
static void eng_upload_rows(u32 handle, u32 sub, u32 w, u32 h, const void* src, u32 row_bytes, u32 rows)
{
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    const u32 pitch = (row_bytes + 255u) & ~255u;
    u32 off;
    if (!eng_stage_reserve(pitch * rows, &off)) return;
    /* The reserve may have submitted, so the pointer is taken after it. */
    u8* dst = eng_stage_ptr(off);
    if (pitch == row_bytes) memcpy(dst, src, (size_t)row_bytes * rows);
    else for (u32 y = 0; y < rows; y++) memcpy(dst + (size_t)y * pitch, (const u8*)src + (size_t)y * row_bytes, row_bytes);
    EngRecord* r = eng_rec_new();
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_UPLOAD;
    r->depth = handle;
    r->up_off = off; r->up_sub = sub; r->up_w = w; r->up_h = h; r->up_pitch = pitch;
}

static void eng_texture_upload(void* user, u32 handle, u32 face, u32 mip,
                               u32 w, u32 h, const void* src, u32 row_bytes, u32 rows)
{
    (void)user;
    EngObj* o = eng_obj(handle);
    if (!o || !o->res || !src || !row_bytes || !rows) return;
    eng_upload_rows(handle, face * o->mips + mip, w, h, src, row_bytes, rows);
}

static u32 eng_color_target_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                   const void* seed, u32 seed_row_bytes)
{
    (void)user;
    if (!s_dev || !w || !h) return 0;
    const DXGI_FORMAT df = eng_dxgi(fmt);
    const int scaled = eng_scales(w, h);
    const u32 sw = scaled ? sc_dim(w) : w, sh = scaled ? sc_dim(h) : h;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = df;
    ID3D12Resource* t = make_texture(df, sw, sh, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                     D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
    const u32 handle = eng_obj_add(t, OBJ_COLOR, df, sw, sh, 1, 1, D3D12_RESOURCE_STATE_RENDER_TARGET);
    s_stat_rt++;
    if (!handle) return 0;
    s_obj[handle - 1].gw = w; s_obj[handle - 1].gh = h;
    eng_write_srv(handle, t, df, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    CALL(s_dev, CreateRenderTargetView, t, NULL, obj_rtv(handle));
    s_obj[handle - 1].has_rtv = 1;
    if (seed && seed_row_bytes) {
        if (sw == w && sh == h) eng_upload_rows(handle, 0, w, h, seed, seed_row_bytes, h);
        else {
            /* The guest's bytes, resampled (nearest) to the scaled target. */
            const u32 bpp = eng_bpp(df);
            u8* big = (u8*)malloc((size_t)sw * bpp * sh);
            if (big) {
                for (u32 y = 0; y < sh; y++) {
                    const u8* srow = (const u8*)seed + (size_t)((u64)y * h / sh) * seed_row_bytes;
                    u8* drow = big + (size_t)y * sw * bpp;
                    for (u32 x = 0; x < sw; x++)
                        memcpy(drow + (size_t)x * bpp, srow + (size_t)((u64)x * w / sw) * bpp, bpp);
                }
                eng_upload_rows(handle, 0, sw, sh, big, sw * bpp, sh);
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
    if (!o || !o->res) return 0;
    for (u32 i = 0; i < s_view_count; i++)
        if (s_view[i].surface == surface && s_view[i].remap == remap && s_view[i].format == rsx_format)
            return s_view[i].view;
    if (s_view_count >= ENG_MAX_VIEWS) return 0;
    const u32 handle = eng_obj_add(NULL, OBJ_VIEW, o->fmt, o->w, o->h, 1, 1, o->state);
    if (!handle) return 0;
    s_obj[handle - 1].alias = surface;
    eng_write_srv(handle, o->res, o->fmt, 1, 1, eng_mapping(remap, rsx_format));
    s_view[s_view_count].surface = surface; s_view[s_view_count].remap = remap;
    s_view[s_view_count].format = rsx_format; s_view[s_view_count].view = handle;
    s_view_count++;
    if (o->out) eng_write_srv_out(handle, o->out, o->fmt, eng_mapping(remap, rsx_format));
    return handle;
}

/* A display buffer's full-size image (see "two sizes"): made at its first
 * use, at the frame's size, with its views' SRVs. eng_rescale drops them all,
 * with the GPU idle, when a size changes. Returns 0 if there is none. */
static int eng_out_ready(u32 h)
{
    EngObj* o = eng_obj(h);
    if (!o || o->kind != OBJ_COLOR || !o->res || !o->gw || !o->gh) return 0;
    if (o->out) return 1;
    const u32 w = out_dim(o->gw), hh = out_dim(o->gh);
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = o->fmt;
    o->out = make_texture(o->fmt, w, hh, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                          D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
    if (!o->out) return 0;
    o->out_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    o->out_w = w; o->out_h = hh;
    o->out_cur = 0; o->out_draw = 0;
    CALL(s_dev, CreateRenderTargetView, o->out, NULL, obj_rtv_out(h));
    eng_write_srv_out(h, o->out, o->fmt, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    for (u32 v = 0; v < s_view_count; v++)
        if (s_view[v].surface == h)
            eng_write_srv_out(s_view[v].view, o->out, o->fmt, eng_mapping(s_view[v].remap, s_view[v].format));
    if (s_list_open) {
        const float none[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        CALL(s_list, ClearRenderTargetView, obj_rtv_out(h), none, 0, NULL);
    }
    fprintf(stderr, "[rsx engine/d3d12] display buffer %ux%u: the frame at %ux%u, the scene at %ux%u\n",
            o->gw, o->gh, w, hh, o->w, o->h);
    return 1;
}
/* Whether a texture read of this object (a display buffer with a full-size
 * image) means that image now: after this frame's draws moved to it, or
 * while nothing has touched the scene-sized one since the last present. */
static int eng_reads_out(const EngObj* o)
{
    return o && o->out && (o->out_draw || (o->out_cur && !o->res_fresh));
}

static u32 eng_depth_target_create_host(u32 w, u32 h, u32 gw, u32 gh)
{
    if (!s_dev || !w || !h) return 0;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = ENG_DEPTH_FMT; cv.DepthStencil.Depth = 1.0f;
    ID3D12Resource* t = make_texture(ENG_DEPTH_RES_FMT, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                                     D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv);
    const u32 handle = eng_obj_add(t, OBJ_DEPTH, ENG_DEPTH_FMT, w, h, 1, 1, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    if (!handle) return 0;
    s_obj[handle - 1].gw = gw; s_obj[handle - 1].gh = gh;
    D3D12_DEPTH_STENCIL_VIEW_DESC dd = {0};
    dd.Format = ENG_DEPTH_FMT; dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    CALL(s_dev, CreateDepthStencilView, t, &dd, obj_dsv(handle));
    s_obj[handle - 1].has_dsv = 1;
    /* Sampled by the resolve passes as its depth plane. */
    eng_write_srv(handle, t, ENG_DEPTH_SRV_FMT, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    return handle;
}
static u32 eng_depth_target_create(void* user, u32 w, u32 h)
{
    (void)user;
    if (!eng_scales(w, h)) return eng_depth_target_create_host(w, h, w, h);
    return eng_depth_target_create_host(sc_dim(w), sc_dim(h), w, h);
}

/* A depth target for a draw pass whose guest never declared a zeta: every
 * pipeline declares the depth format, so a pass always needs one bound. */
static u32 eng_fallback_depth(u32 w, u32 h)
{
    for (u32 i = 0; i < s_fallback_n; i++) {
        EngObj* o = eng_obj(s_fallback_depth[i]);
        if (o && o->w == w && o->h == h) return s_fallback_depth[i];
    }
    const u32 d = eng_depth_target_create_host(w, h, w, h);   /* w, h are host pixels here */
    if (d && s_fallback_n < 8) s_fallback_depth[s_fallback_n++] = d;
    return d;
}

/* Copy of a colour target as it stands at this point in the stream. One copy
 * texture per source is kept and refreshed by each request. */
static u32 eng_color_snapshot(void* user, u32 surface)
{
    (void)user;
    EngObj* t = eng_obj(surface);
    if (!t || !t->res) return 0;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return 0; }
    u32 dst = 0, slot = s_snapshot_count;
    for (u32 i = 0; i < s_snapshot_count; i++) if (s_snapshots[i].surface == surface) { slot = i; break; }
    if (slot < s_snapshot_count) {
        EngObj* d = eng_obj(s_snapshots[slot].snap);
        if (d && d->res && d->w == t->w && d->h == t->h && d->fmt == t->fmt) dst = s_snapshots[slot].snap;
    }
    if (slot == s_snapshot_count && s_snapshot_count >= 32) return 0;
    if (!dst) {
        /* A render target as well, so the snapshot can be brought up to date
         * by drawing into it (eng_encode_copy_draw) rather than copied whole. */
        ID3D12Resource* r = make_texture(t->fmt, t->w, t->h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                         D3D12_RESOURCE_STATE_COPY_DEST, NULL);
        dst = eng_obj_add(r, OBJ_SNAPSHOT, t->fmt, t->w, t->h, 1, 1, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!dst) return 0;
        s_obj[dst - 1].gw = t->gw; s_obj[dst - 1].gh = t->gh;
        eng_write_srv(dst, r, t->fmt, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        CALL(s_dev, CreateRenderTargetView, r, NULL, obj_rtv(dst));
        s_obj[dst - 1].has_rtv = 1;
        if (slot == s_snapshot_count) s_snapshot_count++;
        else eng_obj_release(NULL, s_snapshots[slot].snap);
        s_snapshots[slot].surface = surface; s_snapshots[slot].snap = dst;
    }
    EngRecord* r = eng_rec_new();
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_COLOR_COPY;
    r->depth = surface;
    r->resolve_dst = dst;
    return dst;
}

static u32 eng_depth_snapshot_common(u32 depth, u32 w, u32 h, int packed)
{
    EngObj* z = eng_obj(depth);
    if (!z || !z->res || !(packed ? s_depth_pack_pso : s_depth_pso)) return 0;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return 0; }
    const u32 gw = w, gh = h;
    if (eng_obj_scaled(depth)) { w = sc_dim(w); h = sc_dim(h); }
    const DXGI_FORMAT df = packed ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R32_FLOAT;
    ID3D12Resource* r = NULL;
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_RENDER_TARGET;
    for (u32 i = 0; i < s_snap_pool_n; i++) {
        if (s_snap_pool[i].fmt != df || s_snap_pool[i].w != w || s_snap_pool[i].h != h) continue;
        r = s_snap_pool[i].res;
        st = s_snap_pool[i].state;
        s_snap_pool[i] = s_snap_pool[--s_snap_pool_n];
        s_stat_snap_reused++;
        break;
    }
    if (!r) {
        D3D12_CLEAR_VALUE cv = {0}; cv.Format = df;
        r = make_texture(df, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                         D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
        s_stat_snap++;
    }
    const u32 dst = eng_obj_add(r, OBJ_SNAPSHOT, df, w, h, 1, 1, st);
    if (!dst) return 0;
    s_obj[dst - 1].gw = gw; s_obj[dst - 1].gh = gh;
    eng_write_srv(dst, r, df, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    CALL(s_dev, CreateRenderTargetView, r, NULL, obj_rtv(dst));
    s_obj[dst - 1].has_rtv = 1;
    EngRecord* rec = eng_rec_new();
    memset(rec, 0, sizeof *rec);
    rec->kind = ENG_REC_DEPTH_RESOLVE;
    rec->depth = depth;
    rec->resolve_dst = dst;
    rec->resolve_packed = packed;
    return dst;
}
static u32 eng_depth_snapshot(void* user, u32 depth, u32 w, u32 h)
{ (void)user; return eng_depth_snapshot_common(depth, w, h, 0); }
static u32 eng_depth_snapshot_rgba8(void* user, u32 depth, u32 w, u32 h)
{ (void)user; return eng_depth_snapshot_common(depth, w, h, 1); }

/* ---- occlusion queries ----------------------------------------------------- */

static u32 eng_query_begin(void* user)
{
    (void)user;
    if (!s_qheap) return 0;
    const u32 slot = s_vis_next++ % ENG_VIS_SLOTS;
    s_vis_count[slot] = 0;
    return slot + 1;
}
static void eng_query_set(void* user, u32 query) { (void)user; s_vis_cur = query; }
static void eng_query_report(void* user, u32 query, u32 report_index)
{
    (void)user;
    if (!query || !s_qheap) return;
    if (s_vis_npending >= ENG_MAX_REPORTS) return;
    s_vis_pending[s_vis_npending].slot = query - 1;
    s_vis_pending[s_vis_npending].index = report_index;
    s_vis_npending++;
}

/* ---- pipelines ------------------------------------------------------------- */

static void dump_shader(const char* name, const void* text, size_t n)
{
    static const char* dir = (const char*)1;
    if (dir == (const char*)1) { dir = getenv("PS3RECOMP_SHADER_DUMP"); if (dir && !*dir) dir = NULL; }
    if (!dir) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fwrite(text, 1, n, f);
    fclose(f);
}

/* Compiled DXBC, keyed on the HLSL the decompilers emitted: one program is
 * compiled once however many pipeline variants reference it.
 * PS3RECOMP_DXBC_CACHE=<dir> keeps the bytecode on disk between runs. */
static SRWLOCK s_blob_lock = SRWLOCK_INIT;
static ID3DBlob* eng_shader(const char* hlsl, int stage, const char* what)
{
    const u32 len = (u32)strlen(hlsl);
    const u64 hash = fnv1a64(hlsl, len, 1469598103934665603ull);
    /* The cache under its own lock and the compile under none. A D3DCompile
     * is 20-300 ms, and with it inside s_pipe_lock every state object the
     * walker had to build for a draw queued behind the build thread: frames
     * of 100-300 ms the first time through an area, on a machine without the
     * bytecode cache. Two threads compiling the same text keep the first
     * one in. */
    AcquireSRWLockExclusive(&s_blob_lock);
    for (u32 i = 0; i < s_blob_count; i++)
        if (s_blob[i].hash == hash) { ID3DBlob* b = s_blob[i].blob; ReleaseSRWLockExclusive(&s_blob_lock); return b; }
    ReleaseSRWLockExclusive(&s_blob_lock);

    char name[96];
    snprintf(name, sizeof name, "%s_%016llx.hlsl", what, (unsigned long long)hash);
    dump_shader(name, hlsl, len);

    static const char* cache_dir = (const char*)1;
    if (cache_dir == (const char*)1) {
        cache_dir = getenv("PS3RECOMP_DXBC_CACHE");
        if (cache_dir && *cache_dir) _mkdir(cache_dir); else cache_dir = NULL;
    }
    char cpath[1024] = "";
    ID3DBlob* blob = NULL;
    if (cache_dir) {
        const u64 key = fnv1a64("dxbc-v1", 7, hash ^ (u64)(stage + 1) * 0x9E3779B97F4A7C15ull);
        snprintf(cpath, sizeof cpath, "%s/%s_%016llx.dxbc", cache_dir, what, (unsigned long long)key);
        FILE* cf = fopen(cpath, "rb");
        if (cf) {
            fseek(cf, 0, SEEK_END); long n = ftell(cf); fseek(cf, 0, SEEK_SET);
            if (n > 0 && SUCCEEDED(D3DCreateBlob((SIZE_T)n, &blob))) {
                if (fread(CALL0(blob, GetBufferPointer), 1, (size_t)n, cf) != (size_t)n) RELEASE(blob);
            }
            fclose(cf);
        }
    }
    if (!blob) {
        snprintf(name, sizeof name, "%s %016llx", what, (unsigned long long)hash);
        blob = eng_compile(hlsl, len, "main", stage == 0 ? "vs_5_0" : "ps_5_0", name);
        if (blob && cpath[0]) {
            char tmp[1100]; snprintf(tmp, sizeof tmp, "%s.tmp", cpath);
            FILE* cf = fopen(tmp, "wb");
            if (cf) {
                fwrite(CALL0(blob, GetBufferPointer), 1, CALL0(blob, GetBufferSize), cf);
                fclose(cf);
                remove(cpath); rename(tmp, cpath);
            }
        }
    }
    AcquireSRWLockExclusive(&s_blob_lock);
    for (u32 i = 0; i < s_blob_count; i++)
        if (s_blob[i].hash == hash) {   /* compiled by another thread meanwhile */
            ID3DBlob* b = s_blob[i].blob;
            ReleaseSRWLockExclusive(&s_blob_lock);
            RELEASE(blob);
            return b;
        }
    if (s_blob_count >= ENG_MAX_BLOBS) { ReleaseSRWLockExclusive(&s_blob_lock); RELEASE(blob); return NULL; }
    s_blob[s_blob_count].hash = hash;
    s_blob[s_blob_count].blob = blob;
    s_blob_count++;
    ReleaseSRWLockExclusive(&s_blob_lock);
    return blob;
}

/* A fragment program at the current internal resolution. */
static ID3DBlob* eng_fp_blob_at(const char* ps_hlsl, float scale)
{
    /* With the internal resolution raised, a fragment program's WPOS (the
     * decompiler's `input.position`) arrives in host pixels; the title
     * computes screen UVs and offsets from it in its own. Divide it back:
     * every use of the input is wrapped, and the text is what the shader
     * cache is keyed on, so the two builds never collide. */
    ID3DBlob* ps = NULL;
    const char* wp = (scale != 1.0f) ? strstr(ps_hlsl, "input.position") : NULL;
    if (wp) {
        const char* needle = "input.position";
        const char* repl = "(input.position*RSX_WPOS)";
        const size_t nl = strlen(needle), rl = strlen(repl), src_len = strlen(ps_hlsl);
        size_t n = 0;
        for (const char* q = wp; (q = strstr(q, needle)) != NULL; q += nl) n++;
        char head[96];
        snprintf(head, sizeof head, "static const float4 RSX_WPOS = float4(%.8f, %.8f, 1.0, 1.0);\n",
                 1.0 / (double)scale, 1.0 / (double)scale);
        char* text = (char*)malloc(src_len + n * (rl - nl) + strlen(head) + 1);
        if (text) {
            char* d = text + sprintf(text, "%s", head);
            for (const char* q = ps_hlsl;;) {
                const char* hit = strstr(q, needle);
                if (!hit) { strcpy(d, q); break; }
                memcpy(d, q, (size_t)(hit - q)); d += hit - q;
                memcpy(d, repl, rl); d += rl;
                q = hit + nl;
            }
            ps = eng_shader(text, 1, "fp");
            free(text);
        }
    }
    if (!ps) ps = eng_shader(ps_hlsl, 1, "fp");
    return ps;
}
static ID3DBlob* eng_fp_blob(const char* ps_hlsl) { return eng_fp_blob_at(ps_hlsl, s_scale); }

/* The vertex constants a vertex program's text reads, a bit for every
 * ENG_VS_BLOCK rows of vp_c: all of them if it indexes them by an address
 * register, or is not of the decompiler's shape. */
#define ENG_VS_BLOCK      32u
#define ENG_VS_BLOCKS_ALL 0xFFFFu
static u32 eng_vs_blocks(const char* vs)
{
    static const char kDecl[] = "float4 vp_c[512];";
    u32 m = 0;
    int decl = 0;
    for (const char* q = vs; q && (q = strstr(q, "vp_c")) != NULL; q += 4) {
        if (q >= vs + 7 && !strncmp(q - 7, kDecl, sizeof kDecl - 1)) { decl++; continue; }
        if (q[4] != '[' || q[5] < '0' || q[5] > '9') return ENG_VS_BLOCKS_ALL;
        char* end;
        const unsigned long row = strtoul(q + 5, &end, 10);
        if (*end != ']' || row > 511u) return ENG_VS_BLOCKS_ALL;
        m |= 1u << (row / ENG_VS_BLOCK);
    }
    return decl == 1 ? m : ENG_VS_BLOCKS_ALL;
}

/* The entry, from shaders already compiled (eng_pipeline_create). */
static u32 eng_pipeline_create_locked(ID3DBlob* vs, ID3DBlob* ps, const char* vs_hlsl, const char* ps_hlsl,
                                      const rsx_be_render_state* rs,
                                      const rsx_vertex_layout_plan* layout,
                                      u32 vertex_stride, rsx_be_format rt_fmt, u32 rt_count)
{
    if (!s_dev || !vertex_stride || !vs || !ps) return 0;
    if (!rt_count) rt_count = 1;
    if (rt_count > RSX_BE_MAX_COLOR_TARGETS) rt_count = RSX_BE_MAX_COLOR_TARGETS;
    if (s_pipe_count >= ENG_MAX_PIPES) return 0;
    const int wp = strstr(ps_hlsl, "input.position") != NULL;

    EngPipeline* p = &s_pipe[s_pipe_count];
    memset(p, 0, sizeof *p);
    CALL0(vs, AddRef); CALL0(ps, AddRef);
    p->vs = vs; p->ps = ps;
    if (wp) p->ps_plain = _strdup(ps_hlsl);   /* at any scale: a rescale rebuilds from it */
    p->vs_blocks = eng_vs_blocks(vs_hlsl);
    if (g_rsx_motion_on && vs_hlsl) p->vs_text = _strdup(vs_hlsl);
    p->hdr_plane = strstr(ps_hlsl, "rsx_hdr_plane") != NULL;
    /* Input slot i carries attribute attrs[i] at i*16: the layout SLOT, as
     * rsx_metal_backend.m's eng_pipeline_create explains. */
    for (u32 slot = 0; slot < layout->count && slot < RSX_DSP_NUM_VERTEX_ATTR; slot++) {
        D3D12_INPUT_ELEMENT_DESC* e = &p->il[slot];
        e->SemanticName = "ATTR"; e->SemanticIndex = layout->attrs[slot];
        e->Format = DXGI_FORMAT_R32G32B32A32_FLOAT; e->InputSlot = 0;
        e->AlignedByteOffset = slot * 16u;
        e->InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd = &p->desc;
    pd->pRootSignature = s_rootsig;
    pd->VS.pShaderBytecode = CALL0(vs, GetBufferPointer); pd->VS.BytecodeLength = CALL0(vs, GetBufferSize);
    pd->PS.pShaderBytecode = CALL0(ps, GetBufferPointer); pd->PS.BytecodeLength = CALL0(ps, GetBufferSize);
    pd->InputLayout.pInputElementDescs = layout->count ? p->il : NULL;
    pd->InputLayout.NumElements = layout->count;
    pd->SampleMask = UINT_MAX;
    pd->SampleDesc.Count = 1;
    pd->RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd->RasterizerState.DepthClipEnable = TRUE;
    /* CULL_FACE FRONT=0x0404 BACK=0x0405 FRONT_AND_BACK=0x0408 (front here,
     * as in the Metal engine); FRONT_FACE CW=0x0900 CCW=0x0901. */
    pd->RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    if (rs->cull_enable && rs->cull_face)
        pd->RasterizerState.CullMode = (rs->cull_face == 0x0404u || rs->cull_face == 0x0408u) ? D3D12_CULL_MODE_FRONT
                                     : (rs->cull_face == 0x0405u ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE);
    pd->RasterizerState.FrontCounterClockwise = (rs->front_face == 0x0901u) ? TRUE : FALSE;
    /* nv40 COLOR_MASK byte layout: B=[0:7] G=[8:15] R=[16:23] A=[24:31]. */
    UINT8 wm = 0;
    if ((rs->color_mask >>  0) & 0xFF) wm |= D3D12_COLOR_WRITE_ENABLE_BLUE;
    if ((rs->color_mask >>  8) & 0xFF) wm |= D3D12_COLOR_WRITE_ENABLE_GREEN;
    if ((rs->color_mask >> 16) & 0xFF) wm |= D3D12_COLOR_WRITE_ENABLE_RED;
    if ((rs->color_mask >> 24) & 0xFF) wm |= D3D12_COLOR_WRITE_ENABLE_ALPHA;
    D3D12_RENDER_TARGET_BLEND_DESC b = {0};
    b.RenderTargetWriteMask = wm;
    if (rs->blend_enable) {
        b.BlendEnable    = TRUE;
        b.SrcBlend       = gcm_blend_factor(rs->sf_rgb, 0);
        b.DestBlend      = gcm_blend_factor(rs->df_rgb, 0);
        b.BlendOp        = gcm_blend_op(rs->eq_rgb);
        b.SrcBlendAlpha  = gcm_blend_factor(rs->sf_a, 1);
        b.DestBlendAlpha = gcm_blend_factor(rs->df_a, 1);
        b.BlendOpAlpha   = gcm_blend_op(rs->eq_a);
    } else {
        b.SrcBlend = D3D12_BLEND_ONE; b.DestBlend = D3D12_BLEND_ZERO; b.BlendOp = D3D12_BLEND_OP_ADD;
        b.SrcBlendAlpha = D3D12_BLEND_ONE; b.DestBlendAlpha = D3D12_BLEND_ZERO; b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    /* Every attachment of an MRT set takes target A's blend and colour mask. */
    pd->NumRenderTargets = rt_count;
    for (u32 r = 0; r < rt_count; r++) {
        pd->RTVFormats[r] = eng_dxgi(rt_fmt);
        pd->BlendState.RenderTarget[r] = b;
    }
    pd->DSVFormat = ENG_DEPTH_FMT;
    pd->DepthStencilState.DepthEnable = rs->depth_test ? TRUE : FALSE;
    pd->DepthStencilState.DepthWriteMask = (rs->depth_test && rs->depth_write) ? D3D12_DEPTH_WRITE_MASK_ALL
                                                                               : D3D12_DEPTH_WRITE_MASK_ZERO;
    pd->DepthStencilState.DepthFunc = rs->depth_test ? gcm_cmp(rs->depth_func) : D3D12_COMPARISON_FUNC_ALWAYS;
    if (rs->stencil_enable) {
        pd->DepthStencilState.StencilEnable    = TRUE;
        pd->DepthStencilState.StencilReadMask  = (UINT8)(rs->s_func_mask & 0xFFu);
        pd->DepthStencilState.StencilWriteMask = (UINT8)(rs->s_write_mask & 0xFFu);
        pd->DepthStencilState.FrontFace.StencilFunc        = gcm_cmp(rs->s_func);
        pd->DepthStencilState.FrontFace.StencilFailOp      = gcm_stencil_op(rs->s_fail);
        pd->DepthStencilState.FrontFace.StencilDepthFailOp = gcm_stencil_op(rs->s_zfail);
        pd->DepthStencilState.FrontFace.StencilPassOp      = gcm_stencil_op(rs->s_zpass);
        if (rs->stencil_two_sided) {
            pd->DepthStencilState.BackFace.StencilFunc        = gcm_cmp(rs->bs_func);
            pd->DepthStencilState.BackFace.StencilFailOp      = gcm_stencil_op(rs->bs_fail);
            pd->DepthStencilState.BackFace.StencilDepthFailOp = gcm_stencil_op(rs->bs_zfail);
            pd->DepthStencilState.BackFace.StencilPassOp      = gcm_stencil_op(rs->bs_zpass);
        } else {
            /* Two-sided off: nv40 applies the front state to both faces. */
            pd->DepthStencilState.BackFace = pd->DepthStencilState.FrontFace;
        }
    }
    p->live = 1;
    return ++s_pipe_count;
}

/* The engine may build pipelines on a worker thread as well as the walker;
 * the blob cache and the table are shared, so one at a time. */
static ID3D12PipelineState* eng_pso(u32 pipeline, int cls);   /* below */
static u32 eng_pipeline_create(void* user, const char* vs_hlsl, const char* ps_hlsl,
                               const rsx_be_render_state* rs,
                               const rsx_vertex_layout_plan* layout,
                               u32 vertex_stride, rsx_be_format rt_fmt, u32 rt_count)
{
    (void)user;
    if (!s_dev) return 0;
    /* The shaders first, under no lock (eng_shader); the table under it. */
    ID3DBlob* vs = eng_shader(vs_hlsl, 0, "vp");
    ID3DBlob* ps = vs ? eng_fp_blob(ps_hlsl) : NULL;
    if (!vs || !ps) return 0;
    AcquireSRWLockExclusive(&s_pipe_lock);
    const u32 h = eng_pipeline_create_locked(vs, ps, vs_hlsl, ps_hlsl, rs, layout, vertex_stride, rt_fmt, rt_count);
    ReleaseSRWLockExclusive(&s_pipe_lock);
    /* The pipeline state for triangles too, here: this runs on the draw
     * engine's build thread (RSX_ASYNC_SHADERS), and a state object is the
     * driver's compile -- milliseconds, tens of them for a shader it has not
     * cached -- which on the walker, at the pipeline's first draw, was a
     * hitch the first time anything new came on screen. Points and lines,
     * rare, are still built on first use. RSX_PSO_PREWARM=0: all on first use. */
    { static int warm = -1;
      if (warm < 0) { const char* e = getenv("RSX_PSO_PREWARM"); warm = !(e && e[0] == '0'); }
      if (h && warm) eng_pso(h, 2); }
    return h;
}

static void eng_pipeline_release(void* user, u32 pipeline)
{
    (void)user;
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (pipeline && pipeline <= s_pipe_count) {
        /* The PSOs stay until shutdown: a submitted list may still name them,
         * and a released pipeline is one the engine evicted, which is rare. */
        s_pipe[pipeline - 1].live = 0;
    }
    ReleaseSRWLockExclusive(&s_pipe_lock);
}

/* The PSO for a pipeline and a topology class, built on first use: D3D12
 * bakes the class into the state object where Metal does not. */
extern double g_rsx_frame_pso_ms;   /* rsx_draw_engine.c: pipeline states built on the walker this frame */
static DWORD s_walker_tid;
static ID3D12PipelineState* eng_pso(u32 pipeline, int cls)
{
    if (!pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->vs || p->failed[cls]) return NULL;
    if (p->pso[cls]) return p->pso[cls];
    LARGE_INTEGER pq0, pq1, pqf; QueryPerformanceFrequency(&pqf); QueryPerformanceCounter(&pq0);
    /* Built under no lock -- the driver's compile, tens of ms for a state
     * object it has not cached -- and published under it: the entry's desc
     * and layout never change once it is in the table, and of two threads
     * building the same one the first to publish wins. */
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
    pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
    pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                             : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                        : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = eng_create_pso(&pd, &pso);
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (p->pso[cls]) RELEASE(pso);
    else if (FAILED(hr)) {
        static int n = 0;
        if (n < 16 && ++n) fprintf(stderr, "[rsx engine/d3d12] pipeline state failed: 0x%08lX (removed 0x%08lX)\n",
                              (long)hr, (long)CALL0(s_dev, GetDeviceRemovedReason));
        p->failed[cls] = 1;
    } else p->pso[cls] = pso;
    ReleaseSRWLockExclusive(&s_pipe_lock);
    QueryPerformanceCounter(&pq1);
    const double pso_ms = (double)(pq1.QuadPart - pq0.QuadPart) * 1000.0 / (double)pqf.QuadPart;
    const int on_walker = GetCurrentThreadId() == s_walker_tid;
    if (on_walker) g_rsx_frame_pso_ms += pso_ms;
    /* RSX_PSO_LOG=1: every pipeline state built, how long, and where. */
    { static int lg = -1; if (lg < 0) lg = getenv("RSX_PSO_LOG") ? 1 : 0;
      if (lg) fprintf(stderr, "[pso] pipeline %u class %d: %.2f ms on the %s\n", pipeline, cls, pso_ms,
                      on_walker ? "walker" : "build thread"); }
    return p->pso[cls];
}

/* eng_pso, or for a pass into a target kept at the guest size the build whose
 * fragment program leaves WPOS undivided (a pipeline that does not read WPOS
 * has one build for both). */
static ID3D12PipelineState* eng_pso_for(u32 pipeline, int cls, int unscaled)
{
    if (!unscaled || !pipeline || pipeline > s_pipe_count) return eng_pso(pipeline, cls);
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->ps_plain || s_scale == 1.0f) return eng_pso(pipeline, cls);
    if (p->pso1[cls]) return p->pso1[cls];
    if (!p->vs || p->failed1[cls]) return NULL;
    LARGE_INTEGER pq0, pq1, pqf; QueryPerformanceFrequency(&pqf); QueryPerformanceCounter(&pq0);
    /* As eng_pso: compiled and built under no lock, published under it. The
     * blob cache hands out one blob per text, so two threads meet on ps1. */
    ID3DBlob* ps1 = p->ps1 ? p->ps1 : eng_shader(p->ps_plain, 1, "fp");
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = E_FAIL;
    if (ps1) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
        pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
        pd.PS.pShaderBytecode = CALL0(ps1, GetBufferPointer); pd.PS.BytecodeLength = CALL0(ps1, GetBufferSize);
        pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                                 : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                            : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        hr = eng_create_pso(&pd, &pso);
    }
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (!p->ps1 && ps1) { p->ps1 = ps1; CALL0(ps1, AddRef); }
    if (p->pso1[cls]) RELEASE(pso);
    else if (FAILED(hr)) p->failed1[cls] = 1;
    else p->pso1[cls] = pso;
    ReleaseSRWLockExclusive(&s_pipe_lock);
    QueryPerformanceCounter(&pq1);
    const double pso_ms = (double)(pq1.QuadPart - pq0.QuadPart) * 1000.0 / (double)pqf.QuadPart;
    if (GetCurrentThreadId() == s_walker_tid) g_rsx_frame_pso_ms += pso_ms;
    { static int lg = -1; if (lg < 0) lg = getenv("RSX_PSO_LOG") ? 1 : 0;
      if (lg) fprintf(stderr, "[pso] pipeline %u class %d, WPOS undivided: %.2f ms\n", pipeline, cls, pso_ms); }
    return p->pso1[cls];
}

/* The build for a draw into a display buffer's full-size image: WPOS divided
 * by the frame's scale. One of the two above when that is the scene's scale,
 * or 1, or the program does not read WPOS. */
static ID3D12PipelineState* eng_pso_out(u32 pipeline, int cls)
{
    if (!pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->ps_plain || s_out_scale == s_scale) return eng_pso(pipeline, cls);
    if (s_out_scale == 1.0f) return eng_pso_for(pipeline, cls, 1);
    if (p->pso2[cls]) return p->pso2[cls];
    if (!p->vs || p->failed2[cls]) return NULL;
    ID3DBlob* ps2 = p->ps2 ? p->ps2 : eng_fp_blob_at(p->ps_plain, s_out_scale);
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = E_FAIL;
    if (ps2) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
        pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
        pd.PS.pShaderBytecode = CALL0(ps2, GetBufferPointer); pd.PS.BytecodeLength = CALL0(ps2, GetBufferSize);
        pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                                 : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                            : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        hr = eng_create_pso(&pd, &pso);
    }
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (!p->ps2 && ps2) { p->ps2 = ps2; CALL0(ps2, AddRef); }
    if (p->pso2[cls]) RELEASE(pso);
    else if (FAILED(hr)) p->failed2[cls] = 1;
    else p->pso2[cls] = pso;
    ReleaseSRWLockExclusive(&s_pipe_lock);
    return p->pso2[cls];
}

/* ---- per-draw binding ------------------------------------------------------ */

/* RSX_ANISO=<1..16> (default 16): anisotropic filtering for the textures the
 * title filters linearly and mipmaps -- the world's ground and walls, which
 * the RSX's own trilinear blurs at a glancing angle. Only for a guest
 * texture with a real mip chain bound to a linear, mipmapped sampler: render
 * targets, their views and snapshots (shadow maps, packed depth, post-process
 * inputs) carry data that spreading samples corrupts -- 16x over them put red
 * and cyan speckle on the ground and the cloth. 1 is off. */
int g_rsx_aniso;   /* 0 until read from RSX_ANISO; the Graphics Settings page sets it live */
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
int g_eng_aniso_on = 1;   /* the host A/B (DOD3_AB=aniso) flips it */

/* A guest texture with a mip chain (not a target, view or snapshot). */
static int eng_aniso_tex(u32 handle)
{
    const EngObj* o = eng_obj(handle);
    return o && o->kind == OBJ_TEXTURE && o->mips > 1;
}
/* Under a temporal upscaler the scene is drawn smaller than the frame, and a
 * texture's mip level is picked for that smaller size: the frame would show
 * the texture a level or two blurrier than it can. The upscalers ask for a
 * negative LOD bias on the scene's textures -- log2(scene / frame) - 1 for
 * FSR and DLSS, log2(scene / frame) for XeSS -- and resolve the finer level's
 * shimmer over their frames. For the title's own mipmapped textures (the same
 * test as anisotropy: not render targets, shadow maps or the interface's
 * unmipped art). RSX_MIP_BIAS=<n> sets it by hand (0: none). */
static float eng_mip_bias(void)
{
    static int set = -1; static float forced;
    if (set < 0) { const char* e = getenv("RSX_MIP_BIAS"); set = e && *e; forced = set ? (float)atof(e) : 0.0f; }
    if (set) return forced < -4.0f ? -4.0f : forced > 0.0f ? 0.0f : forced;
    if (s_up_mode < RSX_UPSCALE_TAA || !s_split || s_out_scale <= 0.0f) return 0.0f;
    float b = (float)(log((double)(s_scale / s_out_scale)) / log(2.0));
    if (s_up_mode != RSX_UPSCALE_XESS) b -= 1.0f;
    return b < -3.0f ? -3.0f : b > 0.0f ? 0.0f : b;
}
static int eng_sampler_slot(const rsx_be_sampler_desc* d, int aniso_ok)
{
    const float bias = aniso_ok && d->mip_present ? eng_mip_bias() : 0.0f;
    aniso_ok = aniso_ok && g_eng_aniso_on && eng_aniso() > 1 && d->min_linear && d->mag_linear && d->mip_present;
    const u64 key = ((u64)(aniso_ok ? eng_aniso() : 0) << 56) | ((u64)(u32)(-bias * 32.0f + 0.5f) << 44)
                  | (u64)d->min_linear | ((u64)d->mag_linear << 1)
                  | ((u64)d->mip_linear << 2) | ((u64)d->mip_present << 3)
                  | ((u64)d->wrap_s << 4) | ((u64)d->wrap_t << 8) | ((u64)d->wrap_r << 12)
                  | ((u64)(u32)(d->min_lod * 256.0f) << 16)
                  | ((u64)(u32)(d->max_lod * 256.0f) << 32);
    u32 hi = (u32)((key * 0x9E3779B97F4A7C15ull) >> 54);
    for (; s_samp_hash[hi]; hi = (hi + 1u) & (ENG_SAMP_HASH - 1u))
        if (s_samp[s_samp_hash[hi] - 1].key == key) return (int)s_samp_hash[hi] - 1;
    if (s_samp_count >= ENG_MAX_SAMPLERS) return -1;
    D3D12_SAMPLER_DESC sd = {0};
    const D3D12_FILTER_TYPE mnf = d->min_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    const D3D12_FILTER_TYPE mgf = d->mag_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    const D3D12_FILTER_TYPE mpf = d->mip_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    sd.Filter = D3D12_ENCODE_BASIC_FILTER(mnf, mgf, mpf, D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    sd.AddressU = gcm_wrap(d->wrap_s); sd.AddressV = gcm_wrap(d->wrap_t); sd.AddressW = gcm_wrap(d->wrap_r);
    sd.MinLOD = d->min_lod;
    sd.MaxLOD = d->mip_present ? d->max_lod : 0.0f;
    if (sd.MaxLOD < sd.MinLOD) sd.MaxLOD = sd.MinLOD;
    sd.MaxAnisotropy = 1;
    sd.MipLODBias = bias;
    if (aniso_ok) {
        sd.Filter = D3D12_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = (UINT)eng_aniso();
    }
    sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    /* Border: transparent black, as the Metal engine's. */
    const int slot = (int)s_samp_count++;
    CALL(s_dev, CreateSampler, &sd, cpu_handle(s_smp_cpu, s_smp_step, (u32)slot + 1));
    s_samp[slot].key = key;
    s_samp_hash[hi] = (u16)(slot + 1);
    return slot;
}

/* RSX_SUBMIT_EVERY=<n> (default 256, 0 off): hand the GPU what is recorded
 * every n records, so it runs the frame while the walker records the rest.
 * Submitted only at fences and the present, the frame reached the GPU at the
 * fence after the occlusion queries, and the walker sat there for all of it:
 * 2-3 ms a frame in the heaviest parts of Drakengard 3. In paired runs there,
 * 256 made 95 -> 109 fps (91 -> 107 at 4K, 77 -> 89 in the heaviest part),
 * 128 and 512 less; a part already at the 120 cap is unchanged. A list
 * boundary costs the first snapshot of a target in the next list a whole
 * copy (the copy-draw tracking is a list's), which the 4K run absorbs. The
 * submit is made where a
 * draw begins, before anything of it is staged: a submit closes the stage
 * chain, and the constants a draw binds after its targets are offsets into
 * it (the vertex constants' reuse sees the new submit and stages them again).
 * A host may switch it in a run. RSX_SUBMIT_IDLE=1: only while the GPU has
 * run everything submitted -- n is then the least a submit carries (as good
 * there, at twice the submits). */
int g_eng_submit_every = -1;
static int s_submit_idle = -1;
static void eng_submit_early(void)
{
    if (g_eng_submit_every < 0) {
        const char* e = getenv("RSX_SUBMIT_EVERY");
        g_eng_submit_every = e ? atoi(e) : 256;
    }
    if (s_submit_idle < 0) s_submit_idle = getenv("RSX_SUBMIT_IDLE") ? 1 : 0;
    if (g_eng_submit_every <= 0 || s_rec_count < (u32)g_eng_submit_every) return;
    if (s_submit_idle && ((s_rec_count & 7u) || !fence_done(s_fence_value))) return;
    eng_submit(0, 0);
}

static void eng_bind_targets(void* user, const u32* surfaces, u32 count, u32 depth)
{
    (void)user;
    eng_submit_early();
    if (count > RSX_BE_MAX_COLOR_TARGETS) count = RSX_BE_MAX_COLOR_TARGETS;
    for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS; i++)
        s_pending.rt[i] = (i < count) ? surfaces[i] : 0;
    s_pending.nrt = count;
    s_pending.depth = depth;
}
static void eng_bind_pipeline(void* user, u32 pipeline) { (void)user; s_pending.pipeline = pipeline; }

/* The vertex constants are 512 rows and a few of the engine's own after them,
 * 8 KiB into write-combined memory for nearly every draw; most programs read
 * a few dozen rows. Of the block, what the draw's program reads is written
 * (EngPipeline.vs_blocks); the rest of it is never read. A later draw takes
 * the same block (reuse_vs_constants) only if what its program reads is
 * there. RSX_VS_PART=0: all of it every time. */
static u32 s_vs_cb_blocks, s_vs_cb_more;
static int s_vs_part = -1;
static u32 eng_vs_need(void)
{
    if (s_vs_part < 0) { const char* e = getenv("RSX_VS_PART"); s_vs_part = !(e && e[0] == '0'); }
    const u32 p = s_pending.pipeline;
    return s_vs_part && p && p <= s_pipe_count ? s_pipe[p - 1].vs_blocks : ENG_VS_BLOCKS_ALL;
}
static void eng_bind_vs_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    const u32 rows = 512u * 16u, step = ENG_VS_BLOCK * 16u;
    /* (a program that did not find its rows in the block before this one:
     * what both read, so that the next of either finds its own) */
    u32 need = eng_vs_need() | (s_vs_cb_seq == s_submit_seq ? s_vs_cb_more : 0u);
    if (bytes < rows) need = ENG_VS_BLOCKS_ALL;
    s_vs_cb_more = 0;
    if (need == ENG_VS_BLOCKS_ALL) {
        if (!eng_stage_copy(data, bytes, &s_pending.vs_cb_off)) bytes = 0;
    } else if (eng_stage_reserve(bytes, &s_pending.vs_cb_off)) {
        u8* dst = eng_stage_ptr(s_pending.vs_cb_off);
        for (u32 b = 0; b < 16u;) {
            if (!((need >> b) & 1u)) { b++; continue; }
            u32 e = b + 1u;
            while (e < 16u && ((need >> e) & 1u)) e++;
            memcpy(dst + b * step, (const u8*)data + b * step, (size_t)(e - b) * step);
            b = e;
        }
        if (bytes > rows) memcpy(dst + rows, (const u8*)data + rows, bytes - rows);
    } else bytes = 0;
    s_vs_cb_blocks = need;
    s_pending.vs_cb_bytes = bytes;
    s_vs_cb_seq = s_submit_seq;        /* read after the copy: it may have submitted */
    s_vs_cb_off = s_pending.vs_cb_off;
    s_vs_cb_bytes = bytes;
}
static int eng_reuse_vs_constants(void* user)
{
    (void)user;
    if (s_vs_cb_seq != s_submit_seq || !s_vs_cb_bytes) return 0;
    if (eng_vs_need() & ~s_vs_cb_blocks) { s_vs_cb_more = s_vs_cb_blocks; return 0; }
    s_pending.vs_cb_off = s_vs_cb_off;
    s_pending.vs_cb_bytes = s_vs_cb_bytes;
    return 1;
}
extern int g_rsx_motion_on;   /* rsx_draw_engine.c */
extern int g_rsx_view_draw;
static void eng_bind_vs_constants_prev(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!eng_stage_copy(data, bytes, &s_pending.vsp_off)) bytes = 0;
    s_pending.vsp_bytes = bytes;
}
static void eng_bind_ps_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!eng_stage_copy(data, bytes, &s_pending.ps_cb_off)) bytes = 0;
    s_pending.ps_cb_bytes = bytes;
}
static void eng_bind_textures(void* user, const u32* textures, const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    memset(s_pending.tex, 0, sizeof s_pending.tex);
    memset(s_pending.samp, 0xFF, sizeof s_pending.samp);   /* -1 */
    mask &= (1u << RSX_BE_MAX_TEXTURES) - 1u;
    for (unsigned long u; mask; mask &= mask - 1u) {
        _BitScanForward(&u, mask);
        s_pending.tex[u]  = textures[u];
        s_pending.samp[u] = eng_sampler_slot(&samplers[u], eng_aniso_tex(textures[u]));
    }
}
static void eng_bind_vertex_textures(void* user, const u32* textures, const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    memset(s_pending.vtex, 0, sizeof s_pending.vtex);
    memset(s_pending.vsamp, 0xFF, sizeof s_pending.vsamp);
    mask &= (1u << RSX_BE_MAX_VERTEX_TEXTURES) - 1u;
    for (unsigned long u; mask; mask &= mask - 1u) {
        _BitScanForward(&u, mask);
        s_pending.vtex[u]  = textures[u];
        s_pending.vsamp[u] = eng_sampler_slot(&samplers[u], 0);
    }
}
/* Viewport and scissor are kept in guest pixels; eng_vp_sc scales them for
 * the target the draw lands in. */
static void eng_set_viewport(void* user, float x, float y, float w, float h)
{ (void)user; s_pending.vp[0] = x; s_pending.vp[1] = y; s_pending.vp[2] = w; s_pending.vp[3] = h; }
static void eng_set_scissor(void* user, u32 x, u32 y, u32 w, u32 h)
{ (void)user; s_pending.sc[0] = x; s_pending.sc[1] = y; s_pending.sc[2] = w; s_pending.sc[3] = h; }
static void eng_set_stencil_ref(void* user, u32 ref) { (void)user; s_pending.stencil_ref = ref; }

static void eng_draw(void* user, rsx_topology topology, const void* vertices, u32 vertex_count,
                     u32 stride, const u32* indices, u32 index_count)
{
    /* The last frame's constants bound for this draw (eng_bind_vs_constants_prev) are
     * this draw's alone: taken off s_pending before any way out, so that a draw left
     * out here does not hand its last-frame transform to the next one. */
    const u32 vsp_bytes = s_pending.vsp_bytes;
    (void)user;
    s_pending.vsp_bytes = 0;
    if (!vertex_count || !stride) return;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    u32 vb_off = 0, ib_off = 0;
    if (!eng_stage_copy(vertices, vertex_count * stride, &vb_off)) return;
    if (indices && index_count && !eng_stage_copy(indices, index_count * (u32)sizeof(u32), &ib_off)) return;
    EngRecord* r = eng_rec_new();
    *r = s_pending;
    r->vsp_bytes = vsp_bytes;
    r->kind = ENG_REC_DRAW; r->topology = topology; r->vbuf = 0;
    r->vb_off = vb_off; r->stride = stride; r->vertex_count = vertex_count;
    r->ib_off = ib_off; r->index_count = indices ? index_count : 0;
    r->vis = s_vis_cur;
    r->view = (u8)g_rsx_view_draw;
}
static void eng_draw_buffer(void* user, rsx_topology topology, u32 buffer, u32 vb_off,
                            u32 vertex_count, u32 stride, u32 ib_off, u32 index_count)
{
    const u32 vsp_bytes = s_pending.vsp_bytes;   /* this draw's alone (eng_draw) */
    (void)user;
    s_pending.vsp_bytes = 0;
    if (!vertex_count || !stride || !buffer || buffer > s_buf_count || !s_buf[buffer - 1]) return;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    EngRecord* r = eng_rec_new();
    *r = s_pending;
    r->vsp_bytes = vsp_bytes;
    r->kind = ENG_REC_DRAW; r->topology = topology; r->vbuf = buffer;
    r->vb_off = vb_off; r->stride = stride; r->vertex_count = vertex_count;
    r->ib_off = ib_off; r->index_count = index_count;
    r->vis = s_vis_cur;
    r->view = (u8)g_rsx_view_draw;
}

static void eng_clear_color(void* user, u32 surface, const float rgba[4])
{
    (void)user;
    s_clear_argb = ((u32)(rgba[3] * 255.0f + 0.5f) << 24) | ((u32)(rgba[0] * 255.0f + 0.5f) << 16) |
                   ((u32)(rgba[1] * 255.0f + 0.5f) <<  8) |  (u32)(rgba[2] * 255.0f + 0.5f);
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    EngRecord* r = eng_rec_new();
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_CLEAR_COLOR; r->rt[0] = surface; r->nrt = 1;
    memcpy(r->clear_rgba, rgba, sizeof r->clear_rgba);
}
static void eng_clear_depth_stencil(void* user, u32 depth, u32 flags, float depth_value, u8 stencil)
{
    (void)user;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    EngRecord* r = eng_rec_new();
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_CLEAR_DS; r->depth = depth; r->clear_flags = flags;
    r->clear_depth = depth_value; r->clear_stencil = stencil;
}
static void eng_clear_depth_stencil_rect(void* user, u32 depth, u32 flags, float depth_value, u8 stencil,
                                         u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    if (!w || !h) return;
    if (s_rec_count >= ENG_MAX_RECORDS) { s_dropped++; return; }
    if (eng_obj_scaled(depth)) sc_rect(&x, &y, &w, &h);
    EngRecord* r = eng_rec_new();
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_CLEAR_DS_RECT; r->depth = depth; r->clear_flags = flags;
    r->clear_depth = depth_value; r->clear_stencil = stencil;
    r->clear_rect[0] = x; r->clear_rect[1] = y; r->clear_rect[2] = w; r->clear_rect[3] = h;
}

/* ---- encoding -------------------------------------------------------------- */

static D3D12_RESOURCE_BARRIER s_bar[32]; static u32 s_nbar;
static void bar_flush(void)
{
    if (s_nbar) { CALL(s_list, ResourceBarrier, s_nbar, s_bar); s_gt_bar_calls++; s_gt_bars += s_nbar; s_nbar = 0; }
}
static void res_transition(ID3D12Resource* res, D3D12_RESOURCE_STATES* state, D3D12_RESOURCE_STATES to)
{
    if (*state == to) return;
    if (s_nbar == 32) bar_flush();
    D3D12_RESOURCE_BARRIER* b = &s_bar[s_nbar++];
    memset(b, 0, sizeof *b);
    b->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b->Transition.pResource = res;
    b->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b->Transition.StateBefore = *state;
    b->Transition.StateAfter = to;
    *state = to;
}
static void obj_transition(u32 handle, D3D12_RESOURCE_STATES to)
{
    EngObj* o = eng_owner(handle);
    if (o) res_transition(o->res, &o->state, to);
}

/* What the open list has bound, so a run of similar draws rebinds little. */
static ID3D12PipelineState* s_cur_pso; static int s_cur_helper_rs;
static u32 s_cur_rt[RSX_BE_MAX_COLOR_TARGETS], s_cur_nrt, s_cur_depth; static int s_cur_targets_valid;
static D3D_PRIMITIVE_TOPOLOGY s_cur_topo;
/* The rest of it, for the draws and the snapshot-copy draws alike: what
 * either sets is kept here, so the other skips it when it is the same.
 * Everything that binds outside the two clears s_cur_targets_valid (helper
 * passes, root signature switches, a new list), and the next of them then
 * forgets all of it (eng_bound_check): every byte 0xFF, which no state it
 * sets has. s_cur_nrt is the count of a draw's colour targets, or one of
 * these: a copy draw's snapshot (s_cur_rt[0]), or something else. */
/* Bumped by every new command list: a caller that took descriptor tables
 * can tell whether a flush started another list under it. */
static u32 s_list_gen;
#define ENG_NRT_COPY  0xFFFFFFFEu
#define ENG_NRT_OTHER 0xFFFFFFFFu
static struct {
    D3D12_VIEWPORT vp; D3D12_RECT sc; u32 sref;
    D3D12_VERTEX_BUFFER_VIEW vbv; D3D12_INDEX_BUFFER_VIEW ibv;
    D3D12_GPU_VIRTUAL_ADDRESS cb0, cb4;
    UINT64 t1, t2, t3, t5;
} s_bound;
static int s_bound_ok;
/* Descriptor tables of the open list, by content: a draw with the same
 * textures as one before it -- every other one, between the copy draws --
 * takes that one's table instead of copying the descriptors again. Direct
 * mapped; `gen` is the list's. The vertex units' tables (all null, mostly)
 * are apart from the fragment units'. RSX_TABLE_REUSE=0: only the last one. */
typedef struct { u32 gen; D3D12_GPU_DESCRIPTOR_HANDLE gpu; SIZE_T src[RSX_BE_MAX_TEXTURES]; } EngSrvTab;
#define ENG_SRV_TABS 256u
static EngSrvTab s_srv_tab[ENG_SRV_TABS], s_vsrv_tab[16];
static int s_tab_reuse = -1;
typedef struct { int slots[ENG_SRV_TABLE]; D3D12_GPU_DESCRIPTOR_HANDLE gpu; } EngSmpTable;
static EngSmpTable s_smp_tab[ENG_SMP_PER_SLOT / ENG_SRV_TABLE]; static u32 s_smp_ntab, s_smp_last;
static ID3D12Resource* s_zero_cb;            /* bound where a draw stages no constants */
static D3D12_RESOURCE_STATES s_offscreen_state = D3D12_RESOURCE_STATE_RENDER_TARGET;

static void eng_reset_bind_state(void)
{
    s_cur_pso = NULL; s_cur_helper_rs = 0; s_cur_targets_valid = 0;
    s_cur_topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    s_smp_ntab = s_smp_last = 0;
    s_srv_used = s_smp_used = 0; s_q_used = 0;
}

static const char* pass_kind_name(int k)
{
    static const char* const n[] = { "draws", "clear colour", "clear depth", "copy", "depth resolve", "uploads" };
    return k >= 0 && k < 6 ? n[k] : "?";
}
static void eng_pass_collect(u32 slot, int report)
{
    enum { N = 256 };
    static struct { u8 kind, nrt; u16 w, h; u32 fmt; double ms; u64 n, draws; } st[N];
    static u32 nst;
    if (s_pheap && s_pass_n[slot]) {
        const u32 base = slot * (ENG_PASS_MAX + 1u), np = s_pass_n[slot];
        u64* p = NULL; D3D12_RANGE rg = { base * 8u, (base + np + 1u) * 8u };
        if (SUCCEEDED(CALL(s_pread, Map, 0, &rg, (void**)&p))) {
            for (u32 i = 0; i < np; i++) {
                const u64 a = p[base + i], b = p[base + i + 1];
                const double ms = b > a ? (double)(b - a) * 1000.0 / (double)s_ts_freq : 0.0;
                const EngPassDesc* d = &s_pass[slot][i];
                u32 k;
                for (k = 0; k < nst; k++)
                    if (st[k].kind == d->kind && st[k].w == d->w && st[k].h == d->h && st[k].fmt == d->fmt && st[k].nrt == d->nrt) break;
                if (k == nst) { if (nst == N) continue; nst++; st[k].kind = d->kind; st[k].w = d->w; st[k].h = d->h; st[k].fmt = d->fmt; st[k].nrt = d->nrt; st[k].ms = 0; st[k].n = st[k].draws = 0; }
                st[k].ms += ms; st[k].n++; st[k].draws += d->draws;
            }
            D3D12_RANGE wr = {0, 0}; CALL(s_pread, Unmap, 0, &wr);
        }
        s_pass_n[slot] = 0;
    }
    if (report && nst) {
        double tot = 0; for (u32 k = 0; k < nst; k++) tot += st[k].ms;
        fprintf(stderr, "[gpu-pass] %.1f ms of passes in 5 s; the largest:\n", tot);
        for (int shown = 0; shown < 12; shown++) {
            int best = -1;
            for (u32 k = 0; k < nst; k++) if (st[k].n && (best < 0 || st[k].ms > st[best].ms)) best = (int)k;
            if (best < 0 || st[best].ms <= 0) break;
            fprintf(stderr, "[gpu-pass]   %5.1f%% %8.1f ms  %-13s %4ux%-4u fmt %3u x%u  %6llu passes, %7llu draws\n",
                    tot > 0 ? 100.0 * st[best].ms / tot : 0.0, st[best].ms, pass_kind_name(st[best].kind),
                    st[best].w, st[best].h, st[best].fmt, st[best].nrt,
                    (unsigned long long)st[best].n, (unsigned long long)st[best].draws);
            st[best].n = 0;   /* shown */
        }
        nst = 0;
    }
}

static void eng_gpu_time_collect(u32 slot)
{
    static double busy_ms, wait_ms, other_ms, queue_ms; static unsigned n, n_wait, n_other;
    static LARGE_INTEGER last; LARGE_INTEGER qf, now;
    if (!s_tsread || !s_ts_slot[slot].fence) return;
    QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&now);
    u64* p = NULL; D3D12_RANGE rg = { slot * 16u, slot * 16u + 16u };
    if (SUCCEEDED(CALL(s_tsread, Map, 0, &rg, (void**)&p))) {
        const u64 t0 = p[slot * 2], t1 = p[slot * 2 + 1];
        D3D12_RANGE wr = {0, 0}; CALL(s_tsread, Unmap, 0, &wr);
        const double gpu_ms = t1 > t0 ? (double)(t1 - t0) * 1000.0 / (double)s_ts_freq : 0.0;
        /* Where the GPU clock was when the CPU executed the list: one
         * calibration a submit is cheap next to the submit itself. */
        u64 g_now = 0, c_now = 0;
        if (SUCCEEDED(CALL(s_queue, GetClockCalibration, &g_now, &c_now))) {
            const double cpu_ago_ms = (double)((long long)c_now - s_ts_slot[slot].cpu_exec.QuadPart) * 1000.0 / (double)qf.QuadPart;
            const double gpu_ago_ms = (double)((long long)g_now - (long long)t0) * 1000.0 / (double)s_ts_freq;
            const double q = cpu_ago_ms - gpu_ago_ms;   /* exec -> GPU start */
            if (tr_on() && s_ts_slot[slot].tr) {
                EngTrSub* ts = &s_trs[s_ts_slot[slot].tr - 1];
                const double c = (double)(long long)c_now * 1000.0 / (double)qf.QuadPart;
                ts->gpu0 = c - gpu_ago_ms; ts->gpu1 = c - (double)((long long)g_now - (long long)t1) * 1000.0 / (double)s_ts_freq;
            }
            if (q > 0 && q < 1000) queue_ms += q;
        }
        busy_ms += gpu_ms; n++;
        eng_pass_collect(slot, 0);
        if (s_ts_slot[slot].kind) { wait_ms += gpu_ms; n_wait++; } else { other_ms += gpu_ms; n_other++; }
    }
    s_ts_slot[slot].fence = 0;
    if (!last.QuadPart) last = now;
    const double secs = (double)(now.QuadPart - last.QuadPart) / (double)qf.QuadPart;
    if (secs >= 5.0) {
        fprintf(stderr, "[gpu-time] %.0f submits/s, GPU busy %.1f ms/s; waited-on submits %.0f/s, %.2f ms GPU each; others %.0f/s, %.2f ms each; exec->GPU start %.2f ms mean\n",
                n / secs, busy_ms / secs, n_wait / secs, n_wait ? wait_ms / n_wait : 0.0,
                n_other / secs, n_other ? other_ms / n_other : 0.0, n ? queue_ms / n : 0.0);
        fprintf(stderr, "[gpu-time] per second: %.0f draws, %.0f PSO changes, %.0f ResourceBarrier calls (%.0f transitions), %.0f occlusion queries, %.0f texture uploads\n",
                s_gt_draws / secs, s_gt_pso / secs, s_gt_bar_calls / secs, s_gt_bars / secs, s_gt_queries / secs, s_gt_copies / secs);
        fprintf(stderr, "[gpu-time] own-target snapshots: %.0f/s brought up to date by %.0f copy draws/s, %.0f/s copied whole\n",
                s_snap_incr_n / secs, s_snap_copy_draws / secs, s_snap_full_n / secs);
        s_snap_incr_n = s_snap_full_n = s_snap_copy_draws = 0;
        s_gt_draws = s_gt_pso = s_gt_bar_calls = s_gt_bars = s_gt_queries = s_gt_copies = 0;
        eng_pass_collect(slot, 1);
        busy_ms = wait_ms = other_ms = queue_ms = 0; n = n_wait = n_other = 0; last = now;
    }
}

static void eng_list_begin(void)
{
    s_list_gen++;
    eng_gpu_time_collect(s_slot);
    CALL0(s_alloc[s_slot], Reset);
    CALL(s_list, Reset, s_alloc[s_slot], NULL);
    s_list_open = 1;
    if (s_tsheap) CALL(s_list, EndQuery, s_tsheap, D3D12_QUERY_TYPE_TIMESTAMP, s_slot * 2u);
    ID3D12DescriptorHeap* heaps[2] = { s_srv_gpu, s_smp_gpu[s_slot] };
    CALL(s_list, SetDescriptorHeaps, 2, heaps);
    CALL(s_list, SetGraphicsRootSignature, s_rootsig);
    eng_reset_bind_state();
}

static void eng_use_main_rootsig(void)
{
    if (!s_cur_helper_rs) return;
    CALL(s_list, SetGraphicsRootSignature, s_rootsig);
    s_cur_helper_rs = 0; s_cur_pso = NULL; s_cur_targets_valid = 0;
}
static void eng_use_helper_rootsig(void)
{
    if (s_cur_helper_rs) return;
    CALL(s_list, SetGraphicsRootSignature, s_helper_rootsig);
    s_cur_helper_rs = 1; s_cur_pso = NULL; s_cur_targets_valid = 0;
}
/* The next helper pass's b0: n of ENG_HELPER_CONSTANTS floats. */
static void eng_helper_constants(const float* v, u32 n)
{
    eng_use_helper_rootsig();
    CALL(s_list, SetGraphicsRoot32BitConstants, 1, n, v, 0);
}

/* The list's descriptor rings ran dry mid-frame: submit what is encoded,
 * wait, and continue on the same slot with fresh rings. */
static u64 eng_submit_list(u64 batch_fence);
static void eng_hard_flush(void)
{
    fence_wait(eng_submit_list(0));
    /* The queries of the partial list, synchronously. */
    if (s_q_used && s_qread) {
        D3D12_RANGE rg = { (SIZE_T)s_slot * ENG_QUERIES_PER_SLOT * 8u, ((SIZE_T)s_slot * ENG_QUERIES_PER_SLOT + s_q_used) * 8u };
        u64* p = NULL;
        if (SUCCEEDED(CALL(s_qread, Map, 0, &rg, (void**)&p))) {
            for (u32 i = 0; i < s_q_used; i++)
                InterlockedExchangeAdd64((volatile LONG64*)&s_vis_count[s_q_vis[i] & ENG_Q_INDEX],
                                         (LONG64)eng_q_count(s_q_vis[i], p[s_slot * ENG_QUERIES_PER_SLOT + i]));
            D3D12_RANGE wr = {0, 0}; CALL(s_qread, Unmap, 0, &wr);
        }
    }
    static unsigned n = 0;
    if (n++ < 8) fprintf(stderr, "[rsx engine/d3d12] descriptor ring full: mid-frame flush (#%u)\n", n);
    eng_list_begin();
}

static D3D12_GPU_DESCRIPTOR_HANDLE eng_srv_table(const D3D12_CPU_DESCRIPTOR_HANDLE* src, u32 n)
{
    if (s_srv_used + n > ENG_SRV_PER_SLOT) { eng_hard_flush(); }
    const u32 base = s_slot * ENG_SRV_PER_SLOT + s_srv_used;
    s_srv_used += n;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = cpu_handle(s_srv_gpu, s_srv_step, base);
    UINT dst_size = n;
    CALL(s_dev, CopyDescriptors, 1, &dst, &dst_size, n, src, NULL, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return gpu_handle(s_srv_gpu, s_srv_step, base);
}

/* The table of these n descriptors: one made before in this list, or a new
 * one. tab has 2^bits entries. */
static D3D12_GPU_DESCRIPTOR_HANDLE eng_srv_table_of(const D3D12_CPU_DESCRIPTOR_HANDLE* src, u32 n, EngSrvTab* tab, u32 bits)
{
    u64 h = 0;
    for (u32 i = 0; i < n; i++) h = (h ^ (u64)src[i].ptr) * 0x9E3779B97F4A7C15ull;
    EngSrvTab* t = &tab[h >> (64u - bits)];
    if (t->gen == s_list_gen && memcmp(t->src, src, n * sizeof src[0]) == 0) return t->gpu;
    const D3D12_GPU_DESCRIPTOR_HANDLE g = eng_srv_table(src, n);   /* (may start another list) */
    t->gen = s_list_gen; t->gpu = g;
    memcpy(t->src, src, n * sizeof src[0]);
    return g;
}
/* A draw's fragment units' table, and its vertex units'. */
static D3D12_GPU_DESCRIPTOR_HANDLE eng_ps_table(const D3D12_CPU_DESCRIPTOR_HANDLE* src)
{
    if (s_tab_reuse < 0) { const char* e = getenv("RSX_TABLE_REUSE"); s_tab_reuse = !(e && e[0] == '0'); }
    if (!s_tab_reuse) return eng_srv_table_of(src, RSX_BE_MAX_TEXTURES, s_srv_tab, 1);
    return eng_srv_table_of(src, RSX_BE_MAX_TEXTURES, s_srv_tab, 8);
}
static D3D12_GPU_DESCRIPTOR_HANDLE eng_vs_table(const D3D12_CPU_DESCRIPTOR_HANDLE* src)
{
    return eng_srv_table_of(src, RSX_BE_MAX_VERTEX_TEXTURES, s_vsrv_tab, 4);
}

static D3D12_GPU_DESCRIPTOR_HANDLE eng_smp_table(const int* slots)
{
    if (s_smp_last < s_smp_ntab && memcmp(s_smp_tab[s_smp_last].slots, slots, sizeof(int) * ENG_SRV_TABLE) == 0)
        return s_smp_tab[s_smp_last].gpu;
    for (u32 i = 0; i < s_smp_ntab; i++)
        if (memcmp(s_smp_tab[i].slots, slots, sizeof(int) * ENG_SRV_TABLE) == 0) { s_smp_last = i; return s_smp_tab[i].gpu; }
    if (s_smp_used + ENG_SRV_TABLE > ENG_SMP_PER_SLOT) { eng_hard_flush(); }
    const u32 base = s_smp_used;
    s_smp_used += ENG_SRV_TABLE;
    D3D12_CPU_DESCRIPTOR_HANDLE src[ENG_SRV_TABLE];
    for (u32 i = 0; i < ENG_SRV_TABLE; i++) src[i] = cpu_handle(s_smp_cpu, s_smp_step, slots[i] >= 0 ? (u32)slots[i] + 1 : 0);
    D3D12_CPU_DESCRIPTOR_HANDLE dst = cpu_handle(s_smp_gpu[s_slot], s_smp_step, base);
    UINT dst_size = ENG_SRV_TABLE;
    CALL(s_dev, CopyDescriptors, 1, &dst, &dst_size, ENG_SRV_TABLE, src, NULL, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    s_smp_last = s_smp_ntab;
    EngSmpTable* t = &s_smp_tab[s_smp_ntab++];
    memcpy(t->slots, slots, sizeof t->slots);
    t->gpu = gpu_handle(s_smp_gpu[s_slot], s_smp_step, base);
    return t->gpu;
}

/* The next helper pass's t1..t3 (the null texture otherwise). */
static D3D12_CPU_DESCRIPTOR_HANDLE s_helper_tex[ENG_HELPER_SRVS]; static int s_helper_tex_set[ENG_HELPER_SRVS];
static void eng_helper_tex(u32 unit, D3D12_CPU_DESCRIPTOR_HANDLE srv)
{
    if (unit && unit < ENG_HELPER_SRVS) { s_helper_tex[unit] = srv; s_helper_tex_set[unit] = 1; }
}
static void eng_helper_t1(D3D12_CPU_DESCRIPTOR_HANDLE srv) { eng_helper_tex(1, srv); }

/* A helper pass over a whole colour target: dst bound, src sampled at t0. */
/* The source drawn over a w x h target; or, with at (rsx_present_layout's
 * viewport and rectangle), over that viewport and only within that rectangle. */
static void eng_fullscreen_pass_at(ID3D12PipelineState* pso, D3D12_CPU_DESCRIPTOR_HANDLE rtv, u32 w, u32 h,
                                   D3D12_CPU_DESCRIPTOR_HANDLE src_srv, const float* at_vp, const int* at_rect)
{
    eng_use_helper_rootsig();
    CALL(s_list, OMSetRenderTargets, 1, &rtv, FALSE, NULL);
    D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)w, (LONG)h };
    if (at_vp && at_rect) {
        vp.TopLeftX = at_vp[0]; vp.TopLeftY = at_vp[1]; vp.Width = at_vp[2]; vp.Height = at_vp[3];
        sc.left = at_rect[0]; sc.top = at_rect[1]; sc.right = at_rect[0] + at_rect[2]; sc.bottom = at_rect[1] + at_rect[3];
    }
    CALL(s_list, RSSetViewports, 1, &vp);
    CALL(s_list, RSSetScissorRects, 1, &sc);
    CALL(s_list, SetPipelineState, pso);
    CALL(s_list, IASetPrimitiveTopology, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s_cur_topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    D3D12_CPU_DESCRIPTOR_HANDLE tex[ENG_HELPER_SRVS];
    tex[0] = src_srv;
    for (u32 u = 1; u < ENG_HELPER_SRVS; u++) {
        tex[u] = s_helper_tex_set[u] ? s_helper_tex[u] : obj_srv(0);
        s_helper_tex_set[u] = 0;
    }
    CALL(s_list, SetGraphicsRootDescriptorTable, 0, eng_srv_table(tex, ENG_HELPER_SRVS));
    CALL(s_list, DrawInstanced, 3, 1, 0, 0);
    s_cur_pso = NULL; s_cur_targets_valid = 0;
}

static void eng_fullscreen_pass(ID3D12PipelineState* pso, D3D12_CPU_DESCRIPTOR_HANDLE rtv, u32 w, u32 h,
                                D3D12_CPU_DESCRIPTOR_HANDLE src_srv)
{
    eng_fullscreen_pass_at(pso, rtv, w, h, src_srv, NULL, NULL);
}

/* A record's viewport and scissor (guest pixels) for a target of tw x th
 * host pixels, scaled if the target is. Empty ones cover the target. */
static void eng_vp_sc(const EngRecord* r, float f, u32 tw, u32 th, D3D12_VIEWPORT* vp, D3D12_RECT* sc)
{
    vp->TopLeftX = r->vp[0] * f; vp->TopLeftY = r->vp[1] * f;
    vp->Width = r->vp[2] * f;    vp->Height = r->vp[3] * f;
    vp->MinDepth = 0.0f; vp->MaxDepth = 1.0f;
    if (vp->Width <= 0.0f || vp->Height <= 0.0f) { vp->TopLeftX = vp->TopLeftY = 0.0f; vp->Width = (float)tw; vp->Height = (float)th; }
    /* Cover the fractional gap from rounding a scaled surface up to whole
     * pixels. Preserve offset and oversized viewports (they affect projection). */
    if (vp->TopLeftX == 0.0f && vp->Width > (float)tw - 1.0f && vp->Width < (float)tw)
        vp->Width = (float)tw;
    if (vp->TopLeftY == 0.0f && vp->Height > (float)th - 1.0f && vp->Height < (float)th)
        vp->Height = (float)th;
    u32 x = r->sc[0], y = r->sc[1], w = r->sc[2], h = r->sc[3];
    if (w && h && f != 1.0f) {
        const u32 x0 = (u32)((float)x * f + 0.5f), y0 = (u32)((float)y * f + 0.5f);
        const u32 x1 = (u32)((float)(x + w) * f + 0.5f), y1 = (u32)((float)(y + h) * f + 0.5f);
        x = x0; y = y0; w = x1 - x0; h = y1 - y0;
    }
    if (w && h) { sc->left = (LONG)x; sc->top = (LONG)y; sc->right = (LONG)(x + w); sc->bottom = (LONG)(y + h); }
    else { sc->left = 0; sc->top = 0; sc->right = (LONG)tw; sc->bottom = (LONG)th; }
    /* A scissor completely outside the target becomes an empty rectangle. */
    if (sc->left > (LONG)tw) sc->left = (LONG)tw;
    if (sc->top > (LONG)th) sc->top = (LONG)th;
    if (sc->right > (LONG)tw) sc->right = (LONG)tw;
    if (sc->bottom > (LONG)th) sc->bottom = (LONG)th;
}

static ID3D12PipelineState* eng_pso_for(u32 pipeline, int cls, int unscaled);   /* below */

/* Where a draw's vertices and indices are: in a buffer of their own or
 * staged. vleft: the bytes from its first vertex to the end of what holds
 * them. */
static int eng_draw_buffers(const EngRecord* r, D3D12_GPU_VIRTUAL_ADDRESS* vb, D3D12_GPU_VIRTUAL_ADDRESS* ib, u32* vleft)
{
    if (r->vbuf) {
        const u32 b = r->vbuf - 1;
        if (!s_buf[b]) return 0;
        const D3D12_GPU_VIRTUAL_ADDRESS va = s_buf_page[b] ? s_vpage[s_buf_page[b] - 1].va + s_buf_off[b]
                                                           : CALL0(s_buf[b], GetGPUVirtualAddress);
        const u32 bytes = s_buf_bytes[b];
        *vb = va + r->vb_off; *ib = va + r->ib_off;
        *vleft = r->vb_off < bytes ? bytes - r->vb_off : 0;
        return 1;
    }
    const EngStage* s = eng_stage_at(r->vb_off);
    const EngStage* si = r->index_count ? eng_stage_at(r->ib_off) : s;
    if (!s || !si) return 0;
    *vb = s->va + (r->vb_off - s->base); *ib = si->va + (r->ib_off - si->base);
    *vleft = r->vertex_count * r->stride;   /* what eng_draw staged */
    return 1;
}

/* A draw's staged constants, or the zeroes where it staged none. */
static D3D12_GPU_VIRTUAL_ADDRESS s_zero_va;
static D3D12_GPU_VIRTUAL_ADDRESS eng_cb_va(u32 off, u32 bytes)
{
    const EngStage* s = bytes ? eng_stage_at(off) : NULL;
    return s ? s->va + (off - s->base) : s_zero_va;
}

/* Before anything is bound for a draw or a copy draw. RSX_D3D12_REBIND=1
 * sets everything every time. */
static void eng_bound_check(void)
{
    static int rebind = -1;
    if (rebind < 0) rebind = getenv("RSX_D3D12_REBIND") ? 1 : 0;
    if (s_bound_ok && s_cur_targets_valid && !rebind) return;
    memset(&s_bound, 0xFF, sizeof s_bound);
    s_bound_ok = 1;
}
static void eng_bind_pso_topo(ID3D12PipelineState* pso, rsx_topology topology)
{
    if (pso != s_cur_pso) { CALL(s_list, SetPipelineState, pso); s_cur_pso = pso; s_gt_pso++; }
    const D3D_PRIMITIVE_TOPOLOGY topo = topo_d3d(topology);
    if (topo != s_cur_topo) { CALL(s_list, IASetPrimitiveTopology, topo); s_cur_topo = topo; }
}
static void eng_bind_vp_sc(const D3D12_VIEWPORT* vp, const D3D12_RECT* sc)
{
    if (memcmp(vp, &s_bound.vp, sizeof *vp)) { CALL(s_list, RSSetViewports, 1, vp); s_bound.vp = *vp; }
    if (memcmp(sc, &s_bound.sc, sizeof *sc)) { CALL(s_list, RSSetScissorRects, 1, sc); s_bound.sc = *sc; }
}
static void eng_bind_geometry(const EngRecord* r, D3D12_GPU_VIRTUAL_ADDRESS vb_va, D3D12_GPU_VIRTUAL_ADDRESS ib_va, u32 vleft)
{
    D3D12_VERTEX_BUFFER_VIEW vbv = { vb_va, vleft, r->stride };
    if (vbv.SizeInBytes > (u64)r->vertex_count * r->stride && !r->index_count) vbv.SizeInBytes = r->vertex_count * r->stride;
    if (memcmp(&vbv, &s_bound.vbv, sizeof vbv)) { CALL(s_list, IASetVertexBuffers, 0, 1, &vbv); s_bound.vbv = vbv; }
    if (r->index_count) {
        D3D12_INDEX_BUFFER_VIEW ibv = { ib_va, r->index_count * 4u, DXGI_FORMAT_R32_UINT };
        if (memcmp(&ibv, &s_bound.ibv, sizeof ibv)) { CALL(s_list, IASetIndexBuffer, &ibv); s_bound.ibv = ibv; }
    }
}
static void eng_bind_cb0(D3D12_GPU_VIRTUAL_ADDRESS va)
{
    if (va != s_bound.cb0) { CALL(s_list, SetGraphicsRootConstantBufferView, 0, va); s_bound.cb0 = va; }
}
static void eng_bind_table(u32 param, UINT64* have, D3D12_GPU_DESCRIPTOR_HANDLE t)
{
    if (t.ptr != *have) { CALL(s_list, SetGraphicsRootDescriptorTable, param, t); *have = t.ptr; }
}

static void eng_encode_upload(const EngRecord* r)
{
    EngObj* o = eng_owner(r->depth);
    const EngStage* stage = eng_stage_at(r->up_off);
    if (!o || !stage) return;
    res_transition(o->res, &o->state, D3D12_RESOURCE_STATE_COPY_DEST);
    bar_flush();
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    dst.pResource = o->res; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = r->up_sub;
    src.pResource = stage->res; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset = r->up_off - stage->base;
    src.PlacedFootprint.Footprint.Format = o->fmt;
    u32 w = r->up_w, h = r->up_h;
    if (o->fmt == DXGI_FORMAT_BC1_UNORM || o->fmt == DXGI_FORMAT_BC2_UNORM || o->fmt == DXGI_FORMAT_BC3_UNORM) {
        w = (w + 3u) & ~3u; h = (h + 3u) & ~3u;
    }
    src.PlacedFootprint.Footprint.Width = w;
    src.PlacedFootprint.Footprint.Height = h;
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = r->up_pitch;
    eng_check_copy(src.PlacedFootprint.Offset, r->up_pitch, "texture upload");
    CALL(s_list, CopyTextureRegion, &dst, 0, 0, 0, &src, NULL);
    s_gt_copies++;
}

/* Nothing submitted is running, and no list is open that names anything: for
 * what makes resources again. Records not yet submitted are still waiting,
 * except with the encoder thread, which may have encoded some already:
 * then they are submitted first. */
static void eng_enc_settle(void);
static void eng_gpu_idle(void)
{
    eng_enc_settle();
    fence_wait(fence_signal());
}

/* ---- MSAA ----------------------------------------------------------------------
 *
 * RSX_AA=msaa2|msaa4|msaa8 (the Graphics Settings page's Anti-Aliasing). A
 * pass is drawn multisampled when it has a real depth target and every
 * attachment is a full-size target (guest 960x540 or more): the 3D scene,
 * not the post-process chain or the UI. Its attachments get multisampled
 * twins at that first pass (EngObj.ms); every read of a target -- a texture,
 * a snapshot, a copy, the present, a readback -- still reads the
 * single-sampled resource, which the twin is resolved into (only the region
 * its draws touched) before anything reads it: when a pass reads it as a
 * texture, before any other record touches it, at a readback and in the list
 * of a present. (It was at the end of every list: a frame in eight parts then
 * resolved a 4K target eight times that nothing read in between.
 * RSX_MS_CARRY=0 does so.)
 * Depth is not resolved: the depth-to-colour copies read a twin's first
 * sample (ps_depth_ms). A pass without depth into a target with a twin
 * draws single-sampled and marks the twin stale; the next 3D pass refreshes
 * it from the resolved one. Occlusion counts are divided by the samples. */
static u32 s_ms_n = 1;          /* samples in use: 1, 2, 4, 8 */
static ID3D12GraphicsCommandList1* s_list1;   /* ResolveSubresourceRegion */
static u32 s_ms_open[64]; static u32 s_ms_open_n;   /* twins with draws not yet resolved */
static int eng_ms_want(void)
{
    const int m = rsx_aa_mode();
    if (s_up_mode >= RSX_UPSCALE_TAA) return 1;   /* a temporal upscaler is the anti-aliasing */
    return m == 2 || m == 4 || m == 8 ? m : 1;
}
static int eng_ms_format_ok(DXGI_FORMAT f, u32 n)
{
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q = {0};
    q.Format = f; q.SampleCount = n;
    return SUCCEEDED(CALL(s_dev, CheckFeatureSupport, D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof q)) && q.NumQualityLevels > 0;
}
static int eng_ms_ok(const EngObj* o)
{
    if (s_ms_n < 2 || !o || o->retired || !o->res) return 0;
    if (o->kind != OBJ_COLOR && o->kind != OBJ_DEPTH) return 0;
    if (o->gw < 960 || o->gh < 540) return 0;
    static struct { DXGI_FORMAT f; u32 n; int ok; } cache[16]; static u32 nc;
    const DXGI_FORMAT f = o->kind == OBJ_DEPTH ? ENG_DEPTH_FMT : o->fmt;
    for (u32 i = 0; i < nc; i++) if (cache[i].f == f && cache[i].n == s_ms_n) return cache[i].ok;
    const int ok = eng_ms_format_ok(f, s_ms_n);
    if (nc < 16) { cache[nc].f = f; cache[nc].n = s_ms_n; cache[nc].ok = ok; nc++; }
    return ok;
}
/* The twin and its views. A colour twin starts stale (refreshed from the
 * resolved target), a depth twin cleared, before its first pass. */
static int eng_ms_make(u32 h)
{
    EngObj* o = eng_obj(h);
    if (!o) return 0;
    if (o->ms) return 1;
    const int depth = o->kind == OBJ_DEPTH;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = o->w; td.Height = o->h; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = depth ? ENG_DEPTH_RES_FMT : o->fmt; td.SampleDesc.Count = s_ms_n;
    td.Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {0};
    cv.Format = depth ? ENG_DEPTH_FMT : o->fmt;
    if (depth) cv.DepthStencil.Depth = 1.0f;
    const D3D12_RESOURCE_STATES st = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (FAILED(CALL(s_dev, CreateCommittedResource, &hp, D3D12_HEAP_FLAG_NONE, &td, st, &cv,
                    &IID_ID3D12Resource, (void**)&o->ms))) {
        static int n = 0;
        if (n < 4 && ++n) fprintf(stderr, "[rsx engine/d3d12] MSAA x%u target %ux%u failed\n", s_ms_n, o->w, o->h);
        o->ms = NULL;
        return 0;
    }
    o->ms_state = st;
    if (depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dd = {0};
        dd.Format = ENG_DEPTH_FMT; dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
        CALL(s_dev, CreateDepthStencilView, o->ms, &dd, obj_dsv_ms(h));
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
        sd.Format = ENG_DEPTH_SRV_FMT; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        CALL(s_dev, CreateShaderResourceView, o->ms, &sd, obj_srv_ms(h));
    } else {
        D3D12_RENDER_TARGET_VIEW_DESC rd = {0};
        rd.Format = o->fmt; rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        CALL(s_dev, CreateRenderTargetView, o->ms, &rd, obj_rtv_ms(h));
        /* Read by the snapshot copy draws (eng_encode_copy_draw). */
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
        sd.Format = o->fmt; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        CALL(s_dev, CreateShaderResourceView, o->ms, &sd, obj_srv_ms(h));
    }
    o->ms_dirty = 0; o->ms_stale = 1;
    return 1;
}
/* The twin's draws into the single-sampled target: the region they touched. */
static void eng_ms_resolve(u32 h)
{
    EngObj* o = eng_obj(h);
    if (!o || !o->ms || !o->ms_dirty || o->kind != OBJ_COLOR) { if (o) o->ms_dirty = 0; return; }
    u32 x0 = o->ms_x0, y0 = o->ms_y0, x1 = o->ms_x1 < o->w ? o->ms_x1 : o->w, y1 = o->ms_y1 < o->h ? o->ms_y1 : o->h;
    o->ms_dirty = 0;
    if (x0 >= x1 || y0 >= y1) return;
    res_transition(o->ms, &o->ms_state, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    res_transition(o->res, &o->state, D3D12_RESOURCE_STATE_RESOLVE_DEST);
    bar_flush();
    if (!s_list1) CALL(s_list, QueryInterface, &IID_ID3D12GraphicsCommandList1, (void**)&s_list1);
    if (s_list1 && (x0 || y0 || x1 < o->w || y1 < o->h)) {
        D3D12_RECT rc = { (LONG)x0, (LONG)y0, (LONG)x1, (LONG)y1 };
        CALL(s_list1, ResolveSubresourceRegion, o->res, 0, x0, y0, o->ms, 0, &rc, o->fmt, D3D12_RESOLVE_MODE_AVERAGE);
    } else {
        CALL(s_list, ResolveSubresource, o->res, 0, o->ms, 0, o->fmt);
    }
}
static void eng_ms_resolve_all(void)
{
    for (u32 i = 0; i < s_ms_open_n; i++) eng_ms_resolve(s_ms_open[i]);
    s_ms_open_n = 0;
}
static void eng_ms_touch(u32 h, const D3D12_RECT* sc)
{
    EngObj* o = eng_obj(h);
    if (!o || !o->ms) return;
    const u32 x0 = sc->left > 0 ? (u32)sc->left : 0, y0 = sc->top > 0 ? (u32)sc->top : 0;
    const u32 x1 = (u32)sc->right, y1 = (u32)sc->bottom;
    if (!o->ms_dirty) {
        o->ms_x0 = x0; o->ms_y0 = y0; o->ms_x1 = x1; o->ms_y1 = y1; o->ms_dirty = 1;
        u32 k = 0;
        while (k < s_ms_open_n && s_ms_open[k] != h) k++;
        if (k == s_ms_open_n) { if (s_ms_open_n < 64) s_ms_open[s_ms_open_n++] = h; else eng_ms_resolve(h); }
    } else {
        if (x0 < o->ms_x0) o->ms_x0 = x0;
        if (y0 < o->ms_y0) o->ms_y0 = y0;
        if (x1 > o->ms_x1) o->ms_x1 = x1;
        if (y1 > o->ms_y1) o->ms_y1 = y1;
    }
}
/* A stale colour twin is drawn over with its resolved target (a blit per
 * format and sample count); a stale depth twin cleared. */
static ID3D12PipelineState* eng_ms_refresh_pso(DXGI_FORMAT f)
{
    static struct { DXGI_FORMAT f; u32 n; ID3D12PipelineState* pso; } cache[16]; static u32 nc;
    for (u32 i = 0; i < nc; i++) if (cache[i].f == f && cache[i].n == s_ms_n) return cache[i].pso;
    if (!s_helper_vs_blob || !s_helper_blit_blob) return NULL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_helper_rootsig;
    pd.VS.pShaderBytecode = CALL0(s_helper_vs_blob, GetBufferPointer); pd.VS.BytecodeLength = CALL0(s_helper_vs_blob, GetBufferSize);
    pd.PS.pShaderBytecode = CALL0(s_helper_blit_blob, GetBufferPointer); pd.PS.BytecodeLength = CALL0(s_helper_blit_blob, GetBufferSize);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = f;
    pd.SampleDesc.Count = s_ms_n;
    ID3D12PipelineState* pso = NULL;
    if (FAILED(CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&pso))) pso = NULL;
    if (nc < 16) { cache[nc].f = f; cache[nc].n = s_ms_n; cache[nc].pso = pso; nc++; }
    return pso;
}
static void eng_ms_refresh(u32 h)
{
    EngObj* o = eng_obj(h);
    if (!o || !o->ms || !o->ms_stale) return;
    o->ms_stale = 0;
    if (o->kind == OBJ_DEPTH) {
        res_transition(o->ms, &o->ms_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        bar_flush();
        CALL(s_list, ClearDepthStencilView, obj_dsv_ms(h), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, NULL);
        return;
    }
    ID3D12PipelineState* pso = eng_ms_refresh_pso(o->fmt);
    if (!pso) return;
    res_transition(o->res, &o->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    res_transition(o->ms, &o->ms_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bar_flush();
    eng_fullscreen_pass(pso, obj_rtv_ms(h), o->w, o->h, obj_srv(h));
}
/* A depth target with a twin is two to clear, and a title clears its stencil
 * before every shadow it draws: at 4K those clears were a seventh of an
 * explosion's GPU time, half of them of the single-sampled one, which the 3D
 * passes do not use. Its clear waits (EngObj.zc_flags) until a single-sampled
 * pass, a depth copy or a texture unit is about to. RSX_MS_LAZY_CLEAR=0: both
 * at once. */
int g_rsx_ms_lazy_clear = -1;   /* a host may switch it in a run */
static void eng_ms_clear_due(u32 h)
{
    EngObj* o = eng_obj(h);
    if (!o || !o->zc_flags) return;
    const u32 f = o->zc_flags;
    o->zc_flags = 0;
    if (!o->res || !o->has_dsv) return;
    res_transition(o->res, &o->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    bar_flush();
    CALL(s_list, ClearDepthStencilView, obj_dsv(h), (D3D12_CLEAR_FLAGS)f, o->zc_depth, o->zc_stencil, 0, NULL);
}
/* A single-sampled pass bound to a depth target whose twin has the 3D
 * passes' depth -- Drakengard 3 draws a 640x360 pass against its 1280x720
 * depth -- gets the twin's first sample in the target first (depth only:
 * the stencil the target has stays). */
static void eng_ms_depth_sync(u32 h)
{
    EngObj* o = eng_obj(h);
    if (!o || !o->ms || !o->ms_znewer || !s_zcopy_ms_pso) return;
    eng_ms_clear_due(h);   /* (its stencil stays) */
    o->ms_znewer = 0;
    res_transition(o->ms, &o->ms_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    res_transition(o->res, &o->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    bar_flush();
    eng_use_helper_rootsig();
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = obj_dsv(h);
    CALL(s_list, OMSetRenderTargets, 0, NULL, FALSE, &dsv);
    D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)o->w, (float)o->h, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)o->w, (LONG)o->h };
    CALL(s_list, RSSetViewports, 1, &vp);
    CALL(s_list, RSSetScissorRects, 1, &sc);
    CALL(s_list, SetPipelineState, s_zcopy_ms_pso);
    CALL(s_list, IASetPrimitiveTopology, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s_cur_topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    const D3D12_CPU_DESCRIPTOR_HANDLE srv[2] = { obj_srv_ms(h), obj_srv(0) };   /* the helper table is two wide */
    CALL(s_list, SetGraphicsRootDescriptorTable, 0, eng_srv_table(srv, 2));
    CALL(s_list, DrawInstanced, 3, 1, 0, 0);
    s_cur_pso = NULL; s_cur_targets_valid = 0;
}

/* ---- the HDR plane (RSX_HDR) -------------------------------------------------
 * A host-only target the size of the frame a highlight-plane pipeline
 * (EngPipeline.hdr_plane: a title's own composite, through
 * RSX_FP_OVERRIDE_DIR) draws into, at its second target, while HDR is on:
 * per pixel, packed in R32G32 uint (rsx_draw_backend.hdr_plane_packed), the
 * pixel's HDR colour (RGB9E5) and the 8-bit colour it wrote to the frame.
 * The HDR present pass reads it for the frame it was drawn beside
 * (s_plane_surface) and shows the HDR colour of the pixels that still show
 * what the plane says. RSX_HDR_HIGHLIGHTS=0 leaves it out. */
static ID3D12Resource* s_plane; static D3D12_RESOURCE_STATES s_plane_state;
static u32 s_plane_w, s_plane_h, s_plane_surface;
static ID3D12DescriptorHeap* s_plane_rtv; static ID3D12DescriptorHeap* s_plane_srv;
/* The plane at w x h (made or made again), for the frame `surface`; 0 if it cannot be. */
static int eng_hdr_plane_ready(u32 surface, u32 w, u32 h)
{
    if (!s_plane_rtv) s_plane_rtv = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, 0);
    if (!s_plane_srv) s_plane_srv = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, 0);
    if (!s_plane_rtv || !s_plane_srv) return 0;
    if (!s_plane || s_plane_w != w || s_plane_h != h) {
        /* A new size (rare): the old one may still be named by the open list
         * or one in flight; released once the submit after it has run. */
        static ID3D12Resource* dead; static u64 dead_fence;
        if (dead) { fence_wait(dead_fence); RELEASE(dead); }
        if (s_plane) { dead = s_plane; dead_fence = s_eb->fence; s_plane = NULL; }
        D3D12_CLEAR_VALUE cv = {0}; cv.Format = DXGI_FORMAT_R32G32_UINT;
        s_plane = make_texture(DXGI_FORMAT_R32G32_UINT, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                               D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
        if (!s_plane) return 0;
        s_plane_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        s_plane_w = w; s_plane_h = h;
        CALL(s_dev, CreateRenderTargetView, s_plane, NULL, cpu_handle(s_plane_rtv, s_rtv_step, 0));
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
        sd.Format = DXGI_FORMAT_R32G32_UINT; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
        CALL(s_dev, CreateShaderResourceView, s_plane, &sd, cpu_handle(s_plane_srv, s_srv_step, 0));
        fprintf(stderr, "[rsx engine/d3d12] HDR: plane %ux%u\n", w, h);
    }
    s_plane_surface = surface;
    return 1;
}
/* The pipeline's build with the plane as its second target. */
static ID3D12PipelineState* eng_pso_plane(u32 pipeline, int cls)
{
    if (!pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->vs || !p->hdr_plane || p->failedh[cls]) return NULL;
    if (p->psoh[cls]) return p->psoh[cls];
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
    pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
    pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                             : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                        : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    if (pd.NumRenderTargets != 1) return NULL;
    pd.NumRenderTargets = 2;
    pd.RTVFormats[1] = DXGI_FORMAT_R32G32_UINT;
    pd.BlendState.RenderTarget[1] = pd.BlendState.RenderTarget[0];
    pd.BlendState.RenderTarget[1].BlendEnable = FALSE;
    pd.BlendState.RenderTarget[1].LogicOpEnable = FALSE;
    pd.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.BlendState.IndependentBlendEnable = TRUE;
    ID3D12PipelineState* pso = NULL;
    const HRESULT hr = eng_create_pso(&pd, &pso);
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (p->psoh[cls]) RELEASE(pso);
    else if (FAILED(hr)) {
        fprintf(stderr, "[rsx engine/d3d12] HDR: highlight-plane pipeline state failed: 0x%08lX (pipeline %u)\n", (long)hr, pipeline);
        p->failedh[cls] = 1;
    }
    else p->psoh[cls] = pso;
    ReleaseSRWLockExclusive(&s_pipe_lock);
    return p->psoh[cls];
}

static ID3D12PipelineState* eng_pso_ms(u32 pipeline, int cls)
{
    if (!pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->vs || p->failedms[cls]) return NULL;
    if (p->psoms[cls]) return p->psoms[cls];
    /* As eng_pso. A sample count that changed meanwhile (eng_ms_apply, which
     * drops these) makes the build stale: dropped, not published. */
    const u32 n = s_ms_n;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
    pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
    pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                             : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                        : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.SampleDesc.Count = n; pd.SampleDesc.Quality = 0;
    pd.RasterizerState.MultisampleEnable = TRUE;
    ID3D12PipelineState* pso = NULL;
    const HRESULT hr = eng_create_pso(&pd, &pso);
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (p->psoms[cls] || n != s_ms_n) RELEASE(pso);
    else if (FAILED(hr)) {
        static int nf = 0;
        if (nf < 16 && ++nf) fprintf(stderr, "[rsx engine/d3d12] MSAA x%u pipeline state failed: 0x%08lX (pipeline %u class %d)\n",
                               n, (long)hr, pipeline, cls);
        p->failedms[cls] = 1;
    }
    else p->psoms[cls] = pso;
    ReleaseSRWLockExclusive(&s_pipe_lock);
    return p->psoms[cls];
}
/* A new sample count (or off): the twins and the MSAA builds dropped; twins
 * are made again at their next MSAA pass. Lists are drained first. */
static void eng_ms_apply(int want)
{
    eng_gpu_idle();
    for (u32 i = 0; i < s_obj_count; i++) {
        EngObj* o = &s_obj[i];
        RELEASE(o->ms);
        o->ms_dirty = o->ms_stale = o->ms_znewer = 0;
        o->zc_flags = 0;   /* (a setting changed: the frame's own clear comes again) */
    }
    s_ms_open_n = 0;
    AcquireSRWLockExclusive(&s_pipe_lock);
    for (u32 i = 0; i < s_pipe_count; i++)
        for (int c = 0; c < 3; c++) {
            RELEASE(s_pipe[i].psoms[c]); s_pipe[i].failedms[c] = 0;
            RELEASE(s_pipe[i].copy_pso_ms[c]); s_pipe[i].copy_failed_ms[c] = 0;
        }
    ReleaseSRWLockExclusive(&s_pipe_lock);
    u32 n = (u32)want;
    while (n > 1 && !(eng_ms_format_ok(DXGI_FORMAT_R8G8B8A8_UNORM, n) && eng_ms_format_ok(DXGI_FORMAT_R16G16B16A16_FLOAT, n) &&
                      eng_ms_format_ok(ENG_DEPTH_FMT, n))) n >>= 1;
    s_ms_n = n ? n : 1;
    RELEASE(s_snap_copy_ms_ps);
    if (s_ms_n > 1) {
        char src[512];
        const int len = snprintf(src, sizeof src, kSnapCopyMsHLSL, s_ms_n, s_ms_n, s_ms_n);
        s_snap_copy_ms_ps = eng_compile(src, (u32)len, "main", "ps_5_0", "snapshot copy ps (msaa)");
    }
    fprintf(stderr, "[RSX d3d12] MSAA %s\n", s_ms_n > 1 ? (s_ms_n == 2 ? "x2" : s_ms_n == 4 ? "x4" : "x8") : "off");
}

/* ---- object motion ----------------------------------------------------------------
 *
 * The motion made from depth and the view (eng_temporal_inputs) is the
 * camera's: a character running in front of it would be told to have moved
 * with the ground behind. So each opaque draw of the view whose vertex
 * constants changed since the last frame (the draw engine hands those over:
 * bind_vs_constants_prev) is drawn again, right after itself, into a target
 * of its own (s_om_obj, RGBA32F, the scene's size) with the scene's depth
 * bound for testing only: by a build of its pipeline whose vertex shader is
 * the title's vertex program twice -- once as it is, once with every constant
 * read from the last frame's -- and whose pixel shader writes the difference
 * of the two positions in UV with the pixel's depth. Bones, a moving prop and
 * the camera are all in the constants, so nothing about the title's programs
 * needs to be known. The motion pass then takes a pixel's own motion where its
 * depth is still the scene's there (not hidden since, not an alpha-tested
 * hole) and the camera's elsewhere.
 *
 * The build is made on the copy pipelines' thread; until it is ready the
 * draw has the camera's motion. */
static u32 s_om_obj;
static u32 s_om_frame;                 /* the present number + 1 of its last clear */

/* The vertex program's text with a second run of it on the last frame's
 * constants (vp_p, at b2): rsx_cur and rsx_prev, and a main that passes on
 * both positions. NULL if the text is not of the decompiler's shape. */
static char* eng_vel_vs_text(const char* vs)
{
    static const char kOff[] = "    float4 vp_posoffset;\n";
    static const char kMain[] = "VSOutput main(VSInput input) {\n";
    static const char kPrevCb[] = "};\ncbuffer VPPrev : register(b2) { float4 vp_p[512]; };\n";
    static const char kCur[] = "VSOutput rsx_cur(VSInput input) {\n";
    static const char kPrev[] = "#define vp_c vp_p\nVSOutput rsx_prev(VSInput input) {\n";
    static const char kTail[] =
        "#undef vp_c\n"
        "struct VelOutput { float4 pos:SV_Position; float4 cur:TEXCOORD0; float4 prev:TEXCOORD1; };\n"
        "VelOutput main(VSInput input) {\n"
        "    VSOutput a = rsx_cur(input); VSOutput b = rsx_prev(input);\n"
        "    VelOutput v; v.pos = a.pos; v.cur = a.pos; v.prev = b.pos; return v;\n"
        "}\n";
    const char* off = strstr(vs, kOff);
    const char* cb_end = off ? strstr(off, "};\n") : NULL;
    const char* mn = strstr(vs, kMain);
    if (!cb_end || !mn || mn < cb_end || strstr(mn + 1, kMain)) return NULL;
    const char* body = mn + sizeof kMain - 1;
    const size_t body_len = strlen(body);
    const size_t n = (size_t)(cb_end - vs) + sizeof kPrevCb + (size_t)(mn - (cb_end + 3)) + sizeof kCur + body_len +
                     sizeof kPrev + body_len + sizeof kTail + 8;
    char* out = (char*)malloc(n);
    if (!out) return NULL;
    char* w = out;
    memcpy(w, vs, (size_t)(cb_end - vs)); w += cb_end - vs;
    memcpy(w, kPrevCb, sizeof kPrevCb - 1); w += sizeof kPrevCb - 1;
    memcpy(w, cb_end + 3, (size_t)(mn - (cb_end + 3))); w += mn - (cb_end + 3);
    memcpy(w, kCur, sizeof kCur - 1); w += sizeof kCur - 1;
    memcpy(w, body, body_len); w += body_len;
    memcpy(w, kPrev, sizeof kPrev - 1); w += sizeof kPrev - 1;
    memcpy(w, body, body_len); w += body_len;
    memcpy(w, kTail, sizeof kTail); /* with its 0 */
    return out;
}

static ID3D12PipelineState* eng_vel_pso_build(u32 pipeline, int cls)
{
    if (!s_vel_ps || !pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->vs_text || p->vel_failed[cls]) return NULL;
    if (p->vel_pso[cls]) return p->vel_pso[cls];
    char* text = eng_vel_vs_text(p->vs_text);
    ID3DBlob* vs = text ? eng_shader(text, 0, "vpv") : NULL;
    free(text);
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = E_FAIL;
    if (vs) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
        pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
        pd.VS.pShaderBytecode = CALL0(vs, GetBufferPointer); pd.VS.BytecodeLength = CALL0(vs, GetBufferSize);
        pd.PS.pShaderBytecode = CALL0(s_vel_ps, GetBufferPointer); pd.PS.BytecodeLength = CALL0(s_vel_ps, GetBufferSize);
        pd.NumRenderTargets = 1;
        for (u32 r = 0; r < 8; r++) pd.RTVFormats[r] = DXGI_FORMAT_UNKNOWN;
        pd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        memset(&pd.BlendState, 0, sizeof pd.BlendState);
        D3D12_RENDER_TARGET_BLEND_DESC* b = &pd.BlendState.RenderTarget[0];
        b->SrcBlend = D3D12_BLEND_ONE; b->DestBlend = D3D12_BLEND_ZERO; b->BlendOp = D3D12_BLEND_OP_ADD;
        b->SrcBlendAlpha = D3D12_BLEND_ONE; b->DestBlendAlpha = D3D12_BLEND_ZERO; b->BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b->LogicOp = D3D12_LOGIC_OP_NOOP;
        b->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        /* against the depth the draw itself just wrote: where it is in front */
        memset(&pd.DepthStencilState, 0, sizeof pd.DepthStencilState);
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        const D3D12_DEPTH_STENCILOP_DESC keep = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                                  D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS };
        pd.DepthStencilState.FrontFace = keep; pd.DepthStencilState.BackFace = keep;
        pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                                 : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                            : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        hr = CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&pso);
    }
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (p->vel_pso[cls]) { RELEASE(pso); pso = p->vel_pso[cls]; }
    else if (FAILED(hr) || !pso) {
        static int n = 0;
        if (n < 8 && ++n) fprintf(stderr, "[rsx engine/d3d12] object motion: no build for pipeline %u (0x%08lX)\n", pipeline, (long)hr);
        p->vel_failed[cls] = 1; pso = NULL;
    } else p->vel_pso[cls] = pso;
    ReleaseSRWLockExclusive(&s_pipe_lock);
    return pso;
}
/* As the copy pipelines: built on a thread of its own, asked for once. */
static SRWLOCK s_vel_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_vel_cv = CONDITION_VARIABLE_INIT;
static struct { u32 pipeline; int cls; } s_vel_req[512];
static u32 s_vel_head, s_vel_tail;
static int s_vel_thread_started;
static DWORD WINAPI eng_vel_pso_worker(LPVOID arg)
{
    (void)arg;
    for (;;) {
        AcquireSRWLockExclusive(&s_vel_lock);
        while (s_vel_head == s_vel_tail) SleepConditionVariableSRW(&s_vel_cv, &s_vel_lock, INFINITE, 0);
        const u32 i = s_vel_head++ % 512u;
        const u32 pl = s_vel_req[i].pipeline; const int cls = s_vel_req[i].cls;
        ReleaseSRWLockExclusive(&s_vel_lock);
        eng_vel_pso_build(pl, cls);
    }
    return 0;
}
static ID3D12PipelineState* eng_vel_pso(u32 pipeline, int cls)
{
    if (!s_vel_ps || !pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (p->vel_pso[cls]) return p->vel_pso[cls];
    if (!p->vs_text || p->vel_failed[cls]) return NULL;
    static int async = -1;
    if (async < 0) { const char* e = getenv("RSX_ASYNC_SHADERS"); async = !(e && e[0] == '0'); }
    if (!async) return eng_vel_pso_build(pipeline, cls);
    if (p->vel_asked[cls]) return NULL;
    p->vel_asked[cls] = 1;
    AcquireSRWLockExclusive(&s_vel_lock);
    if (!s_vel_thread_started) {
        HANDLE th = CreateThread(NULL, 1u << 20, eng_vel_pso_worker, NULL, 0, NULL);
        if (th) { SetThreadDescription(th, L"rsx motion pipelines"); CloseHandle(th); s_vel_thread_started = 1; }
    }
    if (s_vel_thread_started && s_vel_tail - s_vel_head < 512u) {
        const u32 i = s_vel_tail++ % 512u;
        s_vel_req[i].pipeline = pipeline; s_vel_req[i].cls = cls;
        WakeConditionVariable(&s_vel_cv);
    } else p->vel_asked[cls] = 0;
    ReleaseSRWLockExclusive(&s_vel_lock);
    return NULL;
}

/* ---- two sizes: the composite and the upscale ---------------------------------
 * (see "two sizes" at the top) */

static u32 eng_up_target(int i, u32 w, u32 h);   /* below */

/* FSR 1.0's constants as ffx_fsr1.h's FsrEasuCon and FsrRcasCon make them:
 * ec for EASU from iw x ih to uw x uh, rc for RCAS (RSX_FSR_SHARPNESS). */
static void eng_fsr1_constants(u32 iwu, u32 ihu, u32 uw, u32 uh, float ec[16], float rc[16])
{
    static float sharp = -1.0f;   /* stops of less sharpening */
    if (sharp < 0.0f) {
        const char* e = getenv("RSX_FSR_SHARPNESS");
        sharp = e && *e ? (float)atof(e) : 0.25f;
        if (!(sharp >= 0.0f && sharp <= 2.0f)) sharp = 0.25f;
    }
    const float iw = (float)iwu, ih = (float)ihu;
    const float e[16] = { iw / (float)uw, ih / (float)uh, 0.5f * iw / (float)uw - 0.5f, 0.5f * ih / (float)uh - 0.5f,
                          1.0f / iw, 1.0f / ih, 1.0f / iw, -1.0f / ih,
                          -1.0f / iw, 2.0f / ih, 1.0f / iw, 2.0f / ih,
                          0.0f, 4.0f / ih, 0.0f, 0.0f };
    memcpy(ec, e, sizeof e);
    memset(rc, 0, 16 * sizeof(float));
    rc[0] = (float)pow(2.0, -(double)sharp);
}

/* The depth target the scene is drawn against: the last one a draw that
 * writes depth into a full-size colour target used. s_zdraws: such draws
 * since that target was last cleared. A title may clear it before its
 * composite (Unreal Engine 3 does, between its world and its foreground
 * groups), so under a temporal upscaler the depth is copied to an R32_FLOAT
 * target of the scene's size (s_up_z_obj) when it is about to be cleared and
 * again, if more was drawn since, at the composite: the copy that the most
 * draws went into is the scene's. s_zkept: that copy's draws; 0 none yet
 * this frame. */
static u32 s_scene_depth;
static u32 s_zdraws, s_zkept;
static u32 s_zpipe;                       /* the pipeline of the last draw noted */
static u32 s_up_z_obj;
static void eng_scene_depth_keep(void);   /* below */
static u32 s_present_no;                  /* presents so far */
/* RSX_DEPTH_NOTE_LOG=<present>: from that present on, each change of the
 * scene's depth target and each copy kept of it (200 lines of each). */
static int eng_depth_note_log(void)
{
    static int lg = -1; static u32 from;
    if (lg < 0) { const char* e = getenv("RSX_DEPTH_NOTE_LOG"); lg = e ? 1 : 0; from = e ? (u32)atoi(e) : 0; }
    return lg && s_present_no >= from;
}
static void eng_scene_depth_note(const EngRecord* r, u32 depth)
{
    { static u32 n;
      if (depth != s_scene_depth && eng_depth_note_log() && n++ < 200) {
          const EngObj* z = eng_owner(depth); const EngObj* c = eng_owner(r->rt[0]);
          fprintf(stderr, "[depth-note] present %u: depth %u (%ux%u guest %ux%u) from a draw into %u (%ux%u guest %ux%u fmt %d) pipeline %u, "
                          "viewport %.0f %.0f %.0f %.0f; the last had %u draws\n",
                  s_present_no, depth, z ? z->w : 0, z ? z->h : 0, z ? z->gw : 0, z ? z->gh : 0, r->rt[0], c ? c->w : 0, c ? c->h : 0,
                  c ? c->gw : 0, c ? c->gh : 0, c ? (int)c->fmt : 0, r->pipeline,
                  (double)r->vp[0], (double)r->vp[1], (double)r->vp[2], (double)r->vp[3], s_zdraws); } }
    if (depth != s_scene_depth) s_zdraws = 0;
    s_scene_depth = depth;
    s_zdraws++;
    s_zpipe = r->pipeline;
}

/* Whether a display buffer's first draw of the frame with every channel
 * enabled is the title's composite of its scene: unblended, without depth,
 * and reading another colour target of the buffer's size. */
static int eng_is_composite(const EngRecord* r, const EngObj* d0, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd)
{
    if (pd->BlendState.RenderTarget[0].BlendEnable || pd->DepthStencilState.DepthEnable) return 0;
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        const EngObj* o = eng_owner(r->tex[u]);
        if (o && o != d0 && o->kind == OBJ_COLOR && o->gw == d0->gw && o->gh == d0->gh) return 1;
    }
    return 0;
}

/* ---- temporal -------------------------------------------------------------------
 *
 * From RSX_UPSCALE=taa on, the scene is drawn with a sub-pixel offset that
 * changes every frame (g_rsx_jitter, added by the draw engine to the draws of
 * the title's view), and the frame is made from many of them: this frame's
 * scene, its depth, each pixel's motion, and the result so far. The title
 * renders no motion, so eng_motion makes the camera's from the depth and the
 * view-projection matrices of this frame and the last (rsx_view_frame).
 *
 * s_jit_px: the offset of the frame being drawn, in scene pixels (x right, y
 * down: the picture is moved by that much). The sequence is Halton(2, 3), as
 * long as FSR asks for: 8 x (frame / scene)^2. */
u32 rsx_view_frame(float view_proj[16], float translation[3], float xf[8]);   /* rsx_draw_engine.c */
extern float g_rsx_jitter[2];
static float s_jit_px[2];
static u32 s_jit_index;
static double s_view_last[16], s_xf_last[8];   /* the last upscaled frame's view */
static u32 s_view_last_frame;                  /* and its present number + 1; 0 none */
static u32 s_mv_obj;                           /* this frame's motion, R16G16_FLOAT, the scene's size */
static u32 s_hist_obj[2]; static int s_hist_at; static u32 s_hist_frame;   /* eng_taa's results, RGBA16F */

static float eng_halton(u32 i, u32 base)
{
    float f = 1.0f, r = 0.0f;
    while (i) { f /= (float)base; r += f * (float)(i % base); i /= base; }
    return r;
}
/* The next frame's offset: after each present. */
static void eng_jitter_next(void)
{
    if (s_up_mode < RSX_UPSCALE_TAA || !s_split) {
        s_jit_px[0] = s_jit_px[1] = 0.0f; g_rsx_jitter[0] = g_rsx_jitter[1] = 0.0f;
        return;
    }
    const float ratio = s_out_scale / s_scale;
    u32 phases = (u32)(8.0f * ratio * ratio + 0.5f);
    if (phases < 8) phases = 8;
    s_jit_index = (s_jit_index + 1u) % phases;
    s_jit_px[0] = eng_halton(s_jit_index + 1u, 2) - 0.5f;
    s_jit_px[1] = eng_halton(s_jit_index + 1u, 3) - 0.5f;
    static int off = -1;   /* RSX_JITTER=0: the offsets left out (to tell their part in a fault) */
    if (off < 0) { const char* e = getenv("RSX_JITTER"); off = e && e[0] == '0'; }
    if (off) s_jit_px[0] = s_jit_px[1] = 0.0f;
    const float rw = (float)sc_dim(s_width), rh = (float)sc_dim(s_height);
    g_rsx_jitter[0] = 2.0f * s_jit_px[0] / rw;
    g_rsx_jitter[1] = -2.0f * s_jit_px[1] / rh;
}

/* 4x4, row-major, column vectors (r = m * v). */
static void m4_mul(const double a[16], const double b[16], double out[16])
{
    double r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            double v = 0.0;
            for (int k = 0; k < 4; k++) v += a[i * 4 + k] * b[k * 4 + j];
            r[i * 4 + j] = v;
        }
    memcpy(out, r, sizeof r);
}
static int m4_inverse(const double m[16], double out[16])
{
    double a[4][8];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) { a[i][j] = m[i * 4 + j]; a[i][4 + j] = i == j ? 1.0 : 0.0; }
    for (int c = 0; c < 4; c++) {
        int piv = c;
        for (int r = c + 1; r < 4; r++) if (fabs(a[r][c]) > fabs(a[piv][c])) piv = r;
        if (fabs(a[piv][c]) < 1e-300) return 0;
        if (piv != c) for (int j = 0; j < 8; j++) { const double t = a[c][j]; a[c][j] = a[piv][j]; a[piv][j] = t; }
        const double d = 1.0 / a[c][c];
        for (int j = 0; j < 8; j++) a[c][j] *= d;
        for (int r = 0; r < 4; r++) {
            if (r == c) continue;
            const double f = a[r][c];
            if (f != 0.0) for (int j = 0; j < 8; j++) a[r][j] -= f * a[c][j];
        }
    }
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) out[i * 4 + j] = a[i][4 + j];
    return 1;
}

/* A target of the temporal passes: an object with no guest size (as the FXAA
 * one), made or made again at w x h. */
static u32 eng_temporal_target_ex(u32* slot, DXGI_FORMAT fmt, u32 w, u32 h, int uav)
{
    EngObj* o = eng_obj(*slot);
    if (o && o->w == w && o->h == h && o->fmt == fmt && !o->has_rtv == !!uav) return *slot;
    if (o) eng_obj_release(NULL, *slot);
    *slot = 0;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = fmt;
    /* uav: one a vendor's library writes (unordered access), read after */
    ID3D12Resource* t = uav ? make_texture(fmt, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL)
                            : make_texture(fmt, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                           D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
    const u32 handle = eng_obj_add(t, OBJ_COLOR, fmt, w, h, 1, 1,
                                   uav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (!handle) return 0;
    s_obj[handle - 1].gw = s_obj[handle - 1].gh = 0;
    eng_write_srv(handle, t, fmt, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    if (!uav) {
        CALL(s_dev, CreateRenderTargetView, t, NULL, obj_rtv(handle));
        s_obj[handle - 1].has_rtv = 1;
    }
    *slot = handle;
    return handle;
}
static u32 eng_temporal_target(u32* slot, DXGI_FORMAT fmt, u32 w, u32 h)
{
    return eng_temporal_target_ex(slot, fmt, w, h, 0);
}

/* The scene's depth into its copy, if more draws went into it than into the
 * copy kept so far this frame (see s_scene_depth): for a temporal upscaler,
 * and for ReShade (eng_reshade_depth). */
static void eng_scene_depth_keep(void)
{
    if (((s_up_mode < RSX_UPSCALE_TAA || !s_split) && !(eng_reshade_on() && g_rsx_reshade_depth)) || !s_depth_pso || s_zdraws <= s_zkept) return;
    EngObj* z = eng_owner(s_scene_depth);
    const u32 rw = sc_dim(s_width), rh = sc_dim(s_height);
    if (!z || !z->has_dsv || z->w < rw || z->h < rh) return;
    const u32 zc = eng_temporal_target(&s_up_z_obj, DXGI_FORMAT_R32_FLOAT, rw, rh);
    EngObj* zo = eng_obj(zc);
    z = eng_owner(s_scene_depth);
    if (!zo || !z) return;
    /* MSAA (no upscaler is on with it): the passes drew into the twin, whose
     * first sample is taken. */
    const int twin = z->ms && z->ms_znewer && !z->ms_stale && s_depth_ms_pso;
    if (twin) res_transition(z->ms, &z->ms_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    else {
        if (z->zc_flags) eng_ms_clear_due((u32)(z - s_obj) + 1);
        obj_transition(s_scene_depth, ENG_SHADER_READ);
    }
    res_transition(zo->res, &zo->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bar_flush();
    if (twin) eng_fullscreen_pass(s_depth_ms_pso, obj_rtv(zc), rw, rh, obj_srv_ms((u32)(z - s_obj) + 1));
    else eng_fullscreen_pass(s_depth_pso, obj_rtv(zc), rw, rh, obj_srv(s_scene_depth));
    { static u32 n;
      const EngObj* zl = eng_owner(s_scene_depth);
      if (zl && eng_depth_note_log() && n++ < 200)
          fprintf(stderr, "[depth-keep] present %u: depth %u (%ux%u guest %ux%u) kept with %u draws (the copy before had %u)\n",
                  s_present_no, s_scene_depth, zl->w, zl->h, zl->gw, zl->gh, s_zdraws, s_zkept); }
    s_zkept = s_zdraws;
}

/* ---- ReShade (RSX_RESHADE) -----------------------------------------------------
 *
 * ReShade puts its effects over the picture at the swap chain's Present; the
 * ones that use depth read the depth target it picked from those bound to
 * the frame's draws (its Generic Depth add-on: of those about the back
 * buffer's size and shape, the one the most vertices were drawn against).
 * Here that went wrong in three ways:
 *   - at Present the scene's depth is gone: Unreal Engine 3 clears it
 *     between its world and its foreground groups (s_scene_depth);
 *   - it is not the window's size: the scene is the title's 1280x720 times
 *     RSX_SCALE, the back buffer the window's, the picture placed in it by
 *     rsx_present_layout with bars when the shapes differ;
 *   - with a frame cap the present is made on a thread of its own
 *     (eng_present_thread) while the walker goes on submitting the next
 *     frame to the same queue, so ReShade read part of the next frame.
 * And frame generation presents through the library's own swap chain.
 *
 * RSX_RESHADE = auto (unset), 1 or 0. auto: on when a module in the process
 * exports ReShadeRegisterAddon, as ReShade does whichever name it is loaded
 * by (dxgi.dll beside the game). While on:
 *   - a submit waits for the present handed to the thread before it
 *     (eng_present_order), so Present comes between two frames' work;
 *   - frame generation is off (eng_read_scale), the encoder thread too (the
 *     depth is kept while the records are encoded);
 *   - the scene's depth is kept before the title clears it, as for the
 *     temporal upscalers (eng_scene_depth_keep), and just before Present it
 *     is drawn into a depth target of its own (eng_reshade_depth): D32_FLOAT,
 *     the back buffer's size, the depth placed where the picture is and the
 *     bars far. Its direction is ReShade's default, reversed: 1 near, 0 far
 *     (RSX_RESHADE_DEPTH_REVERSED=0: the title's own, 0 near, 1 far). A
 *     frame without the scene (a menu, a movie) is far everywhere.
 *     The depth is a strip of four vertices (ReShade passes over a target
 *     with three or fewer, a full-screen triangle, and takes six in one
 *     instance for a full-screen pass that clears), and two more draws of
 *     instanced points follow it, so that the target's count -- vertices
 *     times instances -- is above all the vertices the frame drew
 *     (s_rs_verts): the title's own depth target, drawn into hundreds of
 *     times, would otherwise be ReShade's pick whenever it is about the
 *     window's size and shape, and hold only the foreground at Present.
 *     Three draws, because ReShade weighs a target with fewer than three by
 *     its draw count instead of its vertices. The points (from vertex 4 on)
 *     are dropped before the pixels: the cost is a trivial vertex shader
 *     per vertex the title drew. RSX_RESHADE_DEPTH_WEIGHT=0 draws the strip
 *     alone, for a player who picks the target in ReShade instead.
 * Off, none of this runs: the places it starts test one cached flag.
 *
 *   RSX_RESHADE_DUMP=<prefix>  while <prefix>.req exists, the next present
 *                              writes the depth target (<prefix>.depth.pfm,
 *                              32-bit float) and the back buffer as ReShade
 *                              gets it (<prefix>.window.ppm), then removes it
 *   RSX_PRESENT_ORDER_LOG=1    every 600 presents: the submits that waited
 *                              for a present, and those that went to the
 *                              queue before it (ReShade off) */
static int s_reshade = -1;   /* -1 not yet decided */
static char s_reshade_dll[MAX_PATH];
static int s_rs_reversed = 1;
static u64 s_rs_verts;       /* vertices the frame drew so far (ReShade on) */

/* The module that exports ReShade's add-on entry, if one is loaded. */
static int eng_reshade_find(char* name, size_t n)
{
    HANDLE snap = INVALID_HANDLE_VALUE;
    for (int tries = 0; tries < 3 && snap == INVALID_HANDLE_VALUE; tries++)   /* ERROR_BAD_LENGTH: a module was loading */
        snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return 0;
    MODULEENTRY32W me;
    me.dwSize = sizeof me;
    int hit = 0;
    for (BOOL ok = Module32FirstW(snap, &me); ok && !hit; ok = Module32NextW(snap, &me))
        if (GetProcAddress(me.hModule, "ReShadeRegisterAddon")) {
            WideCharToMultiByte(CP_UTF8, 0, me.szModule, -1, name, (int)n, NULL, NULL);
            hit = 1;
        }
    CloseHandle(snap);
    return hit;
}

static int eng_reshade_on(void)
{
    if (s_reshade >= 0) return s_reshade;
    const char* e = getenv("RSX_RESHADE");
    int want = -1;   /* auto */
    if (e && *e && _stricmp(e, "auto")) {
        if (!strcmp(e, "0") || !strcmp(e, "1")) want = e[0] == '1';
        else fprintf(stderr, "[RSX d3d12] RSX_RESHADE=%s ignored (auto, 0 or 1)\n", e);
    }
    const int found = eng_reshade_find(s_reshade_dll, sizeof s_reshade_dll);
    s_reshade = want >= 0 ? want : found;
    const char* r = getenv("RSX_RESHADE_DEPTH_REVERSED");
    s_rs_reversed = !(r && r[0] == '0');
    if (s_reshade)
        fprintf(stderr, "[RSX d3d12] ReShade mode on (%s%s%s): frames presented in order, no frame generation, the scene's depth "
                        "in a depth target the window's size for ReShade's effects (%s)\n",
                want > 0 ? "RSX_RESHADE=1" : "RSX_RESHADE=auto", found ? ", ReShade loaded as " : ", ReShade not loaded",
                found ? s_reshade_dll : "",
                s_rs_reversed ? "reversed: 1 near, 0 far, ReShade's default" : "0 near, 1 far: RESHADE_DEPTH_INPUT_IS_REVERSED=0");
    else if (found)
        fprintf(stderr, "[RSX d3d12] ReShade is loaded (%s) but RSX_RESHADE=0: its depth effects will not see the scene\n", s_reshade_dll);
    return s_reshade;
}

static const char kReshadeDepthHLSL[] =
    /* A strip of four vertices over the target; from vertex 4 on, and in an
     * instance after the first, one point, drawn as nothing (see the weight
     * above). */
    "float4 vs_main(uint vid : SV_VertexID, uint iid : SV_InstanceID) : SV_Position {\n"
    "    if (iid != 0u || vid >= 4u) return float4(0.0, 0.0, 0.0, 1.0);\n"
    "    float2 p = float2(float(vid & 1u), float(vid >> 1));\n"
    "    return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
    "}\n"
    /* rect: the picture's pixels in the target (x0, y0, x1, y1); vp: where
     * the whole frame lies (x, y, w, h); src: the kept depth's size, whether
     * there is one this frame, and the direction. */
    "cbuffer ReshadeConstants : register(b0) { float4 rect; float4 vp; float4 src; };\n"
    "Texture2D<float> zsrc : register(t0);\n"
    "float ps_main(float4 pos : SV_Position) : SV_Depth {\n"
    "    float2 p = pos.xy;\n"
    "    float z = 1.0;\n"
    "    if (src.z > 0.5 && p.x >= rect.x && p.y >= rect.y && p.x < rect.z && p.y < rect.w) {\n"
    "        int2 t = clamp(int2((p - vp.xy) / vp.zw * src.xy), int2(0, 0), int2(src.xy) - 1);\n"
    "        z = saturate(zsrc.Load(int3(t, 0)));\n"
    "    }\n"
    "    return src.w > 0.5 ? 1.0 - z : z;\n"
    "}\n";
static ID3D12PipelineState* s_rs_pso;
static int s_rs_pso_tried;
static u32 s_rs_z_obj;   /* the depth target ReShade is shown */

static ID3D12PipelineState* eng_reshade_pso(void)
{
    if (s_rs_pso || s_rs_pso_tried) return s_rs_pso;
    s_rs_pso_tried = 1;
    ID3DBlob* vs = eng_compile(kReshadeDepthHLSL, sizeof kReshadeDepthHLSL - 1, "vs_main", "vs_5_0", "reshade depth vs");
    ID3DBlob* ps = eng_compile(kReshadeDepthHLSL, sizeof kReshadeDepthHLSL - 1, "ps_main", "ps_5_0", "reshade depth ps");
    if (vs && ps) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
        pd.pRootSignature = s_helper_rootsig;
        pd.VS.pShaderBytecode = CALL0(vs, GetBufferPointer); pd.VS.BytecodeLength = CALL0(vs, GetBufferSize);
        pd.PS.pShaderBytecode = CALL0(ps, GetBufferPointer); pd.PS.BytecodeLength = CALL0(ps, GetBufferSize);
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.SampleMask = UINT_MAX;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 0;
        pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        pd.SampleDesc.Count = 1;
        if (FAILED(CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&s_rs_pso))) s_rs_pso = NULL;
    }
    if (!s_rs_pso) fprintf(stderr, "[RSX d3d12] ReShade: the depth pass could not be made; ReShade gets no depth from us\n");
    RELEASE(vs); RELEASE(ps);
    return s_rs_pso;
}

/* The target, made (again) at w x h: R32_TYPELESS, so ReShade can read it as
 * R32_FLOAT, written as D32_FLOAT. */
static u32 eng_reshade_target(u32 w, u32 h)
{
    EngObj* o = eng_obj(s_rs_z_obj);
    if (o && o->w == w && o->h == h) return s_rs_z_obj;
    if (o) eng_obj_release(NULL, s_rs_z_obj);
    s_rs_z_obj = 0;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = DXGI_FORMAT_D32_FLOAT; cv.DepthStencil.Depth = s_rs_reversed ? 0.0f : 1.0f;
    ID3D12Resource* t = make_texture(DXGI_FORMAT_R32_TYPELESS, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                                     D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv);
    const u32 handle = eng_obj_add(t, OBJ_DEPTH, DXGI_FORMAT_D32_FLOAT, w, h, 1, 1, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    if (!handle) return 0;
    s_obj[handle - 1].gw = s_obj[handle - 1].gh = 0;   /* host-only: eng_rescale leaves it be */
    D3D12_DEPTH_STENCIL_VIEW_DESC dd = {0};
    dd.Format = DXGI_FORMAT_D32_FLOAT; dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    CALL(s_dev, CreateDepthStencilView, t, &dd, obj_dsv(handle));
    s_obj[handle - 1].has_dsv = 1;
    eng_write_srv(handle, t, DXGI_FORMAT_R32_FLOAT, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    s_rs_z_obj = handle;
    fprintf(stderr, "[RSX d3d12] ReShade: depth target %ux%u (D32_FLOAT), the scene's depth %ux%u\n", w, h, sc_dim(s_width), sc_dim(s_height));
    return handle;
}

/* Just before Present: the scene's depth into the target, placed as the
 * picture is in the back buffer (rsx_present_layout's vp and rect). */
static void eng_reshade_depth(const float* vp, const int* rect)
{
    if (!eng_reshade_pso()) return;
    eng_scene_depth_keep();   /* the depth as it stands, if more went into it than into the copy */
    const u32 zt = eng_reshade_target(s_win_w, s_win_h);
    if (!zt) return;
    EngObj* zk = s_zkept ? eng_obj(s_up_z_obj) : NULL;
    if (zk && !zk->res) zk = NULL;
    const float k[12] = { (float)rect[0], (float)rect[1], (float)(rect[0] + rect[2]), (float)(rect[1] + rect[3]),
                          vp[0], vp[1], vp[2] > 0.0f ? vp[2] : 1.0f, vp[3] > 0.0f ? vp[3] : 1.0f,
                          zk ? (float)zk->w : 1.0f, zk ? (float)zk->h : 1.0f, zk ? 1.0f : 0.0f, s_rs_reversed ? 1.0f : 0.0f };
    if (zk) res_transition(zk->res, &zk->state, ENG_SHADER_READ);
    obj_transition(zt, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    bar_flush();
    eng_helper_constants(k, 12);
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = obj_dsv(zt);
    CALL(s_list, OMSetRenderTargets, 0, NULL, FALSE, &dsv);
    const D3D12_VIEWPORT v = { 0.0f, 0.0f, (float)s_win_w, (float)s_win_h, 0.0f, 1.0f };
    const D3D12_RECT sc = { 0, 0, (LONG)s_win_w, (LONG)s_win_h };
    CALL(s_list, RSSetViewports, 1, &v);
    CALL(s_list, RSSetScissorRects, 1, &sc);
    CALL(s_list, SetPipelineState, s_rs_pso);
    CALL(s_list, IASetPrimitiveTopology, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    s_cur_topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    D3D12_CPU_DESCRIPTOR_HANDLE tex[ENG_HELPER_SRVS];
    tex[0] = zk ? obj_srv(s_up_z_obj) : obj_srv(0);
    for (u32 u = 1; u < ENG_HELPER_SRVS; u++) tex[u] = obj_srv(0);
    CALL(s_list, SetGraphicsRootDescriptorTable, 0, eng_srv_table(tex, ENG_HELPER_SRVS));
    static int weight = -1;
    if (weight < 0) { const char* e = getenv("RSX_RESHADE_DEPTH_WEIGHT"); weight = !(e && e[0] == '0'); }
    CALL(s_list, DrawInstanced, 4, 1, 0, 0);
    /* the points: two draws of `half` instances (the margin: the title's own
     * three-vertex passes against a depth target) */
    const u64 half = weight ? 1u + (s_rs_verts + 4096u) / 8u : 0u;
    const UINT hn = half < 0x1FFFFFFFu ? (UINT)half : 0x1FFFFFFFu;
    if (hn) { CALL(s_list, DrawInstanced, 4, hn, 4, 0); CALL(s_list, DrawInstanced, 4, hn, 4, 0); }
    const u64 inst = 1u + 2u * (u64)hn;
    { static u32 n;   /* RSX_DEPTH_NOTE_LOG: the frame's count */
      if (eng_depth_note_log() && n++ < 200)
          fprintf(stderr, "[reshade-depth] present %u: the frame drew %llu vertices; the depth draw has %llu, the copy %u draws\n",
                  s_present_no, (unsigned long long)s_rs_verts, (unsigned long long)inst * 4u, s_zkept); }
    s_cur_pso = NULL; s_cur_targets_valid = 0;
}

/* RSX_RESHADE_DUMP: the depth target and the back buffer copied out in the
 * present's own list (eng_reshade_dump_copy), written once it has run. */
static ID3D12Resource* s_rs_rb[2];
static u32 s_rs_rb_w, s_rs_rb_h, s_rs_rb_pitch[2];
static int s_rs_dump_due;
static const char* eng_reshade_dump_prefix(void)
{
    static const char* pre = (const char*)1;
    if (pre == (const char*)1) { pre = getenv("RSX_RESHADE_DUMP"); if (pre && !*pre) pre = NULL; }
    return pre;
}
static void eng_reshade_dump_copy(ID3D12Resource* back, D3D12_RESOURCE_STATES* back_state, DXGI_FORMAT back_fmt)
{
    const char* pre = eng_reshade_dump_prefix();
    if (!pre || s_rs_dump_due) return;
    char req[1024];
    snprintf(req, sizeof req, "%s.req", pre);
    if (_access(req, 0) != 0) return;
    EngObj* z = eng_obj(s_rs_z_obj);
    if (!z || !z->res) return;
    const u32 w = z->w, h = z->h;
    const DXGI_FORMAT fmt[2] = { DXGI_FORMAT_R32_TYPELESS, back_fmt };
    for (int i = 0; i < 2; i++) {
        s_rs_rb_pitch[i] = (w * (i && back_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u) + 255u) & ~255u;
        RELEASE(s_rs_rb[i]);
        s_rs_rb[i] = make_buffer(D3D12_HEAP_TYPE_READBACK, (u64)s_rs_rb_pitch[i] * h, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!s_rs_rb[i]) return;
    }
    obj_transition(s_rs_z_obj, D3D12_RESOURCE_STATE_COPY_SOURCE);
    res_transition(back, back_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    bar_flush();
    ID3D12Resource* src[2] = { z->res, back };
    for (int i = 0; i < 2; i++) {
        D3D12_TEXTURE_COPY_LOCATION d = {0}, s = {0};
        s.pResource = src[i]; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; s.SubresourceIndex = 0;
        d.pResource = s_rs_rb[i]; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        d.PlacedFootprint.Footprint.Format = fmt[i];
        d.PlacedFootprint.Footprint.Width = w; d.PlacedFootprint.Footprint.Height = h;
        d.PlacedFootprint.Footprint.Depth = 1; d.PlacedFootprint.Footprint.RowPitch = s_rs_rb_pitch[i];
        CALL(s_list, CopyTextureRegion, &d, 0, 0, 0, &s, NULL);
    }
    obj_transition(s_rs_z_obj, D3D12_RESOURCE_STATE_DEPTH_WRITE);   /* as ReShade finds it every other frame */
    bar_flush();
    s_rs_rb_w = w; s_rs_rb_h = h;
    s_rs_dump_due = back_fmt == DXGI_FORMAT_R8G8B8A8_UNORM ? 2 : 1;   /* (the picture as a PPM in SDR only) */
}
static void eng_reshade_dump_write(u64 fence)
{
    if (!s_rs_dump_due) return;
    const int both = s_rs_dump_due == 2;
    s_rs_dump_due = 0;
    fence_wait(fence);
    const char* pre = eng_reshade_dump_prefix();
    char path[1024];
    const u32 w = s_rs_rb_w, h = s_rs_rb_h;
    u8* p = NULL; D3D12_RANGE rg = { 0, (SIZE_T)s_rs_rb_pitch[0] * h };
    snprintf(path, sizeof path, "%s.depth.pfm", pre);
    FILE* f = fopen(path, "wb");
    if (f && SUCCEEDED(CALL(s_rs_rb[0], Map, 0, &rg, (void**)&p))) {
        fprintf(f, "Pf\n%u %u\n-1.0\n", w, h);   /* one channel, little-endian, the bottom row first */
        for (u32 y = h; y-- > 0;) fwrite(p + (size_t)y * s_rs_rb_pitch[0], 4, w, f);
        D3D12_RANGE wr = {0, 0}; CALL(s_rs_rb[0], Unmap, 0, &wr);
    }
    if (f) fclose(f);
    if (both) {
        snprintf(path, sizeof path, "%s.window.ppm", pre);
        f = fopen(path, "wb");
        rg.End = (SIZE_T)s_rs_rb_pitch[1] * h;
        u8* row = (u8*)malloc((size_t)w * 3);
        if (f && row && SUCCEEDED(CALL(s_rs_rb[1], Map, 0, &rg, (void**)&p))) {
            fprintf(f, "P6\n%u %u\n255\n", w, h);
            for (u32 y = 0; y < h; y++) {
                const u8* s = p + (size_t)y * s_rs_rb_pitch[1];
                for (u32 x = 0; x < w; x++) { row[x * 3] = s[x * 4]; row[x * 3 + 1] = s[x * 4 + 1]; row[x * 3 + 2] = s[x * 4 + 2]; }
                fwrite(row, 3, w, f);
            }
            D3D12_RANGE wr = {0, 0}; CALL(s_rs_rb[1], Unmap, 0, &wr);
        }
        if (f) fclose(f);
        free(row);
    }
    RELEASE(s_rs_rb[0]); RELEASE(s_rs_rb[1]);
    snprintf(path, sizeof path, "%s.req", pre);
    remove(path);
    fprintf(stderr, "[RSX d3d12] ReShade: present %u: the depth target (%ux%u) written to %s.depth.pfm%s\n",
            s_present_no, w, h, pre, both ? ", the back buffer to .window.ppm" : "");
}

/* What the upscalers are given about a frame, by eng_temporal_inputs. */
typedef struct {
    u32 color, depth, motion;      /* objects: the scene (the display buffer), its depth, its motion */
    u32 rw, rh, ow, oh;            /* the scene's size and the frame's */
    float jit[2];                  /* the frame's sub-pixel offset, scene pixels */
    int reset;                     /* nothing earlier belongs to this picture */
    float fov_y, z_near, z_far;    /* of the view, where the matrix tells (0 otherwise) */
    float cam_pos[3], cam_right[3], cam_up[3], cam_fwd[3];   /* the view in the world */
} EngTemporal;
/* The last frame's, for frame generation at its present: valid for the
 * present whose number + 1 is s_fg_t_frame. */
static EngTemporal s_fg_t;
static u32 s_fg_t_frame;
/* ... and the frame as the upscaler left it, before the title drew its
 * interface over it (s_fg_plain_obj: a copy of the display buffer's
 * full-size image; s_fg_plain_frame as above), which the present draws a
 * second time into s_fg_hudless_obj, a texture like the back buffer: frame
 * generation moves that picture and lays the interface, which it finds as
 * the difference, over the frame it makes unmoved. */
static u32 s_fg_plain_obj, s_fg_plain_frame, s_fg_hudless_obj, s_fg_hudless_frame;
static void eng_fg_keep_plain(u32 dh)
{
    EngObj* d = eng_obj(dh);
    if (!s_fg_on || !d || !d->out) return;
    const u32 pc = eng_temporal_target(&s_fg_plain_obj, d->fmt, d->out_w, d->out_h);
    EngObj* po = eng_obj(pc);
    d = eng_obj(dh);
    if (!po || !d) return;
    res_transition(d->out, &d->out_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    res_transition(po->res, &po->state, D3D12_RESOURCE_STATE_COPY_DEST);
    bar_flush();
    CALL(s_list, CopyResource, po->res, d->out);
    s_fg_plain_frame = s_present_no + 1u;
}

/* The picture frame generation is given as "the frame without the title's
 * interface" must not be one the title has hidden. Drakengard 3 goes on
 * drawing its scene under a loading screen -- the level it is loading, piece
 * by piece -- and under a fade, and covers it with a black layer of its
 * interface. The library can only tell the interface by comparing the two
 * pictures, pixel by pixel: where the hidden scene is as black as the cover
 * it sees no interface, and shows there what it interpolated from the hidden
 * pictures -- half of what that spot held a frame ago, in a frame that should
 * be black. So when the interface has changed the scene (nearly) everywhere,
 * the frame itself is that picture (ps_cover, ps_cover_take): the library
 * then interpolates what is shown. final_srv: the frame with the interface,
 * of s_fg_plain_obj's size, in a shader-resource state.
 * RSX_FRAMEGEN_COVER=0: the hidden scene, as before. */
static u32 s_fg_cover_obj;
static void eng_fg_cover(D3D12_CPU_DESCRIPTOR_HANDLE final_srv)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_FRAMEGEN_COVER"); on = !(e && e[0] == '0'); }
    if (!on || !s_fg_cover_pso || !s_fg_take_pso) return;
    const u32 cv = eng_temporal_target(&s_fg_cover_obj, DXGI_FORMAT_R16_FLOAT, 1, 1);
    EngObj* co = eng_obj(cv); EngObj* po = eng_obj(s_fg_plain_obj);
    if (!co || !po || po->fmt != DXGI_FORMAT_R8G8B8A8_UNORM) return;
    res_transition(po->res, &po->state, ENG_SHADER_READ);
    res_transition(co->res, &co->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bar_flush();
    eng_helper_tex(1, final_srv);
    eng_fullscreen_pass(s_fg_cover_pso, obj_rtv(cv), 1, 1, obj_srv(s_fg_plain_obj));
    res_transition(co->res, &co->state, ENG_SHADER_READ);
    res_transition(po->res, &po->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bar_flush();
    const float k[32] = { 0.97f };
    eng_helper_constants(k, 32);
    eng_helper_tex(1, obj_srv(cv));
    eng_fullscreen_pass(s_fg_take_pso, obj_rtv(s_fg_plain_obj), po->w, po->h, final_srv);
}

/* This frame's motion (s_mv_obj) from the scene's depth and the view of this
 * frame and the last, and what else an upscaler needs. 0 if the frame has no
 * view or no depth: there is nothing to accumulate with. */
static int eng_temporal_inputs(u32 dh, EngTemporal* t)
{
    memset(t, 0, sizeof *t);
    EngObj* d = eng_obj(dh);
    float vpf[16], pre[3], xff[8];
    if (!d || !s_motion_pso) return 0;
    if (!rsx_view_frame(vpf, pre, xff)) return 0;
    eng_scene_depth_keep();
    EngObj* z = eng_obj(s_up_z_obj);
    d = eng_obj(dh);
    if (!s_zkept || !z || z->w != d->w || z->h != d->h) return 0;
    t->color = dh; t->depth = s_up_z_obj;
    t->rw = d->w; t->rh = d->h; t->ow = d->out_w; t->oh = d->out_h;
    t->jit[0] = s_jit_px[0]; t->jit[1] = s_jit_px[1];
    /* The title's matrix is clip = x*c0 + y*c1 + z*c2 + w*c3: its transpose
     * as a column-vector matrix. */
    double m[16], xf[8];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) m[i * 4 + j] = (double)vpf[j * 4 + i];
    /* ... of a position the title has moved by `pre` first: the matrix for
     * the world as it is takes that in. */
    for (int i = 0; i < 4; i++)
        m[i * 4 + 3] += m[i * 4] * (double)pre[0] + m[i * 4 + 1] * (double)pre[1] + m[i * 4 + 2] * (double)pre[2];
    for (int i = 0; i < 8; i++) xf[i] = (double)xff[i];
    if (xf[0] == 0.0 || xf[1] == 0.0 || xf[2] == 0.0) return 0;
    const int have_last = s_view_last_frame && s_view_last_frame == s_present_no;   /* the frame before this one */
    t->reset = !have_last;
    const double* ml = have_last ? s_view_last : m;
    const double* xl = have_last ? s_xf_last : xf;
    /* (u, v, depth, 1) -> this frame's host clip position, the sub-pixel
     * offset taken out -> the title's clip space -> the world -> the last
     * frame's clip space -> its host clip position. */
    const double jx = (double)g_rsx_jitter[0], jy = (double)g_rsx_jitter[1];
    const double uvd[16] = { 2.0, 0.0, 0.0, -1.0 - jx,
                             0.0, -2.0, 0.0, 1.0 - jy,
                             0.0, 0.0, 1.0, 0.0,
                             0.0, 0.0, 0.0, 1.0 };
    const double unxf[16] = { 1.0 / xf[0], 0.0, 0.0, -xf[4] / xf[0],
                              0.0, 1.0 / xf[1], 0.0, -xf[5] / xf[1],
                              0.0, 0.0, 1.0 / xf[2], -xf[6] / xf[2],
                              0.0, 0.0, 0.0, 1.0 };
    const double rexf[16] = { xl[0], 0.0, 0.0, xl[4],
                              0.0, xl[1], 0.0, xl[5],
                              0.0, 0.0, xl[2], xl[6],
                              0.0, 0.0, 0.0, 1.0 };
    double inv[16], a[16];
    if (!m4_inverse(m, inv)) return 0;
    m4_mul(unxf, uvd, a);
    m4_mul(inv, a, a);
    m4_mul(ml, a, a);
    m4_mul(rexf, a, a);
    { static int lg = -1; static u32 from;   /* RSX_TEMPORAL_LOG=<present>: 40 frames' numbers from that one */
      if (lg < 0) { const char* e = getenv("RSX_TEMPORAL_LOG"); lg = e ? 40 : 0; from = e ? (u32)atoi(e) : 0; }
      if (lg > 0 && s_present_no >= from && lg--)
          fprintf(stderr, "[temporal] present %u: scene %ux%u -> %ux%u, offset %.3f %.3f, reset %d, view row w (%.4g %.4g %.4g %.4g), "
                          "motion rows x (%.4g %.4g %.4g %.4g) y (%.4g %.4g %.4g %.4g) w (%.4g %.4g %.4g %.4g)\n",
                  s_present_no, t->rw, t->rh, t->ow, t->oh, (double)t->jit[0], (double)t->jit[1], t->reset,
                  m[12], m[13], m[14], m[15], a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[12], a[13], a[14], a[15]);
      if (lg > 0 && s_present_no >= from) {
          fprintf(stderr, "[temporal]   view now:");
          for (int i = 0; i < 16; i++) fprintf(stderr, " %.9g", m[i]);
          fprintf(stderr, "\n[temporal]   view last:");
          for (int i = 0; i < 16; i++) fprintf(stderr, " %.9g", ml[i]);
          fprintf(stderr, "\n[temporal]   translation %.9g %.9g %.9g\n", (double)pre[0], (double)pre[1], (double)pre[2]); } }
    /* The view's own numbers, for the libraries that ask. A perspective
     * matrix's rows for y and w are the view's up and forward axes, the
     * first scaled by cot(fov / 2); the distance along the view of a point
     * is its clip w over the length of the w row. Near and far: the centre
     * of the screen at depth 0 and at depth 1, taken back to the world. */
    {
        const double ry = sqrt(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
        const double rw = sqrt(m[12] * m[12] + m[13] * m[13] + m[14] * m[14]);
        if (ry > 0.0 && rw > 0.0) {
            const double rx = sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
            for (int i = 0; i < 3; i++) {
                t->cam_right[i] = rx > 0.0 ? (float)(m[i] / rx) : 0.0f;
                t->cam_up[i] = (float)(m[4 + i] / ry);
                t->cam_fwd[i] = (float)(m[12 + i] / rw);
                t->cam_pos[i] = -pre[i];   /* the title's translation is minus the camera's place */
            }
            t->fov_y = (float)(2.0 * atan(rw / ry));
            double un[16];
            m4_mul(inv, unxf, un);
            for (int e = 0; e < 2; e++) {
                const double dz = e ? 1.0 : 0.0;
                double pw[4];
                for (int i = 0; i < 4; i++) pw[i] = un[i * 4 + 2] * dz + un[i * 4 + 3];
                double dist = 0.0;
                if (fabs(pw[3]) > 1e-30) {
                    for (int i = 0; i < 3; i++) dist += m[12 + i] * pw[i] / pw[3];
                    dist = (dist + m[15]) / rw;
                }
                if (e) t->z_far = dist > 0.0 && dist < 1e9 ? (float)dist : 1e9f;
                else   t->z_near = dist > 0.0 ? (float)dist : 0.0f;
            }
        }
    }
    const u32 mv = eng_temporal_target(&s_mv_obj, DXGI_FORMAT_R16G16_FLOAT, t->rw, t->rh);
    EngObj* mo = eng_obj(mv);
    if (!mo) return 0;
    t->motion = mv;
    float k[32] = { 0 };
    for (int j = 0; j < 4; j++) { k[j] = (float)a[j]; k[4 + j] = (float)a[4 + j]; k[8 + j] = (float)a[12 + j]; }
    k[12] = s_jit_px[0] / (float)t->rw; k[13] = s_jit_px[1] / (float)t->rh;
    k[16] = (float)t->rw; k[17] = (float)t->rh; k[18] = 1.0f / (float)t->rw; k[19] = 1.0f / (float)t->rh;
    z = eng_obj(t->depth);
    res_transition(z->res, &z->state, ENG_SHADER_READ);
    res_transition(mo->res, &mo->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    /* each surface's own motion, where this frame drew any (and none carried over a cut) */
    {
        EngObj* oo = eng_obj(s_om_obj);
        if (oo && s_om_frame == s_present_no + 1u && oo->w == t->rw && oo->h == t->rh && have_last) {
            res_transition(oo->res, &oo->state, ENG_SHADER_READ);
            eng_helper_tex(1, obj_srv(s_om_obj));
            k[14] = 1.0f;
            k[15] = 4e-6f;   /* depth: the same surface */
        }
    }
    bar_flush();
    eng_helper_constants(k, 32);
    eng_fullscreen_pass(s_motion_pso, obj_rtv(mv), t->rw, t->rh, obj_srv(t->depth));
    res_transition(mo->res, &mo->state, ENG_SHADER_READ);
    memcpy(s_view_last, m, sizeof s_view_last);
    memcpy(s_xf_last, xf, sizeof s_xf_last);
    s_view_last_frame = s_present_no + 1u;
    s_fg_t = *t;
    s_fg_t_frame = s_present_no + 1u;
    return 1;
}

/* Frame generation's part of a present (RSX_FRAMEGEN): the library is told
 * whether to make a frame after this one -- only when the frame had a view,
 * so its depth and motion exist -- and is given them, recorded into the
 * frame's list. rect: the picture's place in the window. */
static void eng_framegen_frame(const int rect[4], DXGI_FORMAT fmt)
{
    static LARGE_INTEGER last;
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now); QueryPerformanceFrequency(&freq);
    rsx_fg_frame f;
    memset(&f, 0, sizeof f);
    const EngTemporal* t = &s_fg_t;
    EngObj* zo = eng_obj(t->depth); EngObj* mo = eng_obj(t->motion);
    f.enabled = s_fg_t_frame == s_present_no + 1u && zo && mo;
    { EngObj* ho = eng_obj(s_fg_hudless_obj);
      if (f.enabled && ho && s_fg_hudless_frame == s_present_no + 1u) {
          res_transition(ho->res, &ho->state, ENG_SHADER_READ);
          f.hudless = ho->res;
      } }
    f.list = s_list;
    f.display_w = s_win_w; f.display_h = s_win_h;
    f.format = (u32)fmt;
    f.hdr = s_hdr_on;
    if (rect) memcpy(f.rect, rect, sizeof f.rect);
    f.frame_ms = last.QuadPart ? (float)((double)(now.QuadPart - last.QuadPart) * 1000.0 / (double)freq.QuadPart) : 16.7f;
    if (f.frame_ms > 200.0f) f.frame_ms = 200.0f;
    last = now;
    if (f.enabled) {
        res_transition(zo->res, &zo->state, ENG_SHADER_READ);
        res_transition(mo->res, &mo->state, ENG_SHADER_READ);
        bar_flush();
        f.depth = zo->res; f.motion = mo->res;
        f.render_w = t->rw; f.render_h = t->rh;
        f.jitter_x = t->jit[0]; f.jitter_y = t->jit[1];
        f.reset = t->reset;
        f.fov_y = t->fov_y; f.z_near = t->z_near; f.z_far = t->z_far;
        memcpy(f.cam_pos, t->cam_pos, sizeof f.cam_pos); memcpy(f.cam_right, t->cam_right, sizeof f.cam_right);
        memcpy(f.cam_up, t->cam_up, sizeof f.cam_up); memcpy(f.cam_fwd, t->cam_fwd, sizeof f.cam_fwd);
    }
    if (s_fg_kind == 2) rsx_sl_frame(&f);
    else rsx_fg_frame_begin(&f);
    /* the library's own heaps and pipeline are on the list now */
    ID3D12DescriptorHeap* heaps[2] = { s_srv_gpu, s_smp_gpu[s_slot] };
    CALL(s_list, SetDescriptorHeaps, 2, heaps);
    CALL(s_list, SetGraphicsRootSignature, s_cur_helper_rs ? s_helper_rootsig : s_rootsig);
    s_cur_pso = NULL; s_cur_targets_valid = 0;
    s_cur_topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
}

/* ---- the upscalers with an HDR back buffer ---------------------------------------
 *
 * The HDR present shows, per pixel, the composite's HDR colour (its plane)
 * where the frame's 8-bit pixel is still the one the composite wrote, and
 * the 8-bit pixel elsewhere (the interface). An upscaler changes every pixel,
 * so it is given the HDR picture itself: eng_hdr_scene makes it from the
 * scene-sized frame and plane (s_up_in_obj, RGBA16F, linear light with 1 at
 * SDR white); the upscaler's result is turned by eng_hdr_frame into the
 * display buffer's full-size 8-bit image and a second plane of that size
 * (s_plane2), which the present reads for that buffer instead of the
 * composite's, with the plane's hue taken whole (it was mixed going in). */
static ID3D12Resource* s_plane2; static D3D12_RESOURCE_STATES s_plane2_state;
static u32 s_plane2_w, s_plane2_h, s_plane2_surface;
static ID3D12DescriptorHeap* s_plane2_rtv; static ID3D12DescriptorHeap* s_plane2_srv;
static u32 s_up_in_obj;
static int eng_hdr_plane2_ready(u32 w, u32 h)
{
    if (!s_plane2_rtv) s_plane2_rtv = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, 0);
    if (!s_plane2_srv) s_plane2_srv = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, 0);
    if (!s_plane2_rtv || !s_plane2_srv) return 0;
    if (!s_plane2 || s_plane2_w != w || s_plane2_h != h) {
        static ID3D12Resource* dead; static u64 dead_fence;
        if (dead) { fence_wait(dead_fence); RELEASE(dead); }
        if (s_plane2) { dead = s_plane2; dead_fence = eng_retire_fence(); s_plane2 = NULL; }
        D3D12_CLEAR_VALUE cv = {0}; cv.Format = DXGI_FORMAT_R32G32_UINT;
        s_plane2 = make_texture(DXGI_FORMAT_R32G32_UINT, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
        if (!s_plane2) return 0;
        s_plane2_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        s_plane2_w = w; s_plane2_h = h;
        CALL(s_dev, CreateRenderTargetView, s_plane2, NULL, cpu_handle(s_plane2_rtv, s_rtv_step, 0));
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
        sd.Format = DXGI_FORMAT_R32G32_UINT; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sd.Texture2D.MipLevels = 1;
        CALL(s_dev, CreateShaderResourceView, s_plane2, &sd, cpu_handle(s_plane2_srv, s_srv_step, 0));
    }
    return 1;
}
/* The scene as the HDR picture, scene-sized: its object, or 0. */
static u32 eng_hdr_scene(u32 dh)
{
    EngObj* d = eng_obj(dh);
    if (!d || !s_up_in_hdr_pso) return 0;
    const u32 ic = eng_temporal_target(&s_up_in_obj, DXGI_FORMAT_R16G16B16A16_FLOAT, d->w, d->h);
    EngObj* io = eng_obj(ic);
    d = eng_obj(dh);
    if (!io || !d) return 0;
    const int hl = s_hdr_highlights && s_plane && s_plane_surface == dh && s_plane_w == d->w && s_plane_h == d->h;
    const float k[32] = { s_hdr_white / 80.0f, s_hdr_peak / 80.0f, s_hdr_srgb ? 1.0f : 0.0f, hl ? 1.0f : 0.0f,
                          0.0f, s_hdr_hue, 0.0f, 0.0f };
    res_transition(d->res, &d->state, ENG_SHADER_READ);
    res_transition(io->res, &io->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (hl) res_transition(s_plane, &s_plane_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    bar_flush();
    eng_helper_constants(k, 32);
    if (hl) eng_helper_tex(1, cpu_handle(s_plane_srv, s_srv_step, 0));
    eng_fullscreen_pass(s_up_in_hdr_pso, obj_rtv(ic), d->w, d->h, obj_srv(dh));
    res_transition(io->res, &io->state, ENG_SHADER_READ);
    return ic;
}
/* The HDR picture `src` (an object in a shader-resource state; of the
 * frame's size, or with filtered = 1 any) into the display buffer's
 * full-size image and the frame-sized plane. */
static int eng_hdr_frame(u32 dh, u32 src, int filtered)
{
    EngObj* d = eng_obj(dh);
    if (!d || !d->out || !s_up_out_hdr_pso || !eng_hdr_plane2_ready(d->out_w, d->out_h)) return 0;
    const float k[32] = { s_hdr_white / 80.0f, s_hdr_peak / 80.0f, s_hdr_srgb ? 1.0f : 0.0f, 0.0f,
                          0.0f, 0.0f, filtered ? 1.0f : 0.0f, 0.0f };
    res_transition(d->out, &d->out_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    res_transition(s_plane2, &s_plane2_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bar_flush();
    eng_helper_constants(k, 32);
    /* a helper pass with two targets */
    eng_use_helper_rootsig();
    const D3D12_CPU_DESCRIPTOR_HANDLE two[2] = { obj_rtv_out(dh), cpu_handle(s_plane2_rtv, s_rtv_step, 0) };
    CALL(s_list, OMSetRenderTargets, 2, two, FALSE, NULL);
    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)d->out_w, (float)d->out_h, 0.0f, 1.0f };
    const D3D12_RECT sc = { 0, 0, (LONG)d->out_w, (LONG)d->out_h };
    CALL(s_list, RSSetViewports, 1, &vp);
    CALL(s_list, RSSetScissorRects, 1, &sc);
    CALL(s_list, SetPipelineState, s_up_out_hdr_pso);
    CALL(s_list, IASetPrimitiveTopology, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s_cur_topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    D3D12_CPU_DESCRIPTOR_HANDLE tex[ENG_HELPER_SRVS];
    tex[0] = obj_srv(src);
    for (u32 u = 1; u < ENG_HELPER_SRVS; u++) { tex[u] = obj_srv(0); s_helper_tex_set[u] = 0; }
    CALL(s_list, SetGraphicsRootDescriptorTable, 0, eng_srv_table(tex, ENG_HELPER_SRVS));
    CALL(s_list, DrawInstanced, 3, 1, 0, 0);
    s_cur_pso = NULL; s_cur_targets_valid = 0;
    s_plane2_surface = dh;
    return 1;
}

/* The engine's own accumulation (RSX_UPSCALE=taa): the frame from this
 * frame's scene and the last result, then into the display buffer's
 * full-size image. hdr_in: the scene as the HDR picture (eng_hdr_scene)
 * with an HDR back buffer, else 0 and the scene is the buffer's own image. */
static int eng_taa(u32 dh, const EngTemporal* t, u32 hdr_in)
{
    EngObj* d = eng_obj(dh);
    if (!d || !s_taa_pso || !s_taa_out_pso) return 0;
    const int prev = s_hist_at, next = !s_hist_at;
    const u32 hp = eng_temporal_target(&s_hist_obj[prev], DXGI_FORMAT_R16G16B16A16_FLOAT, t->ow, t->oh);
    const u32 hn = eng_temporal_target(&s_hist_obj[next], DXGI_FORMAT_R16G16B16A16_FLOAT, t->ow, t->oh);
    EngObj* op = eng_obj(hp); EngObj* on = eng_obj(hn); EngObj* mo = eng_obj(t->motion);
    if (!op || !on || !mo) return 0;
    const int reset = t->reset || !(s_hist_frame && s_hist_frame == s_present_no);
    float k[32] = { 0 };
    k[0] = (float)t->rw; k[1] = (float)t->rh; k[2] = 1.0f / (float)t->rw; k[3] = 1.0f / (float)t->rh;
    k[4] = (float)t->ow; k[5] = (float)t->oh; k[6] = 1.0f / (float)t->ow; k[7] = 1.0f / (float)t->oh;
    k[8] = t->jit[0]; k[9] = t->jit[1]; k[10] = reset ? 1.0f : 0.0f; k[11] = (float)t->ow / (float)t->rw;
    res_transition(d->res, &d->state, ENG_SHADER_READ);
    res_transition(op->res, &op->state, ENG_SHADER_READ);
    res_transition(on->res, &on->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    { EngObj* zk = eng_obj(t->depth); if (zk) res_transition(zk->res, &zk->state, ENG_SHADER_READ); }
    bar_flush();
    eng_helper_constants(k, 32);
    eng_helper_tex(1, obj_srv(hp));
    eng_helper_tex(2, obj_srv(t->motion));
    eng_helper_tex(3, obj_srv(t->depth));
    eng_fullscreen_pass(s_taa_pso, obj_rtv(hn), t->ow, t->oh, hdr_in ? obj_srv(hdr_in) : obj_srv(dh));
    res_transition(on->res, &on->state, ENG_SHADER_READ);
    s_hist_at = next;
    s_hist_frame = s_present_no + 1u;
    if (hdr_in) return eng_hdr_frame(dh, hn, 0);
    res_transition(d->out, &d->out_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bar_flush();
    static float sharp = -1.0f;   /* RSX_TAA_SHARPNESS: 0 none to 1 the most (default 0.5) */
    if (sharp < 0.0f) {
        const char* e = getenv("RSX_TAA_SHARPNESS");
        if (!e || !*e) e = getenv("RSX_UPSCALE_SHARPNESS");   /* the one Sharpness setting for every upscaler */
        sharp = e && *e ? (float)atof(e) : 0.5f;
        if (!(sharp >= 0.0f && sharp <= 1.0f)) sharp = 0.5f;
    }
    float ko[32] = { 0 };
    ko[0] = sharp;
    eng_helper_constants(ko, 32);
    eng_fullscreen_pass(s_taa_out_pso, obj_rtv_out(dh), t->ow, t->oh, obj_srv(hn));
    return 1;
}

/* A vendor's upscaler (rsx_upscalers.h; RSX_UPSCALE=fsr3, xess, dlss) on the
 * frame: its library found and ready for these sizes, the scene handed over
 * as it wants it -- linear light in RGBA16F, or the frame's own 8-bit
 * colour -- with the copy of the depth, its result written by the
 * library into a target of the frame's size, and that into the display
 * buffer's full-size image (sharpened here when the library does not).
 * RSX_UPSCALE_SHARPNESS: 0 none to 1 (default 0.3). 0 when the library is
 * not there or refuses: the engine's own accumulation takes the frame. */
static u32 s_up_out_obj;
static u32 s_up_frame;                 /* the present number + 1 of the library's last frame */
static LARGE_INTEGER s_up_time;
static int eng_vendor_upscale(u32 dh, const EngTemporal* t, u32 hdr_in)
{
    EngObj* d = eng_obj(dh);
    if (!d || !s_taa_out_pso) return 0;
    const int hdr = hdr_in != 0;
    /* a context of other sizes is destroyed in the open: nothing submitted may still use it */
    if (rsx_up_needs_idle(s_up_mode, t->rw, t->rh, t->ow, t->oh, hdr)) fence_wait(s_fence_value);
    u32 flags = 0;
    if (!rsx_up_open(s_up_mode, s_dev, t->rw, t->rh, t->ow, t->oh, hdr, &flags)) return 0;
    const int linear = hdr || (flags & RSX_UP_LINEAR) != 0;
    if (linear && !hdr && !s_up_in_pso) return 0;
    const u32 zc = t->depth;   /* the scene's depth, already a plain R32_FLOAT copy */
    const u32 oc = eng_temporal_target_ex(&s_up_out_obj, linear ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM,
                                          t->ow, t->oh, 1);
    const u32 ic = hdr ? hdr_in : linear ? eng_temporal_target(&s_up_in_obj, DXGI_FORMAT_R16G16B16A16_FLOAT, t->rw, t->rh) : dh;
    EngObj* zo = eng_obj(zc); EngObj* oo = eng_obj(oc); EngObj* io = eng_obj(ic); EngObj* mo = eng_obj(t->motion);
    d = eng_obj(dh);
    if (!zo || !oo || !io || !mo || !d) return 0;
    if (linear && !hdr) {
        res_transition(d->res, &d->state, ENG_SHADER_READ);
        res_transition(io->res, &io->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        bar_flush();
        { const float kz[4] = { 0 }; eng_helper_constants(kz, 4); }
        eng_fullscreen_pass(s_up_in_pso, obj_rtv(ic), t->rw, t->rh, obj_srv(dh));
    }
    res_transition(io->res, &io->state, ENG_SHADER_READ);
    res_transition(zo->res, &zo->state, ENG_SHADER_READ);
    res_transition(mo->res, &mo->state, ENG_SHADER_READ);
    res_transition(oo->res, &oo->state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    bar_flush();
    static float sharp = -1.0f;
    if (sharp < 0.0f) {
        const char* e = getenv("RSX_UPSCALE_SHARPNESS");
        sharp = e && *e ? (float)atof(e) : 0.3f;
        if (!(sharp >= 0.0f && sharp <= 1.0f)) sharp = 0.3f;
    }
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now); QueryPerformanceFrequency(&freq);
    rsx_up_frame f;
    memset(&f, 0, sizeof f);
    f.list = s_list;
    f.color = io->res; f.depth = zo->res; f.motion = mo->res; f.output = oo->res;
    f.render_w = t->rw; f.render_h = t->rh; f.out_w = t->ow; f.out_h = t->oh;
    f.jitter_x = t->jit[0]; f.jitter_y = t->jit[1];
    f.frame_ms = s_up_time.QuadPart ? (float)((double)(now.QuadPart - s_up_time.QuadPart) * 1000.0 / (double)freq.QuadPart) : 16.7f;
    if (f.frame_ms > 200.0f) f.frame_ms = 200.0f;
    f.reset = t->reset || !(s_up_frame && s_up_frame == s_present_no);
    f.fov_y = t->fov_y; f.z_near = t->z_near; f.z_far = t->z_far;
    f.sharpness = sharp;
    s_up_time = now;
    const int ran = rsx_up_run(s_up_mode, &f);
    /* The library left its own heaps, root signatures and pipeline on the
     * list: the engine's again, and nothing assumed bound. */
    {
        ID3D12DescriptorHeap* heaps[2] = { s_srv_gpu, s_smp_gpu[s_slot] };
        CALL(s_list, SetDescriptorHeaps, 2, heaps);
        CALL(s_list, SetGraphicsRootSignature, s_cur_helper_rs ? s_helper_rootsig : s_rootsig);
        s_cur_pso = NULL; s_cur_targets_valid = 0;
        s_cur_topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    }
    if (!ran) return 0;
    s_up_frame = s_present_no + 1u;
    res_transition(oo->res, &oo->state, ENG_SHADER_READ);
    { static int said = 0;
      if (!said++) fprintf(stderr, "[rsx engine/d3d12] upscaling with %s, the scene at %ux%u, the frame at %ux%u%s\n",
                           rsx_up_name(s_up_mode), t->rw, t->rh, t->ow, t->oh, hdr ? ", HDR" : ""); }
    if (hdr) return eng_hdr_frame(dh, oc, 0);
    res_transition(d->out, &d->out_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bar_flush();
    float ko[32] = { 0 };
    ko[0] = (flags & RSX_UP_SHARPENS) ? 0.0f : sharp;
    ko[1] = linear ? 1.0f : 0.0f;
    eng_helper_constants(ko, 32);
    eng_fullscreen_pass(s_taa_out_pso, obj_rtv_out(dh), t->ow, t->oh, obj_srv(oc));
    return 1;
}

/* Whether the composite is drawn at the scene's size and an upscaler makes
 * the frame from it (eng_upscale), rather than drawn straight into the
 * full-size image, where its own filtered reads enlarge the scene. */
static int eng_upscale_ready(const EngObj* d0)
{
    if (d0->fmt != DXGI_FORMAT_R8G8B8A8_UNORM) return 0;
    /* with an HDR back buffer: the temporal ones, through the HDR passes */
    if (s_hdr_on) return s_up_mode >= RSX_UPSCALE_TAA && s_up_in_hdr_pso && s_up_out_hdr_pso;
    if (s_up_mode == RSX_UPSCALE_FSR1)
        return s_easu_pso && s_rcas_pso && (d0->out_w > d0->w || d0->out_h > d0->h);
    if (s_up_mode >= RSX_UPSCALE_TAA) return 1;
    return 0;
}

/* A display buffer's scene-sized image enlarged into its full-size one by the
 * filtered blit. */
static void eng_res_to_out(u32 dh)
{
    EngObj* d = eng_obj(dh);
    if (!d || !d->out || !s_present_pso || d->fmt != DXGI_FORMAT_R8G8B8A8_UNORM) return;
    if (d->ms && d->ms_dirty) eng_ms_resolve(dh);
    res_transition(d->res, &d->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    res_transition(d->out, &d->out_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bar_flush();
    eng_fullscreen_pass(s_present_pso, obj_rtv_out(dh), d->out_w, d->out_h, obj_srv(dh));
}

/* The frame (the display buffer's full-size image) from its scene-sized
 * image, which the composite has just been drawn into. */
static void eng_upscale(u32 dh)
{
    EngObj* d = eng_obj(dh);
    if (!d || !d->out) return;
    if (d->ms && d->ms_dirty) eng_ms_resolve(dh);
    const u32 uw = d->out_w, uh = d->out_h;
    if (s_up_mode >= RSX_UPSCALE_TAA) {
        EngTemporal t;
        if (eng_temporal_inputs(dh, &t)) {
            if (s_motion_show_pso) {   /* RSX_TEMPORAL_SHOW=motion */
                EngObj* mo = eng_obj(t.motion);
                d = eng_obj(dh);
                const float k[32] = { (float)t.rw, (float)t.rh };
                res_transition(mo->res, &mo->state, ENG_SHADER_READ);
                res_transition(d->out, &d->out_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                bar_flush();
                eng_helper_constants(k, 32);
                eng_fullscreen_pass(s_motion_show_pso, obj_rtv_out(dh), t.ow, t.oh, obj_srv(t.motion));
                return;
            }
            const u32 hdr_in = s_hdr_on ? eng_hdr_scene(dh) : 0;
            if (!s_hdr_on || hdr_in) {
                if (s_up_mode > RSX_UPSCALE_TAA && eng_vendor_upscale(dh, &t, hdr_in)) return;
                if (eng_taa(dh, &t, hdr_in)) return;
            }
        }
        d = eng_obj(dh);
        /* an HDR back buffer and no upscaler ran (a frame with no view): the
         * HDR picture enlarged by a filtered read, plane and all */
        if (s_hdr_on) {
            const u32 hdr_in = eng_hdr_scene(dh);
            if (hdr_in && eng_hdr_frame(dh, hdr_in, 1)) return;
            d = eng_obj(dh);
        }
    }
    if (s_up_mode == RSX_UPSCALE_FSR1 && s_easu_pso && s_rcas_pso) {
        const u32 ua = eng_up_target(0, uw, uh);
        EngObj* oa = eng_obj(ua);
        if (oa && oa->res) {
            float ec[16], rc[16];
            eng_fsr1_constants(d->w, d->h, uw, uh, ec, rc);
            res_transition(oa->res, &oa->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            res_transition(d->res, &d->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            bar_flush();
            eng_helper_constants(ec, 16);
            eng_fullscreen_pass(s_easu_pso, obj_rtv(ua), uw, uh, obj_srv(dh));
            res_transition(oa->res, &oa->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            res_transition(d->out, &d->out_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            bar_flush();
            eng_helper_constants(rc, 16);
            eng_fullscreen_pass(s_rcas_pso, obj_rtv_out(dh), uw, uh, obj_srv(ua));
            return;
        }
    }
    /* nothing better: the filtered blit */
    eng_res_to_out(dh);
}

/* The filtered blit into a target of this format (RGBA8: the present's). */
static ID3D12PipelineState* eng_blit_pso_for(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R8G8B8A8_UNORM ? s_present_pso : NULL;
}

static void eng_encode_draw(const EngRecord* r)
{
    /* Attachments: target A's size rules, as the Metal engine. */
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[RSX_BE_MAX_COLOR_TARGETS];
    u32 nrt = 0, tw = 0, th = 0;
    for (u32 k = 0; k < r->nrt && k < RSX_BE_MAX_COLOR_TARGETS; k++) {
        EngObj* o = eng_owner(r->rt[k]);
        if (!o || !o->has_rtv) break;
        if (nrt && (o->w != tw || o->h != th)) break;
        if (!nrt) { tw = o->w; th = o->h; }
        rtv[nrt++] = obj_rtv(r->rt[k]);
    }
    if (nrt != r->nrt) return;   /* the pipeline declares r->nrt attachments */
    u32 depth = r->depth;
    /* Two sizes: which of a display buffer's images this draw is for (see
     * "two sizes"). up_after: the composite, drawn into the scene-sized one;
     * the upscaler makes the frame from it once it is drawn. */
    int to_out = 0, up_after = 0;
    u32 dh = 0;
    EngObj* d0 = (s_split && nrt == 1) ? eng_owner(r->rt[0]) : NULL;
    if (d0 && d0->disp && d0->kind == OBJ_COLOR && r->pipeline && r->pipeline <= s_pipe_count) {
        dh = (u32)(d0 - s_obj) + 1;
        if (!d0->out_draw) {
            const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd = &s_pipe[r->pipeline - 1].desc;
            const int all = pd->BlendState.RenderTarget[0].RenderTargetWriteMask == D3D12_COLOR_WRITE_ENABLE_ALL;
            /* tested against a depth target: a pass of the scene, whatever it writes */
            const EngObj* zt = eng_owner(r->depth);
            const int tested = zt && zt->has_dsv && (pd->DepthStencilState.DepthEnable || pd->DepthStencilState.StencilEnable);
            if (!all || tested) {
                d0->res_fresh = 1;
                if (all) d0->res_full = 1;
            } else if (eng_out_ready(dh)) {
                const int composite = eng_is_composite(r, d0, pd);
                if (composite && eng_upscale_ready(d0)) up_after = 1;
                else {
                    if (d0->res_full && !composite) eng_res_to_out(dh);   /* (a composite covers it all) */
                    d0 = eng_obj(dh);
                    d0->out_draw = 1; d0->out_cur = 1;
                }
            }
        }
        to_out = d0->out_draw;
        if (to_out) { rtv[0] = obj_rtv_out(dh); tw = d0->out_w; th = d0->out_h; depth = 0; }
    }
    EngObj* z = eng_owner(depth);
    if (z && !z->has_dsv) { z = NULL; depth = 0; }
    if (!nrt && !z) return;
    const int real_depth = z != NULL;
    if (!z) { depth = eng_fallback_depth(tw, th); z = eng_owner(depth); if (!z) return; }
    if (!nrt) { tw = z->w; th = z->h; }
    /* The pass's scale is its first colour target's, else its depth's. */
    const int scaled = to_out ? s_out_scale != 1.0f : eng_obj_scaled(nrt ? r->rt[0] : depth);
    const float factor = to_out ? s_out_scale : scaled ? s_scale : 1.0f;
    /* The scene's depth target: the one a draw of the title's view that
     * writes depth uses. (Not any draw that writes depth into a large
     * target: a shadow map drawn into a corner of a frame-sized one is no
     * part of the scene, and a post-process pass keeps a depth target bound
     * too.) */
    if (r->view && !to_out && real_depth && nrt && r->pipeline && r->pipeline <= s_pipe_count &&
        s_pipe[r->pipeline - 1].desc.DepthStencilState.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL)
        eng_scene_depth_note(r, depth);

    /* MSAA: a 3D pass (a real depth target) whose attachments are all
     * full-size targets draws into their multisampled twins. */
    int ms = !to_out && s_ms_n > 1 && real_depth && eng_ms_ok(z);
    for (u32 k = 0; ms && k < nrt; k++) ms = eng_ms_ok(eng_owner(r->rt[k]));
    if (ms) {
        ms = eng_ms_make(depth);
        for (u32 k = 0; ms && k < nrt; k++) ms = eng_ms_make(r->rt[k]);
    }
    /* A pass without a real depth target (post-processing, the UI) into
     * targets that already have twins draws into the twins too, against the
     * fallback depth's twin. Single-sampled, it had the twin resolved into
     * the target first and left the twin stale, refreshed by a full-screen
     * draw at the next 3D pass: a 4K resolve and a 4K draw for each of the
     * ~15 such passes Drakengard 3 interleaves with its 3D passes. */
    if (g_rsx_ms_twin < 0) { const char* e = getenv("RSX_MS_TWIN"); g_rsx_ms_twin = !(e && e[0] == '0'); }
    if (!ms && !to_out && g_rsx_ms_twin > 0 && s_ms_n > 1 && !real_depth && nrt && eng_ms_ok(z)) {
        ms = 1;
        for (u32 k = 0; ms && k < nrt; k++) { EngObj* o = eng_owner(r->rt[k]); ms = o && o->ms != NULL; }
        if (ms) ms = eng_ms_make(depth);
    }
    ID3D12PipelineState* pso = ms ? eng_pso_ms(r->pipeline, topo_class(r->topology))
                             : to_out ? eng_pso_out(r->pipeline, topo_class(r->topology))
                                      : eng_pso_for(r->pipeline, topo_class(r->topology), !scaled);
    if (!pso) return;
    /* A highlight-plane pipeline into one target while HDR is on: the plane
     * as its second target (bound below, after the guest's). */
    int plane = 0;
    if (!ms && nrt == 1 && s_hdr_on && s_hdr_highlights && r->pipeline && r->pipeline <= s_pipe_count &&
        s_pipe[r->pipeline - 1].hdr_plane) {
        EngObj* t0 = eng_owner(r->rt[0]);
        ID3D12PipelineState* ph = t0 ? eng_pso_plane(r->pipeline, topo_class(r->topology)) : NULL;
        if (ph && eng_hdr_plane_ready((u32)(t0 - s_obj) + 1, tw, th)) {
            pso = ph; plane = 1;
            res_transition(s_plane, &s_plane_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (to_out && s_plane2_surface == (u32)(t0 - s_obj) + 1) s_plane2_surface = 0;   /* (not an upscaler's any more) */
        }
    }
    if (ms) {
        for (u32 k = 0; k < nrt; k++) {
            if (eng_obj(r->rt[k])->ms_stale) eng_ms_refresh(r->rt[k]);
            rtv[k] = obj_rtv_ms(r->rt[k]);
        }
        if (z->ms_stale) eng_ms_refresh(depth);
        if (real_depth) z->ms_znewer = 1;   /* the fallback depth's twin holds nothing anyone reads back */
        for (u32 k = 0; k < nrt; k++) { EngObj* o = eng_obj(r->rt[k]); res_transition(o->ms, &o->ms_state, D3D12_RESOURCE_STATE_RENDER_TARGET); }
        res_transition(z->ms, &z->ms_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    } else if (to_out) {
        res_transition(d0->out, &d0->out_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        obj_transition(depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    } else {
        /* Drawn single-sampled into a target with a twin: the target must
         * have the twin's draws first, and the twin is stale after. */
        for (u32 k = 0; k < nrt; k++) {
            EngObj* o = eng_owner(r->rt[k]);
            if (o && o->ms) { if (o->ms_dirty) eng_ms_resolve(r->rt[k]); o->ms_stale = 1; }
        }
        if (z->ms && z->ms_znewer) eng_ms_depth_sync(depth);
        if (z->zc_flags) eng_ms_clear_due((u32)(z - s_obj) + 1);
        for (u32 k = 0; k < nrt; k++) obj_transition(r->rt[k], D3D12_RESOURCE_STATE_RENDER_TARGET);
        obj_transition(depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    }

    /* Textures, with a unit that names one of this draw's own targets bound
     * to the null texture rather than left in a read/write hazard. */
    D3D12_CPU_DESCRIPTOR_HANDLE srv[ENG_SRV_TABLE];
    for (u32 u = 0; u < ENG_SRV_TABLE; u++) {
        const u32 h = u < RSX_BE_MAX_TEXTURES ? r->tex[u] : r->vtex[u - RSX_BE_MAX_TEXTURES];
        EngObj* o = eng_owner(h);
        int hazard = 0;
        if (o) {
            for (u32 k = 0; k < nrt; k++) if (eng_owner(r->rt[k]) == o) hazard = 1;
            if (z == o) hazard = 1;
        }
        if (!o || hazard) { srv[u] = obj_srv(0); continue; }
        if (eng_reads_out(o)) {   /* a display buffer's frame, not its scene-sized image */
            res_transition(o->out, &o->out_state, ENG_SHADER_READ);
            srv[u] = obj_srv_out(h);
            continue;
        }
        if (o->ms && o->ms_dirty) eng_ms_resolve((u32)(o - s_obj) + 1);
        if (o->zc_flags) eng_ms_clear_due((u32)(o - s_obj) + 1);
        obj_transition(h, ENG_SHADER_READ);
        srv[u] = obj_srv(h);
    }
    bar_flush();
    eng_use_main_rootsig();

    /* The descriptor tables first: a full ring flushes the list
     * (eng_hard_flush), and on the new one nothing is bound and the old
     * tables' slots are reused -- so both are taken again until neither
     * flushed, then everything is bound on the list that draws. */
    D3D12_GPU_DESCRIPTOR_HANDLE st, sm;
    int smp[ENG_SRV_TABLE];
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) smp[u] = r->samp[u];
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) smp[RSX_BE_MAX_TEXTURES + u] = r->vsamp[u];
    D3D12_GPU_DESCRIPTOR_HANDLE vt;
    for (int tries = 0;; tries++) {
        const u32 gen = s_list_gen;
        st = eng_ps_table(srv);
        vt = eng_vs_table(srv + RSX_BE_MAX_TEXTURES);
        sm = eng_smp_table(smp);
        if (gen == s_list_gen || tries) break;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE vsm = sm; vsm.ptr += (UINT64)RSX_BE_MAX_TEXTURES * s_smp_step;
    eng_bound_check();

    static int s_cur_ms, s_cur_out;
    int same_targets = s_cur_targets_valid && s_cur_nrt == nrt && s_cur_depth == depth && s_cur_ms == ms && !plane &&
                       s_cur_out == to_out;
    for (u32 k = 0; same_targets && k < nrt; k++) same_targets = s_cur_rt[k] == r->rt[k];
    if (plane) {
        /* the guest's target and the plane; the next draw binds its own again */
        D3D12_CPU_DESCRIPTOR_HANDLE dsv = obj_dsv(depth);
        const D3D12_CPU_DESCRIPTOR_HANDLE two[2] = { rtv[0], cpu_handle(s_plane_rtv, s_rtv_step, 0) };
        CALL(s_list, OMSetRenderTargets, 2, two, FALSE, &dsv);
        s_cur_targets_valid = 0;
    } else if (!same_targets) {
        s_cur_ms = ms; s_cur_out = to_out;
        D3D12_CPU_DESCRIPTOR_HANDLE dsv = ms ? obj_dsv_ms(depth) : obj_dsv(depth);
        CALL(s_list, OMSetRenderTargets, nrt, nrt ? rtv : NULL, FALSE, &dsv);
        for (u32 k = 0; k < RSX_BE_MAX_COLOR_TARGETS; k++) s_cur_rt[k] = k < nrt ? r->rt[k] : 0;
        s_cur_nrt = nrt; s_cur_depth = depth; s_cur_targets_valid = 1;
    }
    eng_bind_pso_topo(pso, r->topology);

    D3D12_VIEWPORT vp; D3D12_RECT sc;
    eng_vp_sc(r, factor, tw, th, &vp, &sc);
    eng_bind_vp_sc(&vp, &sc);
    if (r->stencil_ref != s_bound.sref) { CALL(s_list, OMSetStencilRef, r->stencil_ref); s_bound.sref = r->stencil_ref; }

    D3D12_GPU_VIRTUAL_ADDRESS vb_va, ib_va; u32 vleft;
    if (!eng_draw_buffers(r, &vb_va, &ib_va, &vleft)) { s_bound_ok = 0; return; }
    eng_bind_geometry(r, vb_va, ib_va, vleft);
    eng_bind_cb0(eng_cb_va(r->vs_cb_off, r->vs_cb_bytes));
    const D3D12_GPU_VIRTUAL_ADDRESS cb4 = eng_cb_va(r->ps_cb_off, r->ps_cb_bytes);
    if (cb4 != s_bound.cb4) { CALL(s_list, SetGraphicsRootConstantBufferView, 4, cb4); s_bound.cb4 = cb4; }
    eng_bind_table(1, &s_bound.t1, st);
    eng_bind_table(3, &s_bound.t3, vt);
    eng_bind_table(2, &s_bound.t2, sm);
    eng_bind_table(5, &s_bound.t5, vsm);

    const int query = s_qheap && r->vis && s_q_used < ENG_QUERIES_PER_SLOT;
    const u32 qi = s_slot * ENG_QUERIES_PER_SLOT + s_q_used;
    if (query) { CALL(s_list, BeginQuery, s_qheap, D3D12_QUERY_TYPE_OCCLUSION, qi); s_gt_queries++; }
    s_gt_draws++;
    if (s_reshade == 1) s_rs_verts += r->index_count ? r->index_count : r->vertex_count;
    if (r->index_count) CALL(s_list, DrawIndexedInstanced, r->index_count, 1, 0, 0, 0);
    else                CALL(s_list, DrawInstanced, r->vertex_count, 1, 0, 0);
    if (query) {
        CALL(s_list, EndQuery, s_qheap, D3D12_QUERY_TYPE_OCCLUSION, qi);
        const u32 lg = !ms ? 0u : s_ms_n == 2 ? 1u : s_ms_n == 4 ? 2u : 3u;
        s_q_vis[s_q_used++] = (r->vis - 1) | (scaled ? ENG_Q_SCALED : 0u) | (lg << ENG_Q_MS_SHIFT);
    }
    if (ms) for (u32 k = 0; k < nrt; k++) eng_ms_touch(r->rt[k], &sc);
    /* Object motion: the draw again, with last frame's constants beside
     * this frame's, into the object-motion target (see "object motion"). */
    if (r->vsp_bytes && g_rsx_motion_on && s_split && !to_out && !ms && real_depth && nrt &&
        s_pipe[r->pipeline - 1].desc.DepthStencilState.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL &&
        tw == sc_dim(s_width) && th == sc_dim(s_height)) {
        ID3D12PipelineState* vp = eng_vel_pso(r->pipeline, topo_class(r->topology));
        const u32 om = vp ? eng_temporal_target(&s_om_obj, DXGI_FORMAT_R32G32B32A32_FLOAT, tw, th) : 0;
        EngObj* oo = eng_obj(om);
        if (vp && oo) {
            res_transition(oo->res, &oo->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            bar_flush();
            const D3D12_CPU_DESCRIPTOR_HANDLE ort = obj_rtv(om);
            if (s_om_frame != s_present_no + 1u) {
                const float none[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                CALL(s_list, ClearRenderTargetView, ort, none, 0, NULL);
                s_om_frame = s_present_no + 1u;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE dsv = obj_dsv(depth);
            CALL(s_list, OMSetRenderTargets, 1, &ort, FALSE, &dsv);
            CALL(s_list, SetPipelineState, vp);
            CALL(s_list, SetGraphicsRootConstantBufferView, 6, eng_cb_va(r->vsp_off, r->vsp_bytes));
            if (s_reshade == 1) s_rs_verts += r->index_count ? r->index_count : r->vertex_count;
            if (r->index_count) CALL(s_list, DrawIndexedInstanced, r->index_count, 1, 0, 0, 0);
            else                CALL(s_list, DrawInstanced, r->vertex_count, 1, 0, 0);
            /* the next draw sets its own pipeline and targets; the rest it left bound still is */
            s_cur_pso = NULL; s_cur_nrt = ENG_NRT_OTHER;
            s_gt_draws++;
        }
    }
    if (up_after) {
        eng_upscale(dh);
        d0 = eng_obj(dh);
        d0->out_draw = 1; d0->out_cur = 1;
        eng_fg_keep_plain(dh);   /* frame generation: the frame before the interface */
    }
}

/* ---- incremental own-target snapshots --------------------------------------
 *
 * A draw that samples the colour target it renders into samples a snapshot
 * of it (eng_color_snapshot), refreshed at that point in the stream by a full
 * copy -- ~0.1 ms of GPU for a 4K RGBA16F target, and Drakengard 3's heat-haze
 * particles ask for ~95 a frame. Between two refreshes the target only
 * changes where the draws into it in between wrote, and those are recorded:
 * draw each of them again, same vertex shader and geometry, viewport and
 * scissor, with a pixel shader that copies the target's pixel into the
 * snapshot, and the snapshot equals the target everywhere again -- exactly,
 * at the cost of the draws' own footprints. Culling and depth are off in the
 * copy, so it covers at least every pixel the draw could have written; more
 * is harmless, those pixels are copies of an unchanged target. Anything else
 * that writes the target (a clear, a copy, an upload, a resolve, a draw with
 * it as a second attachment), more than 16 draws, or a refresh with no
 * earlier one in the same submit takes the full copy. RSX_SNAP_INCR=0: full
 * copies always. */

static ID3D12PipelineState* eng_copy_pso_build(u32 pipeline, int cls, DXGI_FORMAT fmt, int ms)
{
    ID3DBlob* ps_blob = ms ? s_snap_copy_ms_ps : s_snap_copy_ps;
    if (!ps_blob || !pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    ID3D12PipelineState** slot = ms ? &p->copy_pso_ms[cls] : &p->copy_pso[cls];
    DXGI_FORMAT* slot_fmt = ms ? &p->copy_fmt_ms[cls] : &p->copy_fmt[cls];
    int* failed = ms ? &p->copy_failed_ms[cls] : &p->copy_failed[cls];
    if (!p->vs || *failed) return NULL;
    if (*slot && *slot_fmt == fmt) return *slot;
    /* As eng_pso: built under no lock, published under it. */
    ID3D12PipelineState* pso = NULL;
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = p->desc;
        pd.InputLayout.pInputElementDescs = pd.InputLayout.NumElements ? p->il : NULL;
        pd.PS.pShaderBytecode = CALL0(ps_blob, GetBufferPointer);
        pd.PS.BytecodeLength = CALL0(ps_blob, GetBufferSize);
        pd.NumRenderTargets = 1;
        for (u32 r = 0; r < 8; r++) pd.RTVFormats[r] = DXGI_FORMAT_UNKNOWN;
        pd.RTVFormats[0] = fmt;
        memset(&pd.BlendState, 0, sizeof pd.BlendState);
        D3D12_RENDER_TARGET_BLEND_DESC* b = &pd.BlendState.RenderTarget[0];
        b->SrcBlend = D3D12_BLEND_ONE; b->DestBlend = D3D12_BLEND_ZERO; b->BlendOp = D3D12_BLEND_OP_ADD;
        b->SrcBlendAlpha = D3D12_BLEND_ONE; b->DestBlendAlpha = D3D12_BLEND_ZERO; b->BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b->LogicOp = D3D12_LOGIC_OP_NOOP;
        b->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        memset(&pd.DepthStencilState, 0, sizeof pd.DepthStencilState);
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        const D3D12_DEPTH_STENCILOP_DESC keep = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                                  D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS };
        pd.DepthStencilState.FrontFace = keep; pd.DepthStencilState.BackFace = keep;
        pd.DSVFormat = DXGI_FORMAT_UNKNOWN;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.PrimitiveTopologyType = cls == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                                 : cls == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                            : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        /* The multisampled twin's copy shader is compiled for the sample
         * count in use, so its states stay off the list. */
        HRESULT hr = ms ? CALL(s_dev, CreateGraphicsPipelineState, &pd, &IID_ID3D12PipelineState, (void**)&pso)
                        : eng_create_pso(&pd, &pso);
        AcquireSRWLockExclusive(&s_pipe_lock);
        if (*slot && *slot_fmt == fmt) { RELEASE(pso); pso = *slot; }
        else if (FAILED(hr)) {
            static int n = 0;
            if (n < 8 && ++n) fprintf(stderr, "[rsx engine/d3d12] snapshot-copy pipeline failed: 0x%08lX\n", (long)hr);
            *failed = 1; pso = NULL;
        } else if (ms && ps_blob != s_snap_copy_ms_ps) {
            RELEASE(pso);   /* the sample count changed meanwhile: stale */
        } else {
            /* A format change leaves the old one to any list still naming it. */
            *slot = pso; *slot_fmt = fmt;
        }
        ReleaseSRWLockExclusive(&s_pipe_lock);
    }
    return pso;
}

/* Copy pipelines are built on a thread of their own: a pipeline state is
 * milliseconds of driver compile, and on the walker each first use was a
 * hitch. Until one is ready its refreshes take the full copy. With
 * RSX_ASYNC_SHADERS=0 (the replays) they are built in place. */
static SRWLOCK s_cp_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_cp_cv = CONDITION_VARIABLE_INIT;
static struct { u32 pipeline; int cls; DXGI_FORMAT fmt; int ms; } s_cp_req[256];
static u32 s_cp_head, s_cp_tail;      /* ring of requests */
static int s_cp_thread_started;
static DWORD WINAPI eng_copy_pso_worker(LPVOID arg)
{
    (void)arg;
    for (;;) {
        AcquireSRWLockExclusive(&s_cp_lock);
        while (s_cp_head == s_cp_tail) SleepConditionVariableSRW(&s_cp_cv, &s_cp_lock, INFINITE, 0);
        const u32 i = s_cp_head++ % 256u;
        const u32 pl = s_cp_req[i].pipeline; const int cls = s_cp_req[i].cls; const DXGI_FORMAT fmt = s_cp_req[i].fmt;
        const int ms = s_cp_req[i].ms;
        ReleaseSRWLockExclusive(&s_cp_lock);
        eng_copy_pso_build(pl, cls, fmt, ms);
    }
    return 0;
}
static ID3D12PipelineState* eng_copy_pso(u32 pipeline, int cls, DXGI_FORMAT fmt, int ms)
{
    if (!(ms ? s_snap_copy_ms_ps : s_snap_copy_ps) || !pipeline || pipeline > s_pipe_count) return NULL;
    EngPipeline* p = &s_pipe[pipeline - 1];
    if (!p->vs || (ms ? p->copy_failed_ms[cls] : p->copy_failed[cls])) return NULL;
    if (ms) { if (p->copy_pso_ms[cls] && p->copy_fmt_ms[cls] == fmt) return p->copy_pso_ms[cls]; }
    else    { if (p->copy_pso[cls] && p->copy_fmt[cls] == fmt) return p->copy_pso[cls]; }
    static int async = -1;
    if (async < 0) { const char* e = getenv("RSX_ASYNC_SHADERS"); async = !(e && e[0] == '0'); }
    if (!async) return eng_copy_pso_build(pipeline, cls, fmt, ms);
    /* Ask once per (pipeline, class, format, variant): requests[] remembers. */
    static struct { u32 pipeline; int cls; DXGI_FORMAT fmt; int ms; } asked[1024];
    static u32 nasked;
    for (u32 i = 0; i < nasked; i++)
        if (asked[i].pipeline == pipeline && asked[i].cls == cls && asked[i].fmt == fmt && asked[i].ms == ms) return NULL;
    if (nasked < 1024) { asked[nasked].pipeline = pipeline; asked[nasked].cls = cls; asked[nasked].fmt = fmt; asked[nasked].ms = ms; nasked++; }
    AcquireSRWLockExclusive(&s_cp_lock);
    if (!s_cp_thread_started) {
        HANDLE th = CreateThread(NULL, 1u << 20, eng_copy_pso_worker, NULL, 0, NULL);
        if (th) { SetThreadDescription(th, L"rsx copy pipelines"); CloseHandle(th); s_cp_thread_started = 1; }
    }
    if (s_cp_thread_started && s_cp_tail - s_cp_head < 256u) {
        const u32 i = s_cp_tail++ % 256u;
        s_cp_req[i].pipeline = pipeline; s_cp_req[i].cls = cls; s_cp_req[i].fmt = fmt; s_cp_req[i].ms = ms;
        WakeConditionVariable(&s_cp_cv);
    }
    ReleaseSRWLockExclusive(&s_cp_lock);
    return NULL;
}

/* Draw r's geometry into snapshot S with the copy shader reading target T. */
static int eng_encode_copy_draw(const EngRecord* r, u32 T, u32 S)
{
    EngObj* t = eng_owner(T); EngObj* sn = eng_owner(S);
    if (!t || !sn || !sn->has_rtv) return 0;
    /* From the twin while it holds draws the target lacks. A snapshot used
     * to resolve the whole twin first: at 4K, ~25 snapshots a frame, that
     * resolve was the largest single item of the MSAA frame's GPU time. */
    const int ms = t->ms && t->ms_dirty;
    ID3D12PipelineState* pso = eng_copy_pso(r->pipeline, topo_class(r->topology), sn->fmt, ms);
    if (!pso) return 0;
    D3D12_GPU_VIRTUAL_ADDRESS vb_va, ib_va; u32 vleft;
    if (!eng_draw_buffers(r, &vb_va, &ib_va, &vleft)) return 0;
    D3D12_CPU_DESCRIPTOR_HANDLE srv[ENG_SRV_TABLE];
    for (u32 u = 0; u < ENG_SRV_TABLE; u++) srv[u] = obj_srv(0);
    srv[0] = ms ? obj_srv_ms((u32)(t - s_obj) + 1) : obj_srv(T);
    u32 vt_h[RSX_BE_MAX_VERTEX_TEXTURES] = {0};
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) {
        EngObj* o = eng_owner(r->vtex[u]);
        if (o && o != t && o != sn) { srv[RSX_BE_MAX_TEXTURES + u] = obj_srv(r->vtex[u]); vt_h[u] = r->vtex[u]; }
    }
    int smp[ENG_SRV_TABLE];
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) smp[u] = r->samp[u];
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) smp[RSX_BE_MAX_TEXTURES + u] = r->vsamp[u];

    if (ms) res_transition(t->ms, &t->ms_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    else    res_transition(t->res, &t->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    res_transition(sn->res, &sn->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) if (vt_h[u]) obj_transition(vt_h[u], ENG_SHADER_READ);
    bar_flush();
    eng_use_main_rootsig();
    /* The tables before what is bound: as eng_encode_draw. */
    D3D12_GPU_DESCRIPTOR_HANDLE st, vt, sm;
    for (int tries = 0;; tries++) {
        const u32 gen = s_list_gen;
        st = eng_ps_table(srv);
        vt = eng_vs_table(srv + RSX_BE_MAX_TEXTURES);
        sm = eng_smp_table(smp);
        if (gen == s_list_gen || tries) break;
    }
    eng_bound_check();
    if (!s_cur_targets_valid || s_cur_nrt != ENG_NRT_COPY || s_cur_rt[0] != S) {
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = obj_rtv(S);
        CALL(s_list, OMSetRenderTargets, 1, &rtv, FALSE, NULL);
        s_cur_targets_valid = 1; s_cur_nrt = ENG_NRT_COPY; s_cur_rt[0] = S;
    }
    eng_bind_pso_topo(pso, r->topology);
    D3D12_VIEWPORT vp; D3D12_RECT sc;
    eng_vp_sc(r, eng_obj_scaled(T) ? s_scale : 1.0f, t->w, t->h, &vp, &sc);
    eng_bind_vp_sc(&vp, &sc);
    eng_bind_geometry(r, vb_va, ib_va, vleft);
    eng_bind_cb0(eng_cb_va(r->vs_cb_off, r->vs_cb_bytes));
    if (s_bound.cb4 == ~0ull) { CALL(s_list, SetGraphicsRootConstantBufferView, 4, s_zero_va); s_bound.cb4 = s_zero_va; }
    D3D12_GPU_DESCRIPTOR_HANDLE vsm = sm; vsm.ptr += (UINT64)RSX_BE_MAX_TEXTURES * s_smp_step;
    eng_bind_table(1, &s_bound.t1, st);
    eng_bind_table(3, &s_bound.t3, vt);
    eng_bind_table(2, &s_bound.t2, sm);
    eng_bind_table(5, &s_bound.t5, vsm);
    if (s_reshade == 1) s_rs_verts += r->index_count ? r->index_count : r->vertex_count;
    if (r->index_count) CALL(s_list, DrawIndexedInstanced, r->index_count, 1, 0, 0, 0);
    else                CALL(s_list, DrawInstanced, r->vertex_count, 1, 0, 0);
    s_snap_copy_draws++;
    return 1;
}

static int src_ok_for_sync(u32 T, u32 S)
{
    EngObj* t = eng_owner(T); EngObj* sn = eng_owner(S);
    /* (not a display buffer with a full-size image: its draws may be in that) */
    return t && sn && sn->has_rtv && t->w == sn->w && t->h == sn->h && t->fmt == sn->fmt && !t->out;
}

static void eng_pass_mark(const EngRecord* r, u64* cur_key)
{
    int kind; u32 h1, h2 = 0;
    switch (r->kind) {
    case ENG_REC_DRAW:          kind = 0; h1 = r->nrt ? r->rt[0] : 0; h2 = r->depth; break;
    case ENG_REC_CLEAR_COLOR:   kind = 1; h1 = r->rt[0]; break;
    case ENG_REC_CLEAR_DS:
    case ENG_REC_CLEAR_DS_RECT: kind = 2; h1 = r->depth; break;
    case ENG_REC_COLOR_COPY:    kind = 3; h1 = r->resolve_dst; break;
    case ENG_REC_DEPTH_RESOLVE: kind = 4; h1 = r->resolve_dst; break;
    default:                    kind = 5; h1 = 0; break;
    }
    const u64 key = ((u64)kind << 56) | ((u64)(h1 & 0xFFFFFFu) << 24) | (h2 & 0xFFFFFFu);
    u32* n = &s_pass_n[s_slot];
    if (key != *cur_key && *n < ENG_PASS_MAX) {
        CALL(s_list, EndQuery, s_pheap, D3D12_QUERY_TYPE_TIMESTAMP, s_slot * (ENG_PASS_MAX + 1u) + *n);
        EngPassDesc* d = &s_pass[s_slot][*n];
        memset(d, 0, sizeof *d);
        d->kind = (u8)kind; d->nrt = (u8)(kind == 0 ? r->nrt : 0);
        EngObj* o = eng_owner(h1 ? h1 : h2);
        if (o) { d->w = (u16)o->w; d->h = (u16)o->h; d->fmt = (u32)o->fmt; }
        (*n)++;
        *cur_key = key;
    }
    if (kind == 0 && *n) s_pass[s_slot][*n - 1].draws++;
}

/* Where the encoder is in the batch being encoded (s_eb). */
enum { ENG_SY_MAX = 8, ENG_SY_DRAWS = 16 };
static struct {
    int begun;        /* its list is open */
    u32 at;           /* records encoded */
    u32 copied;       /* and copies made */
    u64 pass_key;
    /* Per target with a snapshot: whether the snapshot was brought up to date
     * earlier in this submit, and the draws into the target since. */
    struct { u32 surf, snap, n; int valid; u32 idx[ENG_SY_DRAWS]; } sy[ENG_SY_MAX];
    u32 nsy;
} s_enc;

static u64 s_tr_d0; static u32 s_tr_cur;
static void eng_poll_submits(void);
static void eng_encode_begin(void)
{
    s_slot = s_eb->seq % ENG_FRAMES;
    fence_wait(s_alloc_fence[s_slot]);
    eng_poll_submits();   /* read query results before reusing this slot */
    if (tr_on()) {
        const u32 k = s_eb->seq % 256u;
        memset(&s_trs[k], 0, sizeof s_trs[k]);
        s_trs[k].seq = s_eb->seq + 1; s_trs[k].frame = s_tr_frame; s_trs[k].enc = tr_now();
        s_tr_d0 = s_gt_draws; s_tr_cur = k + 1;
    }
    eng_list_begin();
    s_enc.begun = 1; s_enc.at = 0; s_enc.copied = 0; s_enc.nsy = 0; s_enc.pass_key = ~0ull;
}

/* The batch's records up to `to`. */
static void eng_encode_records(u32 to)
{
    if (!s_enc.begun) eng_encode_begin();
    EngRecord* const rec = s_eb->rec;
    /* g_rsx_snap_incr: -1 until read from RSX_SNAP_INCR; the host A/B (DOD3_AB=snapincr) flips it. */
    if (g_rsx_snap_incr < 0) { const char* e = getenv("RSX_SNAP_INCR"); g_rsx_snap_incr = !(e && e[0] == '0'); }
    const int incr = g_rsx_snap_incr;
    for (; s_enc.at < to; s_enc.at++) {
        const u32 i = s_enc.at;
        const EngRecord* r = &rec[i];
        if (s_pheap) eng_pass_mark(r, &s_enc.pass_key);
        if (r->kind == ENG_REC_COLOR_COPY) {
            const u32 T = r->depth, S = r->resolve_dst;
            /* The copy draws read the twin while it is the newer of the two
             * (eng_encode_copy_draw); only the full copy needs the target
             * itself brought up to date. */
            EngObj* tobj = eng_owner(T);
            const int tms = g_rsx_ms_twin > 0 && tobj && tobj->ms && tobj->ms_dirty;
            if (!tms && tobj && tobj->ms && tobj->ms_dirty) eng_ms_resolve((u32)(tobj - s_obj) + 1);   /* RSX_MS_TWIN=0: as before */
            u32 k = 0;
            while (k < s_enc.nsy && s_enc.sy[k].surf != T) k++;
            int done = 0;
            EngObj* sobj = eng_owner(S);
            { static int dbg = -1; if (dbg < 0) dbg = getenv("RSX_SNAP_DEBUG") ? 1 : 0;
              static unsigned nd = 0;
              if (dbg && nd++ < 60)
                  fprintf(stderr, "[snap-debug] rec %u T=%u S=%u: entry %s valid %d snap-match %d rtv %d pending %u\n",
                          i, T, S, k < s_enc.nsy ? "yes" : "no", k < s_enc.nsy ? s_enc.sy[k].valid : -1, k < s_enc.nsy ? (s_enc.sy[k].snap == S) : -1,
                          sobj ? sobj->has_rtv : -1, k < s_enc.nsy ? s_enc.sy[k].n : 0); }
            int ready = 1;
            if (incr && k < s_enc.nsy && s_enc.sy[k].valid && s_enc.sy[k].snap == S && sobj && sobj->has_rtv) {
                /* Every copy pipeline ready, or the full copy this time. */
                for (u32 j = 0; j < s_enc.sy[k].n; j++)
                    if (!eng_copy_pso(rec[s_enc.sy[k].idx[j]].pipeline, topo_class(rec[s_enc.sy[k].idx[j]].topology), sobj->fmt, tms)) { ready = 0; break; }
            }
            if (incr && ready && k < s_enc.nsy && s_enc.sy[k].valid && s_enc.sy[k].snap == S && sobj && sobj->has_rtv) {
                done = 1;
                for (u32 j = 0; j < s_enc.sy[k].n; j++)
                    if (!eng_encode_copy_draw(&rec[s_enc.sy[k].idx[j]], T, S)) { done = 0; break; }
            }
            if (done) {
                s_snap_incr_n++;
                static int said = 0;
                if (said < 2 && ++said)
                    fprintf(stderr, "[rsx engine/d3d12] own-target snapshot brought up to date by %u copy draw(s) instead of a full copy\n",
                            s_enc.sy[k].n);
            }
            else if (tobj && sobj && eng_reads_out(tobj)) {
                /* A display buffer whose frame is its full-size image: the
                 * snapshot (scene-sized) is that image, filtered down. */
                ID3D12PipelineState* bp = sobj->has_rtv ? eng_blit_pso_for(sobj->fmt) : NULL;
                if (bp) {
                    res_transition(tobj->out, &tobj->out_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    res_transition(sobj->res, &sobj->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    bar_flush();
                    eng_fullscreen_pass(bp, obj_rtv(S), sobj->w, sobj->h, obj_srv_out((u32)(tobj - s_obj) + 1));
                }
            }
            else {
                EngObj* src = eng_owner(T); EngObj* dst = sobj;
                if (src && dst) {
                    if (tms) eng_ms_resolve((u32)(src - s_obj) + 1);
                    res_transition(src->res, &src->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    res_transition(dst->res, &dst->state, D3D12_RESOURCE_STATE_COPY_DEST);
                    bar_flush();
                    CALL(s_list, CopyResource, dst->res, src->res);
                    s_snap_full_n++;
                }
            }
            if (k == s_enc.nsy && s_enc.nsy < ENG_SY_MAX) s_enc.nsy++;
            if (k < s_enc.nsy) { s_enc.sy[k].surf = T; s_enc.sy[k].snap = S; s_enc.sy[k].n = 0; s_enc.sy[k].valid = (src_ok_for_sync(T, S)); }
            continue;
        }
        /* Writes to a tracked target: a draw as attachment A is replayable,
         * anything else is not. */
        for (u32 k = 0; k < s_enc.nsy; k++) {
            if (!s_enc.sy[k].valid) continue;
            const u32 T = s_enc.sy[k].surf, S = s_enc.sy[k].snap;
            switch (r->kind) {
            case ENG_REC_DRAW:
                for (u32 a = 0; a < r->nrt && a < RSX_BE_MAX_COLOR_TARGETS; a++) {
                    if (r->rt[a] == S) s_enc.sy[k].valid = 0;
                    if (r->rt[a] != T) continue;
                    if (a == 0 && s_enc.sy[k].n < ENG_SY_DRAWS) s_enc.sy[k].idx[s_enc.sy[k].n++] = i;
                    else s_enc.sy[k].valid = 0;
                }
                break;
            case ENG_REC_CLEAR_COLOR:
                if (r->rt[0] == T || r->rt[0] == S) s_enc.sy[k].valid = 0;
                break;
            case ENG_REC_DEPTH_RESOLVE:
                if (r->resolve_dst == T || r->resolve_dst == S) s_enc.sy[k].valid = 0;
                break;
            case ENG_REC_UPLOAD:
                if (r->depth == T || r->depth == S) s_enc.sy[k].valid = 0;
                break;
            default:
                break;
            }
        }
        switch (r->kind) {
        case ENG_REC_DRAW:
            eng_encode_draw(r);
            break;
        case ENG_REC_UPLOAD: {
            EngObj* o = eng_owner(r->depth);
            if (o && o->ms) { if (o->ms_dirty) eng_ms_resolve((u32)(o - s_obj) + 1); o->ms_stale = 1; }
            if (o && o->out) o->out_cur = o->out_draw = 0;   /* the guest's own pixels are the image now */
            eng_encode_upload(r);
            break; }
        case ENG_REC_CLEAR_COLOR: {
            EngObj* o = eng_owner(r->rt[0]);
            if (!o || !o->has_rtv) break;
            obj_transition(r->rt[0], D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (o->ms) res_transition(o->ms, &o->ms_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            bar_flush();
            CALL(s_list, ClearRenderTargetView, obj_rtv(r->rt[0]), r->clear_rgba, 0, NULL);
            if (o->ms) {   /* both cleared: nothing to resolve or refresh */
                const u32 oh = (u32)(o - s_obj) + 1;
                CALL(s_list, ClearRenderTargetView, obj_rtv_ms(oh), r->clear_rgba, 0, NULL);
                o->ms_dirty = 0; o->ms_stale = 0;
            }
            if (o->out) {   /* a display buffer: both of its images */
                res_transition(o->out, &o->out_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                bar_flush();
                CALL(s_list, ClearRenderTargetView, obj_rtv_out((u32)(o - s_obj) + 1), r->clear_rgba, 0, NULL);
            }
            break; }
        case ENG_REC_CLEAR_DS:
        case ENG_REC_CLEAR_DS_RECT: {
            EngObj* z = eng_owner(r->depth);
            if (!z || !z->has_dsv) break;
            D3D12_CLEAR_FLAGS f = 0;
            if (r->clear_flags & RSX_BE_CLEAR_DEPTH)   f |= D3D12_CLEAR_FLAG_DEPTH;
            if (r->clear_flags & RSX_BE_CLEAR_STENCIL) f |= D3D12_CLEAR_FLAG_STENCIL;
            if (!f) break;
            /* the scene's depth, about to go: kept for the upscaler first */
            if ((f & D3D12_CLEAR_FLAG_DEPTH) && r->depth == s_scene_depth && s_zdraws) {
                if (s_reshade == 1) {   /* once: which way the title's depth runs */
                    static int said;
                    if (!said++ && s_zpipe && s_zpipe <= s_pipe_count) {
                        const D3D12_COMPARISON_FUNC fn = s_pipe[s_zpipe - 1].desc.DepthStencilState.DepthFunc;
                        const int near0 = fn == D3D12_COMPARISON_FUNC_LESS || fn == D3D12_COMPARISON_FUNC_LESS_EQUAL;
                        fprintf(stderr, "[RSX d3d12] ReShade: the scene's depth is cleared to %.3f between its groups and drawn with "
                                        "depth test %d (%s): %s\n", (double)r->clear_depth, (int)fn,
                                near0 ? "less" : fn == D3D12_COMPARISON_FUNC_GREATER || fn == D3D12_COMPARISON_FUNC_GREATER_EQUAL ? "greater" : "other",
                                near0 && r->clear_depth > 0.5f ? "0 near, 1 far" : !near0 && r->clear_depth < 0.5f ? "reversed, 1 near, 0 far" : "unclear");
                    }
                }
                eng_scene_depth_keep();
                s_zdraws = 0;
                z = eng_owner(r->depth);
                if (!z) break;
            }
            const u32 zh = (u32)(z - s_obj) + 1;
            if (g_rsx_ms_lazy_clear < 0) { const char* e = getenv("RSX_MS_LAZY_CLEAR"); g_rsx_ms_lazy_clear = !(e && e[0] == '0'); }
            const int lazy = g_rsx_ms_lazy_clear && z->ms && r->kind == ENG_REC_CLEAR_DS;
            if (!lazy) {
                if (z->zc_flags) eng_ms_clear_due(zh);   /* a rectangle after it */
                obj_transition(r->depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            }
            if (z->ms) res_transition(z->ms, &z->ms_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            bar_flush();
            if (r->kind == ENG_REC_CLEAR_DS_RECT) {
                u32 x = r->clear_rect[0], y = r->clear_rect[1], w = r->clear_rect[2], h = r->clear_rect[3];
                if (x >= z->w || y >= z->h) break;
                if (x + w > z->w) w = z->w - x;
                if (y + h > z->h) h = z->h - y;
                D3D12_RECT rc = { (LONG)x, (LONG)y, (LONG)(x + w), (LONG)(y + h) };
                CALL(s_list, ClearDepthStencilView, obj_dsv(r->depth), f, r->clear_depth, r->clear_stencil, 1, &rc);
                if (z->ms) CALL(s_list, ClearDepthStencilView, obj_dsv_ms(zh), f, r->clear_depth, r->clear_stencil, 1, &rc);
            } else {
                if (!lazy) CALL(s_list, ClearDepthStencilView, obj_dsv(r->depth), f, r->clear_depth, r->clear_stencil, 0, NULL);
                else {
                    z->zc_flags |= (u32)f;
                    if (f & D3D12_CLEAR_FLAG_DEPTH) z->zc_depth = r->clear_depth;
                    if (f & D3D12_CLEAR_FLAG_STENCIL) z->zc_stencil = r->clear_stencil;
                }
                if (z->ms) {
                    CALL(s_list, ClearDepthStencilView, obj_dsv_ms(zh), f, r->clear_depth, r->clear_stencil, 0, NULL);
                    if (f == (D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL)) z->ms_stale = 0;
                    if (f & D3D12_CLEAR_FLAG_DEPTH) z->ms_znewer = 0;
                }
            }
            break; }
        case ENG_REC_COLOR_COPY: {
            EngObj* src = eng_owner(r->depth); EngObj* dst = eng_owner(r->resolve_dst);
            if (!src || !dst) break;
            if (src->ms && src->ms_dirty) eng_ms_resolve((u32)(src - s_obj) + 1);
            res_transition(src->res, &src->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            res_transition(dst->res, &dst->state, D3D12_RESOURCE_STATE_COPY_DEST);
            bar_flush();
            CALL(s_list, CopyResource, dst->res, src->res);
            break; }
        case ENG_REC_DEPTH_RESOLVE: {
            EngObj* src = eng_owner(r->depth); EngObj* dst = eng_owner(r->resolve_dst);
            ID3D12PipelineState* pso = r->resolve_packed ? s_depth_pack_pso : s_depth_pso;
            if (!src || !dst || !dst->has_rtv || !pso) break;
            /* An MSAA depth twin with passes the target lacks holds the depth:
             * its first sample, whatever the copy's size. A copy smaller than
             * the target is the top-left region the title's texture covers.
             * Drakengard 3 draws its 512x512 shadow maps into a depth target
             * the size of the frame (every depth target is at least that) and
             * a colour target of that size an earlier pass left at the same
             * address, so with MSAA on the pass is multisampled; the shadow
             * map was then read from the single-sampled target, which that
             * pass never wrote, and nothing cast a shadow. */
            ID3D12PipelineState* pms = r->resolve_packed ? s_depth_pack_ms_pso : s_depth_ms_pso;
            if (src->ms && pms && src->ms_znewer && !src->ms_stale) {
                res_transition(src->ms, &src->ms_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                res_transition(dst->res, &dst->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                bar_flush();
                eng_fullscreen_pass(pms, obj_rtv(r->resolve_dst), dst->w, dst->h, obj_srv_ms((u32)(src - s_obj) + 1));
                break;
            }
            if (src->zc_flags) eng_ms_clear_due((u32)(src - s_obj) + 1);
            res_transition(src->res, &src->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            res_transition(dst->res, &dst->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            bar_flush();
            eng_fullscreen_pass(pso, obj_rtv(r->resolve_dst), dst->w, dst->h, obj_srv(r->depth));
            break; }
        }
    }
}

/* The last of the batch: what its list ends with. */
int g_rsx_ms_carry = -1;   /* RSX_MS_CARRY; a host may switch it in a run */
static void eng_encode_end(int present)
{
    /* Every twin's draws into its target before a present; what the next
     * list reads is resolved there (eng_encode_records). */
    if (g_rsx_ms_carry < 0) { const char* e = getenv("RSX_MS_CARRY"); g_rsx_ms_carry = !(e && e[0] == '0'); }
    if (present || !g_rsx_ms_carry) eng_ms_resolve_all();
    /* Close the last pass. */
    if (s_pheap && s_pass_n[s_slot])
        CALL(s_list, EndQuery, s_pheap, D3D12_QUERY_TYPE_TIMESTAMP, s_slot * (ENG_PASS_MAX + 1u) + s_pass_n[s_slot]);
}

/* ---- submit ---------------------------------------------------------------- */

/* The batch's copies into the vertex pages, those not made yet, as a list of
 * their own to execute before the open one; NULL if there are none. Pages are
 * buffers: they decay to the common state after every execute, so the first
 * copy needs no barrier and the list ends with the one to what draws read. */
static ID3D12GraphicsCommandList* eng_copy_list(void)
{
    const u32 n = (u32)ReadAcquire(&s_eb->copy_n);
    if (s_enc.copied >= n) return NULL;
    /* (a second one in this slot: after a flush, which waited) */
    fence_wait(s_calloc_fence[s_slot]);
    if (!s_calloc[s_slot] &&
        FAILED(CALL(s_dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&s_calloc[s_slot])))
        return NULL;
    CALL0(s_calloc[s_slot], Reset);
    if (!s_clist) {
        if (FAILED(CALL(s_dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_calloc[s_slot], NULL,
                        &IID_ID3D12GraphicsCommandList, (void**)&s_clist))) { s_clist = NULL; return NULL; }
    } else CALL(s_clist, Reset, s_calloc[s_slot], NULL);
    u64 touched = 0;
    for (; s_enc.copied < n; s_enc.copied++) {
        const u32 k = s_enc.copied, pg = s_eb->copy[k].page - 1;
        const EngStage* st = eng_stage_at(s_eb->copy[k].from);
        if (!st || !s_vpage[pg].res) continue;
        CALL(s_clist, CopyBufferRegion, s_vpage[pg].res, s_eb->copy[k].off, st->res, s_eb->copy[k].from - st->base, s_eb->copy[k].bytes);
        touched |= (u64)1 << pg;
    }
    D3D12_RESOURCE_BARRIER bar[VB_PAGES]; u32 nb = 0;
    for (u32 pg = 0; pg < VB_PAGES; pg++) {
        if (!((touched >> pg) & 1u)) continue;
        memset(&bar[nb], 0, sizeof bar[nb]);
        bar[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bar[nb].Transition.pResource = s_vpage[pg].res;
        bar[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bar[nb].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        bar[nb].Transition.StateAfter = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER;
        nb++;
    }
    if (nb) CALL(s_clist, ResourceBarrier, nb, bar);
    return SUCCEEDED(CALL0(s_clist, Close)) ? s_clist : NULL;
}

static void eng_present_order(void);   /* below: the present handed to its thread first, for ReShade */

/* Close and execute the open list; signal the batch's fence (0: the list
 * goes on in another, and it is a value between). Rings and queries of the
 * list are the caller's to account for. */
static u64 eng_submit_list(u64 batch_fence)
{
    bar_flush();
    if (s_q_used && s_qread)
        CALL(s_list, ResolveQueryData, s_qheap, D3D12_QUERY_TYPE_OCCLUSION, s_slot * ENG_QUERIES_PER_SLOT, s_q_used,
             s_qread, (UINT64)s_slot * ENG_QUERIES_PER_SLOT * 8u);
    if (s_pheap && s_pass_n[s_slot])
        CALL(s_list, ResolveQueryData, s_pheap, D3D12_QUERY_TYPE_TIMESTAMP, s_slot * (ENG_PASS_MAX + 1u), s_pass_n[s_slot] + 1u,
             s_pread, (UINT64)s_slot * (ENG_PASS_MAX + 1u) * 8u);
    if (s_tsheap) {
        CALL(s_list, EndQuery, s_tsheap, D3D12_QUERY_TYPE_TIMESTAMP, s_slot * 2u + 1u);
        CALL(s_list, ResolveQueryData, s_tsheap, D3D12_QUERY_TYPE_TIMESTAMP, s_slot * 2u, 2, s_tsread, (UINT64)s_slot * 16u);
    }
    HRESULT hr = CALL0(s_list, Close);
    if (SUCCEEDED(hr) && s_list_bad_copy && s_copy_strict_test) hr = E_INVALIDARG;   /* as a runtime without the relaxation fails it */
    s_list_bad_copy = 0;
    s_list_open = 0;
    int copies = 0;
    if (FAILED(hr)) {
        fprintf(stderr, "[rsx engine/d3d12] command list Close failed: 0x%08lX (removed 0x%08lX)\n",
                (long)hr, (long)CALL0(s_dev, GetDeviceRemovedReason));
        eng_gpu_lost("a command list's close");
        s_ready = 0;
    } else {
        eng_present_order();
        ID3D12CommandList* lists[2] = { (ID3D12CommandList*)eng_copy_list(), (ID3D12CommandList*)s_list };
        copies = lists[0] != NULL;
        if (s_tsheap) QueryPerformanceCounter(&s_ts_slot[s_slot].cpu_exec);
        s_ts_slot[s_slot].tr = 0;
        EngTrSub* ts = tr_on() && s_tr_cur ? &s_trs[s_tr_cur - 1] : NULL;
        if (ts) { s_ts_slot[s_slot].tr = s_tr_cur; ts->exec = tr_now(); ts->recs = s_enc.at; ts->queries = s_q_used; ts->draws = (u32)(s_gt_draws - s_tr_d0); ts->wait = s_submit_kind; ts->rec = s_tr_first; s_tr_first = 0; }
        CALL(s_queue, ExecuteCommandLists, copies ? 2u : 1u, copies ? lists : lists + 1);
        if (ts) ts->done = tr_now();
    }
    u64 f = batch_fence;
    if (f) { CALL(s_queue, Signal, s_fence, f); s_fence_exec = f; s_fence_sub = 0; }
    else f = fence_signal();
    if (FAILED(hr)) return f;
    s_alloc_fence[s_slot] = f;
    if (copies) s_calloc_fence[s_slot] = f;
    if (s_tsheap) { s_ts_slot[s_slot].fence = f; s_ts_slot[s_slot].kind = s_submit_kind; }
    return f;
}

/* The queries of the list about to be submitted, for eng_poll_submits. */
static void eng_sub_queries(EngSubmit* sub)
{
    sub->q_slot = s_slot; sub->q_count = s_q_used;
    if (s_q_used) {
        sub->q_vis = (u32*)malloc(s_q_used * sizeof(u32));
        if (sub->q_vis) memcpy(sub->q_vis, s_q_vis, s_q_used * sizeof(u32)); else sub->q_count = 0;
    }
}

/* Submit the batch being encoded, all of whose records are. */
static void eng_batch_submit(void)
{
    eng_sub_queries(s_eb->sub);
    s_submit_kind = s_eb->wait;
    eng_submit_list(s_eb->fence);
    s_submit_kind = 0;
    s_enc.begun = 0; s_enc.at = 0;
}

/* ---- the encoder thread ------------------------------------------------------
 *
 * Turning the records into a command list -- barriers, tables, pipeline
 * states, the driver behind each -- and submitting it is as much work as
 * recording them, a millisecond to four a frame, and it was all done on the
 * walker at the submit. A thread of its own does it (by default;
 * RSX_ENCODE_THREAD=0: the walker, as before) while the walker goes on:
 * every ENG_PUB records, and at each submit, the
 * walker hands over what it recorded; the encoder appends it to the open list
 * and, when the batch is closed, submits it. The records, their order and
 * where the lists end are the same, and so is the picture. What the walker
 * waits for is as before: the fence of a submit whose reports it needs, and
 * at a present the encoder itself (eng_enc_drain), after which the walker has
 * the open list to itself and ends it with the present passes.
 *
 * Whose is what: the encoder has the list, the rings, the queries of the
 * list, the objects' states and everything else eng_encode_* keeps; the
 * walker the tables (objects, views, samplers, buffers, stage chunks), where
 * it only fills slots no record in flight names and frees them by the fence
 * of the batch that may (known before the batch is submitted). Where the
 * walker needs the list -- a present, a readback, resources made again -- it
 * drains the encoder first. Not used while the scene is drawn at another
 * size than the frame (an upscaler): that code makes and releases objects as
 * it encodes, and reads the draw engine's view; nor with frame generation or
 * ReShade (eng_enc_wanted).
 * Opt-in from its start (d8665b2b) as new code; on by default now, as the
 * Vulkan engine's encoder is. */
#define ENG_PUB 16u
static __declspec(align(64)) volatile LONG s_tick;     /* bumped by the walker when there is work */
static __declspec(align(64)) volatile LONG s_tock;     /* the last of those the encoder is done with */
static __declspec(align(64)) volatile LONG s_ebi;      /* batches submitted */
static __declspec(align(64)) volatile LONG s_enc_sleep;
static volatile LONG s_enc_waited, s_enc_quit;
static __declspec(align(64)) LONG s_wbi;               /* the batch being recorded */
static u32 s_pub_at;                                   /* records of it handed over */
static HANDLE s_enc_thread;
int g_rsx_encode_thread = -1;   /* RSX_ENCODE_THREAD; a host may switch it in a run */
static u64 s_spin_cycles;

/* A short spin (about 40 us) before a sleep: the other side is usually a few
 * records away, and a sleep and its wake cost more than that. */
static int spin_while_equal(volatile LONG* v, LONG seen)
{
    const u64 t0 = __rdtsc();
    while (ReadAcquire(v) == seen) {
        if (__rdtsc() - t0 > s_spin_cycles) return 0;
        YieldProcessor();
    }
    return 1;
}

/* Everything handed over so far. */
static void eng_enc_run(void)
{
    for (;;) {
        EngBatch* b = s_eb;
        const LONG closed = ReadAcquire(&b->closed);   /* before pub, which is then the last */
        const u32 n = (u32)ReadAcquire(&b->pub);
        if (s_enc.at < n && s_ready) eng_encode_records(n);
        if (!closed) return;
        if (s_ready && s_enc.begun) {
            eng_encode_end(0);
            eng_batch_submit();
        } else {   /* the device is gone */
            CALL(s_queue, Signal, s_fence, b->fence);
            s_fence_exec = b->fence; s_fence_sub = 0;
            s_enc.begun = 0; s_enc.at = 0;
        }
        b->pub = 0; b->closed = 0;
        s_eb = &s_batch[(u32)(s_ebi + 1) % ENG_BATCHES];
        WriteRelease(&s_ebi, s_ebi + 1);
    }
}

static DWORD WINAPI eng_encoder(LPVOID arg)
{
    (void)arg;
    LONG seen = 0;
    s_enc_tid = GetCurrentThreadId();
    for (;;) {
        const LONG t = ReadAcquire(&s_tick);
        if (t == seen) {
            if (!spin_while_equal(&s_tick, seen)) {
                InterlockedExchange(&s_enc_sleep, 1);
                if (ReadAcquire(&s_tick) == seen) WaitOnAddress(&s_tick, &seen, sizeof seen, INFINITE);
                InterlockedExchange(&s_enc_sleep, 0);
            }
            continue;
        }
        if (s_enc_quit) return 0;
        eng_enc_run();
        seen = t;
        InterlockedExchange(&s_tock, t);
        if (s_enc_waited) WakeByAddressAll((void*)&s_tock);
    }
}

static void eng_enc_wake(void)
{
    WriteRelease(&s_tick, s_tick + 1);
    MemoryBarrier();
    if (s_enc_sleep) WakeByAddressSingle((void*)&s_tick);
}
/* Whether the encoder may be given work now. Once it may not (an upscaler was
 * switched on), the rest of the batch is the walker's to encode, and the next
 * batch is opened without it. */
static int eng_enc_wanted(void)
{
    if (g_rsx_encode_thread < 0) {
        const char* e = getenv("RSX_ENCODE_THREAD");
        g_rsx_encode_thread = !(e && e[0] == '0');   /* on unless RSX_ENCODE_THREAD=0 */
    }
    /* (nor for ReShade: the scene's depth is kept as the records are encoded) */
    return g_rsx_encode_thread && s_ready && !s_split && s_up_mode < RSX_UPSCALE_TAA && !s_fg_on && !eng_reshade_on();
}
/* The records so far, to the encoder. */
static void eng_enc_publish(void)
{
    if (s_pub_at == s_rec_count || !eng_enc_wanted()) return;
    s_pub_at = s_rec_count;
    WriteRelease(&s_wb->pub, (LONG)s_rec_count);
    eng_enc_wake();
}
/* The walker waits until the encoder has done all it was given: `done` says. */
static void eng_enc_wait_tock(void)
{
    const LONG want = s_tick;
    for (;;) {
        const LONG have = ReadAcquire(&s_tock);
        if (have == want) return;
        if (spin_while_equal(&s_tock, have)) continue;
        InterlockedExchange(&s_enc_waited, 1);
        if (ReadAcquire(&s_tock) == have) WaitOnAddress(&s_tock, (void*)&have, sizeof have, 100);
        InterlockedExchange(&s_enc_waited, 0);
    }
}
/* Every record so far encoded and every batch before this one submitted. The
 * batch being recorded may have its list open, and it is the caller's. */
static void eng_enc_drain(void)
{
    if (!s_enc_on || GetCurrentThreadId() == s_enc_tid) return;
    eng_enc_publish();
    eng_enc_wait_tock();
}
/* ... and no list open: what is recorded is submitted. */
static void eng_enc_settle(void)
{
    if (!s_enc_on) return;
    eng_enc_drain();
    if (s_enc.begun) eng_submit(0, 1);
    eng_enc_drain();
}

static int eng_enc_start(void)
{
    if (s_enc_thread) return 1;
    if (!s_enc_event) s_enc_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!s_enc_event) return 0;
    /* (time stamps run at the base clock: 2 to 4.5 GHz) */
    SYSTEM_INFO si; GetSystemInfo(&si);
    s_spin_cycles = si.dwNumberOfProcessors >= 6 ? 120000u : 0;
    s_tick = s_tock = 0; s_enc_quit = 0;
    s_enc_thread = CreateThread(NULL, 1u << 20, eng_encoder, NULL, 0, NULL);
    if (!s_enc_thread) return 0;
    SetThreadDescription(s_enc_thread, L"rsx encoder");
    return 1;
}
static void eng_enc_stop(void)
{
    if (!s_enc_thread) return;
    if (s_enc_on) eng_enc_settle();
    s_enc_quit = 1;
    eng_enc_wake();
    WaitForSingleObject(s_enc_thread, 5000);
    CloseHandle(s_enc_thread); s_enc_thread = NULL; s_enc_tid = 0;
    if (s_enc_event) { CloseHandle(s_enc_event); s_enc_event = NULL; }
    s_enc_on = 0;
}

/* The next batch to record into; the last one (if any) is submitted, or the
 * encoder's to submit. */
static void eng_batch_open(void)
{
    for (u32 i = 0; i < ENG_BATCHES; i++) s_batch[i].rec = s_batch_rec[i];
    const int want = eng_enc_wanted();
    if (want != s_enc_on) {
        eng_enc_drain();
        s_enc_on = want && eng_enc_start();
        if (s_enc_on != want) g_rsx_encode_thread = 0;
        s_wbi = 0; s_ebi = 0; s_eb = &s_batch[0];
        for (u32 i = 0; i < ENG_BATCHES; i++) { s_batch[i].pub = s_batch[i].closed = 0; s_batch[i].chain_n = s_batch[i].copy_n = 0; }
        fprintf(stderr, "[RSX d3d12] encoder thread %s\n", s_enc_on ? "on" : "off");
    }
    while (s_enc_on) {   /* a free one */
        const LONG have = ReadAcquire(&s_ebi);
        if (s_wbi - have < ENG_BATCHES) break;
        if (!spin_while_equal(&s_ebi, have)) SwitchToThread();
    }
    s_wb = &s_batch[s_enc_on ? (u32)s_wbi % ENG_BATCHES : 0];
    s_wb->chain_n = 0; s_wb->copy_n = 0;
    s_wb->fence = s_fence_value + ENG_FENCE_STEP;
    s_wb->seq = s_submit_seq;
    s_wb->sub = NULL; s_wb->wait = 0;
    s_pub_at = 0;
}

static EngRecord* eng_rec_new(void)
{
    if (s_enc_on && s_rec_count - s_pub_at >= ENG_PUB) eng_enc_publish();
    if (!s_rec_count && tr_on()) s_tr_first = tr_now();
    return &s_wb->rec[s_rec_count++];
}

/* A completed submit: its query counts and the reports waiting on them.
 * Under s_sub_lock: whoever comes second finds them delivered, and a record
 * is free only once its delivery is over. */
static void eng_poll_submits(void)
{
    AcquireSRWLockExclusive(&s_sub_lock);
    for (;;) {
        /* Oldest first: a report rides on the submit open when the walker met
         * it, and the queries it counts may be in an earlier one, whose counts
         * have to be in before it reads them. In table order a later submit in
         * a lower slot was delivered first. */
        EngSubmit* s = NULL;
        for (int i = 0; i < ENG_MAX_SUBMITS; i++)
            if (s_sub[i].live && (!s || s_sub[i].fence < s->fence)) s = &s_sub[i];
        if (!s || !fence_done(s->fence)) break;
        if (s->q_count && s_qread) {
            D3D12_RANGE rg = { (SIZE_T)s->q_slot * ENG_QUERIES_PER_SLOT * 8u, ((SIZE_T)s->q_slot * ENG_QUERIES_PER_SLOT + s->q_count) * 8u };
            u64* p = NULL;
            if (SUCCEEDED(CALL(s_qread, Map, 0, &rg, (void**)&p))) {
                for (u32 k = 0; k < s->q_count; k++)
                    InterlockedExchangeAdd64((volatile LONG64*)&s_vis_count[s->q_vis[k] & ENG_Q_INDEX],
                                             (LONG64)eng_q_count(s->q_vis[k], p[s->q_slot * ENG_QUERIES_PER_SLOT + k]));
                D3D12_RANGE wr = {0, 0}; CALL(s_qread, Unmap, 0, &wr);
            }
        }
        for (u32 k = 0; k < s->n_reports; k++) {
            rsx_draw_engine_query_result(s->reports[k].index, s_vis_count[s->reports[k].slot]);
        }
        free(s->q_vis); free(s->reports);
        memset(s, 0, sizeof *s);
    }
    ReleaseSRWLockExclusive(&s_sub_lock);
}

/* A free record for the next submit; with every one in flight, the oldest
 * once it is done. Nobody else touches a record that is not live, so the
 * walker fills it unlocked and sets it live with eng_sub_live. */
static EngSubmit* eng_sub_take(void)
{
    for (int pass = 0;; pass++) {
        int oldest = 0;
        AcquireSRWLockExclusive(&s_sub_lock);
        for (int i = 0; i < ENG_MAX_SUBMITS; i++) {
            if (!s_sub[i].live) { ReleaseSRWLockExclusive(&s_sub_lock); return &s_sub[i]; }
            if (s_sub[i].fence < s_sub[oldest].fence) oldest = i;
        }
        const u64 f = s_sub[oldest].fence;
        if (pass) {   /* still in flight after its wait: a lost device; it is let go */
            s_sub[oldest].live = 0;
            ReleaseSRWLockExclusive(&s_sub_lock);
            return &s_sub[oldest];
        }
        ReleaseSRWLockExclusive(&s_sub_lock);
        fence_wait(f);
        eng_poll_submits();
    }
}
static void eng_sub_live(EngSubmit* sub)
{
    AcquireSRWLockExclusive(&s_sub_lock);
    sub->live = 1;
    ReleaseSRWLockExclusive(&s_sub_lock);
}

static void eng_dump_frame(u32 surface);

/* A paced present (rsx_present_pace.h) on a thread of its own. The pacing
 * holds a frame back for a few milliseconds; on the walker that is a few
 * milliseconds before the next frame's commands are looked at, and a title
 * that waits for its flip, or for a query the walker has not reached, loses
 * them from every frame (Drakengard 3 with a cap that follows its frame
 * times: 95 fps became 69). So the walker hands the present over and goes
 * on; it needs it done only where it needs the swap chain itself -- before
 * the next frame's back buffer, and before the swap chain is changed or let
 * go -- and there it asks for the frame at once (eng_present_join).
 * Not in exclusive full screen, where DXGI calls back into the window's
 * thread from Present and that thread must not be waiting for this one. */
static HANDLE s_pres_thread, s_pres_go, s_pres_done;
static volatile LONG s_pres_quit;
static UINT s_pres_interval, s_pres_flags;
static volatile LONG s_pres_pending;   /* handed over, not yet presented */

/* RSX_D3D12_TEST_LOSE=<s>: the device removed that many seconds in
 * (ID3D12Device5::RemoveDevice), a test of the lost GPU's report. */
static void eng_test_lose(void)
{
    static long lose_ms = -1;
    static ULONGLONG t0;
    if (lose_ms < 0) { const char* e = getenv("RSX_D3D12_TEST_LOSE"); lose_ms = e ? atol(e) * 1000L : 0; t0 = GetTickCount64(); }
    if (lose_ms <= 0 || GetTickCount64() - t0 < (ULONGLONG)lose_ms) return;
    lose_ms = 0;
    ID3D12Device5* d5 = NULL;
    if (SUCCEEDED(CALL(s_dev, QueryInterface, &IID_ID3D12Device5, (void**)&d5)) && d5) {
        fprintf(stderr, "[rsx engine/d3d12] RSX_D3D12_TEST_LOSE: removing the device\n");
        CALL0(d5, RemoveDevice);
        RELEASE(d5);
    }
}

static DWORD WINAPI eng_present_thread(LPVOID arg)
{
    (void)arg;
    for (;;) {
        WaitForSingleObject(s_pres_go, INFINITE);
        if (s_pres_quit) break;
        rsx_present_pace();
        if (s_sl_on) rsx_sl_present(0);
        eng_test_lose();
        const HRESULT hr = CALL(s_swap, Present, s_pres_interval, s_pres_flags);
        if (s_sl_on) rsx_sl_present(1);
        if (FAILED(hr)) {
            static int n = 0;
            if (n < 8 && ++n) fprintf(stderr, "[rsx engine/d3d12] Present failed: 0x%08lX (removed 0x%08lX)\n",
                                 (long)hr, (long)CALL0(s_dev, GetDeviceRemovedReason));
            eng_gpu_lost("a present");
        }
        InterlockedExchange(&s_pres_pending, 0);
        SetEvent(s_pres_done);
    }
    return 0;
}

/* Before a list goes to the queue: a present still held on its thread comes
 * first while ReShade is on, which does its work in Present and must find
 * the frame there and nothing of the next (see "ReShade"). It is waited for,
 * not hurried, so the pacing keeps its turn. Off, nothing is waited for;
 * RSX_PRESENT_ORDER_LOG=1 counts what went to the queue before its present. */
static volatile LONG s_pres_waited, s_pres_overtaken;
static int s_pres_order_log = -1;
static void eng_present_order(void)
{
    if (!ReadAcquire(&s_pres_pending)) return;
    if (s_reshade == 1) {
        InterlockedIncrement(&s_pres_waited);
        WaitForSingleObject(s_pres_done, INFINITE);
    } else if (s_pres_order_log > 0) {
        InterlockedIncrement(&s_pres_overtaken);
    }
}

/* The present handed over last has been made. If it is still being held for
 * its turn, it is shown now: the walker waits for a present, never for the
 * pacing of one. */
static void eng_present_join(void)
{
    if (!s_pres_thread || WaitForSingleObject(s_pres_done, 0) == WAIT_OBJECT_0) return;
    rsx_present_pace_hurry(1);
    WaitForSingleObject(s_pres_done, INFINITE);
    rsx_present_pace_hurry(0);
}

/* 0 when there is no thread to give it to: the caller presents itself. */
static int eng_present_async(UINT interval, UINT flags)
{
    if (!s_pres_thread) {
        if (!s_pres_go) s_pres_go = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (!s_pres_done) s_pres_done = CreateEventA(NULL, TRUE, TRUE, NULL);
        if (!s_pres_go || !s_pres_done) return 0;
        s_pres_quit = 0;
        s_pres_thread = CreateThread(NULL, 0, eng_present_thread, NULL, 0, NULL);
        if (!s_pres_thread) return 0;
    }
    s_pres_interval = interval; s_pres_flags = flags;
    ResetEvent(s_pres_done);
    InterlockedExchange(&s_pres_pending, 1);
    SetEvent(s_pres_go);
    return 1;
}

static void eng_present_thread_stop(void)
{
    if (!s_pres_thread) return;
    eng_present_join();
    s_pres_quit = 1;
    SetEvent(s_pres_go);
    WaitForSingleObject(s_pres_thread, 2000);
    CloseHandle(s_pres_thread);
    s_pres_thread = NULL;
}

static void eng_swapchain_release(void)
{
    if (!s_swap) return;
    eng_present_join();
    if (s_display == DISP_FULLSCREEN) CALL(s_swap, SetFullscreenState, FALSE, NULL);
    for (u32 i = 0; i < 3; i++) RELEASE(s_backbuf[i]);
    /* the library's: its contexts first, then the proxy's last reference */
    if (s_fg_on && s_fg_kind == 1) rsx_fg_close();
    s_fg_on = 0; s_fg_kind = 0;
    RELEASE(s_swap);
}

/* RSX_DISPLAY / RSX_FULLSCREEN / RSX_WINDOW -> s_display and the window
 * size: a windowed window of RSX_WINDOW (else the base size), the others
 * over the display the window is on (eng_monitor), at its current mode. */
static void eng_read_display(void)
{
    s_monitor = eng_monitor(&s_mon_rect);
    const char* dm = getenv("RSX_DISPLAY");
    const char* fs = getenv("RSX_FULLSCREEN");
    s_display = DISP_WINDOWED;
    if (dm && *dm) {
        if (!_stricmp(dm, "borderless")) s_display = DISP_BORDERLESS;
        else if (!_stricmp(dm, "fullscreen") || !_stricmp(dm, "exclusive")) s_display = DISP_FULLSCREEN;
        else if (_stricmp(dm, "windowed") && _stricmp(dm, "window"))
            fprintf(stderr, "[RSX d3d12] RSX_DISPLAY=%s ignored (windowed, borderless or fullscreen)\n", dm);
    } else if (fs && *fs && *fs != '0') s_display = DISP_BORDERLESS;
    const char* ws = getenv("RSX_WINDOW");
    unsigned ww = 0, wh = 0;
    const int have_ws = ws && *ws && sscanf(ws, "%ux%u", &ww, &wh) == 2 && ww >= 320 && wh >= 240 && ww <= 16384 && wh <= 16384;
    if (ws && *ws && !have_ws) fprintf(stderr, "[RSX d3d12] RSX_WINDOW=%s ignored (want <w>x<h>)\n", ws);
    s_win_w = s_width; s_win_h = s_height;
    if (s_display == DISP_WINDOWED) { if (have_ws) { s_win_w = ww; s_win_h = wh; } }
    else { s_win_w = (u32)(s_mon_rect.right - s_mon_rect.left); s_win_h = (u32)(s_mon_rect.bottom - s_mon_rect.top); }
}

static int eng_read_vsync(void)
{
    const char* v = getenv("RSX_VSYNC");
    return (v && *v) ? (atoi(v) ? 1 : 0) : 1;
}

/* g_rsx_display_reload (rsx_draw_engine.c): the settings page changed
 * RSX_VSYNC / RSX_DISPLAY / RSX_WINDOW / RSX_SCALE / RSX_HDR*. Picked up by the message pump, on
 * the thread that owns the window and presents. V-sync alone is the next
 * present's interval; a new mode or size drains the GPU, restyles the
 * window and makes a new swap chain (a frame or two of black). */
static void eng_rescale(void);   /* below */
static void eng_display_reload(void)
{
    g_rsx_display_reload = 0;
    const EngDisplayMode od = s_display;
    const u32 ow = s_win_w, oh = s_win_h;
    const RECT om = s_mon_rect;
    const int ov = s_vsync;
    const float os = s_scale, oos = s_out_scale;
    const int osplit = s_split;
    const int ohdr = s_hdr_want;
    s_vsync = eng_read_vsync();
    eng_read_display();
    eng_read_scale();
    eng_read_hdr();
    if (s_scale != os || s_out_scale != oos || s_split != osplit) eng_rescale();
    /* HDR switched, or the display's changed (eng_hdr_poll): a new swap
     * chain; only the levels: from the next present. */
    const int hdr_new = s_hdr_want != ohdr || s_hdr_force;
    s_hdr_force = 0;
    if (!hdr_new && s_hdr_on) { const EngHdrDisplay d = eng_hdr_display(); eng_hdr_levels(&d); }
    if ((u32)eng_ms_want() != s_ms_n) eng_ms_apply(eng_ms_want());
    if (s_vsync != ov) fprintf(stderr, "[RSX d3d12] vsync %d\n", s_vsync);
    /* on another display now (a windowed window keeps its place) */
    const int moved = s_display != DISP_WINDOWED && (om.left != s_mon_rect.left || om.top != s_mon_rect.top);
    if (s_swap && s_display == od && s_win_w == ow && s_win_h == oh && !hdr_new && !moved) return;
    eng_gpu_idle();
    const EngDisplayMode nd = s_display;
    s_display = od;
    eng_swapchain_release();
    s_display = nd;
    if (s_display == od && s_win_w == ow && s_win_h == oh && !moved) {
        /* HDR alone: the window stays as it is */
    } else if (s_display == DISP_WINDOWED) {
        RECT wr = {0, 0, (LONG)s_win_w, (LONG)s_win_h};
        AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
        const int w = wr.right - wr.left, h = wr.bottom - wr.top;
        int x, y;
        eng_centred(w, h, &x, &y);
        SetWindowLongPtrA(s_hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPos(s_hwnd, HWND_NOTOPMOST, x, y, w, h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowLongPtrA(s_hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(s_hwnd, HWND_TOP, s_mon_rect.left, s_mon_rect.top, (int)s_win_w, (int)s_win_h,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    s_moved = 0;   /* (that placing is ours) */
    IDXGIFactory4* factory = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&factory)) || eng_swapchain_create(factory) != 0) {
        eng_swapchain_release();
        fprintf(stderr, "[RSX d3d12] could not make a swap chain for the new display mode\n");
    }
    RELEASE(factory);
    fprintf(stderr, "[RSX d3d12] display: %s %ux%u, vsync %d\n",
            s_display == DISP_FULLSCREEN ? "full screen" : s_display == DISP_BORDERLESS ? "borderless" : "windowed",
            s_win_w, s_win_h, s_vsync);
}

/* RSX_SCALE changed while running (the reload below). With the GPU idle:
 * every colour and depth target at the internal resolution is made again at
 * the new one under the same handle (the views cut from it pointed at the
 * new resource), the pipelines whose fragment program reads WPOS get that
 * program rebuilt for the new divisor, and the pools of host-sized
 * scratch targets are emptied. The targets come back empty: the title draws
 * nearly all of them every frame, so this is a frame or two of black. */
static void eng_rescale(void)
{
    if (s_wb->copy_n) eng_submit(0, 1);
    eng_gpu_idle();
    AcquireSRWLockExclusive(&s_pipe_lock);
    u32 np = 0;
    for (u32 i = 0; i < s_pipe_count; i++) {
        EngPipeline* p = &s_pipe[i];
        if (!p->ps_plain || !p->vs) continue;
        ID3DBlob* ps = eng_fp_blob(p->ps_plain);
        if (!ps) continue;
        CALL0(ps, AddRef);
        RELEASE(p->ps);
        p->ps = ps;
        p->desc.PS.pShaderBytecode = CALL0(ps, GetBufferPointer);
        p->desc.PS.BytecodeLength = CALL0(ps, GetBufferSize);
        for (int c = 0; c < 3; c++) { RELEASE(p->pso[c]); p->failed[c] = 0; RELEASE(p->psoh[c]); p->failedh[c] = 0; }
        np++;
    }
    for (u32 i = 0; i < s_pipe_count; i++) {   /* the builds for the frame's scale */
        EngPipeline* p = &s_pipe[i];
        RELEASE(p->ps2);
        for (int c = 0; c < 3; c++) { RELEASE(p->pso2[c]); p->failed2[c] = 0; }
    }
    ReleaseSRWLockExclusive(&s_pipe_lock);
    /* The display buffers' full-size images: made again at their next use. */
    for (u32 i = 0; i < s_obj_count; i++) {
        EngObj* o = &s_obj[i];
        if (!o->out) continue;
        RELEASE(o->out);
        o->out_cur = o->out_draw = 0; o->out_w = o->out_h = 0;
        if (s_plane && s_plane_surface == i + 1) { RELEASE(s_plane); s_plane_w = s_plane_h = s_plane_surface = 0; }
    }
    for (u32 i = 0; i < s_fallback_n; i++) eng_obj_release(NULL, s_fallback_depth[i]);
    s_fallback_n = 0;
    for (u32 i = 0; i < s_snap_pool_n; i++) RELEASE(s_snap_pool[i].res);
    s_snap_pool_n = 0;
    u32 nt = 0;
    for (u32 i = 0; i < s_obj_count; i++) {
        EngObj* o = &s_obj[i];
        const u32 h = i + 1;
        if (o->retired || !o->res || !o->gw || !o->gh) continue;
        if (o->kind != OBJ_COLOR && o->kind != OBJ_DEPTH) continue;
        const int was = o->w != o->gw || o->h != o->gh;
        const int now = eng_scales(o->gw, o->gh);
        if (!was && !now) continue;
        const u32 nw = now ? sc_dim(o->gw) : o->gw, nh = now ? sc_dim(o->gh) : o->gh;
        if (nw == o->w && nh == o->h) continue;
        RELEASE(o->res);
        RELEASE(o->ms);   /* made again at its next MSAA pass */
        if (s_plane && s_plane_surface == h) { RELEASE(s_plane); s_plane_w = s_plane_h = s_plane_surface = 0; }
        o->ms_dirty = o->ms_stale = 0;
        o->zc_flags = 0;
        D3D12_CLEAR_VALUE cv = {0};
        if (o->kind == OBJ_COLOR) {
            cv.Format = o->fmt;
            o->res = make_texture(o->fmt, nw, nh, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                  D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
            o->state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            if (!o->res) continue;
            eng_write_srv(h, o->res, o->fmt, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
            CALL(s_dev, CreateRenderTargetView, o->res, NULL, obj_rtv(h));
        } else {
            cv.Format = ENG_DEPTH_FMT; cv.DepthStencil.Depth = 1.0f;
            o->res = make_texture(ENG_DEPTH_RES_FMT, nw, nh, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                                  D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv);
            o->state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
            if (!o->res) continue;
            D3D12_DEPTH_STENCIL_VIEW_DESC dd = {0};
            dd.Format = ENG_DEPTH_FMT; dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            CALL(s_dev, CreateDepthStencilView, o->res, &dd, obj_dsv(h));
            eng_write_srv(h, o->res, ENG_DEPTH_SRV_FMT, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        }
        o->w = nw; o->h = nh;
        for (u32 v = 0; v < s_view_count; v++)
            if (s_view[v].surface == h) {
                eng_write_srv(s_view[v].view, o->res, o->fmt, 1, 1, eng_mapping(s_view[v].remap, s_view[v].format));
                EngObj* vo = eng_obj(s_view[v].view);
                if (vo) { vo->w = nw; vo->h = nh; }
            }
        nt++;
    }
    if (s_split)
        fprintf(stderr, "[RSX d3d12] internal resolution x%.2f (%ux%u), the scene at x%.2f (%ux%u): %u targets and %u programs rebuilt\n",
                s_out_scale, out_dim(s_width), out_dim(s_height), s_scale, sc_dim(s_width), sc_dim(s_height), nt, np);
    else
        fprintf(stderr, "[RSX d3d12] internal resolution x%.2f (%ux%u): %u targets and %u programs rebuilt\n",
                s_scale, sc_dim(s_width), sc_dim(s_height), nt, np);
}

/* Back in exclusive full screen after a focus loss. The GPU is drained first
 * (the back buffers are released and recreated), so this costs a frame. */
static void eng_fullscreen_restore(void)
{
    s_fs_restore = 0;
    if (!s_swap || s_headless) return;
    eng_present_join();
    BOOL fs = FALSE;
    if (FAILED(CALL(s_swap, GetFullscreenState, &fs, NULL)) || fs) return;
    eng_gpu_idle();
    if (FAILED(CALL(s_swap, SetFullscreenState, TRUE, NULL))) {
        fprintf(stderr, "[rsx engine/d3d12] could not re-enter full screen; staying windowed\n");
        return;
    }
    for (u32 i = 0; i < 3; i++) RELEASE(s_backbuf[i]);
    HRESULT hr = CALL(s_swap, ResizeBuffers, 0, 0, 0, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);
    if (FAILED(hr)) { fprintf(stderr, "[rsx engine/d3d12] ResizeBuffers after full screen failed: 0x%08lX\n", (long)hr); eng_swapchain_release(); return; }
    for (u32 i = 0; i < 3; i++) {
        if (FAILED(CALL(s_swap, GetBuffer, i, &IID_ID3D12Resource, (void**)&s_backbuf[i]))) {
            eng_swapchain_release();
            return;
        }
        CALL(s_dev, CreateRenderTargetView, s_backbuf[i], NULL, cpu_handle(s_backbuf_rtv_heap, s_rtv_step, i));
    }
}

/* The frame after FXAA, as large as the frame: an object with no guest
 * size, so no pass treats it as scaled and eng_rescale leaves it alone. */
static u32 s_aa_obj;
static u32 eng_aa_target(u32 w, u32 h)
{
    EngObj* o = eng_obj(s_aa_obj);
    if (o && o->w == w && o->h == h) return s_aa_obj;
    if (o) eng_obj_release(NULL, s_aa_obj);
    s_aa_obj = 0;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ID3D12Resource* t = make_texture(DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                     D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
    const u32 handle = eng_obj_add(t, OBJ_COLOR, DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, 1, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (!handle) return 0;
    s_obj[handle - 1].gw = s_obj[handle - 1].gh = 0;
    eng_write_srv(handle, t, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    CALL(s_dev, CreateRenderTargetView, t, NULL, obj_rtv(handle));
    s_obj[handle - 1].has_rtv = 1;
    s_aa_obj = handle;
    return handle;
}

/* FSR 1.0's two targets (RSX_UPSCALE=fsr), the size of the frame's place in
 * the window: EASU's, and RCAS's, which the present blit then shows. As the
 * FXAA one, objects with no guest size. s_up_shown: the second while the last
 * present used it (the frame grab shows what the window got), else 0. */
static u32 s_up_obj[2], s_up_shown;
static u32 eng_up_target(int i, u32 w, u32 h)
{
    EngObj* o = eng_obj(s_up_obj[i]);
    if (o && o->w == w && o->h == h) return s_up_obj[i];
    if (o) eng_obj_release(NULL, s_up_obj[i]);
    s_up_obj[i] = 0;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ID3D12Resource* t = make_texture(DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                     D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
    const u32 handle = eng_obj_add(t, OBJ_COLOR, DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, 1, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (!handle) return 0;
    s_obj[handle - 1].gw = s_obj[handle - 1].gh = 0;
    eng_write_srv(handle, t, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    CALL(s_dev, CreateRenderTargetView, t, NULL, obj_rtv(handle));
    s_obj[handle - 1].has_rtv = 1;
    s_up_obj[i] = handle;
    return handle;
}

/* s_walker_tid (above eng_pso): the thread that encodes -- PSO time there is walker time. */
/* The overlay's RGBA8 target while the back buffer is HDR (eng_overlay_draw),
 * the window's size: made or made again; 0 if it cannot be. */
static ID3D12Resource* s_ovl; static D3D12_RESOURCE_STATES s_ovl_state;
static u32 s_ovl_w, s_ovl_h;
static ID3D12DescriptorHeap* s_ovl_rtv; static ID3D12DescriptorHeap* s_ovl_srv;
static int eng_overlay_target_ready(u32 w, u32 h)
{
    if (!s_ovl_rtv) s_ovl_rtv = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, 0);
    if (!s_ovl_srv) s_ovl_srv = eng_make_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, 0);
    if (!s_ovl_rtv || !s_ovl_srv) return 0;
    if (!s_ovl || s_ovl_w != w || s_ovl_h != h) {
        /* the old one may still be named by a list in flight: released once
         * the submit after it has run */
        static ID3D12Resource* dead; static u64 dead_fence;
        if (dead) { fence_wait(dead_fence); RELEASE(dead); }
        if (s_ovl) { dead = s_ovl; dead_fence = eng_retire_fence(); s_ovl = NULL; }
        D3D12_CLEAR_VALUE cv = {0}; cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        s_ovl = make_texture(DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                             D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
        if (!s_ovl) return 0;
        s_ovl_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        s_ovl_w = w; s_ovl_h = h;
        CALL(s_dev, CreateRenderTargetView, s_ovl, NULL, cpu_handle(s_ovl_rtv, s_rtv_step, 0));
        D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
        sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
        CALL(s_dev, CreateShaderResourceView, s_ovl, &sv, cpu_handle(s_ovl_srv, s_srv_step, 0));
    }
    return 1;
}

/* The host's overlay (rsx_overlay_set) over the window's target, bound at
 * rtv, after the present blit; then the engine's own heaps and root signature
 * again, and nothing assumed bound. With an HDR back buffer the overlay draws
 * into an RGBA8 target of its own, cleared to nothing, which kOverlayHdrHLSL
 * then lays over the frame at the paper white: the overlay sees the same
 * format either way. */
static void eng_overlay_draw(D3D12_CPU_DESCRIPTOR_HANDLE rtv)
{
    void* user = NULL;
    rsx_overlay_fn fn = rsx_overlay_get(&user);
    if (!fn || !s_swap) return;
    DXGI_SWAP_CHAIN_DESC1 sd;
    memset(&sd, 0, sizeof sd);
    if (FAILED(CALL(s_swap, GetDesc1, &sd))) return;
    const int hdr = s_hdr_on && s_overlay_hdr_pso && eng_overlay_target_ready(s_win_w, s_win_h);
    const D3D12_CPU_DESCRIPTOR_HANDLE back = rtv;
    if (hdr) {
        res_transition(s_ovl, &s_ovl_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        bar_flush();
        rtv = cpu_handle(s_ovl_rtv, s_rtv_step, 0);
        const float none[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        CALL(s_list, ClearRenderTargetView, rtv, none, 0, NULL);
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    CALL(s_list, OMSetRenderTargets, 1, &rtv, FALSE, NULL);
    rsx_overlay_frame f;
    memset(&f, 0, sizeof f);
    f.api = RSX_OVERLAY_D3D12;
    f.width = s_win_w; f.height = s_win_h;
    f.frames_in_flight = ENG_FRAMES;
    f.device = s_dev; f.queue = s_queue; f.list = s_list;
    f.format = (u32)sd.Format;
    f.target = (u64)rtv.ptr;
    fn(&f, user);
    ID3D12DescriptorHeap* heaps[2] = { s_srv_gpu, s_smp_gpu[s_slot] };
    CALL(s_list, SetDescriptorHeaps, 2, heaps);
    CALL(s_list, SetGraphicsRootSignature, s_cur_helper_rs ? s_helper_rootsig : s_rootsig);
    s_cur_pso = NULL; s_cur_targets_valid = 0;
    s_cur_topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    if (hdr) {
        res_transition(s_ovl, &s_ovl_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        bar_flush();
        const float k[8] = { s_hdr_white / 80.0f, s_hdr_peak / 80.0f, s_hdr_srgb ? 1.0f : 0.0f, 0.0f,
                             0.0f, 0.0f, 0.0f, 0.0f };
        eng_helper_constants(k, 8);
        eng_fullscreen_pass(s_overlay_hdr_pso, back, s_win_w, s_win_h, cpu_handle(s_ovl_srv, s_srv_step, 0));
    }
}

/* What completed submits deliver and free. */
static void eng_submit_done(void)
{
    if (s_dropped) {
        fprintf(stderr, "[rsx engine/d3d12] dropped %u record(s) (cap %d)\n", s_dropped, ENG_MAX_RECORDS);
        s_dropped = 0;
    }
    eng_poll_submits();
    eng_collect_retired();
    eng_collect_retired_buffers();
}

static void eng_submit(u32 present_surface, int wait)
{
    if (!s_walker_tid) s_walker_tid = GetCurrentThreadId();
    if (!s_ready) {
        eng_enc_drain();
        s_wb->pub = 0; s_pub_at = 0; s_enc.at = 0;
        s_rec_count = 0; eng_stage_submitted(0); s_wb->chain_n = s_wb->copy_n = 0; s_vis_npending = 0;
        return;
    }
    if (s_fs_restore && present_surface) eng_fullscreen_restore();
    if (!s_rec_count && !s_wb->copy_n && !present_surface) return;
    eng_poll_submits();

    /* The submit record: what completion has to deliver. */
    EngSubmit* sub = eng_sub_take();
    memset(sub, 0, sizeof *sub);
    if (s_vis_npending) {
        sub->reports = (EngVisReport*)malloc(s_vis_npending * sizeof(EngVisReport));
        if (sub->reports) { memcpy(sub->reports, s_vis_pending, s_vis_npending * sizeof(EngVisReport)); sub->n_reports = s_vis_npending; }
        s_vis_npending = 0;
    }
    const u64 f = s_wb->fence;
    sub->fence = f;
    s_wb->sub = sub; s_wb->wait = wait;

    if (s_enc_on && !present_surface && eng_enc_wanted()) {
        /* The encoder's to submit. */
        eng_sub_live(sub);
        s_pub_at = s_rec_count;
        WriteRelease(&s_wb->pub, (LONG)s_rec_count);
        WriteRelease(&s_wb->closed, 1);
        eng_enc_wake();
        eng_stage_submitted(f);
        s_fence_value = f;
        s_rec_count = s_pub_at = 0;
        s_submit_seq++;
        s_wbi++;
        eng_batch_open();
        if (wait) fence_wait(f);
        eng_submit_done();
        return;
    }
    eng_enc_drain();
    if (!s_enc.begun) eng_encode_begin();
    eng_encode_records(s_rec_count);
    eng_encode_end(present_surface != 0);

    u32 bbi = 0; int windowed = 0;
    if (present_surface) {
        EngObj* src = eng_owner(present_surface);
        /* A display buffer whose frame is its full-size image ("two sizes"):
         * that image, through an object of its own for the passes below. */
        static EngObj out_img;
        EngObj* const disp_obj = src;
        D3D12_CPU_DESCRIPTOR_HANDLE src_srv = obj_srv(present_surface);
        /* a frame drawn into the scene-sized image to the end: that image is the frame */
        if (src && src->res_full && !src->out_draw) src->out_cur = 0;
        if (src && src->out && src->out_cur) {
            memset(&out_img, 0, sizeof out_img);
            out_img.res = src->out; out_img.state = src->out_state; out_img.kind = OBJ_COLOR; out_img.fmt = src->fmt;
            out_img.w = src->out_w; out_img.h = src->out_h; out_img.gw = src->gw; out_img.gh = src->gh;
            src_srv = obj_srv_out((u32)(src - s_obj) + 1);
            src = &out_img;
        }
        if (src && s_blit_pso && (s_headless || s_swap)) {
            ID3D12Resource* dst; D3D12_CPU_DESCRIPTOR_HANDLE rtv;
            D3D12_RESOURCE_STATES before;
            if (s_headless) { dst = s_offscreen; rtv = cpu_handle(s_backbuf_rtv_heap, s_rtv_step, 0); before = s_offscreen_state; }
            else {
                eng_present_join();   /* the last frame's present, if it is paced on its thread */
                bbi = CALL0(s_swap, GetCurrentBackBufferIndex);
                dst = s_backbuf[bbi]; rtv = cpu_handle(s_backbuf_rtv_heap, s_rtv_step, bbi);
                before = D3D12_RESOURCE_STATE_PRESENT; windowed = 1;
            }
            /* RSX_AA=fxaa: the frame through FXAA first, at its own size. */
            u32 shown = present_surface;
            if (rsx_aa_mode() == 1 && s_fxaa_pso && !s_headless && s_up_mode < RSX_UPSCALE_TAA) {
                const u32 aa = eng_aa_target(src->w, src->h);
                EngObj* ao = eng_obj(aa);
                if (ao && ao->res) {
                    res_transition(ao->res, &ao->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    res_transition(src->res, &src->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    bar_flush();
                    eng_fullscreen_pass(s_fxaa_pso, obj_rtv(aa), src->w, src->h, src_srv);
                    res_transition(ao->res, &ao->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    if (src == &out_img) disp_obj->out_state = out_img.state;
                    src = ao; shown = aa; src_srv = obj_srv(aa);
                }
            }
            /* RSX_UPSCALE=fsr: a frame smaller than its place in the window is
             * enlarged to that size by FSR 1.0 -- EASU, then RCAS -- and the blit
             * below is one tap. */
            s_up_shown = 0;
            if (!s_headless && !s_hdr_on && !s_split && rsx_upscale_mode() == RSX_UPSCALE_FSR1 && s_easu_pso && s_rcas_pso) {
                float uvp[4]; int urect[4];
                rsx_present_layout(src->w, src->h, s_win_w, s_win_h, uvp, urect);
                const u32 uw = (u32)(uvp[2] + 0.5f), uh = (u32)(uvp[3] + 0.5f);
                if ((uw > src->w + 1 || uh > src->h + 1) && uw <= 16384 && uh <= 16384) {
                    const u32 ua = eng_up_target(0, uw, uh), ub = eng_up_target(1, uw, uh);
                    EngObj* oa = eng_obj(ua); EngObj* ob = eng_obj(ub);
                    if (oa && ob && oa->res && ob->res) {
                        float ec[16], rc[16];
                        eng_fsr1_constants(src->w, src->h, uw, uh, ec, rc);
                        res_transition(oa->res, &oa->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                        res_transition(src->res, &src->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                        bar_flush();
                        eng_helper_constants(ec, 16);
                        eng_fullscreen_pass(s_easu_pso, obj_rtv(ua), uw, uh, src_srv);
                        res_transition(oa->res, &oa->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                        res_transition(ob->res, &ob->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                        bar_flush();
                        eng_helper_constants(rc, 16);
                        eng_fullscreen_pass(s_rcas_pso, obj_rtv(ub), uw, uh, obj_srv(ua));
                        res_transition(ob->res, &ob->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                        src = ob; shown = ub; s_up_shown = ub; src_srv = obj_srv(ub);
                    }
                }
            }
            D3D12_RESOURCE_STATES st = before;
            res_transition(dst, &st, D3D12_RESOURCE_STATE_RENDER_TARGET);
            res_transition(src->res, &src->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            bar_flush();
            /* The area-filtered blit for the window, placed by
             * rsx_present_layout; the headless target keeps the plain one
             * over the whole of it, which the replay references were made with. */
            float lvp[4]; int lrect[4];
            if (!s_headless && rsx_present_layout(src->w, src->h, s_win_w, s_win_h, lvp, lrect)) {
                const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
                CALL(s_list, ClearRenderTargetView, rtv, black, 0, NULL);
            }
            ID3D12PipelineState* ppso = s_present_pso && !s_headless ? s_present_pso : s_blit_pso;
            /* Frame generation: the same pass over the frame as it was before
             * the interface, into a texture like the back buffer, first. */
            EngObj* plain = (windowed && s_fg_on && src == &out_img && s_fg_plain_frame == s_present_no + 1u)
                          ? eng_obj(s_fg_plain_obj) : NULL;
            if (plain && (plain->w != src->w || plain->h != src->h)) plain = NULL;
            const u32 hud = plain ? eng_temporal_target(&s_fg_hudless_obj, s_hdr_on ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                                                                     : DXGI_FORMAT_R8G8B8A8_UNORM, s_win_w, s_win_h) : 0;
            EngObj* hudo = eng_obj(hud);
            if (hudo) eng_fg_cover(src_srv);   /* a scene the interface covers: the frame instead */
            hudo = eng_obj(hud);
            plain = hudo ? eng_obj(s_fg_plain_obj) : NULL;
            for (int pass = plain ? 0 : 1; pass < 2; pass++) {
                const D3D12_CPU_DESCRIPTOR_HANDLE prtv = pass ? rtv : obj_rtv(hud);
                if (!pass) {
                    const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
                    res_transition(plain->res, &plain->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    res_transition(hudo->res, &hudo->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    bar_flush();
                    CALL(s_list, ClearRenderTargetView, prtv, black, 0, NULL);
                }
                if (!s_headless && s_hdr_on && s_present_hdr_pso) {
                    /* the frame an upscaler made has a plane of its own size (eng_hdr_frame),
                     * whose hue is taken whole; else the composite's */
                    const int up = src == &out_img && s_plane2 && s_plane2_surface &&
                                   eng_owner(s_plane2_surface) == eng_owner(present_surface) &&
                                   s_plane2_w == src->w && s_plane2_h == src->h;
                    const int hl = up || (s_hdr_highlights && s_plane && s_plane_surface &&
                                          eng_owner(s_plane_surface) == eng_owner(present_surface) &&
                                          s_plane_w == src->w && s_plane_h == src->h);
                    static int dbg = -1;   /* RSX_HDR_DEBUG=1: the plane shown (kPresentHdrHLSL) */
                    if (dbg < 0) { const char* e = getenv("RSX_HDR_DEBUG"); dbg = e && *e && *e != '0'; }
                    const float k[8] = { s_hdr_white / 80.0f, s_hdr_peak / 80.0f, s_hdr_srgb ? 1.0f : 0.0f,
                                         hl ? (dbg ? 2.0f : 1.0f) : 0.0f, 0.0f, up ? 1.0f : s_hdr_hue, 0.0f, 0.0f };
                    eng_helper_constants(k, 8);
                    if (up) {
                        res_transition(s_plane2, &s_plane2_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                        bar_flush();
                        eng_helper_t1(cpu_handle(s_plane2_srv, s_srv_step, 0));
                    } else if (hl) {
                        res_transition(s_plane, &s_plane_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                        bar_flush();
                        eng_helper_t1(cpu_handle(s_plane_srv, s_srv_step, 0));
                    }
                    ppso = s_present_hdr_pso;
                }
                eng_fullscreen_pass_at(ppso, prtv, s_win_w, s_win_h,
                                       pass ? src_srv : obj_srv(s_fg_plain_obj), s_headless ? NULL : lvp, s_headless ? NULL : lrect);
                if (!pass) s_fg_hudless_frame = s_present_no + 1u;
            }
            if (src == &out_img) disp_obj->out_state = out_img.state;
            (void)shown;
            if (windowed) eng_overlay_draw(rtv);
            if (windowed && s_reshade == 1 && g_rsx_reshade_depth) {   /* the depth ReShade is to find at Present */
                eng_reshade_depth(lvp, lrect);
                eng_reshade_dump_copy(dst, &st, s_hdr_on ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM);
            }
            s_rs_verts = 0;
            if (windowed && s_fg_on) eng_framegen_frame(lrect, s_hdr_on ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM);
            if (windowed) res_transition(dst, &st, D3D12_RESOURCE_STATE_PRESENT);
            else s_offscreen_state = st;
            bar_flush();
        }
        /* Presented: a display buffer, and its next frame starts with the
         * scene-sized image again. */
        if (disp_obj) { disp_obj->disp = 1; disp_obj->out_draw = 0; disp_obj->res_fresh = 0; disp_obj->res_full = 0; }
        s_present_no++;
        s_zdraws = s_zkept = 0;
        eng_jitter_next();
    }

    eng_batch_submit();
    eng_sub_live(sub);
    eng_stage_submitted(f);
    s_fence_value = f;
    s_rec_count = s_pub_at = 0;
    s_submit_seq++;
    s_wb->pub = 0;
    s_wb->closed = 0;
    if (s_enc_on) {   /* the encoder is idle: this batch was submitted for it */
        s_wbi++;
        s_eb = &s_batch[(u32)s_wbi % ENG_BATCHES];
        WriteRelease(&s_ebi, s_wbi);
    }
    eng_batch_open();

    if (windowed) {
        /* RSX_HITCH_LOG=<ms>: a Present or a pacing wait that took more than
         * a third of that, with its time -- whether a long frame was spent
         * here, in the display path, or before the walker had the frame. */
        static double hl = -1.0;
        if (hl < 0.0) { const char* e = getenv("RSX_HITCH_LOG"); hl = e ? atof(e) : 0.0; }
        LARGE_INTEGER pq0, pq1, pq2, pqf;
        const UINT pflags = (!s_vsync && s_tearing && s_display != DISP_FULLSCREEN) ? DXGI_PRESENT_ALLOW_TEARING : 0;
        if (hl > 0.0) { QueryPerformanceFrequency(&pqf); QueryPerformanceCounter(&pq0); }
        /* The frame's work is with the GPU; it is shown when its turn comes
         * (rsx_present_pace.h). Paced, the wait and the present are the
         * presenting thread's (above); in exclusive full screen, and when
         * that thread cannot be made, they are done here. */
        if (!(rsx_present_pace_on() && s_display != DISP_FULLSCREEN && eng_present_async((UINT)s_vsync, pflags))) {
            eng_present_join();
            rsx_present_pace();
            if (s_sl_on) rsx_sl_present(0);
            eng_test_lose();
            HRESULT hr = CALL(s_swap, Present, (UINT)s_vsync, pflags);
            if (s_sl_on) rsx_sl_present(1);
            if (FAILED(hr)) {
                static int n = 0;
                if (n < 8 && ++n) fprintf(stderr, "[rsx engine/d3d12] Present failed: 0x%08lX (removed 0x%08lX)\n",
                                     (long)hr, (long)CALL0(s_dev, GetDeviceRemovedReason));
                eng_gpu_lost("a present");
            }
        }
        if (hl > 0.0) QueryPerformanceCounter(&pq1);
        if (s_pres_order_log < 0) { const char* e = getenv("RSX_PRESENT_ORDER_LOG"); s_pres_order_log = e && *e && *e != '0'; }
        if (s_pres_order_log && s_present_no % 600u == 0u) {
            fprintf(stderr, "[RSX d3d12] presents %u-%u: %ld submit(s) waited for the present before them, %ld went to the queue "
                            "before it (presents on a thread of their own: %s)\n",
                    s_present_no - 599u, s_present_no, (long)InterlockedExchange(&s_pres_waited, 0),
                    (long)InterlockedExchange(&s_pres_overtaken, 0), s_pres_thread ? "yes" : "no");
        }
        /* Pace: at most ENG_INFLIGHT presents queued -- counted in presents.
         * A frame submits more than once (the query fence, RSX_SUBMIT_EVERY),
         * and f - ENG_INFLIGHT, which was the last frame's present at two
         * submits a frame, became a fence of this very frame. */
        { static u64 prev[ENG_INFLIGHT - 1]; static u32 n;
          const u64 old = prev[n % (ENG_INFLIGHT - 1)];
          prev[n++ % (ENG_INFLIGHT - 1)] = f;
          if (old) fence_wait(old); }
        if (hl > 0.0) {
            QueryPerformanceCounter(&pq2);
            const double pres = (double)(pq1.QuadPart - pq0.QuadPart) * 1000.0 / (double)pqf.QuadPart;
            const double pace = (double)(pq2.QuadPart - pq1.QuadPart) * 1000.0 / (double)pqf.QuadPart;
            if (pres > hl / 3.0 || pace > hl / 3.0)
                fprintf(stderr, "[hitch-present] submit %llu: Present %.1f ms, pacing wait %.1f ms\n",
                        (unsigned long long)f, pres, pace);
        }
    }
    if (wait || (present_surface && s_headless)) fence_wait(f);
    if (present_surface) eng_reshade_dump_write(f);
    if (present_surface && tr_on()) tr_present();
    eng_submit_done();
}

static void eng_submit_and_wait(void* user, u32 reason)
{
    (void)user; (void)reason;
    eng_submit(0, 1);
}

/* ---- the query fence without the wait (RSX_QUERY_ASYNC) --------------------
 * rsx_draw_backend.submit_fenced: the query fence's submit goes to the GPU
 * and the walker goes on. A thread of the engine's waits for it on an event
 * of its own, delivers its reports and every earlier submit's
 * (eng_poll_submits), then calls the draw engine back, which lands the
 * title's label -- one job after another, in the order they came. Without
 * that thread the wait is the walker's, as in submit_and_wait. */
#define ENG_QA_JOBS 8
typedef struct { u64 fence; void (*done)(void*); void* arg; } EngQaJob;
static EngQaJob s_qa_job[ENG_QA_JOBS];
static u32 s_qa_head, s_qa_tail;                 /* under s_qa_lock */
static SRWLOCK s_qa_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_qa_cond = CONDITION_VARIABLE_INIT;   /* a job in, a job out, the end */
static HANDLE s_qa_thread, s_qa_event;
static volatile LONG s_qa_quit;
static int s_qa_state;                           /* 0 not tried, 1 running, -1 could not start */

/* Until the GPU is past v -- or the device is gone, or the end is asked for
 * with work that will not finish: what is owed then lands as it stands. */
static void eng_qa_wait(u64 v)
{
    while (!fence_done(v)) {
        if (s_qa_event && SUCCEEDED(CALL(s_fence, SetEventOnCompletion, v, s_qa_event))) {
            /* (an event a wait given up on set late: looked at again) */
            if (WaitForSingleObject(s_qa_event, 2000) == WAIT_OBJECT_0) continue;
        } else {
            Sleep(1);
        }
        if (ReadAcquire(&s_qa_quit) || !s_ready || CALL0(s_dev, GetDeviceRemovedReason) != S_OK) return;
    }
}
static DWORD WINAPI eng_qa_main(LPVOID arg)
{
    (void)arg;
    AcquireSRWLockExclusive(&s_qa_lock);
    for (;;) {
        while (s_qa_head == s_qa_tail && !s_qa_quit)
            SleepConditionVariableSRW(&s_qa_cond, &s_qa_lock, INFINITE, 0);
        if (s_qa_head == s_qa_tail) break;       /* the end, with nothing owed */
        const EngQaJob j = s_qa_job[s_qa_head % ENG_QA_JOBS];
        ReleaseSRWLockExclusive(&s_qa_lock);
        eng_qa_wait(j.fence);
        eng_poll_submits();                      /* its reports, after every earlier submit's */
        j.done(j.arg);
        AcquireSRWLockExclusive(&s_qa_lock);
        s_qa_head++;
        WakeAllConditionVariable(&s_qa_cond);    /* a walker waiting for room */
    }
    ReleaseSRWLockExclusive(&s_qa_lock);
    return 0;
}
static int eng_qa_start(void)
{
    if (s_qa_state) return s_qa_state > 0;
    s_qa_state = -1;
    s_qa_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!s_qa_event) return 0;
    s_qa_quit = 0; s_qa_head = s_qa_tail = 0;
    s_qa_thread = CreateThread(NULL, 0, eng_qa_main, NULL, 0, NULL);
    if (!s_qa_thread) { CloseHandle(s_qa_event); s_qa_event = NULL; return 0; }
    SetThreadPriority(s_qa_thread, THREAD_PRIORITY_HIGHEST);   /* asleep but for a moment a fence */
    s_qa_state = 1;
    return 1;
}
/* After the GPU is idle: every job lands, then the thread ends. */
static void eng_qa_stop(void)
{
    if (s_qa_thread) {
        AcquireSRWLockExclusive(&s_qa_lock);
        InterlockedExchange(&s_qa_quit, 1);
        ReleaseSRWLockExclusive(&s_qa_lock);
        WakeAllConditionVariable(&s_qa_cond);
        WaitForSingleObject(s_qa_thread, INFINITE);
        CloseHandle(s_qa_thread); s_qa_thread = NULL;
    }
    if (s_qa_event) { CloseHandle(s_qa_event); s_qa_event = NULL; }
    s_qa_head = s_qa_tail = 0; s_qa_quit = 0; s_qa_state = 0;
}
static void eng_submit_fenced(void* user, void (*done)(void* arg), void* arg)
{
    (void)user;
    if (!eng_qa_start()) { eng_submit(0, 1); done(arg); return; }
    eng_submit(0, 0);
    const u64 f = s_fence_value;                 /* this submit's; with nothing to submit, the last one's */
    AcquireSRWLockExclusive(&s_qa_lock);
    if (s_qa_head == s_qa_tail && fence_done(f)) {   /* nothing owed before it, and done: it lands now */
        ReleaseSRWLockExclusive(&s_qa_lock);
        eng_poll_submits();
        done(arg);
        return;
    }
    while (s_qa_tail - s_qa_head >= ENG_QA_JOBS) SleepConditionVariableSRW(&s_qa_cond, &s_qa_lock, INFINITE, 0);
    EngQaJob* j = &s_qa_job[s_qa_tail % ENG_QA_JOBS];
    j->fence = f; j->done = done; j->arg = arg;
    s_qa_tail++;
    ReleaseSRWLockExclusive(&s_qa_lock);
    WakeAllConditionVariable(&s_qa_cond);
}

/* ---- readback and present -------------------------------------------------- */

static ID3D12CommandAllocator* s_aux_alloc;
static ID3D12Resource* s_readback; static u32 s_readback_cap;

/* Diagnostics only (present log, trace triggers, surface dumps, frame grabs):
 * wait for the GPU so the bytes are the frame just submitted. */
/* host: the rectangle is in the texture's own pixels, read as they are. */
static void eng_readback_at(u32 surface, u32 x, u32 y, u32 w, u32 h, void* out, u32 out_pitch, int host)
{
    EngObj* o = eng_owner(surface);
    if (!o || !out || !out_pitch || !w || !h || !s_ready) return;
    /* A display buffer whose frame is its full-size image: that image. */
    EngObj out_img; EngObj* const real = o;
    if (o->out && o->out_cur) {
        memset(&out_img, 0, sizeof out_img);
        out_img.res = o->out; out_img.state = o->out_state; out_img.fmt = o->fmt;
        out_img.w = o->out_w; out_img.h = o->out_h; out_img.gw = o->gw; out_img.gh = o->gh;
        o = &out_img;
    }
    /* The caller's rectangle is in guest pixels; the texture may be larger.
     * Read the matching host rectangle and resample it (nearest) on the way
     * out, so the caller sees the surface at the size it asked for. */
    const u32 gw = w, gh = h;
    const int scaled = !host && o->gw && o->gh && (o->gw != o->w || o->gh != o->h);
    if (scaled) {
        if (x + w > o->gw || y + h > o->gh) return;
        const u32 x0 = (u32)((u64)x * o->w / o->gw), x1 = (u32)((u64)(x + w) * o->w / o->gw);
        const u32 y0 = (u32)((u64)y * o->h / o->gh), y1 = (u32)((u64)(y + h) * o->h / o->gh);
        x = x0; y = y0; w = x1 > x0 ? x1 - x0 : 1u; h = y1 > y0 ? y1 - y0 : 1u;
    }
    if (x + w > o->w || y + h > o->h) return;
    const u32 bpp = eng_bpp(o->fmt);
    const u32 pitch = (w * bpp + 255u) & ~255u;
    const u32 need = pitch * h;
    if (need > s_readback_cap) {
        RELEASE(s_readback);
        s_readback = make_buffer(D3D12_HEAP_TYPE_READBACK, need, D3D12_RESOURCE_STATE_COPY_DEST);
        s_readback_cap = s_readback ? need : 0;
        if (!s_readback) return;
    }
    if (!s_aux_alloc && FAILED(CALL(s_dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&s_aux_alloc)))
        return;
    /* Everything submitted so far has to have run, including whatever list
     * last used the aux allocator. */
    eng_enc_settle();
    fence_wait(s_fence_value);
    CALL0(s_aux_alloc, Reset);
    CALL(s_list, Reset, s_aux_alloc, NULL);
    if (real->ms && real->ms_dirty) eng_ms_resolve((u32)(real - s_obj) + 1);   /* (its twin's draws first) */
    res_transition(o->res, &o->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    bar_flush();
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    src.pResource = o->res; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
    dst.pResource = s_readback; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = o->fmt;
    dst.PlacedFootprint.Footprint.Width = w; dst.PlacedFootprint.Footprint.Height = h;
    dst.PlacedFootprint.Footprint.Depth = 1; dst.PlacedFootprint.Footprint.RowPitch = pitch;
    D3D12_BOX box = { x, y, 0, x + w, y + h, 1 };
    eng_check_copy(dst.PlacedFootprint.Offset, pitch, "readback");
    CALL(s_list, CopyTextureRegion, &dst, 0, 0, 0, &src, &box);
    if (o == &out_img) real->out_state = out_img.state;
    CALL0(s_list, Close);
    ID3D12CommandList* lists[1] = { (ID3D12CommandList*)s_list };
    eng_present_order();
    CALL(s_queue, ExecuteCommandLists, 1, lists);
    fence_wait(fence_signal());
    u8* p = NULL; D3D12_RANGE rg = { 0, need };
    if (SUCCEEDED(CALL(s_readback, Map, 0, &rg, (void**)&p))) {
        if (!scaled) {
            for (u32 r = 0; r < h; r++) memcpy((u8*)out + (size_t)r * out_pitch, p + (size_t)r * pitch, (size_t)w * bpp);
        } else {
            for (u32 r = 0; r < gh; r++) {
                const u8* srow = p + (size_t)(((u64)r * h + h / 2) / gh) * pitch;
                u8* drow = (u8*)out + (size_t)r * out_pitch;
                for (u32 c = 0; c < gw; c++)
                    memcpy(drow + (size_t)c * bpp, srow + (size_t)(((u64)c * w + w / 2) / gw) * bpp, bpp);
            }
        }
        D3D12_RANGE wr = {0, 0}; CALL(s_readback, Unmap, 0, &wr);
    }
}
static void eng_readback(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h, void* out, u32 out_pitch)
{
    (void)user;
    eng_readback_at(surface, x, y, w, h, out, out_pitch, 0);
}

/* Opt-in readback of the presented surface to a PPM, as the Metal backend:
 * RSX_REPLAY_DUMP_PATH (tools/rsx_replay names each file), PS3RECOMP_FRAME_GRAB
 * (<prefix>.req asks for one <prefix>.ppm; tools/autoplay.sh's HUD check; a
 * request file holding a number n asks for n frames in a row, <prefix>.000.ppm on) and
 * PS3RECOMP_FRAME_DUMP every PS3RECOMP_FRAME_EVERY presents, at the guest's
 * size, or the internal resolution's with PS3RECOMP_FRAME_HOST=1. The METAL-named
 * variables are honoured too, so the Mac tools run unchanged. */
static const char* env2(const char* a, const char* b)
{
    const char* v = getenv(a);
    if (!v || !*v) v = getenv(b);
    return (v && *v) ? v : NULL;
}
static void eng_dump_frame(u32 surface)
{
    EngObj* o = eng_owner(surface);
    if (!o || o->fmt != DXGI_FORMAT_R8G8B8A8_UNORM) return;
    const char* path = getenv("RSX_REPLAY_DUMP_PATH");
    if (path && !*path) path = NULL;
    char seqpath[1024], grab_req[1024], grab_tmp[1024], grab_out[1024];
    int grabbing = 0;
    static const char* grab = (const char*)1;
    if (grab == (const char*)1) grab = env2("PS3RECOMP_FRAME_GRAB", "PS3RECOMP_METAL_FRAME_GRAB");
    static unsigned burst_left, burst_at;   /* a request holding a number n > 1: n frames in a row, <prefix>.000.ppm on */
    int burst = 0;
    if (!path && grab) {
        snprintf(grab_req, sizeof grab_req, "%s.req", grab);
        if (!burst_left && _access(grab_req, 0) == 0) {
            FILE* rf = fopen(grab_req, "rb");
            unsigned n = 0;
            if (rf) { if (fscanf(rf, "%u", &n) != 1) n = 0; fclose(rf); }
            if (n > 1 && n <= 999) { burst_left = n; burst_at = 0; }
        }
        if (burst_left) {
            snprintf(seqpath, sizeof seqpath, "%s.%03u.ppm", grab, burst_at++);
            path = seqpath; burst = 1;
            if (!--burst_left) remove(grab_req);
        } else if (_access(grab_req, 0) == 0) {
            snprintf(grab_tmp, sizeof grab_tmp, "%s.ppm.tmp", grab);
            snprintf(grab_out, sizeof grab_out, "%s.ppm", grab);
            path = grab_tmp; grabbing = 1;
        }
    }
    if (!path) {
        static const char* dump = (const char*)1;
        if (dump == (const char*)1) dump = env2("PS3RECOMP_FRAME_DUMP", "PS3RECOMP_METAL_FRAME_DUMP");
        if (!dump) return;
        static unsigned frame, every; static int seq = -1;
        if (!every) { const char* e = env2("PS3RECOMP_FRAME_EVERY", "PS3RECOMP_METAL_FRAME_EVERY"); every = e ? (unsigned)atoi(e) : 120u; if (!every) every = 120u; }
        if (seq < 0) seq = env2("PS3RECOMP_FRAME_SEQ", "PS3RECOMP_METAL_FRAME_SEQ") ? 1 : 0;
        if ((++frame % every) != 0) return;
        path = dump;
        if (seq) { snprintf(seqpath, sizeof seqpath, "%s.%06u.ppm", dump, frame); path = seqpath; }
    }
    /* PS3RECOMP_FRAME_HOST=1: at the internal resolution, not the guest's. */
    static int host = -1;
    if (host < 0) host = env2("PS3RECOMP_FRAME_HOST", "PS3RECOMP_METAL_FRAME_HOST") ? 1 : 0;
    const int full = o->out && o->out_cur;   /* the frame is its full-size image */
    const u32 w = (o->gw && !host) ? o->gw : full ? o->out_w : o->w, h = (o->gh && !host) ? o->gh : full ? o->out_h : o->h;
    if (!w || !h || w > 16384 || h > 16384) return;
    u8* rgba = (u8*)malloc((size_t)w * h * 4);
    u8* rgb = (u8*)malloc((size_t)w * h * 3);
    if (!rgba || !rgb) { free(rgba); free(rgb); return; }
    eng_readback_at(surface, 0, 0, w, h, rgba, w * 4, host);
    for (size_t p = 0; p < (size_t)w * h; p++) { rgb[p*3] = rgba[p*4]; rgb[p*3+1] = rgba[p*4+1]; rgb[p*3+2] = rgba[p*4+2]; }
    FILE* f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%u %u\n255\n", w, h);
        fwrite(rgb, 1, (size_t)w * h * 3, f);
        fclose(f);
        if (grabbing) { remove(grab_out); rename(grab_tmp, grab_out); remove(grab_req); }
        else if (!burst) fprintf(stderr, "[rsx engine/d3d12] captured frame to %s\n", path);
    }
    free(rgba); free(rgb);
}

static void eng_present(void* user, u32 surface)
{
    (void)user;
    eng_debug_drain();
    { static int on = -1; static unsigned n = 0;
      if (on < 0) on = getenv("RSX_OBJ_STATS") ? 1 : 0;
      if (on && (++n % 600) == 0) {
          fprintf(stderr, "[rsx engine/d3d12] objects: %u slots used, %u free (present %u); per 600 presents: %u textures, %u targets, %u snapshots (+%u reused, pool %u), %u vertex buffers created\n",
                  s_obj_count, s_obj_free_count, n, s_stat_tex, s_stat_rt, s_stat_snap, s_stat_snap_reused, s_snap_pool_n, s_stat_buf);
          s_stat_tex = s_stat_rt = s_stat_snap = s_stat_snap_reused = s_stat_buf = 0; } }
    if (!eng_owner(surface)) { eng_submit(0, 0); return; }
    eng_submit(surface, 0);
    /* The frame grab shows what was presented: after FXAA when it is on. */
    eng_dump_frame(s_up_shown && !s_headless ? s_up_shown
                   : rsx_aa_mode() == 1 && s_aa_obj && !s_headless ? s_aa_obj : surface);
}

static const rsx_draw_backend s_engine_backend = {
    .user                 = NULL,
    .init                 = eng_init,
    .shutdown             = eng_shutdown,
    .submit_and_wait      = eng_submit_and_wait,
    .texture_create       = eng_texture_create,
    .texture_upload       = eng_texture_upload,
    .texture_release      = eng_obj_release,
    .color_target_create  = eng_color_target_create,
    .color_target_release = eng_obj_release,
    .surface_view         = eng_surface_view,
    .depth_target_create  = eng_depth_target_create,
    .depth_target_release = eng_obj_release,
    .depth_snapshot       = eng_depth_snapshot,
    .depth_snapshot_rgba8 = eng_depth_snapshot_rgba8,
    .color_snapshot       = eng_color_snapshot,
    .query_begin          = eng_query_begin,
    .query_set            = eng_query_set,
    .query_report         = eng_query_report,
    .pipeline_create      = eng_pipeline_create,
    .pipeline_release     = eng_pipeline_release,
    .bind_targets         = eng_bind_targets,
    .bind_pipeline        = eng_bind_pipeline,
    .bind_vs_constants    = eng_bind_vs_constants,
    .reuse_vs_constants   = eng_reuse_vs_constants,
    .bind_ps_constants    = eng_bind_ps_constants,
    .bind_textures        = eng_bind_textures,
    .bind_vertex_textures = eng_bind_vertex_textures,
    .set_viewport         = eng_set_viewport,
    .set_scissor          = eng_set_scissor,
    .set_stencil_ref      = eng_set_stencil_ref,
    .draw                 = eng_draw,
    .buffer_wrap          = eng_buffer_wrap,
    .buffer_release       = eng_buffer_release,
    .draw_buffer          = eng_draw_buffer,
    .clear_color          = eng_clear_color,
    .clear_depth_stencil  = eng_clear_depth_stencil,
    .clear_depth_stencil_rect = eng_clear_depth_stencil_rect,
    .present              = eng_present,
    .readback             = eng_readback,
    .hdr_plane_packed     = 1,
    .bind_vs_constants_prev = eng_bind_vs_constants_prev,
    .submit_fenced        = eng_submit_fenced,
};

/* ---- public API -------------------------------------------------------------- */

static void eng_release_device(void)
{
    eng_enc_stop();
    eng_qa_stop();
    eng_present_thread_stop();
    if (s_swap && s_display == DISP_FULLSCREEN) CALL(s_swap, SetFullscreenState, FALSE, NULL);
    RELEASE(s_zero_cb); RELEASE(s_readback); s_readback_cap = 0; RELEASE(s_aux_alloc);
    RELEASE(s_null_tex); RELEASE(s_blit_pso); RELEASE(s_depth_pso); RELEASE(s_depth_pack_pso);
    RELEASE(s_present_pso); RELEASE(s_fxaa_pso); RELEASE(s_present_hdr_pso); rsx_hdr_display_release();
    RELEASE(s_easu_pso); RELEASE(s_rcas_pso);
    RELEASE(s_motion_pso); RELEASE(s_taa_pso); RELEASE(s_taa_out_pso); RELEASE(s_up_in_pso);
    RELEASE(s_fg_cover_pso); RELEASE(s_fg_take_pso);
    RELEASE(s_rs_pso); s_rs_pso_tried = 0; RELEASE(s_rs_rb[0]); RELEASE(s_rs_rb[1]); s_rs_dump_due = 0;
    RELEASE(s_up_in_hdr_pso); RELEASE(s_up_out_hdr_pso);
    rsx_up_close();
    RELEASE(s_plane); RELEASE(s_plane_rtv); RELEASE(s_plane_srv); s_plane_w = s_plane_h = s_plane_surface = 0;
    RELEASE(s_plane2); RELEASE(s_plane2_rtv); RELEASE(s_plane2_srv); s_plane2_w = s_plane2_h = s_plane2_surface = 0;
    RELEASE(s_overlay_hdr_pso); RELEASE(s_ovl); RELEASE(s_ovl_rtv); RELEASE(s_ovl_srv); s_ovl_w = s_ovl_h = 0;
    RELEASE(s_depth_ms_pso); RELEASE(s_depth_pack_ms_pso); RELEASE(s_zcopy_ms_pso);
    RELEASE(s_helper_vs_blob); RELEASE(s_helper_blit_blob);
    RELEASE(s_rootsig); RELEASE(s_helper_rootsig);
    RELEASE(s_qheap); RELEASE(s_qread); RELEASE(s_tsheap); RELEASE(s_tsread); RELEASE(s_pheap); RELEASE(s_pread);
    for (u32 i = 0; i < ENG_FRAMES; i++) {
        RELEASE(s_smp_gpu[i]); RELEASE(s_alloc[i]); s_alloc_fence[i] = 0;
        RELEASE(s_calloc[i]); s_calloc_fence[i] = 0;
    }
    RELEASE(s_clist);
    RELEASE(s_srv_gpu); RELEASE(s_srv_cpu); RELEASE(s_rtv_cpu); RELEASE(s_dsv_cpu); RELEASE(s_smp_cpu);
    RELEASE(s_rtv_ms); RELEASE(s_dsv_ms); RELEASE(s_srv_ms);
    RELEASE(s_rtv_out); RELEASE(s_srv_out);
    RELEASE(s_list);
    if (s_fence_event) { CloseHandle(s_fence_event); s_fence_event = NULL; }
    RELEASE(s_fence); s_fence_value = s_fence_exec = 0; s_fence_sub = 0;
    for (u32 i = 0; i < 3; i++) RELEASE(s_backbuf[i]);
    RELEASE(s_backbuf_rtv_heap); RELEASE(s_offscreen); RELEASE(s_swap);
    RELEASE(s_queue);
    if (s_sl_on) { rsx_sl_stop(); s_sl_on = 0; }
    RELEASE(s_dev);
    if (s_hwnd) { DestroyWindow(s_hwnd); s_hwnd = NULL; }
    s_ready = 0;
}

int rsx_d3d12_engine_init(u32 width, u32 height, const char* title)
{
    const char* hl = getenv("PS3RECOMP_D3D12_HEADLESS");
    s_headless = (hl && *hl && *hl != '0');
    s_width = width ? width : 1280; s_height = height ? height : 720;
    s_vsync = eng_read_vsync();
    eng_read_scale();
    eng_read_hdr();
    { const char* e = getenv("RSX_BUF_POOL"); if (e && *e == '0') g_eng_buf_pool = 0; }
    { const char* e = getenv("RSX_TEX_HEAPS"); if (e && *e == '0') g_eng_tex_heaps = 0; }
    { const char* e = getenv("RSX_VB_PAGES"); if (e && *e == '0') g_eng_vb_pages = 0; }
    /* Per-monitor DPI awareness, before any window exists: without it a
     * 4K display at 125% scaling reports 3072x1728, the borderless window
     * covers that and Windows stretches it, and a 1280x720 window is drawn
     * at 1600x900 through the desktop compositor's scaler. */
    { HMODULE u32 = GetModuleHandleA("user32.dll");
      typedef BOOL (WINAPI *SetCtxFn)(DPI_AWARENESS_CONTEXT);
      SetCtxFn set_ctx = u32 ? (SetCtxFn)(void*)GetProcAddress(u32, "SetProcessDpiAwarenessContext") : NULL;
      if (!set_ctx || !set_ctx(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) SetProcessDPIAware(); }
    eng_read_display();

    /* The engine is this backend's default; PS3RECOMP_RSX_ENGINE=vtable is
     * the way back to the rsx_state path. The query needs a registered
     * backend to answer, so register first and undo on a no. */
    rsx_draw_engine_set_backend(&s_engine_backend);
    rsx_draw_engine_set_default(1);
    if (!rsx_draw_engine_enabled()) { rsx_draw_engine_set_backend(NULL); return -1; }

    if (!s_headless) {
        s_hwnd = eng_create_window(s_win_w, s_win_h, title);
        if (s_hwnd) rsx_host_mouse_attach(s_hwnd);
        if (!s_hwnd) { fprintf(stderr, "[RSX d3d12] window creation failed\n"); rsx_draw_engine_set_backend(NULL); return -1; }
    }
    if (eng_init_device(s_win_w, s_win_h) != 0) {
        fprintf(stderr, "[RSX d3d12] device initialisation failed; falling back to the vtable path\n");
        eng_release_device();
        rsx_draw_engine_set_backend(NULL);
        return -1;
    }
    if (eng_ms_want() > 1) eng_ms_apply(eng_ms_want());
    s_zero_cb = make_buffer(D3D12_HEAP_TYPE_UPLOAD, 16384, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (s_zero_cb) { void* m = NULL; D3D12_RANGE nr = {0, 0}; if (SUCCEEDED(CALL(s_zero_cb, Map, 0, &nr, &m))) { memset(m, 0, 16384); CALL(s_zero_cb, Unmap, 0, NULL); } }
    s_zero_va = s_zero_cb ? CALL0(s_zero_cb, GetGPUVirtualAddress) : 0;
    s_ready = 1;
    eng_batch_open();
    if (rsx_draw_engine_init(s_width, s_height) != 0) {
        fprintf(stderr, "[RSX d3d12] draw engine init failed\n");
        eng_release_device();
        rsx_draw_engine_set_backend(NULL);
        return -1;
    }
    s_active = 1;
    fprintf(stderr, "[RSX d3d12] %s (%ux%u), register-file draw engine, vsync %d, internal resolution x%.2f (%ux%u)\n",
            s_headless ? "headless" : s_display == DISP_FULLSCREEN ? "full screen" : s_display == DISP_BORDERLESS ? "borderless" : "windowed",
            s_win_w, s_win_h, s_vsync, s_scale, sc_dim(s_width), sc_dim(s_height));
    return 0;
}

void rsx_d3d12_engine_shutdown(void)
{
    if (!s_active) return;
    rsx_draw_engine_shutdown();       /* flushes through submit_and_wait */
    rsx_draw_engine_set_backend(NULL);
    eng_shutdown(NULL);
    eng_release_device();
    s_active = 0;
}

int rsx_d3d12_engine_active(void) { return s_active; }

/* RSX_HDR: every 60th pump, whether the displays changed (the factory went
 * stale: HDR switched in Windows, a display added or set up anew) or the
 * window moved to another display; then whether HDR is on for the one it is
 * on now, and a new swap chain if that is not what it has. */
static void eng_hdr_poll(void)
{
    static u32 n;
    if (!s_hdr_want || ++n % 60) return;
    if (!rsx_hdr_display_stale(s_hwnd)) return;
    const EngHdrDisplay d = eng_hdr_display();
    if ((d.hdr && s_present_hdr_pso) != s_hdr_on) {
        fprintf(stderr, "[rsx engine/d3d12] HDR: the display %s HDR now; a new swap chain\n", d.hdr ? "has" : "has no");
        s_hdr_force = 1;
        g_rsx_display_reload = 1;
    } else if (s_hdr_on) {
        eng_hdr_levels(&d);
    }
}

int rsx_d3d12_engine_pump_messages(void)
{
    if (s_headless) return 0;
    if (s_ready && s_swap) eng_hdr_poll();
    if (s_moved && s_ready && s_swap) {
        s_moved = 0;
        if (s_display != DISP_WINDOWED && !IsIconic(s_hwnd)) {
            RECT rc;
            eng_monitor(&rc);
            if (memcmp(&rc, &s_mon_rect, sizeof rc)) g_rsx_display_reload = 1;
        }
    }
    static ULONGLONG retry_at;
    if (s_ready && !s_headless && ((s_swap && g_rsx_display_reload) ||
                                   (!s_swap && GetTickCount64() >= retry_at))) {
        eng_display_reload();
        if (!s_swap) retry_at = GetTickCount64() + 500;
    }
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) return -1;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return s_window_closed ? -1 : 0;
}

u32 rsx_d3d12_engine_debug_color(void) { return s_clear_argb; }
u32 rsx_d3d12_engine_readback_center(void) { return rsx_draw_engine_readback_center(); }

#endif /* _WIN32 */

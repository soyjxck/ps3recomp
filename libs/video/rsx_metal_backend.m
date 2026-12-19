/*
 * ps3recomp - RSX -> Metal backend (macOS / Apple Silicon)
 *
 * The first non-Windows render path in the project. It implements the subset
 * of the rsx_backend vtable needed to drive a guest clear/draw/flip loop:
 * `clear` captures the colour written by NV4097_CLEAR_SURFACE,
 * `set_render_target` tracks the guest's surface dimensions, the draw
 * callbacks record draws with their vertices fetched out of guest memory, and
 * present replays them into a drawable. Every dispatch site in rsx_commands.c
 * is guarded (`if (s_backend && s_backend->x)`), so a partial vtable is the
 * intended way to bring a backend up incrementally.
 *
 * Guest shaders. A draw runs the guest's own vertex and fragment programs
 * when both translate: the NV40 microcode goes through the RSX decompilers
 * (HLSL), then rsx_hlsl_to_msl (glslang + spirv-cross), then
 * -newLibraryWithSource:. What the D3D12 backend does with those programs is
 * mirrored here field for field -- where the vertex program starts, how the
 * fragment program is located and keyed, the viewport epilogue, the per-draw
 * constant blocks -- because that is the path real titles have exercised.
 * With no vertex program loaded, or with the translator compiled out, a draw
 * falls back to the built-in fixed-function shader, which is what the
 * clear/draw host checks use.
 *
 * Guest textures. A guest-program draw binds the enabled texture units the
 * way the D3D12 backend does: SET_TEXTURE_FORMAT's location bits say where
 * the bytes are, rsx_texture_layout says what shape they are,
 * rsx_texture_decode turns them into host rows, and the TEXTURE_CONTROL1
 * crossbar becomes the texture's swizzle. Every mip level the register says
 * is there is uploaded, and the sampler's mip filter and LOD range come from
 * SET_TEXTURE_FILTER and SET_TEXTURE_CONTROL0. A unit SET_TEXTURE_FORMAT
 * bit 2 marks as a cube map becomes an MTLTextureTypeCube of six faces, and
 * the fragment program is compiled against that so it samples with a
 * direction. NV4097_SET_VERTEX_TEXTURE_* units go through the same path and
 * bind to the vertex stage, so a transform program's TXL samples.
 *
 * Render targets. SET_SURFACE_COLOR_TARGET picks colour surface A, B or one of
 * the MRT sets, and a colour offset that is not a registered display buffer is
 * an offscreen surface: a texture in a registry keyed by that raw offset, kept
 * across frames because a surface rendered in one frame is sampled in the next.
 * Each record carries the target it was recorded against, and present walks the
 * records opening one render pass per contiguous run with the same target. A
 * texture unit bound at a registered surface's offset then samples that surface
 * rather than guest memory, which is what render-to-texture is.
 *
 * Why Metal rather than SDL_Renderer: SDL2's renderer is a 2D sprite API with
 * no route to a custom vertex program, depth/stencil, MRT or render-to-texture,
 * so it cannot grow into the real pipeline.
 */
#import <Metal/Metal.h>
#include <sys/stat.h>
#include <unistd.h>
#include <os/lock.h>
#include <pthread.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#if !TARGET_OS_IPHONE
#  import <AppKit/AppKit.h>
#endif
/* PS3_UPSCALE=metalfx. MetalFX (macOS 13+) is looked up when it is first
 * asked for rather than linked, so nothing that builds this file needs
 * another framework on its link line, and an older system just goes
 * without it. */
#if !TARGET_OS_IPHONE && __has_include(<MetalFX/MetalFX.h>)
#  import <MetalFX/MetalFX.h>
#  define ENG_HAVE_METALFX 1
#endif

#include <stdatomic.h>
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <servers/bootstrap.h>
#include <IOSurface/IOSurfaceRef.h>
#include "rsx_host_surface.h"
#include "rsx_commands.h"
#include "rsx_metal_backend.h"
#include "rsx_host_mouse.h"
#include "rsx_vertex_fetch.h"
#include "rsx_primitives.h"
#include "rsx_vp_decompiler.h"
#include "rsx_fp_decompiler.h"
#include "rsx_shader_msl.h"
#include "rsx_texture_layout.h"
#include "../../include/ps3emu/ps3_ftrace.h"   /* PS3_FTRACE: encode / GPU wait / readback spans */
/* SMAA (RSX_AA=smaa): its shaders and lookup textures, MIT, third_party/smaa. */
#include "../../third_party/smaa/smaa_msl.h"
#include "../../third_party/smaa/AreaTex.h"
#include "../../third_party/smaa/SearchTex.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "ps3emu/log_first.h"

/* ------------------------------------------------------------------------- */

static id<MTLDevice>       s_dev;
static id<MTLCommandQueue> s_queue;
static CAMetalLayer*       s_layer;      /* windowed only   */
static id<MTLTexture>      s_offscreen;  /* headless only   */
static id<MTLTexture>      s_depth;      /* depth + stencil, both surfaces  */
static NSWindow*           s_window;
static volatile uint8_t    s_keys[256];    /* host keys down, by macOS virtual keycode */
static volatile int        s_key_focus;    /* game window is key and the app is active */
static id                  s_key_monitor;
/* The window's mouse, for a port played with it (rsx_host_mouse.h). */
static volatile int        s_mouse_want;      /* the port asked for the cursor */
static volatile int        s_mouse_held;      /* and has it: the window is in front */
static int                 s_mouse_dx, s_mouse_dy, s_mouse_wheel;   /* since last taken (atomic) */
static volatile unsigned   s_mouse_buttons;   /* bit n: button n is down, while held */
/* While it is free (not held): where the cursor is over the window's picture,
 * 0..1 from its top left (-1: outside, or not known yet), and its buttons --
 * a port's own panel (rsx_metal_backend_cursor). */
static volatile float      s_cursor_x = -1.0f, s_cursor_y = -1.0f;
static volatile unsigned   s_cursor_buttons;
static double              s_mouse_fx, s_mouse_fy, s_mouse_fwheel;  /* main thread: fractions carried over */
static int                 s_headless;
static int                 s_closed;
static int                 s_ready;
static u32                 s_width  = 1280;
static u32                 s_height = 720;

/* Host-surface mode (PS3RECOMP_HOST_SURFACES, see rsx_host_surface.h): no
 * window and no NSApplication in this process; frames go into IOSurfaces a
 * launcher process owns and shows in its own window, which outlives this
 * process image across an exitspawn. s_headless stays 0 -- presents are
 * paced by the in-flight semaphore exactly as windowed ones are -- and s_window
 * stays nil, so everything that is about the window is skipped. */
static int                 s_host;
static rsx_host_control*   s_host_ctl;
static mach_port_t         s_host_port;          /* the launcher's service */
static id<MTLTexture>      s_host_tex[RSX_HOST_SLOTS];
static u32                 s_host_w, s_host_h, s_host_gen;
static dispatch_source_t   s_host_watch;          /* the launcher's exit */

/* ---- vertex layout ----------------------------------------------------------
 * Every draw carries all 16 RSX vertex attributes as float4, fetched on the
 * CPU by rsx_fetch_attrib: 256 bytes per vertex, attribute i at offset i*16.
 * That is the layout a decompiled vertex program expects (ATTRn arrives at
 * [[attribute(n)]]), and the built-in shader reads slots 0, 3 and 8 of the
 * same layout, so one staging buffer and one vertex descriptor serve both.
 * --------------------------------------------------------------------------*/

#define MTL_ATTRIBS        16
#define MTL_MAX_RECORDS    4096
#define MTL_MAX_VERTS      (256u * 1024u)
#define MTL_VB_INDEX       30      /* buffer(0) and buffer(1) are the constant blocks */

typedef struct { float a[MTL_ATTRIBS][4]; } MtlVertex;

/* ---- the frame's record stream ----------------------------------------------
 * RSX work arrives while the guest builds its frame; the flip comes later. So
 * draws are recorded with their vertices already fetched out of guest memory,
 * then replayed at present time. This mirrors the D3D12 backend's
 * D3D12DrawRecord / render_frame split.
 *
 * Clears are records in the same ordered stream, because a clear in the middle
 * of a frame is something a title really does -- it draws the world, clears
 * depth, and draws the first-person weapon over it. Replaying every draw into
 * one pass that clears once at the top loses that clear entirely. So a clear
 * record ends the open render pass and starts a new one whose flagged
 * attachments load-action Clear and whose others load-action Load.
 *
 * Render targets hang off the same stream: a target change is one more reason
 * to end the pass and open the next one somewhere else.
 * --------------------------------------------------------------------------*/

/* NV4097_CLEAR_SURFACE flags: 0x01 depth, 0x02 stencil, and one bit per colour
 * channel in 0xF0 (nouveau's NV30_3D_CLEAR_BUFFERS layout). A title clears the
 * four colour channels together, so 0xF0 is treated as one colour bit here,
 * exactly as the old clear callback did. */
#define MTL_CLEAR_DEPTH    0x01u
#define MTL_CLEAR_STENCIL  0x02u
#define MTL_CLEAR_COLOR    0xF0u

/* Which surfaces a record is aimed at, latched when the record is made because
 * the guest retargets several times inside a frame and present replays it long
 * after the registers moved on. Every record carries one, draws and clears
 * alike: a clear belongs to a surface as much as a draw does. */
typedef struct {
    u32 off;                  /* 0 = a display buffer (the drawable); else the
                               * raw RSX offset an offscreen surface is keyed by */
    u32 mrt[3];               /* colour targets B, C, D, 0 = none  */
    u32 w, h;                 /* the surface's size at record time */
    u32 fmt;                  /* SET_SURFACE_FORMAT                */
    u32 zeta_off;             /* SET_SURFACE_ZETA_OFFSET           */
    /* The guest viewport rect in target pixels. Only draws use it; a clear is
     * a load action over the whole attachment. */
    u32 vp_x, vp_y, vp_w, vp_h;
} MtlTarget;

typedef struct {
    u32 base;        /* first vertex in s_verts               */
    u32 count;       /* vertex count after primitive expansion */
    MTLPrimitiveType topology;
    int blend_enable;
    u32 blend_sfactor, blend_dfactor, blend_equation;
    u32 color_mask;  /* NV4097_SET_COLOR_MASK word              */
    MTLCullMode cull;
    MTLWinding  winding;
    int ds_idx;      /* slot in s_ds_cache, or -1 for no test / no writes */
    u32 stencil_ref; /* SET_STENCIL_FUNC_REF; encoder state, not pipeline */
    /* Guest programs: cache slots, or -1 when the draw uses the built-in
     * shader. Slots are stable for the whole frame (see s_caches_full). */
    int vs_idx, fs_idx;
    u32 vp_cb_off;            /* VPConst block in s_cb                  */
    u32 fp_cb_off, fp_cb_len; /* PSConstants block in s_cb              */
    /* Per texture unit: texture and sampler cache slots, or -1 for the
     * zero texture / default sampler. Guest-program draws only. */
    int tex[RSX_MAX_TEXTURES];
    int samp[RSX_MAX_TEXTURES];
    /* The same, for the four vertex-texture units a transform program's TXL
     * samples. They share the caches with the fragment units. */
    int vtex[RSX_MAX_VERTEX_TEXTURES];
    int vsamp[RSX_MAX_VERTEX_TEXTURES];
    /* Render-to-texture: the surface-view slot a unit samples, -1 = none. It
     * takes precedence over tex[], which is the guest-memory upload. */
    int tex_rt[RSX_MAX_TEXTURES];
    MtlTarget rt;
    float mvp[16];   /* built-in path: 4 rows of the RSX vertex-constant matrix */
} MtlDraw;

/* One NV4097_CLEAR_SURFACE, with the values rsx_commands.c decoded out of
 * SET_COLOR_CLEAR_VALUE and SET_ZSTENCIL_CLEAR_VALUE. */
typedef struct {
    u32   flags;     /* CLEAR_SURFACE mask                     */
    u32   color;     /* ARGB8888                               */
    float depth;     /* [0,1]                                  */
    u8    stencil;
    MtlTarget rt;
} MtlClear;

typedef enum { MTL_REC_DRAW, MTL_REC_CLEAR } MtlRecordKind;

typedef struct {
    MtlRecordKind kind;
    union { MtlDraw draw; MtlClear clear; } u;
} MtlRecord;

static MtlVertex* s_verts;
static u32        s_vert_count;
static MtlRecord  s_records[MTL_MAX_RECORDS];
static u32        s_rec_count;
static u32        s_dropped_records;
static u32        s_guest_draws;       /* draws through guest programs this frame */
static u32        s_last_guest_draws;  /* ... in the last presented frame        */

static id<MTLLibrary> s_shader_lib;    /* built-in fixed-function shaders */

/* ---- per-draw constant blocks -----------------------------------------------
 * VPConst is the 512 float4 transform constants plus the viewport epilogue's
 * posscale/posoffset and the point-size row (8240 bytes); PSConstants is the fragment program's
 * inline constants plus fp_alpha. Constants change between draws in a frame,
 * so each draw snapshots its own blocks -- the D3D12 backend keeps a per-draw
 * VP_CB_STRIDE slot for the same reason. Both blocks are past the 4 KB limit
 * of setVertexBytes:, and Metal wants setVertexBuffer:offset: 256-aligned,
 * so they are appended here at record time and uploaded once per frame in
 * one buffer, exactly like the vertices.
 * --------------------------------------------------------------------------*/

/* + vp_pointsize (rsx_vp_decompiler.h): every vertex function this backend
 * translates writes [[point_size]] from it. */
#define MTL_VP_CB_BYTES  ((RSX_MAX_VERTEX_CONSTANTS + 3) * 16)
#define MTL_CB_ALIGN     256u
#define MTL_CB_MAX       (256u << 20)
static u8* s_cb;
static u32 s_cb_used, s_cb_cap;

/* ---- guest shader caches ----------------------------------------------------
 * Vertex programs are keyed on their microcode bytes, fragment programs on
 * rsx_fp_structural_hash (the code, not the inline constants, which live in
 * PSConstants and change per draw) plus the export width and the alpha test
 * that gets patched into the source. A slot with a nil function is a program
 * that failed to translate: it is remembered so the draw does not retry the
 * whole pipeline on every frame.
 *
 * Draw records hold slot indices, so slots must not move while a frame is
 * being recorded. When a cache fills, translation stops for the rest of the
 * frame (those draws use the built-in shader) and every cache is emptied
 * after the frame presents, rather than evicting under a live record.
 * --------------------------------------------------------------------------*/

#define MTL_VP_CACHE     1024
#define MTL_FP_CACHE     2048
#define MTL_PSO_CACHE    2048
#define MTL_FP_MAX_BYTES 4096u     /* bound on a fragment program, as D3D12 */

typedef struct { u32 hash; id<MTLFunction> fn; } MtlVpEntry;
typedef struct { u64 key;  id<MTLFunction> fn; u32 nconst; } MtlFpEntry;
/* A pipeline state is bound inside a render pass, so the pass's colour format
 * and target count are part of what identifies it: the same shaders against a
 * float surface and against the drawable are two pipelines. The depth format
 * is not, because every pass binds MTL_DEPTH_FORMAT. */
typedef struct {
    int vs, fs; u32 blend; u32 cmask;
    u32 color_pf, nrt;
} MtlPsoKey;
typedef struct { MtlPsoKey key; id<MTLRenderPipelineState> pso; } MtlPsoEntry;

static MtlVpEntry  s_vp_cache[MTL_VP_CACHE];
static MtlFpEntry  s_fp_cache[MTL_FP_CACHE];
static MtlPsoEntry s_pso_cache[MTL_PSO_CACHE];
static u32 s_vp_count, s_fp_count, s_pso_count;
static int s_caches_full;
static int s_guest_shaders;            /* translator present and not disabled */
static rsx_fp_constant_block s_fp_consts;

/* The decompilers' HLSL and the MSL made from it. The VP decompiler builds
 * bodies up to 192 KB, and the legalized MSL runs longer than its HLSL. */
static char s_hlsl[512 * 1024];
static char s_msl[512 * 1024];
static char s_log[8192];

/* What a fragment program samples before guest textures are bound (task:
 * textures). A D3D12 null SRV reads zero; Metal validation rejects a nil
 * texture on use, so zero is a real 1x1 texture here. */
static id<MTLTexture>      s_null_tex;
static id<MTLSamplerState> s_default_sampler;
/* What a draw gets when the depth/stencil cache is full: no test, no writes. */
static id<MTLDepthStencilState> s_ds_default;

/* ---- guest textures ---------------------------------------------------------
 * Keyed on where the bytes are and what the register says they are, plus a
 * sparse checksum of the bytes themselves, because titles animate textures
 * in place (the D3D12 backend's tex_csum exists for the same reason). A
 * changed checksum gets a fresh MTLTexture rather than an in-place write: a
 * frame in flight may still be sampling the old one. The checksum covers the
 * whole mip chain, not just level 0, so a title animating a lower level is
 * noticed. Same slot-stability rule as the shader caches. Samplers are keyed
 * on the wrap, filter and LOD registers.
 * --------------------------------------------------------------------------*/

#define MTL_TEX_CACHE   1024
#define MTL_SAMP_CACHE  64

typedef struct {
    u32 ea, w, h, format, control1, control3, csum;
    id<MTLTexture> tex;
} MtlTexEntry;
typedef struct { u64 key; id<MTLSamplerState> samp; } MtlSampEntry;

static MtlTexEntry  s_tex_cache[MTL_TEX_CACHE];
static MtlSampEntry s_samp_cache[MTL_SAMP_CACHE];
static u32 s_tex_count, s_samp_count;
static u8* s_tex_staging;
static u32 s_tex_staging_cap;

/* Frames the CPU may run ahead of the GPU.
 *
 * Presenting used to end in -waitUntilCompleted unconditionally, which is the
 * one pattern where a translation layer or a driver cannot hide its encoding
 * work: the CPU stalls on every frame instead of preparing the next one.
 * Dolphin measured exactly this shape (their bounding-box path) as the single
 * largest CPU-side penalty in their Metal/MoltenVK comparison.
 *
 * Windowed presents now bound in-flight frames with a semaphore released from
 * the command buffer's completion handler, so the CPU keeps working while the
 * GPU drains. Headless still waits, because the readback has to observe a
 * finished frame -- there the stall is the point. */
#define MTL_MAX_INFLIGHT 3
static dispatch_semaphore_t s_inflight;

/* RSX clear colour, ARGB8888, as written by NV4097_SET_COLOR_CLEAR_VALUE. */
static u32 s_clear_argb = 0xFF000000u;
static u32 s_last_present_bgra;

/* ---- rsx_backend vtable -------------------------------------------------- */

/* The draw callbacks are not handed the state, so it is latched here. Every
 * state setter caches it; set_vertex_attribs in particular always fires before
 * a draw. The D3D12 backend does the same via s_d3d.current_rsx_state. */
static const rsx_state* s_state;

/* Which surfaces the live state is aimed at; see the guest surfaces section. */
static void target_for(const rsx_state* st, MtlTarget* t);

static void mtl_clear(void* ud, u32 flags, u32 color, float depth, u8 stencil)
{
    (void)ud;
    /* The debug hook reports the last colour the guest asked for, whether or
     * not the record stream had room for the clear itself. */
    if (flags & MTL_CLEAR_COLOR) s_clear_argb = color;
    if (!s_ready) return;
    if (!(flags & (MTL_CLEAR_COLOR | MTL_CLEAR_DEPTH | MTL_CLEAR_STENCIL))) return;
    if (s_rec_count >= MTL_MAX_RECORDS) { s_dropped_records++; return; }

    MtlRecord* r = &s_records[s_rec_count++];
    r->kind = MTL_REC_CLEAR;
    r->u.clear.flags   = flags;
    r->u.clear.color   = color;
    r->u.clear.depth   = depth;
    r->u.clear.stencil = stencil;
    /* A clear belongs to a surface as much as a draw does: a title clears its
     * shadow map, renders into it, then clears the display. */
    target_for(s_state, &r->u.clear.rt);
}

static int create_depth(void);

/* Is this raw RSX offset one of the buffers cellGcmSetDisplayBuffer
 * registered? The D3D12 backend takes the same private hook to tell a draw
 * aimed at the scanout from one aimed at an offscreen surface. */
extern int cellGcmOffsetIsDisplay(u32 offset);

static void mtl_set_render_target(void* ud, const rsx_state* state)
{
    (void)ud;
    if (state) s_state = state;
    if (!state) return;
    /* The surface clip is the size of whatever surface is bound, so only a
     * display buffer's clip says anything about the window: a title that
     * renders a 256x256 effect into an offscreen surface would otherwise
     * shrink the drawable to it, and never grow it back. */
    if (!cellGcmOffsetIsDisplay(state->surface_color_offset[
            state->color_target == CELL_GCM_SURFACE_TARGET_1 ? 1 : 0]))
        return;
    u32 w = state->surface_clip_w, h = state->surface_clip_h;
    if (!w || !h || (w == s_width && h == s_height)) return;
    s_width = w; s_height = h;
    if (s_layer) s_layer.drawableSize = CGSizeMake((CGFloat)w, (CGFloat)h);
    if (s_depth && create_depth() != 0)
        fprintf(stderr, "[RSX metal] depth/stencil resize to %ux%u failed; "
                        "the old buffer stays bound\n", w, h);
}

static void mtl_latch_state(void* ud, const rsx_state* state)
{ (void)ud; if (state) s_state = state; }

static void mtl_draw_arrays(void*, u32, u32, u32);
static void mtl_draw_indexed(void*, u32, u32, u32);

static rsx_backend s_backend_vtable = {
    .userdata           = NULL,
    .clear              = mtl_clear,
    .set_render_target  = mtl_set_render_target,
    .set_vertex_attribs = mtl_latch_state,
    .set_blend          = mtl_latch_state,
    .set_depth_stencil  = mtl_latch_state,
    .set_viewport       = mtl_latch_state,
    .set_color_mask     = mtl_latch_state,
    .set_alpha_test     = mtl_latch_state,
    /* Programs are resolved when the draw is recorded, from the live state:
     * SET_SHADER_PROGRAM, the transform program words and SHADER_CONTROL
     * all land there before BEGIN_END fires this. */
    .set_shader         = mtl_latch_state,
    .draw_arrays        = mtl_draw_arrays,
    .draw_indexed       = mtl_draw_indexed,
};

/* ---- helpers ------------------------------------------------------------- */

static MTLClearColor clear_color_from_argb(u32 argb)
{
    /* ARGB8888 -> normalised RGBA. sRGB conversion is deliberately skipped:
     * the D3D12 backend treats the guest value as raw UNORM too, so both
     * backends agree pixel-for-pixel. */
    const double a = (double)((argb >> 24) & 0xFF) / 255.0;
    const double r = (double)((argb >> 16) & 0xFF) / 255.0;
    const double g = (double)((argb >>  8) & 0xFF) / 255.0;
    const double b = (double)( argb        & 0xFF) / 255.0;
    return MTLClearColorMake(r, g, b, a);
}

static u32 fnv1a32(const u8* p, u32 n)
{
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

static u64 fnv1a64(const void* data, u32 n, u64 h)
{
    const u8* p = (const u8*)data;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

/* One depth/stencil texture for the display target, sized like the colour
 * attachment, shared by every pass the frame opens -- the D3D12 backend shares
 * one depth buffer the same way, because a PS3 title typically uses a single
 * zeta surface. Zeta offsets and per-target depth belong with render targets.
 *
 * D24S8 is not a format Apple GPUs have, so the depth is 32-bit float. Both
 * hold the guest's [0,1] window z, with more precision than the RSX's 24 bits
 * rather than less. The texture is never read back, so it is private.
 *
 * Assigned only on success: a failed resize keeps the old texture bound rather
 * than leaving passes and pipelines disagreeing about whether depth exists. */
#define MTL_DEPTH_FORMAT   MTLPixelFormatDepth32Float_Stencil8

static int create_depth(void)
{
    MTLTextureDescriptor* td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTL_DEPTH_FORMAT
                                                           width:s_width
                                                          height:s_height
                                                       mipmapped:NO];
    td.usage       = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> t = [s_dev newTextureWithDescriptor:td];
    if (!t) return -1;
    s_depth = t;
    return 0;
}

static int create_offscreen(void)
{
    MTLTextureDescriptor* td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:s_width
                                                          height:s_height
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    s_offscreen = [s_dev newTextureWithDescriptor:td];
    return s_offscreen ? 0 : -1;
}

/* ---- host surfaces --------------------------------------------------------
 * PS3RECOMP_HOST_SURFACES=<bootstrap name>, set by the launcher
 * (tools/host_window): attach to it, map its control page and wrap its
 * IOSurfaces as render targets. A present then ends in one of those surfaces
 * and a FRAME message to the launcher instead of in a drawable; the launcher
 * blits it into its window. The GPU writes the surface directly, so there is
 * no CPU copy and no readback. Protocol: rsx_host_surface.h.
 * --------------------------------------------------------------------------*/
#if !TARGET_OS_IPHONE
/* IOSurface.framework is loaded with Metal already. Resolving its one entry
 * point here keeps the link line -- the library's and every test's -- free of
 * a framework only this mode needs. */
static IOSurfaceRef host_lookup_surface(mach_port_t port)
{
    static IOSurfaceRef (*lookup)(mach_port_t);
    if (!lookup) {
        void* h = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface",
                         RTLD_LAZY | RTLD_LOCAL);
        if (h) lookup = (IOSurfaceRef (*)(mach_port_t))dlsym(h, "IOSurfaceLookupFromMachPort");
        if (!lookup) return NULL;
    }
    return lookup(port);
}

/* The window is gone: the pump reports it the way it reports a closed window. */
static void host_note_gone(const char* why)
{
    if (__atomic_exchange_n(&s_closed, 1, __ATOMIC_SEQ_CST)) return;
    fprintf(stderr, "[RSX metal] host window gone (%s)\n", why);
}

/* The launcher closes its window by setting `closed` and sending SIGTERM. A
 * launcher that died instead never sends it, and a process with no window and
 * nothing left to show it would linger unseen, so the same signal is raised
 * here once the launcher has been gone for a moment. */
static void host_watch_launcher(pid_t pid)
{
    if (s_host_watch || pid <= 0) return;
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    void (^gone)(void) = ^{
        host_note_gone("launcher exited");
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), q, ^{
            fprintf(stderr, "[RSX metal] no window left; terminating\n");
            kill(getpid(), SIGTERM);
        });
    };
    dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)pid,
                                                   DISPATCH_PROC_EXIT, q);
    if (!src) return;
    dispatch_source_set_event_handler(src, ^{
        dispatch_source_cancel(src);
        gone();
    });
    s_host_watch = src;
    dispatch_resume(src);
    if (kill(pid, 0) != 0 && errno == ESRCH) dispatch_async(q, gone);   /* already gone */
}

/* Ask the launcher for its surfaces at w x h (it keeps what it has when the
 * size already matches). Called at init, by the image an exec brought up
 * just the same, and by a vtable-path resize with nothing in flight. On
 * failure the previous attachment, if any, stays. */
static int host_attach(u32 w, u32 h)
{
    const char* name = getenv(RSX_HOST_SURFACE_ENV);
    if (!name || !*name || !s_dev) return -1;
    kern_return_t kr;
    if (s_host_port == MACH_PORT_NULL) {
        kr = bootstrap_look_up(bootstrap_port, name, &s_host_port);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "[RSX metal] host window '%s' not found: %s\n", name,
                    bootstrap_strerror(kr));
            s_host_port = MACH_PORT_NULL;
            return -1;
        }
    }
    mach_port_t reply = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply) != KERN_SUCCESS)
        return -1;
    rsx_host_attach_msg req;
    memset(&req, 0, sizeof req);
    req.header.msgh_bits        = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    req.header.msgh_size        = sizeof req;
    req.header.msgh_remote_port = s_host_port;
    req.header.msgh_local_port  = reply;
    req.header.msgh_id          = RSX_HOST_MSG_ATTACH;
    req.width = w; req.height = h; req.pid = getpid();
    struct { rsx_host_surfaces_msg m; mach_msg_trailer_t trailer; } in;
    memset(&in, 0, sizeof in);
    kr = mach_msg(&req.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof req, 0,
                  MACH_PORT_NULL, 5000, MACH_PORT_NULL);
    if (kr == KERN_SUCCESS)
        kr = mach_msg(&in.m.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof in, reply,
                      10000, MACH_PORT_NULL);
    mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "[RSX metal] host window '%s' did not answer: %s\n", name,
                mach_error_string(kr));
        return -1;
    }
    const rsx_host_surfaces_msg* m = &in.m;
    vm_address_t addr = 0;
    rsx_host_control* ctl = NULL;
    id<MTLTexture> tex[RSX_HOST_SLOTS] = { nil };
    int ok = m->header.msgh_id == RSX_HOST_MSG_SURFACES &&
             (m->header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
             m->body.msgh_descriptor_count == 1 + RSX_HOST_SLOTS &&
             m->width && m->height && m->width <= RSX_HOST_MAX_DIM && m->height <= RSX_HOST_MAX_DIM;
    if (ok)
        ok = vm_map(mach_task_self(), &addr, RSX_HOST_CONTROL_BYTES, 0, VM_FLAGS_ANYWHERE,
                    m->control.name, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
                    VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE) == KERN_SUCCESS;
    if (ok) {
        ctl = (rsx_host_control*)addr;
        ok = ctl->magic == RSX_HOST_MAGIC && ctl->version == RSX_HOST_VERSION;
    }
    MTLTextureDescriptor* td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:m->width
                                                          height:m->height
                                                       mipmapped:NO];
    td.usage       = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = [s_dev hasUnifiedMemory] ? MTLStorageModeShared : MTLStorageModeManaged;
    for (int i = 0; ok && i < RSX_HOST_SLOTS; i++) {
        IOSurfaceRef sf = host_lookup_surface(m->surface[i].name);
        if (sf) {
            tex[i] = [s_dev newTextureWithDescriptor:td iosurface:sf plane:0];
            CFRelease(sf);
        }
        ok = tex[i] != nil;
    }
    const u32 rw = m->width, rh = m->height, gen = m->generation;
    mach_msg_destroy(&in.m.header);         /* the mapping and the textures hold their own references */
    if (!ok) {
        if (addr) vm_deallocate(mach_task_self(), addr, RSX_HOST_CONTROL_BYTES);
        fprintf(stderr, "[RSX metal] host window '%s' sent an unusable reply\n", name);
        return -1;
    }
    if (s_host_ctl) vm_deallocate(mach_task_self(), (vm_address_t)s_host_ctl, RSX_HOST_CONTROL_BYTES);
    s_host_ctl = ctl;
    for (int i = 0; i < RSX_HOST_SLOTS; i++) s_host_tex[i] = tex[i];
    s_host_w = rw; s_host_h = rh; s_host_gen = gen;
    atomic_store(&ctl->producer_pid, (int32_t)getpid());
    host_watch_launcher(ctl->launcher_pid);
    fprintf(stderr, "[RSX metal] host window '%s': %d surfaces %ux%u (generation %u)\n",
            name, RSX_HOST_SLOTS, rw, rh, gen);
    return 0;
}

/* A surface for this present, or -1 to skip it (the windowed path skips a
 * frame the same way when the compositor has no drawable to give). */
static int host_acquire(void)
{
    rsx_host_control* c = s_host_ctl;
    if (!c) return -1;
    if (atomic_load(&c->closed)) host_note_gone("window closed");
    return rsx_host_begin_render(c);
}

/* From the command buffer's completion handler: publish the surface and
 * wake the launcher. The wake never blocks; a full queue means the launcher
 * has a wake pending already. */
static void host_frame_done(int slot, u32 gen, int ok)
{
    rsx_host_control* c = s_host_ctl;
    if (!c || slot < 0 || gen != s_host_gen) return;
    rsx_host_end_render(c, slot, ok, mach_absolute_time());
    if (!ok) return;
    rsx_host_frame_msg msg;
    memset(&msg, 0, sizeof msg);
    msg.header.msgh_bits        = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    msg.header.msgh_size        = sizeof msg;
    msg.header.msgh_remote_port = s_host_port;
    msg.header.msgh_id          = RSX_HOST_MSG_FRAME;
    const kern_return_t kr = mach_msg(&msg.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof msg,
                                      0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
    if (kr == MACH_SEND_INVALID_DEST) host_note_gone("launcher port dead");
}

/* Every in-flight frame finished: no completion handler can still touch the
 * attachment. */
static void host_drain(void)
{
    if (!s_inflight) return;
    for (int i = 0; i < MTL_MAX_INFLIGHT; i++)
        dispatch_semaphore_wait(s_inflight, DISPATCH_TIME_FOREVER);
    for (int i = 0; i < MTL_MAX_INFLIGHT; i++)
        dispatch_semaphore_signal(s_inflight);
}

/* The vtable path renders straight into the surface, so the surface has to be
 * the display's size: ask for new ones when the display buffer changes size. */
static int host_match_size(u32 w, u32 h)
{
    if (w == s_host_w && h == s_host_h) return 0;
    host_drain();
    return host_attach(w, h);
}

static void host_detach(void)
{
    if (s_host_watch) { dispatch_source_cancel(s_host_watch); s_host_watch = nil; }
    for (int i = 0; i < RSX_HOST_SLOTS; i++) s_host_tex[i] = nil;
    if (s_host_ctl) {
        vm_deallocate(mach_task_self(), (vm_address_t)s_host_ctl, RSX_HOST_CONTROL_BYTES);
        s_host_ctl = NULL;
    }
    if (s_host_port != MACH_PORT_NULL) {
        mach_port_deallocate(mach_task_self(), s_host_port);
        s_host_port = MACH_PORT_NULL;
    }
    s_host_w = s_host_h = s_host_gen = 0;
    s_host = 0;
}

/* One guest frame (the engine's present, once per flip), for the frame rate
 * the launcher puts in its title. Nothing without a launcher. */
void rsx_metal_backend_note_guest_frame(void)
{
    rsx_host_control* ctl = s_host_ctl;
    if (ctl) atomic_fetch_add(&ctl->guest_frames, 1);
}
#else
static int  host_attach(u32 w, u32 h) { (void)w; (void)h; return -1; }
static int  host_acquire(void) { return -1; }
static void host_frame_done(int slot, u32 gen, int ok) { (void)slot; (void)gen; (void)ok; }
static int  host_match_size(u32 w, u32 h) { (void)w; (void)h; return -1; }
static void host_detach(void) {}
void rsx_metal_backend_note_guest_frame(void) {}
#endif

/* RSX_HDR=1: the picture in HDR, on a display with EDR headroom (an XDR
 * panel; an external display with HDR on). The layer becomes RGBA16Float in
 * extended linear sRGB, where 1.0 is the system's SDR white and the screen's
 * maximumExtendedDynamicRangeColorComponentValue -- which follows the
 * brightness -- the most it shows; the present decodes the frame to linear
 * light and scales it to the paper white (eng_present_hdr_fs). The settings
 * are the D3D12 engine's. EDR has no absolute scale, so a value in nits is
 * taken with 100 nits as 1.0, which it is in the display's reference modes:
 *   RSX_HDR_WHITE=<nits>  paper white; unset = the system's SDR white.
 *   RSX_HDR_PEAK=<nits>   the brightest highlight; unset = the screen's
 *                         headroom now, which also caps a value set.
 *   RSX_HDR_GAMMA=srgb    decode with the sRGB curve, not a 2.2 power.
 *   RSX_HDR_HIGHLIGHTS=0  no highlight plane.
 *   RSX_HDR_HUE=<0..1>    how much of its own hue a highlight keeps (0.5).
 *   RSX_HDR_DEBUG=1       the plane shown in bands (eng_present_hdr_fs).
 * Read with the display options, so again on g_rsx_display_reload. Only the
 * draw engine's present, in a window of this process's own, does HDR. */
static volatile int   s_hdr_want;
static volatile float s_hdr_white_set, s_hdr_peak_set;   /* EDR units; 0 = auto */
static volatile int   s_hdr_srgb, s_hdr_highlights = 1, s_hdr_debug;
static volatile float s_hdr_hue = 0.5f;
static volatile float s_edr_now = 1.0f;   /* the window's screen's headroom now (main thread) */
static volatile int   s_hdr_layer_want;   /* the layer should be in EDR (main thread) */
static int            s_hdr_layer;        /* and is (the render thread's, next to drawableSize) */
static volatile int   s_hdr_check = 1;    /* main thread: look at the screen at the next pump */

static float hdr_nits(const char* name)
{
    const char* e = getenv(name);
    const double v = e && *e ? strtod(e, NULL) : 0.0;
    return v >= 10.0 && v <= 10000.0 ? (float)(v / 100.0) : 0.0f;
}

/* MetalFX's temporal upscaler is on ("two sizes" below): the scene drawn
 * smaller; the frame's own scale, RSX_SCALE. */
static int   s_eng_split;
static float s_eng_out_scale = 1.0f;

static void read_hdr_options(void)
{
    const char* e = getenv("RSX_HDR");
    s_hdr_want = e && (atoi(e) > 0 || !strcasecmp(e, "on") || !strcasecmp(e, "true"));
    if (s_hdr_want && s_eng_split) {   /* its highlight plane is the composite's size, which is the scene's here */
        static int said;
        if (!said++) fprintf(stderr, "[RSX metal] HDR stays off while MetalFX's temporal upscaling is on (RSX_UPSCALE=metalfx)\n");
        s_hdr_want = 0;
    }
    s_hdr_white_set = hdr_nits("RSX_HDR_WHITE");
    s_hdr_peak_set  = hdr_nits("RSX_HDR_PEAK");
    e = getenv("RSX_HDR_GAMMA");
    s_hdr_srgb = e && !strcasecmp(e, "srgb");
    e = getenv("RSX_HDR_HIGHLIGHTS");
    s_hdr_highlights = !(e && *e == '0');
    e = getenv("RSX_HDR_DEBUG");
    s_hdr_debug = e && *e && *e != '0';
    e = getenv("RSX_HDR_HUE");
    { const float h = e && *e ? (float)atof(e) : 0.5f;
      s_hdr_hue = h < 0.0f ? 0.0f : h > 1.0f ? 1.0f : h; }
    s_hdr_check = 1;
}

/* Render thread, before a drawable is taken: the layer into EDR -- RGBA16Float
 * in extended linear sRGB -- or back, as hdr_layer_update wants. */
static void hdr_layer_apply(void)
{
    const int on = s_hdr_layer_want;
    if (on == s_hdr_layer || !s_layer) return;
    s_hdr_layer = on;
    CGColorSpaceRef cs = on ? CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearSRGB) : NULL;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    s_layer.wantsExtendedDynamicRangeContent = on ? YES : NO;
    s_layer.pixelFormat = on ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
    s_layer.colorspace  = cs;
    [CATransaction commit];
    if (cs) CGColorSpaceRelease(cs);
}

#if !TARGET_OS_IPHONE
/* A borderless window is not key by default, and key events only reach the
 * key window -- the keyboard pad would go dead in RSX_DISPLAY=borderless. */
@interface PS3RecompWindow : NSWindow
@end
@implementation PS3RecompWindow
- (BOOL)canBecomeKeyWindow  { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

/* ---- display options --------------------------------------------------------
 *
 * The same settings as rsx_d3d12_engine.c, from dod3.ini or the environment:
 *   RSX_DISPLAY=windowed    a window of RSX_WINDOW=<w>x<h> points (default
 *                           1280x720), resizable, the green button for full
 *                           screen
 *               borderless  a window covering the display, menu bar and Dock
 *                           hidden until the pointer reaches them
 *               fullscreen  macOS full screen (its own Space at the display's
 *                           resolution) -- the Mac's counterpart of exclusive
 *   (RSX_FULLSCREEN=1 is the old spelling of borderless; with neither set,
 *   PS3RECOMP_FULLSCREEN=1 is fullscreen, and PS3RECOMP_METAL_WINDOW names
 *   the window's size when RSX_WINDOW does not)
 *   RSX_VSYNC=0|1           wait for the display's refresh (default 1)
 * The drawable follows the window in pixels, Retina included, and the present
 * blit resamples the game's surface -- at whatever RSX_SCALE made it -- to it:
 * nearest when the two match, bilinear when they do not. */
typedef enum { DISP_WINDOWED = 0, DISP_BORDERLESS, DISP_FULLSCREEN } MtlDisplayMode;
static MtlDisplayMode s_display_mode = DISP_WINDOWED;
static int            s_vsync = 1;
/* g_rsx_display_reload (rsx_draw_engine.c): the Graphics Settings page
 * changed RSX_SCALE / RSX_DISPLAY / RSX_WINDOW / RSX_VSYNC. The internal
 * resolution is remade after the frame in flight is submitted (eng_present);
 * the window, which only the main thread may touch, at the next pump. */
extern volatile int g_rsx_display_reload;
static volatile int s_disp_window_pending;
static volatile u32   s_view_px_w, s_view_px_h;   /* the content view in pixels; 0 = not known */

/* Main thread: the window's content size in pixels, for the next present. */
static void note_view_size(void)
{
    if (!s_window || !s_layer) return;
    NSView* v = [s_window contentView];
    const NSSize px = [v convertSizeToBacking:[v bounds].size];
    s_layer.contentsScale = [s_window backingScaleFactor];
    if (px.width >= 1 && px.height >= 1) {
        s_view_px_w = (u32)px.width;
        s_view_px_h = (u32)px.height;
    }
}

static void read_display_options(u32* ww, u32* wh)
{
    read_hdr_options();
    const char* dm = getenv("RSX_DISPLAY");
    const char* fs = getenv("RSX_FULLSCREEN");
    s_display_mode = DISP_WINDOWED;
    if (dm && *dm) {
        if (!strcasecmp(dm, "borderless")) s_display_mode = DISP_BORDERLESS;
        else if (!strcasecmp(dm, "fullscreen") || !strcasecmp(dm, "exclusive")) s_display_mode = DISP_FULLSCREEN;
        else if (strcasecmp(dm, "windowed")) fprintf(stderr, "[RSX metal] RSX_DISPLAY=%s ignored (windowed, borderless, fullscreen)\n", dm);
    } else if (fs && *fs && *fs != '0') s_display_mode = DISP_BORDERLESS;
    else {
        const char* pf = getenv("PS3RECOMP_FULLSCREEN");
        if (pf && *pf && *pf != '0') s_display_mode = DISP_FULLSCREEN;
    }
    const char* v = getenv("RSX_VSYNC");
    s_vsync = (v && *v) ? (atoi(v) ? 1 : 0) : 1;
    *ww = s_width; *wh = s_height;
    const char* w = getenv("RSX_WINDOW");
    if (!w || !*w) w = getenv("PS3RECOMP_METAL_WINDOW");   /* the same size under its other name */
    unsigned a = 0, b = 0;
    if (w && *w) {
        if (sscanf(w, "%ux%u", &a, &b) == 2 && a >= 160 && b >= 90 && a <= 16384 && b <= 16384) { *ww = a; *wh = b; }
        else fprintf(stderr, "[RSX metal] RSX_WINDOW=%s ignored (WIDTHxHEIGHT)\n", w);
    }
}

/* Main thread: take the cursor or give it back. Held, the cursor is hidden
 * and no longer follows the mouse, so it cannot leave the window or reach
 * the Dock or a hot corner, while the mouse's events still carry its motion;
 * it is first put at the middle of the picture, the place it comes back at. */
static void host_mouse_apply(void)
{
    const int hold = s_mouse_want && s_window != nil && s_key_focus && ![s_window isMiniaturized];
    if (hold && !s_mouse_held) {
        NSRect r = [s_window convertRectToScreen:[[s_window contentView] frame]];
        NSScreen* primary = [[NSScreen screens] firstObject];   /* Quartz counts down from its top */
        if (primary)
            CGWarpMouseCursorPosition(CGPointMake(NSMidX(r), NSMaxY([primary frame]) - NSMidY(r)));
        CGAssociateMouseAndMouseCursorPosition(false);
        [NSCursor hide];
        /* What the mouse did while it was someone else's is not ours. */
        s_mouse_fx = s_mouse_fy = s_mouse_fwheel = 0;
        __atomic_store_n(&s_mouse_dx, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&s_mouse_dy, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&s_mouse_wheel, 0, __ATOMIC_RELAXED);
        s_mouse_buttons = 0;
        s_mouse_held = 1;
    } else if (!hold && s_mouse_held) {
        s_mouse_held = 0;
        s_mouse_buttons = 0;
        CGAssociateMouseAndMouseCursorPosition(true);
        [NSCursor unhide];
    }
}

/* Main thread: a scroll event into s_mouse_wheel, in notches -- as the
 * device turned, whatever "natural scrolling" makes of it. A wheel sends an
 * event a notch; a trackpad sends points, and the glide after the fingers
 * lift is not the player's. */
static void host_mouse_wheel(NSEvent* ev)
{
    double dy = ev.scrollingDeltaY;
    if (ev.directionInvertedFromDevice) dy = -dy;
    int notches = 0;
    if (!ev.hasPreciseScrollingDeltas) {
        notches = dy > 0 ? 1 : dy < 0 ? -1 : 0;
    } else if (ev.momentumPhase == NSEventPhaseNone) {
        s_mouse_fwheel += dy;
        notches = (int)(s_mouse_fwheel / 40.0);
        s_mouse_fwheel -= notches * 40.0;
    }
    if (notches) __atomic_add_fetch(&s_mouse_wheel, notches, __ATOMIC_RELAXED);
}

/* Main thread: one of the mouse's events while the cursor is free -- where it
 * is over the window's picture, its buttons and the wheel, for a port's own
 * panel; AppKit has the event as well. */
static void host_cursor_event(NSEvent* ev)
{
    if (!s_window || ev.window != s_window) return;
    NSView* v = [s_window contentView];
    const NSPoint p = [v convertPoint:ev.locationInWindow fromView:nil];
    const NSRect b = [v bounds];
    if (b.size.width > 0 && b.size.height > 0) {
        const double x = p.x / b.size.width, y = [v isFlipped] ? p.y / b.size.height : 1.0 - p.y / b.size.height;
        const int in = x >= 0.0 && x <= 1.0 && y >= 0.0 && y <= 1.0;
        s_cursor_x = in ? (float)x : -1.0f;
        s_cursor_y = in ? (float)y : -1.0f;
    }
    switch (ev.type) {
    case NSEventTypeScrollWheel:
        host_mouse_wheel(ev);
        break;
    case NSEventTypeLeftMouseDown:
    case NSEventTypeRightMouseDown:
    case NSEventTypeOtherMouseDown:
        if (ev.buttonNumber >= 0 && ev.buttonNumber < 32) s_cursor_buttons |= 1u << ev.buttonNumber;
        break;
    case NSEventTypeLeftMouseUp:
    case NSEventTypeRightMouseUp:
    case NSEventTypeOtherMouseUp:
        if (ev.buttonNumber >= 0 && ev.buttonNumber < 32) s_cursor_buttons &= ~(1u << ev.buttonNumber);
        break;
    default:
        break;
    }
}

/* Main thread: one of the mouse's events while the cursor is held. */
static void host_mouse_event(NSEvent* ev)
{
    switch (ev.type) {
    case NSEventTypeMouseMoved:
    case NSEventTypeLeftMouseDragged:
    case NSEventTypeRightMouseDragged:
    case NSEventTypeOtherMouseDragged: {
        /* Points, a fraction at a time on some devices: whole counts go out,
         * the rest waits for the next event. */
        s_mouse_fx += ev.deltaX;
        s_mouse_fy += ev.deltaY;
        const int ix = (int)s_mouse_fx, iy = (int)s_mouse_fy;
        s_mouse_fx -= ix;
        s_mouse_fy -= iy;
        if (ix) __atomic_add_fetch(&s_mouse_dx, ix, __ATOMIC_RELAXED);
        if (iy) __atomic_add_fetch(&s_mouse_dy, iy, __ATOMIC_RELAXED);
        break;
    }
    case NSEventTypeScrollWheel:
        host_mouse_wheel(ev);
        break;
    case NSEventTypeLeftMouseDown:
    case NSEventTypeRightMouseDown:
    case NSEventTypeOtherMouseDown:
        if (ev.buttonNumber >= 0 && ev.buttonNumber < 32) s_mouse_buttons |= 1u << ev.buttonNumber;
        break;
    case NSEventTypeLeftMouseUp:
    case NSEventTypeRightMouseUp:
    case NSEventTypeOtherMouseUp:
        if (ev.buttonNumber >= 0 && ev.buttonNumber < 32) s_mouse_buttons &= ~(1u << ev.buttonNumber);
        break;
    default:
        break;
    }
}

static int create_window_impl(const char* title)
{
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

    u32 ww, wh;
    read_display_options(&ww, &wh);
    NSScreen* screen = [NSScreen mainScreen];
    const int borderless = s_display_mode == DISP_BORDERLESS && screen;
    NSRect frame = borderless ? [screen frame] : NSMakeRect(0, 0, (CGFloat)ww, (CGFloat)wh);
    const NSWindowStyleMask style = borderless ? NSWindowStyleMaskBorderless
        : (NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
           NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable);
    s_window = [[PS3RecompWindow alloc]
        initWithContentRect:frame
                  styleMask:style
                    backing:NSBackingStoreBuffered
                      defer:NO];
    if (!s_window) return -1;

    [s_window setTitle:[NSString stringWithUTF8String:(title ? title : "ps3recomp")]];
    [s_window setCollectionBehavior:[s_window collectionBehavior] | NSWindowCollectionBehaviorFullScreenPrimary];
    if (borderless) {
        [s_window setFrame:[screen frame] display:NO];
        [NSApp setPresentationOptions:NSApplicationPresentationAutoHideDock |
                                      NSApplicationPresentationAutoHideMenuBar];
    } else {
        [s_window center];
    }

    /* A window handed over by the executable that spawned this one (see
     * rsx_metal_backend_export_window_state): open where it was. A borderless
     * window keeps the screen it covers; full screen is entered below. */
    double hx, hy, hw, hh;
    int was_fullscreen = 0;
    const char* handed = getenv("PS3RECOMP_WINDOW_STATE");
    if (handed && sscanf(handed, "%lf,%lf,%lf,%lf,%d", &hx, &hy, &hw, &hh, &was_fullscreen) == 5 &&
        hw >= 64 && hh >= 64 && !borderless)
        [s_window setFrame:NSMakeRect(hx, hy, hw, hh) display:NO];
    unsetenv("PS3RECOMP_WINDOW_STATE");

    s_layer = [CAMetalLayer layer];
    s_layer.device          = s_dev;
    s_layer.pixelFormat     = MTLPixelFormatBGRA8Unorm;
    s_layer.framebufferOnly = YES;
    s_layer.drawableSize    = CGSizeMake((CGFloat)s_width, (CGFloat)s_height);
    s_layer.displaySyncEnabled = s_vsync ? YES : NO;

    NSView* view = [s_window contentView];
    [view setWantsLayer:YES];
    [view setLayer:s_layer];

    /* A menu bar, so the usual keys work: Quit (Cmd-Q) closes the window,
     * which ends the process the way the close button does (the host's
     * window pump), Hide, and Enter Full Screen (Ctrl-Cmd-F). The app's name
     * is the bundle's when there is one. */
    if (!NSApp.mainMenu) {
        NSString* name = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleName"];
        if (!name) name = NSProcessInfo.processInfo.processName;
        NSMenu* bar = [[NSMenu alloc] init];
        NSMenuItem* app_item = [[NSMenuItem alloc] init];
        NSMenu* app_menu = [[NSMenu alloc] initWithTitle:name];
        [app_menu addItemWithTitle:[@"Hide " stringByAppendingString:name] action:@selector(hide:) keyEquivalent:@"h"];
        [app_menu addItem:[NSMenuItem separatorItem]];
        NSMenuItem* quit = [app_menu addItemWithTitle:[@"Quit " stringByAppendingString:name]
                                               action:@selector(close) keyEquivalent:@"q"];
        quit.target = s_window;
        app_item.submenu = app_menu;
        [bar addItem:app_item];
        NSMenuItem* view_item = [[NSMenuItem alloc] init];
        NSMenu* view_menu = [[NSMenu alloc] initWithTitle:@"View"];
        NSMenuItem* fs = [view_menu addItemWithTitle:@"Enter Full Screen" action:@selector(toggleFullScreen:)
                                       keyEquivalent:@"f"];
        fs.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagControl;
        fs.target = s_window;
        view_item.submenu = view_menu;
        [bar addItem:view_item];
        NSApp.mainMenu = bar;
    }

    [s_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    note_view_size();
    {   NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
        void (^resized)(NSNotification*) = ^(NSNotification* n) { (void)n; note_view_size(); };
        for (NSNotificationName name in @[ NSWindowDidResizeNotification,
                                           NSWindowDidChangeBackingPropertiesNotification,
                                           NSWindowDidEnterFullScreenNotification,
                                           NSWindowDidExitFullScreenNotification ])
            [nc addObserverForName:name object:s_window queue:nil usingBlock:resized];
    }
    /* Full screen when the setting says so, or when the window handed over
     * was (one toggle either way: a second would leave it again). */
    if (s_display_mode == DISP_FULLSCREEN || (was_fullscreen && !borderless))
        [s_window toggleFullScreen:nil];

    /* Keyboard for cellPad's fallback (libs/input/cellPad.c). A local monitor
     * sees every key event this app receives before dispatch, so no view has
     * to be first responder. Plain key events are swallowed -- an unhandled
     * keyDown would otherwise beep -- while Cmd-chords pass through so Cmd-Q
     * still quits. Focus comes from notifications on this thread, and losing
     * it releases every key: AppKit never delivers the keyUp for a key that
     * was held across a focus change. */
    /* Shift, Control and Option send no key event, only a change of flags:
     * each side's own bit (IOLLEvent.h's NX_DEVICE*KEYMASK) is that key's
     * state, under its virtual keycode. And the mouse, for a port played with
     * it: while the cursor is held (host_mouse_apply) its events are taken
     * here and go no further, so a click cannot land on the title bar the
     * hidden cursor may be over; otherwise they are AppKit's as before. */
    [s_window setAcceptsMouseMovedEvents:YES];
    const NSEventMask mouse_mask =
        NSEventMaskMouseMoved | NSEventMaskLeftMouseDragged | NSEventMaskRightMouseDragged |
        NSEventMaskOtherMouseDragged | NSEventMaskScrollWheel | NSEventMaskLeftMouseDown |
        NSEventMaskLeftMouseUp | NSEventMaskRightMouseDown | NSEventMaskRightMouseUp |
        NSEventMaskOtherMouseDown | NSEventMaskOtherMouseUp;
    s_key_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:
                                 (NSEventMaskKeyDown | NSEventMaskKeyUp | NSEventMaskFlagsChanged | mouse_mask)
                                             handler:^NSEvent*(NSEvent* ev) {
        if (ev.type == NSEventTypeFlagsChanged) {
            const NSUInteger f = ev.modifierFlags;
            s_keys[0x38] = (f & 0x0002u) != 0;   /* left Shift    */
            s_keys[0x3C] = (f & 0x0004u) != 0;   /* right Shift   */
            s_keys[0x3B] = (f & 0x0001u) != 0;   /* left Control  */
            s_keys[0x3E] = (f & 0x2000u) != 0;   /* right Control */
            s_keys[0x3A] = (f & 0x0020u) != 0;   /* left Option   */
            s_keys[0x3D] = (f & 0x0040u) != 0;   /* right Option  */
            return ev;
        }
        if (ev.type != NSEventTypeKeyDown && ev.type != NSEventTypeKeyUp) {
            if (!s_mouse_held) { host_cursor_event(ev); return ev; }
            host_mouse_event(ev);
            return nil;
        }
        unsigned kc  = (unsigned)ev.keyCode & 0xFFu;
        int      cmd = (ev.modifierFlags & NSEventModifierFlagCommand) != 0;
        if (ev.type == NSEventTypeKeyDown) { if (!cmd) s_keys[kc] = 1; }
        else                                 s_keys[kc] = 0;
        return cmd ? ev : nil;
    }];
    void (^focus)(NSNotification*) = ^(NSNotification* n) {
        (void)n;
        int f = [NSApp isActive] && [s_window isKeyWindow];
        if (!f) { memset((void*)s_keys, 0, sizeof s_keys); s_cursor_buttons = 0; }
        s_key_focus = f;
        host_mouse_apply();
    };
    NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
    for (NSNotificationName name in @[ NSWindowDidBecomeKeyNotification,
                                       NSWindowDidResignKeyNotification,
                                       NSApplicationDidBecomeActiveNotification,
                                       NSApplicationDidResignActiveNotification ])
        [nc addObserverForName:name object:nil queue:nil usingBlock:focus];
    s_key_focus = 1;
    host_mouse_apply();   /* asked for before there was a window */
    return 0;
}

/* A title that replaces its executable (sys_game_process_exitspawn: Resistance
 * goes from the EBOOT's menus to game.self) loses its window with the old
 * process image. Call this just before the exec: the frame and fullscreen
 * state go into PS3RECOMP_WINDOW_STATE, and the new process's window opens
 * in the same place instead of centred at the default size. */
void rsx_metal_backend_export_window_state(void)
{
    /* Host-surface mode has nothing to hand over: the window is the
     * launcher's, and the next image attaches to it again. */
    if (s_headless || s_host || !s_window) return;
    __block NSRect frame = NSZeroRect;
    __block int fullscreen = 0;
    void (^read_state)(void) = ^{
        frame = [s_window frame];
        fullscreen = ([s_window styleMask] & NSWindowStyleMaskFullScreen) != 0;
    };
    if ([NSThread isMainThread]) read_state();
    else dispatch_sync(dispatch_get_main_queue(), read_state);
    char buf[128];
    snprintf(buf, sizeof buf, "%.0f,%.0f,%.0f,%.0f,%d", frame.origin.x, frame.origin.y,
             frame.size.width, frame.size.height, fullscreen);
    setenv("PS3RECOMP_WINDOW_STATE", buf, 1);
}

static int create_window(const char* title)
{
    if ([NSThread isMainThread])
        return create_window_impl(title);
    __block int result = 0;
    NSString* t = title ? [NSString stringWithUTF8String:title] : nil;
    dispatch_sync(dispatch_get_main_queue(), ^{
        result = create_window_impl(t ? [t UTF8String] : NULL);
    });
    return result;
}
#endif

static int create_placeholders(void)
{
    MTLTextureDescriptor* td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:1 height:1 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    s_null_tex = [s_dev newTextureWithDescriptor:td];
    if (!s_null_tex) return -1;
    u32 zero = 0;
    [s_null_tex replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0
                    withBytes:&zero bytesPerRow:4];

    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    s_default_sampler = [s_dev newSamplerStateWithDescriptor:sd];
    if (!s_default_sampler) return -1;

    MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionAlways;
    dd.depthWriteEnabled    = NO;
    s_ds_default = [s_dev newDepthStencilStateWithDescriptor:dd];
    return s_ds_default ? 0 : -1;
}

/* ---- guest vertex fetch --------------------------------------------------
 * rsx_vertex_fetch.c holds the one definition of how a vertex comes out of
 * guest memory (this file used to carry a drifted copy). Every attribute is
 * fetched, used or not: a disabled array yields the constant attribute
 * register, which is what the hardware feeds a program that reads it.
 * --------------------------------------------------------------------------*/

static void fetch_vertex(const rsx_state* st, u32 vi, MtlVertex* out)
{
    for (int i = 0; i < MTL_ATTRIBS; i++)
        rsx_fetch_attrib(st, i, vi, out->a[i]);
}

/* ---- primitive conversion -------------------------------------------------
 * Metal, like D3D12, has no quads, quad strips, triangle fans or polygons, so
 * those are expanded to triangle lists on the CPU while the vertices are being
 * fetched. Everything else maps directly.
 * --------------------------------------------------------------------------*/

/* Which primitives need CPU expansion, and what they end up drawn as, both
 * come from rsx_primitives.h now -- this file used to answer the first
 * question with its own list, which disagreed with the one in that header
 * about LINE_LOOP and POLYGON. Only the Metal enum mapping stays here. */
static MTLPrimitiveType topo_to_metal(rsx_topology t)
{
    switch (t) {
    case RSX_TOPOLOGY_POINTS:         return MTLPrimitiveTypePoint;
    case RSX_TOPOLOGY_LINES:          return MTLPrimitiveTypeLine;
    case RSX_TOPOLOGY_LINE_STRIP:     return MTLPrimitiveTypeLineStrip;
    case RSX_TOPOLOGY_TRIANGLE_STRIP: return MTLPrimitiveTypeTriangleStrip;
    default:                          return MTLPrimitiveTypeTriangle;
    }
}

/* Emit `count` vertices starting at `first`, expanding fans/quads/polygons.
 * `resolve` maps a sequence position to a guest vertex index, so the same code
 * serves both array and indexed draws. Returns vertices written. */
typedef u32 (*IndexResolver)(const rsx_state*, u32 /*seq*/, void* /*ctx*/);

static u32 emit_vertices(const rsx_state* st, u32 prim, u32 count,
                         IndexResolver resolve, void* ctx)
{
    u32 wrote = 0;
    #define PUSH(seq) do {                                                     \
        if (s_vert_count >= MTL_MAX_VERTS) return wrote;                       \
        fetch_vertex(st, resolve(st, (seq), ctx), &s_verts[s_vert_count++]);   \
        wrote++;                                                               \
    } while (0)

    if (prim == RSX_PRIMITIVE_QUADS) {
        for (u32 q = 0; q + 3 < count; q += 4) {
            PUSH(q); PUSH(q+1); PUSH(q+2);
            PUSH(q); PUSH(q+2); PUSH(q+3);
        }
    } else if (prim == RSX_PRIMITIVE_QUAD_STRIP) {
        for (u32 q = 0; q + 3 < count; q += 2) {
            PUSH(q); PUSH(q+1); PUSH(q+2);
            PUSH(q+1); PUSH(q+3); PUSH(q+2);
        }
    } else if (prim == RSX_PRIMITIVE_TRIANGLE_FAN || prim == RSX_PRIMITIVE_POLYGON) {
        for (u32 t = 1; t + 1 < count; t++) { PUSH(0); PUSH(t); PUSH(t+1); }
    } else {
        for (u32 v = 0; v < count; v++) PUSH(v);
    }
    #undef PUSH
    return wrote;
}

static u32 resolve_linear(const rsx_state* st, u32 seq, void* ctx)
{
    (void)st; return *(u32*)ctx + seq;
}

static u32 resolve_indexed(const rsx_state* st, u32 seq, void* ctx)
{
    u32 base = *(u32*)ctx;
    /* index_array_offset bits [7:4] select the type: 0 = u32, 1 = u16. */
    int u16type = ((st->index_array_offset >> 4) & 0xFu) == 1;
    u32 off = st->index_array_offset & ~0xFFu;
    u32 ea  = cellGcmResolveOffset(off) + (base + seq) * (u16type ? 2u : 4u);
    if (!vm_base) return 0;
    const u8* p = vm_base + ea;
    return u16type ? (u32)((p[0] << 8) | p[1])
                   : (u32)((p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]);
}

/* ---- guest shader translation -------------------------------------------- */

/* PS3RECOMP_METAL_SHADER_DUMP=<dir>: write every translated program's HLSL and
 * MSL there, named by the cache key. The first thing to look at when a title
 * draws wrong. */
static void dump_shader(const char* name, const char* text)
{
    static const char* dir = (const char*)1;
    if (dir == (const char*)1) dir = getenv("PS3RECOMP_METAL_SHADER_DUMP");
    if (!dir || !*dir) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE* f = fopen(path, "w");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static MTLCompileOptions* guest_compile_options(void)
{
    MTLCompileOptions* o = [MTLCompileOptions new];
    /* Position invariance across pipelines. A title's depth pre-pass and its
     * base pass run DIFFERENT vertex programs over the same geometry and test
     * the base pass with LEQUAL against the pre-pass depth; the RSX computes
     * both bit-identically, instruction by instruction. Without this the
     * compiler may contract or reorder the two translations differently,
     * the base pass lands a rounding step below or above the pre-pass, and
     * the test fails over the whole mesh: Drakengard 3's GPU-skinned
     * characters were submitted every frame and never seen. It honours the
     * [[invariant]] the translator puts on a vertex program's position
     * (rsx_shader_msl.cpp), which depth-EQUAL multipass needs as well. */
    if (@available(macOS 11.0, *)) o.preserveInvariance = YES;
    /* IEEE comparisons. The decompilers flush a NaN result to zero with
     * `x == x`, and the alpha test compares with isunordered; Metal's default
     * fast math is free to fold both away. macOS 15's safe mode keeps them
     * and leaves the library functions (powr, exp2, log2, rsqrt, sqrt, sin,
     * cos) at their fast, hardware precision, as the D3D12 and Vulkan
     * engines have them. The older switch, fastMathEnabled = NO, makes those
     * precise as well: powr alone some eight times the cost, and every
     * texel the translator decodes from sRGB takes one per channel. That
     * was most of the fragment cost of the sRGB-textured draws: the story
     * book's 3D pass 2.3 ms a frame against 0.8, the dragon fight's
     * effects 24 ms against 7. The difference is a few units in the last
     * place: in the replays a few hundred bytes of a frame a level or so
     * off, and foliage edges, where a wind's sin moves a leaf by part of a
     * pixel (sin and cos lose about 8e-8 times the argument: 2.5e-5 up to
     * 100 pi, inside Direct3D's own bound for its sin).
     *
     * The SDK test is __MAC_OS_X_VERSION_MAX_ALLOWED, the SDK's own
     * version: AvailabilityMacros.h holds MAC_OS_X_VERSION_MAX_ALLOWED at
     * 14.0 below a 14.0 deployment target, so a test of that one compiled
     * this out of every build. */
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
    if (@available(macOS 15.0, *)) {
        o.mathMode = MTLMathModeSafe;
        o.mathFloatingPointFunctions = MTLMathFloatingPointFunctionsFast;
        return o;
    }
#endif
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    o.fastMathEnabled = NO;
#pragma clang diagnostic pop
    return o;
}

/* MSL source -> its `main0` function, or nil with the compiler's diagnostic
 * on stderr. */
static id<MTLFunction> compile_guest_function(const char* msl, const char* what)
{
    NSError* err = nil;
    id<MTLLibrary> lib = [s_dev newLibraryWithSource:[NSString stringWithUTF8String:msl]
                                             options:guest_compile_options()
                                               error:&err];
    if (!lib) {
        fprintf(stderr, "[RSX metal] %s: MSL compile failed: %s\n", what,
                [[err localizedDescription] UTF8String]);
        return nil;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:@"main0"];
    if (!fn) fprintf(stderr, "[RSX metal] %s: no main0 in the compiled MSL\n", what);
    return fn;
}

/* The vertex program the draw would run: a slot in s_vp_cache, or -1 when
 * there is none, it could not be translated, or the cache is full. Follows
 * the D3D12 backend's vp_get_vs: the program starts at the instruction
 * SET_TRANSFORM_PROGRAM_START selects (the store holds every resident
 * program), falling back to 0 when that lies past what was uploaded. */
static int vp_slot_for(const rsx_state* st, u32 vtex_mask)
{
    if (st->vp_ucode_bytes < 16) return -1;
    u32 vstart = st->transform_program_start * 16u;
    if (vstart >= st->vp_ucode_bytes) vstart = 0;
    const u8* uc = st->vp_ucode + vstart;
    const u32 avail = st->vp_ucode_bytes - vstart;
    /* Hash the program's own bytes, to its end bit, not everything after it
     * in the store: another program uploaded behind it must not miss. */
    const u32 instrs = rsx_vp_program_size_instrs(uc, avail);
    const u32 len = instrs ? instrs * 16u : avail;
    /* The bound vertex-texture units are part of the key: an unbound unit's
     * TXL decompiles to a defined zero and declares no sampler at all, so the
     * same microcode with a different mask is a different program. */
    const u32 hash = fnv1a32(uc, len) ^ (vtex_mask * 0x9E3779B9u);

    for (u32 i = 0; i < s_vp_count; i++)
        if (s_vp_cache[i].hash == hash) return s_vp_cache[i].fn ? (int)i : -1;
    if (s_vp_count >= MTL_VP_CACHE) { s_caches_full = 1; return -1; }

    char name[64];
    snprintf(name, sizeof name, "vertex program %08X", hash);
    id<MTLFunction> fn = nil;
    const int ni = rsx_vp_decompile_ex(uc, len, vtex_mask, s_hlsl, sizeof s_hlsl);
    if (ni <= 0) {
        fprintf(stderr, "[RSX metal] %s: decompile failed (%d)\n", name, ni);
    } else {
        snprintf(name, sizeof name, "vp_%08x.hlsl", hash); dump_shader(name, s_hlsl);
        if (rsx_hlsl_to_msl(s_hlsl, RSX_SHADER_STAGE_VERTEX, s_msl, sizeof s_msl,
                            s_log, sizeof s_log) != 0) {
            fprintf(stderr, "[RSX metal] vertex program %08X: %s\n", hash, s_log);
        } else {
            snprintf(name, sizeof name, "vp_%08x.msl", hash); dump_shader(name, s_msl);
            snprintf(name, sizeof name, "vertex program %08X", hash);
            fn = compile_guest_function(s_msl, name);
        }
    }
    { static int n = 0; if (n < 32 && ++n)
        fprintf(stderr, "[RSX metal] vertex program %08X: %d instrs -> %s\n",
                hash, ni, fn ? "ok" : "FAILED (built-in shader instead)"); }

    const int slot = (int)s_vp_count++;
    s_vp_cache[slot].hash = hash;
    s_vp_cache[slot].fn   = fn;
    return fn ? slot : -1;
}

/* Which texture units are cube maps, and which vertex-texture units are
 * bound. Defined with the rest of the texture code below; declared here
 * because the guest programs are compiled against them. */
static u32 cube_mask_for(const rsx_state* st);
static u32 vtex_mask_for(const rsx_state* st);

/* The fragment program the draw would run, resolved as the D3D12 backend's
 * vp_get_fp_pso does: SET_SHADER_PROGRAM's low bits are the location (1 =
 * local, 2 = main), the rest the offset. Keyed on the program's structure
 * (its inline constants are hoisted into PSConstants, so the compiled shader
 * is invariant under constant changes), the export width from
 * SHADER_CONTROL, and the alpha test patched into the source. Returns the
 * slot or -1; `*uc` receives the program bytes for the constant collection.
 * `cube_mask` says which units are cube maps: those are declared TextureCube
 * and sampled with a direction rather than a 2D coordinate, so it changes the
 * compiled program and belongs in the key -- the D3D12 backend's PSO key
 * carries cube_mask for the same reason. */
static int fp_slot_for(const rsx_state* st, const u8** uc, u32 cube_mask)
{
    if (!vm_base || st->shader_program == 0) return -1;
    const u32 off = cellGcmResolveLocated((st->shader_program & 3u) == 1u,
                                          st->shader_program & ~3u);
    if (off == 0xFFFFFFFFu) return -1;
    *uc = vm_base + off;

    u64 key = rsx_fp_structural_hash(*uc, MTL_FP_MAX_BYTES, 1469598103934665603ull);
    if (!key) return -1;                    /* malformed or unterminated */
    const u32 ctrl      = st->shader_control;
    const u32 ctrl_key  = ctrl & CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS;
    const u32 alpha_en  = (st->alpha_test_enable && st->alpha_func != 0x0207u) ? 1u : 0u;
    const u32 alpha_fn  = alpha_en ? st->alpha_func : 0u;
    key = fnv1a64(&ctrl_key, sizeof ctrl_key, key);
    key = fnv1a64(&alpha_en, sizeof alpha_en, key);
    key = fnv1a64(&alpha_fn, sizeof alpha_fn, key);
    key = fnv1a64(&cube_mask, sizeof cube_mask, key);

    for (u32 i = 0; i < s_fp_count; i++)
        if (s_fp_cache[i].key == key) return s_fp_cache[i].fn ? (int)i : -1;
    if (s_fp_count >= MTL_FP_CACHE) { s_caches_full = 1; return -1; }

    char name[64];
    id<MTLFunction> fn = nil;
    u32 nconst = 0;
    int ni = rsx_fp_decompile_buffered_ex(*uc, MTL_FP_MAX_BYTES, ctrl, cube_mask,
                                          s_hlsl, sizeof s_hlsl, &nconst);
    if (ni > 0 && alpha_en &&
        rsx_fp_apply_alpha_test_buffered(s_hlsl, sizeof s_hlsl, st->alpha_func) < 0)
        ni = -1;
    if (ni <= 0) {
        fprintf(stderr, "[RSX metal] fragment program %016llX: decompile failed (%d)\n",
                (unsigned long long)key, ni);
    } else {
        snprintf(name, sizeof name, "fp_%016llx.hlsl", (unsigned long long)key);
        dump_shader(name, s_hlsl);
        if (rsx_hlsl_to_msl(s_hlsl, RSX_SHADER_STAGE_FRAGMENT, s_msl, sizeof s_msl,
                            s_log, sizeof s_log) != 0) {
            fprintf(stderr, "[RSX metal] fragment program %016llX: %s\n",
                    (unsigned long long)key, s_log);
        } else {
            snprintf(name, sizeof name, "fp_%016llx.msl", (unsigned long long)key);
            dump_shader(name, s_msl);
            snprintf(name, sizeof name, "fragment program %016llX", (unsigned long long)key);
            fn = compile_guest_function(s_msl, name);
        }
    }
    { static int n = 0; if (n < 32 && ++n)
        fprintf(stderr, "[RSX metal] fragment program %016llX: %d instrs, %u constants -> %s\n",
                (unsigned long long)key, ni, nconst,
                fn ? "ok" : "FAILED (built-in shader instead)"); }

    const int slot = (int)s_fp_count++;
    s_fp_cache[slot].key    = key;
    s_fp_cache[slot].fn     = fn;
    s_fp_cache[slot].nconst = nconst;
    return fn ? slot : -1;
}

/* Reserve `bytes` of constant staging at a 256-byte boundary. */
static int cb_alloc(u32 bytes, u32* off)
{
    const u32 start = (s_cb_used + MTL_CB_ALIGN - 1u) & ~(MTL_CB_ALIGN - 1u);
    if (start + bytes > s_cb_cap) {
        u32 cap = s_cb_cap ? s_cb_cap : (4u << 20);
        while (start + bytes > cap) {
            if (cap >= MTL_CB_MAX) return 0;
            cap *= 2u;
        }
        u8* n = (u8*)realloc(s_cb, cap);
        if (!n) return 0;
        s_cb = n; s_cb_cap = cap;
    }
    *off = start;
    s_cb_used = start + bytes;
    return 1;
}

/* Resolve both guest programs for a draw and snapshot their constant blocks.
 * Returns 1 with the record's shader fields filled in, 0 when the draw must
 * use the built-in shader (no vertex program loaded, a translation failure,
 * or a full cache). Both programs or neither: a guest vertex program's
 * outputs do not link with the built-in fragment shader's inputs. */
static int guest_programs_for(const rsx_state* st, MtlDraw* d)
{
    const int vs = vp_slot_for(st, vtex_mask_for(st));
    if (vs < 0) return 0;
    const u8* fp_uc = NULL;
    const int fs = fp_slot_for(st, &fp_uc, cube_mask_for(st));
    if (fs < 0) return 0;

    /* PSConstants: the program's inline constants as host-order bit patterns,
     * one float4 per slot, then fp_alpha. The count must match what the
     * shader was compiled against. */
    if (rsx_fp_collect_constants(fp_uc, MTL_FP_MAX_BYTES, &s_fp_consts) < 0 ||
        s_fp_consts.count != s_fp_cache[fs].nconst)
        return 0;
    const u32 nslots = s_fp_consts.count ? s_fp_consts.count : 1u;
    const u32 fp_len = (nslots + 1u) * 16u;

    u32 vp_off, fp_off;
    if (!cb_alloc(MTL_VP_CB_BYTES, &vp_off)) return 0;
    if (!cb_alloc(fp_len, &fp_off)) return 0;

    /* VPConst: the 512 transform constants, then the viewport epilogue
     * (see the D3D12 backend's vp_record_cb): x/y identity, and the z lane
     * remaps GL clip z to [0,1] when the guest programmed a z scale. Metal
     * clip space matches D3D's here, so the mapping transfers unchanged. */
    u8* vp = s_cb + vp_off;
    memcpy(vp, st->vertex_constants, RSX_MAX_VERTEX_CONSTANTS * 16);
    float* vpx = (float*)(vp + RSX_MAX_VERTEX_CONSTANTS * 16);
    vpx[0] = vpx[1] = vpx[3] = 1.0f;
    vpx[4] = vpx[5] = vpx[7] = 0.0f;
    if (st->viewport_scale[2] != 0.0f) { vpx[2] = st->viewport_scale[2]; vpx[6] = st->viewport_offset[2]; }
    else                                { vpx[2] = 1.0f;                  vpx[6] = 0.0f; }
    {
        /* vp_pointsize. This path keeps no SET_POINT_SIZE (rsx_commands.c does
         * not track it), so a point is one pixel unless the vertex program
         * writes o[6].x and the output mask says so. The engine path fills
         * the guest's size. */
        float* psz = (float*)(vp + (RSX_MAX_VERTEX_CONSTANTS + 2) * 16);
        psz[0] = 1.0f;
        psz[1] = (st->vertex_attrib_output_mask & RSX_VP_OUTPUT_MASK_POINT_SIZE) ? 1.0f : 0.0f;
        psz[2] = RSX_VP_POINT_SIZE_MAX;
        psz[3] = 0.0f;
    }

    u8* fp = s_cb + fp_off;
    memset(fp, 0, fp_len);
    if (s_fp_consts.count)
        memcpy(fp, s_fp_consts.values, s_fp_consts.count * 16u);
    float* alpha = (float*)(fp + nslots * 16u);
    alpha[0] = rsx_fp_alpha_ref(st->alpha_ref, st->surface_format & 0x1Fu);
    alpha[1] = alpha[2] = alpha[3] = 0.0f;

    d->vs_idx = vs; d->fs_idx = fs;
    d->vp_cb_off = vp_off;
    d->fp_cb_off = fp_off; d->fp_cb_len = fp_len;
    return 1;
}

/* ---- guest textures ------------------------------------------------------ */

static MTLPixelFormat texfmt_to_metal(rsx_texfmt f)
{
    switch (f) {
    case RSX_TEXFMT_R8G8:     return MTLPixelFormatRG8Unorm;
    case RSX_TEXFMT_R8G8B8A8: return MTLPixelFormatRGBA8Unorm;
    case RSX_TEXFMT_BC1:      return MTLPixelFormatBC1_RGBA;
    case RSX_TEXFMT_BC2:      return MTLPixelFormatBC2_RGBA;
    case RSX_TEXFMT_BC3:      return MTLPixelFormatBC3_RGBA;
    case RSX_TEXFMT_R16:      return MTLPixelFormatR16Unorm;
    case RSX_TEXFMT_R16G16:   return MTLPixelFormatRG16Unorm;
    case RSX_TEXFMT_R16G16F:  return MTLPixelFormatRG16Float;
    case RSX_TEXFMT_R16G16B16A16F: return MTLPixelFormatRGBA16Float;
    case RSX_TEXFMT_R32F:     return MTLPixelFormatR32Float;
    case RSX_TEXFMT_R32G32B32A32F: return MTLPixelFormatRGBA32Float;
    default:                  return MTLPixelFormatR8Unorm;
    }
}

/* A crossbar selector (0..3 = the uploaded R,G,B,A; RSX_REMAP_ZERO/ONE) as
 * a Metal swizzle source. */
static MTLTextureSwizzle swizzle_sel(u8 sel)
{
    switch (sel) {
    case 0: return MTLTextureSwizzleRed;
    case 1: return MTLTextureSwizzleGreen;
    case 2: return MTLTextureSwizzleBlue;
    case 3: return MTLTextureSwizzleAlpha;
    case RSX_REMAP_ONE: return MTLTextureSwizzleOne;
    default: return MTLTextureSwizzleZero;
    }
}

/* Sparse FNV-1a over a texture's source bytes: enough to notice an animated
 * surface changing, cheap enough to run on every draw that binds it. */
static u32 tex_csum(const u8* base, u32 nbytes)
{
    u32 h = 2166136261u;
    const u32 step = nbytes > 4096u ? nbytes / 1024u : 4u;
    for (u32 i = 0; i + 3 < nbytes; i += step) {
        u32 w32; memcpy(&w32, base + i, sizeof w32);
        h ^= w32; h *= 16777619u;
    }
    return h;
}

/* A unit is a cube map when SET_TEXTURE_FORMAT bit 2 says so. A cube face is
 * square by construction, so a non-square image cannot be one. The check
 * lives in one place because two things read it and they must not disagree:
 * the fragment program is compiled against a cube unit's sampler, and a
 * `texturecube` slot filled with a 2D texture is a validation failure, not a
 * wrong pixel. */
static int texture_is_cube(const rsx_texture_state* t)
{
    const u32 w = (t->image_rect >> 16) & 0xFFFFu, h = t->image_rect & 0xFFFFu;
    return (t->format & 4u) && w && w == h;
}

/* The enabled cube units as a bit mask, which is what the fragment program is
 * decompiled against. Built from the registers rather than from the resolved
 * textures, as the D3D12 backend's dr_cube_mask is, so a unit whose bytes
 * could not be uploaded still compiles to the sampler type the register
 * asked for. */
static u32 cube_mask_for(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
        if ((st->textures[u].control0 & 0x80000000u) && texture_is_cube(&st->textures[u]))
            m |= 1u << u;
    return m;
}

/* The enabled vertex-texture units. The vertex program is decompiled against
 * this: an unmasked unit's TXL becomes a defined zero and declares nothing,
 * so a program compiled with the wrong mask samples the wrong thing or reads
 * a slot the backend never bound. */
static u32 vtex_mask_for(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++)
        if (st->vertex_textures[u].control0 & 0x80000000u)
            m |= 1u << u;
    return m;
}

/* How many guest bytes a texture occupies: the whole mip chain, times six for
 * a cube map. That is what the checksum has to cover -- a title that animates
 * only a lower level, or only one face, would otherwise keep the stale
 * upload. */
static u32 texture_source_span(u32 fmt, u32 w, u32 h, u32 levels, u32 pitch,
                               int cube)
{
    if (cube) return rsx_texture_cube_face_stride(fmt, w, h, levels, pitch) * 6u;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!n) return 0;
    return lv[n - 1].offset + lv[n - 1].tl.face_bytes;
}

/* Room for one decoded level. Levels shrink as the chain descends, so the
 * buffer is sized once by level 0 and reused. */
static int tex_staging_reserve(u32 bytes)
{
    if (s_tex_staging_cap >= bytes) return 1;
    u8* n = (u8*)realloc(s_tex_staging, bytes);
    if (!n) return 0;
    s_tex_staging = n; s_tex_staging_cap = bytes;
    return 1;
}

/* Decode a guest texture out of guest memory into a new texture whose swizzle
 * applies the TEXTURE_CONTROL1 crossbar. `fmt` is the format byte with its
 * LN/UN flags, `levels` SET_TEXTURE_FORMAT's level count, `pitch`
 * SET_TEXTURE_CONTROL3's row pitch, and `cube` its bit 2. */
static id<MTLTexture> upload_texture(const u8* src, u32 w, u32 h, u32 fmt,
                                     u32 control1, u32 levels, u32 pitch,
                                     int cube)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 nlv = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!nlv || lv[0].tl.face_bytes == 0) return nil;
    /* Faces are stored face-major, each one a whole mip pyramid rather than a
     * single image, so the stride between them is the pyramid rounded up to
     * 128 bytes. */
    const u32 nfaces = cube ? 6u : 1u;
    const u32 face_stride = cube ? rsx_texture_cube_face_stride(fmt, w, h, levels, pitch) : 0u;

    MTLTextureDescriptor* td = [MTLTextureDescriptor new];
    td.textureType       = cube ? MTLTextureTypeCube : MTLTextureType2D;
    td.pixelFormat       = texfmt_to_metal(lv[0].tl.fmt);
    td.width             = w;
    td.height            = h;
    td.mipmapLevelCount  = nlv;
    td.usage             = MTLTextureUsageShaderRead;
    /* The crossbar's selectors arrive in its own field order A,R,G,B; the
     * D3D12 backend maps them to destR = out[1], destG = out[2],
     * destB = out[3], destA = out[0], and so does this. */
    u8 remap[4];
    rsx_texture_component_remap(control1, fmt & 0x9Fu, remap);
    td.swizzle = MTLTextureSwizzleChannelsMake(swizzle_sel(remap[1]), swizzle_sel(remap[2]),
                                               swizzle_sel(remap[3]), swizzle_sel(remap[0]));
    id<MTLTexture> tex = [s_dev newTextureWithDescriptor:td];
    if (!tex) return nil;

    for (u32 f = 0; f < nfaces; f++) {
        const u8* face = src + (size_t)f * face_stride;
        for (u32 m = 0; m < nlv; m++) {
            const rsx_tex_layout* tl = &lv[m].tl;
            if (!tex_staging_reserve(tl->dst_row_bytes * tl->rows)) return nil;
            /* TEX_RGBA is consulted unconditionally, as the D3D12 backend
             * does: the decode only reads it for the two formats whose bytes
             * are A,R,G,B. */
            rsx_texture_decode(s_tex_staging, tl->dst_row_bytes,
                               face + lv[m].offset, lv[m].w, lv[m].h, tl,
                               rsx_texture_argb_is_rgba());
            /* bytesPerImage is for 3D textures only; a cube face is a slice. */
            [tex replaceRegion:MTLRegionMake2D(0, 0, lv[m].w, lv[m].h)
                   mipmapLevel:m
                         slice:f
                     withBytes:s_tex_staging
                   bytesPerRow:tl->dst_row_bytes
                 bytesPerImage:0];
        }
    }
    return tex;
}

/* The texture a unit samples: a slot in s_tex_cache, or -1 for the zero
 * texture (unit disabled, unresolvable, or a full cache). Resolved as the
 * D3D12 backend's bind_texture does it: the location is SET_TEXTURE_FORMAT's
 * low two bits (1 = local, 2 = main), the format byte its bits [15:8]. */
static int tex_slot_for(const rsx_texture_state* t)
{
    if (!(t->control0 & 0x80000000u) || !vm_base) return -1;
    const u32 w = (t->image_rect >> 16) & 0xFFFFu, h = t->image_rect & 0xFFFFu;
    if (!w || !h || w > 4096u || h > 4096u) return -1;
    const u32 ea = cellGcmResolveLocated((t->format & 3u) == 1u, t->offset);
    if (ea == 0xFFFFFFFFu) return -1;
    const u32 fmt = (t->format >> 8) & 0xFFu;
    /* SET_TEXTURE_FORMAT's level count. gcm packs it into bits [19:16], but
     * the D3D12 backend and the method dispatcher both read the whole field
     * above bit 15; rsx_texture_mip_chain clamps whatever comes out to the
     * levels the dimensions allow, so the two readings agree. */
    const u32 levels = (t->format >> 16) & 0xFFFFu;
    const u32 pitch  = t->control3 & 0xFFFFFu;
    const int cube   = texture_is_cube(t);
    const u32 span   = texture_source_span(fmt, w, h, levels, pitch, cube);
    if (!span) return -1;
    const u32 csum = tex_csum(vm_base + ea, span);

    for (u32 i = 0; i < s_tex_count; i++) {
        MtlTexEntry* e = &s_tex_cache[i];
        /* `format` carries the level count and the cube bit as well as the
         * format byte, so the key covers both; the pitch has its own
         * register and has to be compared on its own. */
        if (e->ea != ea || e->w != w || e->h != h || e->format != t->format ||
            e->control1 != t->control1 || e->control3 != t->control3)
            continue;
        if (e->csum != csum) {
            id<MTLTexture> fresh = upload_texture(vm_base + ea, w, h, fmt,
                                                  t->control1, levels, pitch, cube);
            if (!fresh) return -1;
            e->tex = fresh; e->csum = csum;
        }
        return e->tex ? (int)i : -1;
    }
    if (s_tex_count >= MTL_TEX_CACHE) { s_caches_full = 1; return -1; }

    id<MTLTexture> tex = upload_texture(vm_base + ea, w, h, fmt, t->control1,
                                        levels, pitch, cube);
    { static int n = 0; if (n < 16 && ++n)
        fprintf(stderr, "[RSX metal] texture %ux%u fmt 0x%02X %u level(s)%s at 0x%08X (%s) -> %s\n",
                w, h, fmt, levels ? levels : 1u, cube ? " cube" : "", ea,
                (t->format & 3u) == 1u ? "local" : "main",
                tex ? "ok" : "FAILED"); }
    const int slot = (int)s_tex_count++;
    MtlTexEntry* e = &s_tex_cache[slot];
    e->ea = ea; e->w = w; e->h = h; e->format = t->format; e->control1 = t->control1;
    e->control3 = t->control3; e->csum = csum; e->tex = tex;
    return tex ? slot : -1;
}

/* NV4097_SET_TEXTURE_ADDRESS wrap field (one per axis): 1 = WRAP, 2 =
 * MIRROR, 3 = CLAMP_TO_EDGE, 4 = BORDER, 5 = CLAMP, 6..8 = the MIRROR_ONCE
 * family. The same table the live draw engine's gcm_wrap uses. */
static MTLSamplerAddressMode gcm_wrap_to_metal(u32 w)
{
    switch (w & 0xFu) {
    case 1:  return MTLSamplerAddressModeRepeat;
    case 2:  return MTLSamplerAddressModeMirrorRepeat;
    case 4:  return MTLSamplerAddressModeClampToBorderColor;
    case 6: case 7: case 8:
             return MTLSamplerAddressModeMirrorClampToEdge;
    default: return MTLSamplerAddressModeClampToEdge;   /* 3, 5, unset */
    }
}

/* Sampler from the unit's wrap, filter and LOD registers, as the live draw
 * engine's decode_sampler reads them: SET_TEXTURE_FILTER min at [18:16]
 * (1 NEAREST, 2 LINEAR, then 3..6, which are the four combinations of a
 * nearest/linear minification with a nearest/linear mip filter), mag at
 * [26:24], and SET_TEXTURE_CONTROL0's max LOD at [18:7] and min LOD at
 * [30:19], both 4.8 fixed point.
 *
 * RSX's LOD bias is SET_TEXTURE_FILTER [12:0] and is not applied: Metal has
 * no sampler-side bias -- it is an argument to the sampling call, which means
 * patching the fragment program rather than the sampler -- and the live draw
 * engine leaves MipLODBias at zero too. */
static int samp_slot_for(const rsx_texture_state* t)
{
    const u32 minf = (t->filter >> 16) & 7u, magf = (t->filter >> 24) & 7u;
    const u32 lod  = (t->control0 >> 7) & 0xFFFFFFu;   /* max then min LOD */
    const u64 key = (u64)minf | ((u64)magf << 3)
                  | ((u64)(t->address & 0x000F0F0Fu) << 6)
                  | ((u64)lod << 26);
    for (u32 i = 0; i < s_samp_count; i++)
        if (s_samp_cache[i].key == key) return (int)i;
    if (s_samp_count >= MTL_SAMP_CACHE) return -1;

    const int mip_present = (minf >= 3);
    const int mip_linear  = (minf == 5 || minf == 6);

    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    sd.minFilter = (minf == 2 || minf == 4 || minf == 6) ? MTLSamplerMinMagFilterLinear
                                                         : MTLSamplerMinMagFilterNearest;
    sd.magFilter = (magf == 2) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.mipFilter = !mip_present ? MTLSamplerMipFilterNotMipmapped
                 : mip_linear   ? MTLSamplerMipFilterLinear
                                : MTLSamplerMipFilterNearest;
    /* A min filter with no mip term samples level 0 only, which is what
     * pinning the LOD range to the minimum says. */
    const float min_lod = (float)((t->control0 >> 19) & 0xFFFu) / 256.0f;
    float max_lod = mip_present ? (float)((t->control0 >> 7) & 0xFFFu) / 256.0f : 0.0f;
    if (max_lod < min_lod) max_lod = min_lod;
    sd.lodMinClamp = min_lod;
    sd.lodMaxClamp = max_lod;
    sd.sAddressMode = gcm_wrap_to_metal(t->address);
    sd.tAddressMode = gcm_wrap_to_metal(t->address >> 8);
    sd.rAddressMode = gcm_wrap_to_metal(t->address >> 16);
    sd.borderColor  = MTLSamplerBorderColorTransparentBlack;
    id<MTLSamplerState> samp = [s_dev newSamplerStateWithDescriptor:sd];
    if (!samp) return -1;
    const int slot = (int)s_samp_count++;
    s_samp_cache[slot].key  = key;
    s_samp_cache[slot].samp = samp;
    return slot;
}

/* ---- guest surfaces ---------------------------------------------------------
 * A title does not render into the scanout. It renders into its own colour
 * surfaces, samples them, and composites the result; SET_SURFACE_COLOR_TARGET
 * says which of A, B or an MRT set is bound, and the offsets in
 * SET_SURFACE_COLOR_[ABCD]OFFSET say where they are.
 *
 * A surface is keyed by its RAW RSX offset, as the D3D12 backend's
 * current_rt_off keys them: surface and texture registers share the offset
 * space, so a texture bound at a surface's offset is that same buffer, and
 * matching on the raw value sidesteps guessing which context DMA the surface
 * lives in. An offset cellGcmSetDisplayBuffer registered is the display and
 * still draws into the drawable.
 *
 * Surfaces outlive the frame that created them -- a surface rendered in one
 * frame is sampled in the next -- so they are not part of clear_caches. A size
 * or format change gets a fresh texture; replacing the reference is safe
 * because a command buffer retains what it uses.
 * --------------------------------------------------------------------------*/

#define MTL_MAX_SURFACES  32
#define MTL_MAX_ZETA      16
#define MTL_RTVIEW_CACHE  64

typedef struct {
    u32 off;               /* raw RSX colour offset: the key      */
    u32 w, h, fmt;
    u32 gen;               /* bumped whenever the texture is replaced */
    id<MTLTexture> tex;
} MtlSurface;
typedef struct { u32 off, w, h; id<MTLTexture> tex; } MtlZeta;
typedef struct { int surf; u32 gen, control1, format; id<MTLTexture> view; } MtlRtView;

static MtlSurface s_surf[MTL_MAX_SURFACES];
static MtlZeta    s_zeta[MTL_MAX_ZETA];
static MtlRtView  s_rtview[MTL_RTVIEW_CACHE];
static u32 s_surf_count, s_zeta_count, s_rtview_count;

/* RSX surface colour format (SET_SURFACE_FORMAT bits [4:0]) -> Metal, as the
 * D3D12 backend's rsx_surface_dxgi maps it. The float targets are the reason
 * this is not one format: a title's height fields and differential planes hold
 * signed values that an 8-bit target clamps to zero. Everything else is the
 * drawable's BGRA8Unorm, so the clear colour and the headless readback keep
 * the conventions they already have. */
static MTLPixelFormat surface_format_to_metal(u32 fmt)
{
    switch (fmt & 0x1Fu) {
    case 0x0B: return MTLPixelFormatRGBA16Float;   /* F_W16Z16Y16X16 */
    case 0x0C: return MTLPixelFormatRGBA32Float;   /* F_W32Z32Y32X32 */
    case 0x0D: return MTLPixelFormatR32Float;      /* F_X32          */
    default:   return MTLPixelFormatBGRA8Unorm;
    }
}

/* Which colour surface the current state renders to, as current_rt_off decides
 * it: 0 for a display buffer, else the surface's raw offset, with the MRT set
 * and the surface size alongside. */
static u32 current_rt_off(const rsx_state* st, u32* out_w, u32* out_h, u32 out_mrt[3])
{
    *out_w = 0; *out_h = 0;
    out_mrt[0] = out_mrt[1] = out_mrt[2] = 0;
    if (!st) return 0;
    /* SET_SURFACE_COLOR_TARGET: 1 = A, 2 = B, 0x13 = MRT1 (A+B), 0x17 = MRT2
     * (A+B+C), 0x1F = MRT3 (A+B+C+D). */
    const int sel = (st->color_target == CELL_GCM_SURFACE_TARGET_1) ? 1 : 0;
    const u32 raw = st->surface_color_offset[sel];
    if (st->color_target >= CELL_GCM_SURFACE_TARGET_MRT1) out_mrt[0] = st->surface_color_offset[1];
    if (st->color_target >= CELL_GCM_SURFACE_TARGET_MRT2) out_mrt[1] = st->surface_color_offset[2];
    if (st->color_target >= CELL_GCM_SURFACE_TARGET_MRT3) out_mrt[2] = st->surface_color_offset[3];
    if (cellGcmOffsetIsDisplay(raw)) return 0;
    /* The clip dims are the surface's size when they are sane, else the window.
     * Any size works, since passes draw normalised full-surface geometry; this
     * only picks the resolution. */
    u32 w = st->surface_clip_w, h = st->surface_clip_h;
    if (w < 16 || w > 2048 || h < 16 || h > 2048) { w = 0; h = 0; }
    *out_w = w; *out_h = h;
    return raw;
}

/* The registry slot holding a live texture for this raw offset, or -1. */
static int surface_find(u32 off)
{
    if (!off) return -1;
    for (u32 i = 0; i < s_surf_count; i++)
        if (s_surf[i].tex && s_surf[i].off == off) return (int)i;
    return -1;
}

/* Make sure a surface exists for this offset at this size and format, and
 * return its slot. */
static int surface_get(u32 off, u32 w, u32 h, u32 fmt)
{
    if (!off || !s_dev) return -1;
    if (!w) w = s_width;
    if (!h) h = s_height;
    const MTLPixelFormat pf = surface_format_to_metal(fmt);

    int slot = -1;
    for (u32 i = 0; i < s_surf_count; i++)
        if (s_surf[i].off == off) { slot = (int)i; break; }
    if (slot >= 0) {
        MtlSurface* s = &s_surf[slot];
        if (s->tex && s->w == w && s->h == h &&
            surface_format_to_metal(s->fmt) == pf)
            return slot;
    } else {
        if (s_surf_count >= MTL_MAX_SURFACES) return -1;
        slot = (int)s_surf_count++;
    }

    MTLTextureDescriptor* td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf
                                                           width:w height:h mipmapped:NO];
    /* PixelFormatView because a draw that samples the surface wears the unit's
     * TEXTURE_CONTROL1 crossbar as a view swizzle. */
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
               MTLTextureUsagePixelFormatView;
    id<MTLTexture> tex = [s_dev newTextureWithDescriptor:td];
    { static int n = 0; if (n < 16 && ++n)
        fprintf(stderr, "[RSX metal] surface 0x%08X %ux%u fmt 0x%02X -> %s\n",
                off, w, h, fmt & 0x1Fu, tex ? "ok" : "FAILED"); }

    MtlSurface* s = &s_surf[slot];
    s->off = off; s->w = w; s->h = h; s->fmt = fmt;
    s->gen++;               /* invalidates the views cut from the old texture */
    s->tex = tex;
    return tex ? slot : -1;
}

/* The depth/stencil texture an offscreen surface renders against: one per
 * zeta offset and size, since a title points several surfaces of one size at
 * the same zeta buffer. Only the attachment is set up here; the compare and
 * write state belong to the depth/stencil path. */
static id<MTLTexture> zeta_get(u32 off, u32 w, u32 h)
{
    if (!s_dev || !w || !h) return nil;
    for (u32 i = 0; i < s_zeta_count; i++)
        if (s_zeta[i].off == off && s_zeta[i].w == w && s_zeta[i].h == h)
            return s_zeta[i].tex;
    if (s_zeta_count >= MTL_MAX_ZETA) return nil;

    MTLTextureDescriptor* td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                           width:w height:h mipmapped:NO];
    td.usage       = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> tex = [s_dev newTextureWithDescriptor:td];
    if (!tex) return nil;
    const u32 slot = s_zeta_count++;
    s_zeta[slot].off = off; s_zeta[slot].w = w; s_zeta[slot].h = h;
    s_zeta[slot].tex = tex;
    return tex;
}

/* A view of a surface carrying the sampling unit's TEXTURE_CONTROL1 crossbar
 * as its swizzle, so a render-to-texture bind reads the channels the guest
 * asked for. Cached per (surface, generation, crossbar, format) and, like the
 * shader and texture caches, slot-stable for the whole frame, because a draw
 * record holds the slot index. A recreated surface bumps its generation, so
 * the views cut from the old texture simply stop matching. */
static int rtview_for(int surf, u32 control1, u32 format)
{
    MtlSurface* s = &s_surf[surf];
    if (!s->tex) return -1;
    for (u32 i = 0; i < s_rtview_count; i++) {
        const MtlRtView* v = &s_rtview[i];
        if (v->surf == surf && v->gen == s->gen &&
            v->control1 == control1 && v->format == format)
            return v->view ? (int)i : -1;
    }
    if (s_rtview_count >= MTL_RTVIEW_CACHE) { s_caches_full = 1; return -1; }

    /* Same field order as an uploaded texture's swizzle: the crossbar's own
     * A,R,G,B order becomes destR = out[1] .. destA = out[0]. Its selectors
     * index the sampled vector as R,G,B,A, which is what a surface reads back
     * as whatever byte order it stores. */
    u8 remap[4];
    rsx_texture_component_remap(control1, (format >> 8) & 0x9Fu, remap);
    id<MTLTexture> view =
        [s->tex newTextureViewWithPixelFormat:[s->tex pixelFormat]
                                  textureType:MTLTextureType2D
                                       levels:NSMakeRange(0, 1)
                                       slices:NSMakeRange(0, 1)
                                      swizzle:MTLTextureSwizzleChannelsMake(
                                                  swizzle_sel(remap[1]), swizzle_sel(remap[2]),
                                                  swizzle_sel(remap[3]), swizzle_sel(remap[0]))];
    const int slot = (int)s_rtview_count++;
    s_rtview[slot].surf     = surf;
    s_rtview[slot].gen      = s->gen;
    s_rtview[slot].control1 = control1;
    s_rtview[slot].format   = format;
    s_rtview[slot].view     = view;
    return view ? slot : -1;
}

/* Is this offset one of the colour targets the record itself renders into?
 * Reading a surface a pass is writing is undefined on any API. */
static int rt_is_own_target(const MtlDraw* d, u32 off)
{
    if (!off) return 0;
    if (off == d->rt.off) return 1;
    for (int m = 0; m < 3; m++) if (off == d->rt.mrt[m]) return 1;
    return 0;
}

/* Fill in the colour target, MRT set, zeta and viewport a record was made
 * against, and make sure the surfaces it names exist. Registering here rather
 * than at present time is what lets a draw later in the same frame find the
 * surface an earlier draw rendered into (the D3D12 backend gets the same
 * effect from its render-to-texture pre-pass). */
static void target_for(const rsx_state* st, MtlTarget* t)
{
    memset(t, 0, sizeof *t);
    if (!st) return;
    t->off      = current_rt_off(st, &t->w, &t->h, t->mrt);
    t->fmt      = st->surface_format;
    t->zeta_off = st->surface_zeta_offset;
    t->vp_x = st->viewport_x; t->vp_y = st->viewport_y;
    t->vp_w = st->viewport_w; t->vp_h = st->viewport_h;
    if (!t->off) return;
    surface_get(t->off, t->w, t->h, t->fmt);
    for (int m = 0; m < 3; m++)
        if (t->mrt[m]) surface_get(t->mrt[m], t->w, t->h, t->fmt);
}

/* Resolve every enabled texture unit for a guest-program draw. */
static void textures_for(const rsx_state* st, MtlDraw* d)
{
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        const rsx_texture_state* t = &st->textures[u];
        if (!(t->control0 & 0x80000000u)) continue;
        /* Render-to-texture, the D3D12 backend's tex_rt rule: a unit whose raw
         * offset is a registered surface samples that surface. Uploading from
         * guest memory instead would read a buffer the pass that produced the
         * image never wrote, which is how a reflection or a shadow map comes
         * out black. */
        const int surf = surface_find(t->offset);
        if (surf >= 0) {
            d->samp[u] = samp_slot_for(t);
            if (rt_is_own_target(d, t->offset)) {
                { static int n = 0; if (n < 1 && ++n)
                    fprintf(stderr, "[RSX metal] unit %u samples the surface the pass "
                                    "draws into (0x%08X); reading the zero texture\n",
                            u, t->offset); }
                continue;                 /* leaves the unit on the zero texture */
            }
            d->tex_rt[u] = rtview_for(surf, t->control1, t->format);
            continue;
        }
        d->tex[u]  = tex_slot_for(t);
        d->samp[u] = samp_slot_for(t);
    }
    /* Vertex textures go through the same resolve, upload and caches: a
     * vertex unit's registers are decoded into the same rsx_texture_state,
     * with no crossbar, so nothing below here knows the difference. */
    for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++) {
        const rsx_texture_state* t = &st->vertex_textures[u];
        if (!(t->control0 & 0x80000000u)) continue;
        d->vtex[u]  = tex_slot_for(t);
        d->vsamp[u] = samp_slot_for(t);
    }
}

/* Guest face culling, packed as the D3D12 backend's rsx_cull_key reads it:
 * CULL_FACE FRONT=0x0404 BACK=0x0405 FRONT_AND_BACK=0x0408 (FRONT here, as
 * there); FRONT_FACE CW=0x0900 CCW=0x0901. rsx_commands seeds cull_face and
 * front_face with plain 1/0 before any register arrives, which reads as
 * BACK/CW. Metal's default winding is clockwise, so the mapping is direct. */
static void cull_from_state(const rsx_state* st, MtlDraw* d)
{
    d->cull = MTLCullModeNone;
    if (st->cull_face_enable)
        d->cull = (st->cull_face == 0x0404u || st->cull_face == 0x0408u)
                      ? MTLCullModeFront : MTLCullModeBack;
    d->winding = (st->front_face == 0x0901u) ? MTLWindingCounterClockwise
                                             : MTLWindingClockwise;
}

/* ---- depth/stencil state -------------------------------------------------
 * The NV4097 comparison functions are the GL enums, 0x200 NEVER .. 0x207
 * ALWAYS, and the stencil ops are GL's too. Both tables are copied from the
 * live draw engine's gcm_cmp / gcm_stencil_op, which is what a title has
 * actually run through.
 *
 * Note that rsx_state_init seeds depth_func with 1 and calls it LESS, which is
 * not the GL enum for anything; like the reference, an unrecognised function
 * decodes as ALWAYS. Nothing reaches the depth test with that value unless the
 * guest enabled the test without programming SET_DEPTH_FUNC.
 * --------------------------------------------------------------------------*/

static MTLCompareFunction gcm_compare_to_metal(u32 f)
{
    switch (f) {
    case 0x0200: return MTLCompareFunctionNever;
    case 0x0201: return MTLCompareFunctionLess;
    case 0x0202: return MTLCompareFunctionEqual;
    case 0x0203: return MTLCompareFunctionLessEqual;
    case 0x0204: return MTLCompareFunctionGreater;
    case 0x0205: return MTLCompareFunctionNotEqual;
    case 0x0206: return MTLCompareFunctionGreaterEqual;
    default:     return MTLCompareFunctionAlways;
    }
}

/* GL_ZERO is 0, which is also what the register reads before a title ever
 * writes it -- and GL_KEEP is the value that leaves such a stream alone, so
 * zero maps to ZERO only because the guest asked for it explicitly; an
 * unrecognised op keeps, as in the reference. */
static MTLStencilOperation gcm_stencil_op_to_metal(u32 op)
{
    switch (op) {
    case 0x0000: return MTLStencilOperationZero;              /* GL_ZERO       */
    case 0x1E01: return MTLStencilOperationReplace;
    case 0x1E02: return MTLStencilOperationIncrementClamp;    /* GL_INCR       */
    case 0x1E03: return MTLStencilOperationDecrementClamp;    /* GL_DECR       */
    case 0x150A: return MTLStencilOperationInvert;
    case 0x8507: return MTLStencilOperationIncrementWrap;
    case 0x8508: return MTLStencilOperationDecrementWrap;
    default:     return MTLStencilOperationKeep;              /* GL_KEEP 0x1E00 */
    }
}

/* MTLDepthStencilState objects are immutable, so one is built per distinct
 * combination of the registers and kept for the frame, exactly like the
 * pipeline states. The stencil reference value is not part of the object --
 * Metal sets it on the encoder -- so it is not part of the key either. */
#define MTL_DS_CACHE 256

typedef struct {
    u8  depth_test, depth_mask, stencil_test;
    u32 depth_func;
    u32 stencil_func, stencil_mask;
    u32 op_fail, op_zfail, op_zpass;
} MtlDsKey;
typedef struct { MtlDsKey key; id<MTLDepthStencilState> state; } MtlDsEntry;

static MtlDsEntry s_ds_cache[MTL_DS_CACHE];
static u32        s_ds_count;

static int ds_slot_for(const rsx_state* st)
{
    MtlDsKey key;
    memset(&key, 0, sizeof key);
    key.depth_test   = (u8)(st->depth_test_enable ? 1 : 0);
    key.depth_mask   = (u8)(st->depth_mask ? 1 : 0);
    key.stencil_test = (u8)(st->stencil_test_enable ? 1 : 0);
    key.depth_func   = st->depth_func;
    key.stencil_func = st->stencil_func;
    key.stencil_mask = st->stencil_mask;
    key.op_fail      = st->stencil_op_fail;
    key.op_zfail     = st->stencil_op_zfail;
    key.op_zpass     = st->stencil_op_zpass;

    for (u32 i = 0; i < s_ds_count; i++)
        if (memcmp(&s_ds_cache[i].key, &key, sizeof key) == 0) return (int)i;
    if (s_ds_count >= MTL_DS_CACHE) { s_caches_full = 1; return -1; }

    MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
    /* The attachment is always bound, so "depth test off" is compare Always
     * with writes off -- which is also what the hardware does: with the test
     * disabled the RSX writes no depth, whatever SET_DEPTH_MASK says. */
    dd.depthCompareFunction = key.depth_test ? gcm_compare_to_metal(key.depth_func)
                                             : MTLCompareFunctionAlways;
    dd.depthWriteEnabled    = (key.depth_test && key.depth_mask) ? YES : NO;
    if (key.stencil_test) {
        MTLStencilDescriptor* sd = [MTLStencilDescriptor new];
        sd.stencilCompareFunction    = gcm_compare_to_metal(key.stencil_func);
        sd.stencilFailureOperation   = gcm_stencil_op_to_metal(key.op_fail);
        sd.depthFailureOperation     = gcm_stencil_op_to_metal(key.op_zfail);
        sd.depthStencilPassOperation = gcm_stencil_op_to_metal(key.op_zpass);
        sd.readMask                  = key.stencil_mask & 0xFFu;
        /* SET_STENCIL_FUNC_MASK is the read mask. The write mask lives in
         * NV4097_SET_STENCIL_MASK (0x032C), which rsx_commands.c does not
         * decode and rsx_state has no field for, so every plane is writable
         * here. It reads back wrong for a title that masks stencil planes;
         * fixing it means adding the register upstream, not guessing here. */
        sd.writeMask                 = 0xFFu;
        /* Two-sided stencil (SET_BACK_STENCIL_*) is not decoded upstream
         * either; nv40 applies the front state to both faces when it is off,
         * which is what this does. */
        dd.frontFaceStencil = sd;
        dd.backFaceStencil  = sd;
    } else {
        dd.frontFaceStencil = nil;
        dd.backFaceStencil  = nil;
    }

    id<MTLDepthStencilState> state = [s_dev newDepthStencilStateWithDescriptor:dd];
    if (!state) return -1;
    const int slot = (int)s_ds_count++;
    s_ds_cache[slot].key   = key;
    s_ds_cache[slot].state = state;
    return slot;
}

/* ---- draw recording ------------------------------------------------------ */

static void record_draw(const rsx_state* st, u32 prim, u32 base, u32 count,
                        IndexResolver resolve)
{
    if (!s_ready || !s_verts || !st || count == 0) return;
    if (s_rec_count >= MTL_MAX_RECORDS) { s_dropped_records++; return; }

    MtlRecord* r = &s_records[s_rec_count];
    r->kind = MTL_REC_DRAW;
    MtlDraw* d = &r->u.draw;
    memset(d, 0, sizeof *d);
    d->vs_idx = d->fs_idx = d->ds_idx = -1;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
        d->tex[u] = d->samp[u] = d->tex_rt[u] = -1;
    for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++) d->vtex[u] = d->vsamp[u] = -1;

    /* The target before anything else: the surfaces it names have to be
     * registered before the textures are resolved against them. */
    target_for(st, &d->rt);

    /* Programs first: their translation is what can fail, and a draw that
     * drops to the built-in shader must still fetch its vertices the same
     * way. Constant staging reserved here for a draw that then fails on
     * vertices is simply left unused until the frame resets it. */
    const int guest = s_guest_shaders && guest_programs_for(st, d);
    if (guest) textures_for(st, d);

    u32 first_vert = s_vert_count;
    u32 wrote = emit_vertices(st, prim, count, resolve, &base);
    if (wrote == 0) { s_dropped_records++; return; }
    s_rec_count++;
    if (guest) s_guest_draws++;

    d->base  = first_vert;
    d->count = wrote;
    /* Expanded primitives always come out as a triangle list. */
    d->topology = rsx_primitive_needs_expansion(prim) ? MTLPrimitiveTypeTriangle
                                             : topo_to_metal(rsx_primitive_topology(prim));
    d->blend_enable   = st->blend_enable;
    d->blend_sfactor  = st->blend_sfactor;
    d->blend_dfactor  = st->blend_dfactor;
    d->blend_equation = st->blend_equation;
    d->color_mask     = st->color_mask;
    d->ds_idx         = ds_slot_for(st);
    d->stencil_ref    = st->stencil_ref;
    cull_from_state(st, d);

    /* Built-in path: RSX vertex constant slots 0..3 hold the MVP rows when no
     * vertex program has been translated. An all-zero matrix would collapse
     * every vertex to the origin, so fall back to identity. */
    int nonzero = 0;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            float v = st->vertex_constants[r][c];
            d->mvp[r * 4 + c] = v;
            if (v != 0.0f) nonzero = 1;
        }
    if (!nonzero) {
        memset(d->mvp, 0, sizeof(d->mvp));
        d->mvp[0] = d->mvp[5] = d->mvp[10] = d->mvp[15] = 1.0f;
    }
}

static void mtl_draw_arrays(void* ud, u32 primitive, u32 first, u32 count)
{
    (void)ud;
    record_draw(s_state, primitive, first, count, resolve_linear);
}

static void mtl_draw_indexed(void* ud, u32 primitive, u32 index_offset, u32 count)
{
    (void)ud;
    record_draw(s_state, primitive, index_offset, count, resolve_indexed);
}

/* ---- pipeline state ------------------------------------------------------ */

static MTLBlendFactor blend_factor_to_metal(u32 f)
{
    switch (f) {
    case 0x0000: return MTLBlendFactorZero;
    case 0x0001: return MTLBlendFactorOne;
    case 0x0300: return MTLBlendFactorSourceColor;
    case 0x0301: return MTLBlendFactorOneMinusSourceColor;
    case 0x0302: return MTLBlendFactorSourceAlpha;
    case 0x0303: return MTLBlendFactorOneMinusSourceAlpha;
    case 0x0304: return MTLBlendFactorDestinationAlpha;
    case 0x0305: return MTLBlendFactorOneMinusDestinationAlpha;
    case 0x0306: return MTLBlendFactorDestinationColor;
    case 0x0307: return MTLBlendFactorOneMinusDestinationColor;
    case 0x0308: return MTLBlendFactorSourceAlphaSaturated;
    default:     return MTLBlendFactorOne;
    }
}

static MTLBlendOperation blend_equation_to_metal(u32 e)
{
    switch (e) {
    case 0x8007: return MTLBlendOperationMin;
    case 0x8008: return MTLBlendOperationMax;
    case 0x800A: return MTLBlendOperationSubtract;
    case 0x800B: return MTLBlendOperationReverseSubtract;
    default:     return MTLBlendOperationAdd;
    }
}

/* NV4097_SET_COLOR_MASK: bit 0 = B, 8 = G, 16 = R, 24 = A. */
static MTLColorWriteMask color_mask_to_metal(u32 m)
{
    MTLColorWriteMask w = MTLColorWriteMaskNone;
    if (m & 0x00010000u) w |= MTLColorWriteMaskRed;
    if (m & 0x00000100u) w |= MTLColorWriteMaskGreen;
    if (m & 0x00000001u) w |= MTLColorWriteMaskBlue;
    if (m & 0x01000000u) w |= MTLColorWriteMaskAlpha;
    return w;
}

/* Built-in shaders: transform by the RSX vertex-constant matrix and interpolate
 * the diffuse colour. The rows are dotted explicitly rather than using float4x4
 * so there is no column-major/row-major ambiguity with the guest's layout.
 * Reads position, diffuse colour and texcoord0 from RSX attribute slots 0, 3
 * and 8 of the shared vertex layout. The guest-shader path replaces this, it
 * does not extend it. */
static NSString* const kBuiltinMSL = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct VIn  { float4 pos [[attribute(0)]]; float4 col [[attribute(3)]]; float4 tc [[attribute(8)]]; };\n"
"struct VOut { float4 pos [[position]]; float4 col; float4 tc; };\n"
"struct VU   { float4 mvp[4]; };\n"
"vertex VOut vs_main(VIn v [[stage_in]], constant VU& u [[buffer(0)]]) {\n"
"    VOut o;\n"
"    o.pos = float4(dot(u.mvp[0], v.pos), dot(u.mvp[1], v.pos),\n"
"                   dot(u.mvp[2], v.pos), dot(u.mvp[3], v.pos));\n"
"    o.col = v.col; o.tc = v.tc;\n"
"    return o;\n"
"}\n"
"fragment float4 fs_main(VOut in [[stage_in]]) { return in.col; }\n";

static u32 blend_key(const MtlDraw* d)
{
    if (!d->blend_enable) return 0u;
    return 1u | ((d->blend_sfactor & 0xFFFu) << 1)
              | ((d->blend_dfactor & 0xFFFu) << 13)
              | ((d->blend_equation & 0x7u) << 25);
}

/* All 16 RSX attributes as float4 at i*16, stride 256, from MTL_VB_INDEX.
 * A guest program declares only the attributes it reads; Metal ignores the
 * rest of the descriptor. */
static MTLVertexDescriptor* vertex_descriptor(void)
{
    MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
    for (int i = 0; i < MTL_ATTRIBS; i++) {
        vd.attributes[i].format      = MTLVertexFormatFloat4;
        vd.attributes[i].offset      = (NSUInteger)(i * 16);
        vd.attributes[i].bufferIndex = MTL_VB_INDEX;
    }
    vd.layouts[MTL_VB_INDEX].stride = sizeof(MtlVertex);
    return vd;
}

static id<MTLRenderPipelineState> pso_for(const MtlDraw* d, MTLPixelFormat color_pf,
                                          u32 nrt)
{
    MtlPsoKey key;
    memset(&key, 0, sizeof key);
    key.vs = d->vs_idx; key.fs = d->fs_idx;
    key.blend = blend_key(d); key.cmask = d->color_mask;
    key.color_pf = (u32)color_pf; key.nrt = nrt;
    for (u32 i = 0; i < s_pso_count; i++)
        if (memcmp(&s_pso_cache[i].key, &key, sizeof key) == 0) return s_pso_cache[i].pso;
    if (s_pso_count >= MTL_PSO_CACHE) { s_caches_full = 1; return nil; }

    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    if (d->vs_idx >= 0) {
        pd.vertexFunction   = s_vp_cache[d->vs_idx].fn;
        pd.fragmentFunction = s_fp_cache[d->fs_idx].fn;
    } else {
        pd.vertexFunction   = [s_shader_lib newFunctionWithName:@"vs_main"];
        pd.fragmentFunction = [s_shader_lib newFunctionWithName:@"fs_main"];
    }
    pd.vertexDescriptor = vertex_descriptor();
    /* A depth/stencil attachment is bound on every pass -- the shared one for
     * the display, the target's own zeta for an offscreen surface, both
     * MTL_DEPTH_FORMAT -- so every pipeline declares it; whether a draw tests
     * or writes is the MTLDepthStencilState's business, not the pipeline's. */
    pd.depthAttachmentPixelFormat   = MTL_DEPTH_FORMAT;
    pd.stencilAttachmentPixelFormat = MTL_DEPTH_FORMAT;
    /* Every bound colour target takes target A's blend and colour mask, which
     * is what the D3D12 backend does with RTVFormats[1..]: a zero-initialised
     * secondary attachment writes nothing at all, and a deferred pass would
     * come back with only its first G-buffer plane filled in. The fragment
     * decompiler feeds them now -- a program writing r2/r3/r4 (or h4/h6/h8)
     * returns that many SV_TARGETs. The two counts need not agree: Metal
     * accepts a function with fewer outputs than the pipeline has attachments
     * AND one with more, discarding the surplus, which is how the guest's own
     * hardware behaves when a program exports past the bound set. */
    for (u32 r = 0; r < nrt; r++) {
        MTLRenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[r];
        ca.pixelFormat = color_pf;
        ca.writeMask   = color_mask_to_metal(d->color_mask);
        if (d->blend_enable) {
            ca.blendingEnabled             = YES;
            ca.sourceRGBBlendFactor        = blend_factor_to_metal(d->blend_sfactor);
            ca.destinationRGBBlendFactor   = blend_factor_to_metal(d->blend_dfactor);
            ca.sourceAlphaBlendFactor      = blend_factor_to_metal(d->blend_sfactor);
            ca.destinationAlphaBlendFactor = blend_factor_to_metal(d->blend_dfactor);
            ca.rgbBlendOperation           = blend_equation_to_metal(d->blend_equation);
            ca.alphaBlendOperation         = blend_equation_to_metal(d->blend_equation);
        }
    }

    NSError* err = nil;
    id<MTLRenderPipelineState> pso =
        [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!pso) {
        fprintf(stderr, "[RSX metal] pipeline state failed (vs %d, fs %d): %s\n",
                d->vs_idx, d->fs_idx, [[err localizedDescription] UTF8String]);
        return nil;
    }
    s_pso_cache[s_pso_count].key = key;
    s_pso_cache[s_pso_count].pso = pso;
    s_pso_count++;
    return pso;
}

/* ---- replay --------------------------------------------------------------
 * Everything a render pass has to bind before its first draw. Encoder state
 * does not outlive endEncoding, so a clear in the middle of a frame -- or a
 * switch to another render target -- pays for this again on the pass it opens.
 * --------------------------------------------------------------------------*/

typedef struct {
    id<MTLBuffer> vb;
    id<MTLBuffer> cbuf;
    int tex[RSX_MAX_TEXTURES];    /* what each unit currently holds, or -1 */
    int samp[RSX_MAX_TEXTURES];
    int vtex[RSX_MAX_VERTEX_TEXTURES];
    int vsamp[RSX_MAX_VERTEX_TEXTURES];
    /* The target this pass is aimed at, and what the attachments turned out
     * to be. A record whose target differs ends the pass and opens the next. */
    MtlTarget rt;
    double w, h;                  /* the target's size, for the viewport */
    MTLPixelFormat color_pf;
    u32 nrt;                      /* bound colour attachments */
} MtlPassState;

/* Do two records belong in the same pass? Only the colour targets decide it:
 * everything else about a record is encoder or pipeline state. */
static int target_same(const MtlTarget* a, const MtlTarget* b)
{
    return a->off == b->off && memcmp(a->mrt, b->mrt, sizeof a->mrt) == 0;
}

/* What a unit binds, as one identity covering both sources: a surface view, an
 * uploaded texture, or the zero texture. Surface views are numbered above the
 * texture cache so the "already bound?" test stays a single compare. */
static int tex_binding_id(const MtlDraw* d, int u)
{
    return d->tex_rt[u] >= 0 ? MTL_TEX_CACHE + d->tex_rt[u] : d->tex[u];
}

static id<MTLTexture> tex_binding(const MtlDraw* d, int u)
{
    if (d->tex_rt[u] >= 0 && s_rtview[d->tex_rt[u]].view)
        return s_rtview[d->tex_rt[u]].view;
    if (d->tex[u] >= 0) return s_tex_cache[d->tex[u]].tex;
    return s_null_tex;
}

/* Where a vertex texture binds. The VP decompiler declares unit N's texture
 * at HLSL register t(16+N) and its sampler at sN, and spirv-cross carries
 * both numbers into the vertex function -- so the two do NOT share an index.
 * test_shader_msl asserts exactly that. */
#define MTL_VTEX_INDEX(n) ((NSUInteger)(16u + (n)))
#define MTL_VSAMP_INDEX(n) ((NSUInteger)(n))

/* Open a render pass on the record's target: the drawable for a display
 * buffer, else the offscreen surface registered at that raw offset, with its
 * MRT set and its own zeta in place of the shared depth buffer. The
 * attachments `clear` flags name load-action Clear with its values; the rest
 * load-action Load, so what an earlier pass in the same frame left behind
 * survives -- which is how a title fills one surface across several runs of
 * records. */
static id<MTLRenderCommandEncoder> begin_pass(id<MTLCommandBuffer> cb,
                                              id<MTLTexture> display,
                                              const MtlTarget* t,
                                              const MtlClear* clear,
                                              MtlPassState* ps)
{
    /* Latched before anything can fail, so a target that cannot be bound is
     * still this pass's target: the rest of its run is skipped rather than
     * reopened once per record. */
    ps->rt = *t;

    const int surf = surface_find(t->off);
    id<MTLTexture> color = (surf >= 0) ? s_surf[surf].tex : display;
    if (!color) return nil;

    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture     = color;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (clear->flags & MTL_CLEAR_COLOR) {
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = clear_color_from_argb(clear->color);
    } else {
        rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    }

    /* MRT B, C and D, up to the first one that is not a registered surface --
     * the D3D12 backend stops at the same gap. Metal wants every attachment
     * the same size, and surfaces are registered at target A's size, so a set
     * whose members disagree is one this frame cannot honour. */
    ps->nrt = 1;
    for (int m = 0; m < 3 && t->mrt[m]; m++) {
        const int ms = surface_find(t->mrt[m]);
        if (ms < 0 || [s_surf[ms].tex width]  != [color width]
                   || [s_surf[ms].tex height] != [color height]) break;
        rp.colorAttachments[ps->nrt].texture     = s_surf[ms].tex;
        rp.colorAttachments[ps->nrt].storeAction = MTLStoreActionStore;
        if (clear->flags & MTL_CLEAR_COLOR) {
            rp.colorAttachments[ps->nrt].loadAction = MTLLoadActionClear;
            rp.colorAttachments[ps->nrt].clearColor = clear_color_from_argb(clear->color);
        } else {
            rp.colorAttachments[ps->nrt].loadAction = MTLLoadActionLoad;
        }
        ps->nrt++;
    }

    /* Both halves of one Depth32Float_Stencil8 texture: the shared one for the
     * display, the surface's own zeta otherwise, so an offscreen pass does not
     * trample the depth the display pass is building. Stored rather than
     * discarded: a later pass in the same frame loads what this one wrote. */
    id<MTLTexture> depth = s_depth;
    if (surf >= 0) {
        id<MTLTexture> z = zeta_get(t->zeta_off, s_surf[surf].w, s_surf[surf].h);
        if (z) depth = z;
    }
    rp.depthAttachment.texture       = depth;
    rp.depthAttachment.storeAction   = MTLStoreActionStore;
    rp.depthAttachment.loadAction    = (clear->flags & MTL_CLEAR_DEPTH)
                                           ? MTLLoadActionClear : MTLLoadActionLoad;
    rp.depthAttachment.clearDepth    = (double)clear->depth;
    rp.stencilAttachment.texture     = depth;
    rp.stencilAttachment.storeAction = MTLStoreActionStore;
    rp.stencilAttachment.loadAction  = (clear->flags & MTL_CLEAR_STENCIL)
                                           ? MTLLoadActionClear : MTLLoadActionLoad;
    rp.stencilAttachment.clearStencil = clear->stencil;

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    if (!enc) return nil;
    ps->w        = (double)[color width];
    ps->h        = (double)[color height];
    ps->color_pf = [color pixelFormat];

    if (ps->vb) [enc setVertexBuffer:ps->vb offset:0 atIndex:MTL_VB_INDEX];
    /* Every fragment texture unit starts on the zero texture -- a guest
     * program may sample a unit nothing was bound to, and Metal validation
     * rejects a nil texture on use. Units are then rebound per draw only where
     * the draw's slot differs. */
    for (int u = 0; u < RSX_MAX_TEXTURES; u++) {
        [enc setFragmentTexture:s_null_tex atIndex:(NSUInteger)u];
        [enc setFragmentSamplerState:s_default_sampler atIndex:(NSUInteger)u];
        ps->tex[u] = ps->samp[u] = -1;
    }
    /* The vertex stage's units get the same treatment, for the same reason. */
    for (int u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++) {
        [enc setVertexTexture:s_null_tex atIndex:MTL_VTEX_INDEX(u)];
        [enc setVertexSamplerState:s_default_sampler atIndex:MTL_VSAMP_INDEX(u)];
        ps->vtex[u] = ps->vsamp[u] = -1;
    }
    /* The target's own size, which is not the window's once a title renders
     * into a surface of its own. Each draw narrows it to the guest rect. */
    MTLViewport vp = { 0.0, 0.0, ps->w, ps->h, 0.0, 1.0 };
    [enc setViewport:vp];
    return enc;
}

static void encode_draw(id<MTLRenderCommandEncoder> enc, const MtlDraw* d,
                        MtlPassState* ps)
{
    id<MTLRenderPipelineState> pso = pso_for(d, ps->color_pf, ps->nrt);
    if (!pso) return;
    [enc setRenderPipelineState:pso];
    [enc setCullMode:d->cull];
    [enc setFrontFacingWinding:d->winding];
    [enc setDepthStencilState:(d->ds_idx >= 0 ? s_ds_cache[d->ds_idx].state
                                              : s_ds_default)];
    [enc setStencilReferenceValue:d->stencil_ref];
    /* The guest viewport rect when it fits inside the target, else the whole
     * target -- render_frame's rule. Sub-viewport layouts place their quads
     * with this rect and nothing else, so a forced full-target viewport draws
     * every one of them target-sized. The scissor tracks it. */
    MTLViewport vp = { 0.0, 0.0, ps->w, ps->h, 0.0, 1.0 };
    if (d->rt.vp_w >= 2 && d->rt.vp_h >= 2 &&
        (double)(d->rt.vp_x + d->rt.vp_w) <= ps->w + 0.5 &&
        (double)(d->rt.vp_y + d->rt.vp_h) <= ps->h + 0.5) {
        vp.originX = (double)d->rt.vp_x; vp.originY = (double)d->rt.vp_y;
        vp.width   = (double)d->rt.vp_w; vp.height  = (double)d->rt.vp_h;
    }
    [enc setViewport:vp];
    [enc setScissorRect:(MTLScissorRect){
        (NSUInteger)vp.originX, (NSUInteger)vp.originY,
        (NSUInteger)vp.width,   (NSUInteger)vp.height }];
    if (d->vs_idx >= 0 && ps->cbuf) {
        [enc setVertexBuffer:ps->cbuf offset:d->vp_cb_off atIndex:0];
        [enc setFragmentBuffer:ps->cbuf offset:d->fp_cb_off atIndex:1];
        for (int u = 0; u < RSX_MAX_TEXTURES; u++) {
            const int want = tex_binding_id(d, u);
            if (want != ps->tex[u]) {
                [enc setFragmentTexture:tex_binding(d, u) atIndex:(NSUInteger)u];
                ps->tex[u] = want;
            }
            if (d->samp[u] != ps->samp[u]) {
                [enc setFragmentSamplerState:(d->samp[u] >= 0 ? s_samp_cache[d->samp[u]].samp
                                                              : s_default_sampler)
                                     atIndex:(NSUInteger)u];
                ps->samp[u] = d->samp[u];
            }
        }
        for (int u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++) {
            if (d->vtex[u] != ps->vtex[u]) {
                [enc setVertexTexture:(d->vtex[u] >= 0 ? s_tex_cache[d->vtex[u]].tex
                                                       : s_null_tex)
                              atIndex:MTL_VTEX_INDEX(u)];
                ps->vtex[u] = d->vtex[u];
            }
            if (d->vsamp[u] != ps->vsamp[u]) {
                [enc setVertexSamplerState:(d->vsamp[u] >= 0 ? s_samp_cache[d->vsamp[u]].samp
                                                             : s_default_sampler)
                                   atIndex:MTL_VSAMP_INDEX(u)];
                ps->vsamp[u] = d->vsamp[u];
            }
        }
    } else {
        [enc setVertexBytes:d->mvp length:sizeof(d->mvp) atIndex:0];
    }
    [enc drawPrimitives:d->topology vertexStart:d->base vertexCount:d->count];
}

static void clear_caches(void)
{
    for (u32 i = 0; i < s_vp_count;   i++) s_vp_cache[i].fn     = nil;
    for (u32 i = 0; i < s_fp_count;   i++) s_fp_cache[i].fn     = nil;
    for (u32 i = 0; i < s_pso_count;  i++) s_pso_cache[i].pso   = nil;
    for (u32 i = 0; i < s_tex_count;  i++) s_tex_cache[i].tex   = nil;
    for (u32 i = 0; i < s_samp_count; i++) s_samp_cache[i].samp = nil;
    for (u32 i = 0; i < s_ds_count;   i++) s_ds_cache[i].state  = nil;
    for (u32 i = 0; i < s_rtview_count; i++) s_rtview[i].view   = nil;
    s_vp_count = s_fp_count = s_pso_count = s_tex_count = s_samp_count = 0;
    s_ds_count = s_rtview_count = 0;
    s_caches_full = 0;
}

/* Surfaces survive a cache clear -- they hold rendered pixels a later frame
 * still samples -- so they are released only on the way out. */
static void release_surfaces(void)
{
    for (u32 i = 0; i < s_surf_count; i++) s_surf[i].tex = nil;
    for (u32 i = 0; i < s_zeta_count; i++) s_zeta[i].tex = nil;
    s_surf_count = s_zeta_count = 0;
}


/* ---- the register-file draw engine's backend --------------------------------
 * rsx_draw_engine.c implements rsx_dispatch_sink over the whole NV4097
 * register file and drives a backend through rsx_draw_backend. Everything
 * below is this file's implementation of that interface. It is a second
 * record stream rather than a reworking of the one above, because the two
 * front ends are different -- the vtable one is fed rsx_state and resolves a
 * draw's programs and textures itself, while the engine hands over resolved
 * handles -- and the vtable path stays the default until they have parity.
 *
 * What is shared is everything below the front end: the device and queue, the
 * shader translation, the texture decode, the sampler decode tables and the
 * blend, compare and stencil translations.
 *
 * Handles are indices into one object table, because the engine binds colour
 * targets, depth snapshots and uploaded textures through the same array and a
 * bind cannot tell them apart. Pipelines have their own table: only
 * bind_pipeline ever names one.
 * --------------------------------------------------------------------------*/

#include "rsx_draw_engine.h"
#include "rsx_present_thread.h"
#include "rsx_present_pace.h"
#include <math.h>
#import <QuartzCore/CABase.h>

/* A drawable onto a command buffer, paced (rsx_present_pace.h): with a
 * frame-rate cap the frames reach the present unevenly. Each is presented
 * with presentDrawable:afterMinimumDuration: the spacing the schedule keeps
 * (the cap's period, a hair less): the frame before stays on screen at least
 * that long, and the display's own refreshes decide the rest. Nothing waits
 * on this thread, which goes on walking the command buffer. Measured on an
 * M1 Pro (120 Hz ProMotion, 60 fps cap, v-sync on, Ch.0 combat, two
 * rounds each, RSX_PRESENT_SHOWN_LOG): the time between frames on screen
 * varied 1.34 ms instead of 3.83, and 2.0% of frames were more than 15% off
 * the one before instead of 30.8%, at the same frame rate (58.2 fps against
 * 57.6). PS3RECOMP_METAL_PACE=attime: presentDrawable:atTime: on
 * the schedule's own times instead (no better than none there: a time just
 * after a refresh waits for the next). RSX_PRESENT_PACE=0 turns pacing off;
 * RSX_PRESENT_PACE_LOG=1 reports the schedule. */
/* RSX_PRESENT_SHOWN_LOG=1: every 2 s, when the frames really reached the
 * screen (the drawables' presentedTime): their spacing, how much it varies,
 * the share more than 15% off the one before, and the frames never shown.
 * What the eye sees, with the pacing on or off. */
static void eng_note_presented(double t)
{
    static double last, next, s1, s2, prev;
    static unsigned n, big, dropped;
    if (t <= 0.0) { dropped++; return; }
    if (last > 0.0) {
        const double iv = t - last;
        if (iv > 0.0 && iv < 0.25) {
            n++; s1 += iv; s2 += iv * iv;
            if (prev > 0.0 && (iv > 1.15 * prev || iv < 0.87 * prev)) big++;
            prev = iv;
        }
    }
    last = t;
    if (t >= next && n > 1) {
        const double m = s1 / n, sd = sqrt(fabs(s2 / n - m * m));
        fprintf(stderr, "[rsx metal] shown: %u frames %.2f ms apart, vary %.2f ms, %u%% over 15%% off the one before; %u not shown\n",
                n, m * 1e3, sd * 1e3, (unsigned)(100.0 * big / n + 0.5), dropped);
        next = t + 2.0;
        n = big = dropped = 0; s1 = s2 = 0.0;
    }
}
static void eng_present_paced(id<MTLCommandBuffer> cb, id<CAMetalDrawable> drawable)
{
    static int shown_log = -1;
    if (shown_log < 0) { const char* e = getenv("RSX_PRESENT_SHOWN_LOG"); shown_log = e && *e && *e != '0'; }
    if (shown_log)
        [drawable addPresentedHandler:^(id<MTLDrawable> d) { eng_note_presented(d.presentedTime); }];
    static int mindur = -1;
    if (mindur < 0) { const char* e = getenv("PS3RECOMP_METAL_PACE"); mindur = !(e && !strcmp(e, "attime")); }
    const double later = rsx_present_pace_defer();
    const double spacing = mindur ? rsx_present_pace_spacing() : 0.0;
    if (spacing > 0.0) [cb presentDrawable:drawable afterMinimumDuration:spacing * 0.98];
    else if (later > 0.0 && !mindur) [cb presentDrawable:drawable atTime:CACurrentMediaTime() + later];
    else [cb presentDrawable:drawable];
}

/* Textures share the table with targets, views and per-draw copies, and a
 * released one keeps its slot until the command buffer that may use it is
 * encoded: room for twice the engine's texture cache besides. */
#define ENG_MAX_OBJECTS  (2048 + 2 * RSX_DRAW_ENGINE_TEXTURE_CACHE)
#define ENG_MAX_PIPES    4096
/* Draws, clears and copies recorded per submission; past it the frame so
 * far is submitted and waited for (eng_record_room), a stall mid-frame. A
 * title with more defines a larger cap at build time: a Resistance 3
 * firefight records ~7800 draws besides its clears and copies. */
#ifndef ENG_MAX_RECORDS
#define ENG_MAX_RECORDS  8192
#endif
#define ENG_MAX_VIEWS    256
#define ENG_MAX_FUNCS    4096
#define ENG_MAX_SAMPLERS 256
#define ENG_ALIGN        256u
/* One frame's staging. Past it the backend submits and waits rather than
 * dropping the rest of the frame: dropping "discarded 181/184 sampled a010
 * groups" once the orphanage workload filled the D3D12 engine's ring. */
#define ENG_STAGE_MAX    (384u << 20)

static int s_eng_active;

static id<MTLTexture> s_eng_obj[ENG_MAX_OBJECTS];
static u32 s_eng_obj_count;
static u32 s_eng_obj_free[ENG_MAX_OBJECTS];
static u32 s_eng_obj_free_count;
static u8 s_eng_obj_retired[ENG_MAX_OBJECTS];

/* ---- internal resolution ---------------------------------------------------
 *
 * RSX_SCALE=<factor>, as rsx_d3d12_engine.c (1 = the title's own 1280x720;
 * 1.5 = 1920x1080; 2 = 2560x1440; 3 = 3840x2160; 0.5 to 8). Render targets,
 * depth targets and their snapshots are created `factor` times the size the
 * guest asked for; viewports, scissors and clear rectangles are scaled to
 * match; everything a shader samples is addressed in normalised coordinates
 * and needs nothing. What crosses back into the guest's world is scaled
 * down: a readback (and a frame grab) is resampled to the guest size, an
 * occlusion count is divided by factor^2, and a fragment program's WPOS is
 * divided back to guest pixels. Guest textures (uploaded pixels) are never
 * scaled. At 1 every path below is the one it always was. */
static float s_eng_scale = 1.0f;
/* The guest size of a scaled object (target, snapshot, view of one); 0 for
 * everything created at the size the guest gave. */
static u32 s_eng_obj_gw[ENG_MAX_OBJECTS], s_eng_obj_gh[ENG_MAX_OBJECTS];
/* Every colour and depth target's guest size, scaled or not -- what a live
 * RSX_SCALE change (eng_rescale) makes it again from -- and the guest
 * textures with a mip chain (the ones anisotropic filtering is for). */
static u32 s_eng_tgt_gw[ENG_MAX_OBJECTS], s_eng_tgt_gh[ENG_MAX_OBJECTS];
/* "two sizes, and MetalFX's temporal upscaler" below: its state. */
static int   s_eng_split_want = -1;    /* RSX_UPSCALE=metalfx at the start: the upscaler is the start's */
static u32 s_eng_out[ENG_MAX_OBJECTS];   /* a display buffer's frame-size image; 0 none */
/* Per display buffer, as the D3D12 engine's EngObj: presented (so a display
 * buffer); this frame's draws go to `out`; `out` holds the newest whole
 * image; the scene-sized one was drawn or cleared since the last present;
 * ... by a draw with every channel enabled. */
static u8  s_eng_disp[ENG_MAX_OBJECTS], s_eng_out_draw[ENG_MAX_OBJECTS], s_eng_out_cur[ENG_MAX_OBJECTS];
static u8  s_eng_res_fresh[ENG_MAX_OBJECTS], s_eng_res_full[ENG_MAX_OBJECTS];
static u32 s_eng_view_surface[ENG_MAX_OBJECTS];   /* a view's surface (eng_surface_view); 0 for the rest */
static u32 s_eng_view_out[ENG_MAX_OBJECTS];       /* the same view of the surface's `out`, once made */
/* The scene's depth target: the one the draws of the title's view that write
 * depth use, and how many did since it last changed or was cleared; how many
 * had gone into the copy kept this frame (ENG_REC_DEPTH_KEEP). A title may
 * clear it between its world and its foreground (Unreal Engine 3 does): the
 * copy the most draws went into is the scene's. Record time. */
static u32 s_eng_zscene, s_eng_zdraws, s_eng_zkept;
static u32 s_eng_present_no;   /* presents so far */
/* The offset of the frame being recorded, in scene pixels (x right, y down:
 * the picture moved by that much); Halton(2, 3) as long as FSR would ask:
 * 8 x (frame / scene)^2 phases. */
static float s_eng_jit_px[2];
static u32 s_eng_jit_index;
/* The last upscaled frame's view, and its present number + 1 (0: none). */
static double s_eng_view_last[16], s_eng_xf_last[8];
static u32 s_eng_view_last_frame;
/* An upscale's numbers, made at record time for its encode: the rows of the
 * motion matrix (x, y, w), the offset in scene pixels and in UV, and whether
 * there is no frame before it to go on from. */
typedef struct { float k[12]; float jit[2]; float jit_uv[2]; u32 rw, rh; int reset; u32 frame; } EngUpInfo;
#define ENG_UP_INFOS 16u
static EngUpInfo s_eng_up_info[ENG_UP_INFOS];
static u32 s_eng_up_next;
/* Encode time: the kept depth (MTL_DEPTH_FORMAT, the depth target's size),
 * the motion (RG16Float, the scene's size), the scaler and its passes. */
static id<MTLTexture> s_eng_zkeep, s_eng_mv;
/* Each surface's own motion (eng_encode_velocity): RGBA32Float at the scene
 * depth's size, and the present number + 1 of the frame it was cleared for. */
static id<MTLTexture> s_eng_om;
static u32 s_eng_om_frame;
/* MetalFX's output: private storage, as it requires; copied into the frame-size
 * image after, which a readback (a grab, the guest's) can read. */
static id<MTLTexture> s_eng_tfx_out;
static id<MTLLibrary> s_eng_up_lib;
static id<MTLRenderPipelineState> s_eng_motion_pso;
static id<MTLRenderPipelineState> s_eng_up_copy_pso;
static MTLPixelFormat s_eng_up_copy_fmt;
#if ENG_HAVE_METALFX
static id<MTLFXTemporalScaler> s_eng_tfx;
#endif
static int s_eng_tfx_failed;   /* MetalFX could not be had: the upscale is a filtered enlargement */
static u32 out_dim(u32 v) { u32 r = (u32)((float)v * s_eng_out_scale + 0.5f); return v && !r ? 1u : r; }


/* RSX_UPSCALE=metalfx asks for it (the key the launcher's Upscaling row sets). */
static int eng_up_wanted(void)
{
    const char* e = getenv("RSX_UPSCALE");
    return e && !strcasecmp(e, "metalfx");
}
/* The scene's fraction of the frame: RSX_UPSCALE_QUALITY as the D3D12
 * engine reads it, quality when unset; never below a third (MetalFX). */
static float eng_up_fraction(void)
{
    const char* e = getenv("RSX_UPSCALE_QUALITY");
    float f = (e && *e) ? rsx_render_fraction() : 1.0f / 1.5f;
    if (f < 1.0f / 3.0f) f = 1.0f / 3.0f;
    return f;
}

static u8  s_eng_obj_mipped[ENG_MAX_OBJECTS];
/* MSAA (RSX_AA=msaa2|msaa4|msaa8): a target drawn by a multisampled pass has
 * a memoryless multisampled twin (eng_ms_twin). s_eng_pass_samples is the
 * pass being encoded. */
static id<MTLTexture> s_eng_twin[ENG_MAX_OBJECTS];
static u8  s_eng_twin_stale[ENG_MAX_OBJECTS];   /* a depth twin behind its target */
static id<MTLTexture> s_eng_stencil_view[ENG_MAX_OBJECTS];   /* a depth target's stencil, for the reload */
static u32 s_eng_pass_samples = 1;
static int s_eng_pass_plane;   /* the pass being encoded has the HDR highlight plane as attachment 1 */
static u32 sc_dim(u32 v) { u32 r = (u32)((float)v * s_eng_scale + 0.5f); return v && !r ? 1u : r; }
/* [x, x+w) in guest pixels -> host pixels, as the two ends rounded, so
 * neighbouring rectangles still meet. */
static u32 sc_pos_f(u32 v, float f);
static void sc_rect_f(float f, u32* x, u32* y, u32* w, u32* h)
{
    const u32 x0 = sc_pos_f(*x, f), y0 = sc_pos_f(*y, f), x1 = sc_pos_f(*x + *w, f), y1 = sc_pos_f(*y + *h, f);
    *x = x0; *y = y0; *w = x1 - x0; *h = y1 - y0;
}
/* RSX_SCALE_MIN=<n> (default 64): a target smaller than n in either
 * dimension stays at the guest's size. Those hold data, not pictures --
 * Drakengard 3's 256x16 colour-grading table is filled texel by texel from
 * WPOS, and drawn at twice the size it came out wrong (whites at 75%), which
 * put olive blotches on every dark surface after tone mapping. Everything
 * else that depends on the scale -- viewports, scissors, clear rectangles,
 * WPOS, depth copies, occlusion counts -- follows the target a pass actually
 * draws into, so such a pass runs exactly as at 1x. */
static u32 s_eng_scale_min = 64;
static void eng_read_scale(void)
{
    const char* e = getenv("RSX_SCALE");
    s_eng_scale = 1.0f;
    if (e && *e) {
        const float f = (float)atof(e);
        if (f >= 0.5f && f <= 8.0f) s_eng_scale = f;
        else fprintf(stderr, "[RSX metal] RSX_SCALE=%s ignored (0.5 to 8)\n", e);
    }
    const char* m = getenv("RSX_SCALE_MIN");
    if (m && *m) s_eng_scale_min = (u32)atoi(m);
    /* MetalFX's temporal upscaler: RSX_SCALE is the frame's size, the scene
     * is drawn at its fraction of it. Chosen at the start; not with HDR. */
    s_eng_out_scale = s_eng_scale;
    if (s_eng_split_want < 0) {
        s_eng_split_want = eng_up_wanted();
        const char* h = getenv("RSX_HDR");
        if (s_eng_split_want && h && (atoi(h) > 0 || !strcasecmp(h, "on") || !strcasecmp(h, "true"))) {
            fprintf(stderr, "[RSX metal] MetalFX's temporal upscaling is off with HDR (RSX_HDR)\n");
            s_eng_split_want = 0;
        }
    }
    s_eng_split = s_eng_split_want;
    g_rsx_motion_on = s_eng_split;   /* each surface's own motion (eng_encode_velocity) */
    if (s_eng_split) {
        s_eng_scale = s_eng_out_scale * eng_up_fraction();
        static float said = -1.0f;
        if (said != s_eng_scale) {
            said = s_eng_scale;
            fprintf(stderr, "[RSX metal] MetalFX temporal upscaling: the scene at %.3g x the guest's size, the frame at %.3g\n",
                    (double)s_eng_scale, (double)s_eng_out_scale);
        }
    }
}
/* Is a target of this guest size drawn at the internal resolution? */
static int eng_scales(u32 w, u32 h)
{
    return s_eng_scale != 1.0f && w >= s_eng_scale_min && h >= s_eng_scale_min;
}
/* v guest pixels at f host pixels each, rounded as sc_pos/sc_dim round. */
static u32 sc_pos_f(u32 v, float f) { return (u32)((float)v * f + 0.5f); }
static void eng_obj_set_guest(u32 handle, u32 gw, u32 gh)
{
    if (!handle || handle > ENG_MAX_OBJECTS) return;
    s_eng_obj_gw[handle - 1] = gw; s_eng_obj_gh[handle - 1] = gh;
}

typedef struct {
    id<MTLRenderPipelineState> pso;
    id<MTLRenderPipelineState> pso_scaled;  /* WPOS divided to guest pixels; nil unless needed */
    id<MTLDepthStencilState>   ds;
    MTLCullMode cull;
    MTLWinding  winding;
    MTLDepthClipMode clip;      /* rs->depth_clamp: encoder state, set per draw */
    /* The descriptor and fragment functions it was built from: a live
     * RSX_SCALE change makes pso_scaled again from ps_wpos (the HLSL, for a
     * program that reads WPOS), and MSAA builds pso_ms -- [scaled][2x, 4x,
     * 8x] -- on first use. */
    char*                        ps_wpos;
    id<MTLFunction>              fs, fs_scaled;
    MTLRenderPipelineDescriptor* pd;
    id<MTLRenderPipelineState>   pso_ms[2][3];
    u8                           zwrite;   /* its draws can write depth or stencil */
    /* For "two sizes": colour attachment 0 written in every channel, blended;
     * depth or stencil tested. */
    u8                           wall0, blend0, ztest;
    /* An HLSL that writes the HDR highlight plane (an override's
     * rsx_hdr_plane, SV_TARGET1): its build with that plane as colour
     * attachment 1 -- [scaled] -- on first use; plane_failed, a build that
     * could not be made. */
    u8                           hdr_plane, plane_failed;
    id<MTLRenderPipelineState>   pso_plane[2];
    /* Object motion ("two sizes"): its draws write depth (dwrite); the
     * vertex program's HLSL, kept while g_rsx_motion_on, and the build that
     * draws it again into the motion target (eng_vel_pso): asked for once,
     * made on a queue of its own, or failed. */
    u8                           dwrite, vel_asked, vel_failed;
    char*                        vs_text;
    id<MTLRenderPipelineState>   vel_pso;
    u64                          vs_h, ps_h;   /* the HLSL hashes (the list's), for RSX_PASS_LABELS */
} EngPipeline;
static EngPipeline s_eng_pipe[ENG_MAX_PIPES];
static u32 s_eng_pipe_count;

/* Compiled MSL functions, keyed on the HLSL the decompilers emitted: one
 * program is translated and compiled once however many pipeline variants
 * reference it. */
typedef struct { u64 hash; id<MTLFunction> fn; } EngFunc;
/* The compiled-pipeline archive and the pipeline list (see "the
 * compiled-pipeline archive" below). */
static NSMutableArray<id<MTLBinaryArchive>>* s_eng_arch_set;   /* every earlier launch's file, lookups only */
static id<MTLBinaryArchive> s_eng_archive;                    /* this launch's, what it compiles */
static char s_eng_arch_dir[1024];
static pthread_mutex_t s_eng_arch_mu = PTHREAD_MUTEX_INITIALIZER;
static u32 s_eng_arch_unsaved, s_eng_arch_added, s_eng_arch_hits, s_eng_arch_files;
static int s_eng_arch_broken;            /* adding failed: stop trying */
static int s_eng_arch_fold;              /* the set is being rebuilt into one file */
static int s_eng_arch_marked;            /* <dir>/launch written: no pipeline built yet */
static int s_eng_warmup_running;         /* the warm-up saves the archive itself, when done */
static int s_eng_arch_saving;            /* a tick's save is on its way (eng_archive_tick) */
static char s_eng_arch_mark[1100];
static FILE* s_eng_list;                 /* pipelines.list, append */
static u64* s_eng_list_known; static u32 s_eng_list_known_n, s_eng_list_known_cap;
static void eng_archive_save(int from_warmup);
static int s_wu_running;   /* the warm-up's, for a port that waits for it (defined with it below) */
static EngFunc s_eng_func[ENG_MAX_FUNCS];
static u32 s_eng_func_count;

typedef struct { u64 key; id<MTLSamplerState> samp; } EngSampler;
static EngSampler s_eng_samp[ENG_MAX_SAMPLERS];
static u32 s_eng_samp_count;

typedef struct { u32 surface, remap, format, view; } EngView;
static EngView s_eng_view[ENG_MAX_VIEWS];
static u32 s_eng_view_count;

typedef enum {
    ENG_REC_DRAW, ENG_REC_CLEAR_COLOR, ENG_REC_CLEAR_DS, ENG_REC_DEPTH_RESOLVE, ENG_REC_COLOR_COPY,
    ENG_REC_CLEAR_DS_RECT,      /* a depth/stencil clear limited to clear_rect */
    ENG_REC_CLEAR_COLOR_RECT,   /* a colour clear limited to clear_rect */
    ENG_REC_DEPTH_COLOR,        /* depth_as_color: a depth target as colour texels */
    /* MetalFX's temporal upscaler ("two sizes" below) */
    ENG_REC_DEPTH_KEEP,         /* the scene's depth (depth) copied, as it stands */
    ENG_REC_RES_TO_OUT,         /* a display buffer (rt[0]) enlarged into its frame-size image (resolve_dst) */
    ENG_REC_UPSCALE             /* the same by MetalFX, from this frame's scene, depth and motion */
} EngRecKind;

typedef struct {
    EngRecKind kind;
    /* The colour targets a draw writes, A first, and how many of them; a
     * colour clear names one, in rt[0]. */
    u32 rt[RSX_BE_MAX_COLOR_TARGETS];
    u32 nrt;
    u32 depth;
    u32 pipeline;
    MTLPrimitiveType topology;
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
    u32   resolve_dst;          /* ENG_REC_DEPTH_RESOLVE / _DEPTH_COLOR target texture */
    u32   resolve_packed;       /* ...into RGBA8 as the D24S8 bytes (eng_depth_pack_fs) */
    u32   vis;                  /* ENG_REC_DRAW: occlusion counter + 1, or 0 */
    u32   vbuf;                 /* ENG_REC_DRAW: a wrapped buffer holding the
                                 * vertices (and indices), or 0: the stage   */
    u32   clear_rect[4];        /* ENG_REC_CLEAR_*_RECT: x, y, w, h         */
    /* Polygon offset in Metal's terms (setDepthBias:slopeScale:clamp:),
     * dynamic encoder state like the stencil reference. */
    float depth_bias, depth_slope;
    u8    view;                 /* ENG_REC_DRAW: a draw of the title's view (g_rsx_view_draw) */
    /* ENG_REC_DRAW, MetalFX's temporal upscaler: the vertex constants the
     * same draw had in the last frame (bind_vs_constants_prev), staged;
     * vsp_bytes 0: none. vsp_frame: the present number it was recorded in. */
    u32   vsp_off, vsp_bytes, vsp_frame;
} EngRecord;

static EngRecord s_eng_rec[ENG_MAX_RECORDS];

/* Occlusion queries: one u64 sample counter per query in a shared buffer
 * that every draw pass names as its visibility result buffer. Counters are
 * handed out round-robin, far more than a frame uses, so one is never
 * reused while the GPU may still be writing it; reports wait for their
 * command buffer and are delivered from its completion handler. */
#define ENG_VIS_SLOTS 16384u
static id<MTLBuffer> s_vis_buf;
static u32 s_vis_next, s_vis_cur;
typedef struct { u32 slot, index; } EngVisReport;
static EngVisReport s_vis_pending[4096];
static u32 s_vis_npending;
static u32 s_eng_rec_count;
static u32 s_eng_dropped;

/* The staging arena IS a shared MTLBuffer: draws write vertices, indices and
 * constants straight into memory the GPU reads, where a submit used to copy
 * the whole arena into a fresh buffer. A committed arena returns to the pool
 * once its command buffer completes; the next submit takes one from there. */
#define ENG_STAGE_POOL 6
static id<MTLBuffer> s_eng_stage_buf;
static u8* s_eng_stage;
static u32 s_eng_stage_used, s_eng_stage_cap;
static u32 s_eng_stage_want = 4u << 20;     /* the largest arena a submit grew to */
static id<MTLBuffer> s_eng_stage_pool[ENG_STAGE_POOL];
static u32 s_eng_stage_npool;
static os_unfair_lock s_eng_stage_lock = OS_UNFAIR_LOCK_INIT;
/* Submits so far, and the submit/offset of the last VS constant block. */
static u32 s_eng_submit_seq;
static u32 s_eng_vs_cb_seq = ~0u, s_eng_vs_cb_off, s_eng_vs_cb_bytes;
static u64 s_eng_vs_cb_sig;    /* the rows the last staged block holds: g_rsx_vs_rows.sig, 0 all */

/* What the bind_* calls have accumulated for the next draw. */
static EngRecord s_eng_pending;

/* The blit and depth-resolve helpers, and their sampler. */
static id<MTLLibrary>             s_eng_helper_lib;
static id<MTLRenderPipelineState> s_eng_zclear_pso;
static id<MTLDepthStencilState>  s_eng_zclear_ds[4];   /* [depth write | stencil << 1] */
static id<MTLRenderPipelineState> s_eng_blit_pso;
static MTLPixelFormat             s_eng_blit_pso_fmt;
static id<MTLRenderPipelineState> s_eng_depth_pso;
static id<MTLRenderPipelineState> s_eng_depth_pack_pso;
/* depth_as_color's passes: [0] A8R8G8B8 bytes into RGBA8, [1] DEPTH16 into R16. */
static id<MTLRenderPipelineState> s_eng_depth_color_pso[2];
static int                        s_eng_depth_color_failed;
static id<MTLSamplerState>        s_eng_point_sampler;
static id<MTLSamplerState>        s_eng_linear_sampler;   /* the present blit, when it resamples */
/* Colour rectangle clears (eng_encode_clear_color_rect): a pipeline per
 * target format. Depth/stencil rectangles use s_eng_zclear_pso. */
#define ENG_CLEAR_PSOS 8
static struct { MTLPixelFormat fmt; id<MTLRenderPipelineState> pso; } s_eng_clear_pso[ENG_CLEAR_PSOS];
static u32 s_eng_clear_pso_count;

/* Post-processing in the present, read once; unset, the present is the plain
 * sample (and gamma) it always was. Anti-aliasing is RSX_AA's (rsx_aa_mode:
 * FXAA and MSAA among its modes, live); SMAA is one more value of it that
 * only this backend reads.
 *   RSX_AA=smaa        SMAA 1x (high preset, luma edges) on the finished
 *                      frame: three passes at the frame's own size, sharper
 *                      than FXAA on text and fine texture detail. Applies
 *                      while rsx_aa_mode() is 0, which it is with this value
 *                      until the settings page picks a mode of its own
 *   PS3_SHARPEN=0..1   contrast-adaptive sharpening (AMD FidelityFX CAS) in
 *                      the present pass; 0 = off, 1 = strongest
 *   PS3_VIBRANCE=-1..1 vibrance: saturation raised most on dull colours, so
 *                      skin and sky do not blow out; negative mutes; 0 = off
 *   PS3_CONTRAST=0.5..1.5  contrast around mid-grey; 1 = off. Both in the
 *                      present pass, before the video out's gamma
 *   PS3_UPSCALE=metalfx  when the window shows the picture larger than the
 *                      frame was drawn, a MetalFX spatial scaler (macOS 13+)
 *                      takes it to that size after the AA, in place of the
 *                      bilinear stretch, and the present pass samples the
 *                      result 1:1. Off with one log line if MetalFX is
 *                      missing or fails. A headless or host-surface target
 *                      is never scaled this way, nor is an HDR present,
 *                      whose highlight plane is compared with the frame's
 *                      own texels.
 * Out of range (-1, and -2 for the vibrance) = not read yet. */
static int   s_eng_smaa = -1;
static float s_eng_sharpen = -1.0f;
static float s_eng_vibrance = -2.0f;
static float s_eng_contrast = -1.0f;
static int   s_eng_upscale = -1;
/* RSX_AA=smaa: its library (third_party/smaa/smaa_msl.h), the three passes'
 * pipelines, the two lookup textures and the per-size targets. */
static id<MTLLibrary>             s_eng_smaa_lib;
static id<MTLRenderPipelineState> s_eng_smaa_edge_pso, s_eng_smaa_weight_pso, s_eng_smaa_blend_pso;
static MTLPixelFormat             s_eng_smaa_blend_fmt;
static id<MTLTexture>             s_eng_smaa_area, s_eng_smaa_search;
static id<MTLTexture>             s_eng_smaa_edges, s_eng_smaa_weights, s_eng_smaa_out;
/* PS3_UPSCALE=metalfx: the scaler (an id<MTLFXSpatialScaler>) and its output,
 * rebuilt when the input or output size or the format changes. */
static id                         s_eng_mfx_scaler;
static id<MTLTexture>             s_eng_mfx_out;

static float eng_sharpen_from(const char* e)
{
    if (!e || !*e) return 0.0f;
    const double v = strtod(e, NULL);
    return !(v > 0.0) ? 0.0f : v > 1.0 ? 1.0f : (float)v;
}
static float eng_vibrance_from(const char* e)
{
    if (!e || !*e) return 0.0f;
    const double v = strtod(e, NULL);
    return !(v == v) ? 0.0f : v < -1.0 ? -1.0f : v > 1.0 ? 1.0f : (float)v;
}
static float eng_contrast_from(const char* e)
{
    if (!e || !*e) return 1.0f;
    const double v = strtod(e, NULL);
    return !(v > 0.0) ? 1.0f : v < 0.5 ? 0.5f : v > 1.5 ? 1.5f : (float)v;
}

/* The present's options, read at its first use. */
static void eng_post_options(void)
{
    if (s_eng_smaa < 0) {
        const char* e = getenv("RSX_AA");
        s_eng_smaa = (e && !strcasecmp(e, "smaa"));
    }
    if (s_eng_sharpen < 0.0f) s_eng_sharpen = eng_sharpen_from(getenv("PS3_SHARPEN"));
    if (s_eng_vibrance < -1.0f) s_eng_vibrance = eng_vibrance_from(getenv("PS3_VIBRANCE"));
    if (s_eng_contrast < 0.0f) s_eng_contrast = eng_contrast_from(getenv("PS3_CONTRAST"));
    if (s_eng_upscale < 0) {
        /* (RSX_UPSCALE=metalfx, the launcher's Upscaling, is MetalFX's
         * temporal upscaler: "two sizes") */
        const char* e = getenv("PS3_UPSCALE");
        s_eng_upscale = (e && !strcasecmp(e, "metalfx"));
        if (e && *e && !s_eng_upscale && strcasecmp(e, "off") && strcmp(e, "0"))
            fprintf(stderr, "[RSX metal] PS3_UPSCALE=%s unknown (metalfx); off\n", e);
    }
    static int logged;
    if (!logged) {
        logged = 1;
        if (s_eng_smaa || s_eng_sharpen > 0.0f || s_eng_vibrance != 0.0f ||
            s_eng_contrast != 1.0f || s_eng_upscale)
            fprintf(stderr, "[RSX metal] present: SMAA %s, sharpen %.2f, vibrance %.2f, contrast %.2f, "
                            "upscale %s\n",
                    s_eng_smaa ? "on" : "off", (double)s_eng_sharpen,
                    (double)s_eng_vibrance, (double)s_eng_contrast, s_eng_upscale ? "MetalFX" : "off");
    }
}

static NSString* const kEngHelperMSL = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct BOut { float4 pos [[position]]; float2 uv; };\n"
"vertex BOut eng_fullscreen_vs(uint vid [[vertex_id]]) {\n"
"    float2 p = float2((vid << 1) & 2, vid & 2);\n"
"    BOut o; o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);\n"
"    o.uv = float2(p.x, 1.0 - p.y);\n"
"    return o;\n"
"}\n"
/* A colour clear limited to a rectangle (eng_encode_clear_color_rect): a
 * full-target triangle under a scissor writing the clear colour. The depth
 * one is eng_zclear_fs below. */
"fragment float4 eng_clear_fs(BOut i [[stage_in]], constant float4& c [[buffer(0)]]) {\n"
"    return c;\n"
"}\n"
"fragment float4 eng_blit_fs(BOut i [[stage_in]],\n"
"                            texture2d<float> src [[texture(0)]],\n"
"                            sampler s [[sampler(0)]]) {\n"
"    return src.sample(s, i.uv);\n"
"}\n"
/* The present: optional contrast-adaptive sharpening (AMD FidelityFX CAS,
 * the non-scaling form: a cross whose negative weight grows where the 3x3
 * neighbourhood has headroom), at the source's texel spacing, then vibrance
 * and contrast (eng_grade), then the video out's gamma. sharp = 0, vib = 0
 * and con = 1 are the plain sample. */
"struct PresentP { float gamma; float sharp; float2 px; float vib; float con; float2 pad; };\n"
"static float3 eng_cas(texture2d<float> src, sampler s, float2 uv, float2 d, float sharp, float3 c) {\n"
"    float3 a  = saturate(src.sample(s, uv + float2(-d.x, -d.y)).rgb);\n"
"    float3 b  = saturate(src.sample(s, uv + float2( 0.0, -d.y)).rgb);\n"
"    float3 cc = saturate(src.sample(s, uv + float2( d.x, -d.y)).rgb);\n"
"    float3 l  = saturate(src.sample(s, uv + float2(-d.x,  0.0)).rgb);\n"
"    float3 e  = saturate(c);\n"
"    float3 r  = saturate(src.sample(s, uv + float2( d.x,  0.0)).rgb);\n"
"    float3 g  = saturate(src.sample(s, uv + float2(-d.x,  d.y)).rgb);\n"
"    float3 h  = saturate(src.sample(s, uv + float2( 0.0,  d.y)).rgb);\n"
"    float3 k  = saturate(src.sample(s, uv + float2( d.x,  d.y)).rgb);\n"
"    float3 mn = min(min(min(l, e), min(r, b)), h);\n"
"    mn += min(mn, min(min(a, cc), min(g, k)));\n"
"    float3 mx = max(max(max(l, e), max(r, b)), h);\n"
"    mx += max(mx, max(max(a, cc), max(g, k)));\n"
"    float3 amp = sqrt(saturate(min(mn, 2.0 - mx) / max(mx, 1e-5)));\n"
"    float3 w = amp * (-1.0 / mix(8.0, 5.0, saturate(sharp)));\n"
"    return saturate((b * w + l * w + r * w + h * w + e) / (1.0 + 4.0 * w));\n"
"}\n"
/* Vibrance: a saturation change scaled by how unsaturated the pixel already
 * is (max - min of its channels), so grey and dull colours move most and a
 * saturated one hardly at all. Contrast pivots on mid-grey. vib = 0 and
 * con = 1 leave the colour as it came. */
"static float3 eng_grade(float3 c, float vib, float con) {\n"
"    if (vib != 0.0) {\n"
"        float y = dot(c, float3(0.299, 0.587, 0.114));\n"
"        float sat = max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b));\n"
"        c = saturate(mix(float3(y), c, 1.0 + vib * (1.0 - sat)));\n"
"    }\n"
"    if (con != 1.0) c = saturate((c - 0.5) * con + 0.5);\n"
"    return c;\n"
"}\n"
"fragment float4 eng_present_fs(BOut i [[stage_in]],\n"
"                               texture2d<float> src [[texture(0)]],\n"
"                               sampler s [[sampler(0)]],\n"
"                               constant PresentP& p [[buffer(0)]]) {\n"
"    float4 c = src.sample(s, i.uv);\n"
"    if (p.sharp > 0.0) c.rgb = eng_cas(src, s, i.uv, p.px, p.sharp, c.rgb);\n"
"    c.rgb = eng_grade(c.rgb, p.vib, p.con);\n"
"    if (p.gamma != 1.0) c.rgb = pow(max(c.rgb, 0.0), float3(p.gamma));\n"
"    return c;\n"
"}\n"
"/* Depth copies are texel for texel from the top-left corner: a copy smaller\n"
" * than its depth target is the region the title's texture covers. */\n"
"fragment float eng_depth_fs(BOut i [[stage_in]],\n"
"                            depth2d<float> src [[texture(0)]],\n"
"                            sampler s [[sampler(0)]]) {\n"
"    return src.read(uint2(i.pos.xy));\n"
"}\n"
"/* A scissored depth clear: the clear value as the fragment's depth. */\n"
"struct ZOut { float d [[depth(any)]]; };\n"
"fragment ZOut eng_zclear_fs(BOut i [[stage_in]], constant float& z [[buffer(0)]]) {\n"
"    ZOut o; o.d = z; return o;\n"
"}\n"
"/* The depth as the RSX's D24S8 word reads through an A8R8G8B8 texture:\n"
" * A = depth[23:16], R = depth[15:8], G = depth[7:0], B = stencil (0). */\n"
"fragment float4 eng_depth_pack_fs(BOut i [[stage_in]],\n"
"                                 depth2d<float> src [[texture(0)]],\n"
"                                 sampler s [[sampler(0)]]) {\n"
"    uint v = uint(clamp(src.read(uint2(i.pos.xy)), 0.0, 1.0) * 16777215.0 + 0.5);\n"
"    return float4(float((v >> 8) & 255u), float(v & 255u), 0.0, float((v >> 16) & 255u)) / 255.0;\n"
"}\n"
"/* The present blit scaling down (an internal resolution above the window's,\n"
" * the Resolution setting's supersampling): the taps averaged over each window\n"
" * pixel's footprint -- an exact box at 2x and 3x -- instead of one bilinear\n"
" * tap. As rsx_present_passes.h's ps_blit_area. */\n"
"fragment float4 eng_blit_area_fs(BOut i [[stage_in]],\n"
"                                 texture2d<float> src [[texture(0)]],\n"
"                                 sampler s [[sampler(0)]],\n"
"                                 constant PresentP& p [[buffer(0)]]) {\n"
"    float2 sz = float2(src.get_width(), src.get_height());\n"
"    float2 d = float2(dfdx(i.uv.x), dfdy(i.uv.y));\n"
"    float2 fp = abs(d) * sz;\n"
"    float4 c;\n"
"    if (fp.x <= 1.25 && fp.y <= 1.25) {\n"
"        c = src.sample(s, i.uv, level(0));\n"
"    } else {\n"
"        int nx = clamp(int(ceil(fp.x - 0.01)), 1, 4), ny = clamp(int(ceil(fp.y - 0.01)), 1, 4);\n"
"        float4 acc = 0.0;\n"
"        for (int y = 0; y < ny; y++)\n"
"            for (int x = 0; x < nx; x++)\n"
"                acc += src.sample(s, i.uv + (float2(x + 0.5, y + 0.5) / float2(nx, ny) - 0.5) * d, level(0));\n"
"        c = acc / float(nx * ny);\n"
"    }\n"
"    c.rgb = eng_grade(c.rgb, p.vib, p.con);\n"
"    if (p.gamma != 1.0) c.rgb = pow(max(c.rgb, 0.0), float3(p.gamma));\n"
"    return c;\n"
"}\n"
"/* The present in HDR (RSX_HDR, the layer in EDR), as rsx_present_passes.h's\n"
" * ps_blit_area_hdr: each tap decoded to linear light, averaged over the window\n"
" * pixel's footprint as the area blit does, scaled to the paper white and\n"
" * rolled off towards the peak. In EDR units, 1.0 the system's SDR white:\n"
" * hdr = (paper white, peak, the sRGB curve instead of a 2.2 power, the plane:\n"
" * 0 none, 1 highlights, 2 the debug view); hdr2.y the video out's gamma,\n"
" * hdr2.z sharpening, hdr2.x vibrance and hdr2.w contrast (eng_grade: 0 and 1\n"
" * leave the colour alone), px a source texel, hue RSX_HDR_HUE. The highlight\n"
" * plane (texture 1, the frame's size) is the packed one the other engines\n"
" * have: x the composite's HDR colour as RGB9E5, y the 8-bit colour it wrote\n"
" * to the frame, bit 24 set. A texel whose frame colour is still that, within\n"
" * a few levels, is the plane's colour, keeping hue of its own hue: 1 all of\n"
" * it, 0 the frame texel's colour at the plane's luminance. Texels are\n"
" * resolved one by one, as there: scaling down, the taps of each window\n"
" * pixel's footprint; otherwise the four around the sample, whose difference\n"
" * from the SDR picture is added to the filtered, sharpened sample. The\n"
" * gamma and the grade go on before the test, as a difference the plane's\n"
" * colour takes on too. The debug view (hdr.w = 2): the frame dimmed where\n"
" * the plane has nothing, purple where something was drawn over it, blue,\n"
" * green, yellow and orange above 1, 2, 4 and 8 times white, red near the\n"
" * peak, all within SDR's range. */\n"
"struct HdrP { float4 hdr; float4 hdr2; float2 px; float hue; };\n"
"static float3 hdr_decode(float3 c, float srgb) {\n"
"    c = saturate(c);\n"
"    if (srgb > 0.5) return select(pow((c + 0.055) / 1.055, float3(2.4)), c / 12.92, c <= 0.04045);\n"
"    return pow(c, float3(2.2));\n"
"}\n"
"static float3 hdr_sdr(float3 e, constant HdrP& p) {\n"
"    e = saturate(e);\n"
"    e = eng_grade(e, p.hdr2.x, p.hdr2.w);\n"
"    if (p.hdr2.y != 1.0) e = pow(e, float3(p.hdr2.y));\n"
"    return hdr_decode(e, p.hdr.z);\n"
"}\n"
"static float hdr_luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }\n"
"static float3 hdr_resolve(float3 sm, float3 lin, texture2d<uint> plane, uint2 t, constant HdrP& p) {\n"
"    sm = saturate(sm);\n"
"    uint2 q = plane.read(t).xy;\n"
"    float3 f = float3(q.y & 255u, (q.y >> 8) & 255u, (q.y >> 16) & 255u);\n"
"    float3 dd = abs(sm * 255.0 - f);\n"
"    bool written = (q.y >> 24) != 0u;\n"
"    float w = max(p.hdr.x, 1e-3);\n"
"    if (!written || max(max(dd.x, dd.y), dd.z) > 3.5) {\n"
"        if (p.hdr.w > 1.5) return (written ? float3(0.3, 0.0, 0.3) : lin * 0.3) / w;\n"
"        return lin;\n"
"    }\n"
"    float3 h = float3(q.x & 511u, (q.x >> 9) & 511u, (q.x >> 18) & 511u) * exp2(float(q.x >> 27) - 24.0);\n"
"    h += lin - pow(sm, float3(2.2));\n"
"    float yl = hdr_luma(lin);\n"
"    float3 native = yl > 1e-5 ? lin * (hdr_luma(h) / yl) : h;\n"
"    h = max(mix(native, h, p.hue), 0.0);\n"
"    if (p.hdr.w > 1.5) {\n"
"        float r = max(max(h.r, h.g), h.b);\n"
"        float3 c = lin * 0.3;\n"
"        if (r > 1.02) c = float3(0.0, 0.0, 1.0);\n"
"        if (r > 2.0) c = float3(0.0, 1.0, 0.0);\n"
"        if (r > 4.0) c = float3(1.0, 1.0, 0.0);\n"
"        if (r > 8.0) c = float3(1.0, 0.5, 0.0);\n"
"        if (r * p.hdr.x > 0.9 * p.hdr.y) c = float3(1.0, 0.0, 0.0);\n"
"        return c / w;\n"
"    }\n"
"    return h;\n"
"}\n"
"/* One texel resolved against the plane: its colour, or (diff) how far that\n"
" * is from its SDR colour. */\n"
"static float3 hdr_texel(texture2d<float> src, texture2d<uint> plane, int2 t, int2 last,\n"
"                        constant HdrP& p, bool diff) {\n"
"    t = clamp(t, int2(0), last);\n"
"    float3 c = src.read(uint2(t)).rgb;\n"
"    float3 l = hdr_sdr(c, p);\n"
"    float3 r = hdr_resolve(c, l, plane, uint2(t), p);\n"
"    return diff ? r - l : r;\n"
"}\n"
"fragment float4 eng_present_hdr_fs(BOut i [[stage_in]],\n"
"                                   texture2d<float> src [[texture(0)]],\n"
"                                   texture2d<uint> plane [[texture(1)]],\n"
"                                   sampler s [[sampler(0)]],\n"
"                                   constant HdrP& p [[buffer(0)]]) {\n"
"    float2 sz = float2(src.get_width(), src.get_height());\n"
"    int2 last = int2(src.get_width(), src.get_height()) - 1;\n"
"    float2 d = float2(dfdx(i.uv.x), dfdy(i.uv.y));\n"
"    float2 fp = abs(d) * sz;\n"
"    bool pl = p.hdr.w > 0.5, dbg = p.hdr.w > 1.5;\n"
"    float3 lin;\n"
"    if (fp.x <= 1.25 && fp.y <= 1.25) {\n"
"        float3 c = src.sample(s, i.uv, level(0)).rgb;\n"
"        float3 e = p.hdr2.z > 0.0 ? eng_cas(src, s, i.uv, p.px, p.hdr2.z, c) : c;\n"
"        lin = hdr_sdr(e, p);\n"
"        if (pl) {\n"
"            float2 q = i.uv * sz - 0.5;\n"
"            float2 r = round(q);\n"
"            float3 v;\n"
"            if (abs(q.x - r.x) < 0.002 && abs(q.y - r.y) < 0.002) v = hdr_texel(src, plane, int2(r), last, p, !dbg);\n"
"            else {\n"
"                int2 t = int2(floor(q));\n"
"                float2 f = q - floor(q);\n"
"                float3 a = hdr_texel(src, plane, t, last, p, !dbg), b = hdr_texel(src, plane, t + int2(1, 0), last, p, !dbg);\n"
"                float3 g = hdr_texel(src, plane, t + int2(0, 1), last, p, !dbg), h = hdr_texel(src, plane, t + int2(1, 1), last, p, !dbg);\n"
"                v = mix(mix(a, b, f.x), mix(g, h, f.x), f.y);\n"
"            }\n"
"            lin = dbg ? v : max(lin + v, 0.0);\n"
"        }\n"
"    } else {\n"
"        int nx = clamp(int(ceil(fp.x - 0.01)), 1, 4), ny = clamp(int(ceil(fp.y - 0.01)), 1, 4);\n"
"        float3 acc = 0.0;\n"
"        for (int y = 0; y < ny; y++)\n"
"            for (int x = 0; x < nx; x++) {\n"
"                float2 uv = i.uv + (float2(x + 0.5, y + 0.5) / float2(nx, ny) - 0.5) * d;\n"
"                acc += pl ? hdr_texel(src, plane, int2(floor(uv * sz)), last, p, false)\n"
"                          : hdr_sdr(src.sample(s, uv, level(0)).rgb, p);\n"
"            }\n"
"        lin = acc / float(nx * ny);\n"
"    }\n"
"    float3 o = lin * p.hdr.x;\n"
"    if (p.hdr.w < 1.5) {\n"
"        float knee = max(p.hdr.x, 0.5 * p.hdr.y), room = max(p.hdr.y - knee, 1e-3);\n"
"        float m = max(max(o.r, o.g), o.b);\n"
"        if (m > knee) o *= (knee + room * (1.0 - exp(-(m - knee) / room))) / m;\n"
"    }\n"
"    return float4(o, 1.0);\n"
"}\n"
"/* FXAA on the finished frame (RSX_AA=fxaa), as rsx_present_passes.h's\n"
" * ps_fxaa: luma contrast decides whether a pixel is on an edge; the edge's\n"
" * direction and both its ends are searched for; the pixel is re-sampled\n"
" * across the edge by how far it sits from the nearer end, and blended for\n"
" * sub-pixel aliasing (Lottes, 2009). */\n"
"static float fxaa_luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
"static float fxaa_l(texture2d<float> t, sampler s, float2 uv) { return fxaa_luma(t.sample(s, uv, level(0)).rgb); }\n"
"fragment float4 eng_fxaa_fs(BOut i [[stage_in]],\n"
"                            texture2d<float> src [[texture(0)]],\n"
"                            sampler s [[sampler(0)]]) {\n"
"    float2 rcp = 1.0 / float2(src.get_width(), src.get_height());\n"
"    float2 uv = i.uv;\n"
"    float4 rgbM = src.sample(s, uv, level(0));\n"
"    float lM = fxaa_luma(rgbM.rgb);\n"
"    float lN = fxaa_l(src, s, uv + float2(0, -rcp.y)), lS = fxaa_l(src, s, uv + float2(0, rcp.y));\n"
"    float lW = fxaa_l(src, s, uv + float2(-rcp.x, 0)), lE = fxaa_l(src, s, uv + float2(rcp.x, 0));\n"
"    float lMax = max(max(max(lN, lS), max(lW, lE)), lM);\n"
"    float lMin = min(min(min(lN, lS), min(lW, lE)), lM);\n"
"    float range = lMax - lMin;\n"
"    if (range < max(0.0312, lMax * 0.125)) return float4(rgbM.rgb, 1.0);\n"
"    float lNW = fxaa_l(src, s, uv - rcp), lSE = fxaa_l(src, s, uv + rcp);\n"
"    float lNE = fxaa_l(src, s, uv + float2(rcp.x, -rcp.y)), lSW = fxaa_l(src, s, uv + float2(-rcp.x, rcp.y));\n"
"    float lNS = lN + lS, lWE = lW + lE;\n"
"    float sub = saturate(abs((2.0 * (lNS + lWE) + lNW + lNE + lSW + lSE) / 12.0 - lM) / range);\n"
"    sub = (-2.0 * sub + 3.0) * sub * sub;\n"
"    float subpix = sub * sub * 0.75;\n"
"    float edgeH = abs(-2.0 * lW + lNW + lSW) + 2.0 * abs(-2.0 * lM + lNS) + abs(-2.0 * lE + lNE + lSE);\n"
"    float edgeV = abs(-2.0 * lN + lNW + lNE) + 2.0 * abs(-2.0 * lM + lWE) + abs(-2.0 * lS + lSW + lSE);\n"
"    bool horz = edgeH >= edgeV;\n"
"    float l1 = horz ? lN : lW, l2 = horz ? lS : lE;\n"
"    float g1 = l1 - lM, g2 = l2 - lM;\n"
"    bool pairN = abs(g1) >= abs(g2);\n"
"    float grad = max(abs(g1), abs(g2));\n"
"    float stepL = horz ? rcp.y : rcp.x;\n"
"    if (pairN) stepL = -stepL;\n"
"    float lAvg = 0.5 * ((pairN ? l1 : l2) + lM);\n"
"    float2 posB = uv;\n"
"    if (horz) posB.y += stepL * 0.5; else posB.x += stepL * 0.5;\n"
"    float2 off = horz ? float2(rcp.x, 0) : float2(0, rcp.y);\n"
"    float2 posN = posB - off, posP = posB + off;\n"
"    float gs = grad * 0.25;\n"
"    float eN = fxaa_l(src, s, posN) - lAvg, eP = fxaa_l(src, s, posP) - lAvg;\n"
"    bool dN = abs(eN) >= gs, dP = abs(eP) >= gs;\n"
"    const float q[11] = { 1.5, 2.0, 2.0, 2.0, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0, 8.0 };\n"
"    for (int k = 0; k < 11 && !(dN && dP); k++) {\n"
"        if (!dN) { posN -= off * q[k]; eN = fxaa_l(src, s, posN) - lAvg; dN = abs(eN) >= gs; }\n"
"        if (!dP) { posP += off * q[k]; eP = fxaa_l(src, s, posP) - lAvg; dP = abs(eP) >= gs; }\n"
"    }\n"
"    float distN = horz ? uv.x - posN.x : uv.y - posN.y;\n"
"    float distP = horz ? posP.x - uv.x : posP.y - uv.y;\n"
"    bool nearN = distN < distP;\n"
"    float eEnd = nearN ? eN : eP;\n"
"    bool good = (eEnd < 0.0) != ((lM - lAvg) < 0.0);\n"
"    float px = good ? 0.5 - min(distN, distP) / (distN + distP) : 0.0;\n"
"    px = max(px, subpix);\n"
"    float2 fuv = uv;\n"
"    if (horz) fuv.y += px * stepL; else fuv.x += px * stepL;\n"
"    return float4(src.sample(s, fuv, level(0)).rgb, 1.0);\n"
"}\n";

/* depth_as_color's passes. Their own library: they need 64-bit integers, and
 * a device that cannot build it loses only this path, not the helpers above.
 * The value is round(d * (2^bits - 1)) taken exactly, as the engine's
 * double-precision store takes it: d = m * 2^-s with a 24-bit m, so
 * d * (2^bits - 1) = (m * 2^bits - m) * 2^-s, rounded by adding half and
 * shifting. R16 unorm holds v / 0xFFFF back as v: the float quotient is off by
 * far less than half a step. */
static const char* kEngDepthColorMSL =
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct AOut { float4 pos [[position]]; };\n"
"vertex AOut eng_depth_color_vs(uint vid [[vertex_id]]) {\n"
"    float2 p = float2((vid << 1) & 2, vid & 2);\n"
"    AOut o; o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);\n"
"    return o;\n"
"}\n"
"static uint eng_depth_round(float d, uint bits) {\n"
"    if (d >= 1.0) return (1u << bits) - 1u;\n"
"    if (!(d > 0.0)) return 0u;\n"
"    const uint b = as_type<uint>(d);\n"
"    const uint e = (b >> 23) & 0xFFu;\n"
"    const ulong m = (ulong)((b & 0x7FFFFFu) | (e ? 0x800000u : 0u));\n"
"    const uint s = 150u - max(e, 1u);\n"
"    return s < 64u ? (uint)(((m << bits) - m + (1ul << (s - 1u))) >> s) : 0u;\n"
"}\n"
"fragment float4 eng_depth_argb_fs(AOut i [[stage_in]],\n"
"                                  depth2d<float> src [[texture(0)]]) {\n"
"    const uint v = eng_depth_round(src.read(uint2(i.pos.xy)), 24u);\n"
"    return float4(float((v >> 8) & 0xFFu), float(v & 0xFFu), 0.0, float(v >> 16)) / 255.0;\n"
"}\n"
"fragment float4 eng_depth_d16_fs(AOut i [[stage_in]],\n"
"                                 depth2d<float> src [[texture(0)]]) {\n"
"    return float4(float(eng_depth_round(src.read(uint2(i.pos.xy)), 16u)) / 65535.0, 0.0, 0.0, 1.0);\n"
"}\n";

static u32 eng_obj_add(id<MTLTexture> t)
{
    if (!t) return 0;
    u32 slot;
    if (s_eng_obj_free_count) {
        slot = s_eng_obj_free[--s_eng_obj_free_count];
    } else {
        if (s_eng_obj_count >= ENG_MAX_OBJECTS) {
            /* Every texture, target and snapshot the engine creates from here
             * on fails. Say so: silently, it looked like missing textures and
             * green movies minutes into a session. */
            static unsigned long n = 0;
            if (n++ % 10000 == 0)
                fprintf(stderr, "[rsx engine/metal] object table full (%u live, %u retired-pending): texture creation FAILS (#%lu)\n",
                        s_eng_obj_count, s_eng_obj_count - s_eng_obj_free_count, n);
            return 0;
        }
        slot = s_eng_obj_count++;
    }
    s_eng_obj[slot] = t;
    s_eng_obj_gw[slot] = s_eng_obj_gh[slot] = 0;   /* a scaled creator sets them */
    s_eng_tgt_gw[slot] = s_eng_tgt_gh[slot] = 0;   /* a target creator sets them */
    s_eng_obj_mipped[slot] = 0;
    s_eng_twin[slot] = nil;
    s_eng_stencil_view[slot] = nil;
    return slot + 1;
}

static id<MTLTexture> eng_obj(u32 handle)
{
    return (handle && handle <= s_eng_obj_count) ? s_eng_obj[handle - 1] : nil;
}

/* Host pixels per guest pixel of an object: the internal scale for a scaled
 * target or snapshot, 1 for everything at the guest's size. */
static float eng_obj_fx(u32 handle)
{
    id<MTLTexture> t = eng_obj(handle);
    const u32 gw = (handle && handle <= ENG_MAX_OBJECTS) ? s_eng_obj_gw[handle - 1] : 0;
    return (t && gw) ? (float)[t width] / (float)gw : 1.0f;
}

/* Recorded commands resolve numeric handles during encoding. Do not recycle
 * a released slot until those commands have acquired their Metal resources.
 * Submitted command buffers retain the objects for the GPU's remaining work. */
static void eng_collect_retired_objects(void)
{
    if (s_eng_rec_count) return;
    for (u32 i = 0; i < s_eng_obj_count; ++i) {
        if (!s_eng_obj_retired[i]) continue;
        s_eng_obj_retired[i] = 0;
        s_eng_obj[i] = nil;
        s_eng_obj_free[s_eng_obj_free_count++] = i;
    }
}

/* Buffers the engine keeps across frames (buffer_wrap), by handle, recycled
 * like objects: a released slot is reused only once encoding has resolved
 * every record that names it. The memory is the engine's, handed over. */
#define ENG_MAX_BUFS 16384
static id<MTLBuffer> s_eng_buf[ENG_MAX_BUFS];
static u32 s_eng_buf_count, s_eng_buf_free[ENG_MAX_BUFS], s_eng_buf_free_count;
static u8 s_eng_buf_retired[ENG_MAX_BUFS];

static id<MTLBuffer> eng_buf(u32 h)
{
    return (h && h <= s_eng_buf_count) ? s_eng_buf[h - 1] : nil;
}

static void eng_collect_retired_buffers(void)
{
    if (s_eng_rec_count) return;
    for (u32 i = 0; i < s_eng_buf_count; ++i) {
        if (!s_eng_buf_retired[i]) continue;
        s_eng_buf_retired[i] = 0;
        s_eng_buf[i] = nil;          /* the deallocator frees the memory once
                                      * the last command buffer lets go */
        s_eng_buf_free[s_eng_buf_free_count++] = i;
    }
}

static u32 eng_buffer_wrap(void* user, void* data, u32 bytes)
{
    (void)user;
    if (!s_dev || !data || !bytes) return 0;
    u32 slot;
    if (s_eng_buf_free_count) slot = s_eng_buf_free[s_eng_buf_free_count - 1];
    else if (s_eng_buf_count < ENG_MAX_BUFS) slot = s_eng_buf_count;
    else return 0;
    id<MTLBuffer> b = [s_dev newBufferWithBytesNoCopy:data length:bytes
                                              options:MTLResourceStorageModeShared
                                          deallocator:^(void* p, NSUInteger n) { (void)n; free(p); }];
    if (!b) return 0;
    if (s_eng_buf_free_count) s_eng_buf_free_count--; else s_eng_buf_count++;
    s_eng_buf[slot] = b;
    return slot + 1;
}

static void eng_buffer_release(void* user, u32 h)
{
    (void)user;
    if (!h || h > s_eng_buf_count || !s_eng_buf[h - 1] || s_eng_buf_retired[h - 1]) return;
    s_eng_buf_retired[h - 1] = 1;
    eng_collect_retired_buffers();
}

static void eng_split_release(u32 handle);   /* "two sizes" */
static struct { u32 surface, snap; } s_snapshots[32];
static u32 s_snapshot_count;

static void eng_obj_release(void* user, u32 handle)
{
    (void)user;
    if (!handle || handle > s_eng_obj_count || !s_eng_obj[handle - 1] ||
        s_eng_obj_retired[handle - 1]) return;
    s_eng_obj_retired[handle - 1] = 1;
    eng_split_release(handle);   /* its frame-size image ("two sizes") */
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
    for (u32 i = 0; i < s_eng_view_count; i++)
        if (s_eng_view[i].surface == handle) {
            eng_obj_release(NULL, s_eng_view[i].view);
            s_eng_view[i] = s_eng_view[--s_eng_view_count];
            i--;
        }
    eng_collect_retired_objects();
}

static MTLPixelFormat eng_pixel_format(rsx_be_format f)
{
    switch (f) {
    case RSX_BE_FMT_R8:              return MTLPixelFormatR8Unorm;
    case RSX_BE_FMT_R8G8:            return MTLPixelFormatRG8Unorm;
    case RSX_BE_FMT_R8G8B8A8:        return MTLPixelFormatRGBA8Unorm;
    case RSX_BE_FMT_BC1:             return MTLPixelFormatBC1_RGBA;
    case RSX_BE_FMT_BC2:             return MTLPixelFormatBC2_RGBA;
    case RSX_BE_FMT_BC3:             return MTLPixelFormatBC3_RGBA;
    case RSX_BE_FMT_R16:             return MTLPixelFormatR16Unorm;
    case RSX_BE_FMT_R16G16:          return MTLPixelFormatRG16Unorm;
    case RSX_BE_FMT_R16G16F:         return MTLPixelFormatRG16Float;
    case RSX_BE_FMT_R16G16B16A16F:   return MTLPixelFormatRGBA16Float;
    case RSX_BE_FMT_R32F:            return MTLPixelFormatR32Float;
    case RSX_BE_FMT_R32G32B32A32F:   return MTLPixelFormatRGBA32Float;
    default:                         return MTLPixelFormatR8Unorm;
    }
}

/* ---- staging ------------------------------------------------------------- */

static void eng_encode_and_commit(id<MTLTexture> present_dst);
static void eng_commit_async(void);
static id<MTLCommandBuffer> s_eng_last_async_cb;
static void eng_flush_recorded(void);

/* A committed arena, back from the GPU. */
static void eng_stage_release(id<MTLBuffer> b)
{
    os_unfair_lock_lock(&s_eng_stage_lock);
    if (s_eng_stage_npool < ENG_STAGE_POOL) s_eng_stage_pool[s_eng_stage_npool++] = b;
    os_unfair_lock_unlock(&s_eng_stage_lock);
}

static int eng_stage_reserve(u32 bytes, u32* out_off)
{
    if (bytes > ENG_STAGE_MAX - ENG_ALIGN) return 0;   /* fits no arena */
    const u32 start = (s_eng_stage_used + ENG_ALIGN - 1u) & ~(ENG_ALIGN - 1u);
    if ((u64)start + bytes > ENG_STAGE_MAX) {
        /* Submit and wait rather than drop the rest of the frame; everything
         * already recorded has been encoded, so the arena is free again. */
        eng_flush_recorded();
        return eng_stage_reserve(bytes, out_off);
    }
    /* Both arena paths below run in a pool of their own: the caller is the
     * FIFO walker, a PPU host thread with no autorelease pool, and the
     * driver's -contents autoreleases the buffer. Without the pool that
     * reference stays until the thread exits, so every arena let go here or
     * dropped by a full pool at completion stays allocated: a retail title
     * leaked 4 MB per such commit, some GB a minute, until the Mac ran out of
     * memory. */
    if (!s_eng_stage_buf) {
        @autoreleasepool {
            /* A fresh submit: a pooled arena, when one is free and big enough. */
            id<MTLBuffer> b = nil;
            os_unfair_lock_lock(&s_eng_stage_lock);
            while (s_eng_stage_npool && !b) {
                b = s_eng_stage_pool[--s_eng_stage_npool];
                s_eng_stage_pool[s_eng_stage_npool] = nil;
                if ([b length] < s_eng_stage_want) b = nil;
            }
            os_unfair_lock_unlock(&s_eng_stage_lock);
            if (!b) b = [s_dev newBufferWithLength:s_eng_stage_want
                                           options:MTLResourceStorageModeShared];
            if (!b) return 0;
            s_eng_stage_buf = b;
            s_eng_stage = (u8*)[b contents];
            s_eng_stage_cap = (u32)[b length];
        }
    }
    if (start + bytes > s_eng_stage_cap) {
        /* Grow: nothing has been committed from this arena yet, so the
         * bytes staged so far move over and the old buffer is simply let go. */
        u32 cap = s_eng_stage_cap ? s_eng_stage_cap : (4u << 20);
        while (start + bytes > cap) cap *= 2u;
        @autoreleasepool {
            id<MTLBuffer> n = [s_dev newBufferWithLength:cap
                                                 options:MTLResourceStorageModeShared];
            if (!n) return 0;
            if (s_eng_stage_used) memcpy([n contents], s_eng_stage, s_eng_stage_used);
            s_eng_stage_buf = n;
            s_eng_stage = (u8*)[n contents];
            s_eng_stage_cap = cap;
            if (cap > s_eng_stage_want) s_eng_stage_want = cap;
        }
    }
    *out_off = start;
    s_eng_stage_used = start + bytes;
    return 1;
}

static int eng_stage_copy(const void* src, u32 bytes, u32* out_off)
{
    if (!bytes) { *out_off = 0; return 1; }
    if (!eng_stage_reserve(bytes, out_off)) return 0;
    memcpy(s_eng_stage + *out_off, src, bytes);
    return 1;
}

/* Submit what has been recorded so far, mid-frame, and go on recording: the
 * arena or the record array is full. The bound constants were staged in the
 * arena the commit hands off, so they are staged again in the next one;
 * without that the next draw read whatever the new arena held at their old
 * offsets. */
static void eng_flush_recorded(void)
{
    EngRecord* p = &s_eng_pending;
    const int keep_vs = p->vs_cb_bytes && s_eng_stage &&
                        (u64)p->vs_cb_off + p->vs_cb_bytes <= s_eng_stage_used;
    const int keep_ps = p->ps_cb_bytes && s_eng_stage &&
                        (u64)p->ps_cb_off + p->ps_cb_bytes <= s_eng_stage_used;
    const int keep_vsp = p->vsp_bytes && s_eng_stage &&
                         (u64)p->vsp_off + p->vsp_bytes <= s_eng_stage_used;
    const u32 vs_bytes = keep_vs ? p->vs_cb_bytes : 0;
    const u32 ps_bytes = keep_ps ? p->ps_cb_bytes : 0;
    const u32 vsp_bytes = keep_vsp ? p->vsp_bytes : 0;
    u8* keep = (vs_bytes || ps_bytes || vsp_bytes) ? malloc((size_t)vs_bytes + ps_bytes + vsp_bytes) : NULL;
    if (keep) {
        memcpy(keep, s_eng_stage + p->vs_cb_off, vs_bytes);
        memcpy(keep + vs_bytes, s_eng_stage + p->ps_cb_off, ps_bytes);
        memcpy(keep + vs_bytes + ps_bytes, s_eng_stage + p->vsp_off, vsp_bytes);
    }
    eng_encode_and_commit(nil);
    /* Unrestorable constants are unbound rather than left pointing into
     * the next arena. */
    if (!keep || !eng_stage_copy(keep, vs_bytes, &p->vs_cb_off)) p->vs_cb_bytes = 0;
    if (!keep || !eng_stage_copy(keep + vs_bytes, ps_bytes, &p->ps_cb_off)) p->ps_cb_bytes = 0;
    if (!keep || !eng_stage_copy(keep + vs_bytes + ps_bytes, vsp_bytes, &p->vsp_off)) p->vsp_bytes = 0;
    free(keep);
}

/* Room for one more record: a full array is submitted (eng_flush_recorded)
 * rather than the rest of the frame dropped. */
static int eng_record_room(void)
{
    if (s_eng_rec_count < ENG_MAX_RECORDS) return 1;
    { static int n = 0; if (PS3_LOG_FIRST(n, 4))
        fprintf(stderr, "[rsx engine/metal] %d records in one submission: submitting mid-frame\n",
                ENG_MAX_RECORDS); }
    eng_flush_recorded();
    if (s_eng_rec_count < ENG_MAX_RECORDS) return 1;
    s_eng_dropped++;   /* the commit failed and kept the records */
    return 0;
}

/* ---- lifecycle ----------------------------------------------------------- */

static int eng_init(void* user, u32 width, u32 height)
{
    (void)user; (void)width; (void)height;
    if (!s_dev) return -1;
    NSError* err = nil;
    s_eng_helper_lib = [s_dev newLibraryWithSource:kEngHelperMSL options:nil error:&err];
    if (!s_eng_helper_lib) {
        fprintf(stderr, "[rsx engine/metal] helper shader compile failed: %s\n",
                [[err localizedDescription] UTF8String]);
        return -1;
    }
    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    s_eng_point_sampler = [s_dev newSamplerStateWithDescriptor:sd];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    s_eng_linear_sampler = [s_dev newSamplerStateWithDescriptor:sd];
    { static int off = -1; if (off < 0) off = getenv("RSX_NO_QUERIES") ? 1 : 0;
      if (!off) s_vis_buf = [s_dev newBufferWithLength:ENG_VIS_SLOTS * 8u
                                               options:MTLResourceStorageModeShared]; }
    return s_eng_point_sampler && s_eng_linear_sampler ? 0 : -1;
}

/* A sample count in the guest's pixels: a scaled pass's targets hold
 * factor^2 as many. The factor is the pass's that counted into the slot. */
static float s_vis_fx2[ENG_VIS_SLOTS];
static u64 eng_vis_count(u32 slot, u64 c)
{
    const float f2 = s_vis_fx2[slot % ENG_VIS_SLOTS];
    if (f2 == 0.0f || f2 == 1.0f) return c;
    return (u64)((double)c / (double)f2 + 0.5);
}

/* A query's draws can land in more than one render pass. From macOS 26 a
 * pass adds to what earlier passes counted (MTLVisibilityResultType-
 * Accumulate); before that each new encoder starts its offsets from zero.
 * There a query keeps one counter per pass instead -- its own slot, then an
 * extra slot from the same ring for each later pass, chained through
 * s_vis_more -- and its result is their sum. RSX_VIS_ACCUM=0 takes this path
 * on any macOS. */
static u32 s_vis_more[ENG_VIS_SLOTS];   /* the next counter of the same query + 1; 0: none */
static u32 s_vis_pass[ENG_VIS_SLOTS];   /* the pass that last counted the query; 0: none yet */
static u32 s_vis_phys[ENG_VIS_SLOTS];   /* that pass's counter */
static u32 s_vis_serial;                /* render passes encoded */
static int eng_vis_accumulates(void)
{
    static int on = -1;
    if (on < 0) {
        on = 0;
        /* Only when the SDK names the accumulate type (the render-pass
         * setting below is compiled out otherwise): the counter chain
         * stands in on older SDKs even on a macOS 26 host. */
#if defined(MAC_OS_VERSION_26_0) && MAC_OS_X_VERSION_MAX_ALLOWED >= MAC_OS_VERSION_26_0
        if (@available(macOS 26.0, *)) on = 1;
#endif
        const char* e = getenv("RSX_VIS_ACCUM");
        if (e && e[0] == '0') on = 0;
    }
    return on;
}
/* The counter this pass counts a query into. */
static u32 eng_vis_counter(u32 slot, u32 pass)
{
    slot %= ENG_VIS_SLOTS;
    if (eng_vis_accumulates()) return slot;
    if (!s_vis_pass[slot]) {
        s_vis_pass[slot] = pass;
        s_vis_phys[slot] = slot;
    } else if (s_vis_pass[slot] != pass) {
        const u32 x = s_vis_next++ % ENG_VIS_SLOTS;
        ((u64*)[s_vis_buf contents])[x] = 0;
        s_vis_more[x] = s_vis_more[slot];
        s_vis_pass[x] = 0;
        s_vis_more[slot] = x + 1;
        s_vis_pass[slot] = pass;
        s_vis_phys[slot] = x;
    }
    return s_vis_phys[slot];
}
/* A query's count: its counters summed, each in guest pixels.
 * RSX_QUERY_LOG=1 prints each (for comparing the two paths on a replay). */
static u64 eng_vis_total(u32 slot, const u64* c)
{
    static int log = -1;
    if (log < 0) log = getenv("RSX_QUERY_LOG") ? 1 : 0;
    slot %= ENG_VIS_SLOTS;
    u64 n = eng_vis_count(slot, c[slot]);
    u32 parts = 1;
    for (u32 x = s_vis_more[slot], k = 0; x && k < 256; x = s_vis_more[x - 1], k++, parts++)
        n += eng_vis_count(x - 1, c[x - 1]);
    if (log) fprintf(stderr, "[vis] %llu (%u counter%s)\n", (unsigned long long)n, parts, parts > 1 ? "s" : "");
    return n;
}

static u32 eng_query_begin(void* user)
{
    (void)user;
    if (!s_vis_buf) return 0;
    const u32 slot = s_vis_next++ % ENG_VIS_SLOTS;
    ((u64*)[s_vis_buf contents])[slot] = 0;
    s_vis_fx2[slot] = 1.0f;
    s_vis_more[slot] = 0;
    s_vis_pass[slot] = 0;
    return slot + 1;
}
static void eng_query_set(void* user, u32 query) { (void)user; s_vis_cur = query; }
static void eng_query_report(void* user, u32 query, u32 report_index)
{
    (void)user;
    if (!query || !s_vis_buf) return;
    if (s_vis_npending >= sizeof s_vis_pending / sizeof s_vis_pending[0]) return;
    s_vis_pending[s_vis_npending].slot = query - 1;
    s_vis_pending[s_vis_npending].index = report_index;
    s_vis_npending++;
}

static void eng_pt_stop(void);
static dispatch_queue_t s_eng_vel_q;   /* the object-motion builds' queue (eng_vel_pso) */

static void eng_shutdown(void* user)
{
    s_snapshot_count = 0;
    (void)user;
    eng_pt_stop();   /* joins the present thread before anything it uses goes */
    if (s_eng_vel_q) dispatch_sync(s_eng_vel_q, ^{});   /* and the object-motion builds still running */
    eng_archive_save(0);
    pthread_mutex_lock(&s_eng_arch_mu);
    if (s_eng_list) { fclose(s_eng_list); s_eng_list = NULL; }
    pthread_mutex_unlock(&s_eng_arch_mu);
    for (u32 i = 0; i < s_eng_obj_count; i++) s_eng_obj[i] = nil;
    for (u32 i = 0; i < s_eng_pipe_count; i++) {
        s_eng_pipe[i].pso = nil;
        s_eng_pipe[i].pso_scaled = nil;
        s_eng_pipe[i].ds = nil;
        free(s_eng_pipe[i].ps_wpos);
        s_eng_pipe[i].ps_wpos = NULL;
        s_eng_pipe[i].fs = s_eng_pipe[i].fs_scaled = nil;
        s_eng_pipe[i].pd = nil;
        for (int a = 0; a < 2; a++) for (int b = 0; b < 3; b++) s_eng_pipe[i].pso_ms[a][b] = nil;
        s_eng_pipe[i].pso_plane[0] = s_eng_pipe[i].pso_plane[1] = nil;
        free(s_eng_pipe[i].vs_text);
        s_eng_pipe[i].vs_text = NULL;
        s_eng_pipe[i].vel_pso = nil;
    }
    for (u32 i = 0; i < s_eng_func_count; i++) s_eng_func[i].fn = nil;
    for (u32 i = 0; i < s_eng_samp_count; i++) s_eng_samp[i].samp = nil;
    s_eng_obj_count = s_eng_obj_free_count = 0;
    memset(s_eng_obj_retired, 0, sizeof s_eng_obj_retired);
    s_eng_pipe_count = s_eng_func_count = s_eng_samp_count = s_eng_view_count = 0;
    s_eng_rec_count = 0;
    s_eng_last_async_cb = nil;
    for (u32 i = 0; i < s_eng_buf_count; i++) s_eng_buf[i] = nil;
    memset(s_eng_buf_retired, 0, sizeof s_eng_buf_retired);
    s_eng_buf_count = s_eng_buf_free_count = 0;
    s_eng_stage_buf = nil; s_eng_stage = NULL;
    s_eng_stage_used = s_eng_stage_cap = 0;
    os_unfair_lock_lock(&s_eng_stage_lock);
    for (u32 k = 0; k < s_eng_stage_npool; k++) s_eng_stage_pool[k] = nil;
    s_eng_stage_npool = 0;
    os_unfair_lock_unlock(&s_eng_stage_lock);
    s_eng_vs_cb_seq = ~0u;
    s_eng_helper_lib = nil;
    s_eng_blit_pso = nil;
    s_eng_depth_pso = nil;
    s_eng_depth_pack_pso = nil;
    s_eng_zclear_pso = nil;
    for (int k = 0; k < 4; k++) s_eng_zclear_ds[k] = nil;
    s_eng_depth_color_pso[0] = s_eng_depth_color_pso[1] = nil;
    s_eng_depth_color_failed = 0;
    for (u32 k = 0; k < s_eng_clear_pso_count; k++) s_eng_clear_pso[k].pso = nil;
    s_eng_clear_pso_count = 0;
    s_eng_point_sampler = nil;
    s_eng_linear_sampler = nil;
    s_eng_smaa_lib = nil;
    s_eng_smaa_edge_pso = s_eng_smaa_weight_pso = s_eng_smaa_blend_pso = nil;
    s_eng_smaa_area = s_eng_smaa_search = nil;
    s_eng_smaa_edges = s_eng_smaa_weights = s_eng_smaa_out = nil;
    s_eng_mfx_scaler = nil;
    s_eng_mfx_out = nil;
    s_eng_active = 0;
}

static u32 s_ft_flush_reason;   /* PS3_FTRACE: why the commit in progress was asked for */
static void eng_submit_and_wait(void* user, u32 reason)
{
    (void)user;
    s_ft_flush_reason = reason;
    eng_encode_and_commit(nil);
}
/* rsx_draw_backend.submit_fenced (RSX_QUERY_ASYNC): the query fence's commit,
 * not waited for; its completion delivers the reports, then done(arg). */
static void (*s_fence_done)(void*);
static void* s_fence_arg;
static void eng_submit_fenced(void* user, void (*done)(void* arg), void* arg)
{
    (void)user;
    s_ft_flush_reason = RSX_BE_FLUSH_QUERY_FENCE;
    s_fence_done = done;
    s_fence_arg = arg;
    eng_encode_and_commit(nil);
    if (s_fence_done) {           /* nothing was committed: land it now */
        void (*d)(void*) = s_fence_done; void* a = s_fence_arg;
        s_fence_done = NULL; s_fence_arg = NULL;
        d(a);
    }
}

/* ---- resources ----------------------------------------------------------- */

static u32 eng_texture_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                              u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    (void)user;
    if (!s_dev || !w || !h) return 0;
    MTLTextureDescriptor* td = [MTLTextureDescriptor new];
    td.textureType      = (faces == 6) ? MTLTextureTypeCube : MTLTextureType2D;
    td.pixelFormat      = eng_pixel_format(fmt);
    td.width            = w;
    td.height           = h;
    td.mipmapLevelCount = mips ? mips : 1;
    td.usage            = MTLTextureUsageShaderRead;
    /* The crossbar's selectors arrive in its own A,R,G,B field order; destR is
     * out[1] .. destA is out[0], as everywhere else in this file. */
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_fmt & 0x9Fu, sel);
    td.swizzle = MTLTextureSwizzleChannelsMake(
        swizzle_sel(sel[1]), swizzle_sel(sel[2]),
        swizzle_sel(sel[3]), swizzle_sel(sel[0]));
    const u32 handle = eng_obj_add([s_dev newTextureWithDescriptor:td]);
    if (handle && td.mipmapLevelCount > 1) s_eng_obj_mipped[handle - 1] = 1;
    return handle;
}

static void eng_texture_upload(void* user, u32 handle, u32 face, u32 mip,
                               u32 w, u32 h, const void* src, u32 row_bytes,
                               u32 rows)
{
    (void)user; (void)rows;
    id<MTLTexture> t = eng_obj(handle);
    if (!t || !src || !row_bytes) return;
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h)
         mipmapLevel:mip
               slice:face
           withBytes:src
         bytesPerRow:row_bytes
       bytesPerImage:0];
}

/* 3D textures: one MTLTextureType3D of `depth` slices, uploaded a slice at a
 * time (bytesPerImage spans one slice of decoded rows). */
static u32 eng_texture_create_3d(void* user, rsx_be_format fmt, u32 w, u32 h,
                                 u32 depth, u32 mips, u32 remap, u32 rsx_fmt)
{
    (void)user;
    if (!s_dev || !w || !h || !depth) return 0;
    MTLTextureDescriptor* td = [MTLTextureDescriptor new];
    td.textureType      = MTLTextureType3D;
    td.pixelFormat      = eng_pixel_format(fmt);
    td.width            = w;
    td.height           = h;
    td.depth            = depth;
    td.mipmapLevelCount = mips ? mips : 1;
    td.usage            = MTLTextureUsageShaderRead;
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_fmt & 0x9Fu, sel);
    td.swizzle = MTLTextureSwizzleChannelsMake(
        swizzle_sel(sel[1]), swizzle_sel(sel[2]),
        swizzle_sel(sel[3]), swizzle_sel(sel[0]));
    return eng_obj_add([s_dev newTextureWithDescriptor:td]);
}

static void eng_texture_upload_3d(void* user, u32 handle, u32 z, u32 mip,
                                  u32 w, u32 h, const void* src, u32 row_bytes)
{
    (void)user;
    id<MTLTexture> t = eng_obj(handle);
    if (!t || !src || !row_bytes) return;
    /* A block-compressed slice is rows of 4x4 blocks. */
    const MTLPixelFormat pf = [t pixelFormat];
    const int bc = pf == MTLPixelFormatBC1_RGBA || pf == MTLPixelFormatBC2_RGBA ||
                   pf == MTLPixelFormatBC3_RGBA;
    const u32 rows = bc ? (h + 3u) / 4u : h;
    [t replaceRegion:MTLRegionMake3D(0, 0, z, w, h, 1)
         mipmapLevel:mip
               slice:0
           withBytes:src
         bytesPerRow:row_bytes
       bytesPerImage:(NSUInteger)row_bytes * rows];
}

static u32 eng_color_target_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                   const void* seed, u32 seed_row_bytes)
{
    (void)user;
    if (!s_dev || !w || !h) return 0;
    const int scl = eng_scales(w, h);
    const u32 sw = scl ? sc_dim(w) : w, sh = scl ? sc_dim(h) : h;
    MTLTextureDescriptor* td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:eng_pixel_format(fmt)
                                                           width:sw height:sh
                                                       mipmapped:NO];
    /* PixelFormatView because a unit sampling this target wears its own
     * TEXTURE_CONTROL1 crossbar as a view swizzle. */
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
               MTLTextureUsagePixelFormatView;
    id<MTLTexture> t = [s_dev newTextureWithDescriptor:td];
    if (!t) return 0;
    if (seed && seed_row_bytes) {
        if (sw == w && sh == h) {
            [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0
                   withBytes:seed bytesPerRow:seed_row_bytes];
        } else {
            /* The guest's bytes, resampled (nearest) to the scaled target. */
            u32 cpp;
            switch (fmt) {
            case RSX_BE_FMT_R8:            cpp = 1;  break;
            case RSX_BE_FMT_R8G8:
            case RSX_BE_FMT_R16:           cpp = 2;  break;
            case RSX_BE_FMT_R16G16B16A16F: cpp = 8;  break;
            case RSX_BE_FMT_R32G32B32A32F: cpp = 16; break;
            default:                       cpp = 4;  break;   /* RGBA8, R16G16(F), R32F */
            }
            if ((u64)w * cpp > seed_row_bytes) cpp = 0;       /* not a layout this can resample */
            u8* big = cpp ? (u8*)malloc((size_t)sw * cpp * sh) : NULL;
            if (big) {
                for (u32 y = 0; y < sh; y++) {
                    const u8* srow = (const u8*)seed + (size_t)((u64)y * h / sh) * seed_row_bytes;
                    u8* drow = big + (size_t)y * sw * cpp;
                    for (u32 x = 0; x < sw; x++)
                        memcpy(drow + (size_t)x * cpp, srow + (size_t)((u64)x * w / sw) * cpp, cpp);
                }
                [t replaceRegion:MTLRegionMake2D(0, 0, sw, sh) mipmapLevel:0
                       withBytes:big bytesPerRow:(NSUInteger)sw * cpp];
                free(big);
            }
        }
    }
    const u32 handle = eng_obj_add(t);
    if (sw != w || sh != h) eng_obj_set_guest(handle, w, h);
    if (handle) { s_eng_tgt_gw[handle - 1] = w; s_eng_tgt_gh[handle - 1] = h; }
    return handle;
}

/* A sampling view of a target, wearing a unit's crossbar as a swizzle. */
static id<MTLTexture> eng_make_view(id<MTLTexture> t, u32 remap, u32 rsx_format)
{
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_format & 0x9Fu, sel);
    return [t newTextureViewWithPixelFormat:[t pixelFormat]
                                textureType:MTLTextureType2D
                                     levels:NSMakeRange(0, 1)
                                     slices:NSMakeRange(0, 1)
                                    swizzle:MTLTextureSwizzleChannelsMake(
                                                swizzle_sel(sel[1]), swizzle_sel(sel[2]),
                                                swizzle_sel(sel[3]), swizzle_sel(sel[0]))];
}

static u32 eng_surface_view(void* user, u32 surface, u32 remap, u32 rsx_format)
{
    (void)user;
    id<MTLTexture> t = eng_obj(surface);
    if (!t) return 0;
    for (u32 i = 0; i < s_eng_view_count; i++)
        if (s_eng_view[i].surface == surface && s_eng_view[i].remap == remap &&
            s_eng_view[i].format == rsx_format)
            return s_eng_view[i].view;
    if (s_eng_view_count >= ENG_MAX_VIEWS) return 0;
    const u32 handle = eng_obj_add(eng_make_view(t, remap, rsx_format));
    if (!handle) return 0;
    eng_obj_set_guest(handle, s_eng_obj_gw[surface - 1], s_eng_obj_gh[surface - 1]);
    if (handle <= ENG_MAX_OBJECTS) { s_eng_view_surface[handle - 1] = surface; s_eng_view_out[handle - 1] = 0; }
    s_eng_view[s_eng_view_count].surface = surface;
    s_eng_view[s_eng_view_count].remap   = remap;
    s_eng_view[s_eng_view_count].format  = rsx_format;
    s_eng_view[s_eng_view_count].view    = handle;
    s_eng_view_count++;
    return handle;
}

static u32 eng_depth_target_create(void* user, u32 w, u32 h)
{
    (void)user;
    if (!s_dev || !w || !h) return 0;
    const int scl = eng_scales(w, h);
    const u32 sw = scl ? sc_dim(w) : w, sh = scl ? sc_dim(h) : h;
    MTLTextureDescriptor* td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTL_DEPTH_FORMAT
                                                           width:sw height:sh
                                                       mipmapped:NO];
    /* ShaderRead as well as RenderTarget: depth-as-texture resolves through a
     * pass that samples this as a depth2d, so it cannot be write-only.
     * PixelFormatView: MSAA's reload reads its stencil through a stencil view. */
    td.usage       = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    td.storageMode = MTLStorageModePrivate;
    const u32 handle = eng_obj_add([s_dev newTextureWithDescriptor:td]);
    if (sw != w || sh != h) eng_obj_set_guest(handle, w, h);
    if (handle) { s_eng_tgt_gw[handle - 1] = w; s_eng_tgt_gh[handle - 1] = h; }
    return handle;
}

/* The sampleable copy of a depth target. The copy is a record in the stream,
 * not an immediate blit, because it has to observe the depth the passes
 * recorded so far actually wrote. */
/* Copy of a colour target, ordered in the record stream. One copy texture
 * per source target is kept and refreshed by each request: the stream is
 * executed in order, so a later copy into the same texture cannot overtake
 * the draw that sampled the earlier one. */
static u32 eng_color_snapshot(void* user, u32 surface)
{
    (void)user;
    id<MTLTexture> t = eng_obj(surface);
    if (!t) return 0;
    if (!eng_record_room()) return 0;
    u32 dst = 0, slot = s_snapshot_count;
    for (u32 i = 0; i < s_snapshot_count; i++) if (s_snapshots[i].surface == surface) { slot = i; break; }
    if (slot < s_snapshot_count) {
        id<MTLTexture> d = eng_obj(s_snapshots[slot].snap);
        if (d && [d width] == [t width] && [d height] == [t height] && [d pixelFormat] == [t pixelFormat])
            dst = s_snapshots[slot].snap;
    }
    if (slot == s_snapshot_count && s_snapshot_count >= 32) return 0;
    if (!dst) {
        MTLTextureDescriptor* td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:[t pixelFormat]
                                                               width:[t width] height:[t height]
                                                           mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        dst = eng_obj_add([s_dev newTextureWithDescriptor:td]);
        if (!dst) return 0;
        if (slot == s_snapshot_count) s_snapshot_count++;
        else eng_obj_release(NULL, s_snapshots[slot].snap);
        s_snapshots[slot].surface = surface; s_snapshots[slot].snap = dst;
        eng_obj_set_guest(dst, s_eng_obj_gw[surface - 1], s_eng_obj_gh[surface - 1]);
    }
    EngRecord* r = &s_eng_rec[s_eng_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_COLOR_COPY;
    r->depth = surface;          /* source */
    r->resolve_dst = dst;
    return dst;
}
static u32 eng_depth_snapshot(void* user, u32 depth, u32 w, u32 h)
{
    (void)user;
    if (!eng_obj(depth) || !s_eng_helper_lib) return 0;
    if (!eng_record_room()) return 0;
    if (!s_eng_depth_pso) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction   = [s_eng_helper_lib newFunctionWithName:@"eng_fullscreen_vs"];
        pd.fragmentFunction = [s_eng_helper_lib newFunctionWithName:@"eng_depth_fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
        NSError* err = nil;
        s_eng_depth_pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!s_eng_depth_pso) {
            fprintf(stderr, "[rsx engine/metal] depth resolve pipeline failed: %s\n",
                    [[err localizedDescription] UTF8String]);
            return 0;
        }
    }
    /* At the depth target's own scale: the copy is texel for texel. */
    const float fx = eng_obj_fx(depth);
    const u32 sw = fx != 1.0f ? sc_pos_f(w, fx) : w, sh = fx != 1.0f ? sc_pos_f(h, fx) : h;
    MTLTextureDescriptor* td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                           width:(sw ? sw : 1) height:(sh ? sh : 1)
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    const u32 dst = eng_obj_add([s_dev newTextureWithDescriptor:td]);
    if (!dst) return 0;
    if (sw != w || sh != h) eng_obj_set_guest(dst, w, h);

    EngRecord* r = &s_eng_rec[s_eng_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_DEPTH_RESOLVE;
    r->depth = depth;
    r->resolve_dst = dst;
    return dst;
}

/* eng_depth_snapshot into a texture an earlier snapshot returned, instead of
 * a new one (rsx_draw_backend.depth_snapshot_into). The resolve is recorded
 * like any snapshot; Metal's hazard tracking orders its pass after the
 * passes already recorded that sample `dst`. */
static u32 eng_depth_snapshot_into(void* user, u32 depth, u32 dst)
{
    (void)user;
    id<MTLTexture> d = eng_obj(dst);
    if (!eng_obj(depth) || !d || !s_eng_depth_pso || [d pixelFormat] != MTLPixelFormatR32Float)
        return 0;
    /* A copy is texel for texel at the depth target's scale; one made before
     * a live RSX_SCALE change is not, and the engine then takes a new one. */
    if (eng_obj_fx(dst) != eng_obj_fx(depth)) return 0;
    if (s_eng_rec_count >= ENG_MAX_RECORDS) { s_eng_dropped++; return 0; }
    EngRecord* r = &s_eng_rec[s_eng_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_DEPTH_RESOLVE;
    r->depth = depth;
    r->resolve_dst = dst;
    return dst;
}

/* The depth target packed into RGBA8 the way its D24S8 bytes read through an
 * A8R8G8B8 texture unit: for a title that samples its depth buffer as colour
 * and decodes the 24-bit depth with a dot product (Drakengard 3's shadow
 * projections and soft particles). */
static u32 eng_depth_snapshot_rgba8(void* user, u32 depth, u32 w, u32 h)
{
    (void)user;
    if (!eng_obj(depth) || !s_eng_helper_lib) return 0;
    if (!eng_record_room()) return 0;
    if (!s_eng_depth_pack_pso) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction   = [s_eng_helper_lib newFunctionWithName:@"eng_fullscreen_vs"];
        pd.fragmentFunction = [s_eng_helper_lib newFunctionWithName:@"eng_depth_pack_fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError* err = nil;
        s_eng_depth_pack_pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!s_eng_depth_pack_pso) {
            fprintf(stderr, "[rsx engine/metal] depth pack pipeline failed: %s\n",
                    [[err localizedDescription] UTF8String]);
            return 0;
        }
    }
    /* At the depth target's own scale: the copy is texel for texel. */
    const float fx = eng_obj_fx(depth);
    const u32 sw = fx != 1.0f ? sc_pos_f(w, fx) : w, sh = fx != 1.0f ? sc_pos_f(h, fx) : h;
    MTLTextureDescriptor* td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:(sw ? sw : 1) height:(sh ? sh : 1)
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    const u32 dst = eng_obj_add([s_dev newTextureWithDescriptor:td]);
    if (!dst) return 0;
    if (sw != w || sh != h) eng_obj_set_guest(dst, w, h);
    EngRecord* r = &s_eng_rec[s_eng_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_DEPTH_RESOLVE;
    r->depth = depth;
    r->resolve_dst = dst;
    r->resolve_packed = 1;
    return dst;
}

/* A depth target's top-left w x h guest pixels as the texels a texture of
 * format rsx_fmt reads from its bytes (rsx_draw_backend.depth_as_color):
 * A8R8G8B8 of a Z24S8 zeta into RGBA8, DEPTH16 of a Z16 zeta into R16, in
 * command order. Made at the depth target's own scale, texel for texel, and
 * named in guest pixels like the other copies of a scaled target. */
static u32 eng_depth_as_color(void* user, u32 depth, u32 w, u32 h, u32 rsx_fmt)
{
    (void)user;
    id<MTLTexture> src = eng_obj(depth);
    const int k = rsx_fmt == RSX_TEX_FMT_A8R8G8B8 ? 0 : rsx_fmt == RSX_TEX_FMT_DEPTH16 ? 1 : -1;
    if (k < 0 || !src || !w || !h || s_eng_depth_color_failed)
        return 0;
    /* At the depth target's own scale: the copy is texel for texel. */
    const float fx = eng_obj_fx(depth);
    const u32 sw = fx != 1.0f ? sc_pos_f(w, fx) : w, sh = fx != 1.0f ? sc_pos_f(h, fx) : h;
    if (!sw || !sh || sw > [src width] || sh > [src height]) return 0;
    if (!eng_record_room()) return 0;
    static const MTLPixelFormat formats[2] = { MTLPixelFormatRGBA8Unorm, MTLPixelFormatR16Unorm };
    if (!s_eng_depth_color_pso[k]) {
        NSError* err = nil;
        id<MTLLibrary> lib = [s_dev newLibraryWithSource:
                                 [NSString stringWithUTF8String:kEngDepthColorMSL]
                                                 options:nil error:&err];
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction   = [lib newFunctionWithName:@"eng_depth_color_vs"];
        pd.fragmentFunction = [lib newFunctionWithName:k ? @"eng_depth_d16_fs" : @"eng_depth_argb_fs"];
        pd.colorAttachments[0].pixelFormat = formats[k];
        if (lib) s_eng_depth_color_pso[k] = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!s_eng_depth_color_pso[k]) {
            fprintf(stderr, "[rsx engine/metal] depth-as-colour pipeline failed: %s\n",
                    [[err localizedDescription] UTF8String]);
            s_eng_depth_color_failed = 1;
            return 0;
        }
    }
    MTLTextureDescriptor* td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:formats[k]
                                                           width:sw height:sh
                                                       mipmapped:NO];
    /* PixelFormatView: the unit samples it through surface_view's swizzle. */
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
               MTLTextureUsagePixelFormatView;
    td.storageMode = MTLStorageModePrivate;
    const u32 dst = eng_obj_add([s_dev newTextureWithDescriptor:td]);
    if (!dst) return 0;
    if (sw != w || sh != h) eng_obj_set_guest(dst, w, h);

    EngRecord* r = &s_eng_rec[s_eng_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_DEPTH_COLOR;
    r->depth = depth;
    r->resolve_dst = dst;
    return dst;
}

/* ---- pipelines ----------------------------------------------------------- */

static pthread_mutex_t s_eng_pipe_mu;   /* defined below, with the pipeline table */

/* The function table is shared by the engine's build workers and the
 * launch warm-up (eng_warmup_start): a lookup and an insert take the pipeline
 * lock for a moment, the translation and the compile run outside it. A
 * second thread compiling the same program loses the race and uses the
 * winner's function. */
static id<MTLFunction> eng_function_lookup(u64 hash, int* found)
{
    pthread_mutex_lock(&s_eng_pipe_mu);
    id<MTLFunction> fn = nil;
    *found = 0;
    for (u32 i = 0; i < s_eng_func_count; i++)
        if (s_eng_func[i].hash == hash) { fn = s_eng_func[i].fn; *found = 1; break; }
    pthread_mutex_unlock(&s_eng_pipe_mu);
    return fn;
}
static id<MTLFunction> eng_function_insert(u64 hash, id<MTLFunction> fn)
{
    pthread_mutex_lock(&s_eng_pipe_mu);
    for (u32 i = 0; i < s_eng_func_count; i++)
        if (s_eng_func[i].hash == hash) { fn = s_eng_func[i].fn; pthread_mutex_unlock(&s_eng_pipe_mu); return fn; }
    if (s_eng_func_count < ENG_MAX_FUNCS) {
        s_eng_func[s_eng_func_count].hash = hash;
        s_eng_func[s_eng_func_count].fn   = fn;
        s_eng_func_count++;
    } else fn = nil;
    pthread_mutex_unlock(&s_eng_pipe_mu);
    return fn;
}
/* The translated-MSL cache (PS3RECOMP_MSL_CACHE), and the file a program's
 * translation lives in. The key is the HLSL hash and the stage; bump the
 * tag when the translator's output changes. v2: rsx_shader_msl.cpp's
 * precise:: min/max/clamp and the RSX_FRAGCOORD_W_IS_RCP preamble (the
 * v0.17 merge) -- a v1 file holds the fast:: spelling of the same HLSL.
 * v3: a vertex program's position is [[invariant]] (the v0.18 merge;
 * PS3RECOMP_MSL_INVARIANT=0 is not in the key, so clear the cache when
 * switching it). v4: a vertex function writes [[point_size]] from one more
 * VPConst row, vp_pointsize (rsx_shader_msl.cpp's RSX_POINT_SIZE_BUILTIN
 * preamble and spirv-cross's point-size built-in). PS3RECOMP_MSL_FAST=1
 * translations are kept apart from those. The tag is this cache's only
 * version: the translator's own disk layer, whose files carry a hash of the
 * translator's sources, is off under this backend
 * (rsx_hlsl_to_msl_disk_cache). */
static const char* eng_msl_cache_dir(void)
{
    static const char* cache_dir = (const char*)1;
    if (cache_dir == (const char*)1) {
        cache_dir = getenv("PS3RECOMP_MSL_CACHE");
        if (cache_dir && *cache_dir) mkdir(cache_dir, 0755); else cache_dir = NULL;
    }
    return cache_dir;
}
static void eng_msl_cache_path(char* out, size_t n, const char* what, u64 hash, int stage)
{
    static const char* tag = NULL;
    if (!tag) tag = getenv("PS3RECOMP_MSL_FAST") ? "msl-f4" : "msl-v4";
    const u64 key = fnv1a64(tag, 6, hash ^ (u64)(stage + 1) * 0x9E3779B97F4A7C15ull);
    snprintf(out, n, "%s/%s_%016llx.msl", eng_msl_cache_dir(), what, (unsigned long long)key);
}
/* A program's function from its cached translation alone (the warm-up has
 * no HLSL): nil when the cache has no file for it. */
#define ENG_MSL_MAX (512 * 1024)   /* a translation, at most */
static id<MTLFunction> eng_function_from_cache(u64 hash, int stage, const char* what)
{
    int found;
    id<MTLFunction> fn = eng_function_lookup(hash, &found);
    if (found) return fn;
    if (!eng_msl_cache_dir()) return nil;
    char cpath[1024];
    eng_msl_cache_path(cpath, sizeof cpath, what, hash, stage);
    FILE* cf = fopen(cpath, "rb");
    if (!cf) return nil;
    char* msl = (char*)malloc(ENG_MSL_MAX);
    if (!msl) { fclose(cf); return nil; }
    const size_t n = fread(msl, 1, ENG_MSL_MAX - 1, cf);
    fclose(cf);
    if (n == 0 || n >= ENG_MSL_MAX - 1) { free(msl); return nil; }
    msl[n] = 0;
    char name[64];
    snprintf(name, sizeof name, "%s %016llx", what, (unsigned long long)hash);
    fn = compile_guest_function(msl, name);
    free(msl);
    return eng_function_insert(hash, fn);
}
static id<MTLFunction> eng_function(const char* hlsl, int stage,
                                    const char* what)
{
    const u64 hash = fnv1a64(hlsl, (u32)strlen(hlsl), 1469598103934665603ull);
    int found;
    id<MTLFunction> fn = eng_function_lookup(hash, &found);
    if (found) return fn;
    char* s_msl = (char*)malloc(ENG_MSL_MAX);   /* this call's; the table keeps only the function */
    char  s_log[8192];
    if (!s_msl) return nil;
    char name[64];
    snprintf(name, sizeof name, "%s_%016llx.hlsl", what, (unsigned long long)hash);
    dump_shader(name, hlsl);
    /* PS3RECOMP_MSL_CACHE=<dir>: keep each translation's MSL on disk, keyed on
     * the HLSL and the stage. HLSL -> SPIR-V (glslang plus the spirv-opt
     * legalisation passes) -> MSL was most of a pipeline's cost; the compiled
     * pipelines are kept in the binary archive (eng_archive), so a warm run
     * skips both halves whatever binary it is. */
    const char* cache_dir = eng_msl_cache_dir();
    char cpath[1024] = "";
    int cached = 0;
    /* RSX_MSL_OVERRIDE=<dir>: use <dir>/<what>_<hlsl hash>.msl instead of the
     * translation when it exists -- a hand-edited shader for an experiment
     * (the hash is the one RSX_PIPE_LOG and the shader dump print). */
    { static const char* od = (const char*)1;
      if (od == (const char*)1) od = getenv("RSX_MSL_OVERRIDE");
      if (od && *od) {
          char opath[1024];
          snprintf(opath, sizeof opath, "%s/%s_%016llx.msl", od, what, (unsigned long long)hash);
          FILE* of = fopen(opath, "rb");
          if (of) {
              const size_t n = fread(s_msl, 1, ENG_MSL_MAX - 1, of);
              fclose(of);
              if (n > 0 && n < ENG_MSL_MAX - 1) {
                  s_msl[n] = 0; cached = 1;
                  fprintf(stderr, "[rsx engine/metal] %s %016llx: using override %s\n", what, (unsigned long long)hash, opath);
              }
          } } }
    if (!cached && cache_dir) {
        eng_msl_cache_path(cpath, sizeof cpath, what, hash, stage);
        FILE* cf = fopen(cpath, "rb");
        if (cf) {
            const size_t n = fread(s_msl, 1, ENG_MSL_MAX - 1, cf);
            fclose(cf);
            if (n > 0 && n < ENG_MSL_MAX - 1) { s_msl[n] = 0; cached = 1; }
        }
    }
    if (!cached && rsx_hlsl_to_msl(hlsl, stage, s_msl, ENG_MSL_MAX, s_log, sizeof s_log) != 0) {
        fprintf(stderr, "[rsx engine/metal] %s %016llx: %s\n", what,
                (unsigned long long)hash, s_log);
    } else {
        if (cache_dir && !cached && cpath[0]) {
            char tmp[1100]; snprintf(tmp, sizeof tmp, "%s.tmp", cpath);
            FILE* cf = fopen(tmp, "wb");
            if (cf) { fwrite(s_msl, 1, strlen(s_msl), cf); fclose(cf); rename(tmp, cpath); }
        }
        snprintf(name, sizeof name, "%s_%016llx.msl", what, (unsigned long long)hash);
        dump_shader(name, s_msl);
        snprintf(name, sizeof name, "%s %016llx", what, (unsigned long long)hash);
        fn = compile_guest_function(s_msl, name);
    }
    free(s_msl);
    return eng_function_insert(hash, fn);
}

static u32 eng_pipeline_create_locked(void* user, const char* vs_hlsl, const char* ps_hlsl,
                                      const rsx_be_render_state* rs,
                                      const rsx_vertex_layout_plan* layout,
                                      u32 vertex_stride, rsx_be_format rt_fmt,
                                      u32 rt_count);
/* The engine builds pipelines on a worker thread (rsx_draw_engine.c, async
 * builds) as well as on the walker: one at a time, since the translation
 * buffers and the function cache are shared. Encoding reads only entries
 * whose handle it was given, which were complete before it got it. */
static pthread_mutex_t s_eng_pipe_mu = PTHREAD_MUTEX_INITIALIZER;   /* declared above (MSAA) */

/* With the internal resolution raised, a fragment program's WPOS (the
 * decompiler's `input.position`) arrives in host pixels in a pass into a
 * scaled target; the title computes screen UVs and offsets from it in its
 * own. So a program that reads it gets a second function that divides it
 * back, as rsx_d3d12_engine.c does -- every use of the input wrapped, the
 * text being what the function and MSL caches are keyed on -- and a second
 * pipeline state, chosen per pass (eng_encode_draw): a pass into a target
 * left at the guest's size (eng_scales) runs the first, exactly as at 1x.
 *
 * One use stays in host pixels: the emulated depth-bounds test
 * (rsx_fp_apply_depth_bounds) fetches the stored depth at the fragment's own
 * pixel from a copy made at the depth target's scale (eng_depth_snapshot). */
static int eng_wpos_use_is_fetch(const char* text, const char* hit)
{
    static const char pre[] = "Load(int3(int2(";
    const size_t pl = sizeof pre - 1;
    return (size_t)(hit - text) >= pl && !memcmp(hit - pl, pre, pl);
}
static id<MTLFunction> eng_wpos_function(const char* ps_hlsl, float scale)
{
    const char* needle = "input.position";
    const char* repl = "(input.position*RSX_WPOS)";
    const size_t nl = strlen(needle), rl = strlen(repl), src_len = strlen(ps_hlsl);
    size_t n = 0;
    for (const char* q = ps_hlsl; (q = strstr(q, needle)) != NULL; q += nl)
        if (!eng_wpos_use_is_fetch(ps_hlsl, q)) n++;
    if (!n) return nil;
    char head[96];
    snprintf(head, sizeof head, "static const float4 RSX_WPOS = float4(%.8f, %.8f, 1.0, 1.0);\n",
             1.0 / (double)scale, 1.0 / (double)scale);
    char* text = (char*)malloc(src_len + n * (rl - nl) + strlen(head) + 1);
    if (!text) return nil;
    char* d = text + sprintf(text, "%s", head);
    for (const char* q = ps_hlsl;;) {
        const char* hit = strstr(q, needle);
        if (!hit) { strcpy(d, q); break; }
        memcpy(d, q, (size_t)(hit - q)); d += hit - q;
        if (eng_wpos_use_is_fetch(ps_hlsl, hit)) { memcpy(d, needle, nl); d += nl; }
        else                                     { memcpy(d, repl, rl);   d += rl; }
        q = hit + nl;
    }
    id<MTLFunction> fn = eng_function(text, RSX_SHADER_STAGE_FRAGMENT, "fp");
    free(text);
    return fn;
}
/* ---- the compiled-pipeline archive and the pipeline list -----------------
 *
 * Metal keeps its own cache of compiled functions and pipelines. Before the
 * list below, a new build of the game compiled each pipeline when a draw
 * first needed it, the draw skipped until it was ready (characters and walls
 * black for the first minutes). Beside the MSL cache:
 *
 *   <cache>/pipelines.list        one line per pipeline (both programs' HLSL
 *       hashes and the state the descriptor is built from). At launch
 *       eng_warmup_start builds every listed pipeline on all cores from the
 *       MSL cache, while the title boots, so a warm machine compiles nothing
 *       in play and a cold one does its compiling up front.
 *   PS3RECOMP_METAL_ARCHIVE=<dir>: <dir>/NNN.bin, MTLBinaryArchives of every
 *       pipeline this machine compiled, one file per save: all of them are
 *       loaded at start and asked before a pipeline is compiled, and the
 *       ones compiled this time go into a new file. An archive is
 *       serialised ONCE and never added to again: re-serialising a growing
 *       archive, or adding to one read back from disk, leaves a file the
 *       archiver cannot pack ("expecting 'fragment' stage in pipeline no.
 *       N", macOS 27, M1 Pro), so saving within a launch rotates to a fresh
 *       archive object. Files an OS or GPU update cannot read are dropped;
 *       the set is folded into one file when it grows past 32.
 *       Off unless asked for. Loading an archive costs far more than its
 *       size (Drakengard 3, M1 Pro, macOS 27: 6.8 MB in 0.07 s, 24 MB in
 *       0.9 s, 78 MB still loading after two minutes), every build waits for
 *       the load, and the game is black with its sound playing meanwhile --
 *       a player's report on macOS 26, and here a second launch after a
 *       1,898-pipeline warm-up saved one file. Without the archives the same
 *       launch's warm-up took 0.3 s from Metal's own cache. Off, the
 *       <cache>/metal_pipelines an earlier build wrote is removed.
 *
 * <cache> is the MSL cache's parent (PS3RECOMP_MSL_CACHE=cache/msl ->
 * cache/); PS3RECOMP_PIPELINE_LIST=<file> moves the list;
 * PS3RECOMP_METAL_WARMUP=0 skips the warm-up. */

static const char* eng_cache_parent(char* buf, size_t n)
{
    const char* msl = eng_msl_cache_dir();
    if (!msl) return NULL;
    snprintf(buf, n, "%s", msl);
    char* sl = strrchr(buf, '/');
    if (sl && sl != buf) *sl = 0; else snprintf(buf, n, ".");
    return buf;
}

static void eng_archive_open_locked(void);
static void eng_archive_open(void)
{
    static int opened;
    if (__atomic_load_n(&opened, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&s_eng_arch_mu);
    if (!opened) { eng_archive_open_locked(); __atomic_store_n(&opened, 1, __ATOMIC_RELEASE); }
    pthread_mutex_unlock(&s_eng_arch_mu);
}
static void eng_archive_open_locked(void)
{
    if (@available(macOS 11.0, *)) {} else return;
    char parent[1024];
    const char* e = getenv("PS3RECOMP_METAL_ARCHIVE");
    if (!(e && *e)) {   /* off (above): what an earlier build left goes */
        if (!eng_cache_parent(parent, sizeof parent)) return;
        char dir[1100];
        snprintf(dir, sizeof dir, "%s/metal_pipelines", parent);
        u32 removed = 0;
        for (NSString* n in [NSFileManager.defaultManager contentsOfDirectoryAtPath:[NSString stringWithUTF8String:dir] error:nil])
            if ([n hasSuffix:@".bin"] || [n hasSuffix:@".tmp"] || [n isEqualToString:@"launch"] || [n isEqualToString:@"off"]) {
                char path[1300]; snprintf(path, sizeof path, "%s/%s", dir, n.UTF8String);
                if (unlink(path) == 0) removed++;
            }
        rmdir(dir);
        if (removed)
            fprintf(stderr, "[rsx engine/metal] pipeline archives are off (PS3RECOMP_METAL_ARCHIVE=<dir> turns them on): "
                            "%u files an earlier build left removed\n", removed);
        return;
    }
    snprintf(s_eng_arch_dir, sizeof s_eng_arch_dir, "%s", e);
    mkdir(s_eng_arch_dir, 0755);
    NSArray<NSString*>* names = [[NSFileManager.defaultManager contentsOfDirectoryAtPath:[NSString stringWithUTF8String:s_eng_arch_dir] error:nil]
                                 sortedArrayUsingSelector:@selector(compare:)];
    /* A launch that loaded the archives and then built no pipeline at all:
     * black, with the sound playing (a Drakengard 3 player's report: M1 Pro,
     * macOS 26.0, every launch after the first -- the first, with no archive
     * yet, played). Each
     * build hung in the archive's load or lookup, and the warm-up with them.
     * <dir>/launch is written before the archives are loaded and removed when
     * the first pipeline is built (eng_pipeline_state); found at the next
     * launch, the archives go and <dir>/off keeps them off on this macOS
     * build. Without them a pipeline is compiled from the MSL cache, as on a
     * first launch; an OS update tries them again. */
    char off_path[1100];
    snprintf(off_path, sizeof off_path, "%s/off", s_eng_arch_dir);
    snprintf(s_eng_arch_mark, sizeof s_eng_arch_mark, "%s/launch", s_eng_arch_dir);
    NSString* os = NSProcessInfo.processInfo.operatingSystemVersionString;
    NSString* off_for = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:off_path]
                                                  encoding:NSUTF8StringEncoding error:nil];
    if (access(s_eng_arch_mark, F_OK) == 0) {
        [os writeToFile:[NSString stringWithUTF8String:off_path] atomically:YES encoding:NSUTF8StringEncoding error:nil];
        unlink(s_eng_arch_mark);
        for (NSString* n in names)
            if ([n hasSuffix:@".bin"]) {
                char path[1300]; snprintf(path, sizeof path, "%s/%s", s_eng_arch_dir, n.UTF8String);
                unlink(path);
            }
        fprintf(stderr, "[rsx engine/metal] the last launch loaded the pipeline archives and built no pipeline: "
                        "archives dropped, and off on %s\n", os.UTF8String);
        return;
    }
    if (off_for && [off_for isEqualToString:os]) {
        fprintf(stderr, "[rsx engine/metal] pipeline archives off on %s (a launch with them built nothing)\n", os.UTF8String);
        return;
    }
    if (off_for) unlink(off_path);   /* another macOS since: try them again */
    s_eng_arch_set = [NSMutableArray array];
    NSError* err = nil;
    u32 last = 0, count = 0;
    for (NSString* n in names) if ([n hasSuffix:@".bin"]) count++;
    /* Past 32 files the set is rebuilt: none of them is loaded, so the
     * warm-up compiles every listed pipeline into one new file, and the old
     * files go once it has (eng_warmup_run). Adding to a reloaded archive
     * would corrupt it, so folding is done by compiling, not merging. */
    s_eng_arch_fold = count > 32;
    if (count && !s_eng_arch_fold) {
        FILE* m = fopen(s_eng_arch_mark, "w");
        if (m) { fclose(m); __atomic_store_n(&s_eng_arch_marked, 1, __ATOMIC_RELEASE); }
    }
    for (NSString* n in names) {
        if (![n hasSuffix:@".bin"]) continue;
        const u32 num = (u32)[n intValue];
        if (num > last) last = num;
        if (s_eng_arch_fold) continue;
        MTLBinaryArchiveDescriptor* d = [MTLBinaryArchiveDescriptor new];
        d.url = [NSURL fileURLWithPath:[NSString stringWithFormat:@"%s/%@", s_eng_arch_dir, n]];
        id<MTLBinaryArchive> a = [s_dev newBinaryArchiveWithDescriptor:d error:&err];
        if (a) [s_eng_arch_set addObject:a];
        else {
            fprintf(stderr, "[rsx engine/metal] pipeline archive %s not usable (%s): dropped\n",
                    n.UTF8String, [[err localizedDescription] UTF8String]);
            unlink(d.url.fileSystemRepresentation);
        }
    }
    s_eng_arch_files = last;
    s_eng_archive = [s_dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&err];
    if (!s_eng_archive)
        fprintf(stderr, "[rsx engine/metal] no pipeline archive: %s\n", [[err localizedDescription] UTF8String]);
}

/* This launch's archive to a new file of the set, then a fresh archive for
 * whatever is compiled next (a serialised archive is never added to again).
 * The file just written joins the set for lookups. The fresh archive is put
 * in place under the lock and the full one serialised outside it: a first
 * launch's warm-up saves ~1,900 pipelines at once, and every build (which
 * takes the lock to add, and to read the set) waited that long. */
static void eng_archive_save(int from_warmup)
{
    if (@available(macOS 11.0, *)) {} else return;
    pthread_mutex_lock(&s_eng_arch_mu);
    if (!s_eng_archive || !s_eng_arch_dir[0] || !s_eng_arch_unsaved) { pthread_mutex_unlock(&s_eng_arch_mu); return; }
    id<MTLBinaryArchive> full = s_eng_archive;
    NSError* err = nil;
    s_eng_archive = [s_dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&err];
    s_eng_arch_unsaved = 0;   /* a failed save is not tried again with the same contents */
    const u32 num = ++s_eng_arch_files;
    pthread_mutex_unlock(&s_eng_arch_mu);
    char path[1200], tmp[1300];
    snprintf(path, sizeof path, "%s/%03u.bin", s_eng_arch_dir, num);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if ([full serializeToURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:tmp]] error:&err]) {
        rename(tmp, path);
        /* The warm-up's archive is on disk: a port waiting for the warm-up
         * (rsx_warmup_set_blocking) lets the game start here. The reload
         * below serves this session only (the next start reads the file)
         * and can take minutes, as noted above: it goes on beside the game. */
        if (from_warmup) __atomic_store_n(&s_wu_running, 0, __ATOMIC_RELEASE);
        MTLBinaryArchiveDescriptor* d = [MTLBinaryArchiveDescriptor new];
        d.url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
        id<MTLBinaryArchive> back = [s_dev newBinaryArchiveWithDescriptor:d error:&err];
        if (back) {
            pthread_mutex_lock(&s_eng_arch_mu);
            [s_eng_arch_set addObject:back];
            pthread_mutex_unlock(&s_eng_arch_mu);
        }
    } else {
        fprintf(stderr, "[rsx engine/metal] pipeline archive not saved: %s\n", [[err localizedDescription] UTF8String]);
        unlink(tmp);
    }
}
/* From the present, once a second or so: pending additions older than 10 s
 * go to disk even when no more arrive -- on a queue of their own, not the
 * present's thread: serialising is ~2 s for the few hundred pipelines a
 * first launch's warm-up adds in 10 s, and done here it froze the frame that
 * long every 10 s (Drakengard 3's 1,898-pipeline list: 1.6-2.5 s stalls at
 * the title). While the warm-up runs, nothing is saved here; it saves once
 * when done. */
static void eng_archive_tick(void)
{
    static time_t last, first_unsaved;
    const time_t now = time(NULL);
    if (now == last) return;
    last = now;
    const u32 pending = __atomic_load_n(&s_eng_arch_unsaved, __ATOMIC_RELAXED);
    if (!pending) { first_unsaved = 0; return; }
    if (!first_unsaved) { first_unsaved = now; return; }
    if (now - first_unsaved < 10) return;
    if (__atomic_load_n(&s_eng_warmup_running, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&s_eng_arch_saving, 1, __ATOMIC_ACQ_REL)) return;
    first_unsaved = 0;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        eng_archive_save(0);
        __atomic_store_n(&s_eng_arch_saving, 0, __ATOMIC_RELEASE);
    });
}

/* A pipeline just COMPILED from pd goes into the archive. One the archive
 * supplied must not be added back: adding a pipeline the archive already
 * holds corrupts it -- every later save fails with "expecting 'fragment'
 * stage in pipeline no. N" (macOS 27, M1 Pro), and the second launch, which
 * gets most of its pipelines from the archive, lost every save that way.
 * Timing cannot tell the two apart (Metal's own cache makes a compile as
 * quick as a load), so eng_pipeline_state asks the archive first. */
static void eng_archive_add(MTLRenderPipelineDescriptor* pd)
{
    if (!s_eng_archive || s_eng_arch_broken) return;
    if (@available(macOS 11.0, *)) {
        pthread_mutex_lock(&s_eng_arch_mu);
        NSError* err = nil;
        if ([s_eng_archive addRenderPipelineFunctionsWithDescriptor:pd error:&err]) {
            s_eng_arch_added++;
            s_eng_arch_unsaved++;   /* written out by eng_archive_tick (10 s) or at shutdown */
        } else {
            s_eng_arch_broken = 1;
            fprintf(stderr, "[rsx engine/metal] pipeline archive: cannot add pipelines (%s); compiled pipelines stay in Metal's own cache only\n",
                    [[err localizedDescription] UTF8String]);
        }
        pthread_mutex_unlock(&s_eng_arch_mu);
    }
}

/* The list: a line is "p1 <vs hash> <ps hash> <wpos> <layout count> <stride>
 * <rt fmt> <rt count> <n> <n words of render state>". */
#define ENG_RS_WORDS ((u32)(sizeof(rsx_be_render_state) / 4u))
static void eng_list_line(char* out, size_t n, u64 vs, u64 ps, int wpos, u32 lcount, u32 stride,
                          u32 rt_fmt, u32 rt_count, const rsx_be_render_state* rs)
{
    int k = snprintf(out, n, "p1 %016llx %016llx %d %u %u %u %u %u", (unsigned long long)vs,
                     (unsigned long long)ps, wpos ? 1 : 0, lcount, stride, rt_fmt, rt_count, ENG_RS_WORDS);
    const u32* w = (const u32*)rs;
    for (u32 i = 0; i < ENG_RS_WORDS && k > 0 && (size_t)k < n - 12; i++)
        k += snprintf(out + k, n - (size_t)k, " %08x", w[i]);
}
static int eng_list_known(u64 h)   /* under s_eng_arch_mu */
{
    for (u32 i = 0; i < s_eng_list_known_n; i++) if (s_eng_list_known[i] == h) return 1;
    if (s_eng_list_known_n == s_eng_list_known_cap) {
        const u32 c = s_eng_list_known_cap ? s_eng_list_known_cap * 2 : 1024;
        u64* nk = (u64*)realloc(s_eng_list_known, c * sizeof *nk);
        if (!nk) return 1;
        s_eng_list_known = nk; s_eng_list_known_cap = c;
    }
    s_eng_list_known[s_eng_list_known_n++] = h;
    return 0;
}
static void eng_list_path(char* out, size_t n)
{
    char parent[1024];
    const char* e = getenv("PS3RECOMP_PIPELINE_LIST");
    if (e && *e) snprintf(out, n, "%s", e);
    else if (eng_cache_parent(parent, sizeof parent)) snprintf(out, n, "%s/pipelines.list", parent);
    else out[0] = 0;
}
static void eng_list_record(const char* line)
{
    pthread_mutex_lock(&s_eng_arch_mu);
    if (!eng_list_known(fnv1a64(line, (u32)strlen(line), 1469598103934665603ull))) {
        if (!s_eng_list) {
            char path[1200];
            eng_list_path(path, sizeof path);
            if (path[0]) s_eng_list = fopen(path, "a");
        }
        if (s_eng_list) { fprintf(s_eng_list, "%s\n", line); fflush(s_eng_list); }
    }
    pthread_mutex_unlock(&s_eng_arch_mu);
}

/* The render pipeline descriptor a pipeline is made from, shared by the
 * engine's creates and the warm-up. */
static MTLRenderPipelineDescriptor* eng_pipeline_descriptor(id<MTLFunction> vs, id<MTLFunction> fs,
                                                            u32 layout_count, u32 vertex_stride,
                                                            rsx_be_format rt_fmt, u32 rt_count,
                                                            const rsx_be_render_state* rs)
{
    /* Attribute index is the layout SLOT, not the guest's ATTRn number.
     * glslang numbers an HLSL input struct's members in DECLARATION order --
     * a compact VSInput declaring ATTR0 and ATTR3 puts a3 at location 1 --
     * and spirv-cross carries those locations into [[attribute(n)]]. The two
     * agree for the all-sixteen layout, where slot is the attribute number,
     * which is why the vtable path above can index by either. */
    MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
    for (u32 slot = 0; slot < layout_count; slot++) {
        vd.attributes[slot].format      = MTLVertexFormatFloat4;
        vd.attributes[slot].offset      = (NSUInteger)(slot * 16u);
        vd.attributes[slot].bufferIndex = MTL_VB_INDEX;
    }
    vd.layouts[MTL_VB_INDEX].stride = vertex_stride;
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction   = vs;
    pd.fragmentFunction = fs;
    pd.vertexDescriptor = vd;
    pd.depthAttachmentPixelFormat   = MTL_DEPTH_FORMAT;
    pd.stencilAttachmentPixelFormat = MTL_DEPTH_FORMAT;
    /* nv40 COLOR_MASK byte layout: B=[0:7] G=[8:15] R=[16:23] A=[24:31], any
     * nonzero byte turning that channel on. */
    MTLColorWriteMask wm = MTLColorWriteMaskNone;
    if ((rs->color_mask >>  0) & 0xFF) wm |= MTLColorWriteMaskBlue;
    if ((rs->color_mask >>  8) & 0xFF) wm |= MTLColorWriteMaskGreen;
    if ((rs->color_mask >> 16) & 0xFF) wm |= MTLColorWriteMaskRed;
    if ((rs->color_mask >> 24) & 0xFF) wm |= MTLColorWriteMaskAlpha;
    /* Target A takes COLOR_MASK and BLEND_ENABLE; targets B..D their own
     * nibble of COLOR_MASK_MRT (A,R,G,B at bits 0..3) and bit of
     * BLEND_ENABLE_MRT (RPCS3 color_mask_*(index), blend_enabled_surface_*).
     * Giving every target A's state was wrong both ways: inFAMOUS 2's light
     * volumes add into A with B and C masked off, and that added every light
     * into the G-buffer (the blown-white props and the rectangles round each
     * light); its material passes write B and C's alpha, which A's mask left
     * stale. The count is rt_count, the set the engine resolved, and the
     * fragment function's own output count is whatever its program exports;
     * Metal accepts either side being the larger one. */
    for (u32 r = 0; r < rt_count; r++) {
        MTLRenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[r];
        ca.pixelFormat = eng_pixel_format(rt_fmt);
        MTLColorWriteMask twm = wm;
        int tblend = rs->blend_enable != 0;
        /* PS3RECOMP_METAL_MRT_MASK: 1 (default) the hardware rule above;
         * 0 target A's state everywhere, the old behaviour, to bisect a title
         * that depended on it; 2 only a target the guest masks off entirely
         * is off, with per-target blend. */
        static int mrt_mode = -1;
        if (mrt_mode < 0) { const char* e = getenv("PS3RECOMP_METAL_MRT_MASK"); mrt_mode = e ? atoi(e) : 1; }
        if (r > 0 && mrt_mode != 0) {
            const u32 nib = (rs->color_mask_mrt >> (r * 4)) & 0xFu;
            if (mrt_mode == 1 || nib == 0) {
                twm = MTLColorWriteMaskNone;
                if (nib & 1u) twm |= MTLColorWriteMaskAlpha;
                if (nib & 2u) twm |= MTLColorWriteMaskRed;
                if (nib & 4u) twm |= MTLColorWriteMaskGreen;
                if (nib & 8u) twm |= MTLColorWriteMaskBlue;
            }
            tblend = (rs->blend_mrt >> r) & 1u;
        }
        ca.writeMask   = twm;
        if (tblend) {
            ca.blendingEnabled             = YES;
            ca.sourceRGBBlendFactor        = blend_factor_to_metal(rs->sf_rgb);
            ca.destinationRGBBlendFactor   = blend_factor_to_metal(rs->df_rgb);
            ca.sourceAlphaBlendFactor      = blend_factor_to_metal(rs->sf_a);
            ca.destinationAlphaBlendFactor = blend_factor_to_metal(rs->df_a);
            ca.rgbBlendOperation           = blend_equation_to_metal(rs->eq_rgb);
            ca.alphaBlendOperation         = blend_equation_to_metal(rs->eq_a);
        }
    }
    eng_archive_open();
    return pd;
}

/* A pipeline is built: the launch with the archives loaded is a good one
 * (eng_archive_open_locked's <dir>/launch). */
static void eng_archive_built(void)
{
    if (__atomic_load_n(&s_eng_arch_marked, __ATOMIC_ACQUIRE) &&
        __atomic_exchange_n(&s_eng_arch_marked, 0, __ATOMIC_ACQ_REL))
        unlink(s_eng_arch_mark);
}

/* The pipeline state for pd: from the archive when it holds one (a lookup
 * that fails rather than compiles on a miss), else compiled and added. */
static id<MTLRenderPipelineState> eng_pipeline_state(MTLRenderPipelineDescriptor* pd, NSError** err)
{
    id<MTLRenderPipelineState> pso = nil;
    if (@available(macOS 11.0, *)) {
        pthread_mutex_lock(&s_eng_arch_mu);
        NSArray* set = s_eng_arch_set.count ? [s_eng_arch_set copy] : nil;
        pthread_mutex_unlock(&s_eng_arch_mu);
        if (set) {
            NSError* miss = nil;
            pd.binaryArchives = set;
            pso = [s_dev newRenderPipelineStateWithDescriptor:pd
                                                      options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                   reflection:nil error:&miss];
            pd.binaryArchives = @[];
            if (pso) { __atomic_add_fetch(&s_eng_arch_hits, 1, __ATOMIC_RELAXED); eng_archive_built(); return pso; }
        }
    }
    struct timespec t0, t1;
    timespec_get(&t0, TIME_UTC);
    pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:err];
    timespec_get(&t1, TIME_UTC);
    if (pso) { eng_archive_add(pd); eng_archive_built(); }
    { static int log = -1; if (log < 0) log = getenv("RSX_PIPE_LOG") ? 1 : 0;
      if (log) fprintf(stderr, "[rsx engine/metal] pipeline compiled in %.1f ms\n",
                       (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6); }
    return pso;
}

/* ---- the launch warm-up -------------------------------------------------- */
typedef struct { u64 vs, ps; u32 wpos, lcount, stride, rt_fmt, rt_count; rsx_be_render_state rs; } EngListEntry;

static int eng_list_parse(const char* line, EngListEntry* e)
{
    unsigned long long vs, ps; unsigned wpos, lc, st, fmt, rc, n; int used = 0;
    if (sscanf(line, "p1 %llx %llx %u %u %u %u %u %u%n", &vs, &ps, &wpos, &lc, &st, &fmt, &rc, &n, &used) != 8) return 0;
    if (n != ENG_RS_WORDS || !lc || lc > 16 || !st || rc > RSX_BE_MAX_COLOR_TARGETS) return 0;
    u32* w = (u32*)&e->rs;
    const char* q = line + used;
    for (u32 k = 0; k < n; k++) {
        unsigned v; int m = 0;
        if (sscanf(q, " %x%n", &v, &m) != 1) return 0;
        w[k] = v; q += m;
    }
    e->vs = vs; e->ps = ps; e->wpos = wpos; e->lcount = lc; e->stride = st; e->rt_fmt = (u32)fmt; e->rt_count = rc;
    return 1;
}

/* Build every pipeline the list names, on all cores, from the MSL cache and
 * the archive: nothing the game asks for afterwards has to be compiled. The
 * pipelines themselves are not kept -- the engine's own create finds the
 * functions in the table and the pipeline state in the archive, both
 * instant -- so the table is untouched by the warm-up. */
/* The warm-up's answers for a port's "preparing shaders" bar (rsx_warmup.h):
 * the list's entries, how many are ready or given up, whether it runs; skip
 * leaves the entries not begun to be built when first drawn. */
#include "rsx_warmup.h"
static u32 s_wu_total, s_wu_done, s_wu_failed;
static int s_wu_running, s_wu_skip;
static int eng_wu_progress(rsx_warmup_state* out)
{
    out->total = __atomic_load_n(&s_wu_total, __ATOMIC_ACQUIRE);
    out->built = __atomic_load_n(&s_wu_done, __ATOMIC_ACQUIRE);
    out->failed = __atomic_load_n(&s_wu_failed, __ATOMIC_ACQUIRE);
    out->running = __atomic_load_n(&s_wu_running, __ATOMIC_ACQUIRE);
    return 1;
}
static void eng_wu_skip(void) { __atomic_store_n(&s_wu_skip, 1, __ATOMIC_RELEASE); }
static void eng_warmup_run(void)
{
    char path[1200];
    eng_list_path(path, sizeof path);
    if (!path[0]) return;
    FILE* f = fopen(path, "r");
    if (!f) return;
    EngListEntry* list = NULL; u32 n = 0, cap = 0;
    char line[1200];
    pthread_mutex_lock(&s_eng_arch_mu);
    while (fgets(line, sizeof line, f)) {
        char* nl = strchr(line, '\n'); if (nl) *nl = 0;
        if (eng_list_known(fnv1a64(line, (u32)strlen(line), 1469598103934665603ull))) continue;
        EngListEntry e;
        if (!eng_list_parse(line, &e)) continue;
        if (n == cap) { cap = cap ? cap * 2 : 256; list = (EngListEntry*)realloc(list, cap * sizeof *list); if (!list) { n = 0; break; } }
        list[n++] = e;
    }
    pthread_mutex_unlock(&s_eng_arch_mu);
    fclose(f);
    if (!n) { free(list); return; }
    struct timespec t0, t1;
    timespec_get(&t0, TIME_UTC);
    const u32 funcs0 = s_eng_func_count, hits0 = s_eng_arch_hits, added0 = s_eng_arch_added;
    __block u32 built = 0, no_msl = 0, failed = 0;
    __atomic_store_n(&s_wu_total, n, __ATOMIC_RELEASE);   /* (registered, running, by eng_warmup_start) */
    /* PS3RECOMP_METAL_WARMUP_DELAY_US=<n>: a test's -- n us more per entry, a
     * slow first start (macOS's own Metal cache makes a warm one 0.3 s) for
     * the port's "Preparing shaders" bar to show. */
    const char* dly = getenv("PS3RECOMP_METAL_WARMUP_DELAY_US");
    const useconds_t delay_us = dly ? (useconds_t)atoi(dly) : 0;
    /* under the game beside it; at the game's own class while it waits (rsx_warmup_set_blocking) */
    dispatch_apply(n, dispatch_get_global_queue(rsx_warmup_blocking() ? QOS_CLASS_USER_INITIATED : QOS_CLASS_UTILITY, 0),
                   ^(size_t k) {
        if (__atomic_load_n(&s_wu_skip, __ATOMIC_ACQUIRE)) return;   /* built when first drawn */
        if (delay_us) usleep(delay_us);
        @autoreleasepool {
            const EngListEntry* e = &list[k];
            id<MTLFunction> vs = eng_function_from_cache(e->vs, RSX_SHADER_STAGE_VERTEX, "vp");
            id<MTLFunction> fs = eng_function_from_cache(e->ps, RSX_SHADER_STAGE_FRAGMENT, "fp");
            if (!vs || !fs) {
                __atomic_add_fetch(&no_msl, 1, __ATOMIC_RELAXED);
                __atomic_add_fetch(&s_wu_failed, 1, __ATOMIC_RELEASE);
                return;
            }
            MTLRenderPipelineDescriptor* pd = eng_pipeline_descriptor(vs, fs, e->lcount, e->stride, (rsx_be_format)e->rt_fmt,
                                                                      e->rt_count ? e->rt_count : 1, &e->rs);
            NSError* err = nil;
            id<MTLRenderPipelineState> pso = eng_pipeline_state(pd, &err);
            if (pso) { __atomic_add_fetch(&built, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&s_wu_done, 1, __ATOMIC_RELEASE); }
            else { __atomic_add_fetch(&failed, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&s_wu_failed, 1, __ATOMIC_RELEASE); }
        }
    });
    timespec_get(&t1, TIME_UTC);
    /* s_wu_running stays 1 until the archive is written (eng_archive_save,
     * eng_warmup_start): a port that waits for the warm-up waits for that */
    eng_archive_save(1);
    if (s_eng_arch_fold) {
        pthread_mutex_lock(&s_eng_arch_mu);
        NSArray<NSString*>* names = [NSFileManager.defaultManager contentsOfDirectoryAtPath:[NSString stringWithUTF8String:s_eng_arch_dir] error:nil];
        char keep[1200];
        snprintf(keep, sizeof keep, "%03u.bin", s_eng_arch_files);
        u32 removed = 0;
        for (NSString* n in names)
            if ([n hasSuffix:@".bin"] && ![n isEqualToString:[NSString stringWithUTF8String:keep]]) {
                char path[1300]; snprintf(path, sizeof path, "%s/%s", s_eng_arch_dir, n.UTF8String);
                if (unlink(path) == 0) removed++;
            }
        s_eng_arch_fold = 0;
        pthread_mutex_unlock(&s_eng_arch_mu);
        fprintf(stderr, "[rsx engine/metal] pipeline archives folded into one file (%u removed)\n", removed);
    }
    fprintf(stderr, "[rsx engine/metal] warm-up: %u of %u listed pipelines ready in %.1f s "
            "(%u functions compiled, %u pipelines from the archives, %u compiled and kept, %u without cached MSL, %u failed)\n",
            built, n, (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9,
            s_eng_func_count - funcs0, s_eng_arch_hits - hits0, s_eng_arch_added - added0,
            no_msl, failed);
    free(list);
}

/* From init, once the device and the translator are up: the warm-up runs on
 * a background thread while the title boots. PS3RECOMP_METAL_WARMUP=0 skips
 * it (the replay harness does not need it). */
static void eng_warmup_start(void)
{
    const char* e = getenv("PS3RECOMP_METAL_WARMUP");
    if ((e && *e == '0') || !s_guest_shaders || !eng_msl_cache_dir()) return;
    __atomic_store_n(&s_eng_warmup_running, 1, __ATOMIC_RELEASE);
    /* registered here, before the list is read on the queue: a port that
     * waits for the warm-up from the backend's start on sees it (total 0
     * until the list is read) */
    __atomic_store_n(&s_wu_total, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_wu_running, 1, __ATOMIC_RELEASE);
    rsx_warmup_register(eng_wu_progress, eng_wu_skip);
    dispatch_async(dispatch_get_global_queue(rsx_warmup_blocking() ? QOS_CLASS_USER_INITIATED : QOS_CLASS_UTILITY, 0), ^{
        eng_warmup_run();
        __atomic_store_n(&s_eng_warmup_running, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_wu_running, 0, __ATOMIC_RELEASE);   /* built and saved, or nothing listed */
    });
}

static u32 eng_pipeline_create(void* user, const char* vs_hlsl, const char* ps_hlsl,
                               const rsx_be_render_state* rs,
                               const rsx_vertex_layout_plan* layout,
                               u32 vertex_stride, rsx_be_format rt_fmt,
                               u32 rt_count)
{
    /* The compiles run unlocked (several build workers at once, and the
     * warm-up); the table insert at the end takes the lock. */
    u32 h;
    @autoreleasepool {
        h = eng_pipeline_create_locked(user, vs_hlsl, ps_hlsl, rs, layout, vertex_stride, rt_fmt, rt_count);
    }
    return h;
}
static u32 eng_pipeline_create_locked(void* user, const char* vs_hlsl, const char* ps_hlsl,
                                      const rsx_be_render_state* rs,
                                      const rsx_vertex_layout_plan* layout,
                                      u32 vertex_stride, rsx_be_format rt_fmt,
                                      u32 rt_count)
{
    (void)user;
    if (!s_dev || !s_guest_shaders || !vertex_stride) return 0;
    if (!rt_count) rt_count = 1;
    if (rt_count > RSX_BE_MAX_COLOR_TARGETS) rt_count = RSX_BE_MAX_COLOR_TARGETS;
    if (s_eng_pipe_count >= ENG_MAX_PIPES) return 0;
    id<MTLFunction> vs = eng_function(vs_hlsl, RSX_SHADER_STAGE_VERTEX, "vp");
    if (!vs) return 0;
    id<MTLFunction> fs = eng_function(ps_hlsl, RSX_SHADER_STAGE_FRAGMENT, "fp");
    if (!fs) return 0;
    /* WPOS at the internal resolution: eng_wpos_function. */
    const int reads_wpos = strstr(ps_hlsl, "input.position") != NULL;
    { static int log = -1; if (log < 0) log = getenv("RSX_PIPE_LOG") ? 1 : 0;
      if (log && reads_wpos) fprintf(stderr, "[rsx engine/metal] pipeline %u reads WPOS\n", s_eng_pipe_count + 1); }
    id<MTLFunction> fs_scaled = (reads_wpos && s_eng_scale != 1.0f) ? eng_wpos_function(ps_hlsl, s_eng_scale) : nil;

    MTLRenderPipelineDescriptor* pd = eng_pipeline_descriptor(vs, fs, layout->count, vertex_stride, rt_fmt, rt_count, rs);
    NSError* err = nil;
    id<MTLRenderPipelineState> pso = eng_pipeline_state(pd, &err);
    if (!pso) {
        fprintf(stderr, "[rsx engine/metal] pipeline state failed: %s\n",
                [[err localizedDescription] UTF8String]);
        return 0;
    }
    id<MTLRenderPipelineState> pso_scaled = nil;
    if (fs_scaled) {
        pd.fragmentFunction = fs_scaled;
        pso_scaled = eng_pipeline_state(pd, &err);
        pd.fragmentFunction = fs;
    }
    const u64 vs_h = fnv1a64(vs_hlsl, (u32)strlen(vs_hlsl), 1469598103934665603ull);
    const u64 ps_h = fnv1a64(ps_hlsl, (u32)strlen(ps_hlsl), 1469598103934665603ull);
    {   /* the list, for the next launch's warm-up */
        char line[1024];
        eng_list_line(line, sizeof line, vs_h, ps_h, reads_wpos, layout->count, vertex_stride, rt_fmt, rt_count, rs);
        eng_list_record(line);
    }

    /* Depth and stencil are pipeline state in D3D12 and an encoder object in
     * Metal, so the engine's render state splits here rather than upstream. */
    MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = rs->depth_test ? gcm_compare_to_metal(rs->depth_func)
                                             : MTLCompareFunctionAlways;
    dd.depthWriteEnabled    = (rs->depth_test && rs->depth_write) ? YES : NO;
    if (rs->stencil_enable) {
        MTLStencilDescriptor* fsd = [MTLStencilDescriptor new];
        fsd.stencilCompareFunction    = gcm_compare_to_metal(rs->s_func);
        fsd.stencilFailureOperation   = gcm_stencil_op_to_metal(rs->s_fail);
        fsd.depthFailureOperation     = gcm_stencil_op_to_metal(rs->s_zfail);
        fsd.depthStencilPassOperation = gcm_stencil_op_to_metal(rs->s_zpass);
        fsd.readMask                  = rs->s_func_mask & 0xFFu;
        fsd.writeMask                 = rs->s_write_mask & 0xFFu;
        dd.frontFaceStencil = fsd;
        if (rs->stencil_two_sided) {
            MTLStencilDescriptor* bsd = [MTLStencilDescriptor new];
            bsd.stencilCompareFunction    = gcm_compare_to_metal(rs->bs_func);
            bsd.stencilFailureOperation   = gcm_stencil_op_to_metal(rs->bs_fail);
            bsd.depthFailureOperation     = gcm_stencil_op_to_metal(rs->bs_zfail);
            bsd.depthStencilPassOperation = gcm_stencil_op_to_metal(rs->bs_zpass);
            bsd.readMask                  = rs->s_func_mask & 0xFFu;
            bsd.writeMask                 = rs->s_write_mask & 0xFFu;
            dd.backFaceStencil = bsd;
        } else {
            /* Two-sided off: nv40 applies the front state to both faces. */
            dd.backFaceStencil = fsd;
        }
    }
    id<MTLDepthStencilState> ds = [s_dev newDepthStencilStateWithDescriptor:dd];
    if (!ds) return 0;

    EngPipeline np = {0};
    np.pso = pso;
    np.pso_scaled = pso_scaled;
    np.ds  = ds;
    np.ps_wpos = reads_wpos ? strdup(ps_hlsl) : NULL;
    np.fs = fs;
    np.fs_scaled = fs_scaled;
    np.pd = pd;
    for (int a = 0; a < 2; a++) for (int b = 0; b < 3; b++) np.pso_ms[a][b] = nil;
    np.hdr_plane = strstr(ps_hlsl, "rsx_hdr_plane") != NULL;
    np.dwrite = rs->depth_test && rs->depth_write;
    np.vs_text = (g_rsx_motion_on && np.dwrite) ? strdup(vs_hlsl) : NULL;
    np.vs_h = vs_h;
    np.ps_h = ps_h;
    np.zwrite = (rs->depth_test && rs->depth_write) ||
                (rs->stencil_enable && (rs->s_write_mask & 0xFFu));
    np.wall0  = pd.colorAttachments[0].writeMask == MTLColorWriteMaskAll;
    np.blend0 = pd.colorAttachments[0].blendingEnabled ? 1 : 0;
    np.ztest  = rs->depth_test || rs->stencil_enable;
    /* CULL_FACE FRONT=0x0404 BACK=0x0405 FRONT_AND_BACK=0x0408 (front here,
     * as in the D3D12 engine); FRONT_FACE CW=0x0900 CCW=0x0901. */
    np.cull = MTLCullModeNone;
    if (rs->cull_enable && rs->cull_face)
        np.cull = (rs->cull_face == 0x0404u || rs->cull_face == 0x0408u)
                      ? MTLCullModeFront
                      : (rs->cull_face == 0x0405u ? MTLCullModeBack
                                                  : MTLCullModeNone);
    np.winding = (rs->front_face == 0x0901u)
                     ? MTLWindingCounterClockwise
                     : MTLWindingClockwise;
    np.clip = rs->depth_clamp ? MTLDepthClipModeClamp : MTLDepthClipModeClip;
    /* Into the table under the lock, the count last: anything walking the
     * table (eng_rescale, the MSAA twins) sees whole entries. */
    pthread_mutex_lock(&s_eng_pipe_mu);
    if (s_eng_pipe_count >= ENG_MAX_PIPES) {
        pthread_mutex_unlock(&s_eng_pipe_mu); free(np.ps_wpos); free(np.vs_text); return 0;
    }
    const u32 slot = s_eng_pipe_count;
    s_eng_pipe[slot] = np;
    __atomic_store_n(&s_eng_pipe_count, slot + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s_eng_pipe_mu);
    return slot + 1;
}

static void eng_pipeline_release(void* user, u32 pipeline)
{
    pthread_mutex_lock(&s_eng_pipe_mu);
    (void)user;
    if (pipeline && pipeline <= s_eng_pipe_count) {
        s_eng_pipe[pipeline - 1].pso = nil;
        s_eng_pipe[pipeline - 1].pso_scaled = nil;
        s_eng_pipe[pipeline - 1].ds  = nil;
        free(s_eng_pipe[pipeline - 1].ps_wpos);
        s_eng_pipe[pipeline - 1].ps_wpos = NULL;
        s_eng_pipe[pipeline - 1].fs = s_eng_pipe[pipeline - 1].fs_scaled = nil;
        s_eng_pipe[pipeline - 1].pd = nil;
        for (int a = 0; a < 2; a++) for (int b = 0; b < 3; b++) s_eng_pipe[pipeline - 1].pso_ms[a][b] = nil;
        s_eng_pipe[pipeline - 1].pso_plane[0] = s_eng_pipe[pipeline - 1].pso_plane[1] = nil;
        free(s_eng_pipe[pipeline - 1].vs_text);
        s_eng_pipe[pipeline - 1].vs_text = NULL;
        s_eng_pipe[pipeline - 1].vel_pso = nil;
    }
    pthread_mutex_unlock(&s_eng_pipe_mu);
}

/* ---- per-draw binding ---------------------------------------------------- */

/* RSX_ANISO=<1..16> (default 16): anisotropic filtering for the textures the
 * title filters linearly and mipmaps -- the world's ground and walls, which
 * the RSX's own trilinear blurs at a glancing angle -- as rsx_d3d12_engine.c.
 * Only for a guest texture with a real mip chain bound to a linear,
 * mipmapped sampler: render targets, their views and snapshots (shadow maps,
 * packed depth, post-process inputs) carry data that spreading samples
 * corrupts. 1 is off. The level is part of the sampler key, so a change
 * (the Graphics Settings page writes g_rsx_aniso) takes effect at the next
 * bind. */
int g_rsx_aniso;          /* 0 until read from RSX_ANISO */
int g_eng_aniso_on = 1;   /* the host A/B (DOD3_AB=aniso) flips it */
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
static int eng_aniso_tex(u32 handle)
{
    return handle && handle <= s_eng_obj_count && s_eng_obj_mipped[handle - 1];
}

static int eng_sampler_slot(const rsx_be_sampler_desc* d, int aniso_ok)
{
    aniso_ok = aniso_ok && g_eng_aniso_on && eng_aniso() > 1 && d->min_linear && d->mag_linear && d->mip_present;
    const u64 key = ((u64)(aniso_ok ? eng_aniso() : 0) << 56)
                  | (u64)d->min_linear | ((u64)d->mag_linear << 1)
                  | ((u64)d->mip_linear << 2) | ((u64)d->mip_present << 3)
                  | ((u64)d->wrap_s << 4) | ((u64)d->wrap_t << 8)
                  | ((u64)d->wrap_r << 12)
                  | ((u64)(u32)(d->min_lod * 256.0f) << 16)
                  | ((u64)(u32)(d->max_lod * 256.0f) << 32)
                  | ((u64)(d->border & 3u) << 61);   /* above the anisotropy (bits 56..60) */
    for (u32 i = 0; i < s_eng_samp_count; i++)
        if (s_eng_samp[i].key == key) return (int)i;
    if (s_eng_samp_count >= ENG_MAX_SAMPLERS) return -1;
    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    sd.minFilter = d->min_linear ? MTLSamplerMinMagFilterLinear
                                 : MTLSamplerMinMagFilterNearest;
    sd.magFilter = d->mag_linear ? MTLSamplerMinMagFilterLinear
                                 : MTLSamplerMinMagFilterNearest;
    sd.mipFilter = !d->mip_present ? MTLSamplerMipFilterNotMipmapped
                 : d->mip_linear   ? MTLSamplerMipFilterLinear
                                   : MTLSamplerMipFilterNearest;
    sd.lodMinClamp = d->min_lod;
    sd.lodMaxClamp = d->max_lod;
    sd.sAddressMode = gcm_wrap_to_metal(d->wrap_s);
    sd.tAddressMode = gcm_wrap_to_metal(d->wrap_t);
    sd.rAddressMode = gcm_wrap_to_metal(d->wrap_r);
    /* SET_TEXTURE_BORDER_COLOR as far as Metal can say it (see
     * rsx_be_sampler_desc.border): a depth map's 1.0 border is opaque white,
     * and a colour Metal has no constant for clamps to the edge texel, which
     * is nearer to it than black. */
    if (d->border == 3) {
        if (sd.sAddressMode == MTLSamplerAddressModeClampToBorderColor) sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
        if (sd.tAddressMode == MTLSamplerAddressModeClampToBorderColor) sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        if (sd.rAddressMode == MTLSamplerAddressModeClampToBorderColor) sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
    }
    sd.borderColor  = d->border == 2 ? MTLSamplerBorderColorOpaqueWhite
                    : d->border == 1 ? MTLSamplerBorderColorOpaqueBlack
                                     : MTLSamplerBorderColorTransparentBlack;
    if (aniso_ok) sd.maxAnisotropy = (NSUInteger)eng_aniso();
    id<MTLSamplerState> s = [s_dev newSamplerStateWithDescriptor:sd];
    if (!s) return -1;
    const int slot = (int)s_eng_samp_count++;
    s_eng_samp[slot].key  = key;
    s_eng_samp[slot].samp = s;
    return slot;
}

static void eng_bind_targets(void* user, const u32* surfaces, u32 count,
                             u32 depth)
{
    (void)user;
    if (count > RSX_BE_MAX_COLOR_TARGETS) count = RSX_BE_MAX_COLOR_TARGETS;
    /* RSX_EARLY_COMMIT=<records>: at a pass boundary with at least this many
     * records waiting, commit them now (eng_commit_async). Off by default: it
     * moved six pixels of one regression frame by 1-3 levels for a reason not
     * yet understood, and the live gain was within the noise. The draw's own
     * constants are staged after this, into the next arena. */
    { static u32 thresh = ~0u;
      if (thresh == ~0u) { const char* e = getenv("RSX_EARLY_COMMIT"); thresh = e ? (u32)atoi(e) : 0u; }
      if (thresh && s_eng_rec_count >= thresh) {
          int same = s_eng_pending.nrt == count && s_eng_pending.depth == depth;
          for (u32 i = 0; same && i < count; i++) same = s_eng_pending.rt[i] == surfaces[i];
          if (!same) eng_commit_async();
      } }
    for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS; i++)
        s_eng_pending.rt[i] = (i < count) ? surfaces[i] : 0;
    s_eng_pending.nrt   = count;
    s_eng_pending.depth = depth;
}

static void eng_bind_pipeline(void* user, u32 pipeline)
{ (void)user; s_eng_pending.pipeline = pipeline; }

/* The block is 512 rows and a tail, 8 KB a draw; a vertex program reads
 * only the rows g_rsx_vs_rows names (16 in 3 runs at the median) and the
 * tail, so only those are copied. The arena keeps the block's full size and
 * offsets; the rows not copied hold whatever the arena held, and nothing
 * reads them. In Ch.5 "One" the whole-block copy was 5-7% of the walker
 * thread's busy time. */
static void eng_bind_vs_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    const u32 body = RSX_DSP_NUM_CONSTANTS * 16u;
    const rsx_vs_rows* rows = &g_rsx_vs_rows;
    u64 sig = 0;
    if (rows->n && bytes > body) {
        u32 off = 0;
        if (eng_stage_reserve(bytes, &off)) {
            u8* dst = s_eng_stage + off;
            const u8* src = (const u8*)data;
            for (u32 k = 0; k < rows->n; k++)
                memcpy(dst + (size_t)rows->lo[k] * 16u, src + (size_t)rows->lo[k] * 16u, (size_t)rows->cnt[k] * 16u);
            memcpy(dst + body, src + body, bytes - body);
            s_eng_pending.vs_cb_off = off;
            sig = rows->sig;
        } else
            bytes = 0;
    } else {
        if (!eng_stage_copy(data, bytes, &s_eng_pending.vs_cb_off)) bytes = 0;
    }
    s_eng_pending.vs_cb_bytes = bytes;
    /* The copy may have submitted (a full arena), so read the count after. */
    s_eng_vs_cb_seq = s_eng_submit_seq;
    s_eng_vs_cb_off = s_eng_pending.vs_cb_off;
    s_eng_vs_cb_bytes = bytes;
    s_eng_vs_cb_sig = sig;
}

/* The vertex constants the next draw had in the last frame (object motion,
 * while g_rsx_motion_on). */
static void eng_bind_vs_constants_prev(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!eng_stage_copy(data, bytes, &s_eng_pending.vsp_off)) bytes = 0;
    s_eng_pending.vsp_bytes = bytes;
    s_eng_pending.vsp_frame = s_eng_present_no;
}

static int eng_reuse_vs_constants(void* user)
{
    (void)user;
    if (s_eng_vs_cb_seq != s_eng_submit_seq || !s_eng_vs_cb_bytes) return 0;
    /* A block of some rows serves only a program that reads the same rows. */
    if (s_eng_vs_cb_sig && s_eng_vs_cb_sig != g_rsx_vs_rows.sig) return 0;
    s_eng_pending.vs_cb_off = s_eng_vs_cb_off;
    s_eng_pending.vs_cb_bytes = s_eng_vs_cb_bytes;
    return 1;
}

static void eng_bind_ps_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!eng_stage_copy(data, bytes, &s_eng_pending.ps_cb_off)) bytes = 0;
    s_eng_pending.ps_cb_bytes = bytes;
}

static void eng_bind_textures(void* user, const u32* textures,
                              const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        s_eng_pending.tex[u]  = ((mask >> u) & 1u) ? textures[u] : 0;
        s_eng_pending.samp[u] = ((mask >> u) & 1u) ? eng_sampler_slot(&samplers[u], eng_aniso_tex(textures[u])) : -1;
    }
}

static void eng_bind_vertex_textures(void* user, const u32* textures,
                                     const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) {
        s_eng_pending.vtex[u]  = ((mask >> u) & 1u) ? textures[u] : 0;
        s_eng_pending.vsamp[u] = ((mask >> u) & 1u) ? eng_sampler_slot(&samplers[u], 0) : -1;
    }
}

static void eng_set_viewport(void* user, float x, float y, float w, float h)
{
    (void)user;
    s_eng_pending.vp[0] = x; s_eng_pending.vp[1] = y;   /* guest pixels; scaled  */
    s_eng_pending.vp[2] = w; s_eng_pending.vp[3] = h;   /* per pass when encoded */
}

static void eng_set_scissor(void* user, u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    s_eng_pending.sc[0] = x; s_eng_pending.sc[1] = y;
    s_eng_pending.sc[2] = w; s_eng_pending.sc[3] = h;
}

static void eng_set_stencil_ref(void* user, u32 ref)
{ (void)user; s_eng_pending.stencil_ref = ref; }

/* Polygon offset. glPolygonOffset's units are steps of the guest depth
 * buffer, 2^-16 for Z16 and 2^-24 for Z24S8. Metal's depthBias on the
 * Depth32Float targets is in steps of 2^(e-23) for a primitive whose largest
 * depth has exponent e: 2^-24 over [0.5, 1), where nearly all of a
 * perspective scene's depth sits, so Z24 units carry over as they are and a
 * Z16 unit is 256 of them. */
static void eng_set_depth_bias(void* user, float slope, float units, u32 depth_bits)
{
    (void)user;
    s_eng_pending.depth_slope = slope;
    s_eng_pending.depth_bias  = depth_bits == 16u ? units * 256.0f : units;
}

/* ---- two sizes, and MetalFX's temporal upscaler (RSX_UPSCALE=metalfx) --------
 *
 * As rsx_d3d12_engine.c's "two sizes" and "temporal". With the upscaler on,
 * RSX_SCALE stays the frame's size (s_eng_out_scale) and every target is made
 * at s_eng_scale = RSX_SCALE x the scene's fraction (RSX_UPSCALE_QUALITY;
 * unset: quality, 1/1.5; at most 3 times smaller, MetalFX's limit). A display
 * buffer -- a surface that has been presented -- then has a second image,
 * `out`, at the frame's size: an object of its own whose guest size is the
 * buffer's, so eng_obj_fx gives its draws the frame's scale. The buffer's
 * first draw of a frame with every colour channel enabled that tests no depth
 * or stencil moves its draws to `out` until its present. When that draw is
 * the composite -- unblended, reading another target of the buffer's size --
 * it is drawn at the scene's size as before, and MetalFX makes `out` from it:
 * from the scene drawn with a sub-pixel offset that changes every frame
 * (g_rsx_jitter, which the draw engine adds to the draws of the title's
 * view), its depth, and each pixel's motion -- the camera's, from the depth
 * and the view of this frame and the last (rsx_view_frame). The title's
 * interface is then drawn into `out` at the frame's size. Otherwise (a menu,
 * a movie) the frame moves to `out` with the scene-sized image enlarged into
 * it if a draw had covered it, and the composite enlarges by its own reads.
 *
 * All of this is decided as the records are made: a draw's target and the
 * textures it reads are rewritten there, and the records of their own -- the
 * depth kept (ENG_REC_DEPTH_KEEP), the scene carried into `out`
 * (ENG_REC_RES_TO_OUT), the upscale (ENG_REC_UPSCALE) -- go into the stream
 * where they happen, so the pass encoder needs no change but to run them.
 * Not with HDR (RSX_HDR: its highlight plane is the composite's own size) nor
 * MSAA. A surface's own motion (the D3D12 engine's "object motion") is not
 * drawn here yet: a character moving against the camera has the motion of
 * what is behind it, which MetalFX's own checks mostly cover.
 *
 * MetalFX writes into a private texture of its own (it requires one), copied
 * into `out` after, which a readback -- a grab, the guest's -- can read.
 *
 * Measured on an M1 Pro, Chapter 1 from the 100% save, still camera, against
 * a 4x supersampled frame: RSX_SCALE=2 with the scene at 1/1.5 is 32-34 dB to
 * the plain 2x frame's 37 and a Lanczos enlargement of the same scene's
 * 30-31, at 47-56 fps where 2x ran 31-50. With the offset's sign turned
 * (RSX_UP_JITTER_SIGN=-1,-1) it fell to 27-29: the D3D12 engine's sign is
 * MetalFX's too.
 *
 * RSX_TEMPORAL_LOG=<present>: 40 frames' numbers from that one.
 * RSX_TEMPORAL_SHOW=motion|depth: that in the frame instead of MetalFX's
 * result (motion 0.5 grey at none, depth white near).
 * RSX_UP_JITTER_SIGN=<x>,<y> (1 or -1): the offset's sign as MetalFX is given
 * it, for a test, as in rsx_upscalers_d3d12.cpp. */
static float eng_halton(u32 i, u32 base)
{
    float f = 1.0f, r = 0.0f;
    while (i) { f /= (float)base; r += f * (float)(i % base); i /= base; }
    return r;
}
/* The next frame's offset: after each present. */
static void eng_jitter_next(void)
{
    if (!s_eng_split) {
        s_eng_jit_px[0] = s_eng_jit_px[1] = 0.0f; g_rsx_jitter[0] = g_rsx_jitter[1] = 0.0f;
        return;
    }
    const float ratio = s_eng_out_scale / s_eng_scale;
    u32 phases = (u32)(8.0f * ratio * ratio + 0.5f);
    if (phases < 8) phases = 8;
    s_eng_jit_index = (s_eng_jit_index + 1u) % phases;
    s_eng_jit_px[0] = eng_halton(s_eng_jit_index + 1u, 2) - 0.5f;
    s_eng_jit_px[1] = eng_halton(s_eng_jit_index + 1u, 3) - 0.5f;
    static int off = -1;   /* RSX_JITTER=0: the offsets left out (to tell their part in a fault) */
    if (off < 0) { const char* e = getenv("RSX_JITTER"); off = e && e[0] == '0'; }
    if (off) s_eng_jit_px[0] = s_eng_jit_px[1] = 0.0f;
    const float rw = (float)sc_dim(s_width), rh = (float)sc_dim(s_height);
    g_rsx_jitter[0] = 2.0f * s_eng_jit_px[0] / rw;
    g_rsx_jitter[1] = -2.0f * s_eng_jit_px[1] / rh;
}

/* 4x4, row-major, column vectors (r = m * v). */
static void eng_m4_mul(const double a[16], const double b[16], double out[16])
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
static int eng_m4_inverse(const double m[16], double out[16])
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

/* This frame's upscale numbers (EngUpInfo), from the view recorded so far:
 * the matrix that takes (u, v, depth, 1) of this frame -- its offset taken
 * out -- to the title's clip space, the world, the last frame's clip space
 * and its host clip position, as eng_temporal_inputs makes it. -1 when the
 * frame has no view: there is nothing to accumulate with. */
static int eng_up_info_make(u32 rw, u32 rh)
{
    float vpf[16], pre[3], xff[8];
    if (!rsx_view_frame(vpf, pre, xff)) return -1;
    double m[16], xf[8];
    /* The title's matrix is clip = x*c0 + y*c1 + z*c2 + w*c3: its transpose
     * as a column-vector matrix, of a position moved by `pre` first. */
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) m[i * 4 + j] = (double)vpf[j * 4 + i];
    for (int i = 0; i < 4; i++)
        m[i * 4 + 3] += m[i * 4] * (double)pre[0] + m[i * 4 + 1] * (double)pre[1] + m[i * 4 + 2] * (double)pre[2];
    for (int i = 0; i < 8; i++) xf[i] = (double)xff[i];
    if (xf[0] == 0.0 || xf[1] == 0.0 || xf[2] == 0.0) return -1;
    const int have_last = s_eng_view_last_frame && s_eng_view_last_frame == s_eng_present_no;
    const double* ml = have_last ? s_eng_view_last : m;
    const double* xl = have_last ? s_eng_xf_last : xf;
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
    if (!eng_m4_inverse(m, inv)) return -1;
    eng_m4_mul(unxf, uvd, a);
    eng_m4_mul(inv, a, a);
    eng_m4_mul(ml, a, a);
    eng_m4_mul(rexf, a, a);
    const u32 id = s_eng_up_next++ % ENG_UP_INFOS;
    EngUpInfo* u = &s_eng_up_info[id];
    for (int j = 0; j < 4; j++) { u->k[j] = (float)a[j]; u->k[4 + j] = (float)a[4 + j]; u->k[8 + j] = (float)a[12 + j]; }
    u->jit[0] = s_eng_jit_px[0]; u->jit[1] = s_eng_jit_px[1];
    u->jit_uv[0] = s_eng_jit_px[0] / (float)rw; u->jit_uv[1] = s_eng_jit_px[1] / (float)rh;
    u->rw = rw; u->rh = rh;
    u->reset = !have_last;
    u->frame = s_eng_present_no;
    memcpy(s_eng_view_last, m, sizeof s_eng_view_last);
    memcpy(s_eng_xf_last, xf, sizeof s_eng_xf_last);
    s_eng_view_last_frame = s_eng_present_no + 1u;
    { static int lg = -1; static u32 from;
      if (lg < 0) { const char* e = getenv("RSX_TEMPORAL_LOG"); lg = e ? 40 : 0; from = e ? (u32)atoi(e) : 0; }
      if (lg > 0 && s_eng_present_no >= from && lg--)
          fprintf(stderr, "[temporal] present %u: scene %ux%u, offset %.3f %.3f, reset %d, motion rows x (%.4g %.4g %.4g %.4g) "
                          "y (%.4g %.4g %.4g %.4g) w (%.4g %.4g %.4g %.4g)\n",
                  s_eng_present_no, rw, rh, (double)u->jit[0], (double)u->jit[1], u->reset,
                  a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[12], a[13], a[14], a[15]); }
    return (int)id;
}

/* A display buffer's frame-size image (see the top): made at its first use,
 * at the frame's size, with the buffer's format; a clear of it goes into the
 * stream ahead of the record just made, so what no draw covers is black. */
static u32 eng_out_ready(u32 dh)
{
    if (s_eng_out[dh - 1]) return s_eng_out[dh - 1];
    id<MTLTexture> t = eng_obj(dh);
    const u32 gw = s_eng_tgt_gw[dh - 1], gh = s_eng_tgt_gh[dh - 1];
    if (!t || !gw || !gh || s_eng_rec_count >= ENG_MAX_RECORDS) return 0;
    const u32 w = out_dim(gw), h = out_dim(gh);
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:[t pixelFormat]
                                                                                   width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite |
               MTLTextureUsagePixelFormatView;
    td.storageMode = [t storageMode];   /* as the buffer's: a readback (a grab, the guest's) reads it with getBytes */
    const u32 oh = eng_obj_add([s_dev newTextureWithDescriptor:td]);
    if (!oh) return 0;
    eng_obj_set_guest(oh, gw, gh);
    s_eng_out[dh - 1] = oh;
    s_eng_out_cur[dh - 1] = 0;
    /* its clear, before the record just made */
    s_eng_rec[s_eng_rec_count] = s_eng_rec[s_eng_rec_count - 1];
    EngRecord* c = &s_eng_rec[s_eng_rec_count - 1];
    s_eng_rec_count++;
    memset(c, 0, sizeof *c);
    c->kind = ENG_REC_CLEAR_COLOR;
    c->rt[0] = oh;
    c->nrt = 1;
    fprintf(stderr, "[rsx engine/metal] display buffer %ux%u: the frame at %ux%u, the scene at %lux%lu\n",
            gw, gh, w, h, (unsigned long)[t width], (unsigned long)[t height]);
    return oh;
}

/* Whether a read of this display buffer means its frame-size image now: after
 * this frame's draws moved to it, or while nothing has touched the scene-sized
 * one since the last present. */
static int eng_reads_out(u32 dh)
{
    const u32 k = dh - 1;
    return s_eng_out[k] && (s_eng_out_draw[k] || (s_eng_out_cur[k] && !s_eng_res_fresh[k]));
}
/* A texture a draw reads: a display buffer, or a view of one, whose frame is
 * in its frame-size image reads that image (the same view of it). */
static u32 eng_read_handle(u32 h)
{
    if (!h || h > ENG_MAX_OBJECTS) return h;
    if (s_eng_disp[h - 1]) return eng_reads_out(h) ? s_eng_out[h - 1] : h;
    const u32 sf = s_eng_view_surface[h - 1];
    if (!sf || !s_eng_disp[sf - 1] || !eng_reads_out(sf)) return h;
    if (s_eng_view_out[h - 1]) return s_eng_view_out[h - 1];
    for (u32 i = 0; i < s_eng_view_count; i++)
        if (s_eng_view[i].view == h) {
            id<MTLTexture> o = eng_obj(s_eng_out[sf - 1]);
            const u32 v = o ? eng_obj_add(eng_make_view(o, s_eng_view[i].remap, s_eng_view[i].format)) : 0;
            if (!v) return h;
            eng_obj_set_guest(v, s_eng_tgt_gw[sf - 1], s_eng_tgt_gh[sf - 1]);
            s_eng_view_out[h - 1] = v;
            return v;
        }
    return h;
}
/* The surface a texture handle shows: itself, or a view's. */
static u32 eng_surface_of(u32 h)
{
    if (!h || h > ENG_MAX_OBJECTS) return 0;
    return s_eng_view_surface[h - 1] ? s_eng_view_surface[h - 1] : h;
}

/* A record of its own, just before the last one; NULL with no room. */
static EngRecord* eng_rec_before_last(void)
{
    if (!s_eng_rec_count || s_eng_rec_count >= ENG_MAX_RECORDS) return NULL;
    s_eng_rec[s_eng_rec_count] = s_eng_rec[s_eng_rec_count - 1];
    EngRecord* r = &s_eng_rec[s_eng_rec_count - 1];
    s_eng_rec_count++;
    memset(r, 0, sizeof *r);
    return r;
}
/* The scene's depth kept, as it stands, if more of the view went into it than
 * into the copy so far: a record ahead of the last one. */
static void eng_depth_keep_before_last(void)
{
    if (!s_eng_zscene || s_eng_zdraws <= s_eng_zkept) return;
    EngRecord* k = eng_rec_before_last();
    if (!k) return;
    k->kind = ENG_REC_DEPTH_KEEP;
    k->depth = s_eng_zscene;
    s_eng_zkept = s_eng_zdraws;
}

/* The draw just recorded (the last record), as the top says. */
static void eng_split_draw(void)
{
    EngRecord* r = &s_eng_rec[s_eng_rec_count - 1];
    r->view = (u8)g_rsx_view_draw;
    if (!s_eng_split) return;
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) r->tex[u] = eng_read_handle(r->tex[u]);
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) r->vtex[u] = eng_read_handle(r->vtex[u]);
    const EngPipeline* p = (r->pipeline && r->pipeline <= s_eng_pipe_count) ? &s_eng_pipe[r->pipeline - 1] : NULL;
    const u32 dh = (r->nrt == 1 && r->rt[0] <= ENG_MAX_OBJECTS) ? r->rt[0] : 0;
    const int disp = dh && s_eng_disp[dh - 1];
    if (r->view && r->depth && r->nrt && p && p->zwrite && !(disp && s_eng_out_draw[dh - 1])) {
        if (r->depth != s_eng_zscene) s_eng_zdraws = 0;
        s_eng_zscene = r->depth;
        s_eng_zdraws++;
    }
    if (!disp || !p) return;
    const u32 k = dh - 1;
    if (!s_eng_out_draw[k]) {
        /* tested against a depth target: a pass of the scene, whatever it writes */
        if (!p->wall0 || (r->depth && p->ztest)) {
            s_eng_res_fresh[k] = 1;
            if (p->wall0) s_eng_res_full[k] = 1;
            return;
        }
        if (!eng_out_ready(dh)) return;
        r = &s_eng_rec[s_eng_rec_count - 1];   /* (a clear of `out` went in before it) */
        /* the composite: unblended, reading another colour target of the buffer's size */
        int composite = 0;
        if (!p->blend0)
            for (u32 u = 0; u < RSX_BE_MAX_TEXTURES && !composite; u++) {
                const u32 sf = eng_surface_of(r->tex[u]);
                composite = sf && sf != dh && sf != s_eng_out[k] && s_eng_tgt_gw[sf - 1] == s_eng_tgt_gw[k] &&
                            s_eng_tgt_gh[sf - 1] == s_eng_tgt_gh[k];
            }
        if (composite && s_eng_rec_count + 2 <= ENG_MAX_RECORDS) {
            id<MTLTexture> res = eng_obj(dh);
            const int id = res ? eng_up_info_make((u32)[res width], (u32)[res height]) : -1;
            if (id >= 0) {
                eng_depth_keep_before_last();
                EngRecord* u = &s_eng_rec[s_eng_rec_count++];
                memset(u, 0, sizeof *u);
                u->kind = ENG_REC_UPSCALE;
                u->rt[0] = dh;
                u->resolve_dst = s_eng_out[k];
                u->clear_flags = (u32)id;
                s_eng_out_draw[k] = s_eng_out_cur[k] = 1;
                return;   /* the composite itself stays at the scene's size */
            }
        }
        if (s_eng_res_full[k] && !composite) {   /* (a composite covers it all) */
            EngRecord* c = eng_rec_before_last();
            if (c) { c->kind = ENG_REC_RES_TO_OUT; c->rt[0] = dh; c->resolve_dst = s_eng_out[k]; }
            r = &s_eng_rec[s_eng_rec_count - 1];
        }
        s_eng_out_draw[k] = s_eng_out_cur[k] = 1;
    }
    r->rt[0] = s_eng_out[k];
    r->depth = 0;
}

/* The clear just recorded (the last record). */
static void eng_split_clear(void)
{
    if (!s_eng_split) return;
    EngRecord* r = &s_eng_rec[s_eng_rec_count - 1];
    if (r->kind == ENG_REC_CLEAR_COLOR || r->kind == ENG_REC_CLEAR_COLOR_RECT) {
        const u32 dh = r->rt[0];
        if (!dh || dh > ENG_MAX_OBJECTS || !s_eng_disp[dh - 1]) return;
        if (s_eng_out_draw[dh - 1]) r->rt[0] = s_eng_out[dh - 1];
        else s_eng_res_fresh[dh - 1] = 1;
    } else if ((r->kind == ENG_REC_CLEAR_DS || r->kind == ENG_REC_CLEAR_DS_RECT) &&
               r->depth == s_eng_zscene && (r->clear_flags & RSX_BE_CLEAR_DEPTH)) {
        eng_depth_keep_before_last();
        s_eng_zdraws = 0;
    }
}

/* The surface a present or a readback takes: its frame-size image while that
 * holds the frame. */
static u32 eng_frame_handle(u32 surface)
{
    if (!s_eng_split || !surface || surface > ENG_MAX_OBJECTS) return surface;
    return (s_eng_out[surface - 1] && s_eng_out_cur[surface - 1]) ? s_eng_out[surface - 1] : surface;
}

/* A present of `surface` (record time, after the frame's records): it is a
 * display buffer from now on, and the next frame starts afresh. */
static void eng_split_presented(u32 surface)
{
    s_eng_present_no++;
    s_eng_zdraws = s_eng_zkept = 0;
    eng_jitter_next();
    if (!surface || surface > ENG_MAX_OBJECTS) return;
    const u32 k = surface - 1;
    s_eng_disp[k] = 1;
    s_eng_out_draw[k] = s_eng_res_fresh[k] = s_eng_res_full[k] = 0;
}

/* Before the present: a frame drawn whole into the scene-sized image, which
 * never moved to `out`, is that image. */
static void eng_split_presenting(u32 surface)
{
    if (!s_eng_split || !surface || surface > ENG_MAX_OBJECTS) return;
    const u32 k = surface - 1;
    if (s_eng_res_full[k] && !s_eng_out_draw[k]) s_eng_out_cur[k] = 0;
}

/* An object let go: its frame-size image and that image's views go with it. */
static void eng_split_release(u32 handle)
{
    if (!handle || handle > ENG_MAX_OBJECTS) return;
    const u32 k = handle - 1, o = s_eng_out[k], vo = s_eng_view_out[k];
    s_eng_out[k] = 0; s_eng_view_out[k] = 0; s_eng_view_surface[k] = 0;
    s_eng_disp[k] = s_eng_out_draw[k] = s_eng_out_cur[k] = s_eng_res_fresh[k] = s_eng_res_full[k] = 0;
    if (o) eng_obj_release(NULL, o);
    if (vo) eng_obj_release(NULL, vo);
}

/* Every frame-size image let go (a live RSX_SCALE change: eng_rescale), made
 * again at the new size on use; the scaler is made again for it too. */
static void eng_split_drop(void)
{
    for (u32 k = 0; k < s_eng_obj_count && k < ENG_MAX_OBJECTS; k++) {
        const u32 o = s_eng_out[k], vo = s_eng_view_out[k];
        s_eng_out[k] = 0; s_eng_view_out[k] = 0;
        s_eng_out_draw[k] = s_eng_out_cur[k] = 0;
        if (o) eng_obj_release(NULL, o);
        if (vo) eng_obj_release(NULL, vo);
    }
    s_eng_zkeep = nil; s_eng_mv = nil; s_eng_tfx_out = nil; s_eng_om = nil; s_eng_om_frame = 0;
#if ENG_HAVE_METALFX
    s_eng_tfx = nil;
#endif
}

/* The passes: the camera's motion from the kept depth (eng_motion_fs, as
 * rsx_temporal_passes.h's ps_motion: k0, k1, k2 the rows for x, y, w; k3.xy
 * the offset in UV; k4.xy the scene's size, k4.zw its inverse) -- or, with
 * k3.z set, a surface's own (texture 1, eng_encode_velocity) where its depth
 * is still this pixel's, within k3.w -- and a filtered enlargement. */
static const char* kEngUpMSL =
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct UOut { float4 pos [[position]]; float2 uv; };\n"
"vertex UOut eng_up_vs(uint vid [[vertex_id]]) {\n"
"    float2 p = float2((vid << 1) & 2, vid & 2);\n"
"    UOut o; o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0); o.uv = float2(p.x, 1.0 - p.y); return o;\n"
"}\n"
"struct MotionK { float4 k0, k1, k2, k3, k4; };\n"
"fragment float4 eng_motion_fs(UOut i [[stage_in]], depth2d<float> z [[texture(0)]],\n"
"                              texture2d<float> own [[texture(1)]],\n"
"                              constant MotionK& k [[buffer(0)]]) {\n"
"    const uint2 p = uint2(i.pos.xy);\n"
"    const float d = z.read(p);\n"
"    if (k.k3.z > 0.5) {\n"
"        const float4 o = own.read(p);\n"
"        if (o.a > 0.5 && abs(o.z - d) <= k.k3.w) return float4(o.xy, 0.0, 0.0);\n"
"    }\n"
"    const float2 uv = (float2(p) + 0.5) * k.k4.zw;\n"
"    const float4 h = float4(uv, d, 1.0);\n"
"    const float w = dot(k.k2, h);\n"
"    if (w <= 1e-6) return float4(0.0);\n"
"    const float2 prev = float2(dot(k.k0, h), dot(k.k1, h)) / w * float2(0.5, -0.5) + 0.5;\n"
"    return float4(prev - (uv - k.k3.xy), 0.0, 0.0);\n"
"}\n"
"/* RSX_TEMPORAL_SHOW: the motion, 0.5 grey at none and 1/(2 k.z) per scene pixel\n"
" * (RSX_TEMPORAL_SHOW_PX, 8: full colour at 8 pixels); the depth, 0 white */\n"
"fragment float4 eng_motion_show_fs(UOut i [[stage_in]], texture2d<float> mv [[texture(0)]],\n"
"                                   constant float4& k [[buffer(0)]]) {\n"
"    const float2 m = mv.read(uint2(i.uv * k.xy)).xy * k.xy;\n"
"    return float4(0.5 + m.x / (2.0 * k.z), 0.5 + m.y / (2.0 * k.z), 0.5, 1.0);\n"
"}\n"
"fragment float4 eng_depth_show_fs(UOut i [[stage_in]], depth2d<float> z [[texture(0)]],\n"
"                                  constant float4& k [[buffer(0)]]) {\n"
"    const float d = z.read(uint2(i.uv * k.xy));\n"
"    const float v = pow(saturate(1.0 - d) * 64.0, 0.5);\n"
"    return float4(v, v, v, 1.0);\n"
"}\n"
"fragment float4 eng_up_copy_fs(UOut i [[stage_in]], texture2d<float> src [[texture(0)]],\n"
"                               sampler s [[sampler(0)]]) {\n"
"    return src.sample(s, i.uv);\n"
"}\n";

static int eng_up_lib_ready(void)
{
    if (s_eng_up_lib) return 1;
    static int failed;
    if (failed) return 0;
    NSError* err = nil;
    s_eng_up_lib = [s_dev newLibraryWithSource:@(kEngUpMSL) options:nil error:&err];
    if (s_eng_up_lib) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction   = [s_eng_up_lib newFunctionWithName:@"eng_up_vs"];
        pd.fragmentFunction = [s_eng_up_lib newFunctionWithName:@"eng_motion_fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRG16Float;
        s_eng_motion_pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
    }
    if (!s_eng_up_lib || !s_eng_motion_pso) {
        failed = 1;
        s_eng_up_lib = nil;
        fprintf(stderr, "[rsx engine/metal] the upscaler's passes failed to build: %s\n",
                err ? [[err localizedDescription] UTF8String] : "?");
        return 0;
    }
    return 1;
}
static id<MTLRenderPipelineState> eng_up_copy_pso(MTLPixelFormat fmt)
{
    if (s_eng_up_copy_pso && s_eng_up_copy_fmt == fmt) return s_eng_up_copy_pso;
    if (!eng_up_lib_ready()) return nil;
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction   = [s_eng_up_lib newFunctionWithName:@"eng_up_vs"];
    pd.fragmentFunction = [s_eng_up_lib newFunctionWithName:@"eng_up_copy_fs"];
    pd.colorAttachments[0].pixelFormat = fmt;
    NSError* err = nil;
    s_eng_up_copy_pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
    s_eng_up_copy_fmt = fmt;
    return s_eng_up_copy_pso;
}
static id<MTLTexture> eng_up_texture(id<MTLTexture> cur, MTLPixelFormat fmt, NSUInteger w, NSUInteger h,
                                     MTLTextureUsage usage)
{
    if (cur && [cur width] == w && [cur height] == h && [cur pixelFormat] == fmt) return cur;
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = usage;
    td.storageMode = MTLStorageModePrivate;
    return [s_dev newTextureWithDescriptor:td];
}

/* ENG_REC_DEPTH_KEEP: the scene's depth as it stands, copied. */
static void eng_encode_depth_keep(id<MTLCommandBuffer> cb, const EngRecord* r)
{
    id<MTLTexture> z = eng_obj(r->depth);
    if (!z || [z pixelFormat] != MTL_DEPTH_FORMAT) return;
    s_eng_zkeep = eng_up_texture(s_eng_zkeep, MTL_DEPTH_FORMAT, [z width], [z height], MTLTextureUsageShaderRead);
    id<MTLBlitCommandEncoder> b = s_eng_zkeep ? [cb blitCommandEncoder] : nil;
    if (!b) return;
    [b copyFromTexture:z toTexture:s_eng_zkeep];
    [b endEncoding];
}

/* ENG_REC_RES_TO_OUT (and an upscale that cannot run): a display buffer's
 * scene-sized image into its frame-size one, read filtered. */
static void eng_encode_res_to_out(id<MTLCommandBuffer> cb, u32 src_h, u32 dst_h)
{
    id<MTLTexture> src = eng_obj(src_h), dst = eng_obj(dst_h);
    id<MTLRenderPipelineState> pso = (src && dst) ? eng_up_copy_pso([dst pixelFormat]) : nil;
    if (!pso) return;
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture     = dst;
    rp.colorAttachments[0].loadAction  = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    if (!e) return;
    [e setRenderPipelineState:pso];
    [e setFragmentTexture:src atIndex:0];
    [e setFragmentSamplerState:s_eng_linear_sampler atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
}

#if ENG_HAVE_METALFX
/* MTLFXTemporalScalerDescriptor, from the system's MetalFX; Nil where there is none. */
static Class eng_metalfx_temporal_class(void)
{
    static Class cls;
    static int tried;
    if (!tried) {
        tried = 1;
        if (dlopen("/System/Library/Frameworks/MetalFX.framework/MetalFX", RTLD_LAZY | RTLD_LOCAL))
            cls = NSClassFromString(@"MTLFXTemporalScalerDescriptor");
    }
    return cls;
}
static void eng_tfx_off(const char* why)
{
    s_eng_tfx_failed = 1;
    s_eng_tfx = nil;
    fprintf(stderr, "[rsx engine/metal] MetalFX temporal upscaling unavailable (%s): the scene is enlarged plainly\n", why);
}
/* The scaler for these images, made (again) when a size or format changes;
 *fresh: it was just made, so it has no history. */
static id<MTLFXTemporalScaler> eng_tfx(id<MTLTexture> res, id<MTLTexture> out, int* fresh) API_AVAILABLE(macos(13.0))
{
    id<MTLFXTemporalScaler> sc = s_eng_tfx;
    *fresh = 0;
    if (sc && [sc inputWidth] == [res width] && [sc inputHeight] == [res height] && [sc outputWidth] == [out width] &&
        [sc outputHeight] == [out height] && [sc colorTextureFormat] == [res pixelFormat] &&
        [sc outputTextureFormat] == [out pixelFormat] && [sc depthTextureFormat] == [s_eng_zkeep pixelFormat])
        return sc;
    s_eng_tfx = nil;
    Class c = eng_metalfx_temporal_class();
    if (!c) { eng_tfx_off("MetalFX not found"); return nil; }
    if (![c supportsDevice:s_dev]) { eng_tfx_off("not supported on this GPU"); return nil; }
    MTLFXTemporalScalerDescriptor* d = [c new];
    d.colorTextureFormat  = [res pixelFormat];
    d.depthTextureFormat  = [s_eng_zkeep pixelFormat];
    d.motionTextureFormat = MTLPixelFormatRG16Float;
    d.outputTextureFormat = [out pixelFormat];
    d.inputWidth   = [res width];
    d.inputHeight  = [res height];
    d.outputWidth  = [out width];
    d.outputHeight = [out height];
    d.autoExposureEnabled = NO;
    sc = [d newTemporalScalerWithDevice:s_dev];
    if (!sc) { eng_tfx_off("no temporal scaler for these sizes and formats"); return nil; }
    if (([res usage] & [sc colorTextureUsage]) != [sc colorTextureUsage] ||
        ([s_eng_zkeep usage] & [sc depthTextureUsage]) != [sc depthTextureUsage]) {
        eng_tfx_off("an image it is given cannot be used by it");
        return nil;
    }
    fprintf(stderr, "[RSX metal] MetalFX temporal upscaling %lux%lu -> %lux%lu\n", (unsigned long)[res width],
            (unsigned long)[res height], (unsigned long)[out width], (unsigned long)[out height]);
    s_eng_tfx = sc;
    *fresh = 1;
    return sc;
}
#endif

/* ENG_REC_UPSCALE: the frame-size image (resolve_dst) made by MetalFX from the
 * scene-sized one (rt[0]) the composite was just drawn into, its kept depth
 * and its motion; enlarged plainly when that cannot be. */
static void eng_encode_upscale(id<MTLCommandBuffer> cb, const EngRecord* r)
{
    id<MTLTexture> res = eng_obj(r->rt[0]), out = eng_obj(r->resolve_dst);
    if (!res || !out) return;
#if ENG_HAVE_METALFX
    if (@available(macOS 13.0, *)) {
        const EngUpInfo* u = &s_eng_up_info[r->clear_flags % ENG_UP_INFOS];
        if (!s_eng_tfx_failed && s_eng_zkeep && [s_eng_zkeep width] >= u->rw && [s_eng_zkeep height] >= u->rh &&
            [res width] == u->rw && [res height] == u->rh && eng_up_lib_ready()) {
            s_eng_mv = eng_up_texture(s_eng_mv, MTLPixelFormatRG16Float, u->rw, u->rh,
                                      MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            int fresh = 0;
            id<MTLFXTemporalScaler> sc = s_eng_mv ? eng_tfx(res, out, &fresh) : nil;
            if (sc) {
                MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture     = s_eng_mv;
                rp.colorAttachments[0].loadAction  = MTLLoadActionDontCare;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                if (e) {
                    /* each surface's own motion, where this frame drew any and
                     * the last frame is the one before it */
                    const int own = s_eng_om && s_eng_om_frame == u->frame + 1u && !u->reset &&
                                    [s_eng_om width] >= u->rw && [s_eng_om height] >= u->rh;
                    const float k[20] = { u->k[0], u->k[1], u->k[2], u->k[3],
                                          u->k[4], u->k[5], u->k[6], u->k[7],
                                          u->k[8], u->k[9], u->k[10], u->k[11],
                                          u->jit_uv[0], u->jit_uv[1], own ? 1.0f : 0.0f, 4e-6f,
                                          (float)u->rw, (float)u->rh, 1.0f / (float)u->rw, 1.0f / (float)u->rh };
                    [e setRenderPipelineState:s_eng_motion_pso];
                    [e setFragmentTexture:s_eng_zkeep atIndex:0];
                    [e setFragmentTexture:(own ? s_eng_om : s_null_tex) atIndex:1];
                    [e setFragmentBytes:k length:sizeof k atIndex:0];
                    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [e endEncoding];
                    /* RSX_TEMPORAL_SHOW=motion|depth: that, in the frame, instead of MetalFX's result */
                    static int show = -1;
                    if (show < 0) { const char* v = getenv("RSX_TEMPORAL_SHOW"); show = !v ? 0 : !strcmp(v, "motion") ? 1 : !strcmp(v, "depth") ? 2 : 0; }
                    if (show) {
                        static id<MTLRenderPipelineState> sp[3];
                        if (!sp[show]) {
                            MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
                            pd.vertexFunction   = [s_eng_up_lib newFunctionWithName:@"eng_up_vs"];
                            pd.fragmentFunction = [s_eng_up_lib newFunctionWithName:show == 1 ? @"eng_motion_show_fs" : @"eng_depth_show_fs"];
                            pd.colorAttachments[0].pixelFormat = [out pixelFormat];
                            sp[show] = [s_dev newRenderPipelineStateWithDescriptor:pd error:nil];
                        }
                        MTLRenderPassDescriptor* sr = [MTLRenderPassDescriptor renderPassDescriptor];
                        sr.colorAttachments[0].texture = out;
                        sr.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                        sr.colorAttachments[0].storeAction = MTLStoreActionStore;
                        id<MTLRenderCommandEncoder> se = sp[show] ? [cb renderCommandEncoderWithDescriptor:sr] : nil;
                        if (se) {
                            static float spx = 0.0f;
                            if (spx <= 0.0f) { const char* v = getenv("RSX_TEMPORAL_SHOW_PX"); spx = v ? (float)atof(v) : 0.0f; if (spx <= 0.0f) spx = 8.0f; }
                            const float sk[4] = { (float)u->rw, (float)u->rh, spx, 0.0f };
                            [se setRenderPipelineState:sp[show]];
                            [se setFragmentTexture:(show == 1 ? s_eng_mv : s_eng_zkeep) atIndex:0];
                            [se setFragmentBytes:sk length:sizeof sk atIndex:0];
                            [se drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                            [se endEncoding];
                            return;
                        }
                    }
                    static int sx = 0, sy = 0;   /* RSX_UP_JITTER_SIGN=<x>,<y> */
                    if (!sx) {
                        sx = sy = 1;
                        const char* js = getenv("RSX_UP_JITTER_SIGN");
                        if (js && *js) {
                            sx = atoi(js) < 0 ? -1 : 1;
                            const char* c = strchr(js, ',');
                            sy = c && atoi(c + 1) < 0 ? -1 : 1;
                        }
                    }
                    s_eng_tfx_out = eng_up_texture(s_eng_tfx_out, [out pixelFormat], [out width], [out height],
                                                   [sc outputTextureUsage] | MTLTextureUsageShaderRead);
                    if (!s_eng_tfx_out) goto plain;
                    sc.colorTexture        = res;
                    sc.depthTexture        = s_eng_zkeep;
                    sc.motionTexture       = s_eng_mv;
                    sc.outputTexture       = s_eng_tfx_out;
                    sc.inputContentWidth   = u->rw;
                    sc.inputContentHeight  = u->rh;
                    sc.jitterOffsetX       = u->jit[0] * (float)sx;
                    sc.jitterOffsetY       = u->jit[1] * (float)sy;
                    sc.motionVectorScaleX  = (float)u->rw;   /* the motion is in UV */
                    sc.motionVectorScaleY  = (float)u->rh;
                    sc.depthReversed       = NO;
                    sc.reset               = u->reset || fresh;
                    [sc encodeToCommandBuffer:cb];
                    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                    if (b) {
                        [b copyFromTexture:s_eng_tfx_out toTexture:out];
                        [b endEncoding];
                    }
                    return;
                }
            }
        }
    }
plain:
#endif
    eng_encode_res_to_out(cb, r->rt[0], r->resolve_dst);
}

static void eng_draw(void* user, rsx_topology topology, const void* vertices,
                     u32 vertex_count, u32 stride, const u32* indices,
                     u32 index_count)
{
    (void)user;
    /* the last frame's constants bound for this draw (eng_bind_vs_constants_prev): its own, recorded or not,
     * never the next draw's */
    const u32 vsp_bytes = s_eng_pending.vsp_bytes;
    s_eng_pending.vsp_bytes = 0;
    if (!vertex_count || !stride) return;
    if (!eng_record_room()) return;
    /* One reservation for both: a second one that filled the arena would
     * submit it and leave the vertices' offset pointing into the next. */
    const u64 vb_bytes = (u64)vertex_count * stride;
    const u64 vb_span = (vb_bytes + ENG_ALIGN - 1u) & ~(u64)(ENG_ALIGN - 1u);
    const u64 ib_bytes = (indices && index_count) ? (u64)index_count * sizeof(u32) : 0;
    u32 vb_off = 0;
    if (vb_span + ib_bytes > ENG_STAGE_MAX ||
        !eng_stage_reserve((u32)(vb_span + ib_bytes), &vb_off)) return;
    memcpy(s_eng_stage + vb_off, vertices, (size_t)vb_bytes);
    if (ib_bytes) memcpy(s_eng_stage + vb_off + vb_span, indices, (size_t)ib_bytes);
    const u32 ib_off = ib_bytes ? vb_off + (u32)vb_span : 0;

    EngRecord* r = &s_eng_rec[s_eng_rec_count++];
    *r = s_eng_pending;
    r->kind         = ENG_REC_DRAW;
    r->topology     = topo_to_metal(topology);
    r->vbuf         = 0;
    r->vb_off       = vb_off;
    r->stride       = stride;
    r->vertex_count = vertex_count;
    r->ib_off       = ib_off;
    r->index_count  = indices ? index_count : 0;
    r->vis          = s_vis_cur;
    r->vsp_bytes    = vsp_bytes;
    eng_split_draw();
}

static void eng_draw_buffer(void* user, rsx_topology topology, u32 buffer,
                            u32 vb_off, u32 vertex_count, u32 stride,
                            u32 ib_off, u32 index_count)
{
    (void)user;
    const u32 vsp_bytes = s_eng_pending.vsp_bytes;   /* this draw's, recorded or not (eng_draw) */
    s_eng_pending.vsp_bytes = 0;
    if (!vertex_count || !stride || !eng_buf(buffer)) return;
    if (!eng_record_room()) return;
    EngRecord* r = &s_eng_rec[s_eng_rec_count++];
    *r = s_eng_pending;
    r->kind         = ENG_REC_DRAW;
    r->topology     = topo_to_metal(topology);
    r->vbuf         = buffer;
    r->vb_off       = vb_off;
    r->stride       = stride;
    r->vertex_count = vertex_count;
    r->ib_off       = ib_off;
    r->index_count  = index_count;
    r->vis          = s_vis_cur;
    r->vsp_bytes    = vsp_bytes;
    eng_split_draw();
}

static void eng_clear_color(void* user, u32 surface, const float rgba[4])
{
    (void)user;
    /* The debug hook reports the last colour the guest asked for whether or
     * not the record stream had room for the clear. */
    s_clear_argb = ((u32)(rgba[3] * 255.0f + 0.5f) << 24) |
                   ((u32)(rgba[0] * 255.0f + 0.5f) << 16) |
                   ((u32)(rgba[1] * 255.0f + 0.5f) <<  8) |
                    (u32)(rgba[2] * 255.0f + 0.5f);
    if (!eng_record_room()) return;
    EngRecord* r = &s_eng_rec[s_eng_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind  = ENG_REC_CLEAR_COLOR;
    r->rt[0] = surface;
    r->nrt   = 1;
    memcpy(r->clear_rgba, rgba, sizeof r->clear_rgba);
    eng_split_clear();
}

static void eng_clear_depth_stencil(void* user, u32 depth, u32 flags,
                                    float depth_value, u8 stencil)
{
    (void)user;
    if (!eng_record_room()) return;
    EngRecord* r = &s_eng_rec[s_eng_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_CLEAR_DS;
    r->depth = depth;
    r->clear_flags = flags;
    r->clear_depth = depth_value;
    r->clear_stencil = stencil;
    eng_split_clear();
}

/* A colour clear limited to a rectangle in guest pixels (the scissor): a
 * pass of its own, not a load action, which would clear the whole target
 * (eng_encode_clear_color_rect). */
static void eng_clear_color_rect(void* user, u32 surface, const float rgba[4],
                                 u32 x, u32 y, u32 w, u32 h)
{
    if (!w || !h) return;
    const u32 before = s_eng_rec_count;
    eng_clear_color(user, surface, rgba);
    if (s_eng_rec_count == before) return;
    EngRecord* r = &s_eng_rec[s_eng_rec_count - 1];
    r->kind = ENG_REC_CLEAR_COLOR_RECT;
    r->clear_rect[0] = x; r->clear_rect[1] = y; r->clear_rect[2] = w; r->clear_rect[3] = h;
}

static void eng_clear_depth_stencil_rect(void* user, u32 depth, u32 flags,
                                         float depth_value, u8 stencil,
                                         u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    if (!w || !h) return;
    if (!eng_record_room()) return;
    EngRecord* r = &s_eng_rec[s_eng_rec_count++];
    memset(r, 0, sizeof *r);
    r->kind = ENG_REC_CLEAR_DS_RECT;
    r->depth = depth;
    r->clear_flags = flags;
    r->clear_depth = depth_value;
    r->clear_stencil = stencil;
    r->clear_rect[0] = x; r->clear_rect[1] = y; r->clear_rect[2] = w; r->clear_rect[3] = h;
    eng_split_clear();
}

/* A depth/stencil clear of a rectangle: a pass over the target alone that
 * writes the clear value (and the stencil, by REPLACE) inside the scissor. */
/* ---- MSAA ------------------------------------------------------------------
 *
 * RSX_AA=msaa2|msaa4|msaa8 (rsx_aa_mode, rsx_draw_engine.c), as the D3D12 and
 * Vulkan engines decide it: a pass is multisampled when it has a real depth
 * target and every attachment is a full-size target (guest 960x540 or more)
 * -- the 3D scene, not the post-process chain or the UI.
 *
 * Built for a tile-based GPU. The pass resolves its twins into the targets
 * as it ends (colour averaged, depth and stencil sample 0), so every read --
 * textures, snapshots, copies, readbacks, the present -- reads the targets
 * and finds them current. The colour twins are memoryless: they live in tile
 * memory for one pass and are never stored, and the next multisampled pass
 * starts from the targets -- its first draw (eng_ms_reload) copies each
 * colour attachment it does not clear into every sample (exact: a resolved
 * colour is the average). The title splits its scene into many passes (each
 * snapshot ends one), and storing and reloading four or eight colour samples
 * a pixel at every split was most of what MSAA cost here. Depth cannot be
 * rebuilt that way -- a sample's depth is not its pixel's sample 0 on a
 * slope, and the base pass tests LEQUAL against the pre-pass, so samples
 * fail -- so the depth twin is kept and stored. Written by anything else (a
 * single-sampled pass that writes depth or stencil) it is stale, and the
 * next multisampled pass rebuilds it from its target the same way (the best
 * there is); clear rectangles clear it too. Occlusion counts are divided by
 * the samples. The sample count is read per frame. */
extern int rsx_aa_mode(void);
static pthread_mutex_t s_eng_pipe_mu;
static id<MTLLibrary> s_eng_ms_lib;     /* eng_ms_reload_fs; nil: MSAA off (it would not compile) */
static int s_eng_ms_lib_tried;
static NSString* const kEngMsReloadMSL = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct BOut { float4 pos [[position]]; float2 uv; };\n"
"constant uint kColors [[function_constant(0)]];\n"
"struct MsReloadOut {\n"
"    float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]]; float4 c3 [[color(3)]];\n"
"    float d [[depth(any)]];\n"
"    uint s [[stencil]];\n"
"};\n"
"fragment MsReloadOut eng_ms_reload_fs(BOut i [[stage_in]],\n"
"    texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]],\n"
"    texture2d<float> t2 [[texture(2)]], texture2d<float> t3 [[texture(3)]],\n"
"    depth2d<float> z [[texture(4)]], texture2d<uint> st [[texture(5)]]) {\n"
"    uint2 p = uint2(i.pos.xy);\n"
"    MsReloadOut o;\n"
"    o.c0 = kColors > 0 ? t0.read(p) : float4(0.0);\n"
"    o.c1 = kColors > 1 ? t1.read(p) : float4(0.0);\n"
"    o.c2 = kColors > 2 ? t2.read(p) : float4(0.0);\n"
"    o.c3 = kColors > 3 ? t3.read(p) : float4(0.0);\n"
"    o.d = z.read(p);\n"
"    o.s = st.read(p).r;\n"
"    return o;\n"
"}\n";

static u32 eng_ms_samples(void)
{
    if (s_eng_split) return 1;   /* MetalFX's temporal upscaling: no MSAA, as the D3D12 engine's upscalers */
    const int m = rsx_aa_mode();
    u32 n = (m == 2 || m == 4 || m == 8) ? (u32)m : 1;
    if (n > 1 && !s_eng_ms_lib_tried) {
        s_eng_ms_lib_tried = 1;
        NSError* err = nil;
        s_eng_ms_lib = [s_dev newLibraryWithSource:kEngMsReloadMSL options:nil error:&err];
        if (!s_eng_ms_lib)
            fprintf(stderr, "[rsx engine/metal] MSAA off: its reload shader failed: %s\n",
                    [[err localizedDescription] UTF8String]);
    }
    if (!s_eng_ms_lib) return 1;
    while (n > 1 && ![s_dev supportsTextureSampleCount:n]) n >>= 1;
    return n;
}
static int eng_ms_idx(u32 n) { return n <= 2 ? 0 : n == 4 ? 1 : 2; }

/* Target `handle`'s twin at n samples: memoryless for colour, kept (and
 * stale until filled) for depth. */
static id<MTLTexture> eng_ms_twin(u32 handle, u32 n)
{
    id<MTLTexture> t = eng_obj(handle);
    if (!t) return nil;
    id<MTLTexture> w = s_eng_twin[handle - 1];
    if (w && [w sampleCount] == n && [w width] == [t width] && [w height] == [t height] &&
        [w pixelFormat] == [t pixelFormat]) return w;
    MTLTextureDescriptor* td = [MTLTextureDescriptor new];
    td.textureType = MTLTextureType2DMultisample;
    td.pixelFormat = [t pixelFormat];
    td.width       = [t width];
    td.height      = [t height];
    td.sampleCount = n;
    td.usage       = MTLTextureUsageRenderTarget;
    const int depth = [t pixelFormat] == MTL_DEPTH_FORMAT;
    td.storageMode = depth ? MTLStorageModePrivate : MTLStorageModeMemoryless;
    w = [s_dev newTextureWithDescriptor:td];
    s_eng_twin[handle - 1] = w;
    s_eng_twin_stale[handle - 1] = 1;
    return w;
}

/* The pass's sample count: n when it qualifies, else 1. */
static u32 eng_ms_pass(const u32* rt, u32 attach, u32 depth, id<MTLTexture> zbuf, id<MTLTexture> zfallback)
{
    if (!depth || !zbuf || zbuf == zfallback) return 1;
    const u32 n = eng_ms_samples();
    if (n < 2) return 1;
    if (s_eng_tgt_gw[depth - 1] < 960 || s_eng_tgt_gh[depth - 1] < 540) return 1;
    for (u32 k = 0; k < attach; k++)
        if (!rt[k] || s_eng_tgt_gw[rt[k] - 1] < 960 || s_eng_tgt_gh[rt[k] - 1] < 540) return 1;
    return n;
}

/* The reload draw's pipelines, keyed on the pass's formats and sample count
 * and which attachments it writes, and its depth-stencil states. */
typedef struct {
    MTLPixelFormat fmt[RSX_BE_MAX_COLOR_TARGETS];
    u32 count, n, cmask;
    id<MTLRenderPipelineState> pso;
} EngMsReload;
static EngMsReload s_eng_ms_reload[64];
static u32 s_eng_ms_reload_n;
static id<MTLDepthStencilState> s_eng_ms_reload_ds[4];   /* [depth write | stencil write << 1] */
static id<MTLRenderPipelineState> s_eng_ms_zclear[3];     /* clear rectangles on depth twins */

/* The first draw of a multisampled pass: every attachment it does not clear
 * copied from its target into all its samples. cmask: the colour attachments
 * to fill; zw / sw: depth and stencil. */
static void eng_ms_reload(id<MTLRenderCommandEncoder> e, id<MTLTexture> const* tex, u32 attach,
                          u32 depth, u32 n, u32 cmask, int zw, int sw)
{
    id<MTLTexture> zbuf = eng_obj(depth);
    if (!zbuf || (!cmask && !zw && !sw)) return;
    id<MTLRenderPipelineState> pso = nil;
    for (u32 k = 0; k < s_eng_ms_reload_n && !pso; k++) {
        const EngMsReload* c = &s_eng_ms_reload[k];
        int same = c->count == attach && c->n == n && c->cmask == cmask;
        for (u32 a = 0; same && a < attach; a++) same = c->fmt[a] == [tex[a] pixelFormat];
        if (same) pso = c->pso;
    }
    if (!pso) {
        uint32_t cnt = attach;
        MTLFunctionConstantValues* fc = [MTLFunctionConstantValues new];
        [fc setConstantValue:&cnt type:MTLDataTypeUInt atIndex:0];
        NSError* err = nil;
        id<MTLFunction> fn = [s_eng_ms_lib newFunctionWithName:@"eng_ms_reload_fs" constantValues:fc error:&err];
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction   = [s_eng_helper_lib newFunctionWithName:@"eng_fullscreen_vs"];
        pd.fragmentFunction = fn;
        for (u32 a = 0; a < attach; a++) {
            pd.colorAttachments[a].pixelFormat = [tex[a] pixelFormat];
            pd.colorAttachments[a].writeMask = ((cmask >> a) & 1u) ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
        }
        pd.depthAttachmentPixelFormat   = MTL_DEPTH_FORMAT;
        pd.stencilAttachmentPixelFormat = MTL_DEPTH_FORMAT;
        pd.rasterSampleCount = n;
        if (fn) pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!pso) {
            fprintf(stderr, "[rsx engine/metal] MSAA reload pipeline failed: %s\n", [[err localizedDescription] UTF8String]);
            return;
        }
        if (s_eng_ms_reload_n < 64) {
            EngMsReload* c = &s_eng_ms_reload[s_eng_ms_reload_n++];
            for (u32 a = 0; a < attach; a++) c->fmt[a] = [tex[a] pixelFormat];
            c->count = attach; c->n = n; c->cmask = cmask; c->pso = pso;
        }
    }
    const int dsi = (zw ? 1 : 0) | (sw ? 2 : 0);
    if (!s_eng_ms_reload_ds[dsi]) {
        MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled    = zw ? YES : NO;
        if (sw) {
            MTLStencilDescriptor* sd = [MTLStencilDescriptor new];
            sd.stencilCompareFunction    = MTLCompareFunctionAlways;
            sd.stencilFailureOperation   = MTLStencilOperationReplace;
            sd.depthFailureOperation     = MTLStencilOperationReplace;
            sd.depthStencilPassOperation = MTLStencilOperationReplace;
            sd.readMask = 0xFF; sd.writeMask = 0xFF;
            dd.frontFaceStencil = sd;
            dd.backFaceStencil  = sd;
        }
        s_eng_ms_reload_ds[dsi] = [s_dev newDepthStencilStateWithDescriptor:dd];
    }
    id<MTLTexture> sv = s_eng_stencil_view[depth - 1];
    if (!sv || [sv parentTexture] != zbuf) {
        sv = [zbuf newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
        s_eng_stencil_view[depth - 1] = sv;
    }
    [e setRenderPipelineState:pso];
    [e setDepthStencilState:s_eng_ms_reload_ds[dsi]];
    [e setCullMode:MTLCullModeNone];
    [e setViewport:(MTLViewport){ 0, 0, (double)[zbuf width], (double)[zbuf height], 0.0, 1.0 }];
    for (u32 a = 0; a < 4; a++)
        [e setFragmentTexture:(a < attach ? tex[a] : s_null_tex) atIndex:a];
    [e setFragmentTexture:zbuf atIndex:4];
    [e setFragmentTexture:sv atIndex:5];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}

/* A pipeline's state for a pass of s_eng_pass_samples, built on first use. */
static id<MTLRenderPipelineState> eng_pipe_ms(u32 idx, int scaled)
{
    EngPipeline* p = &s_eng_pipe[idx];
    const int k = eng_ms_idx(s_eng_pass_samples);
    if (p->pso_ms[scaled][k]) return p->pso_ms[scaled][k];
    if (!p->pd) return nil;
    pthread_mutex_lock(&s_eng_pipe_mu);
    id<MTLRenderPipelineState> ps = p->pso_ms[scaled][k];
    if (!ps) {
        MTLRenderPipelineDescriptor* d = [p->pd copy];
        d.rasterSampleCount = s_eng_pass_samples;
        d.fragmentFunction  = (scaled && p->fs_scaled) ? p->fs_scaled : p->fs;
        NSError* err = nil;
        ps = [s_dev newRenderPipelineStateWithDescriptor:d error:&err];
        if (!ps) fprintf(stderr, "[rsx engine/metal] MSAA pipeline failed: %s\n", [[err localizedDescription] UTF8String]);
        p->pso_ms[scaled][k] = ps;
    }
    pthread_mutex_unlock(&s_eng_pipe_mu);
    return ps;
}

/* The HDR highlight plane (RSX_HDR with highlights): the packed one of the
 * other engines (rsx_draw_backend.hdr_plane_packed), RG32Uint -- x the HDR
 * colour as RGB9E5, y the 8-bit colour that went to the frame, bit 24 set --
 * at the size of the target the composite draws into, which the guest never
 * sees. A
 * pipeline whose HLSL writes it (EngPipeline.hdr_plane) has a build with the
 * plane as colour attachment 1, no blend, every channel written; a pass of
 * such draws attaches it (eng_encode_records: Metal's attachments are the
 * pass's, so those draws get a pass of their own). The present reads it for
 * the frame it was drawn beside: the same surface, the same size, since the
 * last present. Without HDR the override's second output goes nowhere --
 * Metal drops a colour output its pipeline has no attachment for. */
static id<MTLTexture>    s_eng_plane;
static __weak id<MTLTexture> s_eng_plane_owner;   /* the surface it was drawn beside */
static int               s_eng_plane_drawn;       /* since the last present */
static volatile int      s_hdr_present_on;        /* the last drawable was EDR */

static id<MTLTexture> eng_tex_owner(id<MTLTexture> t) { return [t parentTexture] ? [t parentTexture] : t; }

/* Is this draw one for a pass with the plane? The pass then has to be
 * single-sampled and have one target, as the D3D12 engine's. */
static int eng_rec_plane(const EngRecord* r)
{
    if (!s_hdr_present_on || !s_hdr_highlights || r->kind != ENG_REC_DRAW || r->nrt != 1) return 0;
    if (!r->pipeline || r->pipeline > s_eng_pipe_count) return 0;
    const EngPipeline* p = &s_eng_pipe[r->pipeline - 1];
    return p->hdr_plane && !p->plane_failed && eng_ms_samples() == 1;
}

static id<MTLRenderPipelineState> eng_pipe_plane(u32 idx, int scaled)
{
    EngPipeline* p = &s_eng_pipe[idx];
    if (p->pso_plane[scaled]) return p->pso_plane[scaled];
    if (!p->pd || p->plane_failed) return nil;
    pthread_mutex_lock(&s_eng_pipe_mu);
    id<MTLRenderPipelineState> ps = p->pso_plane[scaled];
    if (!ps && !p->plane_failed) {
        MTLRenderPipelineDescriptor* d = [p->pd copy];
        d.fragmentFunction = (scaled && p->fs_scaled) ? p->fs_scaled : p->fs;
        d.colorAttachments[1].pixelFormat     = MTLPixelFormatRG32Uint;
        d.colorAttachments[1].blendingEnabled = NO;
        d.colorAttachments[1].writeMask       = MTLColorWriteMaskAll;
        NSError* err = nil;
        ps = [s_dev newRenderPipelineStateWithDescriptor:d error:&err];
        if (!ps) {
            fprintf(stderr, "[rsx engine/metal] HDR plane pipeline failed (pipeline %u drawn without it): %s\n",
                    idx + 1, [[err localizedDescription] UTF8String]);
            p->plane_failed = 1;
        }
        p->pso_plane[scaled] = ps;
    }
    pthread_mutex_unlock(&s_eng_pipe_mu);
    return ps;
}

/* The plane at this target's size, made or remade. */
static id<MTLTexture> eng_hdr_plane_ready(id<MTLTexture> t)
{
    if (!t) return nil;
    if (!s_eng_plane || [s_eng_plane width] != [t width] || [s_eng_plane height] != [t height]) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG32Uint
                                                                                       width:[t width]
                                                                                      height:[t height]
                                                                                   mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        s_eng_plane = [s_dev newTextureWithDescriptor:td];
        s_eng_plane_drawn = 0;
        static int s_said;
        if (s_eng_plane && !s_said) {
            s_said = 1;
            fprintf(stderr, "[RSX metal] HDR: highlight plane %lux%lu\n",
                    (unsigned long)[t width], (unsigned long)[t height]);
        }
    }
    return s_eng_plane;
}

static void eng_encode_clear_rect(id<MTLCommandBuffer> cb, const EngRecord* r)
{
    id<MTLTexture> zbuf = eng_obj(r->depth);
    if (!zbuf || !s_eng_helper_lib) return;
    if (!s_eng_zclear_pso) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction   = [s_eng_helper_lib newFunctionWithName:@"eng_fullscreen_vs"];
        pd.fragmentFunction = [s_eng_helper_lib newFunctionWithName:@"eng_zclear_fs"];
        pd.depthAttachmentPixelFormat   = MTL_DEPTH_FORMAT;
        pd.stencilAttachmentPixelFormat = MTL_DEPTH_FORMAT;
        NSError* err = nil;
        s_eng_zclear_pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!s_eng_zclear_pso) {
            fprintf(stderr, "[rsx engine/metal] depth clear pipeline failed: %s\n",
                    [[err localizedDescription] UTF8String]);
            return;
        }
    }
    const int dw = (r->clear_flags & RSX_BE_CLEAR_DEPTH) ? 1 : 0;
    const int st = (r->clear_flags & RSX_BE_CLEAR_STENCIL) ? 1 : 0;
    if (!dw && !st) return;
    const int dsi = dw | (st << 1);
    if (!s_eng_zclear_ds[dsi]) {
        MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled    = dw ? YES : NO;
        if (st) {
            MTLStencilDescriptor* sd = [MTLStencilDescriptor new];
            sd.stencilCompareFunction    = MTLCompareFunctionAlways;
            sd.stencilFailureOperation   = MTLStencilOperationReplace;
            sd.depthFailureOperation     = MTLStencilOperationReplace;
            sd.depthStencilPassOperation = MTLStencilOperationReplace;
            sd.readMask = 0xFF; sd.writeMask = 0xFF;
            dd.frontFaceStencil = sd;
            dd.backFaceStencil  = sd;
        }
        s_eng_zclear_ds[dsi] = [s_dev newDepthStencilStateWithDescriptor:dd];
    }
    const NSUInteger tw = [zbuf width], th = [zbuf height];
    u32 rx = r->clear_rect[0], ry = r->clear_rect[1], rw = r->clear_rect[2], rh = r->clear_rect[3];
    const float fx = eng_obj_fx(r->depth);       /* guest pixels -> this target's */
    if (fx != 1.0f) sc_rect_f(fx, &rx, &ry, &rw, &rh);
    NSUInteger x = rx, y = ry;
    if (x >= tw || y >= th) return;
    NSUInteger w = rw, h = rh;
    if (x + w > tw) w = tw - x;
    if (y + h > th) h = th - y;
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.depthAttachment.texture       = zbuf;
    rp.depthAttachment.loadAction    = MTLLoadActionLoad;
    rp.depthAttachment.storeAction   = MTLStoreActionStore;
    rp.stencilAttachment.texture     = zbuf;
    rp.stencilAttachment.loadAction  = MTLLoadActionLoad;
    rp.stencilAttachment.storeAction = MTLStoreActionStore;
    rp.renderTargetWidth  = tw;
    rp.renderTargetHeight = th;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    if (!e) return;
    [e setRenderPipelineState:s_eng_zclear_pso];
    [e setDepthStencilState:s_eng_zclear_ds[dsi]];
    [e setStencilReferenceValue:r->clear_stencil];
    [e setScissorRect:(MTLScissorRect){ x, y, w, h }];
    const float z = r->clear_depth;
    [e setFragmentBytes:&z length:sizeof z atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    /* A current MSAA depth twin is cleared the same way (a stale one is
     * rebuilt from this target before it is used). */
    id<MTLTexture> tw2 = s_eng_twin[r->depth - 1];
    if (!tw2 || s_eng_twin_stale[r->depth - 1]) return;
    const u32 n = (u32)[tw2 sampleCount];
    __strong id<MTLRenderPipelineState>* slot = &s_eng_ms_zclear[eng_ms_idx(n)];
    if (!*slot) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction   = [s_eng_helper_lib newFunctionWithName:@"eng_fullscreen_vs"];
        pd.fragmentFunction = [s_eng_helper_lib newFunctionWithName:@"eng_zclear_fs"];
        pd.depthAttachmentPixelFormat   = MTL_DEPTH_FORMAT;
        pd.stencilAttachmentPixelFormat = MTL_DEPTH_FORMAT;
        pd.rasterSampleCount = n;
        NSError* err = nil;
        *slot = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
    }
    if (!*slot) { s_eng_twin_stale[r->depth - 1] = 1; return; }
    rp.depthAttachment.texture   = tw2;
    rp.stencilAttachment.texture = tw2;
    id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp];
    if (!e2) { s_eng_twin_stale[r->depth - 1] = 1; return; }
    [e2 setRenderPipelineState:*slot];
    [e2 setDepthStencilState:s_eng_zclear_ds[dsi]];
    [e2 setStencilReferenceValue:r->clear_stencil];
    [e2 setScissorRect:(MTLScissorRect){ x, y, w, h }];
    [e2 setFragmentBytes:&z length:sizeof z atIndex:0];
    [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e2 endEncoding];
}

/* A colour clear of a rectangle: a pass over the target alone that keeps what
 * it holds -- the half of a split-screen target the other player's view was
 * already drawn into -- and writes the clear colour inside the scissor. The
 * rectangle is in guest pixels, scaled to the target as the depth one is. A
 * multisampled pass reloads its colour samples from the target
 * (eng_ms_reload), so the target is all there is to clear. */
static void eng_encode_clear_color_rect(id<MTLCommandBuffer> cb, const EngRecord* r)
{
    id<MTLTexture> t = eng_obj(r->rt[0]);
    if (!t || !s_eng_helper_lib) return;
    const MTLPixelFormat fmt = [t pixelFormat];
    id<MTLRenderPipelineState> pso = nil;
    for (u32 k = 0; k < s_eng_clear_pso_count && !pso; k++)
        if (s_eng_clear_pso[k].fmt == fmt) pso = s_eng_clear_pso[k].pso;
    if (!pso) {
        if (s_eng_clear_pso_count >= ENG_CLEAR_PSOS) return;
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction   = [s_eng_helper_lib newFunctionWithName:@"eng_fullscreen_vs"];
        pd.fragmentFunction = [s_eng_helper_lib newFunctionWithName:@"eng_clear_fs"];
        pd.colorAttachments[0].pixelFormat = fmt;
        NSError* err = nil;
        pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!pso) {
            fprintf(stderr, "[rsx engine/metal] colour clear pipeline failed: %s\n",
                    [[err localizedDescription] UTF8String]);
            return;
        }
        s_eng_clear_pso[s_eng_clear_pso_count].fmt = fmt;
        s_eng_clear_pso[s_eng_clear_pso_count].pso = pso;
        s_eng_clear_pso_count++;
    }
    const NSUInteger tw = [t width], th = [t height];
    u32 rx = r->clear_rect[0], ry = r->clear_rect[1], rw = r->clear_rect[2], rh = r->clear_rect[3];
    const float fx = eng_obj_fx(r->rt[0]);       /* guest pixels -> this target's */
    if (fx != 1.0f) sc_rect_f(fx, &rx, &ry, &rw, &rh);
    NSUInteger x = rx, y = ry;
    if (x >= tw || y >= th) return;
    NSUInteger w = rw, h = rh;
    if (x + w > tw) w = tw - x;
    if (y + h > th) h = th - y;
    if (!w || !h) return;
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture     = t;
    rp.colorAttachments[0].loadAction  = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    if (!e) return;
    [e setRenderPipelineState:pso];
    [e setScissorRect:(MTLScissorRect){ x, y, w, h }];
    [e setFragmentBytes:r->clear_rgba length:sizeof r->clear_rgba atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
}

/* ---- replay -------------------------------------------------------------- */

/* What the pass's encoder was last given, so a draw sets only what changed.
 * Every draw used to set all of it: the pipeline, depth-stencil and raster
 * state, viewport, three buffers and the 16 + 4 texture and sampler slots,
 * about fifty calls, each one through Objective-C dispatch and the driver's
 * resource list. A new encoder starts with nothing known (eng_enc_reset).
 * Pointers are compared only: what an encoder was given stays alive until
 * its command buffer completes (commandBuffer retains it), so an address in
 * here cannot be reused within the encoder. RSX_METAL_STATE_FILTER=0, or
 * DOD3_AB=encfilter, sets everything on every draw as before. */
int g_rsx_metal_state_filter = -1;
typedef struct {
    int         valid;
    const void* pso;
    const void* ds;
    MTLCullMode cull;
    MTLWinding  wind;
    MTLDepthClipMode clip;
    u32         sref;
    float       bias, slope;
    MTLViewport vp;
    int         have_sc;
    MTLScissorRect sc;
    const void* buf[3];        /* MTL_VB_INDEX, vertex buffer(0), fragment buffer(1) */
    NSUInteger  off[3];
    const void* ftex[RSX_BE_MAX_TEXTURES];
    const void* fsamp[RSX_BE_MAX_TEXTURES];
    const void* vtex[RSX_BE_MAX_VERTEX_TEXTURES];
    const void* vsamp[RSX_BE_MAX_VERTEX_TEXTURES];
} EngEncState;
static EngEncState s_ees;
static void eng_enc_reset(void) { s_ees.valid = 0; }
static int eng_state_filter(void)
{
    if (g_rsx_metal_state_filter < 0) {
        const char* e = getenv("RSX_METAL_STATE_FILTER");
        g_rsx_metal_state_filter = e ? atoi(e) != 0 : 1;
    }
    return g_rsx_metal_state_filter;
}
#define EES_PTR(o) ((__bridge const void*)(o))
/* A buffer at an index: the offset alone when only it moved. */
static void eng_enc_vbuf(id<MTLRenderCommandEncoder> enc, int k, id<MTLBuffer> b, NSUInteger off, NSUInteger index)
{
    if (s_ees.valid && s_ees.buf[k] == EES_PTR(b)) {
        if (s_ees.off[k] != off) [enc setVertexBufferOffset:off atIndex:index];
    } else
        [enc setVertexBuffer:b offset:off atIndex:index];
    s_ees.buf[k] = EES_PTR(b);
    s_ees.off[k] = off;
}

static void eng_encode_draw(id<MTLRenderCommandEncoder> enc, const EngRecord* r,
                            id<MTLBuffer> stage, float pf)
{
    if (!r->pipeline || r->pipeline > s_eng_pipe_count) return;
    const EngPipeline* p = &s_eng_pipe[r->pipeline - 1];
    if (!p->pso) return;
    /* A pipeline whose fragment program reads WPOS has a second state that
     * divides it back to guest pixels, for passes into scaled targets; a
     * multisampled pass takes the build of either at its sample count. */
    const int use_scaled = pf != 1.0f && p->pso_scaled;
    id<MTLRenderPipelineState> ps = use_scaled ? p->pso_scaled : p->pso;
    if (s_eng_pass_samples > 1) ps = eng_pipe_ms(r->pipeline - 1, use_scaled);
    else if (s_eng_pass_plane) ps = eng_pipe_plane(r->pipeline - 1, use_scaled);
    if (!ps) return;
    if (!eng_state_filter()) s_ees.valid = 0;
    const int known = s_ees.valid;
    if (!known) {
        /* What a draw may leave unset (no scissor, no constants) is unknown
         * in a new encoder, not what the last encoder had. */
        s_ees.have_sc = 0;
        for (int k = 0; k < 3; k++) s_ees.buf[k] = NULL;
    }
    if (!known || s_ees.pso != EES_PTR(ps)) [enc setRenderPipelineState:ps];
    if (!known || s_ees.ds != EES_PTR(p->ds)) [enc setDepthStencilState:p->ds];
    if (!known || s_ees.cull != p->cull) [enc setCullMode:p->cull];
    if (!known || s_ees.wind != p->winding) [enc setFrontFacingWinding:p->winding];
    if (!known || s_ees.clip != p->clip) [enc setDepthClipMode:p->clip];
    if (!known || s_ees.sref != r->stencil_ref) [enc setStencilReferenceValue:r->stencil_ref];
    s_ees.pso = EES_PTR(ps); s_ees.ds = EES_PTR(p->ds);
    s_ees.cull = p->cull; s_ees.wind = p->winding; s_ees.clip = p->clip; s_ees.sref = r->stencil_ref;
    /* The polygon offset. A target scaled by pf has 1/pf the depth slope per
     * pixel, so the slope factor grows by pf to offset by what it did at
     * the guest's resolution; the constant units are depth steps either way. */
    const float slope = r->depth_slope * pf;
    if (!known || s_ees.bias != r->depth_bias || s_ees.slope != slope)
        [enc setDepthBias:r->depth_bias slopeScale:slope clamp:0.0f];
    s_ees.bias = r->depth_bias; s_ees.slope = slope;
    MTLViewport vp = { r->vp[0] * pf, r->vp[1] * pf, r->vp[2] * pf, r->vp[3] * pf, 0.0, 1.0 };
    if (!known || memcmp(&s_ees.vp, &vp, sizeof vp) != 0) [enc setViewport:vp];
    s_ees.vp = vp;
    if (r->sc[2] && r->sc[3]) {
        u32 x = r->sc[0], y = r->sc[1], w = r->sc[2], h = r->sc[3];
        if (pf != 1.0f) sc_rect_f(pf, &x, &y, &w, &h);
        const MTLScissorRect sc = { x, y, w, h };
        if (!known || !s_ees.have_sc || memcmp(&s_ees.sc, &sc, sizeof sc) != 0) [enc setScissorRect:sc];
        s_ees.sc = sc;
        s_ees.have_sc = 1;
    }
    id<MTLBuffer> vbuf = r->vbuf ? eng_buf(r->vbuf) : stage;
    if (!vbuf) { s_ees.valid = 0; return; }
    eng_enc_vbuf(enc, 0, vbuf, r->vb_off, MTL_VB_INDEX);
    if (r->vs_cb_bytes) eng_enc_vbuf(enc, 1, stage, r->vs_cb_off, 0);
    if (r->ps_cb_bytes) {
        if (known && s_ees.buf[2] == EES_PTR(stage)) {
            if (s_ees.off[2] != r->ps_cb_off) [enc setFragmentBufferOffset:r->ps_cb_off atIndex:1];
        } else
            [enc setFragmentBuffer:stage offset:r->ps_cb_off atIndex:1];
        s_ees.buf[2] = EES_PTR(stage);
        s_ees.off[2] = r->ps_cb_off;
    }
    /* The slots as plain pointers: an id local would be retained and
     * released for each of the forty, set or not. The tables keep them alive. */
    const void* const null_tex = EES_PTR(s_null_tex);
    const void* const dflt_samp = EES_PTR(s_default_sampler);
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        const u32 h = r->tex[u];
        const void* t = (h && h <= s_eng_obj_count) ? EES_PTR(s_eng_obj[h - 1]) : NULL;
        if (!t) t = null_tex;
        const void* sm = r->samp[u] >= 0 ? EES_PTR(s_eng_samp[r->samp[u]].samp) : dflt_samp;
        if (!known || s_ees.ftex[u] != t)
            [enc setFragmentTexture:(__bridge id<MTLTexture>)t atIndex:(NSUInteger)u];
        if (!known || s_ees.fsamp[u] != sm)
            [enc setFragmentSamplerState:(__bridge id<MTLSamplerState>)sm atIndex:(NSUInteger)u];
        s_ees.ftex[u] = t;
        s_ees.fsamp[u] = sm;
    }
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) {
        const u32 h = r->vtex[u];
        const void* t = (h && h <= s_eng_obj_count) ? EES_PTR(s_eng_obj[h - 1]) : NULL;
        if (!t) t = null_tex;
        const void* sm = r->vsamp[u] >= 0 ? EES_PTR(s_eng_samp[r->vsamp[u]].samp) : dflt_samp;
        if (!known || s_ees.vtex[u] != t)
            [enc setVertexTexture:(__bridge id<MTLTexture>)t atIndex:MTL_VTEX_INDEX(u)];
        if (!known || s_ees.vsamp[u] != sm)
            [enc setVertexSamplerState:(__bridge id<MTLSamplerState>)sm atIndex:MTL_VSAMP_INDEX(u)];
        s_ees.vtex[u] = t;
        s_ees.vsamp[u] = sm;
    }
    s_ees.valid = 1;
    /* An indexed draw is really indexed here: the index buffer is what keeps a
     * strip's shared vertices from being fetched and uploaded per triangle.
     * Only a rebuilt triangle list is ever indexed; points and lines arrive as
     * the guest issued them. */
    if (r->index_count)
        [enc drawIndexedPrimitives:r->topology
                        indexCount:r->index_count
                         indexType:MTLIndexTypeUInt32
                       indexBuffer:vbuf
                 indexBufferOffset:r->ib_off];
    else
        [enc drawPrimitives:r->topology
                vertexStart:0 vertexCount:r->vertex_count];
}

/* Is this record aimed at exactly these colour attachments, in this order? */
static int eng_record_targets_are(const EngRecord* r, const u32* rt, u32 nrt)
{
    if (r->nrt != nrt) return 0;
    for (u32 k = 0; k < nrt; k++) if (r->rt[k] != rt[k]) return 0;
    return 1;
}

/* One pass per contiguous run of draws against the same attachments, with any
 * clears immediately ahead of it folded into its load actions. A clear whose
 * targets the following draw does not share becomes a pass of its own, which
 * is what keeps a mid-frame clear ordered against the draws around it. */
/* The depth attachment for a pass whose draws named no zeta: a pipeline
 * always declares one. At RSX_SCALE=1 that is the display's shared buffer, as
 * it always was; scaled targets outgrow it, so a buffer grown to cover them. */
static id<MTLTexture> s_eng_zfallback;
static id<MTLTexture> eng_fallback_depth(id<MTLTexture> rt0)
{
    /* MetalFX Quality at 1.5x output has a native-size scene, but draws
     * menus into the larger output. A smaller depth target clips the pass. */
    if (!rt0 || (s_eng_scale == 1.0f && [s_depth width] >= [rt0 width] &&
                 [s_depth height] >= [rt0 height])) return s_depth;
    const NSUInteger w = [rt0 width], h = [rt0 height];
    if (!s_eng_zfallback || [s_eng_zfallback width] < w || [s_eng_zfallback height] < h) {
        const NSUInteger nw = s_eng_zfallback && [s_eng_zfallback width]  > w ? [s_eng_zfallback width]  : w;
        const NSUInteger nh = s_eng_zfallback && [s_eng_zfallback height] > h ? [s_eng_zfallback height] : h;
        MTLTextureDescriptor* td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTL_DEPTH_FORMAT
                                                               width:nw height:nh mipmapped:NO];
        td.usage       = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> z = [s_dev newTextureWithDescriptor:td];
        if (!z) return s_depth;
        s_eng_zfallback = z;
    }
    return s_eng_zfallback;
}

static u32 s_ft_passes, s_ft_resolves, s_ft_copies;   /* PS3_FTRACE: per command buffer */
/* ---- object motion ("two sizes") -----------------------------------------
 *
 * The motion made from the kept depth and the view (eng_motion_fs) is the
 * camera's: a character running in front of it would be told it moved with
 * the ground behind. So, as the D3D12 engine does, each opaque draw of the
 * view whose vertex constants changed since the last frame (the draw engine
 * hands those over: bind_vs_constants_prev) is drawn again into a target of
 * its own (s_eng_om, RGBA32Float, the depth target's size) with the scene's
 * depth bound for testing only, by a build of its pipeline whose vertex
 * function is the title's vertex program twice -- once as it is, once with
 * every constant read from the last frame's (buffer 2) -- and whose fragment
 * function writes where the surface was minus where it is, in UV, with its
 * depth (rsx_temporal_passes.h's kVelocityPS). Bones, a moving prop and the
 * camera are all in the constants, so nothing about the title's programs
 * needs to be known. Metal's attachments are the pass's, so the draws are not
 * drawn again right after themselves: a pass of the scene that had any is
 * followed by one pass of them all, tested against the depth as that pass
 * left it. Each build is made once, on a queue of its own; until it is ready
 * its draws have the camera's motion. Triangles only (a point's vertex
 * function would have to write its size). RSX_OBJECT_MOTION=0 leaves it out
 * (rsx_draw_engine.c). */
static id<MTLDepthStencilState> s_eng_vel_ds;
static dispatch_queue_t s_eng_vel_q;
static const char kEngVelPS[] =
    "struct VelIn { float4 pos : SV_Position; float4 cur : TEXCOORD0; float4 prev : TEXCOORD1; };\n"
    "float4 main(VelIn i) : SV_Target {\n"
    "    if (i.prev.w <= 1e-6 || i.cur.w <= 1e-6) return float4(0.0, 0.0, i.pos.z, 0.0);\n"
    "    const float2 c = i.cur.xy / i.cur.w, p = i.prev.xy / i.prev.w;\n"
    "    return float4((p - c) * float2(0.5, -0.5), i.pos.z, 1.0);\n"
    "}\n";

/* The vertex program's text with a second run of it on the last frame's
 * constants (vp_p, buffer 2): rsx_cur and rsx_prev, and a main that passes on
 * both positions (rsx_d3d12_engine.c's eng_vel_vs_text). NULL if the text is
 * not of the decompiler's shape. */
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

/* The pipeline's object-motion build, or nil while it is being made (asked
 * for here, once) or could not be. */
static id<MTLRenderPipelineState> eng_vel_pso(u32 pipeline)
{
    if (!pipeline || pipeline > s_eng_pipe_count) return nil;
    EngPipeline* p = &s_eng_pipe[pipeline - 1];
    pthread_mutex_lock(&s_eng_pipe_mu);
    id<MTLRenderPipelineState> ps = p->vel_pso;
    const int ask = !ps && !p->vel_asked && !p->vel_failed && p->vs_text && p->pd;
    char* text = NULL;
    MTLRenderPipelineDescriptor* pd = nil;
    MTLRenderPipelineDescriptor* base = nil;
    if (ask) {
        p->vel_asked = 1;
        text = eng_vel_vs_text(p->vs_text);
        if (text) { base = p->pd; pd = [p->pd copy]; }
        else p->vel_failed = 1;
    }
    pthread_mutex_unlock(&s_eng_pipe_mu);
    if (text) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            s_eng_vel_q = dispatch_queue_create("rsx motion pipelines",
                dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
        });
        dispatch_async(s_eng_vel_q, ^{ @autoreleasepool {
            id<MTLFunction> vs = eng_function(text, RSX_SHADER_STAGE_VERTEX, "vpv");
            id<MTLFunction> fs = eng_function(kEngVelPS, RSX_SHADER_STAGE_FRAGMENT, "fpv");
            free(text);
            id<MTLRenderPipelineState> built = nil;
            NSError* err = nil;
            if (vs && fs) {
                pd.vertexFunction   = vs;
                pd.fragmentFunction = fs;
                for (NSUInteger k = 0; k < RSX_BE_MAX_COLOR_TARGETS + 1; k++) {
                    pd.colorAttachments[k].pixelFormat     = MTLPixelFormatInvalid;
                    pd.colorAttachments[k].blendingEnabled = NO;
                    pd.colorAttachments[k].writeMask       = MTLColorWriteMaskAll;
                }
                pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
                pd.rasterSampleCount      = 1;
                pd.alphaToCoverageEnabled = NO;
                built = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
            }
            pthread_mutex_lock(&s_eng_pipe_mu);
            if (p->pd == base) {
                if (built) p->vel_pso = built;
                else p->vel_failed = 1;
            }
            pthread_mutex_unlock(&s_eng_pipe_mu);
            if (!built) {
                static int n;
                if (n < 8 && ++n)
                    fprintf(stderr, "[rsx engine/metal] object motion: no build for pipeline %u%s%s\n", pipeline,
                            err ? ": " : "", err ? [[err localizedDescription] UTF8String] : "");
            }
        } });
    }
    return ps;
}

/* A draw that is drawn again for its own motion. */
static int eng_rec_velocity(const EngRecord* r)
{
    if (r->kind != ENG_REC_DRAW || !r->vsp_bytes || !r->vs_cb_bytes || !r->depth || !r->nrt) return 0;
    if (r->topology != MTLPrimitiveTypeTriangle && r->topology != MTLPrimitiveTypeTriangleStrip) return 0;
    if (!r->pipeline || r->pipeline > s_eng_pipe_count) return 0;
    return s_eng_pipe[r->pipeline - 1].dwrite;
}

/* After a pass of records [from, to) against `depth` (zbuf, single-sampled,
 * pf host pixels per guest pixel): those draws again, into s_eng_om. */
static void eng_encode_velocity(id<MTLCommandBuffer> cb, id<MTLBuffer> stage, u32 from, u32 to,
                                u32 depth, id<MTLTexture> zbuf, float pf)
{
    if (!s_eng_split || !g_rsx_motion_on || !zbuf || [zbuf pixelFormat] != MTL_DEPTH_FORMAT) return;
    id<MTLRenderCommandEncoder> e = nil;
    for (u32 i = from; i < to; i++) {
        const EngRecord* r = &s_eng_rec[i];
        if (r->depth != depth || !eng_rec_velocity(r)) continue;
        id<MTLRenderPipelineState> ps = eng_vel_pso(r->pipeline);
        id<MTLBuffer> vbuf = r->vbuf ? eng_buf(r->vbuf) : stage;
        if (!ps || !vbuf) continue;
        if (!e) {
            const NSUInteger zw = [zbuf width], zh = [zbuf height];
            if (!s_eng_om || [s_eng_om width] != zw || [s_eng_om height] != zh) {
                s_eng_om = eng_up_texture(s_eng_om, MTLPixelFormatRGBA32Float, zw, zh,
                                          MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
                s_eng_om_frame = 0;
            }
            if (!s_eng_om) return;
            if (!s_eng_vel_ds) {
                /* against the depth the draws themselves wrote: where each is in front */
                MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
                dd.depthCompareFunction = MTLCompareFunctionLessEqual;
                dd.depthWriteEnabled    = NO;
                s_eng_vel_ds = [s_dev newDepthStencilStateWithDescriptor:dd];
                if (!s_eng_vel_ds) return;
            }
            MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture     = s_eng_om;
            rp.colorAttachments[0].loadAction  = s_eng_om_frame == r->vsp_frame + 1u ? MTLLoadActionLoad
                                                                                     : MTLLoadActionClear;
            rp.colorAttachments[0].clearColor  = MTLClearColorMake(0, 0, 0, 0);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.depthAttachment.texture         = zbuf;
            rp.depthAttachment.loadAction      = MTLLoadActionLoad;
            rp.depthAttachment.storeAction     = MTLStoreActionStore;
            rp.stencilAttachment.texture       = zbuf;
            rp.stencilAttachment.loadAction    = MTLLoadActionLoad;
            rp.stencilAttachment.storeAction   = MTLStoreActionStore;
            e = [cb renderCommandEncoderWithDescriptor:rp];
            if (!e) return;
            s_eng_om_frame = r->vsp_frame + 1u;
            [e setDepthStencilState:s_eng_vel_ds];
        }
        const EngPipeline* p = &s_eng_pipe[r->pipeline - 1];
        [e setRenderPipelineState:ps];
        [e setCullMode:p->cull];
        [e setFrontFacingWinding:p->winding];
        [e setDepthClipMode:p->clip];
        [e setDepthBias:r->depth_bias slopeScale:r->depth_slope * pf clamp:0.0f];
        [e setViewport:(MTLViewport){ r->vp[0] * pf, r->vp[1] * pf, r->vp[2] * pf, r->vp[3] * pf, 0.0, 1.0 }];
        u32 x = 0, y = 0, w = (u32)[s_eng_om width], h = (u32)[s_eng_om height];
        if (r->sc[2] && r->sc[3]) {
            x = r->sc[0]; y = r->sc[1]; w = r->sc[2]; h = r->sc[3];
            if (pf != 1.0f) sc_rect_f(pf, &x, &y, &w, &h);
        }
        [e setScissorRect:(MTLScissorRect){ x, y, w, h }];
        [e setVertexBuffer:vbuf offset:r->vb_off atIndex:MTL_VB_INDEX];
        [e setVertexBuffer:stage offset:r->vs_cb_off atIndex:0];
        [e setVertexBuffer:stage offset:r->vsp_off atIndex:2];
        for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) {
            id<MTLTexture> t = eng_obj(r->vtex[u]);
            [e setVertexTexture:(t ? t : s_null_tex) atIndex:MTL_VTEX_INDEX(u)];
            [e setVertexSamplerState:(r->vsamp[u] >= 0 ? s_eng_samp[r->vsamp[u]].samp : s_default_sampler)
                             atIndex:MTL_VSAMP_INDEX(u)];
        }
        if (r->index_count)
            [e drawIndexedPrimitives:r->topology indexCount:r->index_count indexType:MTLIndexTypeUInt32
                         indexBuffer:vbuf indexBufferOffset:r->ib_off];
        else
            [e drawPrimitives:r->topology vertexStart:0 vertexCount:r->vertex_count];
    }
    if (e) {
        [e endEncoding];
        /* RSX_TEMPORAL_LOG=<present>: the passes of own motion, as the motion rows */
        static int lg = -1; static u32 at;
        if (lg < 0) { const char* v = getenv("RSX_TEMPORAL_LOG"); lg = v ? 60 : 0; at = v ? (u32)atoi(v) : 0; }
        if (lg > 0 && s_eng_om_frame >= at + 1u && lg--) {
            u32 n = 0, all = 0;
            for (u32 i = from; i < to; i++)
                if (s_eng_rec[i].depth == depth && eng_rec_velocity(&s_eng_rec[i])) { all++; n += eng_vel_pso(s_eng_rec[i].pipeline) != nil; }
            fprintf(stderr, "[temporal] present %u: own motion of %u of %u draws\n", s_eng_om_frame - 1u, n, all);
        }
    }
}

/* RSX_PASS_LABELS=1: each encoder the engine makes is labelled (what it draws
 * into, its size and format, its draws, its load actions), so a GPU trace
 * (Instruments, xctrace's Metal System Trace) names the passes. */
static int eng_pass_labels(void)
{
    static int on = -1;
    if (on < 0) on = getenv("RSX_PASS_LABELS") ? 1 : 0;
    return on;
}
/* RSX_PASS_SPLIT=1 (with the labels): every draw of a single-sampled pass in
 * an encoder of its own, labelled with its shaders' hashes, so a trace times
 * each draw. For profiling only: the passes reload what the one before
 * stored, and occlusion counts cover one draw each, not the whole query. */
static int eng_pass_split(void)
{
    static int on = -1;
    if (on < 0) on = eng_pass_labels() && getenv("RSX_PASS_SPLIT") ? 1 : 0;
    return on;
}
static char eng_load_char(MTLLoadAction a)
{
    return a == MTLLoadActionClear ? 'C' : a == MTLLoadActionLoad ? 'L' : 'D';
}
static void eng_label(id<MTLCommandEncoder> e, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void eng_label(id<MTLCommandEncoder> e, const char* fmt, ...)
{
    if (!e || !eng_pass_labels()) return;
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    e.label = [NSString stringWithUTF8String:b];
}

static void eng_encode_records(id<MTLCommandBuffer> cb, id<MTLBuffer> stage)
{
    u32 i = 0;
    s_ft_passes = s_ft_resolves = s_ft_copies = 0;
    while (i < s_eng_rec_count) {
        if (s_eng_rec[i].kind == ENG_REC_CLEAR_DS_RECT) {
            eng_encode_clear_rect(cb, &s_eng_rec[i++]);
            continue;
        }
        if (s_eng_rec[i].kind == ENG_REC_CLEAR_COLOR_RECT) {
            eng_encode_clear_color_rect(cb, &s_eng_rec[i++]);
            continue;
        }
        /* MetalFX's temporal upscaler's ("two sizes") */
        if (s_eng_rec[i].kind == ENG_REC_DEPTH_KEEP) {
            eng_encode_depth_keep(cb, &s_eng_rec[i++]);
            continue;
        }
        if (s_eng_rec[i].kind == ENG_REC_RES_TO_OUT) {
            const EngRecord* r = &s_eng_rec[i++];
            eng_encode_res_to_out(cb, r->rt[0], r->resolve_dst);
            continue;
        }
        if (s_eng_rec[i].kind == ENG_REC_UPSCALE) {
            eng_encode_upscale(cb, &s_eng_rec[i++]);
            continue;
        }
        if (s_eng_rec[i].kind == ENG_REC_COLOR_COPY) {
            const EngRecord* r = &s_eng_rec[i++];
            id<MTLTexture> src = eng_obj(r->depth);
            id<MTLTexture> dst = eng_obj(r->resolve_dst);
            if (!src || !dst || [src width] != [dst width] ||
                [src height] != [dst height] || [src pixelFormat] != [dst pixelFormat]) {
                s_eng_dropped++; continue;
            }
            id<MTLBlitCommandEncoder> copy = [cb blitCommandEncoder];
            if (!copy) { s_eng_dropped++; continue; }
            s_ft_copies++;
            eng_label(copy, "copy %lux%lu f%lu", (unsigned long)[src width], (unsigned long)[src height],
                      (unsigned long)[src pixelFormat]);
            [copy copyFromTexture:src sourceSlice:0 sourceLevel:0
                   sourceOrigin:MTLOriginMake(0, 0, 0)
                     sourceSize:MTLSizeMake([src width], [src height], 1)
                      toTexture:dst destinationSlice:0 destinationLevel:0
              destinationOrigin:MTLOriginMake(0, 0, 0)];
            [copy endEncoding];
            continue;
        }
        if (s_eng_rec[i].kind == ENG_REC_DEPTH_COLOR) {
            const EngRecord* r = &s_eng_rec[i++];
            id<MTLTexture> src = eng_obj(r->depth);
            id<MTLTexture> dst = eng_obj(r->resolve_dst);
            /* The destination's format names the conversion. */
            id<MTLRenderPipelineState> pso = !dst ? nil :
                s_eng_depth_color_pso[[dst pixelFormat] == MTLPixelFormatR16Unorm];
            if (!src || !pso) continue;
            MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture     = dst;
            rp.colorAttachments[0].loadAction  = MTLLoadActionDontCare;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            if (!e) continue;
            s_ft_resolves++;
            eng_label(e, "depth->colour %lux%lu", (unsigned long)[dst width], (unsigned long)[dst height]);
            [e setRenderPipelineState:pso];
            [e setFragmentTexture:src atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding];
            continue;
        }
        if (s_eng_rec[i].kind == ENG_REC_DEPTH_RESOLVE) {
            const EngRecord* r = &s_eng_rec[i++];
            id<MTLTexture> src = eng_obj(r->depth);
            id<MTLTexture> dst = eng_obj(r->resolve_dst);
            id<MTLRenderPipelineState> pso = r->resolve_packed ? s_eng_depth_pack_pso : s_eng_depth_pso;
            if (!src || !dst || !pso) continue;
            MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture     = dst;
            rp.colorAttachments[0].loadAction  = MTLLoadActionDontCare;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            if (!e) continue;
            s_ft_resolves++;
            eng_label(e, "depth resolve %lux%lu", (unsigned long)[dst width], (unsigned long)[dst height]);
            [e setRenderPipelineState:pso];
            [e setFragmentTexture:src atIndex:0];
            [e setFragmentSamplerState:s_eng_point_sampler atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding];
            continue;
        }

        /* The clears queued ahead of this pass. A colour clear names one
         * surface and an MRT set arrives as one clear per target, so they are
         * collected rather than compared: they become load actions on the
         * pass below when the draw that follows writes the same targets. */
        u32 n_cc = 0;
        u32 cc_surf[RSX_BE_MAX_COLOR_TARGETS];
        float cc_rgba[RSX_BE_MAX_COLOR_TARGETS][4];
        int have_clear_ds = 0;
        u32 cd = 0, ds_flags = 0;
        float cdepth = 1.0f;
        u8 cstencil = 0;
        while (i < s_eng_rec_count && s_eng_rec[i].kind != ENG_REC_DRAW &&
               s_eng_rec[i].kind != ENG_REC_DEPTH_RESOLVE &&
               s_eng_rec[i].kind != ENG_REC_COLOR_COPY &&
               s_eng_rec[i].kind != ENG_REC_DEPTH_COLOR &&
               s_eng_rec[i].kind != ENG_REC_DEPTH_KEEP &&
               s_eng_rec[i].kind != ENG_REC_RES_TO_OUT &&
               s_eng_rec[i].kind != ENG_REC_UPSCALE &&
               s_eng_rec[i].kind != ENG_REC_CLEAR_DS_RECT &&
               s_eng_rec[i].kind != ENG_REC_CLEAR_COLOR_RECT) {
            const EngRecord* r = &s_eng_rec[i];
            if (r->kind == ENG_REC_CLEAR_COLOR) {
                u32 k = 0;
                while (k < n_cc && cc_surf[k] != r->rt[0]) k++;
                if (k == n_cc) {
                    if (n_cc == RSX_BE_MAX_COLOR_TARGETS) break;
                    cc_surf[n_cc++] = r->rt[0];
                }
                memcpy(cc_rgba[k], r->clear_rgba, sizeof cc_rgba[k]);
            } else {
                if (have_clear_ds && r->depth != cd) break;
                cd = r->depth;
                ds_flags |= r->clear_flags;
                cdepth = r->clear_depth;
                cstencil = r->clear_stencil;
                have_clear_ds = 1;
            }
            i++;
        }

        /* What the pass attaches: the following draw's targets when it writes
         * every surface the clears named, else the cleared surfaces on their
         * own -- which is what keeps a mid-frame clear ordered against the
         * draws around it. */
        u32 rt[RSX_BE_MAX_COLOR_TARGETS];
        u32 nrt = n_cc;
        for (u32 k = 0; k < n_cc; k++) rt[k] = cc_surf[k];
        u32 depth = have_clear_ds ? cd : 0;
        if (i < s_eng_rec_count && s_eng_rec[i].kind == ENG_REC_DRAW &&
            (!have_clear_ds || s_eng_rec[i].depth == cd)) {
            const EngRecord* d = &s_eng_rec[i];
            int covered = 1;
            for (u32 k = 0; k < n_cc && covered; k++) {
                int found = 0;
                for (u32 j = 0; j < d->nrt; j++)
                    if (d->rt[j] == cc_surf[k]) found = 1;
                covered = found;
            }
            if (covered) {
                nrt = d->nrt;
                for (u32 k = 0; k < nrt; k++) rt[k] = d->rt[k];
                depth = d->depth;
            }
        }

        /* Metal wants every attachment the same size, and the engine registers
         * an MRT set's members at target A's, so a set whose members disagree
         * is one this frame cannot honour: it stops at the gap, as the vtable
         * path's begin_pass does. */
        id<MTLTexture> tex[RSX_BE_MAX_COLOR_TARGETS];
        u32 attach = 0;
        for (u32 k = 0; k < nrt; k++) {
            id<MTLTexture> t = eng_obj(rt[k]);
            if (!t) break;
            if (attach && ([t width]  != [tex[0] width] ||
                           [t height] != [tex[0] height])) break;
            tex[attach++] = t;
        }
        id<MTLTexture> zbuf = eng_obj(depth);
        if (!attach && !zbuf) { if (i < s_eng_rec_count && s_eng_rec[i].kind == ENG_REC_DRAW) i++; continue; }
        /* A pipeline always declares the depth attachment, so a draw pass
         * always has to have one; the display's shared buffer is the fallback
         * for a guest that never declared a zeta. */
        id<MTLTexture> zfallback = attach ? eng_fallback_depth(tex[0]) : nil;
        if (attach && !zbuf) zbuf = zfallback;

        /* MSAA: the twins this pass draws into, made current first. */
        u32 msn = (attach == nrt) ? eng_ms_pass(rt, attach, depth, zbuf, zfallback) : 1;
        id<MTLTexture> twin[RSX_BE_MAX_COLOR_TARGETS];
        id<MTLTexture> ztwin = nil;
        if (msn > 1) {
            int ok = 1;
            for (u32 k = 0; k < attach && ok; k++) ok = (twin[k] = eng_ms_twin(rt[k], msn)) != nil;
            if (ok) ok = (ztwin = eng_ms_twin(depth, msn)) != nil;
            if (!ok) msn = 1;
        }

        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        const u32 vis_pass = ++s_vis_serial ? s_vis_serial : ++s_vis_serial;
        if (s_vis_buf) {
            rp.visibilityResultBuffer = s_vis_buf;
            /* The accumulate type is macOS 26's; an older SDK (the macos-14
             * CI runner's) has no name for it, so the line is for the SDKs
             * that do, and the per-pass counter chain stands in below. */
#if defined(MAC_OS_VERSION_26_0) && MAC_OS_X_VERSION_MAX_ALLOWED >= MAC_OS_VERSION_26_0
            if (eng_vis_accumulates()) {
                if (@available(macOS 26.0, *)) rp.visibilityResultType = MTLVisibilityResultTypeAccumulate;
            }
#endif
        }
        for (u32 k = 0; k < attach; k++) {
            rp.colorAttachments[k].texture     = tex[k];
            rp.colorAttachments[k].storeAction = MTLStoreActionStore;
            int cleared = -1;
            for (u32 c = 0; c < n_cc; c++) if (cc_surf[c] == rt[k]) cleared = (int)c;
            if (cleared >= 0) {
                rp.colorAttachments[k].loadAction = MTLLoadActionClear;
                rp.colorAttachments[k].clearColor =
                    MTLClearColorMake(cc_rgba[cleared][0], cc_rgba[cleared][1],
                                      cc_rgba[cleared][2], cc_rgba[cleared][3]);
            } else {
                rp.colorAttachments[k].loadAction = MTLLoadActionLoad;
            }
        }
        if (zbuf) {
            const int clear_here = have_clear_ds && depth == cd;
            rp.depthAttachment.texture       = zbuf;
            rp.depthAttachment.storeAction   = MTLStoreActionStore;
            rp.depthAttachment.loadAction    =
                (clear_here && (ds_flags & RSX_BE_CLEAR_DEPTH))
                    ? MTLLoadActionClear : MTLLoadActionLoad;
            rp.depthAttachment.clearDepth    = (double)cdepth;
            rp.stencilAttachment.texture     = zbuf;
            rp.stencilAttachment.storeAction = MTLStoreActionStore;
            rp.stencilAttachment.loadAction  =
                (clear_here && (ds_flags & RSX_BE_CLEAR_STENCIL))
                    ? MTLLoadActionClear : MTLLoadActionLoad;
            rp.stencilAttachment.clearStencil = cstencil;
        }
        if (!attach) {
            rp.renderTargetWidth  = [zbuf width];
            rp.renderTargetHeight = [zbuf height];
        }
        u32 ms_cmask = 0;
        int ms_zw = 0, ms_sw = 0;
        if (msn > 1) {
            /* Draw into the twins (tile memory); resolve into the targets as
             * the pass ends; what it does not clear is reloaded first. */
            for (u32 k = 0; k < attach; k++) {
                rp.colorAttachments[k].texture        = twin[k];
                rp.colorAttachments[k].resolveTexture = tex[k];
                rp.colorAttachments[k].storeAction    = MTLStoreActionMultisampleResolve;
                if (rp.colorAttachments[k].loadAction != MTLLoadActionClear) {
                    rp.colorAttachments[k].loadAction = MTLLoadActionDontCare;
                    ms_cmask |= 1u << k;
                }
            }
            const int zstale = s_eng_twin_stale[depth - 1];
            rp.depthAttachment.texture             = ztwin;
            rp.depthAttachment.resolveTexture      = zbuf;
            rp.depthAttachment.depthResolveFilter  = MTLMultisampleDepthResolveFilterSample0;
            rp.depthAttachment.storeAction         = MTLStoreActionStoreAndMultisampleResolve;
            if (rp.depthAttachment.loadAction != MTLLoadActionClear && zstale) {
                rp.depthAttachment.loadAction = MTLLoadActionDontCare;
                ms_zw = 1;
            }
            rp.stencilAttachment.texture             = ztwin;
            rp.stencilAttachment.resolveTexture      = zbuf;
            rp.stencilAttachment.stencilResolveFilter = MTLMultisampleStencilResolveFilterSample0;
            rp.stencilAttachment.storeAction         = MTLStoreActionStoreAndMultisampleResolve;
            if (rp.stencilAttachment.loadAction != MTLLoadActionClear && zstale) {
                rp.stencilAttachment.loadAction = MTLLoadActionDontCare;
                ms_sw = 1;
            }
            s_eng_twin_stale[depth - 1] = 0;
        }

        /* The HDR highlight plane: a pass of the draws that write it, which
         * attaches it -- cleared by the first since the last present, so a
         * pixel no composite covered matches nothing -- and ends at the first
         * draw that does not (and the other way round). */
        const int want_plane = i < s_eng_rec_count && eng_rec_plane(&s_eng_rec[i]);
        int plane_pass = 0;
        if (want_plane && msn == 1 && attach == 1 && nrt == 1) {
            id<MTLTexture> pl = eng_hdr_plane_ready(tex[0]);
            if (pl) {
                rp.colorAttachments[1].texture     = pl;
                rp.colorAttachments[1].loadAction  = s_eng_plane_drawn ? MTLLoadActionLoad : MTLLoadActionClear;
                rp.colorAttachments[1].clearColor  = MTLClearColorMake(0, 0, 0, 0);
                rp.colorAttachments[1].storeAction = MTLStoreActionStore;
                s_eng_plane_drawn = 1;
                s_eng_plane_owner = eng_tex_owner(tex[0]);
                plane_pass = 1;
            }
        }
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        eng_enc_reset();
        u32 cur_vis = 0;
        if (enc && msn > 1) eng_ms_reload(enc, tex, attach, depth, msn, ms_cmask, ms_zw, ms_sw);
        int pass_zwrite = have_clear_ds && depth == cd;
        /* A draw's pipeline declares as many colour attachments as its record
         * named, so a pass that could not bind them all takes its clears and
         * skips those draws rather than encoding a mismatch. */
        if (!enc || attach != nrt) {
            if (enc) [enc endEncoding];
            if (depth && have_clear_ds && depth == cd && s_eng_twin[depth - 1]) s_eng_twin_stale[depth - 1] = 1;
            while (i < s_eng_rec_count && s_eng_rec[i].kind == ENG_REC_DRAW &&
                   eng_record_targets_are(&s_eng_rec[i], rt, nrt)) i++;
            continue;
        }
        /* Host pixels per guest pixel of what this pass draws into: the
         * draws' viewports, scissors and WPOS follow it (eng_scales). */
        const float pf = attach ? eng_obj_fx(rt[0]) : eng_obj_fx(depth);
        s_ft_passes++;
        const u32 pass_from = i;
        const int split = eng_pass_split() && msn == 1;
        while (i < s_eng_rec_count && s_eng_rec[i].kind == ENG_REC_DRAW &&
               eng_record_targets_are(&s_eng_rec[i], rt, nrt) &&
               (s_eng_rec[i].depth == depth ||
                (!s_eng_rec[i].depth && zbuf == zfallback)) &&
               eng_rec_plane(&s_eng_rec[i]) == want_plane) {
            if (split) {
                if (i > pass_from) {
                    [enc endEncoding];
                    for (u32 k = 0; k < attach; k++) rp.colorAttachments[k].loadAction = MTLLoadActionLoad;
                    if (plane_pass) rp.colorAttachments[1].loadAction = MTLLoadActionLoad;
                    if (zbuf) {
                        rp.depthAttachment.loadAction = MTLLoadActionLoad;
                        rp.stencilAttachment.loadAction = MTLLoadActionLoad;
                    }
                    enc = [cb renderCommandEncoderWithDescriptor:rp];
                    eng_enc_reset();
                    if (!enc) break;
                    if (s_vis_buf) cur_vis = 0;
                }
                const u32 lpi = s_eng_rec[i].pipeline;
                const EngPipeline* lp = (lpi && lpi <= s_eng_pipe_count) ? &s_eng_pipe[lpi - 1] : NULL;
                id<MTLTexture> t0 = attach ? tex[0] : zbuf;
                eng_label(enc, "P%u.%u %lux%lu f%lu vs %016llx fs %016llx%s%s", s_ft_passes, i - pass_from,
                          (unsigned long)[t0 width], (unsigned long)[t0 height], (unsigned long)[t0 pixelFormat],
                          lp ? (unsigned long long)lp->vs_h : 0ull, lp ? (unsigned long long)lp->ps_h : 0ull,
                          lp && lp->blend0 ? " blend" : "", lp && lp->zwrite ? " zw" : "");
            }
            if (s_vis_buf && s_eng_rec[i].vis != cur_vis) {
                cur_vis = s_eng_rec[i].vis;
                if (cur_vis) {
                    const u32 ctr = eng_vis_counter(cur_vis - 1, vis_pass);
                    [enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:(NSUInteger)ctr * 8u];
                    s_vis_fx2[ctr] = pf * pf * (float)msn;   /* samples, in guest pixels */
                } else
                    [enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
            }
            const u32 pi = s_eng_rec[i].pipeline;
            if (pi && pi <= s_eng_pipe_count && s_eng_pipe[pi - 1].zwrite) pass_zwrite = 1;
            s_eng_pass_samples = msn;
            s_eng_pass_plane = plane_pass;
            eng_encode_draw(enc, &s_eng_rec[i], stage, pf);
            s_eng_pass_samples = 1;
            s_eng_pass_plane = 0;
            i++;
        }
        if (!enc) continue;
        if (eng_pass_labels() && !split) {
            id<MTLTexture> t0 = attach ? tex[0] : zbuf;
            eng_label(enc, "pass %u: %lux%lu f%lu x%u z%lu %c%c%c ms%u d%u%s", s_ft_passes,
                      (unsigned long)[t0 width], (unsigned long)[t0 height], (unsigned long)[t0 pixelFormat], attach,
                      zbuf ? (unsigned long)[zbuf pixelFormat] : 0ul,
                      attach ? eng_load_char(rp.colorAttachments[0].loadAction) : '-',
                      zbuf ? eng_load_char(rp.depthAttachment.loadAction) : '-',
                      zbuf ? eng_load_char(rp.stencilAttachment.loadAction) : '-', msn, i - pass_from,
                      zbuf == zfallback ? " zfb" : "");
        }
        [enc endEncoding];
        if (s_eng_split && msn == 1 && depth && zbuf != zfallback)
            eng_encode_velocity(cb, stage, pass_from, i, depth, zbuf, pf);
        /* A single-sampled pass that wrote depth or stencil leaves the depth
         * twin behind. */
        if (msn == 1 && depth && zbuf != zfallback && pass_zwrite && s_eng_twin[depth - 1])
            s_eng_twin_stale[depth - 1] = 1;
    }
}

/* A full-screen helper pipeline into one colour format, made on first use. */
static id<MTLRenderPipelineState> eng_present_pso(NSString* fs, MTLPixelFormat fmt,
                                                  __strong id<MTLRenderPipelineState>* cache, MTLPixelFormat* cache_fmt)
{
    if (*cache && *cache_fmt == fmt) return *cache;
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction   = [s_eng_helper_lib newFunctionWithName:@"eng_fullscreen_vs"];
    pd.fragmentFunction = [s_eng_helper_lib newFunctionWithName:fs];
    pd.colorAttachments[0].pixelFormat = fmt;
    NSError* err = nil;
    *cache = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!*cache) fprintf(stderr, "[rsx engine/metal] %s pipeline failed: %s\n", [fs UTF8String],
                         [[err localizedDescription] UTF8String]);
    *cache_fmt = fmt;
    return *cache;
}

/* RSX_AA=fxaa: FXAA on the finished frame at its own size, into a frame-sized
 * target the window blit then reads. Live: rsx_aa_mode is read per frame. */
static id<MTLTexture> s_eng_fxaa_tex;
static id<MTLRenderPipelineState> s_eng_fxaa_pso, s_eng_blit_area_pso, s_eng_hdr_pso;
static MTLPixelFormat s_eng_fxaa_fmt, s_eng_blit_area_fmt, s_eng_hdr_fmt;
static id<MTLTexture> eng_fxaa(id<MTLCommandBuffer> cb, id<MTLTexture> src)
{
    if (rsx_aa_mode() != 1 || !s_eng_linear_sampler) return src;
    id<MTLRenderPipelineState> pso = eng_present_pso(@"eng_fxaa_fs", [src pixelFormat], &s_eng_fxaa_pso, &s_eng_fxaa_fmt);
    if (!pso) return src;
    if (!s_eng_fxaa_tex || [s_eng_fxaa_tex width] != [src width] || [s_eng_fxaa_tex height] != [src height] ||
        [s_eng_fxaa_tex pixelFormat] != [src pixelFormat]) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:[src pixelFormat]
                                                                                       width:[src width]
                                                                                      height:[src height]
                                                                                   mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;   /* default storage: frame grabs read it */
        s_eng_fxaa_tex = [s_dev newTextureWithDescriptor:td];
        if (!s_eng_fxaa_tex) return src;
    }
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture     = s_eng_fxaa_tex;
    rp.colorAttachments[0].loadAction  = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    if (!e) return src;
    [e setRenderPipelineState:pso];
    [e setFragmentTexture:src atIndex:0];
    [e setFragmentSamplerState:s_eng_linear_sampler atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    return s_eng_fxaa_tex;
}

/* RSX_AA=smaa: SMAA 1x on the display buffer -- luma edges into an RG8
 * target, blending weights (AreaTex/SearchTex lookups) into an RGBA8 one,
 * then the neighbourhood blend into a texture of src's size and format. nil
 * (and the frame goes on without it) if any step cannot be set up. */
static id<MTLRenderPipelineState> eng_smaa_pso(NSString* vs, NSString* fs, MTLPixelFormat fmt)
{
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction   = [s_eng_smaa_lib newFunctionWithName:vs];
    pd.fragmentFunction = [s_eng_smaa_lib newFunctionWithName:fs];
    pd.colorAttachments[0].pixelFormat = fmt;
    NSError* err = nil;
    id<MTLRenderPipelineState> p = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!p) fprintf(stderr, "[rsx engine/metal] SMAA pipeline %s failed (SMAA off): %s\n",
                    [fs UTF8String], [[err localizedDescription] UTF8String]);
    return p;
}
static id<MTLTexture> eng_smaa_target(id<MTLTexture> t, MTLPixelFormat fmt, NSUInteger w, NSUInteger h)
{
    if (t && [t width] == w && [t height] == h && [t pixelFormat] == fmt) return t;
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                     width:w height:h mipmapped:NO];
    td.usage       = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    return [s_dev newTextureWithDescriptor:td];
}
static id<MTLTexture> eng_smaa_lookup(MTLPixelFormat fmt, NSUInteger w, NSUInteger h,
                                      const unsigned char* bytes, NSUInteger pitch)
{
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                     width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> t = [s_dev newTextureWithDescriptor:td];
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:bytes bytesPerRow:pitch];
    return t;
}
static int eng_smaa_pass(id<MTLCommandBuffer> cb, id<MTLTexture> dst, id<MTLRenderPipelineState> pso,
                         id<MTLTexture> t0, id<MTLTexture> t1, id<MTLTexture> t2,
                         id<MTLSamplerState> samp, const float* metrics, int clear)
{
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture     = dst;
    rp.colorAttachments[0].loadAction  = clear ? MTLLoadActionClear : MTLLoadActionDontCare;
    rp.colorAttachments[0].clearColor  = MTLClearColorMake(0, 0, 0, 0);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    if (!e) return 0;
    [e setRenderPipelineState:pso];
    [e setVertexBytes:metrics length:4 * sizeof(float) atIndex:0];
    [e setFragmentBytes:metrics length:4 * sizeof(float) atIndex:0];
    if (t0) [e setFragmentTexture:t0 atIndex:0];
    if (t1) [e setFragmentTexture:t1 atIndex:1];
    if (t2) [e setFragmentTexture:t2 atIndex:2];
    [e setFragmentSamplerState:samp atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    return 1;
}
static id<MTLTexture> eng_smaa(id<MTLCommandBuffer> cb, id<MTLTexture> src)
{
    const MTLPixelFormat fmt = [src pixelFormat];
    if (!s_eng_smaa_lib) {
        NSError* err = nil;
        s_eng_smaa_lib = [s_dev newLibraryWithSource:@(kSmaaMSL) options:nil error:&err];
        if (!s_eng_smaa_lib) {
            fprintf(stderr, "[rsx engine/metal] SMAA shaders failed to compile (SMAA off): %s\n",
                    [[err localizedDescription] UTF8String]);
            s_eng_smaa = 0;
            return nil;
        }
        s_eng_smaa_edge_pso   = eng_smaa_pso(@"smaa_edge_vs", @"smaa_edge_ps", MTLPixelFormatRG8Unorm);
        s_eng_smaa_weight_pso = eng_smaa_pso(@"smaa_weight_vs", @"smaa_weight_ps", MTLPixelFormatRGBA8Unorm);
        s_eng_smaa_area   = eng_smaa_lookup(MTLPixelFormatRG8Unorm, AREATEX_WIDTH, AREATEX_HEIGHT,
                                            areaTexBytes, AREATEX_PITCH);
        s_eng_smaa_search = eng_smaa_lookup(MTLPixelFormatR8Unorm, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT,
                                            searchTexBytes, SEARCHTEX_PITCH);
        if (!s_eng_smaa_edge_pso || !s_eng_smaa_weight_pso || !s_eng_smaa_area || !s_eng_smaa_search) {
            s_eng_smaa = 0;
            return nil;
        }
    }
    if (!s_eng_smaa_blend_pso || s_eng_smaa_blend_fmt != fmt) {
        s_eng_smaa_blend_pso = eng_smaa_pso(@"smaa_blend_vs", @"smaa_blend_ps", fmt);
        if (!s_eng_smaa_blend_pso) { s_eng_smaa = 0; return nil; }
        s_eng_smaa_blend_fmt = fmt;
    }
    const NSUInteger w = [src width], h = [src height];
    s_eng_smaa_edges   = eng_smaa_target(s_eng_smaa_edges, MTLPixelFormatRG8Unorm, w, h);
    s_eng_smaa_weights = eng_smaa_target(s_eng_smaa_weights, MTLPixelFormatRGBA8Unorm, w, h);
    s_eng_smaa_out     = eng_smaa_target(s_eng_smaa_out, fmt, w, h);
    if (!s_eng_smaa_edges || !s_eng_smaa_weights || !s_eng_smaa_out) return nil;
    const float metrics[4] = { 1.0f / (float)w, 1.0f / (float)h, (float)w, (float)h };
    if (!eng_smaa_pass(cb, s_eng_smaa_edges, s_eng_smaa_edge_pso, src, nil, nil,
                       s_eng_point_sampler, metrics, 1) ||
        !eng_smaa_pass(cb, s_eng_smaa_weights, s_eng_smaa_weight_pso, s_eng_smaa_edges,
                       s_eng_smaa_area, s_eng_smaa_search, s_eng_linear_sampler, metrics, 1) ||
        !eng_smaa_pass(cb, s_eng_smaa_out, s_eng_smaa_blend_pso, src, s_eng_smaa_weights, nil,
                       s_eng_linear_sampler, metrics, 0))
        return nil;
    return s_eng_smaa_out;
}

/* PS3_UPSCALE=metalfx gave up: say why, once, and present the way it does
 * without it from now on. */
static void eng_upscale_off(const char* why)
{
    s_eng_upscale = 0;
    s_eng_mfx_scaler = nil;
    s_eng_mfx_out = nil;
    fprintf(stderr, "[rsx engine/metal] MetalFX upscaling unavailable (%s); PS3_UPSCALE off\n", why);
}

#if ENG_HAVE_METALFX
/* MTLFXSpatialScalerDescriptor, from the system's MetalFX loaded on first use;
 * Nil where there is none. */
static Class eng_metalfx_descriptor_class(void)
{
    static Class cls;
    static int tried;
    if (!tried) {
        tried = 1;
        if (dlopen("/System/Library/Frameworks/MetalFX.framework/MetalFX", RTLD_LAZY | RTLD_LOCAL))
            cls = NSClassFromString(@"MTLFXSpatialScalerDescriptor");
    }
    return cls;
}
#endif

/* PS3_UPSCALE=metalfx: src through a MetalFX spatial scaler into a texture of
 * ow x oh in src's format. nil (and the frame is stretched as before) if it
 * cannot; every failure here would repeat each frame, so it turns the option
 * off. */
static id<MTLTexture> eng_metalfx(id<MTLCommandBuffer> cb, id<MTLTexture> src,
                                  NSUInteger ow, NSUInteger oh)
{
#if ENG_HAVE_METALFX
    if (@available(macOS 13.0, *)) {
        Class desc_cls = eng_metalfx_descriptor_class();
        if (!desc_cls) { eng_upscale_off("MetalFX not found"); return nil; }
        const MTLPixelFormat fmt = [src pixelFormat];
        id<MTLFXSpatialScaler> sc = s_eng_mfx_scaler;
        if (!sc || [sc inputWidth] != [src width] || [sc inputHeight] != [src height] ||
            [sc outputWidth] != ow || [sc outputHeight] != oh || [sc colorTextureFormat] != fmt) {
            s_eng_mfx_scaler = nil;
            s_eng_mfx_out = nil;
            if (![desc_cls supportsDevice:s_dev]) {
                eng_upscale_off("not supported on this GPU");
                return nil;
            }
            MTLFXSpatialScalerDescriptor* d = [desc_cls new];
            d.inputWidth          = [src width];
            d.inputHeight         = [src height];
            d.outputWidth         = ow;
            d.outputHeight        = oh;
            d.colorTextureFormat  = fmt;
            d.outputTextureFormat = fmt;
            /* The display buffer holds gamma-encoded colour. */
            d.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
            sc = [d newSpatialScalerWithDevice:s_dev];
            if (!sc) { eng_upscale_off("no spatial scaler for this format"); return nil; }
            MTLTextureDescriptor* td =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:ow
                                                                  height:oh mipmapped:NO];
            td.usage       = [sc outputTextureUsage] | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            id<MTLTexture> out = [s_dev newTextureWithDescriptor:td];
            if (!out) { eng_upscale_off("no memory for its output"); return nil; }
            static int logged;
            if (!logged++)
                fprintf(stderr, "[RSX metal] MetalFX spatial upscaling %lux%lu -> %lux%lu\n",
                        (unsigned long)[src width], (unsigned long)[src height],
                        (unsigned long)ow, (unsigned long)oh);
            s_eng_mfx_scaler = sc;
            s_eng_mfx_out    = out;
        }
        if (([src usage] & [sc colorTextureUsage]) != [sc colorTextureUsage]) {
            eng_upscale_off("the display buffer cannot be read by it");
            return nil;
        }
        sc.colorTexture       = src;
        sc.outputTexture      = s_eng_mfx_out;
        sc.inputContentWidth  = [src width];
        sc.inputContentHeight = [src height];
        [sc encodeToCommandBuffer:cb];
        return s_eng_mfx_out;
    }
#endif
    (void)cb; (void)src; (void)ow; (void)oh;
    eng_upscale_off("needs MetalFX, macOS 13 or later");
    return nil;
}

/* Put a surface on the drawable. A straight blit would need matching formats
 * and sizes; a full-screen sample needs neither, and the guest's surfaces are
 * routinely a different size from the window.
 *
 * A window is placed by rsx_present_layout (rsx_draw_engine.h), passed in as
 * lvp/lrect/part: the whole frame drawn to lvp -- past the window's edges where
 * the title's bars are cut away; Metal takes a viewport larger than its target
 * and clips it -- scissored to lrect, the rest of the window black when part
 * is set. Without one (headless: the replay references, frame dumps) the frame
 * keeps its shape over the whole target, as it always has. The pass applies
 * the video out's gamma, with PS3_SHARPEN sharpens as it samples, and
 * PS3_VIBRANCE / PS3_CONTRAST adjust the colour before the gamma.
 *
 * With RSX_AA=fxaa (or smaa) the surface goes through FXAA (or SMAA) first,
 * at its own size; with PS3_UPSCALE=metalfx a window that shows it larger
 * then gets it through MetalFX at the size it is shown. Any one that is off
 * or fails is skipped. */
static void eng_blit_to_display(id<MTLCommandBuffer> cb, id<MTLTexture> src,
                                id<MTLTexture> dst, const float* lvp, const int* lrect, int part)
{
    if (!src || !dst || !s_eng_helper_lib) return;
    eng_post_options();
    id<MTLTexture> frame = src;
    src = eng_fxaa(cb, src);
    if (s_eng_smaa > 0 && rsx_aa_mode() == 0) { id<MTLTexture> t = eng_smaa(cb, src); if (t) src = t; }
    if (!s_eng_blit_pso || s_eng_blit_pso_fmt != [dst pixelFormat]) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction   = [s_eng_helper_lib newFunctionWithName:@"eng_fullscreen_vs"];
        pd.fragmentFunction = [s_eng_helper_lib newFunctionWithName:@"eng_present_fs"];
        pd.colorAttachments[0].pixelFormat = [dst pixelFormat];
        NSError* err = nil;
        s_eng_blit_pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!s_eng_blit_pso) {
            fprintf(stderr, "[rsx engine/metal] present pipeline failed: %s\n",
                    [[err localizedDescription] UTF8String]);
            return;
        }
        s_eng_blit_pso_fmt = [dst pixelFormat];
    }
    const double dw = [dst width], dh = [dst height];
    double vx = 0.0, vy = 0.0, vw = dw, vh = dh;
    int clear = 0, draw = 1;
    MTLScissorRect sc = { 0, 0, (NSUInteger)dw, (NSUInteger)dh };
    if (lvp && lrect) {
        vx = lvp[0]; vy = lvp[1]; vw = lvp[2]; vh = lvp[3];
        /* the scissor has to lie inside the target */
        const long x0 = lrect[0] > 0 ? lrect[0] : 0, y0 = lrect[1] > 0 ? lrect[1] : 0;
        long x1 = (long)lrect[0] + lrect[2], y1 = (long)lrect[1] + lrect[3];
        if (x1 > (long)dw) x1 = (long)dw;
        if (y1 > (long)dh) y1 = (long)dh;
        clear = part;
        if (x1 <= x0 || y1 <= y0 || vw < 1.0 || vh < 1.0) { clear = 1; draw = 0; }
        else sc = (MTLScissorRect){ (NSUInteger)x0, (NSUInteger)y0, (NSUInteger)(x1 - x0), (NSUInteger)(y1 - y0) };
    } else {
        /* The picture keeps its shape: a target of another aspect gets black
         * bars rather than a stretched 16:9 image. The surface's guest size
         * gives the shape -- a scaled surface has the same one. */
        const double sw = [src width], sh = [src height];
        if (sw > 0 && sh > 0) {
            if (dw * sh > dh * sw) vw = dh * sw / sh;   /* wider: bars left and right */
            else                   vh = dw * sh / sw;   /* taller: bars top and bottom */
        }
        if (vw >= dw - 0.5 && vh >= dh - 0.5) { vw = dw; vh = dh; }
        else {
            clear = 1;
            vx = floor((dw - vw) * 0.5); vy = floor((dh - vh) * 0.5);
            vw = floor(vw + 0.5); vh = floor(vh + 0.5);
        }
    }
    /* PS3_UPSCALE=metalfx: the picture is taken to the size the window shows
     * it at, so the pass below samples it 1:1. Its encoder has to come first.
     * Not into an EDR target: the HDR present compares the highlight plane
     * with the frame's own texels. */
    if (s_eng_upscale > 0 && draw && lvp && lrect && !s_host &&
        [dst pixelFormat] != MTLPixelFormatRGBA16Float &&
        vw > (double)[src width] && vh > (double)[src height]) {
        id<MTLTexture> t = eng_metalfx(cb, src, (NSUInteger)floor(vw + 0.5), (NSUInteger)floor(vh + 0.5));
        if (t) src = t;
    }
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture     = dst;
    rp.colorAttachments[0].loadAction  = clear ? MTLLoadActionClear : MTLLoadActionDontCare;
    rp.colorAttachments[0].clearColor  = MTLClearColorMake(0, 0, 0, 1);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    if (!e) return;
    if (!draw) { [e endEncoding]; return; }
    [e setViewport:(MTLViewport){ vx, vy, vw, vh, 0.0, 1.0 }];
    [e setScissorRect:sc];
    /* Texel for texel when the sizes match (headless dumps, a 1x surface in
     * a 1280x720 drawable); filtered when the surface is scaled to a window
     * of another size -- and scaling down (an internal resolution above the
     * window's), averaged over each window pixel's footprint, so the higher
     * resolution is real supersampling. */
    const int same = (double)[src width] == vw && (double)[src height] == vh && vx == floor(vx) && vy == floor(vy);
    const int down = (double)[src width] > vw + 0.5 || (double)[src height] > vh + 0.5;
    /* An EDR target (the layer in HDR, hdr_layer_update): the HDR present,
     * which does the area average itself. */
    id<MTLRenderPipelineState> hdr = ([dst pixelFormat] == MTLPixelFormatRGBA16Float)
        ? eng_present_pso(@"eng_present_hdr_fs", [dst pixelFormat], &s_eng_hdr_pso, &s_eng_hdr_fmt) : nil;
    id<MTLRenderPipelineState> area = (!hdr && down && s_eng_linear_sampler)
        ? eng_present_pso(@"eng_blit_area_fs", [dst pixelFormat], &s_eng_blit_area_pso, &s_eng_blit_area_fmt) : nil;
    [e setRenderPipelineState:(hdr ? hdr : area ? area : s_eng_blit_pso)];
    [e setFragmentTexture:src atIndex:0];
    [e setFragmentSamplerState:(same || !s_eng_linear_sampler ? s_eng_point_sampler : s_eng_linear_sampler)
                       atIndex:0];
    /* The video out's gamma (cellVideoOutSetGamma, the title's brightness
     * setting): out = in^gamma, as RPCS3's calibration pass applies it. The
     * sharpening taps are one source texel apart. */
    extern float cellAvconfExt_display_gamma(void);
    if (hdr) {
        /* The highlight plane when it was drawn beside this frame since the
         * last present; otherwise the frame binds in its place, unread. */
        id<MTLTexture> pl = (s_hdr_highlights && s_eng_plane && s_eng_plane_drawn &&
                             s_eng_plane_owner == eng_tex_owner(frame) &&
                             [s_eng_plane width] == [frame width] && [s_eng_plane height] == [frame height])
                                ? s_eng_plane : nil;
        const float white = s_hdr_white_set > 0.0f ? s_hdr_white_set : 1.0f;
        float peak = s_edr_now > 1.0f ? s_edr_now : 1.0f;
        if (s_hdr_peak_set > 0.0f && s_hdr_peak_set < peak) peak = s_hdr_peak_set;
        const struct { float hdr[4], hdr2[4], px[2], hue, pad; } p = {
            { white, peak, s_hdr_srgb ? 1.0f : 0.0f, pl ? (s_hdr_debug ? 2.0f : 1.0f) : 0.0f },
            { s_eng_vibrance, cellAvconfExt_display_gamma(), s_eng_sharpen, s_eng_contrast },
            { 1.0f / (float)[src width], 1.0f / (float)[src height] }, s_hdr_hue, 0.0f };
        /* The shader's plane is an unsigned one: without the plane, a 1x1
         * stand-in it does not read. */
        static id<MTLTexture> s_no_plane;
        if (!pl && !s_no_plane) {
            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG32Uint
                                                                                           width:1 height:1 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            s_no_plane = [s_dev newTextureWithDescriptor:td];
        }
        [e setFragmentTexture:(pl ? pl : s_no_plane) atIndex:1];
        [e setFragmentBytes:&p length:sizeof p atIndex:0];
    } else {
        const struct { float gamma, sharp, px[2], vib, con, pad[2]; } p = {
            cellAvconfExt_display_gamma(), s_eng_sharpen,
            { 1.0f / (float)[src width], 1.0f / (float)[src height] },
            s_eng_vibrance, s_eng_contrast, { 0.0f, 0.0f } };
        [e setFragmentBytes:&p length:sizeof p atIndex:0];
    }
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
}

/* PS3RECOMP_METAL_WINDOW_GRAB=<prefix>: the window as presented, on request.
 * When <prefix>.req exists, the next windowed present is drawn a second time
 * into a texture of the drawable's size and written to <prefix>.ppm (via a
 * rename, so a reader never sees half a file), and the request removed.
 * PS3RECOMP_METAL_FRAME_GRAB has the title's frame; this has what the window
 * shows -- its size, the bars, where the frame sits in it. */
static const char* eng_window_grab_prefix(void)
{
    static const char* pre = (const char*)1;
    if (pre == (const char*)1) { pre = getenv("PS3RECOMP_METAL_WINDOW_GRAB"); if (pre && !*pre) pre = NULL; }
    return pre;
}

static id<MTLTexture> eng_window_grab_target(id<MTLTexture> like)
{
    const char* pre = eng_window_grab_prefix();
    if (!pre || !like || s_headless) return nil;
    char req[1024];
    snprintf(req, sizeof req, "%s.req", pre);
    if (access(req, F_OK) != 0) return nil;
    if ([like pixelFormat] != MTLPixelFormatBGRA8Unorm && [like pixelFormat] != MTLPixelFormatRGBA8Unorm &&
        [like pixelFormat] != MTLPixelFormatRGBA16Float) return nil;
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:[like pixelFormat]
                                    width:[like width] height:[like height] mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    return [s_dev newTextureWithDescriptor:td];
}

/* From the command buffer's completion: the grab is drawn by then. An EDR
 * window (RSX_HDR) is linear light, 1.0 the SDR white: the .ppm is that
 * clipped at white and encoded with a 2.2 power, the values themselves go to
 * <prefix>.pfm (float RGB, bottom row first), and a line on stderr says how
 * much of the window is above white. */
static void eng_window_grab_write(id<MTLTexture> t)
{
    const char* pre = eng_window_grab_prefix();
    const size_t w = [t width], h = [t height];
    const int half = [t pixelFormat] == MTLPixelFormatRGBA16Float;
    unsigned char* px = (unsigned char*)malloc(w * h * (half ? 8 : 4));
    unsigned char* rgb = (unsigned char*)malloc(w * h * 3);
    if (pre && px && rgb && half) {
        [t getBytes:px bytesPerRow:w * 8 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
        const _Float16* hp = (const _Float16*)px;
        float* f = (float*)malloc(w * h * 3 * sizeof(float));
        double peak = 0.0;
        size_t above = 0;
        for (size_t p = 0; p < w * h; ++p) {
            float m = 0.0f;
            for (int c = 0; c < 3; c++) {
                const float v = (float)hp[p*4 + c];
                if (f) f[((h - 1 - p / w) * w + p % w) * 3 + c] = v;
                if (v > m) m = v;
                rgb[p*3 + c] = (unsigned char)(powf(v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f, 1.0f / 2.2f) * 255.0f + 0.5f);
            }
            if (m > peak) peak = m;
            if (m > 1.004f) above++;
        }
        fprintf(stderr, "[RSX metal] window grab: EDR, brightest %.3f, %.2f%% above white (headroom %.2f)\n",
                peak, 100.0 * (double)above / (double)(w * h), (double)s_edr_now);
        char pfm[1024];
        snprintf(pfm, sizeof pfm, "%s.pfm", pre);
        FILE* pf = f ? fopen(pfm, "wb") : NULL;
        if (pf) {
            fprintf(pf, "PF\n%zu %zu\n-1.0\n", w, h);
            fwrite(f, sizeof(float), w * h * 3, pf);
            fclose(pf);
        }
        free(f);
    } else if (pre && px && rgb) {
        [t getBytes:px bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
        const int bgra = [t pixelFormat] == MTLPixelFormatBGRA8Unorm;
        for (size_t p = 0; p < w * h; ++p) {
            rgb[p*3 + 0] = px[p*4 + (bgra ? 2 : 0)];
            rgb[p*3 + 1] = px[p*4 + 1];
            rgb[p*3 + 2] = px[p*4 + (bgra ? 0 : 2)];
        }
    }
    if (pre && px && rgb) {
        char req[1024], tmp[1024], out[1024];
        snprintf(req, sizeof req, "%s.req", pre);
        snprintf(tmp, sizeof tmp, "%s.ppm.tmp", pre);
        snprintf(out, sizeof out, "%s.ppm", pre);
        FILE* f = fopen(tmp, "wb");
        if (f) {
            fprintf(f, "P6\n%zu %zu\n255\n", w, h);
            fwrite(rgb, 1, w * h * 3, f);
            fclose(f);
            rename(tmp, out);
            unlink(req);
        }
    }
    free(px);
    free(rgb);
}

/* Encode everything recorded so far and commit it.
 *
 * The staging arena is recycled the moment this returns, which is safe
 * without a wait: the arena's MTLBuffer goes with the command buffer, back to
 * the pool only once the GPU has finished with it, and recording continues in
 * another. So only headless waits, where the readback has to observe a finished
 * frame -- there the stall is the point. A windowed present is paced by the
 * in-flight semaphore instead, the same bound the vtable path uses, because
 * waiting on every frame is the one pattern where a driver cannot hide its
 * encoding work. */
/* RSX_GPU_TIME=1: the GPU time of the engine's command buffers, and how many
 * there were, summed over every 60 presents. */
static void eng_gpu_time_hook(id<MTLCommandBuffer> cb, int pres)
{
    static int on = -1; if (on < 0) on = getenv("RSX_GPU_TIME") ? 1 : 0;
    if (!on) return;
    static double acc; static unsigned ncb, npres;
    static os_unfair_lock lk = OS_UNFAIR_LOCK_INIT;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
        os_unfair_lock_lock(&lk);
        acc += [c GPUEndTime] - [c GPUStartTime]; ncb++;
        if (pres && ++npres % 60 == 0) {
            fprintf(stderr, "[gpu-time] %u presents: %.2f ms GPU per present, %.1f command buffers per present\n",
                    npres, acc * 1000.0 / 60.0, ncb / 60.0);
            acc = 0; ncb = 0;
        }
        os_unfair_lock_unlock(&lk);
    }];
}

/* Hand the GPU what has been recorded so far without waiting for it, so it
 * renders the start of a frame while the walker records the rest; a query
 * fence or a present then waits only for the tail. Occlusion reports stay
 * pending for the next ordinary submit, which reads them once this one has
 * completed as well. */
static void eng_commit_async(void)
{
    @autoreleasepool {
        if (!s_eng_rec_count) return;
        id<MTLBuffer> stage = nil;
        if (s_eng_stage_used) {
            stage = s_eng_stage_buf;
            s_eng_stage_buf = nil;
            s_eng_stage = NULL;
            s_eng_stage_cap = 0;
        }
        /* Clears recorded after the last draw belong to the pass the next
         * draw opens: they stay behind, to be folded into its load actions. */
        u32 keep_from = s_eng_rec_count;
        while (keep_from > 0 && s_eng_rec[keep_from - 1].kind != ENG_REC_DRAW &&
               (s_eng_rec[keep_from - 1].kind == ENG_REC_CLEAR_COLOR ||
                s_eng_rec[keep_from - 1].kind == ENG_REC_CLEAR_DS))
            keep_from--;
        const u32 n_keep = s_eng_rec_count - keep_from;
        s_eng_rec_count = keep_from;
        s_eng_submit_seq++;
        id<MTLCommandBuffer> cb = [s_queue commandBuffer];
        eng_gpu_time_hook(cb, 0);
        eng_encode_records(cb, stage);
        if (n_keep) memmove(&s_eng_rec[0], &s_eng_rec[keep_from], n_keep * sizeof s_eng_rec[0]);
        if (stage)
            [cb addCompletedHandler:^(id<MTLCommandBuffer> _unused) {
                (void)_unused;
                eng_stage_release(stage);
            }];
        [cb commit];
        s_eng_last_async_cb = cb;
        if (s_eng_dropped) {
            fprintf(stderr, "[rsx engine/metal] dropped %u record(s)\n", s_eng_dropped);
            s_eng_dropped = 0;
        }
        s_eng_rec_count  = n_keep;
        s_eng_stage_used = 0;
        eng_collect_retired_objects();  /* both wait while records remain */
        eng_collect_retired_buffers();
    }
}

/* The present thread's stage (eng_pt_stage) sets s_eng_present_staging around
 * its call: the present pass then goes into that texture instead of a
 * drawable -- no in-flight slot, no nextDrawable -- and s_eng_present_staged
 * says it was encoded and committed. nil outside that call. */
static id<MTLTexture> s_eng_present_staging;
static int s_eng_present_staged;

static void eng_encode_and_commit(id<MTLTexture> present_dst)
{
    @autoreleasepool {
        id<CAMetalDrawable> drawable = nil;
        id<MTLTexture> dst = nil;
        int host_slot = -1;
        const u32 host_gen = s_host_gen;
        id<MTLTexture> staging = present_dst ? s_eng_present_staging : nil;
        const int windowed_present = (present_dst && !s_headless && !staging);
        /* Committed without a wait, its reports and its arena handled from
         * the completion: a windowed present, and one staged in a window. */
        /* ... and a query fence's commit (eng_submit_fenced). */
        void (*fence_done)(void*) = present_dst ? NULL : s_fence_done;
        void* fence_arg = s_fence_arg;
        const int deferred = windowed_present || (staging && !s_headless) || fence_done;
        { const uint64_t w0 = PS3_FT_ON() ? ps3_ft_now() : 0;
          if (windowed_present) dispatch_semaphore_wait(s_inflight, DISPATCH_TIME_FOREVER);
          if (w0 && windowed_present) { const uint64_t w1 = ps3_ft_now();
              if (w1 - w0 >= ps3_ft_min_ns()) ps3_ft_span(PS3_FT_GPU_WAIT, 0, 2, 0, w0, w1); } }
        if (present_dst) {
            if (staging) {
                dst = staging;
            } else if (s_headless) {
                dst = s_offscreen;
            } else if (s_host) {
                host_slot = host_acquire();
                if (host_slot < 0) {       /* every surface busy; skip */
                    dispatch_semaphore_signal(s_inflight);
                    return;
                }
                dst = s_host_tex[host_slot];
            } else {
#if !TARGET_OS_IPHONE
                /* The drawable follows the window in pixels (note_view_size),
                 * so a Retina or resized window gets every one of its pixels
                 * drawn rather than a 1280x720 image stretched by the
                 * compositor. */
                const u32 pw = s_view_px_w, ph = s_view_px_h;
                if (pw && ph) {
                    const CGSize cur = s_layer.drawableSize;
                    if ((u32)cur.width != pw || (u32)cur.height != ph)
                        s_layer.drawableSize = CGSizeMake((CGFloat)pw, (CGFloat)ph);
                }
#endif
                hdr_layer_apply();
                drawable = [s_layer nextDrawable];
                if (!drawable) {           /* compositor is busy; skip */
                    dispatch_semaphore_signal(s_inflight);
                    return;
                }
                dst = [drawable texture];
            }
            /* Whether the composite's draws write the HDR highlight plane. */
            s_hdr_present_on = dst && [dst pixelFormat] == MTLPixelFormatRGBA16Float;
        }

        /* No command buffer: nothing is encoded, and the records and the
         * arena wait for the next commit; the surface and the slot go back. */
        id<MTLCommandBuffer> cb = [s_queue commandBuffer];
        if (!cb) {
            host_frame_done(host_slot, host_gen, 0);
            if (windowed_present) dispatch_semaphore_signal(s_inflight);
            return;
        }
        /* The arena goes with the command buffer and comes back to the pool
         * when it completes; the next draw takes another. */
        id<MTLBuffer> stage = nil;
        if (s_eng_stage_used) {
            stage = s_eng_stage_buf;
            s_eng_stage_buf = nil;
            s_eng_stage = NULL;
            s_eng_stage_cap = 0;
        }
        s_eng_submit_seq++;
        eng_gpu_time_hook(cb, present_dst != nil);
        const uint64_t ft_e0 = PS3_FT_ON() ? ps3_ft_now() : 0;
        const u32 ft_nrec = s_eng_rec_count;
        eng_encode_records(cb, stage);
        /* Early commits went ahead of this one; reports below are read only
         * once they are done too. */
        id<MTLCommandBuffer> prior = s_eng_last_async_cb;
        s_eng_last_async_cb = nil;
        /* Occlusion reports: a windowed present delivers them from the
         * completion handler; a synchronous submit (no present, or headless)
         * delivers them on this thread after the wait, so the caller -- the
         * query fence in rsx_draw_engine_method -- sees them written. */
        EngVisReport* sync_reps = NULL; u32 sync_n = 0;
        EngVisReport* fence_reps = NULL; u32 fence_n = 0;
        if (s_vis_npending && s_vis_buf) {
            const u32 n = s_vis_npending;
            EngVisReport* reps = (EngVisReport*)malloc(n * sizeof *reps);
            if (reps) {
                memcpy(reps, s_vis_pending, n * sizeof *reps);
                if (fence_done) {
                    fence_reps = reps; fence_n = n;
                } else if (deferred) {
                    id<MTLBuffer> vb = s_vis_buf;
                    [cb addCompletedHandler:^(id<MTLCommandBuffer> _unused) {
                        (void)_unused;
                        if (prior) [prior waitUntilCompleted];
                        const u64* c = (const u64*)[vb contents];
                        for (u32 k = 0; k < n; k++)
                            rsx_draw_engine_query_result(reps[k].index, eng_vis_total(reps[k].slot, c));
                        free(reps);
                    }];
                } else {
                    sync_reps = reps; sync_n = n;
                }
            }
            s_vis_npending = 0;
        }
        if (present_dst && dst) {
            float lvp[4]; int lrect[4], part = 0;
            if (!s_headless)
                part = rsx_present_layout((u32)[present_dst width], (u32)[present_dst height],
                                          (u32)[dst width], (u32)[dst height], lvp, lrect);
            eng_blit_to_display(cb, present_dst, dst, s_headless ? NULL : lvp, lrect, part);
            id<MTLTexture> grab = eng_window_grab_target(dst);
            if (grab) eng_blit_to_display(cb, present_dst, grab, lvp, lrect, part);
            /* The port's layer over the window's picture (rsx_overlay_set:
             * a trophy pop-up, the game's dialogs, the shader bar), drawn
             * into the window's texture after the frame; into the window
             * grab's too, so a grab shows what the window shows. */
            if (!s_headless) {
                void* ouser = NULL;
                rsx_overlay_fn ofn = rsx_overlay_get(&ouser);
                if (ofn) {
                    rsx_overlay_frame of;
                    memset(&of, 0, sizeof of);
                    of.api = RSX_OVERLAY_METAL;
                    of.width = (u32)[dst width];
                    of.height = (u32)[dst height];
                    of.frames_in_flight = MTL_MAX_INFLIGHT;
                    of.device = (__bridge void*)s_dev;
                    of.queue = (__bridge void*)s_queue;
                    of.list = (__bridge void*)cb;
                    of.format = (u32)[dst pixelFormat];
                    of.target = (u64)(uintptr_t)(__bridge void*)dst;
                    of.image = grab ? (u64)(uintptr_t)(__bridge void*)grab : 0;
                    ofn(&of, ouser);
                }
            }
            if (grab)
                [cb addCompletedHandler:^(id<MTLCommandBuffer> _unused) { (void)_unused; eng_window_grab_write(grab); }];
            s_eng_plane_drawn = 0;
            if (staging) s_eng_present_staged = 1;
        }
        if (drawable) eng_present_paced(cb, drawable);
        if (ft_e0) ps3_ft_span(PS3_FT_GPU_ENCODE, 0, present_dst ? 1u : 0u, ft_nrec, ft_e0, ps3_ft_now());
        if (fence_done) {
            /* The query fence: reports, then the label, once this and every
             * commit before it are done. The engine's fence_drain waits for it. */
            s_fence_done = NULL; s_fence_arg = NULL;
            id<MTLBuffer> vb = s_vis_buf;
            [cb addCompletedHandler:^(id<MTLCommandBuffer> _unused) {
                (void)_unused;
                if (prior) [prior waitUntilCompleted];
                if (stage) eng_stage_release(stage);
                if (fence_reps) {
                    const u64* c = (const u64*)[vb contents];
                    for (u32 k = 0; k < fence_n; k++)
                        rsx_draw_engine_query_result(fence_reps[k].index, eng_vis_total(fence_reps[k].slot, c));
                    free(fence_reps);
                }
                fence_done(fence_arg);
            }];
            [cb commit];
        } else if (deferred) {
            /* A staged present took no in-flight slot: the show does. */
            dispatch_semaphore_t sem = windowed_present ? s_inflight : nil;
            [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
                /* A GPU fault or timeout: said (the first 20), as nothing else would */
                if ([done status] == MTLCommandBufferStatusError) {
                    static int n;
                    if (n++ < 20)
                        fprintf(stderr, "[rsx engine/metal] a frame's GPU work failed: %s\n",
                                [[[done error] description] UTF8String]);
                }
                if (stage) eng_stage_release(stage);
                if (host_slot >= 0)
                    host_frame_done(host_slot, host_gen,
                                    [done status] == MTLCommandBufferStatusCompleted);
                if (sem) dispatch_semaphore_signal(sem);
            }];
            [cb commit];
        } else {
            const uint64_t ft_w0 = PS3_FT_ON() ? ps3_ft_now() : 0;
            [cb commit];
            [cb waitUntilCompleted];
            if (ft_w0) {
                const uint64_t w1 = ps3_ft_now();
                ps3_ft_span(PS3_FT_GPU_WAIT, 0, present_dst ? 1u : 0u,
                            present_dst ? 0u : s_ft_flush_reason, ft_w0, w1);
                const double gpu_s = [cb GPUEndTime] - [cb GPUStartTime];
                if (gpu_s > 0)
                    ps3_ft_span(PS3_FT_GPU_EXEC, s_ft_passes, s_ft_resolves | (s_ft_copies << 16),
                                present_dst ? 1u : 0u, w1 - (uint64_t)(gpu_s * 1e9), w1);
            }
            if (prior) [prior waitUntilCompleted];
            if (stage) eng_stage_release(stage);
            if (sync_reps) {
                const u64* c = (const u64*)[s_vis_buf contents];
                for (u32 k = 0; k < sync_n; k++)
                    rsx_draw_engine_query_result(sync_reps[k].index, eng_vis_total(sync_reps[k].slot, c));
                free(sync_reps);
            }
        }

        if (s_eng_dropped) {
            fprintf(stderr, "[rsx engine/metal] dropped %u record(s)\n", s_eng_dropped);
            s_eng_dropped = 0;
        }
        s_eng_rec_count  = 0;
        s_eng_stage_used = 0;
        eng_collect_retired_objects();
        eng_collect_retired_buffers();
    }
}

/* Opt-in readback of the game surface, useful on a locked Mac or in CI.
 * Headless submits have completed; windowed captures fence the same queue. */
static void eng_readback(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                         void* out, u32 out_pitch);
static void eng_dump_frame(id<MTLTexture> src, u32 surface)
{
    /* RSX_REPLAY_DUMP_PATH: tools/rsx_replay names the file for this present
     * itself, and unsets it for the presents it does not want. */
    const char* path = getenv("RSX_REPLAY_DUMP_PATH");
    char seqpath[1024];
    /* PS3RECOMP_METAL_FRAME_GRAB=<prefix>: a screenshot on request -- when
     * <prefix>.req exists, the next present is written to <prefix>.ppm (via a
     * rename, so a reader never sees half a file) and the request removed.
     * tools/autoplay.sh asks for one to see whether the battle HUD is up. */
    static const char* grab = (const char*)1;
    if (grab == (const char*)1) { grab = getenv("PS3RECOMP_METAL_FRAME_GRAB"); if (grab && !*grab) grab = NULL; }
    char grab_req[1024], grab_tmp[1024], grab_out[1024];
    int grabbing = 0;
    if ((!path || !*path) && grab) {
        snprintf(grab_req, sizeof grab_req, "%s.req", grab);
        if (access(grab_req, F_OK) == 0) {
            snprintf(grab_tmp, sizeof grab_tmp, "%s.ppm.tmp", grab);
            snprintf(grab_out, sizeof grab_out, "%s.ppm", grab);
            path = grab_tmp; grabbing = 1;
        }
    }
    if (!path || !*path) {
        path = getenv("PS3RECOMP_METAL_FRAME_DUMP");
        if (!path || !*path) return;
        static unsigned frame;
        /* PS3RECOMP_METAL_FRAME_EVERY=<n> frames (default 120);
         * PS3RECOMP_METAL_FRAME_SEQ=1 keeps every capture as <path>.<frame>.ppm
         * instead of overwriting one file, so a run can be read back as a strip. */
        static unsigned every = 0; static int seq = -1;
        if (!every) { const char* e = getenv("PS3RECOMP_METAL_FRAME_EVERY"); every = e ? (unsigned)atoi(e) : 120u; if (!every) every = 120u; }
        if (seq < 0) seq = getenv("PS3RECOMP_METAL_FRAME_SEQ") ? 1 : 0;
        if ((++frame % every) != 0) return;
        if (seq) { snprintf(seqpath, sizeof seqpath, "%s.%06u.ppm", path, frame); path = seqpath; }
    }
    if ([src pixelFormat] != MTLPixelFormatRGBA8Unorm &&
        [src pixelFormat] != MTLPixelFormatBGRA8Unorm) return;
    /* At the guest's size, as the D3D12 engine: a scaled surface is
     * resampled by the readback, so the tools reading these (the HUD check,
     * the replay comparison) see the same picture at any RSX_SCALE. */
    /* RSX_DUMP_FULL=1 keeps the rendered size instead: a screenshot at the
     * internal resolution. */
    static int full = -1; if (full < 0) full = getenv("RSX_DUMP_FULL") ? 1 : 0;
    const int scaled = s_eng_obj_gw[surface - 1] != 0 && !full;
    size_t w = scaled ? s_eng_obj_gw[surface - 1] : [src width];
    size_t h = scaled ? s_eng_obj_gh[surface - 1] : [src height];
    if (!w || !h || w > 16384 || h > 16384) return;
    unsigned char* rgba = malloc(w * h * 4);
    if (!rgba) return;
    if (scaled) {
        eng_readback(NULL, surface, 0, 0, (u32)w, (u32)h, rgba, (u32)(w * 4));
    } else {
        if (!s_headless) {
            id<MTLCommandBuffer> fence = [s_queue commandBuffer];
            [fence commit];
            [fence waitUntilCompleted];
        }
        [src getBytes:rgba bytesPerRow:w * 4
          fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    }
    FILE* f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%zu %zu\n255\n", w, h);
        const int bgra = [src pixelFormat] == MTLPixelFormatBGRA8Unorm;
        /* One write: a byte triple per fwrite call took tens of ms a frame. */
        unsigned char* rgb = (unsigned char*)malloc(w * h * 3);
        if (rgb) {
            for (size_t p = 0; p < w * h; ++p) {
                rgb[p*3 + 0] = rgba[p*4 + (bgra ? 2 : 0)];
                rgb[p*3 + 1] = rgba[p*4 + 1];
                rgb[p*3 + 2] = rgba[p*4 + (bgra ? 0 : 2)];
            }
            fwrite(rgb, 1, w * h * 3, f);
            free(rgb);
        }
        fclose(f);
        if (grabbing) {
            rename(grab_tmp, grab_out);
            unlink(grab_req);
        } else {
            fprintf(stderr, "[rsx engine/metal] captured frame to %s\n", path);
        }
    }
    free(rgba);
}

/* RSX_SCALE changed while running. Every colour and depth target is made
 * again at the new size under the same handle (cleared: a target the title
 * never draws all of -- its bloom chain's one-pixel border -- must not show
 * whatever the new memory held), each view cut from one is cut again, the
 * programs that read WPOS get pso_scaled for the new divisor, and the
 * host-sized fallback depth goes. Called with no records waiting, so no
 * recorded copy or pass pairs an old texture with a new one; command
 * buffers in flight keep the old textures alive. A frame or two of black:
 * the title draws nearly every target each frame. */
static void eng_rescale(void)
{
    if (s_eng_split) eng_split_drop();   /* the frame-size images: made again at the new size on use */
    @autoreleasepool {
        u32 nt = 0, nv = 0, np = 0;
        id<MTLCommandBuffer> cb = [s_queue commandBuffer];
        for (u32 i = 0; i < s_eng_obj_count; i++) {
            const u32 gw = s_eng_tgt_gw[i], gh = s_eng_tgt_gh[i];
            id<MTLTexture> t = s_eng_obj[i];
            if (!gw || !gh || !t || s_eng_obj_retired[i]) continue;
            const int scl = eng_scales(gw, gh);
            const u32 nw = scl ? sc_dim(gw) : gw, nh = scl ? sc_dim(gh) : gh;
            if ([t width] == nw && [t height] == nh) continue;
            MTLTextureDescriptor* td =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:[t pixelFormat]
                                                                   width:nw height:nh mipmapped:NO];
            td.usage = [t usage];
            td.storageMode = [t storageMode];
            id<MTLTexture> n = [s_dev newTextureWithDescriptor:td];
            if (!n) continue;
            s_eng_obj[i] = n;
            s_eng_twin[i] = nil;   /* made again, at the new size, by its next MSAA pass */
            s_eng_obj_gw[i] = (nw != gw || nh != gh) ? gw : 0;
            s_eng_obj_gh[i] = (nw != gw || nh != gh) ? gh : 0;
            MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
            if ([t pixelFormat] == MTL_DEPTH_FORMAT) {
                rp.depthAttachment.texture = n;
                rp.depthAttachment.loadAction = MTLLoadActionClear;
                rp.depthAttachment.storeAction = MTLStoreActionStore;
                rp.depthAttachment.clearDepth = 1.0;
                rp.stencilAttachment.texture = n;
                rp.stencilAttachment.loadAction = MTLLoadActionClear;
                rp.stencilAttachment.storeAction = MTLStoreActionStore;
                rp.stencilAttachment.clearStencil = 0;
            } else {
                rp.colorAttachments[0].texture = n;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            }
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e endEncoding];
            for (u32 v = 0; v < s_eng_view_count; v++) {
                const EngView* ev = &s_eng_view[v];
                if (ev->surface != i + 1 || !ev->view || ev->view > s_eng_obj_count) continue;
                s_eng_obj[ev->view - 1] = eng_make_view(n, ev->remap, ev->format);
                s_eng_obj_gw[ev->view - 1] = s_eng_obj_gw[i];
                s_eng_obj_gh[ev->view - 1] = s_eng_obj_gh[i];
                nv++;
            }
            nt++;
        }
        [cb commit];
        s_eng_zfallback = nil;
        pthread_mutex_lock(&s_eng_pipe_mu);
        for (u32 i = 0; i < s_eng_pipe_count; i++) {
            EngPipeline* p = &s_eng_pipe[i];
            if (!p->pso || !p->ps_wpos || !p->pd || !p->fs) continue;
            id<MTLRenderPipelineState> scaled = nil;
            p->fs_scaled = nil;
            for (int b = 0; b < 3; b++) p->pso_ms[1][b] = nil;
            p->pso_plane[1] = nil;
            if (s_eng_scale != 1.0f) {
                id<MTLFunction> f = eng_wpos_function(p->ps_wpos, s_eng_scale);
                p->fs_scaled = f;
                if (f) {
                    NSError* err = nil;
                    p->pd.fragmentFunction = f;
                    scaled = [s_dev newRenderPipelineStateWithDescriptor:p->pd error:&err];
                    p->pd.fragmentFunction = p->fs;
                }
            }
            p->pso_scaled = scaled;
            np++;
        }
        pthread_mutex_unlock(&s_eng_pipe_mu);
        fprintf(stderr, "[RSX metal] internal resolution x%.2f (%ux%u): %u targets, %u views and %u of %u pipelines "
                "(those reading WPOS) remade\n",
                (double)s_eng_scale, sc_dim(s_width), sc_dim(s_height), nt, nv, np, s_eng_pipe_count);
    }
}

/* ---- opt-in present thread (PS3RECOMP_RSX_PRESENT_THREAD=1) ----------------
 *
 * rsx_present_thread.h owns the ring, the thread and the counters; these are
 * the Metal halves. Draw-engine path only, windowed or headless; the vtable
 * path and host-surface mode keep their ordinary present.
 *
 * Stage (the presenting thread, normally the FIFO walker): encode everything
 * recorded so far, then the ordinary present pass (eng_blit_to_display: FXAA
 * or SMAA, sharpening, gamma, the window layout) into a staging texture of
 * the drawable's size and format, and commit -- eng_encode_and_commit with
 * s_eng_present_staging set. It is the command buffer the drawable used to
 * get, minus the drawable: no in-flight semaphore, no nextDrawable. One
 * queue runs it after every earlier commit, and Metal's hazard tracking
 * orders any later write to the flipped surface after its read here.
 * Headless, that commit is waited for as every headless one is.
 *
 * Show (the present thread): the in-flight semaphore, the drawable size,
 * nextDrawable, a copy of the staging texture into the drawable,
 * presentDrawable, commit. It touches only what was captured at start (queue,
 * layer, semaphore, its own pipeline and samplers) and the slot it owns, and
 * takes none of the presenting thread's locks. In this mode only the present
 * thread calls nextDrawable or sets the drawable size.
 *
 * The layer stays the format it had at start, so there is no HDR (RSX_HDR)
 * with the present thread: hdr_layer_update keeps the layer out of EDR.
 *
 * Off (the default), none of this is created and eng_present is unchanged. */
static rsx_present_thread *s_pt;
static id<MTLCommandQueue> s_pt_queue;
static CAMetalLayer *s_pt_layer;
static dispatch_semaphore_t s_pt_inflight;
static id<MTLTexture> s_pt_offscreen;
static int s_pt_headless;
static MTLPixelFormat s_pt_format;
static id<MTLRenderPipelineState> s_pt_copy_pso;
static id<MTLSamplerState> s_pt_point, s_pt_linear;
/* Per slot: written while the slot is STAGING (presenting thread), read while
 * it is SHOWING (present thread); the ring's mutex orders the two. */
static id<MTLTexture> s_pt_tex[RSX_PRESENT_THREAD_MAX_DEPTH];

static int eng_pt_stage(void *user, uint32_t slot, uint32_t surface)
{
    (void)user;
    id<MTLTexture> src = eng_obj(surface);
    if (!src || slot >= RSX_PRESENT_THREAD_MAX_DEPTH) return 0;
    /* What the present pass has always rendered at: the offscreen target
     * headless, else the window's content in device pixels (note_view_size;
     * the title's size until that is known). A slot whose texture no longer
     * matches (a resize) gets a new one here, while it is this thread's alone;
     * a show still reading the old one keeps it alive through its command
     * buffer. */
    NSUInteger w = 0, h = 0;
    if (s_pt_headless) {
        w = [s_pt_offscreen width];
        h = [s_pt_offscreen height];
    }
#if !TARGET_OS_IPHONE
    else {
        w = (NSUInteger)s_view_px_w;
        h = (NSUInteger)s_view_px_h;
    }
#endif
    if (!w || !h) { w = s_width; h = s_height; }
    id<MTLTexture> t = s_pt_tex[slot];
    if (!t || [t width] != w || [t height] != h || [t pixelFormat] != s_pt_format) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:s_pt_format
            width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        t = [s_dev newTextureWithDescriptor:td];
        s_pt_tex[slot] = t;
        if (!t) return 0;
    }
    /* The ordinary commit with the slot's texture for a destination: the
     * same records, present pass, occlusion reports and arena hand-off as a
     * present into a drawable. */
    s_eng_present_staging = t;
    s_eng_present_staged = 0;
    eng_encode_and_commit(src);
    s_eng_present_staging = nil;
    return s_eng_present_staged;
}

/* Present thread: the staging texture onto the destination, 1:1 when the
 * sizes agree (they do unless a resize is in between). */
static int eng_pt_copy(id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst)
{
    if (!cb || !src || !dst || !s_pt_copy_pso || [dst pixelFormat] != s_pt_format) return 0;
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture     = dst;
    rp.colorAttachments[0].loadAction  = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    if (!e) return 0;
    const int same = [src width] == [dst width] && [src height] == [dst height];
    [e setRenderPipelineState:s_pt_copy_pso];
    [e setFragmentTexture:src atIndex:0];
    [e setFragmentSamplerState:same ? s_pt_point : s_pt_linear atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    return 1;
}

static int eng_pt_show(void *user, uint32_t slot, rsx_present_show_timing *timing)
{
    (void)user;
    if (slot >= RSX_PRESENT_THREAD_MAX_DEPTH) return 0;
    @autoreleasepool {
        id<MTLTexture> src = s_pt_tex[slot];
        const uint64_t t0 = rsx_present_thread_now();
        id<CAMetalDrawable> drawable = nil;
        id<MTLTexture> dst = nil;
        if (s_pt_headless) {
            dst = s_pt_offscreen;
        } else {
            dispatch_semaphore_wait(s_pt_inflight, DISPATCH_TIME_FOREVER);
            const CGSize cur = s_pt_layer.drawableSize;
            if (src && ((NSUInteger)cur.width != [src width] || (NSUInteger)cur.height != [src height]))
                s_pt_layer.drawableSize = CGSizeMake((CGFloat)[src width], (CGFloat)[src height]);
            drawable = [s_pt_layer nextDrawable];
            if (!drawable) {             /* compositor is busy; skip */
                dispatch_semaphore_signal(s_pt_inflight);
                timing->acquire_ns = rsx_present_thread_now() - t0;
                return 0;
            }
            dst = [drawable texture];
        }
        const uint64_t t1 = rsx_present_thread_now();
        timing->acquire_ns = t1 - t0;
        id<MTLCommandBuffer> cb = [s_pt_queue commandBuffer];
        if (!cb) {
            if (drawable) dispatch_semaphore_signal(s_pt_inflight);
            return 0;
        }
        const int copied = eng_pt_copy(cb, src, dst);
        if (drawable) {
            eng_present_paced(cb, drawable);
            dispatch_semaphore_t sem = s_pt_inflight;
            [cb addCompletedHandler:^(id<MTLCommandBuffer> done) { (void)done; dispatch_semaphore_signal(sem); }];
        }
        [cb commit];
        if (s_pt_headless) [cb waitUntilCompleted];
        timing->blit_ns = rsx_present_thread_now() - t1;
        return copied;
    }
}

static void eng_pt_discard(void *user, uint32_t slot)
{
    (void)user; (void)slot;   /* the staging texture stays for the slot's next frame */
}

static void eng_pt_start(void)
{
    if (s_pt) return;
    if (s_host) {
        rsx_present_thread_unsupported("metal", "host-surface mode");
        return;
    }
    if (!s_dev || !s_queue || !s_eng_helper_lib || (s_headless ? !s_offscreen : (!s_layer || !s_inflight))) {
        rsx_present_thread_unsupported("metal", "no window, queue or in-flight bound");
        return;
    }
    s_pt_headless = s_headless;
    s_pt_format = s_headless ? [s_offscreen pixelFormat] : s_layer.pixelFormat;
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction   = [s_eng_helper_lib newFunctionWithName:@"eng_fullscreen_vs"];
    pd.fragmentFunction = [s_eng_helper_lib newFunctionWithName:@"eng_blit_fs"];
    pd.colorAttachments[0].pixelFormat = s_pt_format;
    NSError* err = nil;
    s_pt_copy_pso = [s_dev newRenderPipelineStateWithDescriptor:pd error:&err];
    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    s_pt_point = [s_dev newSamplerStateWithDescriptor:sd];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
    s_pt_linear = [s_dev newSamplerStateWithDescriptor:sd];
    if (!s_pt_copy_pso || !s_pt_point || !s_pt_linear) {
        fprintf(stderr, "[rsx present-thread] metal: copy pipeline failed (%s); presents stay on the presenting thread\n",
                err ? [[err localizedDescription] UTF8String] : "sampler");
        s_pt_copy_pso = nil; s_pt_point = s_pt_linear = nil;
        return;
    }
    s_pt_queue = s_queue;
    s_pt_layer = s_headless ? nil : s_layer;
    s_pt_inflight = s_inflight;
    s_pt_offscreen = s_headless ? s_offscreen : nil;
    const rsx_present_hooks hooks = { NULL, eng_pt_stage, eng_pt_show, eng_pt_discard };
    s_pt = rsx_present_thread_create(&hooks, rsx_present_thread_depth_from(getenv("PS3RECOMP_RSX_PRESENT_THREAD_DEPTH")));
    if (!s_pt) {
        fprintf(stderr, "[rsx present-thread] metal: thread could not start; presents stay on the presenting thread\n");
        eng_pt_stop();
    }
}

static void eng_pt_stop(void)
{
    rsx_present_thread_destroy(s_pt);   /* joins; discards what is still staged */
    s_pt = NULL;
    for (u32 i = 0; i < RSX_PRESENT_THREAD_MAX_DEPTH; i++) s_pt_tex[i] = nil;
    s_pt_queue = nil; s_pt_layer = nil; s_pt_inflight = nil; s_pt_offscreen = nil;
    s_pt_copy_pso = nil; s_pt_point = s_pt_linear = nil;
}

static void eng_present(void* user, u32 surface)
{
    eng_archive_tick();
    (void)user;
    /* RSX_OBJ_STATS=1: the object table's occupancy every 600 presents -- a
     * leak shows as a climbing live count long before the table fills. */
    { static int on = -1; static unsigned n = 0;
      if (on < 0) on = getenv("RSX_OBJ_STATS") ? 1 : 0;
      if (on && (++n % 600) == 0)
          fprintf(stderr, "[rsx engine/metal] objects: %u slots used, %u free, %u live (present %u)\n",
                  s_eng_obj_count, s_eng_obj_free_count, s_eng_obj_count - s_eng_obj_free_count, n); }
    /* The draw engine presents once per guest flip: count it for the
     * launcher's title (host-surface mode). */
    rsx_metal_backend_note_guest_frame();
    /* "two sizes": the frame may be the buffer's frame-size image */
    eng_split_presenting(surface);
    const u32 frame = eng_frame_handle(surface);
    id<MTLTexture> src = eng_obj(frame);
    if (!src) eng_encode_and_commit(nil);
    else {
        /* With the present thread the frame is staged (eng_pt_stage) and
         * shown from there; the dump below reads the flipped surface itself,
         * so it stays here, where that is current. A frame that could not be
         * staged is not shown, but what it recorded still goes to the GPU
         * now, as every flip's does. */
        if (s_pt) {
            if (!rsx_present_thread_submit(s_pt, frame)) eng_encode_and_commit(nil);
        } else {
            eng_encode_and_commit(src);
        }
        /* Grabs and dumps see what the window got: FXAA's output when on. */
        eng_dump_frame((rsx_aa_mode() == 1 && s_eng_fxaa_tex && !s_headless) ? s_eng_fxaa_tex : src, surface);
    }
    eng_split_presented(surface);
    /* MSAA turned off or to another count: the twins go (made again on use). */
    { static u32 s_ms_last = 1; const u32 n = eng_ms_samples();
      if (n != s_ms_last) {
          for (u32 k = 0; k < s_eng_obj_count; k++) s_eng_twin[k] = nil;
          s_ms_last = n;
      } }
    if (g_rsx_display_reload) {
        g_rsx_display_reload = 0;
        s_disp_window_pending = 1;
        const float os = s_eng_scale;
        eng_read_scale();
        if (s_eng_scale != os) eng_rescale();
    }
}

static void eng_readback(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                         void* out, u32 out_pitch)
{
    (void)user;
    surface = eng_frame_handle(surface);   /* "two sizes": a display buffer's frame may be its frame-size image */
    id<MTLTexture> t = eng_obj(surface);
    if (!t || !out || !out_pitch || !w || !h) return;
    /* The caller's rectangle is in guest pixels; a scaled target is larger.
     * Read the matching host rectangle and resample it (nearest) on the way
     * out, so the caller sees the surface at the size it asked for. */
    const u32 gw = s_eng_obj_gw[surface - 1], gh = s_eng_obj_gh[surface - 1];
    const int scaled = gw && gh && (gw != [t width] || gh != [t height]);
    const u32 ow = w, oh = h;
    if (scaled) {
        if (x + w > gw || y + h > gh) return;
        const u32 tw = (u32)[t width], th = (u32)[t height];
        const u32 x0 = (u32)((u64)x * tw / gw), x1 = (u32)((u64)(x + w) * tw / gw);
        const u32 y0 = (u32)((u64)y * th / gh), y1 = (u32)((u64)(y + h) * th / gh);
        x = x0; y = y0; w = x1 > x0 ? x1 - x0 : 1u; h = y1 > y0 ? y1 - y0 : 1u;
    }
    if (x + w > [t width] || y + h > [t height]) return;
    const uint64_t ft_t0 = PS3_FT_ON() ? ps3_ft_now() : 0;
    /* Diagnostics only (present log, trace triggers, surface dumps): wait for
     * the GPU so the bytes are the frame just submitted, not a stale one. */
    if (s_queue) {
        id<MTLCommandBuffer> fence = [s_queue commandBuffer];
        [fence commit];
        [fence waitUntilCompleted];
    }
    if (!scaled) {
        [t getBytes:out bytesPerRow:out_pitch
         fromRegion:MTLRegionMake2D(x, y, w, h) mipmapLevel:0];
        if (ft_t0) ps3_ft_span(PS3_FT_READBACK, 0, w, h, ft_t0, ps3_ft_now());
        return;
    }
    u32 bpp;
    switch ([t pixelFormat]) {
    case MTLPixelFormatR8Unorm:                                   bpp = 1;  break;
    case MTLPixelFormatRG8Unorm: case MTLPixelFormatR16Unorm:
    case MTLPixelFormatR16Float:                                  bpp = 2;  break;
    case MTLPixelFormatRGBA16Float:                               bpp = 8;  break;
    case MTLPixelFormatRGBA32Float:                               bpp = 16; break;
    default:                                                      bpp = 4;  break;
    }
    if ((u64)ow * bpp > out_pitch) return;
    u8* host = (u8*)malloc((size_t)w * bpp * h);
    if (!host) return;
    [t getBytes:host bytesPerRow:(NSUInteger)w * bpp
     fromRegion:MTLRegionMake2D(x, y, w, h) mipmapLevel:0];
    for (u32 r = 0; r < oh; r++) {
        const u8* srow = host + (size_t)(((u64)r * h + h / 2) / oh) * w * bpp;
        u8* drow = (u8*)out + (size_t)r * out_pitch;
        for (u32 c = 0; c < ow; c++)
            memcpy(drow + (size_t)c * bpp, srow + (size_t)(((u64)c * w + w / 2) / ow) * bpp, bpp);
    }
    free(host);
    if (ft_t0) ps3_ft_span(PS3_FT_READBACK, 0, w, h, ft_t0, ps3_ft_now());
}

static const rsx_draw_backend s_engine_backend = {
    .user                 = NULL,
    .init                 = eng_init,
    .shutdown             = eng_shutdown,
    .submit_and_wait      = eng_submit_and_wait,
    .submit_fenced        = eng_submit_fenced,
    .texture_create       = eng_texture_create,
    .texture_upload       = eng_texture_upload,
    .texture_release      = eng_obj_release,
    .texture_create_3d    = eng_texture_create_3d,
    .texture_upload_3d    = eng_texture_upload_3d,
    .color_target_create  = eng_color_target_create,
    .color_target_release = eng_obj_release,
    .surface_view         = eng_surface_view,
    .depth_target_create  = eng_depth_target_create,
    .depth_target_release = eng_obj_release,
    .depth_snapshot       = eng_depth_snapshot,
    .depth_snapshot_into  = eng_depth_snapshot_into,
    .hdr_plane_packed     = 1,
    .depth_snapshot_rgba8 = eng_depth_snapshot_rgba8,
    .color_snapshot       = eng_color_snapshot,
    .query_begin          = eng_query_begin,
    .query_set            = eng_query_set,
    .query_report         = eng_query_report,
    .depth_as_color       = eng_depth_as_color,
    .pipeline_create      = eng_pipeline_create,
    .pipeline_release     = eng_pipeline_release,
    .bind_targets         = eng_bind_targets,
    .bind_pipeline        = eng_bind_pipeline,
    .bind_vs_constants    = eng_bind_vs_constants,
    .bind_vs_constants_prev = eng_bind_vs_constants_prev,
    .reuse_vs_constants   = eng_reuse_vs_constants,
    .buffer_wrap          = eng_buffer_wrap,
    .buffer_release       = eng_buffer_release,
    .draw_buffer          = eng_draw_buffer,
    .bind_ps_constants    = eng_bind_ps_constants,
    .bind_textures        = eng_bind_textures,
    .bind_vertex_textures = eng_bind_vertex_textures,
    .set_viewport         = eng_set_viewport,
    .set_scissor          = eng_set_scissor,
    .set_stencil_ref      = eng_set_stencil_ref,
    .set_depth_bias       = eng_set_depth_bias,
    .draw                 = eng_draw,
    .clear_color          = eng_clear_color,
    .clear_depth_stencil  = eng_clear_depth_stencil,
    .clear_color_rect     = eng_clear_color_rect,
    .clear_depth_stencil_rect = eng_clear_depth_stencil_rect,
    .present              = eng_present,
    .readback             = eng_readback,
};

/* ---- public API ---------------------------------------------------------- */

int rsx_metal_backend_init(u32 width, u32 height, const char* title)
{
    @autoreleasepool {
        if (width)  s_width  = width;
        if (height) s_height = height;

        const char* hl = getenv("PS3RECOMP_METAL_HEADLESS");
        s_headless = (hl && *hl && *hl != '0');
        eng_read_scale();

        s_dev = MTLCreateSystemDefaultDevice();
        if (!s_dev) {
            fprintf(stderr, "[RSX metal] no Metal device available\n");
            return -1;
        }
        s_queue = [s_dev newCommandQueue];
        if (!s_queue) {
            fprintf(stderr, "[RSX metal] could not create command queue\n");
            return -1;
        }

        int rc;
#if TARGET_OS_IPHONE
        s_headless = 1;
        rc = create_offscreen();
#else
        /* Under a launcher (tools/host_window) the window is the launcher's.
         * Without an answer from it the run is not lost: it opens a window of
         * its own, as it would have without the launcher. */
        const char* hs = getenv(RSX_HOST_SURFACE_ENV);
        s_host = !s_headless && hs && *hs;
        if (s_host) {
            s_closed = 0;
            if (host_attach(s_width, s_height) != 0) {
                fprintf(stderr, "[RSX metal] no host window; opening a window of our own\n");
                host_detach();
            }
        }
        rc = s_headless ? create_offscreen() : s_host ? 0 : create_window(title);
#endif
        if (rc != 0) {
            fprintf(stderr, "[RSX metal] surface creation failed\n");
            return -1;
        }
        if (create_depth() != 0) {
            fprintf(stderr, "[RSX metal] depth/stencil buffer creation failed\n");
            return -1;
        }
        if (create_placeholders() != 0) {
            fprintf(stderr, "[RSX metal] placeholder texture creation failed\n");
            return -1;
        }

        s_verts = (MtlVertex*)malloc(sizeof(MtlVertex) * MTL_MAX_VERTS);
        if (!s_verts) {
            fprintf(stderr, "[RSX metal] vertex staging alloc failed\n");
            return -1;
        }

        NSError* serr = nil;
        s_shader_lib = [s_dev newLibraryWithSource:kBuiltinMSL options:nil error:&serr];
        if (!s_shader_lib) {
            fprintf(stderr, "[RSX metal] built-in shader compile failed: %s\n",
                    [[serr localizedDescription] UTF8String]);
            return -1;
        }

        /* PS3RECOMP_METAL_FIXED_FUNCTION=1 pins every draw to the built-in
         * shader: the first switch to flip when a title's draws vanish, to
         * tell a translation problem from a fetch or state one. */
        const char* ff = getenv("PS3RECOMP_METAL_FIXED_FUNCTION");
        s_guest_shaders = rsx_hlsl_to_msl_available() && !(ff && *ff && *ff != '0');
        /* The translations on disk are this backend's (eng_msl_cache_path);
         * the translator's own disk layer would write a second copy of each
         * into the same folder. */
        rsx_hlsl_to_msl_disk_cache(0);
        if (!s_headless) eng_warmup_start();

        s_inflight = dispatch_semaphore_create(MTL_MAX_INFLIGHT);
        if (!s_inflight) {
            fprintf(stderr, "[RSX metal] semaphore creation failed\n");
            return -1;
        }

        /* PS3RECOMP_RSX_ENGINE=dispatch drives the register-file draw engine
         * instead of the rsx_state vtable. The vtable stays registered only on
         * the path that uses it: the FIFO walker feeds both models, so leaving
         * both live would record every draw twice. */
        s_ready  = 1;
        s_closed = 0;
        rsx_draw_engine_set_backend(&s_engine_backend);
        /* The engine is this backend's default now that every host mode
         * passes both ways. PS3RECOMP_RSX_ENGINE=vtable is the way back, and
         * it stays that way until the vtable path has nothing left to say. */
        rsx_draw_engine_set_default(1);
        if (rsx_draw_engine_enabled() &&
            rsx_draw_engine_init(s_width, s_height) == 0) {
            s_eng_active = 1;
            if (rsx_present_thread_requested()) eng_pt_start();
        } else {
            rsx_set_backend(&s_backend_vtable);
            if (rsx_present_thread_requested())
                rsx_present_thread_unsupported("metal vtable path", "the draw engine is off");
        }
        fprintf(stderr, "[RSX metal] %s on %s (%ux%u), guest shaders %s, %s path\n",
                s_headless ? "headless" : s_host ? "host-surface" : "windowed",
                [[s_dev name] UTF8String], s_width, s_height,
                s_guest_shaders ? "on" : (rsx_hlsl_to_msl_available() ? "off (env)" : "off (translator not built)"),
                s_eng_active ? "register-file draw engine" : "vtable");
#if !TARGET_OS_IPHONE
        if (!s_headless && !s_host)   /* host-surface mode: the window is the launcher's */
            fprintf(stderr, "[RSX metal] %s, window %ux%u px, vsync %d, internal scale %g (%ux%u)%s\n",
                    s_display_mode == DISP_FULLSCREEN ? "full screen" :
                    s_display_mode == DISP_BORDERLESS ? "borderless" : "windowed",
                    s_view_px_w, s_view_px_h, s_vsync, (double)s_eng_scale,
                    sc_dim(s_width), sc_dim(s_height),
                    s_eng_active || s_eng_scale == 1.0f ? "" : " -- scale needs the draw engine, ignored");
#endif
        return 0;
    }
}

void rsx_metal_backend_shutdown(void)
{
    @autoreleasepool {
        if (s_ready) rsx_set_backend(NULL);
        if (s_eng_active) rsx_draw_engine_shutdown();
        rsx_draw_engine_set_backend(NULL);
        /* Reclaim every in-flight slot so no command buffer is still
         * referencing the device, queue or textures when they are released,
         * then hand the slots back. libdispatch traps if a semaphore is
         * deallocated while its count is below the value it was created with,
         * so draining without restoring is a crash, not a leak. */
        if (s_inflight) {
            for (int i = 0; i < MTL_MAX_INFLIGHT; i++)
                dispatch_semaphore_wait(s_inflight, DISPATCH_TIME_FOREVER);
            for (int i = 0; i < MTL_MAX_INFLIGHT; i++)
                dispatch_semaphore_signal(s_inflight);
            s_inflight = nil;
        }
        if (s_host) host_detach();
#if !TARGET_OS_IPHONE
        if (s_mouse_held) {
            s_mouse_want = 0;
            if ([NSThread isMainThread]) host_mouse_apply();
            else dispatch_sync(dispatch_get_main_queue(), ^{ host_mouse_apply(); });
        }
        if (s_window) { [s_window close]; s_window = nil; }
#endif
        free(s_verts); s_verts = NULL;
        free(s_cb); s_cb = NULL; s_cb_used = s_cb_cap = 0;
        free(s_tex_staging); s_tex_staging = NULL; s_tex_staging_cap = 0;
        s_vert_count = s_rec_count = 0;
        s_guest_draws = s_last_guest_draws = 0;
        clear_caches();
        release_surfaces();
        s_shader_lib = nil;
        s_null_tex   = nil;
        s_default_sampler = nil;
        s_ds_default = nil;
        s_layer     = nil;
        s_offscreen = nil;
        s_depth     = nil;
        s_queue     = nil;
        s_dev       = nil;
        s_ready     = 0;
    }
}

int rsx_metal_backend_key_down(unsigned keycode)
{
    return keycode < 256u ? (int)s_keys[keycode] : 0;
}

int rsx_metal_backend_window_focused(void)
{
#if !TARGET_OS_IPHONE
    return s_window != nil && s_key_focus;
#else
    return 0;
#endif
}

int rsx_metal_backend_mouse_button_down(unsigned button)
{
    return button < 32u ? (int)((s_mouse_buttons >> button) & 1u) : 0;
}

int rsx_metal_backend_cursor(float* x, float* y, unsigned* buttons)
{
#if !TARGET_OS_IPHONE
    if (s_window == nil || !s_key_focus || s_mouse_held || s_cursor_x < 0.0f) return 0;
    *x = s_cursor_x;
    *y = s_cursor_y;
    *buttons = s_cursor_buttons;
    return 1;
#else
    (void)x; (void)y; (void)buttons;
    return 0;
#endif
}

/* rsx_host_mouse.h, for this backend's window (rsx_host_mouse.c leaves these
 * to it on Apple platforms). */
void rsx_host_mouse_capture(int on)
{
    on = on ? 1 : 0;
    if (__atomic_exchange_n((int*)&s_mouse_want, on, __ATOMIC_SEQ_CST) == on) return;
#if !TARGET_OS_IPHONE
    if ([NSThread isMainThread]) host_mouse_apply();
    else dispatch_async(dispatch_get_main_queue(), ^{ host_mouse_apply(); });
#endif
}

int rsx_host_mouse_captured(void) { return s_mouse_held; }

void rsx_host_mouse_take_motion(int* dx, int* dy)
{
    *dx = __atomic_exchange_n(&s_mouse_dx, 0, __ATOMIC_RELAXED);
    *dy = __atomic_exchange_n(&s_mouse_dy, 0, __ATOMIC_RELAXED);
}

int rsx_host_mouse_take_wheel(void) { return __atomic_exchange_n(&s_mouse_wheel, 0, __ATOMIC_RELAXED); }

/* Escape never closed this window (the key monitor takes every plain key). */
void rsx_host_window_escape_closes(int on) { (void)on; }
/* The cursor while free stays the system's (shown) and the wheel already
 * counts then (host_cursor_event); a hidden cursor is not asked of AppKit. */
void rsx_host_mouse_free(int mode) { (void)mode; }
int rsx_host_mouse_pointer(float* x, float* y, unsigned* buttons)
{
    unsigned b = 0;
    if (!rsx_metal_backend_cursor(x, y, &b)) return 0;
    *buttons = b & 7u;
    return 1;
}
void rsx_host_mouse_attach(void* hwnd) { (void)hwnd; }
int rsx_host_mouse_message(void* hwnd, unsigned msg, uintptr_t wp, intptr_t lp, intptr_t* result)
{
    (void)hwnd; (void)msg; (void)wp; (void)lp; (void)result;
    return 0;
}

/* Main thread: whether the layer should be in EDR (RSX_HDR, read_hdr_options),
 * and the screen's headroom now, which follows the brightness and is above
 * 1.0 only while something on the screen asks for EDR. Looked at after a
 * settings change and every half second, which also catches the window moving
 * to a screen with headroom or without. The render thread switches the layer
 * (hdr_layer_apply). */
static void hdr_layer_update(void)
{
    if (!s_layer || !s_window || !s_eng_active) return;
    NSScreen* sc = [s_window screen] ? [s_window screen] : [NSScreen mainScreen];
    const double pot = sc ? [sc maximumPotentialExtendedDynamicRangeColorComponentValue] : 1.0;
    /* Not with the present thread: its staging textures and its copy into
     * the drawable are in the format the layer had when it started. */
    const int on = s_hdr_want && pot > 1.0 && !s_pt;
    s_hdr_layer_want = on;
    s_edr_now = on && sc ? (float)[sc maximumExtendedDynamicRangeColorComponentValue] : 1.0f;
    static int s_logged = -1;
    static float s_logged_edr;
    const int state = on ? 1 : s_hdr_want ? 2 : 0;
    if (state != s_logged) {
        if (state == 1)
            fprintf(stderr, "[RSX metal] HDR: on (EDR), headroom %.2f now of %.2f, paper white %s%.2f, peak %s, highlight hue %.2f\n",
                    (double)s_edr_now, pot, s_hdr_white_set > 0.0f ? "" : "auto ",
                    s_hdr_white_set > 0.0f ? (double)s_hdr_white_set : 1.0,
                    s_hdr_peak_set > 0.0f ? "set, at most the headroom" : "the headroom", (double)s_hdr_hue);
        else if (state == 2 || s_logged == 1)
            fprintf(stderr, "[RSX metal] HDR: off%s\n",
                    state != 2 ? "" : s_pt ? " (not with the present thread)" : " (this screen has no EDR headroom)");
        s_logged = state;
        s_logged_edr = s_edr_now;
    } else if (on && fabsf(s_edr_now - s_logged_edr) > 0.25f * s_logged_edr) {
        fprintf(stderr, "[RSX metal] HDR: headroom %.2f (window %s, thermal state %ld)\n", (double)s_edr_now,
                ([s_window occlusionState] & NSWindowOcclusionStateVisible) ? "visible" : "covered",
                (long)[[NSProcessInfo processInfo] thermalState]);
        s_logged_edr = s_edr_now;
    }
}

/* Main thread: the window after a display change (s_disp_window_pending).
 * V-sync is the layer's; a size or mode change restyles the window. macOS
 * full screen is its own Space, entered and left with an animation: leaving
 * it is started here and the rest waits for a later pump. Returns 1 when
 * done. */
static int display_apply(void)
{
    if (!s_window || !s_layer) return 1;
    u32 ww, wh;
    read_display_options(&ww, &wh);   /* the wanted mode, size and v-sync */
    s_layer.displaySyncEnabled = s_vsync ? YES : NO;
    const NSWindowStyleMask sm = [s_window styleMask];
    const int in_fs = (sm & NSWindowStyleMaskFullScreen) != 0;
    const MtlDisplayMode now = in_fs ? DISP_FULLSCREEN
                             : (sm & NSWindowStyleMaskTitled) ? DISP_WINDOWED : DISP_BORDERLESS;
    const NSSize cur = [s_window contentRectForFrameRect:[s_window frame]].size;
    const char* name = s_display_mode == DISP_FULLSCREEN ? "full screen" :
                       s_display_mode == DISP_BORDERLESS ? "borderless" : "windowed";
    static int s_toggled;   /* leaving full screen has been asked for */
    if (now == s_display_mode &&
        (now != DISP_WINDOWED || ((u32)cur.width == ww && (u32)cur.height == wh))) {
        s_toggled = 0;
        fprintf(stderr, "[RSX metal] display: %s, window %ux%u, vsync %d\n", name, ww, wh, s_vsync);
        return 1;   /* the window is as wanted (or only v-sync changed) */
    }
    if (in_fs) {
        if (!s_toggled) { [s_window toggleFullScreen:nil]; s_toggled = 1; }
        return 0;
    }
    s_toggled = 0;
    NSScreen* screen = [s_window screen] ? [s_window screen] : [NSScreen mainScreen];
    if (s_display_mode == DISP_BORDERLESS && screen) {
        [s_window setStyleMask:NSWindowStyleMaskBorderless];
        [s_window setFrame:[screen frame] display:YES];
        [NSApp setPresentationOptions:NSApplicationPresentationAutoHideDock |
                                      NSApplicationPresentationAutoHideMenuBar];
    } else {
        [NSApp setPresentationOptions:NSApplicationPresentationDefault];
        [s_window setStyleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                               NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable];
        [s_window setContentSize:NSMakeSize((CGFloat)ww, (CGFloat)wh)];
        [s_window center];
        if (s_display_mode == DISP_FULLSCREEN) [s_window toggleFullScreen:nil];
    }
    [s_window makeKeyAndOrderFront:nil];
    note_view_size();
    fprintf(stderr, "[RSX metal] display: %s, window %ux%u, vsync %d\n", name, ww, wh, s_vsync);
    return 1;
}

#if !TARGET_OS_IPHONE
/* PS3RECOMP_METAL_EVENT_FILE=<path>: input from a file, for a run with no one
 * at the keyboard. At a pump, if the file is there, each of its lines becomes
 * an event sent the way the window server's are -- through the monitor above,
 * so the same code takes it -- and the file is removed:
 *
 *   key <keycode> <1|0>     a key goes down or up (a macOS virtual keycode)
 *   flags <flags>           the modifier flags change to this
 *   move <dx> <dy>          the mouse moves
 *   button <n> <1|0>        a mouse button (0 left, 1 right, 2 middle, ...)
 *   wheel <notches>         the wheel turns (+ away from the player)
 *
 * Numbers as strtol reads them (0x.. for hexadecimal). */
static void event_file_poll(void)
{
    static const char* path = (const char*)1;
    if (path == (const char*)1) { path = getenv("PS3RECOMP_METAL_EVENT_FILE"); if (path && !*path) path = NULL; }
    if (!path) return;
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        char what[16];
        long a = 0, b = 0;
        const int n = sscanf(line, "%15s %li %li", what, &a, &b);
        if (n < 2) continue;
        const NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
        const NSInteger win = s_window.windowNumber;
        NSEvent* ev = nil;
        if (!strcmp(what, "key") && n == 3) {
            ev = [NSEvent keyEventWithType:(b ? NSEventTypeKeyDown : NSEventTypeKeyUp)
                                  location:NSZeroPoint modifierFlags:0 timestamp:now windowNumber:win context:nil
                                characters:@"" charactersIgnoringModifiers:@"" isARepeat:NO
                                   keyCode:(unsigned short)a];
        } else if (!strcmp(what, "flags")) {
            ev = [NSEvent keyEventWithType:NSEventTypeFlagsChanged
                                  location:NSZeroPoint modifierFlags:(NSEventModifierFlags)a timestamp:now
                              windowNumber:win context:nil characters:@"" charactersIgnoringModifiers:@""
                                 isARepeat:NO keyCode:0];
        } else {
            CGEventRef cg = NULL;
            if (!strcmp(what, "move") && n == 3) {
                cg = CGEventCreateMouseEvent(NULL, kCGEventMouseMoved, CGPointZero, kCGMouseButtonLeft);
                if (cg) {
                    CGEventSetIntegerValueField(cg, kCGMouseEventDeltaX, a);
                    CGEventSetIntegerValueField(cg, kCGMouseEventDeltaY, b);
                }
            } else if (!strcmp(what, "button") && n == 3) {
                const CGEventType t = a == 0 ? (b ? kCGEventLeftMouseDown : kCGEventLeftMouseUp)
                                    : a == 1 ? (b ? kCGEventRightMouseDown : kCGEventRightMouseUp)
                                             : (b ? kCGEventOtherMouseDown : kCGEventOtherMouseUp);
                cg = CGEventCreateMouseEvent(NULL, t, CGPointZero, (CGMouseButton)a);
            } else if (!strcmp(what, "wheel")) {
                cg = CGEventCreateScrollWheelEvent(NULL, kCGScrollEventUnitLine, 1, (int32_t)a);
            }
            if (cg) { ev = [NSEvent eventWithCGEvent:cg]; CFRelease(cg); }
        }
        if (ev) [NSApp sendEvent:ev];
    }
    fclose(f);
    remove(path);
}
#endif

static int pump_messages_impl(void)
{
#if !TARGET_OS_IPHONE
    if (s_headless || !s_ready) return 0;
    @autoreleasepool {
        event_file_poll();
        for (;;) {
            NSEvent* ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                             untilDate:[NSDate distantPast]
                                                inMode:NSDefaultRunLoopMode
                                               dequeue:YES];
            if (!ev) break;
            /* Cmd-Q reaches the menu bar's Quit (create_window_impl), which
             * closes the window: the pump reports it below and the host ends
             * the game the way its close button does. */
            [NSApp sendEvent:ev];
        }
        if (s_disp_window_pending && display_apply()) s_disp_window_pending = 0;
        { static CFAbsoluteTime s_hdr_at;
          const CFAbsoluteTime t = CFAbsoluteTimeGetCurrent();
          if (s_hdr_check || t - s_hdr_at >= 0.5) { s_hdr_check = 0; s_hdr_at = t; hdr_layer_update(); } }
        if (s_window && ![s_window isVisible]) s_closed = 1;
    }
#endif
    return s_closed ? -1 : 0;
}

int rsx_metal_backend_pump_messages(void)
{
    if (s_headless || !s_ready) return s_closed ? -1 : 0;
#if !TARGET_OS_IPHONE
    if ([NSThread isMainThread])
        return pump_messages_impl();
    __block int result = 0;
    dispatch_sync(dispatch_get_main_queue(), ^{
        result = pump_messages_impl();
    });
    return result;
#else
    return pump_messages_impl();
#endif
}

void rsx_metal_backend_present(void)
{
    if (!s_ready) return;
    /* Under the draw engine the frame belongs to it: a host that drives the
     * flip itself (the harness, the boot smoke title) calls here, and a title
     * whose FIFO carries 0xE944 presents through the engine's own sink. */
    /* Present the buffer cellGcmSys says the guest flipped to. The engine
     * only learns a buffer id when it decodes 0xE944 itself; a title that
     * flips through cellGcmSetFlip never sends that, so the engine kept
     * presenting display buffer 0 while the title drew into 1 and 2 --
     * Drakengard 3 showed a black window over frames it was rendering. */
    if (s_eng_active) {
        extern u32 cellGcmGetCurrentDisplayBufferId(void);
        const uint64_t ft_t0 = PS3_FT_ON() ? ps3_ft_now() : 0;
        rsx_draw_engine_present_buffer(cellGcmGetCurrentDisplayBufferId());
        if (ft_t0) ps3_ft_span(PS3_FT_PRESENT, 0, 0, 0, ft_t0, ps3_ft_now());
        return;
    }
    /* This path renders straight into the target, so a host surface has to
     * be the display's size; a resize waits for the frames in flight first. */
    if (s_host && host_match_size(s_width, s_height) != 0) return;
    /* Block only when MTL_MAX_INFLIGHT frames are already queued. */
    if (!s_headless) dispatch_semaphore_wait(s_inflight, DISPATCH_TIME_FOREVER);
    @autoreleasepool {
        id<MTLTexture> target = nil;
        id<CAMetalDrawable> drawable = nil;
        int host_slot = -1;
        const u32 host_gen = s_host_gen;

        if (s_headless) {
            target = s_offscreen;
        } else if (s_host) {
            host_slot = host_acquire();
            if (host_slot < 0) {        /* every surface busy; skip this frame */
                dispatch_semaphore_signal(s_inflight);
                return;
            }
            target = s_host_tex[host_slot];
        } else {
            drawable = [s_layer nextDrawable];
            if (!drawable) {            /* compositor is busy; skip this frame */
                dispatch_semaphore_signal(s_inflight);
                return;
            }
            target = [drawable texture];
        }
        if (!target) {
            if (!s_headless) dispatch_semaphore_signal(s_inflight);
            return;
        }

        /* The frame's first pass is on the display and clears colour to the
         * last value the guest asked for, which is what this backend has
         * always done and what keeps a frame with no clear in it from
         * presenting an undefined drawable. Depth and stencil start at the
         * nv40 reset values, unless a clear ahead of the first draw says
         * otherwise -- those clears are folded into this pass rather than each
         * opening one of their own. Only display clears fold: one aimed at a
         * surface belongs to a pass somewhere else. */
        MtlClear first;
        memset(&first, 0, sizeof first);
        first.flags   = MTL_CLEAR_COLOR | MTL_CLEAR_DEPTH | MTL_CLEAR_STENCIL;
        first.color   = s_clear_argb;
        first.depth   = 1.0f;
        first.stencil = 0;
        u32 r = 0;
        for (; r < s_rec_count && s_records[r].kind == MTL_REC_CLEAR
                                && s_records[r].u.clear.rt.off == 0; r++) {
            const MtlClear* c = &s_records[r].u.clear;
            if (c->flags & MTL_CLEAR_DEPTH)   first.depth   = c->depth;
            if (c->flags & MTL_CLEAR_STENCIL) first.stencil = c->stencil;
        }
        /* What a pass opened by a target change asks for: no clear flags at
         * all, so every attachment loads what the surface already holds. */
        static const MtlClear load_all = { .flags = 0 };

        /* Designated rather than memset: the buffers are ARC-managed. */
        MtlPassState ps = { .vb = nil, .cbuf = nil };
        if (s_vert_count > 0) {
            ps.vb = [s_dev newBufferWithBytes:s_verts
                                       length:sizeof(MtlVertex) * s_vert_count
                                      options:MTLResourceStorageModeShared];
            if (s_cb_used)
                ps.cbuf = [s_dev newBufferWithBytes:s_cb length:s_cb_used
                                            options:MTLResourceStorageModeShared];
        }

        id<MTLCommandBuffer> cb = [s_queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = begin_pass(cb, target, &first.rt, &first, &ps);
        for (; enc && r < s_rec_count; r++) {
            const MtlRecord* rec = &s_records[r];
            if (rec->kind == MTL_REC_CLEAR) {
                [enc endEncoding];
                enc = begin_pass(cb, target, &rec->u.clear.rt, &rec->u.clear, &ps);
                continue;
            }
            /* A draw aimed somewhere else ends the pass and opens the next,
             * for the same reason a clear does: an encoder is bound to one set
             * of attachments for its whole life. */
            if (!target_same(&rec->u.draw.rt, &ps.rt)) {
                [enc endEncoding];
                enc = begin_pass(cb, target, &rec->u.draw.rt, &load_all, &ps);
                if (!enc) break;
            }
            encode_draw(enc, &rec->u.draw, &ps);
        }
        if (enc) [enc endEncoding];

        if (drawable) [cb presentDrawable:drawable];

        if (s_headless) {
            /* The readback below must see a completed frame. */
            [cb commit];
            [cb waitUntilCompleted];
        } else {
            dispatch_semaphore_t sem = s_inflight;
            [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
                if (host_slot >= 0)
                    host_frame_done(host_slot, host_gen,
                                    [done status] == MTLCommandBufferStatusCompleted);
                dispatch_semaphore_signal(sem);
            }];
            [cb commit];        /* no wait: the CPU goes on to the next frame */
        }

        if (s_dropped_records) {
            fprintf(stderr, "[RSX metal] dropped %u record(s) this frame (cap %d records / %u verts)\n",
                    s_dropped_records, MTL_MAX_RECORDS, MTL_MAX_VERTS);
            s_dropped_records = 0;
        }
        s_rec_count  = 0;
        s_vert_count = 0;
        s_cb_used    = 0;
        s_last_guest_draws = s_guest_draws;
        s_guest_draws = 0;
        /* The frame's records are gone, so slots may move now. The command
         * buffer keeps its own references to whatever it still runs. */
        if (s_caches_full) {
            fprintf(stderr, "[RSX metal] cache full (%u VP, %u FP, %u PSO, %u textures,"
                            " %u surface views); cleared\n",
                    s_vp_count, s_fp_count, s_pso_count, s_tex_count, s_rtview_count);
            clear_caches();
        }

        if (s_headless && s_offscreen) {
            u32 px = 0;
            MTLRegion r = MTLRegionMake2D(s_width / 2, s_height / 2, 1, 1);
            [s_offscreen getBytes:&px bytesPerRow:4 fromRegion:r mipmapLevel:0];
            s_last_present_bgra = px;
        }
    }
}

u32 rsx_metal_backend_debug_color(void)     { return s_clear_argb; }
/* Under the draw engine the presented image is a surface of the engine's own,
 * so the sample comes from there rather than from the drawable it was blitted
 * onto: it is the same pixel one step earlier, and it needs no window. */
u32 rsx_metal_backend_readback_center(void)
{
    return s_eng_active ? rsx_draw_engine_readback_center() : s_last_present_bgra;
}
/* The draw engine has no fixed-function fallback: every draw it executes runs
 * the guest's own programs, so its own count is the answer under that path. */
u32 rsx_metal_backend_guest_draws(void)
{
    return s_eng_active ? rsx_draw_engine_guest_draws() : s_last_guest_draws;
}

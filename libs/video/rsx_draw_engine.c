/*
 * ps3recomp - platform-neutral RSX draw engine (see rsx_draw_engine.h)
 *
 * The orchestration carried across from libs/video/rsx_live_draw.c, the
 * NV4097 -> D3D12 engine a title has shipped on. Line numbers in the comments
 * below are that file's, so the two can be read side by side; the file itself
 * is vendored and stays exactly as it is.
 *
 * What is deliberately left out, because it is not renderer behaviour a title
 * needs: the shader disk cache, movie mode and its compositor, the a010
 * probe, and every YZ_PERF_PROFILE block.
 */
#include "rsx_draw_engine.h"
#include "rsx_object_motion.h"
#include "rsx_query_fence.h"
#include "rsx_capture.h"

#include "rsx_fp_decompiler.h"
#include "rsx_primitives.h"
#include "rsx_restart_cuts.h"
#include "rsx_tiling.h"
#include "rsx_vertex_formats.h"
#include <math.h>
#include <time.h>
#include "../../runtime/platform/mingw_timespec_get.h"   /* timespec_get where the C library has none */
#include "rsx_vp_decompiler.h"

#include <stdio.h>
#include <stdlib.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <string.h>
#if defined(PS3RECOMP_HOST_CONSOLE)
#include "../../runtime/platform/console_prof.h"
#endif
#if defined(PS3RECOMP_HAVE_ZLIB)
#include <zlib.h>   /* the list built ahead waits packed */
#endif

/* Environment switches are read where they are used, some of them per call:
 * answer from the pointer-keyed cache (ps3emu/env_cache.h). */
#include "ps3emu/vm_watch.h"
#include "ps3emu/env_cache.h"
/* The real getenv, taken before the macro below shadows the name. The
 * upscaler's settings change while the title runs -- rsx_upscale_reload, the
 * settings page, the Android drawer -- and the cache answers with the value
 * they had at launch, so those reads below use this. */
static char* (*const rsx_env_live)(const char*) = getenv;
#define getenv(name) ps3_env(name)
#include "ps3emu/log_first.h"
#include "ps3emu/endian.h"

#if defined(__ANDROID__)
/* src/os/android/gpu_drivers.cpp: SGSR2 is Qualcomm's, and the port offers it
 * on an Adreno GPU only. A settings file that still names it elsewhere gets
 * FSR 1.0 instead. */
extern int dod3_android_sgsr2_supported(void);
#endif

/* Guest memory and the RSX offset resolvers, declared the way every backend
 * that reads guest data declares them (rsx_vertex_fetch.h). */
extern u8* vm_base;
u32 cellGcmResolveLocated(int local, u32 offset);
/* Non-zero only when the offset's page is in the IO table, so a caller can
 * tell IO-mapped main memory from "assume VRAM". */
u32 cellGcmResolveIO(u32 offset);
/* The guest VM's OOB guard: the size a host backed, or 0 for "the whole 32-bit
 * space is backed and no check is needed" (runtime/memory/vm.h). */
extern u32 ppu_vm_size;

/* ------------------------------------------------------------------------- */

#define ENG_MAX_SURFACES   64
#define ENG_MAX_ZDEPTHS    64
#define ENG_MAX_TEXTURES   RSX_DRAW_ENGINE_TEXTURE_CACHE
static u32 s_tex_cache_limit = ENG_MAX_TEXTURES;
#define ENG_MAX_VTEXTURES  64
#define ENG_MAX_PIPELINES  8192
/* Open-addressed indexes over the texture and pipeline caches (entry + 1, 0
 * empty), at most half full. */
#define ENG_TEX_INDEX      4096u
#define ENG_PIPE_INDEX     16384u
#define ENG_MAX_BATCHES    256
#define ENG_VERT_STRIDE    (RSX_DSP_NUM_VERTEX_ATTR * 16u)
#define ENG_INVALID        0xFFFFFFFFu
/* Guest textures larger than this are a misdecoded register, not an image;
 * rsx_live_draw.c rejects the same 4096 bound (2033). */
#define ENG_MAX_TEX_DIM    4096u
/* A surface declaration beyond this is a guest pointer read as clip
 * dimensions. rsx_live_draw.c's surface-guard (2625) preserves the existing
 * target rather than destroying a live one. */
#define ENG_MAX_SURFACE_DIM 8192u

/* VPConst: the transform constants, vp_posscale, vp_posoffset, and the Metal
 * translator's vp_pointsize row (rsx_vp_decompiler.h). */
#define ENG_VP_CB_BYTES    ((RSX_DSP_NUM_CONSTANTS + RSX_DSP_TAIL_CONSTANTS) * 16u)
#define ENG_FP_MAX_BYTES   0x10000u

#define M_ALPHA_TEST_ENABLE   0x0304
#define M_ALPHA_FUNC          0x0308
#define M_ALPHA_REF           0x030C
#define M_BLEND_ENABLE        0x0310
#define M_BLEND_SFACTOR       0x0314
#define M_BLEND_DFACTOR       0x0318
#define M_BLEND_COLOR         0x031C
#define M_BLEND_EQUATION      0x0320
#define M_BLEND_COLOR2        0x037C
#define M_COLOR_MASK          0x0324
#define M_STENCIL_TEST_ENABLE 0x0328
#define M_STENCIL_MASK        0x032C
#define M_STENCIL_FUNC        0x0330
#define M_STENCIL_FUNC_REF    0x0334
#define M_STENCIL_FUNC_MASK   0x0338
#define M_STENCIL_OP_FAIL     0x033C
#define M_STENCIL_OP_ZFAIL    0x0340
#define M_STENCIL_OP_ZPASS    0x0344
#define M_TWO_SIDED_STENCIL   0x0348
#define M_BACK_STENCIL_FUNC   0x0350
#define M_BACK_STENCIL_OP_FAIL  0x035C
#define M_BACK_STENCIL_OP_ZFAIL 0x0360
#define M_BACK_STENCIL_OP_ZPASS 0x0364
#define M_SCISSOR_HORIZONTAL  0x08C0
#define M_SCISSOR_VERTICAL    0x08C4
#define M_DEPTH_FUNC          0x0A6C
#define M_DEPTH_WRITE         0x0A70
#define M_DEPTH_TEST_ENABLE   0x0A74
#define M_ZSTENCIL_CLEAR      0x1D8C
#define M_POLY_OFFSET_POINT   0x0A60
#define M_POLY_OFFSET_LINE    0x0A64
#define M_POLY_OFFSET_FILL    0x0A68
#define M_POLY_OFFSET_FACTOR  0x0A78
#define M_POLY_OFFSET_BIAS    0x0A7C
#define M_ZMIN_MAX_CONTROL    0x1D78
#define M_DEPTH_BOUNDS_ENABLE 0x0380
#define M_DEPTH_BOUNDS_MIN    0x0384
#define M_DEPTH_BOUNDS_MAX    0x0388
/* Point state. NV4097_SET_POINT_SIZE 0x1EE0 is an f32 in pixels;
 * NV4097_SET_VERTEX_ATTRIB_OUTPUT_MASK 0x1FF4 (the NV40 VP_RESULT_EN) has a
 * bit per vertex-program output, and RSX_VP_OUTPUT_MASK_POINT_SIZE is the
 * point-size output's. Sources are listed at the vp_pointsize row,
 * rsx_vp_decompiler.h. */
#define M_POINT_SIZE            0x1EE0
#define M_VERTEX_OUTPUT_MASK    0x1FF4

/* ---- module state -------------------------------------------------------- */

typedef struct {
    u32 location, offset;
    u32 w, h;
    u32 pitch;              /* guest bytes per row, from SET_SURFACE_PITCH */
    rsx_be_format fmt;
    u32 handle;
    u32 feedback;           /* the backend's last own-target copy of it, or 0 */
    u64 feedback_pass;      /* g.pass_serial that copy may still be shared in, or 0 */
    u32 feedback_alpha;     /* g.frames + 1 while that copy's alpha is the target's, or 0 */
    u32 last_use;           /* g.frames when last bound, sampled or presented */
} eng_surface;

typedef struct {
    u32 location, offset;
    u32 w, h;
    u32 handle;
    u32 snapshot;          /* sampleable copy, or 0                        */
    int cleared;
    int had_write;
    int snapshot_valid;
    u32 packed;            /* RGBA8 copy as the D24S8 bytes read as colour */
    int packed_valid;
    u32 snap_w, snap_h;    /* the region each copy covers (see below)      */
    u32 packed_w, packed_h;
    u32 last_use;          /* g.frames when last bound or sampled           */
} eng_zdepth;

typedef struct {
    u32 location, offset, format, width, height, pitch, remap, cubemap;
    u32 handle;
    u64 content_hash;
    u32 last_hash_frame;
    u64 last_use_serial;
    u64 watch_stamp;       /* vm_watch_arm's stamp when the bytes were last hashed */
    u32 watched;           /* every page under it was protected then              */
    u32 standin_gen;       /* s_standin_gen when the port was last asked          */
    const void* standin;   /* the stand-in's bytes it was uploaded from, or NULL  */
    u32 span;              /* eng_texture_span for span_levels - 1 mip levels     */
    u32 span_levels;       /* the levels it was worked out for, + 1; 0 none       */
    u32 depth;             /* slices of a 3D texture, else 1                      */
    u32 levels;            /* SET_TEXTURE_FORMAT mipmap count it was built with   */
} eng_texture;

struct eng_pipe_job;
typedef struct { u64 key; u32 handle; u8 fixed; u64 vp_fnv; u64 vp_hlsl; u64 fp_hlsl;
                 u8 pending; struct eng_pipe_job* job; } eng_pipeline;

typedef struct { u32 first, count; } eng_batch;

typedef struct {
    u32 location, offset, pitch, width, height;
    int valid;
} eng_display_buffer;

static struct {
    const rsx_draw_backend* be;
    int ready;
    int default_on;
    u32 width, height;

    rsx_dispatch rsx;
    rsx_dsp_texture decoded_textures[RSX_DSP_NUM_TEXTURES];
    u32 decoded_textures_valid;

    eng_surface surfaces[ENG_MAX_SURFACES];
    u32 n_surfaces;
    eng_zdepth zdepths[ENG_MAX_ZDEPTHS];
    u32 n_zdepths;
    eng_texture textures[ENG_MAX_TEXTURES];
    u32 n_textures;
    eng_pipeline pipelines[ENG_MAX_PIPELINES];
    u32 n_pipelines;
    u32 tex_index[ENG_TEX_INDEX];
    u32 pipe_index[ENG_PIPE_INDEX];
    eng_display_buffer display_buffers[8];

    u32 frames;
    u64 texture_use_serial;
    u32 guest_draws;
    u32 last_guest_draws;
    u32 last_present_surface;
    u32 last_flip_buffer;
    u32 q_cur;               /* open occlusion query (backend counter), or 0 */
    u32 q_attempts, q_draws; /* draws the game issued / the backend counted */
    u32 q_unflushed;         /* reports handed to the backend since its last submit */
    u32 sink_flips;          /* flips decoded from the FIFO (0xE944), in draw order */
    /* The pass the engine is in: a run of draws and clears into one unchanged
     * colour target set and zeta (eng_pass_note). pass_serial is bumped when
     * that set changes; an own-target feedback copy is shared inside one. */
    u64 pass_serial;
    u32 pass_n, pass_targets[RSX_BE_MAX_COLOR_TARGETS];
    u32 pass_zloc, pass_zoff;

    /* staging: decoded texture levels, the constant blocks, the index list */
    u8* tex_staging;
    u32 tex_staging_cap;
    /* The vertex constant block is rsx.constants with its tail rows: handed
     * over from there, not from a copy. */
    u32 vp_cb_gen;           /* rsx.const_gen the tail rows were filled at */
    int vp_cb_valid;
    int vp_cb_bound;         /* the backend's last staged block is this one */
    u8* fp_cb;
    u32 fp_cb_cap;
    u32* indices;
    u32 index_cap;

    rsx_fp_constant_block fp_constants;
} g;

/* The decompilers' HLSL. The VP decompiler builds bodies up to 192 KB. */
static char s_vs_hlsl[256 * 1024];
static char s_ps_hlsl[256 * 1024];

/* The draw accumulator: one BEGIN_END group's batches, references and cuts. */
static struct {
    eng_batch arr[ENG_MAX_BATCHES];
    u32 n_arr;
    eng_batch idx[ENG_MAX_BATCHES];
    u32 n_idx;
    u32 n_packets;

    rsx_vertex_ref* refs;
    u32 n_refs, cap_refs, n_source_refs;
    int refs_remapped;
    rsx_vertex_remap ref_remap;

    u32* cuts;
    u32 n_cuts, cap_cuts;

    u8* verts;
    u64 verts_cap;
    u32 n_verts;
    const u8* out_verts;     /* what the draw uploads: verts, or a cached copy */

    rsx_vertex_layout_plan layout;
    rsx_vertex_fetch_plan fetch_plan;
    int fetch_ok;

    /* INLINE_ARRAY stream for this group, when the vertices came down the
     * FIFO rather than from a vertex array. */
    const u8* inl;
    u32 inl_bytes;
} dc;

/* Counts what changes the surface and zeta tables: a target made, replaced or
 * evicted, a surface's pitch. What a draw found in them last time still holds
 * while this stands still. */
static u32 s_targets_gen = 1;
static inline int eng_slow(void);

/* ---- guest memory -------------------------------------------------------- */

/* rsx_dsp_* locations are RSX_LOCATION_LOCAL = 0 / _MAIN = 1;
 * cellGcmResolveLocated's argument is the opposite sense (1 = local), and
 * getting that backwards resolves every VRAM object through the IO table. */
static rsx_vertex_guest_ptr_fn s_guest_reader;
static void* s_guest_user;

void rsx_draw_engine_set_guest_memory(rsx_vertex_guest_ptr_fn reader, void* user)
{
    s_guest_reader = reader;
    s_guest_user = user;
}

static rsx_guest_watch_fn s_guest_watch;
void rsx_draw_engine_set_guest_watch(rsx_guest_watch_fn fn)
{
    s_guest_watch = fn;
}

static const u8* eng_guest_ptr(void* user, u32 location, u32 offset,
                               u32 min_bytes)
{
    (void)user;
    if (!min_bytes || min_bytes > (256u << 20)) return NULL;
    if (s_guest_reader) return s_guest_reader(s_guest_user, location, offset, min_bytes);
    if (!vm_base) return NULL;
    const u32 ea = cellGcmResolveLocated(location == RSX_LOCATION_LOCAL, offset);
    if (!ea) return NULL;
    if (ppu_vm_size && (u64)ea + min_bytes > ppu_vm_size) return NULL;
    if (g_rsx_capture_on) rsx_capture_read(location, offset, min_bytes);
    return vm_base + ea;
}

/* tools/rsx_replay: start from a captured register file, transform program
 * and constants, as rsx_dispatch_seed_* lay them in. */
void rsx_draw_engine_seed_state(const u32* regs, u32 nregs, const u32* vp, u32 nvp,
                                const u32* constants, u32 nconst_words)
{
    if (regs) rsx_dispatch_seed_registers(&g.rsx, regs, nregs);
    if (vp) rsx_dispatch_seed_transform_program(&g.rsx, vp, nvp);
    if (constants) rsx_dispatch_seed_transform_constants(&g.rsx, constants, nconst_words);
    g.decoded_textures_valid = 0;   /* the texture registers changed under eng_get_texture */
}

/* Guest memory as the engine reaches it, for the tiled range copies (rsx_tiling.h). */
static u8* eng_tiled_ptr(void* user, u32 location, u32 offset, u32 len)
{
    return (u8*)eng_guest_ptr(user, location, offset, len);
}

static const rsx_tiled_mem s_eng_mem = { eng_tiled_ptr, NULL, NULL };

/* Whether [offset, offset + len) touches a tile bound over main memory. */
static int eng_tiled(u32 location, u32 offset, u32 len)
{
    rsx_tile t;
    return rsx_tiling_find(location, offset, len, &t);
}

static u8* s_detiled;
static u32 s_detiled_cap;

/* Guest bytes as the RSX reads them: through the tiling where a tile bound
 * over main memory covers them, as they lie elsewhere. The result lasts
 * until the next call. */
static const u8* eng_guest_linear(u32 location, u32 offset, u32 len)
{
    const u8* raw = eng_guest_ptr(NULL, location, offset, len);
    if (!raw || !eng_tiled(location, offset, len)) return raw;
    if (s_detiled_cap < len) {
        u8* n = (u8*)realloc(s_detiled, len);
        if (!n) return NULL;
        s_detiled = n;
        s_detiled_cap = len;
    }
    rsx_tiled_read(&s_eng_mem, location, offset, s_detiled, len);
    return s_detiled;
}

/* Detiled copies the vertex, index and program fetches of one draw read
 * (eng_fetch_ptr). The fetch plan keeps pointers into them for the whole
 * draw, so a chunk never moves; all are reused from the next draw on. */
#define ENG_ARENA_CHUNK (1u << 20)
typedef struct eng_arena_chunk {
    struct eng_arena_chunk* next;
    u32 cap, used;
    u8 data[];
} eng_arena_chunk;
static eng_arena_chunk* s_arena;

static u8* eng_arena_alloc(u32 bytes)
{
    bytes = (bytes + 15u) & ~15u;
    for (eng_arena_chunk* c = s_arena; c; c = c->next)
        if (c->cap - c->used >= bytes) {
            u8* p = c->data + c->used;
            c->used += bytes;
            return p;
        }
    const u32 cap = bytes > ENG_ARENA_CHUNK ? bytes : ENG_ARENA_CHUNK;
    eng_arena_chunk* c = (eng_arena_chunk*)malloc(sizeof(*c) + cap);
    if (!c) return NULL;
    c->next = s_arena;
    c->cap = cap;
    c->used = bytes;
    s_arena = c;
    return c->data;
}

static void eng_arena_reset(void)
{
    for (eng_arena_chunk* c = s_arena; c; c = c->next) c->used = 0;
}

/* [offset, offset + len) read through the tiling into the arena; what
 * guest memory does not back reads as zero. */
static const u8* eng_fetch_detiled(u32 location, u32 offset, u32 len)
{
    if ((u64)offset + len > 0x100000000ull) len = (u32)(0x100000000ull - offset);
    u8* p = len ? eng_arena_alloc(len) : NULL;
    if (p) rsx_tiled_read(&s_eng_mem, location, offset, p, len);
    return p;
}

/* eng_guest_ptr for the vertex, index and program fetches: a range that
 * touches a tiled main-memory region comes back detiled, valid until the
 * next draw. */
static const u8* eng_fetch_ptr(void* user, u32 location, u32 offset, u32 min_bytes)
{
    const u8* raw = eng_guest_ptr(user, location, offset, min_bytes);
    if (!raw || !eng_tiled(location, offset, min_bytes)) return raw;
    return eng_fetch_detiled(location, offset, min_bytes);
}

static u64 eng_fnv1a(const void* data, u32 n, u64 hash)
{
    const u8* p = (const u8*)data;
    for (u32 i = 0; i < n; i++) { hash ^= p[i]; hash *= 1099511628211ull; }
    return hash;
}

/* ---- render state -------------------------------------------------------- */

/* PS3RECOMP_ENG_DEPTH_CLAMP=0: always clip at the near and far planes, as
 * before SET_ZMIN_MAX_CONTROL was honoured. */
static int eng_depth_clamp_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("PS3RECOMP_ENG_DEPTH_CLAMP");
        on = !(e && *e && atoi(e) == 0);
    }
    return on;
}

void rsx_draw_engine_decode_render_state(const rsx_dispatch* rsx,
                                         rsx_be_render_state* rs)
{
    memset(rs, 0, sizeof(*rs));
    rs->alpha_test_enable = rsx_dsp_reg(rsx, M_ALPHA_TEST_ENABLE) & 1;
    rs->alpha_func   = rsx_dsp_reg(rsx, M_ALPHA_FUNC);
    rs->alpha_ref_raw = rsx_dsp_reg(rsx, M_ALPHA_REF);
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(rsx, &sf);
    rs->alpha_ref_format = sf.color_format;
    rs->rt_fp16 = sf.color_format == RSX_SURFACE_FMT_F_W16Z16Y16X16;
    rs->blend_enable = rsx_dsp_reg(rsx, M_BLEND_ENABLE) & 1;
    const u32 sfac = rsx_dsp_reg(rsx, M_BLEND_SFACTOR);
    const u32 dfac = rsx_dsp_reg(rsx, M_BLEND_DFACTOR);
    const u32 eq   = rsx_dsp_reg(rsx, M_BLEND_EQUATION);
    rs->sf_rgb = sfac & 0xFFFF; rs->sf_a = sfac >> 16;
    rs->df_rgb = dfac & 0xFFFF; rs->df_a = dfac >> 16;
    rs->eq_rgb = eq & 0xFFFF;   rs->eq_a = eq >> 16;
    rs->depth_test  = rsx_dsp_reg(rsx, M_DEPTH_TEST_ENABLE) & 1;
    rs->depth_write = rsx_dsp_reg(rsx, M_DEPTH_WRITE) & 1;
    rs->depth_func  = rsx_dsp_reg(rsx, M_DEPTH_FUNC);
    rs->cull_enable = rsx_dsp_reg(rsx, 0x183C) & 1;
    rs->cull_face   = rsx_dsp_reg(rsx, 0x1830);
    rs->front_face  = rsx_dsp_reg(rsx, 0x1834);
    /* The RAW register: a game-written 0 is a real "write no colour channel"
     * (a depth-prime pass), and rsx_dispatch_init seeds the nv40 reset value
     * so never-written reads as all-on. */
    rs->color_mask  = rsx_dsp_reg(rsx, M_COLOR_MASK);
    rs->color_mask_mrt = rsx_dsp_reg(rsx, 0x0370) & 0xFFF0u;
    rs->blend_mrt      = rsx_dsp_reg(rsx, 0x036C) & 0xEu;
    rs->stencil_enable    = rsx_dsp_reg(rsx, M_STENCIL_TEST_ENABLE) & 1;
    rs->stencil_two_sided = rsx_dsp_reg(rsx, M_TWO_SIDED_STENCIL) & 1;
    rs->s_func       = rsx_dsp_reg(rsx, M_STENCIL_FUNC);
    rs->s_func_mask  = rsx_dsp_reg(rsx, M_STENCIL_FUNC_MASK) & 0xFF;
    rs->s_write_mask = rsx_dsp_reg(rsx, M_STENCIL_MASK) & 0xFF;
    rs->s_fail       = rsx_dsp_reg(rsx, M_STENCIL_OP_FAIL);
    rs->s_zfail      = rsx_dsp_reg(rsx, M_STENCIL_OP_ZFAIL);
    rs->s_zpass      = rsx_dsp_reg(rsx, M_STENCIL_OP_ZPASS);
    rs->bs_func      = rsx_dsp_reg(rsx, M_BACK_STENCIL_FUNC);
    rs->bs_fail      = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_FAIL);
    rs->bs_zfail     = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_ZFAIL);
    rs->bs_zpass     = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_ZPASS);
    /* Pipeline state for a backend with a depth-bounds test of its own; the
     * draw clears it for one without (sink_end). */
    rs->depth_bounds_test = rsx_dsp_reg(rsx, M_DEPTH_BOUNDS_ENABLE) & 1;
    /* SET_ZMIN_MAX_CONTROL (cellGcmSetZMinMaxControl): bits 0-3 clip at the
     * near and far planes, 4-7 clamp the depth, 8-11 clip ignoring W; reset
     * value 1 (rsx_dispatch_init). As RPCS3's Vulkan renderer: clamp when the
     * clamp is on or near/far clipping is off. Shadow-map passes draw their
     * casters this way ("pancaking"): a caster between the light and the
     * cascade's near plane lands on depth 0 instead of being cut away, so
     * clipped, the shadows of tall objects vanish from the near cascade. */
    {
        const u32 z = rsx_dsp_reg(rsx, M_ZMIN_MAX_CONTROL);
        rs->depth_clamp = eng_depth_clamp_on() && ((z & 0xF0u) != 0 || (z & 0x0Fu) == 0);
    }
    /* RSX_FORCE=<list>: experiment overrides. "nostencil" disables the
     * stencil test, "alpharef0" zeroes the alpha-test reference, "noalpha"
     * disables the alpha test. */
    { static int f = -1, ns = 0, ar = 0, na = 0;
      if (f < 0) { const char* e = getenv("RSX_FORCE"); f = e ? 1 : 0;
          if (e) { ns = strstr(e, "nostencil") != NULL; ar = strstr(e, "alpharef0") != NULL; na = strstr(e, "noalpha") != NULL; } }
      if (f) { if (ns) rs->stencil_enable = 0; if (ar) rs->alpha_ref_raw = 0; if (na) rs->alpha_test_enable = 0; } }
}

/* The draw's render state: the last draw's while the registers it is decoded
 * from are the same. The depth-bounds test where the backend has one; for one
 * without it the draw is drawn unbounded, and is no other pipeline for it.
 * `id` numbers the state without its alpha reference, which is no part of a
 * pipeline; 0 when there is no room for another. */
static u32 eng_render_state_id(const rsx_be_render_state* rs);
static int eng_render_states_kept(void);
static const rsx_be_render_state* eng_draw_render_state(u32* id)
{
    enum { FIRST = M_ALPHA_TEST_ENABLE >> 2, WORDS = ((M_DEPTH_BOUNDS_ENABLE - M_ALPHA_TEST_ENABLE) >> 2) + 1 };
    static struct { int valid; u32 block[WORDS], depth[3], cull[4], zctl, surface; const rsx_draw_backend* be;
                    u32 id; rsx_be_render_state rs; } last;
    const u32* r = g.rsx.regs;
    if (last.valid && last.be == g.be && last.id && eng_render_states_kept() && !eng_slow() &&
        !memcmp(last.block, r + FIRST, sizeof last.block) &&
        !memcmp(last.depth, r + (M_DEPTH_FUNC >> 2), sizeof last.depth) &&
        !memcmp(last.cull, r + (0x1830u >> 2), sizeof last.cull) &&
        last.zctl == r[M_ZMIN_MAX_CONTROL >> 2] && last.surface == r[0x0208u >> 2]) {
        *id = last.id;
        return &last.rs;
    }
    memcpy(last.block, r + FIRST, sizeof last.block);
    memcpy(last.depth, r + (M_DEPTH_FUNC >> 2), sizeof last.depth);
    memcpy(last.cull, r + (0x1830u >> 2), sizeof last.cull);
    last.zctl = r[M_ZMIN_MAX_CONTROL >> 2];
    last.surface = r[0x0208u >> 2];
    last.be = g.be;
    last.valid = 1;
    rsx_draw_engine_decode_render_state(&g.rsx, &last.rs);
    if (!g.be->set_depth_bounds) last.rs.depth_bounds_test = 0;
    *id = last.id = eng_render_state_id(&last.rs);
    return &last.rs;
}

u64 rsx_draw_engine_hash_render_state(const rsx_be_render_state* rs, u64 hash)
{
#define ENG_HASH_FIELD(name) hash = eng_fnv1a(&rs->name, sizeof(rs->name), hash)
    /* The alpha REFERENCE is deliberately absent: it lives in the fragment
     * constant block, so a title animating a fade must not compile a new
     * pipeline per frame. Enable and compare mode still select a variant.
     * Every field is listed by name so struct padding can never be identity
     * (rsx_live_draw.c:3151-3185). */
    ENG_HASH_FIELD(alpha_test_enable);
    ENG_HASH_FIELD(alpha_func);
    ENG_HASH_FIELD(blend_enable);
    ENG_HASH_FIELD(sf_rgb);
    ENG_HASH_FIELD(df_rgb);
    ENG_HASH_FIELD(sf_a);
    ENG_HASH_FIELD(df_a);
    ENG_HASH_FIELD(eq_rgb);
    ENG_HASH_FIELD(eq_a);
    ENG_HASH_FIELD(depth_test);
    ENG_HASH_FIELD(depth_write);
    ENG_HASH_FIELD(depth_func);
    ENG_HASH_FIELD(cull_enable);
    ENG_HASH_FIELD(cull_face);
    ENG_HASH_FIELD(front_face);
    ENG_HASH_FIELD(color_mask);
    ENG_HASH_FIELD(color_mask_mrt);
    ENG_HASH_FIELD(blend_mrt);
    ENG_HASH_FIELD(rt_fp16);
    ENG_HASH_FIELD(stencil_enable);
    ENG_HASH_FIELD(stencil_two_sided);
    ENG_HASH_FIELD(s_func);
    ENG_HASH_FIELD(s_func_mask);
    ENG_HASH_FIELD(s_write_mask);
    ENG_HASH_FIELD(s_fail);
    ENG_HASH_FIELD(s_zfail);
    ENG_HASH_FIELD(s_zpass);
    ENG_HASH_FIELD(bs_func);
    ENG_HASH_FIELD(bs_fail);
    ENG_HASH_FIELD(bs_zfail);
    ENG_HASH_FIELD(bs_zpass);
    /* Each only when set, so a pipeline with neither keeps the key it had
     * before they were decoded (the guest pipeline list names pipelines by
     * key). The tags keep the two apart. */
    if (rs->depth_bounds_test) {
        static const u32 tag = 0x54424444u;   /* "DDBT" */
        hash = eng_fnv1a(&tag, sizeof tag, hash);
        ENG_HASH_FIELD(depth_bounds_test);
    }
    if (rs->depth_clamp) {
        static const u32 tag = 0x504D4C43u;   /* "CLMP" */
        hash = eng_fnv1a(&tag, sizeof tag, hash);
        ENG_HASH_FIELD(depth_clamp);
    }
#undef ENG_HASH_FIELD
    return hash;
}

/* ---- topology expansion -------------------------------------------------- */

/* Every expansion is bounded by the restart cuts, so a strip that the guest
 * broke with the sentinel index gets no connecting triangle across the break.
 * Missing that decode is what upstream's aa7fb63 records as "the exploded
 * spiky mesh that occluded the scene". */
u32 rsx_draw_engine_topology_index_count(u32 primitive, u32 source_refs,
                                         const u32* cuts, u32 cut_count)
{
    const u32 segments = cut_count + 1;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES:
        return source_refs - source_refs % 3u;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON: {
        u32 total = 0;
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            (void)begin;
            if (count >= 3) total += (count - 2) * 3;
        }
        return total;
    }
    case RSX_PRIMITIVE_QUAD_STRIP: {
        /* Two vertices per quad after the first pair, so a segment of n
         * carries (n - 2) / 2 quads and an odd trailing vertex is dropped. */
        u32 total = 0;
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            (void)begin;
            if (count >= 4) total += ((count - 2u) / 2u) * 6u;
        }
        return total;
    }
    case RSX_PRIMITIVE_QUADS:
        return (source_refs / 4u) * 6u;
    default:
        return 0;
    }
}

static u32 eng_topology_vertex(const u32* occurrence_to_unique, u32 occurrence)
{
    return occurrence_to_unique ? occurrence_to_unique[occurrence] : occurrence;
}

void rsx_draw_engine_write_topology_indices(u32 primitive, u32 source_refs,
                                            const u32* cuts, u32 cut_count,
                                            const u32* occurrence_to_unique,
                                            u32* indices)
{
    u32 write = 0;
    const u32 segments = cut_count + 1;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES: {
        const u32 count = source_refs - source_refs % 3u;
        for (u32 o = 0; o < count; o++)
            indices[write++] = eng_topology_vertex(occurrence_to_unique, o);
        break;
    }
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 3) continue;
            /* Odd triangles swap their first two vertices, so the whole strip
             * keeps one winding. */
            for (u32 i = 0; i + 2 < count; i++) {
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + (i & 1u));
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + 1u - (i & 1u));
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + 2u);
            }
        }
        break;
    /* A polygon is a convex fan around its own first vertex, which is what
     * both of this tree's other renderers make of one. */
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 3) continue;
            for (u32 i = 1; i + 1 < count; i++) {
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + i);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + i + 1u);
            }
        }
        break;
    case RSX_PRIMITIVE_QUAD_STRIP:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 4) continue;
            /* Every quad is split along the diagonal between the two pairs,
             * so each one keeps the strip's winding without alternating the
             * way a triangle strip has to; a cut simply starts the pairing
             * again from the segment's own first vertex. This is the
             * expansion the vtable path's emit_vertices performs. */
            for (u32 q = 0; q + 3 < count; q += 2) {
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 1u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 2u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 1u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 3u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 2u);
            }
        }
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 q = 0; q < source_refs / 4u; q++) {
            const u32 base = q * 4u;
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 1u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 2u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 2u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 3u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base);
        }
        break;
    default:
        break;
    }
}

/* Does this primitive become an indexed triangle list, and is the index buffer
 * needed at all? rsx_vertex_topology_plan answers that for the reference
 * engine, whose own expansion stops at quads. Quad strips and polygons are
 * this engine's, so their two cases are decided here rather than in the
 * shared helper, which the vendored rsx_live_draw.c also calls. */
static int eng_topology_rebuild(u32 primitive, int refs_remapped, int* indexed)
{
    if (primitive == RSX_PRIMITIVE_QUAD_STRIP ||
        primitive == RSX_PRIMITIVE_POLYGON) {
        (void)refs_remapped;
        *indexed = 1;
        return 1;
    }
    return rsx_vertex_topology_plan(primitive, refs_remapped, indexed);
}

/* ---- surfaces ------------------------------------------------------------ */

static rsx_be_format eng_surface_format(u32 color_format)
{
    switch (color_format & 0x1Fu) {
    case RSX_SURFACE_FMT_F_W16Z16Y16X16: return RSX_BE_FMT_R16G16B16A16F;
    case 0x0C: return RSX_BE_FMT_R32G32B32A32F;
    case 0x0D: return RSX_BE_FMT_R32F;
    default:   return RSX_BE_FMT_R8G8B8A8;
    }
}

/* Decode the guest's own bytes behind a colour surface into host R,G,B,A rows
 * so a freshly created target starts with what the title CPU-initialised it
 * to. Returns the staging pointer, or NULL when the bytes are unreadable or
 * the format is not one the decoder handles. */
static const void* eng_surface_seed(u32 location, u32 offset, u32 w, u32 h,
                                    rsx_be_format fmt, u32* out_row_bytes)
{
    *out_row_bytes = 0;
    if (fmt != RSX_BE_FMT_R8G8B8A8) return NULL;
    /* Only a surface in IO-mapped MAIN memory is seeded. RSX local memory is
     * reserved and not backed by this tree's guest VM -- runtime/memory/vm.h
     * maps the whole space PROT_NONE and commits main memory and the stacks,
     * leaving a runner to commit what its own title needs -- so reading a VRAM
     * surface's backing would fault long before it could help. Both halves are
     * checked: the DMA context says which space the offset is in, and the IO
     * table says the page is really mapped. */
    if (location != RSX_LOCATION_MAIN ||
        (!s_guest_reader && !cellGcmResolveIO(offset))) return NULL;
    rsx_tex_layout tl;
    /* A8R8G8B8 with the LN bit: a surface is linear, never swizzled. */
    rsx_texture_layout(0x85u | 0x20u, w, h, &tl);
    if (!tl.face_bytes || !tl.dst_row_bytes) return NULL;
    const u8* src = eng_guest_linear(location, offset, tl.face_bytes);
    if (!src) return NULL;
    const u32 bytes = tl.dst_row_bytes * tl.rows;
    if (g.tex_staging_cap < bytes) {
        u8* n = (u8*)realloc(g.tex_staging, bytes);
        if (!n) return NULL;
        g.tex_staging = n;
        g.tex_staging_cap = bytes;
    }
    rsx_texture_decode(g.tex_staging, tl.dst_row_bytes, src, w, h, &tl,
                       rsx_texture_argb_is_rgba());
    *out_row_bytes = tl.dst_row_bytes;
    return g.tex_staging;
}

/* The surface and zeta tables keep every target a title has rendered to, and
 * nothing used to take an entry out. A title that runs through enough scenes
 * fills both 64-entry tables, and a target created after that got no slot: a
 * shadow map was rendered nowhere and read back as zeros from guest memory, so
 * every shadow it casts was lost. A full table now gives up the entry used
 * longest ago, if that was before the previous frame; anything this frame or
 * the last one used stays, and with nothing older the table is too small for
 * the frame and the caller gets no slot, as before. What an evicted target
 * held and guest memory never got is gone, as it is for any address the
 * engine never saw. Returns the slot, or ENG_INVALID. */
#define ENG_EVICT_MIN_AGE 2u
static u32 eng_oldest_slot(const char* what, const u32* last_use, size_t stride, u32 n, u32 keep)
{
    u32 best = ENG_INVALID, best_use = 0;
    for (u32 i = 0; i < n; i++) {
        const u32 use = *(const u32*)((const u8*)last_use + i * stride);
        if (i == keep || g.frames - use < ENG_EVICT_MIN_AGE) continue;
        if (best == ENG_INVALID || use < best_use) { best = i; best_use = use; }
    }
    static u32 evict_logs = 0, full_logs = 0;
    if (best != ENG_INVALID ? PS3_LOG_FIRST(evict_logs, 4) : PS3_LOG_FIRST(full_logs, 8))
        fprintf(stderr, "[rsx engine] %s table full: %s\n", what,
                best == ENG_INVALID ? "every entry was used this frame or the last, none evicted"
                                    : "evicting the least recently used");
    return best;
}

/* PS3RECOMP_RSX_TARGET_CHURN=1 (diagnostic, off by default; read at engine
 * init): count colour and depth target creations per guest address,
 * aggregated by transition (kind, location, offset, old format and size ->
 * new format and size; a first creation at an address shows "new"), and
 * print the busiest twelve with per-second rates every two seconds and once
 * more at shutdown. A title that re-creates the same target every frame
 * shows up here as a steady rate. Numbers only. */
#define ENG_CHURN_ROWS 256u
#define ENG_CHURN_NONE 0xFFFFFFFFu
typedef struct {
    u32 kind, location, offset, ofmt, ow, oh, nfmt, nw, nh;
    unsigned long long n;
} eng_churn_row;
static int s_churn_on;
static eng_churn_row s_churn[ENG_CHURN_ROWS];
static unsigned long long s_churn_creates, s_churn_releases, s_churn_flips, s_churn_t0;

static unsigned long long eng_churn_now_ns(void)
{
    struct timespec ts;
#if defined(_WIN32)
    timespec_get(&ts, TIME_UTC);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

static void eng_churn_reset(unsigned long long now)
{
    memset(s_churn, 0, sizeof s_churn);
    s_churn_creates = s_churn_releases = s_churn_flips = 0;
    s_churn_t0 = now;
}

/* Prints and resets when two seconds have passed, or always when `final`. */
static void eng_churn_report(int final)
{
    if (!s_churn_on) return;
    const unsigned long long now = eng_churn_now_ns();
    if (!final && now - s_churn_t0 < 2000000000ull) return;
    if (final && !s_churn_creates && !s_churn_flips) return;
    double secs = (double)(now - s_churn_t0) / 1e9;
    if (secs < 1e-3) secs = 1e-3;
    fprintf(stderr, "[target churn] %.1f s: engine flips=%llu creates=%llu (%.1f/s) releases=%llu (%.1f/s)\n",
            secs, s_churn_flips, s_churn_creates, (double)s_churn_creates / secs,
            s_churn_releases, (double)s_churn_releases / secs);
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (u32 i = 0; i < ENG_CHURN_ROWS; i++)
            if (s_churn[i].n && (best < 0 || s_churn[i].n > s_churn[best].n)) best = (int)i;
        if (best < 0) break;
        const eng_churn_row* r = &s_churn[best];
        if (r->ofmt == ENG_CHURN_NONE)
            fprintf(stderr, "[target churn]   %s %u:0x%08X new -> fmt %u %ux%u: %llu (%.1f/s)\n",
                    r->kind ? "depth" : "color", r->location, r->offset,
                    r->nfmt, r->nw, r->nh, r->n, (double)r->n / secs);
        else
            fprintf(stderr, "[target churn]   %s %u:0x%08X fmt %u %ux%u -> fmt %u %ux%u: %llu (%.1f/s)\n",
                    r->kind ? "depth" : "color", r->location, r->offset,
                    r->ofmt, r->ow, r->oh, r->nfmt, r->nw, r->nh, r->n, (double)r->n / secs);
        s_churn[best].n = 0;
    }
    eng_churn_reset(now);
}

/* A target was created at (location, offset). `ofmt` is ENG_CHURN_NONE when
 * no target of this address was replaced; `released` when an old target
 * (of this or an evicted address) was released for it. */
static void eng_churn_note(u32 kind, u32 location, u32 offset, u32 ofmt, u32 ow, u32 oh,
                           u32 nfmt, u32 nw, u32 nh, int released)
{
    if (!s_churn_on) return;
    eng_churn_report(0);   /* on time, whether or not flips reach the engine */
    s_churn_creates++;
    if (released) s_churn_releases++;
    for (u32 i = 0; i < ENG_CHURN_ROWS; i++) {
        eng_churn_row* r = &s_churn[i];
        if (!r->n) {
            *r = (eng_churn_row){kind, location, offset, ofmt, ow, oh, nfmt, nw, nh, 1};
            return;
        }
        if (r->kind == kind && r->location == location && r->offset == offset &&
            r->ofmt == ofmt && r->ow == ow && r->oh == oh &&
            r->nfmt == nfmt && r->nw == nw && r->nh == nh) { r->n++; return; }
    }
    /* Table full: the totals above still count it. */
}

/* The colour target for this (location, offset), created or reallocated when
 * the size or format moved. Returns a slot index, or ENG_INVALID.
 * rsx_live_draw.c's surface_get (2605-2690).
 *
 * A smaller clip on the same rows is the same memory, not a new surface: with
 * the same format and pitch, RSX draws into the top-left of what is already
 * there. God of War: Ascension renders its scene into a 1280x720 target, then
 * runs a 640x360 pass at the same address and pitch and copies the full
 * 1280x720 out for its SPU anti-aliasing; recreating the target at 640x360
 * lost the scene and left that quarter of the frame black. */
static u32 eng_surface_get(u32 location, u32 offset, u32 want_w, u32 want_h,
                          rsx_be_format want_fmt, u32 pitch)
{
    if (!want_w) want_w = g.width;
    if (!want_h) want_h = g.height;

    u32 slot = ENG_MAX_SURFACES;
    for (u32 i = 0; i < g.n_surfaces; i++)
        if (g.surfaces[i].location == location && g.surfaces[i].offset == offset) {
            const eng_surface* s = &g.surfaces[i];
            if (s->fmt == want_fmt &&
                ((s->w == want_w && s->h == want_h) ||
                 (pitch && s->pitch == pitch && s->w >= want_w && s->h >= want_h))) {
                g.surfaces[i].last_use = g.frames;
                return i;
            }
            slot = i;
            break;
        }

    /* Never destroy a usable render target because one malformed command
     * decoded a guest pointer as clip dimensions. */
    if (want_w > ENG_MAX_SURFACE_DIM || want_h > ENG_MAX_SURFACE_DIM) {
        static u32 logs = 0;
        if (PS3_LOG_FIRST(logs, 8))
            fprintf(stderr, "[rsx engine] rejected implausible surface 0x%X %ux%u;"
                            " keeping the %s target\n", offset, want_w, want_h,
                    slot < ENG_MAX_SURFACES ? "existing" : "absent");
        return slot < ENG_MAX_SURFACES ? slot : ENG_INVALID;
    }
    int evicted = 0;
    if (slot == ENG_MAX_SURFACES) {
        if (g.n_surfaces < ENG_MAX_SURFACES) {
            slot = g.n_surfaces;
        } else {
            slot = eng_oldest_slot("surface", &g.surfaces[0].last_use, sizeof(eng_surface),
                                   g.n_surfaces, g.last_present_surface);
            if (slot == ENG_INVALID) return ENG_INVALID;
            evicted = 1;
        }
    }

    u32 seed_row = 0;
    const void* seed = eng_surface_seed(location, offset, want_w, want_h,
                                        want_fmt, &seed_row);
    const u32 handle = g.be->color_target_create(g.be->user, want_fmt,
                                                 want_w, want_h, seed, seed_row);
    if (!handle)
        return (!evicted && slot < g.n_surfaces && g.surfaces[slot].handle) ? slot : ENG_INVALID;

    eng_surface* s = &g.surfaces[slot];
    if (s_churn_on) {
        const int same = slot < g.n_surfaces && s->handle &&
                         s->location == location && s->offset == offset;
        eng_churn_note(0, location, offset, same ? (u32)s->fmt : ENG_CHURN_NONE,
                       same ? s->w : 0, same ? s->h : 0, (u32)want_fmt, want_w, want_h,
                       slot < g.n_surfaces && s->handle != 0);
    }
    s_targets_gen++;
    s->feedback = 0;        /* the backend's copy was of the old target */
    s->feedback_pass = 0;
    s->feedback_alpha = 0;
    if (s->handle) g.be->color_target_release(g.be->user, s->handle);
    s->location = location; s->offset = offset;
    s->w = want_w; s->h = want_h; s->fmt = want_fmt;
    s->handle = handle;
    s->last_use = g.frames;
    if (slot == g.n_surfaces) g.n_surfaces++;
    { static u32 logs = 0; if (PS3_LOG_FIRST(logs, 16))
        fprintf(stderr, "[rsx engine] surface %u:0x%08X %ux%u fmt %d%s\n",
                location, offset, want_w, want_h, (int)want_fmt,
                seed ? " (seeded from guest memory)" : ""); }
    return slot;
}

/* The colour targets SET_SURFACE_COLOR_TARGET names, as slots into
 * g.surfaces, with A first. One for an ordinary draw; an MRT set adds B, C
 * and D, each created at target A's size and format, which is the rule the
 * vtable path's target_for binds by. Resolution stops at the first member
 * that cannot be created, as that path stops at the first gap. Returns how
 * many were resolved, or 0. */
static u32 eng_current_target_set(u32 slots[RSX_BE_MAX_COLOR_TARGETS])
{
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    /* SET_SURFACE_COLOR_TARGET 2 selects B alone; every other value starts at
     * A, and the MRT selectors add B, C and D on top of it. */
    const u32 sel = (sf.color_target == CELL_GCM_SURFACE_TARGET_1) ? 1u : 0u;
    const rsx_be_format fmt = eng_surface_format(sf.color_format);
    const u32 first = eng_surface_get(sf.color_location[sel], sf.color_offset[sel],
                                      sf.clip_w, sf.clip_h, fmt, sf.color_pitch[sel]);
    if (first == ENG_INVALID) return 0;
    if (g.surfaces[first].pitch != sf.color_pitch[sel]) { g.surfaces[first].pitch = sf.color_pitch[sel]; s_targets_gen++; }
    slots[0] = first;
    u32 n = 1;

    static const u32 mrt_from[3] = {
        CELL_GCM_SURFACE_TARGET_MRT1, CELL_GCM_SURFACE_TARGET_MRT2,
        CELL_GCM_SURFACE_TARGET_MRT3
    };
    for (u32 i = 0; i < 3; i++) {
        if (sf.color_target < mrt_from[i]) break;
        /* At A's size, which may be larger than the clip (see above): the
         * framebuffer takes A's extent, and every attachment must cover it. */
        const u32 slot = eng_surface_get(sf.color_location[i + 1],
                                         sf.color_offset[i + 1],
                                         g.surfaces[first].w, g.surfaces[first].h, fmt,
                                         sf.color_pitch[i + 1]);
        if (slot == ENG_INVALID) break;
        if (g.surfaces[slot].pitch != sf.color_pitch[i + 1]) { g.surfaces[slot].pitch = sf.color_pitch[i + 1]; s_targets_gen++; }
        /* A set naming one buffer twice would attach the same target twice,
         * which no host API allows. */
        int seen = 0;
        for (u32 k = 0; k < n; k++) if (slots[k] == slot) seen = 1;
        if (seen) break;
        slots[n++] = slot;
    }
    return n;
}

/* The draw's targets and, when it asks, its zeta: the last draw's answers
 * while the surface registers they came from and the tables (s_targets_gen)
 * are the same. `sf` is rsx_dsp_get_surface's. */
static u32 eng_draw_targets(const rsx_dsp_surface* sf, u32 slots[RSX_BE_MAX_COLOR_TARGETS])
{
    static struct { u32 gen, n, w, h; rsx_dsp_surface sf; u32 slots[RSX_BE_MAX_COLOR_TARGETS]; } last;
    if (last.n && last.gen == s_targets_gen && last.w == g.width && last.h == g.height &&
        !memcmp(&last.sf, sf, sizeof *sf) && !eng_slow()) {
        for (u32 i = 0; i < last.n; i++) {
            slots[i] = last.slots[i];
            g.surfaces[slots[i]].last_use = g.frames;
        }
        return last.n;
    }
    const u32 n = eng_current_target_set(slots);
    /* A set with a member that could not be made is asked for again. */
    const u32 want = sf->color_target < CELL_GCM_SURFACE_TARGET_MRT1 ? 1u
                   : sf->color_target < CELL_GCM_SURFACE_TARGET_MRT2 ? 2u
                   : sf->color_target < CELL_GCM_SURFACE_TARGET_MRT3 ? 3u : 4u;
    last.n = n == want ? n : 0;
    last.gen = s_targets_gen; last.w = g.width; last.h = g.height;
    last.sf = *sf;
    memcpy(last.slots, slots, n * sizeof(u32));
    return n;
}

static u32 eng_zdepth_get(u32 location, u32 offset, u32 rt_w, u32 rt_h);
static u32 eng_draw_zdepth(const rsx_dsp_surface* sf)
{
    static struct { u32 gen, slot, w, h, location, offset, rt_w, rt_h; } last;
    if (last.gen == s_targets_gen && last.w == g.width && last.h == g.height &&
        last.location == sf->zeta_location && last.offset == sf->zeta_offset &&
        last.rt_w == sf->clip_w && last.rt_h == sf->clip_h && !eng_slow()) {
        g.zdepths[last.slot].last_use = g.frames;
        return last.slot;
    }
    const u32 slot = eng_zdepth_get(sf->zeta_location, sf->zeta_offset, sf->clip_w, sf->clip_h);
    last.gen = slot == ENG_INVALID ? 0 : s_targets_gen;
    last.slot = slot; last.w = g.width; last.h = g.height;
    last.location = sf->zeta_location; last.offset = sf->zeta_offset;
    last.rt_w = sf->clip_w; last.rt_h = sf->clip_h;
    return slot;
}

static u32 eng_current_surface(void)
{
    u32 slots[RSX_BE_MAX_COLOR_TARGETS];
    return eng_current_target_set(slots) ? slots[0] : ENG_INVALID;
}

/* ---- per-zeta depth ------------------------------------------------------ */

/* One depth target per guest zeta address. Sharing a single resource across a
 * title's shadow, scene and post passes cross-contaminates later depth tests;
 * upstream's ef3271b records that as "the black player-character mass". */
static u32 eng_zdepth_get(u32 location, u32 offset, u32 rt_w, u32 rt_h)
{
    /* The attachment must cover the whole canvas: an early pass declaring a
     * smaller clip than the live viewport otherwise gets a target the host
     * API rejects when a later, larger pass binds it. */
    u32 want_w = rt_w > g.width ? rt_w : g.width;
    u32 want_h = rt_h > g.height ? rt_h : g.height;
    if (want_w > ENG_MAX_SURFACE_DIM || want_h > ENG_MAX_SURFACE_DIM)
        return ENG_INVALID;

    u32 slot = ENG_MAX_ZDEPTHS;
    for (u32 i = 0; i < g.n_zdepths; i++) {
        eng_zdepth* z = &g.zdepths[i];
        if (z->location == location && z->offset == offset) {
            if (z->w >= want_w && z->h >= want_h) { z->last_use = g.frames; return i; }
            slot = i;
            if (want_w < z->w) want_w = z->w;
            if (want_h < z->h) want_h = z->h;
            break;
        }
    }
    int evicted = 0;
    if (slot == ENG_MAX_ZDEPTHS) {
        if (g.n_zdepths < ENG_MAX_ZDEPTHS) {
            slot = g.n_zdepths;
        } else {
            slot = eng_oldest_slot("zeta", &g.zdepths[0].last_use, sizeof(eng_zdepth),
                                   g.n_zdepths, ENG_INVALID);
            if (slot == ENG_INVALID) return ENG_INVALID;
            evicted = 1;
        }
    }

    const u32 handle = g.be->depth_target_create(g.be->user, want_w, want_h);
    if (!handle)
        return (!evicted && slot < g.n_zdepths && g.zdepths[slot].handle) ? slot : ENG_INVALID;

    eng_zdepth* z = &g.zdepths[slot];
    if (s_churn_on) {
        const int same = slot < g.n_zdepths && z->handle &&
                         z->location == location && z->offset == offset;
        eng_churn_note(1, location, offset, same ? 0u : ENG_CHURN_NONE,
                       same ? z->w : 0, same ? z->h : 0, 0u, want_w, want_h,
                       slot < g.n_zdepths && z->handle != 0);
    }
    s_targets_gen++;
    if (z->handle) g.be->depth_target_release(g.be->user, z->handle);
    if (z->snapshot && g.be->texture_release) g.be->texture_release(g.be->user, z->snapshot);
    if (z->packed && g.be->texture_release) g.be->texture_release(g.be->user, z->packed);
    z->packed = 0; z->packed_valid = 0;
    z->location = location; z->offset = offset;
    z->w = want_w; z->h = want_h;
    z->handle = handle;
    z->snapshot = 0;
    z->cleared = 0;
    z->had_write = 0;
    z->snapshot_valid = 0;
    z->last_use = g.frames;
    if (slot == g.n_zdepths) g.n_zdepths++;
    return slot;
}

/* A depth target read back as a texture, but only once the pass has executed
 * a depth-WRITING draw: a write-enable bit alone does not prove the pass
 * produced a usable depth map, and a clear-only zeta falls through to guest
 * memory instead (rsx_live_draw.c:6016-6018, 6265-6269). */
/* A depth target is allocated at least as large as the screen
 * (eng_zdepth_get), so a 512x512 shadow map lives in the top-left corner of a
 * 1280x720 texture. A copy for sampling must be the size the title's texture
 * unit declares -- the region it addresses with 0..1 coordinates -- or every
 * lookup lands in the wrong texels: Drakengard 3's character shadow
 * projection read its 512x512 map as if it were 1280x720 and found nothing,
 * so no character cast a shadow. The copy is cropped texel for texel. */
static void eng_zdepth_copy_size(const eng_zdepth* z, u32 tw, u32 th, u32* w, u32* h)
{
    *w = (tw && tw < z->w) ? tw : z->w;
    *h = (th && th < z->h) ? th : z->h;
}

static u32 eng_zdepth_snapshot(u32 slot, u32 tw, u32 th)
{
    eng_zdepth* z = &g.zdepths[slot];
    if (!z->handle || !z->had_write) return 0;
    u32 cw, ch; eng_zdepth_copy_size(z, tw, th, &cw, &ch);
    if (z->snapshot_valid && z->snapshot && z->snap_w == cw && z->snap_h == ch) return z->snapshot;
    if (!g.be->depth_snapshot) return 0;
    const u32 tex = g.be->depth_snapshot(g.be->user, z->handle, cw, ch);
    /* The previous image of this zeta is stale (a clear invalidated it), so
     * it is handed back. It never was: every shadow-map
     * clear leaked one backend texture -- a frame's worth of them per frame --
     * until the backend's 4096-entry object table filled, a few minutes into
     * play, and from then on EVERY new texture failed to create. In
     * Drakengard 3 that is the in-game cutscene sampling three missing video
     * planes (solid green), and the player's body vanishing for good once its
     * textures were next re-uploaded. Draws already recorded against the old
     * snapshot keep it: the backend retires the handle and recycles it only
     * after the frame is encoded. A backend that keeps one texture per depth
     * target hands the same handle back, refilled: that one stays. */
    if (z->snapshot && z->snapshot != tex && g.be->texture_release)
        g.be->texture_release(g.be->user, z->snapshot);
    z->snapshot = tex;
    if (!tex) return 0;
    z->snapshot_valid = 1;
    z->snap_w = cw; z->snap_h = ch;
    return tex;
}

static u32 eng_zdepth_packed(u32 slot, u32 tw, u32 th)
{
    eng_zdepth* z = &g.zdepths[slot];
    if (!z->handle || !z->had_write) return 0;
    u32 cw, ch; eng_zdepth_copy_size(z, tw, th, &cw, &ch);
    if (z->packed_valid && z->packed && z->packed_w == cw && z->packed_h == ch) return z->packed;
    if (!g.be->depth_snapshot_rgba8) return 0;
    const u32 tex = g.be->depth_snapshot_rgba8(g.be->user, z->handle, cw, ch);
    if (z->packed && z->packed != tex && g.be->texture_release)
        g.be->texture_release(g.be->user, z->packed);
    z->packed = tex;
    if (!tex) return 0;
    z->packed_valid = 1;
    z->packed_w = cw; z->packed_h = ch;
    return tex;
}

/* ---- textures ------------------------------------------------------------ */

static rsx_be_format eng_texfmt(rsx_texfmt f)
{
    switch (f) {
    case RSX_TEXFMT_R8:              return RSX_BE_FMT_R8;
    case RSX_TEXFMT_R8G8:            return RSX_BE_FMT_R8G8;
    case RSX_TEXFMT_R8G8B8A8:        return RSX_BE_FMT_R8G8B8A8;
    case RSX_TEXFMT_BC1:             return RSX_BE_FMT_BC1;
    case RSX_TEXFMT_BC2:             return RSX_BE_FMT_BC2;
    case RSX_TEXFMT_BC3:             return RSX_BE_FMT_BC3;
    case RSX_TEXFMT_R16:             return RSX_BE_FMT_R16;
    case RSX_TEXFMT_R16G16:          return RSX_BE_FMT_R16G16;
    case RSX_TEXFMT_R16G16F:         return RSX_BE_FMT_R16G16F;
    case RSX_TEXFMT_R16G16B16A16F:   return RSX_BE_FMT_R16G16B16A16F;
    case RSX_TEXFMT_R32F:            return RSX_BE_FMT_R32F;
    case RSX_TEXFMT_R32G32B32A32F:   return RSX_BE_FMT_R32G32B32A32F;
    default:                         return RSX_BE_FMT_R8;
    }
}

/* How many guest bytes a texture occupies: the whole mip chain, times six for
 * a cube map. That is what the content hash has to cover, or a title
 * animating one face or one lower level keeps its stale upload. */
static u32 eng_texture_span(u32 fmt, u32 w, u32 h, u32 levels, u32 pitch, int cube)
{
    if (cube) return rsx_texture_cube_face_stride(fmt, w, h, levels, pitch) * 6u;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!n) return 0;
    return lv[n - 1].offset + lv[n - 1].tl.face_bytes;
}

/* RSX_ENGINE_SLOW=1: the per-draw paths as they were before the indexes,
 * the single fragment-program pass and the per-draw program memo -- for
 * comparing the two in one build (rsx_replay --bench, DOD3_AB). */
int g_rsx_eng_slow = -1;
static inline int eng_slow(void)
{
    if (g_rsx_eng_slow < 0) g_rsx_eng_slow = getenv("RSX_ENGINE_SLOW") ? 1 : 0;
    return g_rsx_eng_slow;
}

static inline u32 eng_tex_key_hash(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                                   u32 pitch, u32 remap, u32 cube, u32 depth)
{
    const u64 a = ((u64)offset << 32) ^ ((u64)location << 28) ^ ((u64)cube << 27) ^
                  ((u64)depth << 8) ^ fmt;
    const u64 b = ((u64)w << 48) ^ ((u64)h << 32) ^ ((u64)pitch << 20) ^ remap;
    u64 x = a * 0x9E3779B97F4A7C15ull ^ b * 0xC2B2AE3D27D4EB4Full;
    x ^= x >> 31;
    return (u32)x;
}

static eng_texture* eng_tex_find(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                                 u32 pitch, u32 remap, u32 cube, u32 depth)
{
    const u32 m = ENG_TEX_INDEX - 1u;
    for (u32 i = eng_tex_key_hash(location, offset, fmt, w, h, pitch, remap, cube, depth) & m;; i = (i + 1u) & m) {
        const u32 v = g.tex_index[i];
        if (!v) return NULL;
        eng_texture* e = &g.textures[v - 1u];
        if (e->location == location && e->offset == offset && e->format == fmt &&
            e->width == w && e->height == h && e->pitch == pitch && e->remap == remap &&
            e->cubemap == cube && e->depth == depth)
            return e;
    }
}

static void eng_tex_index_add(u32 index)
{
    const eng_texture* e = &g.textures[index];
    const u32 m = ENG_TEX_INDEX - 1u;
    u32 i = eng_tex_key_hash(e->location, e->offset, e->format, e->width, e->height,
                             e->pitch, e->remap, e->cubemap, e->depth) & m;
    while (g.tex_index[i]) i = (i + 1u) & m;
    g.tex_index[i] = index + 1u;
}

/* An evicted entry took another key: linear probing has no cheap delete, so
 * the index is rebuilt (only when the cache is full and turning over). */
static void eng_tex_index_rebuild(void)
{
    memset(g.tex_index, 0, sizeof g.tex_index);
    for (u32 i = 0; i < g.n_textures; i++) eng_tex_index_add(i);
}

static inline u32 eng_pipe_key_slot(u64 key)
{
    return (u32)(key ^ (key >> 29) ^ (key >> 47)) & (ENG_PIPE_INDEX - 1u);
}

static eng_pipeline* eng_pipe_find(u64 key)
{
    for (u32 i = eng_pipe_key_slot(key);; i = (i + 1u) & (ENG_PIPE_INDEX - 1u)) {
        const u32 v = g.pipe_index[i];
        if (!v) return NULL;
        if (g.pipelines[v - 1u].key == key) return &g.pipelines[v - 1u];
    }
}

static void eng_pipe_index_add(u32 index)
{
    u32 i = eng_pipe_key_slot(g.pipelines[index].key);
    while (g.pipe_index[i]) i = (i + 1u) & (ENG_PIPE_INDEX - 1u);
    g.pipe_index[i] = index + 1u;
}

/* The units the draw's fragment program samples (below). */
static u32 eng_fp_reads(void);

/* A 3D texture: each level is `depth` slices (halving with the level), one
 * face_bytes each -- consecutive for a linear image, one Morton block for a
 * swizzled one. */
static u32 eng_texture_span_3d(u32 fmt, u32 w, u32 h, u32 depth, u32 levels, u32 pitch)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!n) return 0;
    u32 total = 0, d = depth ? depth : 1u;
    for (u32 m = 0; m < n; m++) { total += lv[m].tl.face_bytes * d; if (d > 1) d >>= 1; }
    return total;
}

/* Slice z of a swizzled 3D level, de-interleaved into row-major rows of
 * w * bpp bytes, so the 2D decode can convert it as a linear image. */
static void eng_deswizzle_3d_slice(u8* dst, const u8* src, u32 w, u32 h, u32 d, u32 z, u32 bpp)
{
    u32 lw = 0, lh = 0, ld = 0;
    while ((1u << lw) < w) lw++;
    while ((1u << lh) < h) lh++;
    while ((1u << ld) < d) ld++;
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++)
            memcpy(dst + ((size_t)y * w + x) * bpp,
                   src + (size_t)rsx_swizzle_offset_3d(x, y, z, lw, lh, ld) * bpp, bpp);
}

/* What eng_texture_slot hashes and watches: the whole volume for a 3D
 * texture, as its cache key carries the depth. */
static u32 eng_texture_slot_span(u32 fmt, u32 w, u32 h, u32 levels, u32 pitch,
                                 int cube, u32 depth)
{
    return depth > 1 ? eng_texture_span_3d(fmt, w, h, depth, levels, pitch)
                     : eng_texture_span(fmt, w, h, levels, pitch, cube);
}

/* Slice z of a block-compressed 3D level in NVIDIA's VTC layout
 * (https://registry.khronos.org/OpenGL/extensions/NV/NV_texture_compression_vtc.txt),
 * into dst in plain S3TC order. Slices go in groups of four, and each 4x4x4
 * block is four consecutive 4x4 blocks, one per layer; the d % 4 slices left
 * over form a last group of 4x4x1, 4x4x2 or 4x4x3 blocks. So block i of slice
 * z is at (4 * floor(z / 4) * blocks + i * n + z % 4) * block_bytes, n the
 * layer count of z's group. For full groups that is the spec's blockIndex; for
 * the last group the spec's formula stores the slices one after another, which
 * contradicts its prose for d % 4 >= 2, and the prose is followed. `blocks` is
 * the blocks in one slice. Only a volume whose width and height are powers of
 * two is stored this way; any other is slice after slice. */
static void eng_unvtc_3d_slice(u8* dst, const u8* src, u32 blocks, u32 d, u32 z, u32 block_bytes)
{
    const u32 group = z & ~3u;
    const u32 n = group + 4 <= d ? 4 : d - group;
    const u8* base = src + (size_t)group * blocks * block_bytes;
    for (u32 i = 0; i < blocks; i++)
        memcpy(dst + (size_t)i * block_bytes,
               base + ((size_t)i * n + (z & 3)) * block_bytes, block_bytes);
}

/* One hash per cached texture per presented frame. FNV-style over the whole
 * span is deliberately cheap: this is a mutation detector, not a content id
 * (rsx_live_draw.c:2002-2026). Eight independent lanes, folded at the end: a
 * single lane is one dependent 64-bit multiply per 8 bytes, latency-bound at a
 * few GB/s, and it was 13% of the draw engine's time in Drakengard 3's battle
 * areas. The lanes run in parallel and cover every byte as before.
 *
 * On ARMv8 with its CRC32 instructions, four CRC32C lanes instead (8 bytes an
 * instruction, three cycles' latency and one a cycle on a Cortex-A57), again
 * over every byte. A 64-bit multiply is one every three cycles there: a
 * Switch, whose texture write watch is off (no faults), hashed every texture
 * it drew every frame, a quarter of its renderer thread's work in play
 * (PS3_SWITCH_PROFILE). The value is only compared within a run. */
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
static u64 eng_bytes_hash(const u8* src, u32 span)
{
    u32 c0 = 0xFFFFFFFFu, c1 = 0x9E3779B9u, c2 = 0x7F4A7C15u, c3 = 0x85EBCA6Bu;
    u32 i = 0;
    for (; i + 32 <= span; i += 32) {
        u64 w[4];
        memcpy(w, src + i, sizeof w);
        c0 = __crc32cd(c0, w[0]);
        c1 = __crc32cd(c1, w[1]);
        c2 = __crc32cd(c2, w[2]);
        c3 = __crc32cd(c3, w[3]);
    }
    for (; i + 8 <= span; i += 8) { u64 w; memcpy(&w, src + i, 8); c0 = __crc32cd(c0, w); }
    for (; i < span; i++) c1 = __crc32cb(c1, src[i]);
    const u64 P = 1099511628211ull;
    u64 hash = (1469598103934665603ull ^ (((u64)c0 << 32) | c1)) * P;
    hash = (hash ^ (((u64)c2 << 32) | c3)) * P;
    return hash ^ span;
}
#else
static u64 eng_bytes_hash(const u8* src, u32 span)
{
    const u64 P = 1099511628211ull;
    u64 h[8];
    for (int k = 0; k < 8; k++) h[k] = 1469598103934665603ull + (u64)k;
    u32 i = 0;
    for (; i + 64 <= span; i += 64) {
        u64 w[8];
        memcpy(w, src + i, sizeof w);
        for (int k = 0; k < 8; k++) h[k] = (h[k] ^ w[k]) * P;
    }
    u64 hash = 1469598103934665603ull;
    for (int k = 0; k < 8; k++) hash = (hash ^ h[k]) * P;
    for (; i < span; i++) { hash ^= src[i]; hash *= P; }
    return hash;
}
#endif
static u64 eng_texture_content_hash(u32 location, u32 offset, u32 span,
                                    int* readable)
{
    /* in tiled main memory, every byte the texture's texels are stored in */
    if (rsx_tiling_active()) rsx_tiling_footprint(location, offset, span, &offset, &span);
    const u8* src = span ? eng_guest_ptr(NULL, location, offset, span) : NULL;
    if (!src) { *readable = 0; return 0; }
    *readable = 1;
    return eng_bytes_hash(src, span);
}

static int eng_staging_reserve(u32 bytes)
{
    if (g.tex_staging_cap >= bytes) return 1;
    u8* n = (u8*)realloc(g.tex_staging, bytes);
    if (!n) return 0;
    g.tex_staging = n;
    g.tex_staging_cap = bytes;
    return 1;
}

/* Decode a guest texture out of guest memory and hand every face and level to
 * the backend. Returns the backend handle, or 0. */
/* What the walker did in the current frame, for the stutter line in
 * eng_present (DOD3_STUTTER_MS). */
static struct { u32 tex; u64 tex_bytes; u32 vc_store; u64 vc_bytes; u32 pipes; double pipe_ms;
                u32 vc_evicts; double vc_evict_ms; u32 vc_evicted; u32 draws; double draw_ms; u32 tex_skipped;
                double tex_ms, tex_create_ms, tex_decode_ms, tex_stage_ms, vc_wrap_ms; } s_fstat;
static double eng_now_ms(void)
{
    struct timespec ts; timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

/* Uploads of an 8-bit texture at least 256 wide: a decoded video's plane
 * (Bink hands the RSX its Y, Cb and Cr that way). A host can tell from the
 * count moving that a movie is playing. */
volatile unsigned g_rsx_video_plane_uploads;

/* The draws of the last frame presented: a few dozen for a menu, a loading
 * screen or a movie, hundreds and up with a scene on screen. */
volatile unsigned g_rsx_frame_draws;

/* rsx_canvas_remap_set (rsx_draw_engine.h): the scale and move for the
 * marked draws, in the target's pixels. */
static volatile float s_canvas_remap[3];
void rsx_canvas_remap_set(u32 mark, float k, float x, float y)
{
    s_canvas_remap[0] = k;
    s_canvas_remap[1] = x;
    s_canvas_remap[2] = y;
    g_rsx_canvas_mark = mark;
}

/* rsx_present_layout (rsx_draw_engine.h). */
static volatile float s_content_aspect, s_screen_aspect, s_window_aspect;
static volatile float s_frame_aspect;   /* the last frame presented: its width over its height */
static unsigned s_frame_draws;   /* the frame's so far */
static int s_frame_video;        /* the frame has drawn a movie's picture */
static int s_last_present_video; /* the last presented frame was a movie's */

/* Cross-thread snapshot of the committed movie crop (seqlock: odd = writer
 * updating, even = stable). Only the RSX thread writes s_movie and
 * s_movie_pub; PPU and encode threads read via eng_movie_snapshot(). */
typedef struct {
    u32 valid;
    u32 x0, y0, x1, y1;     /* float bit-patterns */
} eng_movie_pub;
static u32 s_movie_seq;
static eng_movie_pub s_movie_pub;

static u32 eng_movie_f2u(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static float eng_movie_u2f(u32 u) { float f; memcpy(&f, &u, 4); return f; }

/* A movie's picture in its frame: most of the title's Bink videos are
 * 1280x720 with a 2.37:1 picture in rows 54..593 and baked black bars above
 * and below. The plane upload measures the bars from the decoded Y plane
 * (8-bit, 640 wide and 480 high and up -- Bink's colour planes are 640x360)
 * and keeps the rect for the movie; the present cuts the bars away and fits
 * the picture to the screen's height (the sides crop when it is wider than
 * the screen, or get bars when narrower). */
typedef struct {
    int have;               /* a luma plane's geometry was seen */
    int valid;              /* x0..y1 are the picture's rect, fractions of the plane */
    int fullframe;          /* non-zero once full-frame 16:9 video is confirmed */
    unsigned n;             /* frames the candidate has held */
    u32 w, h;               /* luma plane, pixels */
    u32 top, bot;           /* the crop's bars, rows */
    u32 ctop, cbot;         /* the candidate's bars */
    float x0, y0, x1, y1;
    u32 last_upload;        /* g.frames when the luma plane last uploaded */
    u32 novideo;            /* presents since a frame drew a movie */
    u32 nobars;             /* frames in a row with picture at both edges */
    u32 less;               /* frames in a row with picture where the crop's bars are */
} eng_movie_crop;
static eng_movie_crop s_movie;

static void eng_movie_publish(void)
{
    const u32 seq = __atomic_load_n(&s_movie_seq, __ATOMIC_RELAXED);
    __atomic_store_n(&s_movie_seq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __atomic_store_n(&s_movie_pub.valid, (u32)(s_movie.valid ? 1u : 0u), __ATOMIC_RELAXED);
    __atomic_store_n(&s_movie_pub.x0, eng_movie_f2u(s_movie.x0), __ATOMIC_RELAXED);
    __atomic_store_n(&s_movie_pub.y0, eng_movie_f2u(s_movie.y0), __ATOMIC_RELAXED);
    __atomic_store_n(&s_movie_pub.x1, eng_movie_f2u(s_movie.x1), __ATOMIC_RELAXED);
    __atomic_store_n(&s_movie_pub.y1, eng_movie_f2u(s_movie.y1), __ATOMIC_RELAXED);
    __atomic_store_n(&s_movie_seq, seq + 2u, __ATOMIC_RELEASE);
}

static int eng_movie_snapshot(float* x0, float* y0, float* x1, float* y1)
{
    for (;;) {
        const u32 s0 = __atomic_load_n(&s_movie_seq, __ATOMIC_ACQUIRE);
        if (s0 & 1u) continue;
        const u32 valid = __atomic_load_n(&s_movie_pub.valid, __ATOMIC_RELAXED);
        const u32 bx0 = __atomic_load_n(&s_movie_pub.x0, __ATOMIC_RELAXED);
        const u32 by0 = __atomic_load_n(&s_movie_pub.y0, __ATOMIC_RELAXED);
        const u32 bx1 = __atomic_load_n(&s_movie_pub.x1, __ATOMIC_RELAXED);
        const u32 by1 = __atomic_load_n(&s_movie_pub.y1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const u32 s1 = __atomic_load_n(&s_movie_seq, __ATOMIC_RELAXED);
        if (s0 == s1) {
            if (!valid) return 0;
            *x0 = eng_movie_u2f(bx0);
            *y0 = eng_movie_u2f(by0);
            *x1 = eng_movie_u2f(bx1);
            *y1 = eng_movie_u2f(by1);
            return 1;
        }
    }
}

/* Effective movie picture bounds in normalized [0, 1] frame coordinates.
 * In Drakengard 3, Bink cutscenes have an asymmetric baked letterbox
 * (y0 ~ 54/720, y1 ~ 594/720) because the native Bink player draws 1-2 lines
 * of subtitles directly inside the bottom baked black bar (y ~ 610..655).
 * When cropping a movie with a large bottom bar, keep y0 and clamp y1 up to
 * at least 660/720 so the subtitle band stays completely visible. */
static int eng_movie_effective_bounds(float* x0, float* y0, float* x1, float* y1)
{
    if (!eng_movie_snapshot(x0, y0, x1, y1)) return 0;
    if ((1.0f - *y1) > *y0 + 0.04f && *y1 < 660.0f / 720.0f)
        *y1 = 660.0f / 720.0f;
    return 1;
}

void rsx_present_set_content_aspect(float aspect) { s_content_aspect = aspect; }
void rsx_present_set_screen_aspect(float aspect) { s_screen_aspect = aspect; }
float rsx_present_window_aspect(void) { return s_window_aspect; }
double rsx_present_content_aspect(void) { return (double)s_content_aspect; }
/* The shape of the screen the present fits the frame into. */
static float present_screen_aspect(void)
{
    return s_screen_aspect > 0.0f ? s_screen_aspect : s_window_aspect;
}
/* A movie's baked bars are cut away and its picture fitted to the screen's
 * height only on a screen wider than 16:9 (the ultrawide view). On a 16:9
 * or narrower screen the title's whole-frame fit is kept: fitting the
 * 2.37:1 picture there would crop a quarter of its width off each side. */
static int movie_crop_wide(void)
{
    return present_screen_aspect() > 16.0f / 9.0f + 0.001f;
}
int rsx_present_movie_picture(float rect[4])
{
    float x0, y0, x1, y1;
    if (!__atomic_load_n(&s_frame_video, __ATOMIC_ACQUIRE) ||
        !movie_crop_wide() ||
        !eng_movie_effective_bounds(&x0, &y0, &x1, &y1))
        return 0;
    rect[0] = x0; rect[1] = y0;
    rect[2] = x1 - x0; rect[3] = y1 - y0;
    return 1;
}
/* Whether a movie is on screen (this or the last frame). */
int rsx_present_movie_active(void)
{
    return (__atomic_load_n(&s_frame_video, __ATOMIC_RELAXED) ||
            __atomic_load_n(&s_last_present_video, __ATOMIC_RELAXED)) ? 1 : 0;
}
/* A movie with its baked bars cut is on screen (this or the last frame):
 * on a wider view the HUD's fit stays inside the cropped picture so neither
 * top nor bottom elements are clipped. */
int rsx_present_movie_band(float* top, float* bottom)
{
    float x0, y0, x1, y1;
    if (!movie_crop_wide() ||
        !(__atomic_load_n(&s_frame_video, __ATOMIC_ACQUIRE) ||
          __atomic_load_n(&s_last_present_video, __ATOMIC_ACQUIRE)) ||
        !eng_movie_effective_bounds(&x0, &y0, &x1, &y1)) return 0;
    *top = y0 * 720.0f;
    *bottom = y1 * 720.0f;
    return 1;
}

/* the host's overlay (rsx_draw_engine.h) */
static rsx_overlay_fn volatile s_overlay_fn;
static void* volatile s_overlay_user;
void rsx_overlay_set(rsx_overlay_fn fn, void* user)
{
    s_overlay_fn = NULL;   /* never the old function with the new user */
    s_overlay_user = user;
    s_overlay_fn = fn;
}
rsx_overlay_fn rsx_overlay_get(void** user)
{
    static int off = -1;
    if (off < 0) { const char* e = getenv("RSX_OVERLAY"); off = e && e[0] == '0'; }
    rsx_overlay_fn fn = off ? NULL : s_overlay_fn;
    if (user) *user = s_overlay_user;
    return fn;
}

/* The largest a-shaped rectangle in (x, y, w, h), in its middle. */
static void present_fit(float a, float x, float y, float w, float h, float r[4])
{
    if (w > h * a) { r[2] = h * a; r[3] = h; }
    else { r[2] = w; r[3] = w / a; }
    r[0] = x + (w - r[2]) * 0.5f;
    r[1] = y + (h - r[3]) * 0.5f;
}

/* rsx_present_layout's rectangles, for sizes as floats: vp, where the whole
 * frame is drawn, and dst, the part of the window it is shown in. `log_it`:
 * the present's own call, which logs each change of what is shown. */
static void present_layout_calc(float fw, float fh, float ww, float wh, float vp[4], float dst[4], int log_it)
{
    const float fa = fw / fh, wa = ww / wh;
    /* The screen: the shape the player has, in the middle of the window. */
    const float sa = s_screen_aspect > 0.0f ? s_screen_aspect : wa;
    float scr[4];
    present_fit(sa, 0.0f, 0.0f, ww, wh, scr);
    float pic[4];
    float mx0 = 0.0f, my0 = 0.0f, mx1 = 0.0f, my1 = 0.0f;
    const int frame_vid = __atomic_load_n(&s_frame_video, __ATOMIC_ACQUIRE);
    int mov = frame_vid && movie_crop_wide() &&
              eng_movie_effective_bounds(&mx0, &my0, &mx1, &my1);
    if (mov) {
        pic[0] = mx0 * fw; pic[1] = my0 * fh;
        pic[2] = (mx1 - mx0) * fw;
        pic[3] = (my1 - my0) * fh;
        if (!(pic[2] > 0.0f) || !(pic[3] > 0.0f)) mov = 0;
    }
    if (mov) {
        /* The movie's picture, its baked bars cut away, on the screen's
         * height: wider than the screen crops the sides, narrower gets
         * side bars. */
        const float pa = pic[2] / pic[3];
        dst[3] = scr[3];
        dst[2] = scr[3] * pa;
        dst[0] = scr[0] + (scr[2] - dst[2]) * 0.5f;
        dst[1] = scr[1];
        if (log_it) { /* RSX_PRESENT_LAYOUT_LOG=1: each change of what is shown */
            static int log = -1;
            static float last_pa = -1.0f, last_sa = -1.0f;
            static unsigned n;
            if (log < 0) log = getenv("RSX_PRESENT_LAYOUT_LOG") ? 1 : 0;
            if (log && (pa != last_pa || sa != last_sa))
                fprintf(stderr, "[present] #%u: movie picture %.4f:1 (rows %.0f..%.0f of %.0f), screen %.4f, window %ux%u\n",
                        n++, pa, pic[1], pic[1] + pic[3], fh, sa, (unsigned)ww, (unsigned)wh);
            last_pa = pa; last_sa = sa;
        }
    } else {
        /* The picture: the view the title boxed to the content's shape, its
         * bars left out, or the whole frame ... */
        float ca = s_content_aspect;
        const float cr = ca / fa;
        if (!(ca > 0.0f) || (cr > 0.99f && cr < 1.01f) || frame_vid) ca = fa;
        if (log_it) {
            static int log = -1;
            static float last_ca = -1.0f, last_sa = -1.0f;
            static unsigned n;
            if (log < 0) log = getenv("RSX_PRESENT_LAYOUT_LOG") ? 1 : 0;
            n++;
            if (log && (ca != last_ca || sa != last_sa))
                fprintf(stderr, "[present] #%u: showing %.4f (content %.4f, movie %d), screen %.4f, window %ux%u\n",
                        n, ca, s_content_aspect, frame_vid, sa, (unsigned)ww, (unsigned)wh);
            last_ca = ca; last_sa = sa;
        }
        present_fit(ca, 0.0f, 0.0f, fw, fh, pic);
        /* ... as big as the screen takes it, in its middle. */
        present_fit(ca, scr[0], scr[1], scr[2], scr[3], dst);
        /* When content is letterboxed/pillarboxed inside a pixel-sized frame
         * (skip normalized 1.0f calls from rsx_present_window_to_frame), inset pic
         * past the fractional 0.5px boundary (e.g. 72.5 -> 73.5..646.5 in 1280x720)
         * so OFF / FSR 1 linear blits never sample the bar row 72. */
        if (fw > 16.0f && fh > 16.0f && ca != fa) {
            if (ca > fa) {
                const float pad = 0.5f * (fh / 720.0f);
                const float y0 = ceilf(pic[1] + pad) + 0.5f;
                const float y1 = floorf(pic[1] + pic[3] - pad) - 0.5f;
                if (y1 > y0 + 1.0f) { pic[1] = y0; pic[3] = y1 - y0; }
            } else {
                const float pad = 0.5f * (fw / 1280.0f);
                const float x0 = ceilf(pic[0] + pad) + 0.5f;
                const float x1 = floorf(pic[0] + pic[2] - pad) - 0.5f;
                if (x1 > x0 + 1.0f) { pic[0] = x0; pic[2] = x1 - x0; }
            }
        }
    }
    const float kx = dst[2] / pic[2], ky = dst[3] / pic[3];
    vp[0] = dst[0] - pic[0] * kx; vp[1] = dst[1] - pic[1] * ky;
    vp[2] = fw * kx; vp[3] = fh * ky;
}

int rsx_present_layout(u32 fw, u32 fh, u32 ww, u32 wh, float vp[4], int rect[4])
{
    vp[0] = vp[1] = 0.0f; vp[2] = (float)ww; vp[3] = (float)wh;
    rect[0] = rect[1] = 0; rect[2] = (int)ww; rect[3] = (int)wh;
    if (!fw || !fh || !ww || !wh) return 0;
    s_window_aspect = (float)ww / (float)wh;
    s_frame_aspect = (float)fw / (float)fh;
    float dst[4];
    present_layout_calc((float)fw, (float)fh, (float)ww, (float)wh, vp, dst, 1);
    /* The part of the window the frame lands in: the destination rect's
     * intersection with the window (a movie picture fitted to the screen's
     * height is wider than the window and its sides are cropped). */
    float x0 = dst[0] < 0.0f ? 0.0f : dst[0];
    float y0 = dst[1] < 0.0f ? 0.0f : dst[1];
    float x1 = dst[0] + dst[2] > (float)ww ? (float)ww : dst[0] + dst[2];
    float y1 = dst[1] + dst[3] > (float)wh ? (float)wh : dst[1] + dst[3];
    if (!(x1 > x0)) x1 = x0;
    if (!(y1 > y0)) y1 = y0;
    rect[0] = (int)(x0 + 0.5f); rect[1] = (int)(y0 + 0.5f);
    rect[2] = (int)(x1 + 0.5f) - rect[0]; rect[3] = (int)(y1 + 0.5f) - rect[1];
    if (rect[0] < 0) { rect[2] += rect[0]; rect[0] = 0; }
    if (rect[1] < 0) { rect[3] += rect[1]; rect[1] = 0; }
    if (rect[0] > (int)ww) rect[0] = (int)ww;
    if (rect[1] > (int)wh) rect[1] = (int)wh;
    if (rect[0] + rect[2] > (int)ww) rect[2] = (int)ww - rect[0];
    if (rect[1] + rect[3] > (int)wh) rect[3] = (int)wh - rect[1];
    if (rect[2] < 0) rect[2] = 0;
    if (rect[3] < 0) rect[3] = 0;
    return rect[0] || rect[1] || rect[2] != (int)ww || rect[3] != (int)wh;
}

int rsx_present_window_to_frame(float wx, float wy, float* fx, float* fy)
{
    const float wa = s_window_aspect, fa = s_frame_aspect;
    if (!(wa > 0.0f) || !(fa > 0.0f)) return 0;
    /* the layout depends on the shapes alone: a window wa x 1 and a frame fa x 1 */
    float vp[4], dst[4];
    present_layout_calc(fa, 1.0f, wa, 1.0f, vp, dst, 0);
    if (!(vp[2] > 0.0f) || !(vp[3] > 0.0f)) return 0;
    *fx = (wx * wa - vp[0]) / vp[2];
    *fy = (wy - vp[1]) / vp[3];
    return 1;
}

/* The port's stand-ins for the title's textures (rsx_draw_engine.h). */
static rsx_texture_standin_fn s_standin_fn;
static void* s_standin_user;
static volatile u32 s_standin_gen;
static const void* s_upload_standin;   /* what the last eng_texture_upload used */

void rsx_draw_engine_set_texture_standin(rsx_texture_standin_fn fn, void* user)
{
    s_standin_fn = fn;
    s_standin_user = user;
    s_standin_gen++;
}

void rsx_draw_engine_texture_standins_changed(void)
{
    s_standin_gen++;
}

static int eng_standin_ask(u32 fmt, u32 w, u32 h, u32 levels, const u8* src,
                           u32 span, int cube, rsx_texture_standin* sub)
{
    memset(sub, 0, sizeof *sub);
    return s_standin_fn && !cube &&
           s_standin_fn(s_standin_user, fmt, w, h, levels, src, span, sub) &&
           sub->bytes && sub->w && sub->h &&
           sub->w <= ENG_MAX_TEX_DIM && sub->h <= ENG_MAX_TEX_DIM;
}

/* RSX_PRESENT_LAYOUT_LOG=1: the present and the movie crop say what they
 * find. */
static int present_crop_log_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("RSX_PRESENT_LAYOUT_LOG") ? 1 : 0;
    return on;
}

/* A row of a decoded video Y plane: its largest and mean values. The
 * decoder's limited-range black is 16, with a few values up to ~30 from
 * compression noise at a picture edge; picture rows are brighter. */
static unsigned eng_movie_row_max(const u8* row, u32 w)
{
    unsigned maxv = 0;
    for (u32 x = 0; x < w; x++)
        if (row[x] > maxv) maxv = row[x];
    return maxv;
}
static int eng_movie_row_black(const u8* row, u32 w)
{
    u32 maxv = 0;
    u64 sum = 0;
    for (u32 x = 0; x < w; x++) {
        const u32 v = row[x];
        if (v > maxv) maxv = v;
        sum += v;
    }
    /* Allow lifted black bars at Y=30..31 (observed in M1040_E0010.BIK and
     * M5120_E0900.BIK; verified across all 95 .bik files). */
    return maxv <= 42u && sum <= (u64)33u * w;
}
static void eng_movie_commit(eng_movie_crop* m, u32 top, u32 bot)
{
    m->top = top; m->bot = bot;
    m->x0 = 0.0f; m->x1 = 1.0f;
    m->y0 = (float)top / (float)m->h;
    m->y1 = (float)(m->h - bot) / (float)m->h;
    m->valid = 1;
    eng_movie_publish();
    if (present_crop_log_on())
        fprintf(stderr, "[present] movie picture: rows %u..%u of %u (%ux%u), %.4f:1\n",
                top, m->h - bot - 1u, m->h, m->w, m->h,
                (double)((m->x1 - m->x0) * (float)m->w) / (double)((m->y1 - m->y0) * (float)m->h));
}

/* Sample a decoded video plane's baked black bars (called on upload). The
 * Y plane is the 8-bit 16:9 plane, 960 wide and 540 high and up (1280x720
 * for the title's Bink movies); Bink's colour planes are half that. A movie
 * starts after a gap in the uploads, a change of plane size, or frames
 * without a movie drawn; its bars are held for the movie and confirmed over
 * two frames. Only a cinema-shaped picture (2.28..2.46:1 with black rows
 * above and below) is cut: a title's full-frame 16:9 movie, or a dark scene
 * with black at an edge, keeps the whole frame. */
static void eng_movie_plane_sample(u32 w, u32 h, u32 pitch, const u8* src)
{
    if (!src || w < 960u || h < 540u || (u64)w * 9u != (u64)h * 16u) return;
    const u32 row = pitch ? pitch : w;
    if (row < w) return;
    eng_movie_crop* m = &s_movie;
    const int fresh = !m->have || m->w != w || m->h != h ||
                      g.frames - m->last_upload > 45u || m->novideo >= 4u;
    if (fresh) {
        memset(m, 0, sizeof *m);
        m->have = 1; m->w = w; m->h = h;
        eng_movie_publish();
    }
    m->last_upload = g.frames;
    m->novideo = 0;
    if (m->fullframe) return;

    u32 top = 0;
    while (top <= h / 3u && top < h && eng_movie_row_black(src + (size_t)top * row, w)) top++;
    if (top > h / 3u || top >= h) { m->n = 0; return; }
    u32 bot = 0;
    while (bot <= h / 3u && bot < h - top && eng_movie_row_black(src + (size_t)(h - 1u - bot) * row, w)) bot++;
    if (bot > h / 3u || top + bot >= h) { m->n = 0; return; }

    /* Picture where the committed crop says there are bars: the crop was a
     * dark scene's edge, not baked bars. Drop it (after a second frame so a
     * block's bleed cannot do it). For asymmetric cinema bars (54/126), the
     * native player renders subtitles in the bottom bar, so only drop if
     * the top bar is breached or the bottom bar shrinks below 40 rows. */
    const int asym_committed = m->top >= 48u && m->top <= 60u && m->bot >= 118u && m->bot <= 132u;
    const int bar_breached = asym_committed
        ? (top + 8u < m->top || bot < 40u)
        : (top + 8u < m->top || bot + 8u < m->bot);
    if (m->valid && bar_breached) {
        if (++m->less >= 2u) {
            if (present_crop_log_on())
                fprintf(stderr, "[present] movie picture: cleared crop (picture at rows %u..%u of %u)\n",
                        top, h - 1u - bot, h);
            m->valid = 0; m->top = m->bot = 0; m->n = 0;
            m->less = 0;
            eng_movie_publish();
        }
        return;
    }
    m->less = 0;

    if (top == 0 && bot == 0) {      /* picture at both edges: no baked bars */
        m->n = 0;
        if (++m->nobars >= 2u) {
            m->fullframe = 1;
            m->nobars = 0;
            if (m->valid) {
                if (present_crop_log_on())
                    fprintf(stderr, "[present] movie picture: cleared crop (no bars at rows 0 and %u)\n", h - 1u);
                m->valid = 0; m->top = m->bot = 0;
                eng_movie_publish();
            }
        }
        return;
    }
    m->nobars = 0;
    if (!top || !bot || top + bot > h / 2u) { m->n = 0; return; }
    /* Only a cinema-shaped picture is cut: the title's 1280x720 movies with
     * a 2.37:1 picture in rows 54..593 (a 54-row top bar and a 126-row bottom
     * bar, the bottom one holding the subtitles), or a centred 2.35:1
     * picture such as the opening movie's (rows 88..633). Allow a few rows
     * of dark picture at either edge (a dark scene looks like more bar). A
     * full-frame movie's dark border or a logo's black surround is not a
     * baked bar. */
    const float pa = (float)w / (float)(h - top - bot);
    const u32 diff = top > bot ? top - bot : bot - top;
    const int standard = top >= 48u && top <= 60u && bot >= 118u && bot <= 132u;
    if (!(pa >= 2.28f && pa <= 2.46f) || !(standard || diff <= 12u)) { m->n = 0; return; }
    /* The rows just inside the bars must be picture (a dark frame looks
     * like more bar; wait for a lit one). */
    const unsigned mt = eng_movie_row_max(src + (size_t)top * row, w);
    const unsigned mb = eng_movie_row_max(src + (size_t)(h - 1u - bot) * row, w);
    if (standard) {
        if (mt < 56u && mb < 56u) { m->n = 0; return; }
    } else {
        if (mt < 56u || mb < 56u) { m->n = 0; return; }
    }
    const u32 dt = top > m->ctop ? top - m->ctop : m->ctop - top;
    const u32 db = bot > m->cbot ? bot - m->cbot : m->cbot - bot;
    if (m->n > 0u && dt <= 1u && db <= 1u) {
        if (top < m->ctop) m->ctop = top;
        if (bot < m->cbot) m->cbot = bot;
        if (m->n < 1000000u) m->n++;
    } else {
        m->ctop = top; m->cbot = bot; m->n = 1;
    }
    if (m->n < 2u) return;
    if (!m->valid || (m->n >= 30u && (m->top != m->ctop || m->bot != m->cbot))) {
        eng_movie_commit(m, m->ctop, m->cbot);
    }
}

static u32 eng_texture_upload(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                              u32 levels, u32 pitch, int cube, u32 remap, u32 depth,
                              u32 into)
{
    const u32 span = eng_texture_span(fmt, w, h, levels, pitch, cube);
    const u8* src = eng_guest_linear(location, offset, span);
    if (!src) return 0;
    s_fstat.tex++; s_fstat.tex_bytes += span;
    if ((fmt & 0x9Fu) == 0x81u /* CELL_GCM_TEXTURE_B8 */ && w >= 256) g_rsx_video_plane_uploads++;

    /* The port's stand-in, if it has one for these bytes: from here on the
     * texture is the stand-in's, under the guest's place in the cache. A
     * stand-in is a 2D texture; a volume is never asked about. */
    s_upload_standin = NULL;
    { rsx_texture_standin sub;
      if (depth <= 1 && eng_standin_ask(fmt, w, h, levels, src, span, cube, &sub)) {
          s_upload_standin = src = sub.bytes;
          fmt = sub.fmt; w = sub.w; h = sub.h;
          levels = sub.levels ? sub.levels : 1; pitch = sub.pitch;
      } }
    /* A stand-in may have another size and format: never rewritten in place. */
    if (s_upload_standin) into = 0;
    /* A decoded Bink movie's Y plane: its baked black bars, for the present. */
    if (!s_upload_standin && (fmt & 0x9Fu) == 0x81u && !cube && depth <= 1 && levels <= 1 &&
        (u64)(pitch ? pitch : w) * h <= span)
        eng_movie_plane_sample(w, h, pitch, src);

    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 nlv = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!nlv || !lv[0].tl.face_bytes) return 0;
    /* A volume: every slice of every level decoded and uploaded on its own.
     * inFAMOUS 2's occlusion volumes read an 8x8x8 cone LUT; uploaded as its
     * first slice and sampled in 2D it darkened whole boxes round every prop.
     * A DXT volume too: a retail title's explosion smoke is a 256x256x16 DXT5
     * animation, and its first 64 KB read as one 2D image (four slices'
     * blocks interleaved) drew dark squares where the smoke was. */
    if (!into && depth > 1 && !cube && g.be->texture_create_3d && g.be->texture_upload_3d &&
        (lv[0].tl.compressed || lv[0].tl.bytes_per_texel)) {
        const u32 span = eng_texture_span_3d(fmt, w, h, depth, levels, pitch);
        const u8* src = eng_guest_linear(location, offset, span);
        if (!src) return 0;
        const u32 handle = g.be->texture_create_3d(g.be->user, eng_texfmt(lv[0].tl.fmt),
                                                   w, h, depth, nlv, remap, fmt);
        if (!handle) return 0;
        const u8* level_src = src;
        u32 d = depth;
        for (u32 m = 0; m < nlv; m++) {
            const rsx_tex_layout* tl = &lv[m].tl;
            const int vtc = tl->compressed && !(lv[m].w & (lv[m].w - 1u)) &&
                            !(lv[m].h & (lv[m].h - 1u));
            const u32 lin_bytes = tl->swizzled ? tl->row_bytes * tl->rows : 0u;
            if (!eng_staging_reserve(tl->dst_row_bytes * tl->rows + lin_bytes)) {
                g.be->texture_release(g.be->user, handle);
                return 0;
            }
            for (u32 z = 0; z < d; z++) {
                if (vtc) {
                    /* Block rows go up as they are (rsx_texture_decode only copies them). */
                    eng_unvtc_3d_slice(g.tex_staging, level_src, tl->face_bytes / tl->block_bytes, d, z,
                                       tl->block_bytes);
                } else if (tl->swizzled) {
                    u8* lin = g.tex_staging + tl->dst_row_bytes * tl->rows;
                    eng_deswizzle_3d_slice(lin, level_src, lv[m].w, lv[m].h, d, z, tl->bytes_per_texel);
                    rsx_tex_layout ltl = *tl; ltl.swizzled = 0;
                    rsx_texture_decode(g.tex_staging, tl->dst_row_bytes, lin, lv[m].w, lv[m].h,
                                       &ltl, rsx_texture_argb_is_rgba());
                } else {
                    rsx_texture_decode(g.tex_staging, tl->dst_row_bytes,
                                       level_src + (size_t)z * tl->face_bytes, lv[m].w, lv[m].h,
                                       tl, rsx_texture_argb_is_rgba());
                }
                g.be->texture_upload_3d(g.be->user, handle, z, m, lv[m].w, lv[m].h,
                                        g.tex_staging, tl->dst_row_bytes);
            }
            level_src += (size_t)tl->face_bytes * d;
            if (d > 1) d >>= 1;
        }
        return handle;
    }
    const u32 faces = cube ? 6u : 1u;
    const u32 face_stride = cube
        ? rsx_texture_cube_face_stride(fmt, w, h, levels, pitch) : 0u;

    /* TEX_DUMP_DIR=<dir>: log every upload, and write each 8-bit (B8) upload at
     * least 256 wide -- a Bink video plane -- as a PPM, so "is the decoder
     * producing pixels" can be answered by looking at the image. */
    { static const char* dd = (const char*)1; static int ul = -1;
      if (dd == (const char*)1) dd = getenv("TEX_DUMP_DIR");
      if (ul < 0) ul = getenv("TEX_UP_LOG") ? 1 : 0;   /* the log line alone, no PPMs */
      if (dd || ul) {
          static int n = 0, saved = 0;
          if ((n < 400 && ++n) || (fmt & 0x9Fu) == 0x81u /* CELL_GCM_TEXTURE_B8, any layout flags */) {
              /* A B8 plane's mean, so "are the decoder's pixels there" is in
               * the log line itself: a Bink plane of a real picture averages
               * tens to a hundred-odd; all-zero planes shade the YUV->RGB
               * quad solid green (0,135,0). */
              unsigned long b8mean = 0;
              if ((fmt & 0x9Fu) == 0x81u && w && h) {
                  const u32 row = pitch ? pitch : w; unsigned long sum = 0;
                  for (u32 y = 0; y < h; y += 4) for (u32 x = 0; x < w; x += 4) sum += src[y * row + x];
                  b8mean = sum / (((h + 3) / 4) * ((w + 3) / 4)); }
              fprintf(stderr, "[tex-up] f%u fmt=0x%02X %ux%u pitch=%u levels=%u loc=%u off=0x%08X ea=0x%08X remap=0x%04X cube=%d mean=%lu\n",
                      g.frames, fmt, w, h, pitch, levels, location, offset,
                      cellGcmResolveLocated(location == RSX_LOCATION_LOCAL, offset), remap, cube, b8mean);
          }
          static int b8n = 0;
          /* TEX_DUMP_FROM=<frame>: spend the PPM budget from that frame on. */
          static long dfrom = -1; if (dfrom < 0) { const char* e = getenv("TEX_DUMP_FROM"); dfrom = e ? atol(e) : 0; }
          if (dd && (long)g.frames >= dfrom && (fmt & 0x9Fu) == 0x81u /* CELL_GCM_TEXTURE_B8, any layout flags */ && w >= 256 &&
              (b8n++ % 150) == 0 && saved < 80) {   /* one plane every ~1.5 s of video */
              char path[512]; snprintf(path, sizeof path, "%s/b8_%03d_%ux%u_%08X.ppm", dd, saved++, w, h, offset);
              FILE* f = fopen(path, "wb");
              if (f) { fprintf(f, "P6\n%u %u\n255\n", w, h);
                  const u32 row = pitch ? pitch : w;
                  unsigned long sum = 0;
                  for (u32 y = 0; y < h; y++) for (u32 x = 0; x < w; x++) {
                      u8 v = src[y * row + x]; sum += v; fputc(v, f); fputc(v, f); fputc(v, f); }
                  fclose(f);
                  fprintf(stderr, "[tex-up] saved %s mean=%lu\n", path, sum / ((unsigned long)w * h)); }
          } } }

    const double t_create = eng_now_ms();
    const u32 handle = into ? into
        : g.be->texture_create(g.be->user, eng_texfmt(lv[0].tl.fmt), w, h, nlv, faces, remap, fmt);
    s_fstat.tex_create_ms += eng_now_ms() - t_create;
    if (!handle) return 0;

    for (u32 f = 0; f < faces; f++) {
        const u8* face = src + (size_t)f * face_stride;
        for (u32 m = 0; m < nlv; m++) {
            const rsx_tex_layout* tl = &lv[m].tl;
            if (!eng_staging_reserve(tl->dst_row_bytes * tl->rows)) {
                if (!into) g.be->texture_release(g.be->user, handle);
                return 0;
            }
            const double t_d0 = eng_now_ms();
            rsx_texture_decode(g.tex_staging, tl->dst_row_bytes,
                               face + lv[m].offset, lv[m].w, lv[m].h, tl,
                               rsx_texture_argb_is_rgba());
            const double t_d1 = eng_now_ms();
            g.be->texture_upload(g.be->user, handle, f, m, lv[m].w, lv[m].h,
                                 g.tex_staging, tl->dst_row_bytes, tl->rows);
            s_fstat.tex_decode_ms += t_d1 - t_d0; s_fstat.tex_stage_ms += eng_now_ms() - t_d1;
        }
    }
    s_fstat.tex_ms += eng_now_ms() - t_create;
    return handle;
}

/* The cache slot for a texture unit's bytes, keyed on where they are and what
 * the registers say they are. An already-cached entry is re-hashed at most
 * once per presented frame and re-decoded when the guest changed it, which is
 * what makes an animated UI or a video texture update at all. A miss with the
 * cache full evicts the least recently used entry rather than returning
 * nothing: returning white "made the recovered orphanage render as flat
 * green/black geometry" (rsx_live_draw.c:2326-2334). */
/* The write-watch (ps3emu/vm_watch.h) in place of a hash per texture per
 * frame: when every page under a texture is protected and none was written
 * since the last hash, the bytes are known unchanged. RSX_TEX_WATCH=0, or a
 * host without it, hashes as before. -1 undecided; a host may switch it. */
/* RSX_AA: fxaa (1) -- FXAA on the presented frame (rsx_present_passes.h);
 * msaa2 / msaa4 / msaa8 (2, 4, 8) -- the 3D passes multisampled (the
 * engines' eng_ms_*). Read on first use; the port's settings page sets it
 * while running. */
int g_rsx_aa = -1;
int rsx_aa_mode(void)
{
    if (g_rsx_aa < 0) {
        const char* e = getenv("RSX_AA");
        g_rsx_aa = 0;
        if (e && (!strcmp(e, "fxaa") || !strcmp(e, "FXAA") || !strcmp(e, "1"))) g_rsx_aa = 1;
        else if (e && !strcmp(e, "msaa2")) g_rsx_aa = 2;
        else if (e && !strcmp(e, "msaa4")) g_rsx_aa = 4;
        else if (e && !strcmp(e, "msaa8")) g_rsx_aa = 8;
    }
    return g_rsx_aa;
}

/* RSX_UPSCALE: fsr (1) -- a frame smaller than its place in the window is
 * enlarged at present with FidelityFX Super Resolution 1.0 (third_party/fsr1;
 * the Direct3D 12 engine's eng_submit) instead of the filtered blit alone.
 * Read on first use; the port's settings may set it while running. */
int g_rsx_upscale = -1;
int rsx_upscale_mode(void)
{
    if (g_rsx_upscale < 0) {
        const char* e = rsx_env_live("RSX_UPSCALE");
        g_rsx_upscale = RSX_UPSCALE_OFF;
        if (!e || !*e) return g_rsx_upscale;
        if (!strcmp(e, "fsr") || !strcmp(e, "fsr1") || !strcmp(e, "FSR")) g_rsx_upscale = RSX_UPSCALE_FSR1;
        else if (!strcmp(e, "taa")) g_rsx_upscale = RSX_UPSCALE_TAA;
        else if (!strcmp(e, "sgsr2") || !strcmp(e, "sgsr")) {
#if defined(__ANDROID__)
            if (dod3_android_sgsr2_supported()) {
                g_rsx_upscale = RSX_UPSCALE_SGSR2;
            } else {
                g_rsx_upscale = RSX_UPSCALE_FSR1;
                fprintf(stderr, "[RSX vulkan] SGSR2 needs an Adreno GPU; using FSR 1.0\n");
            }
#else
            g_rsx_upscale = RSX_UPSCALE_SGSR2;
#endif
        }
        else if (!strcmp(e, "fsr3") || !strcmp(e, "fsr2")) g_rsx_upscale = RSX_UPSCALE_FSR3;
        else if (!strcmp(e, "xess")) g_rsx_upscale = RSX_UPSCALE_XESS;
        else if (!strcmp(e, "dlss")) g_rsx_upscale = RSX_UPSCALE_DLSS;
    }
    return g_rsx_upscale;
}

int g_rsx_framegen = -1;
int rsx_framegen_mode(void)
{
    if (g_rsx_framegen < 0) {
        const char* e = getenv("RSX_FRAMEGEN");
        g_rsx_framegen = !e ? 0 : (!strcmp(e, "fsr") || !strcmp(e, "fsr3") || !strcmp(e, "1")) ? 1
                       : (!strcmp(e, "dlss") || !strcmp(e, "dlssg") || !strcmp(e, "2")) ? 2 : 0;
    }
    return g_rsx_framegen;
}

/* RSX_UPSCALE_QUALITY: how much smaller than the frame the scene is drawn,
 * each way, while an upscaler is on: native (1, the upscaler as anti-aliasing
 * only), quality (1/1.5), balanced (1/1.7), performance (1/2), ultra (1/3),
 * or a number from 0.25 to 1. Unset: quality for the temporal ones, native
 * for FSR 1.0 (which then works at present, on a frame smaller than the
 * window). Without an upscaler the number alone is taken: the scene drawn
 * smaller and enlarged by the composite's own filtered reads, the interface
 * still at the frame's size. Negative until read; a port may set it. */
float g_rsx_render_fraction = -1.0f;
/* The backend's internal-resolution factor: host pixels per guest pixel.
 * A fragment program that divides the host position (WPOS) multiplies by its
 * reciprocal, which is handed over in fp_alpha.w below, so the scale is a
 * value read each draw and not a program text. 1 when the scene is drawn at
 * the guest's own size. */
float g_rsx_backend_scale = 1.0f;
float rsx_render_fraction(void)
{
    if (g_rsx_render_fraction < 0.0f) {
        const char* e = rsx_env_live("RSX_UPSCALE_QUALITY");
        const int mode = rsx_upscale_mode();
        float f = mode >= RSX_UPSCALE_TAA ? 1.0f / 1.5f : 1.0f;   /* (frame generation alone: the frame's own size) */
        if (e && *e) {
            if (!strcmp(e, "native") || !strcmp(e, "aa")) f = 1.0f;
            else if (!strcmp(e, "quality")) f = 1.0f / 1.5f;
            else if (!strcmp(e, "balanced")) f = 1.0f / 1.7f;
            else if (!strcmp(e, "performance")) f = 0.5f;
            else if (!strcmp(e, "ultra")) f = 1.0f / 3.0f;
            else {
                const float v = (float)atof(e);
                if (v >= 0.25f && v <= 1.0f) f = v;
                else fprintf(stderr, "[rsx engine] RSX_UPSCALE_QUALITY=%s ignored (native, quality, balanced, performance, ultra, or 0.25 to 1)\n", e);
            }
        }
        g_rsx_render_fraction = f;
    }
    return g_rsx_render_fraction;
}

/* RSX_UPSCALE_SHARPNESS: how much an upscaler's output is sharpened, 0 (none)
 * to 1 (the most). Unset: 0.3, the Direct3D 12 engine's default. Read once;
 * rsx_upscale_reload takes it again. */
float g_rsx_upscale_sharpness = -1.0f;
float rsx_upscale_sharpness_amount(void)
{
    if (g_rsx_upscale_sharpness < 0.0f) {
        const char* e = rsx_env_live("RSX_UPSCALE_SHARPNESS");
        float s = e && *e ? (float)atof(e) : 0.3f;
        if (!(s >= 0.0f && s <= 1.0f)) s = 0.3f;
        g_rsx_upscale_sharpness = s;
    }
    return g_rsx_upscale_sharpness;
}

/* The same for RCAS, whose dial is in stops of *less* sharpening: 0 the most,
 * 2 the least. RSX_FSR_SHARPNESS sets it alone (FSR 1.0's own setting); else
 * the amount above as (1 - s) stops, so that the setting's top end is the
 * most RCAS can do. Negative: no sharpening at all -- the pass is left out. */
float rsx_fsr_sharpness_stops(void)
{
    const char* e = rsx_env_live("RSX_FSR_SHARPNESS");
    if (e && *e) {
        const float v = (float)atof(e);
        if (v >= 0.0f && v <= 2.0f) return v;
    }
    const float s = rsx_upscale_sharpness_amount();
    return s <= 0.0f ? -1.0f : 1.0f - s;
}

/* RSX_FSR_SHARPNESS set and in its range: the caller keeps RCAS at the dial
 * the setting names and adds none of the amount's own sharpening. */
int rsx_fsr_sharpness_overridden(void)
{
    const char* e = rsx_env_live("RSX_FSR_SHARPNESS");
    if (!e || !*e) return 0;
    const float v = (float)atof(e);
    return v >= 0.0f && v <= 2.0f;
}

/* RSX_UPSCALE, RSX_UPSCALE_QUALITY or RSX_UPSCALE_SHARPNESS changed while the
 * title ran (a port's settings page, the Android drawer): the next question
 * reads the environment again, and the renderer's next display reload takes
 * the new scale. */
void rsx_upscale_reload(void)
{
    g_rsx_upscale = -1;
    g_rsx_render_fraction = -1.0f;
    g_rsx_upscale_sharpness = -1.0f;
}

/* The title's view, for a temporal upscaler (rsx_draw_engine.h). */
static int s_view_first = -2;          /* -2: RSX_VIEW_CONSTANTS not read yet */
static int s_view_trans = -1;
float g_rsx_jitter[2];
int g_rsx_view_draw;
static float s_view_proj[16], s_view_pre[4], s_view_xf[8];
static u32 s_view_draws;
void rsx_view_constants_set(int first, int translation)
{
    s_view_first = (first >= 0 && first <= 464) ? first : -1;
    s_view_trans = (translation >= 0 && translation <= 467) ? translation : -1;
}
static int eng_view_first(void)
{
    if (s_view_first == -2) {
        const char* e = getenv("RSX_VIEW_CONSTANTS");
        const char* c = e ? strchr(e, ',') : NULL;
        rsx_view_constants_set((e && *e) ? atoi(e) : -1, c ? atoi(c + 1) : -1);
    }
    return s_view_first;
}
u32 rsx_view_frame(float view_proj[16], float translation[3], float xf[8])
{
    if (!s_view_draws) return 0;
    if (view_proj) memcpy(view_proj, s_view_proj, sizeof s_view_proj);
    if (translation) memcpy(translation, s_view_pre, 3 * sizeof(float));
    if (xf) memcpy(xf, s_view_xf, sizeof s_view_xf);
    return s_view_draws;
}

/* An object's own motion (rsx_draw_backend.bind_vs_constants_prev): the
 * vertex constants each opaque draw of the view had in the last frame. A draw
 * is found again by its vertex program, where its first attribute and its
 * indices are in the guest's memory, and its size. A mesh drawn several
 * times in a frame is paired with one of its last-frame draws (rsx_object_motion.h):
 * the nearest constants, unless the same turn is within a small margin of
 * that nearest. A prop sitting on its own last constants does not keep a
 * same turn that is only the neighbour piled against it. The nearest alone
 * trades two props that sit against each other every frame, and the picture
 * of them shivers; the same turn alone jumps a prop onto its neighbour when
 * the camera changes the draw order.
 * Two tables, this frame's and the last's, swapped at each new frame. Kept only
 * while a backend asks (g_rsx_motion_on); RSX_OBJECT_MOTION=0 leaves it out. */
int g_rsx_motion_on;
#define ENG_PREV_SLOTS 2048u
#define ENG_PREV_BYTES (RSX_DSP_NUM_CONSTANTS * 16u)
#define ENG_PREV_TURNS 48u     /* draws of one mesh in a frame that are told apart */
typedef struct { u64 key; u32 frame, taken; u8 c[ENG_PREV_BYTES]; } eng_prev_entry;
static eng_prev_entry* s_prev[2];
static u32 s_prev_frame = ~0u; static int s_prev_now;
static struct { u64 key; u32 frame, n; } s_prev_turn[1024];
static eng_prev_entry* eng_prev_find(eng_prev_entry* tab, u64 key, int make, u32 frame)
{
    eng_prev_entry* spare = NULL;
    for (u32 p = 0; p < 12; p++) {
        eng_prev_entry* q = &tab[(u32)((key >> 13) + p) % ENG_PREV_SLOTS];
        if (q->key == key && q->frame == frame) return q;
        if (!spare && (!q->key || q->frame != frame)) spare = q;
    }
    return make ? spare : NULL;
}
/* How far apart two sets of constants are: the sum of their differences. */
static float eng_prev_distance(const u8* a, const u8* b, float stop)
{
    const float* fa = (const float*)(const void*)a; const float* fb = (const float*)(const void*)b;
    float d = 0.0f;
    for (u32 i = 0; i < ENG_PREV_BYTES / 4u; i += 4) {
        if (!memcmp(&fa[i], &fb[i], 16)) continue;
        for (u32 k = 0; k < 4; k++) {
            float x = fa[i + k] - fb[i + k];
            if (x < 0.0f) x = -x;
            if (!(x < 1e30f)) x = 1e30f;   /* not a number, or infinite */
            d += x;
        }
        if (d > stop) break;
    }
    return d;
}
static void eng_motion_prev(u64 vp_hash, u32 n_draw)
{
    static int off = -1;
    if (off < 0) { const char* e = getenv("RSX_OBJECT_MOTION"); off = e && e[0] == '0'; }
    if (off || !vp_hash) return;
    { static int set = -1; static u64 only;   /* RSX_OBJECT_MOTION_VP=<hash>: that vertex program's draws only (a test) */
      if (set < 0) { const char* e = getenv("RSX_OBJECT_MOTION_VP"); set = e && *e; only = set ? strtoull(e, 0, 16) : 0; }
      if (set && vp_hash != only) return; }
    if (!s_prev[0]) {
        s_prev[0] = (eng_prev_entry*)calloc(ENG_PREV_SLOTS, sizeof(eng_prev_entry));
        s_prev[1] = (eng_prev_entry*)calloc(ENG_PREV_SLOTS, sizeof(eng_prev_entry));
        if (!s_prev[0] || !s_prev[1]) { free(s_prev[0]); free(s_prev[1]); s_prev[0] = s_prev[1] = NULL; return; }
    }
    if (s_prev_frame != g.frames) { s_prev_frame = g.frames; s_prev_now ^= 1; }
    eng_prev_entry* now = s_prev[s_prev_now];
    eng_prev_entry* last = s_prev[s_prev_now ^ 1];
    rsx_dsp_vertex_attr a0; rsx_dsp_get_vertex_attr(&g.rsx, 0, &a0);
    rsx_dsp_index_array ia; rsx_dsp_get_index_array(&g.rsx, &ia);
    u64 key = vp_hash;
    key = (key ^ a0.offset) * 0x9E3779B97F4A7C15ull;
    key = (key ^ ((u64)a0.location << 40) ^ ((u64)ia.offset << 8) ^ ia.location) * 0x9E3779B97F4A7C15ull;
    key = (key ^ n_draw) * 0x9E3779B97F4A7C15ull;
    if (!key) key = 1;
    /* its turn among this frame's draws of that mesh: where it is kept */
    u32 turn = 0;
    for (u32 p = 0; p < 8; p++) {
        const u32 i = (u32)((key >> 20) + p) & 1023u;
        if (s_prev_turn[i].key == key && s_prev_turn[i].frame == g.frames) { turn = s_prev_turn[i].n++; break; }
        if (s_prev_turn[i].frame != g.frames) { s_prev_turn[i].key = key; s_prev_turn[i].frame = g.frames; s_prev_turn[i].n = 1; break; }
    }
    /* the nearest of the last frame's draws of it that no draw of this frame has taken,
     * and the same turn, kept when it is only a hair farther (rsx_motion_keep_turn) */
    eng_prev_entry* best = NULL; float best_d = 3.0e38f; u32 found = 0;
    eng_prev_entry* same = NULL; float same_d = 3.0e38f;
    if (g.frames) {
        for (u32 t = 0; t < ENG_PREV_TURNS; t++) {
            eng_prev_entry* q = eng_prev_find(last, key ^ ((u64)(t + 1u) * 0xD6E8FEB86659FD93ull), 0, g.frames - 1u);
            if (!q) break;
            found++;
            if (q->taken == g.frames) continue;
            if (!t && !eng_prev_find(last, key ^ (2ull * 0xD6E8FEB86659FD93ull), 0, g.frames - 1u)) { best = q; break; }   /* the only one */
            /* stop past the margin, so a same turn a hair farther than the nearest is measured whole */
            const float d = eng_prev_distance(q->c, (const u8*)g.rsx.constants, best_d + RSX_MOTION_TURN_MARGIN);
            if (t == turn) { same = q; same_d = d; }
            if (d < best_d) { best_d = d; best = q; }
        }
        if (same && best && same != best && rsx_motion_keep_turn(same_d, best_d)) best = same;
    }
    { static int lg = -1; static u32 from;   /* RSX_OBJECT_MOTION_LOG=<frame>: every such draw from that frame */
      if (lg < 0) { const char* le = getenv("RSX_OBJECT_MOTION_LOG"); lg = le ? 1 : 0; from = le ? (u32)atoi(le) : 0; }
      if (lg && g.frames >= from)
          fprintf(stderr, "[object-motion] f%u vp %016llx attr0 %u/0x%08X idx %u/0x%08X n %u turn %u of %u last frame: %s\n", g.frames,
                  (unsigned long long)vp_hash, a0.location, a0.offset, ia.location, ia.offset, n_draw, turn, found,
                  !best ? "not drawn last frame" : memcmp(best->c, g.rsx.constants, ENG_PREV_BYTES) ? "moved" : "the same"); }
    if (best) {
        /* Repeated skinned meshes can trade places when the draw order
         * changes. Even a short incorrect vector pulls pieces of another
         * soldier into an interpolated frame. Let FSR use optical flow and
         * camera motion for these ambiguous draws. Keep recording them so
         * unique draws can resume using their own motion. */
        int ambiguous_skin = 0;
        if ((found > 1 || turn > 0) && rsx_framegen_mode() == 1) {
            for (u32 i = 0; i < 16; ++i) {
                rsx_dsp_vertex_attr attr;
                rsx_dsp_get_vertex_attr(&g.rsx, i, &attr);
                if (attr.type == 7 && attr.size) { ambiguous_skin = 1; break; }
            }
        }
        best->taken = g.frames;
        if (!ambiguous_skin && memcmp(best->c, g.rsx.constants, ENG_PREV_BYTES) != 0)
            g.be->bind_vs_constants_prev(g.be->user, best->c, ENG_PREV_BYTES);
    }
    if (turn >= ENG_PREV_TURNS) return;
    eng_prev_entry* e = eng_prev_find(now, key ^ ((u64)(turn + 1u) * 0xD6E8FEB86659FD93ull), 1, g.frames);
    if (!e) return;
    e->key = key ^ ((u64)(turn + 1u) * 0xD6E8FEB86659FD93ull); e->frame = g.frames; e->taken = 0;
    memcpy(e->c, g.rsx.constants, ENG_PREV_BYTES);
}

/* Set (by the port's settings page) when RSX_VSYNC / RSX_DISPLAY /
 * RSX_WINDOW have changed; the backend applies them at its next message
 * pump and clears it. */
volatile int g_rsx_display_reload;
int g_eng_tex_watch = -1;
static unsigned long long s_tex_skips_total;   /* hashes the watch saved, for [frametime] */
/* Pipelines in the [frametime] window and in the whole run ([session]): first
 * drawn this run (pipes), of them not among the release's known pipelines
 * (newp), the walker's time making them, and opaque draws' waits for a build
 * in the background. */
typedef struct { u32 pipes, newp; double pipe_ms, wait_ms; } eng_pipe_tally;
static eng_pipe_tally s_pt_win, s_pt_run;
static u32 s_known_n;   /* the release's known pipelines (rsx_draw_engine_known_pipelines) */

/* The whole run's frames, for the "[session]" line the game's exit writes: a
 * player's log then says in one line how the run went. Frame times in 1 ms
 * steps up to 250 ms (the last step: longer) for the slowest 1 %. */
#define ENG_FT_STEPS 251u
static struct { double t0, t1, worst; unsigned long long frames, slow, hitch; u32 steps[ENG_FT_STEPS]; int armed; } s_run;

void rsx_draw_engine_session_report(void)
{
    static int said;
    if (said || s_run.frames < 2 || s_run.t1 <= s_run.t0) return;
    said = 1;
    const double span = s_run.t1 - s_run.t0;
    /* the frame time the slowest 1 % of frames reach */
    const unsigned long long want = s_run.frames / 100u;
    unsigned long long acc = 0;
    u32 step = 0;
    for (u32 i = ENG_FT_STEPS; i-- > 0;) {
        acc += s_run.steps[i];
        if (acc > want) { step = i; break; }
    }
    fprintf(stderr, "[session] %.0f s from the first frame: %.1f fps on average; the slowest 1%% of frames %s%.0f ms (%.0f fps); "
                    "worst frame %.0f ms; %llu of %llu frames over 34 ms, %llu over 25 ms; %u pipelines first drawn",
            span, (double)s_run.frames / span, step + 1u >= ENG_FT_STEPS ? "over " : "", (double)(step + 1u),
            1000.0 / (double)(step + 1u), s_run.worst, s_run.slow, s_run.frames, s_run.hitch, s_pt_run.pipes);
    if (s_known_n) fprintf(stderr, " (%u not in the release's list)", s_pt_run.newp);
    fprintf(stderr, ", %.0f ms making them, opaque draws waited %.0f ms\n", s_pt_run.pipe_ms, s_pt_run.wait_ms);
    fflush(stderr);
}

/* Seconds since the first frame: the clock of the [frametime] lines, for a
 * title's own log lines. 0 before the first frame. */
double rsx_draw_engine_run_seconds(void)
{
    return s_run.armed ? s_run.t1 - s_run.t0 : 0.0;
}

/* A present at `now` (s), `ft` ms after the last (below 0: the first). */
/* Set by rsx_draw_engine_present_blank: the title was held at its start
 * (the shaders it waits for), and the frame times start again at its first
 * frame -- the wait is not a frame of the game's, nor part of its run. */
static volatile int s_ft_restart;
static void eng_session_frame(double now, double ft)
{
    if (!s_run.armed) { s_run.armed = 1; atexit(rsx_draw_engine_session_report); }
    if (s_run.t0 <= 0.0) s_run.t0 = now;
    s_run.t1 = now;
    if (ft < 0.0) return;
    s_run.frames++;
    if (ft > s_run.worst) s_run.worst = ft;
    if (ft > 34.0) s_run.slow++;
    if (ft > 25.0) s_run.hitch++;
    const u32 i = ft >= (double)(ENG_FT_STEPS - 1u) ? ENG_FT_STEPS - 1u : (u32)ft;
    s_run.steps[i]++;
}
static int eng_tex_watch_on(void)
{
    if (g_eng_tex_watch < 0)
        g_eng_tex_watch = s_guest_reader ? (s_guest_watch ? 1 : 0) : (vm_watch_available() ? 1 : 0);
    return g_eng_tex_watch > 0;
}
/* Arm the watch over a texture's bytes; 1 when the stamp can be trusted. */
static int eng_tex_watch_arm(u32 location, u32 offset, u32 span, u64* stamp)
{
    u32 unwatched = 1;
    /* in tiled main memory, every byte the texture's texels are stored in */
    if (rsx_tiling_active()) rsx_tiling_footprint(location, offset, span, &offset, &span);
    if (s_guest_reader) {
        *stamp = s_guest_watch ? s_guest_watch(s_guest_user, location, offset, span, &unwatched) : 0;
        return s_guest_watch && unwatched == 0;
    }
    const u32 ea = cellGcmResolveLocated(location == RSX_LOCATION_LOCAL, offset);
    if (!ea) { *stamp = 0; return 0; }
    *stamp = vm_watch_arm(ea, span, &unwatched);
    return unwatched == 0;
}

static int eng_tex_guest_range(const eng_texture* t, u32* ea_out, u32* span_out)
{
    if (!t || !t->span) return 0;
    u32 offset = t->offset;
    u32 span = t->span;
    if (rsx_tiling_active())
        rsx_tiling_footprint(t->location, offset, span, &offset, &span);
    if (!span) return 0;
    const u32 ea = cellGcmResolveLocated(t->location == RSX_LOCATION_LOCAL, offset);
    if (!ea) return 0;
    *ea_out = ea;
    *span_out = span;
    return 1;
}

static void eng_tex_watch_unarm_evicted(const eng_texture* old)
{
    if (s_guest_reader || !eng_tex_watch_on()) return;
    u32 old_ea = 0, old_span = 0;
    if (!eng_tex_guest_range(old, &old_ea, &old_span)) return;
    const u64 pg = (u64)vm_watch_page_size();
    const u64 old_p0 = (u64)old_ea / pg;
    const u64 old_p1 = ((u64)old_ea + old_span - 1u) / pg;
    for (u32 i = 0; i < g.n_textures; i++) {
        const eng_texture* c = &g.textures[i];
        if (!c->handle) continue;
        u32 c_ea = 0, c_span = 0;
        if (!eng_tex_guest_range(c, &c_ea, &c_span)) continue;
        const u64 c_p0 = (u64)c_ea / pg;
        const u64 c_p1 = ((u64)c_ea + c_span - 1u) / pg;
        if (old_p0 <= c_p1 && c_p0 <= old_p1) return;
    }
    vm_watch_unarm(old_ea, old_span);
}

/* A texture of which some pages cannot be protected.
 *
 * Its memory rarely starts or ends at a page's edge, and what lies beside it
 * there -- another texture being streamed in, anything -- is written now and
 * then: the page stays open for two seconds (vm_watch.h), and the whole
 * texture was hashed every frame for as long, megabytes for the sake of one
 * page. The pages that are protected, and were when the content was last
 * known, have not been written while the stamp is the same; so only those
 * open then or now are looked at, against what they held then. A stamp that
 * moved, a page open that was not, or more of them than are kept: the whole
 * texture, as before. RSX_TEX_PAGES=0: always. */
#define ENG_TEX_OPEN 16u
static struct { u32 n; u32 page[ENG_TEX_OPEN]; u64 hash[ENG_TEX_OPEN]; } s_tex_open[ENG_MAX_TEXTURES];   /* by entry */
static unsigned long long s_tex_parts_total;
int g_rsx_tex_pages = -1;   /* a host may switch it in a run */
static int eng_tex_pages_on(void)
{
    if (g_rsx_tex_pages < 0) { const char* e = getenv("RSX_TEX_PAGES"); g_rsx_tex_pages = !(e && e[0] == '0'); }
    return g_rsx_tex_pages && !s_guest_reader;
}
/* As eng_tex_watch_arm, and the pages left open. *base: the bytes' address in
 * the guest's memory, and *len how many, for eng_tex_page_hash. */
static u64 eng_tex_watch_arm_open(u32 location, u32 offset, u32 span, u32* n_open, u32* open, u32* base, u32* len)
{
    *n_open = ~0u;
    if (rsx_tiling_active()) rsx_tiling_footprint(location, offset, span, &offset, &span);
    const u32 ea = cellGcmResolveLocated(location == RSX_LOCATION_LOCAL, offset);
    if (!ea) return 0;
    *base = ea; *len = span;
    return vm_watch_arm_open(ea, span, n_open, open, ENG_TEX_OPEN);
}
static int eng_tex_page_hash(u32 base, u32 len, u32 page, u64* out)
{
    const u64 size = vm_watch_page_size();
    u64 a = ((u64)base & ~(size - 1u)) + (u64)page * size, b = a + size;
    const u64 end = (u64)base + len;
    if (a < base) a = base;
    if (b > end) b = end;
    if (a >= b || !vm_base || (ppu_vm_size && b > ppu_vm_size)) return 0;
    *out = eng_bytes_hash(vm_base + a, (u32)(b - a));
    return 1;
}
/* Whether the entry's content is what it was, from the pages open now and
 * those open at the last look alone. `same`: the stamp is that look's. Keeps
 * what is open now for the next. */
static int eng_tex_parts_same(u32 entry, int same, int was_watched, u32 base, u32 len, u32 n_open, const u32* open)
{
    const u32 had = s_tex_open[entry].n;
    int ok = same && n_open <= ENG_TEX_OPEN && (had || was_watched);
    for (u32 i = 0; ok && i < had; i++) {
        u64 h = 0;
        ok = eng_tex_page_hash(base, len, s_tex_open[entry].page[i], &h) && h == s_tex_open[entry].hash[i];
    }
    for (u32 i = 0; ok && i < n_open; i++) {
        u32 k = 0;
        while (k < had && s_tex_open[entry].page[k] != open[i]) k++;
        ok = k < had;
    }
    if (ok) {   /* those protected since are looked at no more */
        u32 n = 0;
        for (u32 k = 0; k < had; k++)
            for (u32 i = 0; i < n_open; i++)
                if (s_tex_open[entry].page[k] == open[i]) {
                    s_tex_open[entry].page[n] = open[i]; s_tex_open[entry].hash[n] = s_tex_open[entry].hash[k];
                    n++;
                    break;
                }
        s_tex_open[entry].n = n;
        return 1;
    }
    /* What they hold now, before the whole is hashed: bytes written in
     * between are then another content at the next look, never missed. */
    s_tex_open[entry].n = 0;
    if (n_open && n_open <= ENG_TEX_OPEN) {
        u32 n = 0;
        while (n < n_open && eng_tex_page_hash(base, len, open[n], &s_tex_open[entry].hash[n])) { s_tex_open[entry].page[n] = open[n]; n++; }
        if (n == n_open) s_tex_open[entry].n = n;
    }
    return 0;
}

/* The cache entry the last eng_texture_slot answered from, or ENG_INVALID;
 * and a count of the entries that were given another texture. */
static u32 s_tex_entry = ENG_INVALID;
static u32 s_tex_gen = 1;

static u32 eng_texture_slot(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                            u32 levels, u32 pitch, int cube, u32 remap, u32 depth)
{
    s_tex_entry = ENG_INVALID;
    if (!w || !h || w > ENG_MAX_TEX_DIM || h > ENG_MAX_TEX_DIM) return 0;
    if (!depth) depth = 1;
    const int slow = eng_slow();
    u32 span = 0;
    eng_texture* e = NULL;
    if (slow) {
        span = eng_texture_slot_span(fmt, w, h, levels, pitch, cube, depth);
        if (!span) return 0;
        for (u32 i = 0; i < g.n_textures && !e; i++) {
            eng_texture* c = &g.textures[i];
            if (c->location == location && c->offset == offset &&
                c->format == fmt && c->width == w && c->height == h &&
                c->pitch == pitch && c->remap == remap &&
                c->cubemap == (u32)(cube != 0) && c->depth == depth)
                e = c;
        }
    } else {
        e = eng_tex_find(location, offset, fmt, w, h, pitch, remap, (u32)(cube != 0), depth);
        if (e) {
            /* The span depends on the level count, which is not part of the
             * key: work it out again only when that changes. */
            if (e->span_levels != levels + 1u) {
                e->span = eng_texture_slot_span(fmt, w, h, levels, pitch, cube, depth);
                e->span_levels = levels + 1u;
            }
            span = e->span;
        } else {
            span = eng_texture_slot_span(fmt, w, h, levels, pitch, cube, depth);
        }
        if (!span) return 0;
    }

    if (e) {
        /* The port's stand-ins changed: ask about this texture again, and
         * upload it again only if the answer is another one. */
        const u32 standin_gen = s_standin_gen;
        if (e->handle && e->standin_gen != standin_gen && depth <= 1) {
            e->standin_gen = standin_gen;
            const u8* src = eng_guest_linear(location, offset, span);
            rsx_texture_standin sub;
            const void* now = src && eng_standin_ask(fmt, w, h, levels, src, span, cube, &sub)
                              ? (const void*)sub.bytes : NULL;
            if (src && now != e->standin) {
                const u32 fresh = eng_texture_upload(location, offset, fmt, w, h,
                                                     levels, pitch, cube, remap, depth, 0u);
                if (fresh) {
                    g.be->texture_release(g.be->user, e->handle);
                    e->handle = fresh;
                    e->levels = levels;
                    e->standin = s_upload_standin;
                }
            }
        }
        if (e->handle && e->last_hash_frame != g.frames) {
            e->last_hash_frame = g.frames;
            int need_hash = 1;
            /* Not while capturing: the hash's read is what records the
             * texture's pages in the capture. */
            if (eng_tex_watch_on() && !g_rsx_capture_on) {
                /* Armed before the hash, so a write during or after it
                 * changes next frame's stamp. */
                u64 st = 0;
                int watched;
                if (eng_tex_pages_on()) {
                    u32 n_open = ~0u, open[ENG_TEX_OPEN], base = 0, len = 0;
                    st = eng_tex_watch_arm_open(location, offset, span, &n_open, open, &base, &len);
                    watched = n_open == 0;
                    const u32 entry = (u32)(e - g.textures);
                    const int same = st == e->watch_stamp;
                    if (watched && e->watched && same) need_hash = 0;
                    else if (eng_tex_parts_same(entry, same, (int)e->watched, base, len, n_open, open)) { need_hash = 0; s_tex_parts_total++; }
                } else {
                    watched = eng_tex_watch_arm(location, offset, span, &st);
                    if (watched && e->watched && st == e->watch_stamp) need_hash = 0;
                    s_tex_open[e - g.textures].n = 0;
                }
                e->watch_stamp = st; e->watched = (u32)watched;
                if (!need_hash) { s_fstat.tex_skipped++; s_tex_skips_total++; }
                /* RSX_TEX_WATCH_CHECK=1: hash anyway, and report a texture
                 * whose bytes changed while the watch said they had not -- a
                 * write it missed (a kernel write nobody touched, a page
                 * re-opened behind its back). The texture is still updated. */
                { static int chk = -1;
                  if (chk < 0) chk = getenv("RSX_TEX_WATCH_CHECK") ? 1 : 0;
                  if (chk && !need_hash) {
                      int rd = 0;
                      const u64 h2 = eng_texture_content_hash(location, offset, span, &rd);
                      static unsigned long long n_chk, n_bad;
                      n_chk++;
                      if (rd && h2 != e->content_hash) {
                          if (n_bad++ < 20)
                              fprintf(stderr, "[tex-watch] MISSED a write: loc %u off 0x%08X %ux%u fmt 0x%02X span %u (frame %u)\n",
                                      location, offset, w, h, fmt, span, g.frames);
                          need_hash = 1;
                      }
                      if ((n_chk & 0xFFFFF) == 0)
                          fprintf(stderr, "[tex-watch] check: %llu skipped hashes verified, %llu missed\n", n_chk, n_bad);
                  } }
            }
            int readable = 0;
            const u64 hash = need_hash ? eng_texture_content_hash(location, offset, span, &readable) : 0;
            if (need_hash && readable && hash != e->content_hash) {
                /* In place when the backend orders the upload after the draws
                 * that sampled the old bytes (rsx_draw_backend.
                 * texture_upload_ordered); a volume keeps create-and-swap, and
                 * so do a different mip count (the key does not hold it, and
                 * the levels to upload would not all exist) and a texture a
                 * stand-in was uploaded for. */
                const u32 into = (g.be->texture_upload_ordered && depth <= 1 &&
                                  e->levels == levels && !e->standin) ? e->handle : 0u;
                const u32 fresh = eng_texture_upload(location, offset, fmt, w, h,
                                                     levels, pitch, cube, remap, depth, into);
                if (fresh && fresh != e->handle) {
                    g.be->texture_release(g.be->user, e->handle);
                    e->handle = fresh;
                    e->levels = levels;
                }
                if (fresh) {
                    e->content_hash = hash;
                    e->standin = s_upload_standin;
                }
            }
            if (need_hash && (!readable || e->content_hash != hash)) s_tex_open[e - g.textures].n = 0;   /* not taken in: the whole again */
        }
        e->last_use_serial = ++g.texture_use_serial;
        s_tex_entry = (u32)(e - g.textures);
        return e->handle;
    }

    u32 index;
    u32 evicted = 0;
    eng_texture old_tex;
    int had_old = 0;
    if (g.n_textures < s_tex_cache_limit) {
        index = g.n_textures++;
    } else {
        index = 0;
        for (u32 i = 1; i < g.n_textures; i++)
            if (g.textures[i].last_use_serial < g.textures[index].last_use_serial)
                index = i;
        old_tex = g.textures[index];
        had_old = 1;
        evicted = old_tex.handle;
    }

    {   /* the new entry: its own block, the hit's pointer above is NULL here */
    eng_texture e;
    memset(&e, 0, sizeof(e));
    e.location = location; e.offset = offset; e.format = fmt;
    e.width = w; e.height = h; e.pitch = pitch;
    e.remap = remap; e.cubemap = (u32)(cube != 0);
    e.span = span; e.span_levels = levels + 1u; e.depth = depth; e.levels = levels;
    e.last_hash_frame = g.frames;
    e.last_use_serial = ++g.texture_use_serial;
    if (eng_tex_watch_on()) { u64 st = 0; e.watched = (u32)eng_tex_watch_arm(location, offset, span, &st); e.watch_stamp = st; }
    { int readable = 0;
      e.content_hash = eng_texture_content_hash(location, offset, span, &readable); }
    e.standin_gen = s_standin_gen;
    e.handle = eng_texture_upload(location, offset, fmt, w, h, levels, pitch,
                                  cube, remap, depth, 0u);
    e.standin = s_upload_standin;
    if (e.handle && evicted) g.be->texture_release(g.be->user, evicted);
    if (e.handle || !evicted) {
        g.textures[index] = e;
        s_tex_open[index].n = 0;
        s_tex_gen++;
        if (evicted) eng_tex_index_rebuild(); else eng_tex_index_add(index);
        if (had_old) eng_tex_watch_unarm_evicted(&old_tex);
    }
    return e.handle;
    }
}

/* SET_TEXTURE_BORDER_COLOR as rsx_be_sampler_desc.border. The colour is
 * ARGB; a depth texture compares against its low 24 bits as depth. inFAMOUS
 * 2's sun shadow maps (DEPTH24_D8, wrap BORDER, a depth compare) set
 * 0x00FFFFFF, depth 1.0, so a lookup outside the map compares against the far
 * plane; read as transparent black it compared against 0 instead and flipped
 * the shadow term for everything the map does not cover.
 * PS3RECOMP_ENG_BORDER=0: always transparent black, the old behaviour. */
static u8 eng_border_class(u32 format, u32 border)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_BORDER"); on = e ? atoi(e) : 1; }
    if (!on) return 0u;
    const u32 base = format & 0x9Fu;               /* without the LN/UN bits */
    if (base >= 0x90u && base <= 0x93u)            /* DEPTH24_D8(_FLOAT), DEPTH16(_FLOAT) */
        return (border & 0x00FFFFFFu) == 0x00FFFFFFu ? 2u : 0u;   /* 1.0 -> white, 0 -> black */
    if (border == 0x00000000u) return 0u;
    if (border == 0xFF000000u) return 1u;
    if (border == 0xFFFFFFFFu) return 2u;
    return 3u;                                     /* not expressible: edge clamp */
}

/* SET_TEXTURE_FILTER's min field is [18:16] (1 NEAREST, 2 LINEAR, then 3..6,
 * the four combinations of a nearest/linear minification with a
 * nearest/linear mip filter) and mag [26:24]; SET_TEXTURE_CONTROL0 carries
 * max LOD at [18:7] and min LOD at [30:19], both 4.8 fixed point. RSX's LOD
 * bias, SET_TEXTURE_FILTER [12:0], is not applied: the reference engine
 * leaves it at zero too. */
static void eng_decode_sampler(u32 filter, u32 wrap, u32 control0,
                               rsx_be_sampler_desc* out)
{
    const u32 minf = (filter >> 16) & 7u;
    const u32 magf = (filter >> 24) & 7u;
    out->min_linear  = (u8)(minf == 2 || minf == 4 || minf == 6);
    out->mag_linear  = (u8)(magf == 2);
    out->mip_present = (u8)(minf >= 3);
    out->mip_linear  = (u8)(minf == 5 || minf == 6);
    out->wrap_s = (u8)(wrap & 0xFu);
    out->wrap_t = (u8)((wrap >> 8) & 0xFu);
    out->wrap_r = (u8)((wrap >> 16) & 0xFu);
    out->min_lod = (float)((control0 >> 19) & 0xFFFu) / 256.0f;
    out->max_lod = out->mip_present ? (float)((control0 >> 7) & 0xFFFu) / 256.0f
                                    : 0.0f;
    if (out->max_lod < out->min_lod) out->max_lod = out->min_lod;
}

/* Test-only accounting for the pure register decode, with an uncached oracle.
 * This seam is absent from normal builds. */
#ifdef RSX_DRAW_ENGINE_TEXTURE_DECODE_TEST
static int s_texture_decode_bypass;
static u64 s_texture_decodes;
void rsx_draw_engine_test_texture_decode_bypass(int bypass)
{ s_texture_decode_bypass = bypass; s_texture_decodes = 0; }
u64 rsx_draw_engine_test_texture_decodes(void) { return s_texture_decodes; }
#endif

/* A texture descriptor depends only on its eight-word register block and
 * SIZE1 word. Keep this pure decode across draws; guest content, aliases,
 * uploads and bindings are still checked at every normal consumption point.
 * All writes to these registers enter through rsx_draw_engine_method (a
 * replay's seed clears the whole memo). */
static void eng_texture_decode_invalidate(u32 method, u32 arg)
{
    u32 unit;
    if (method >= 0x1A00u && method < 0x1C00u)
        unit = (method - 0x1A00u) >> 5;
    else if (method >= 0x1840u && method < 0x1880u)
        unit = (method - 0x1840u) >> 2;
    else
        return;
    if (rsx_dsp_reg(&g.rsx, method) != arg)
        g.decoded_textures_valid &= ~(1u << unit);
}

/* What the draw asks of a fragment texture unit beyond its description,
 * worked out with it (eng_unit_decode) and kept as long. */
typedef struct {
    rsx_be_sampler_desc samp;
    u32 texel_ops;           /* eng_unit_texel_ops                             */
    u32 rev;                 /* s_unit_rev when it was decoded                 */
    u8  base_fmt;            /* the format byte without its LN and UN bits     */
    u8  compressed;
    u8  shadow;              /* a depth format's compare function, 0 for none  */
    u8  cube;                /* a cube map (square: see eng_unit_masks_get)    */
    u8  volume;              /* a 3D texture the engine could upload as one    */
    u8  unnorm;              /* texel coordinates, with a size to divide by    */
    u8  video;               /* 8 bits, 256 wide or more                       */
} eng_unit;
static eng_unit s_unit[RSX_DSP_NUM_TEXTURES];
static u32 s_unit_rev;       /* counts the decodes */
static u32 s_units_on;       /* the units switched on, as of eng_units */

static u32 eng_unit_texel_ops(const rsx_dsp_texture* t);

static void eng_unit_decode(u32 u)
{
    rsx_dsp_texture* t = &g.decoded_textures[u];
#ifdef RSX_DRAW_ENGINE_TEXTURE_DECODE_TEST
    s_texture_decodes++;
#endif
    rsx_dsp_get_texture(&g.rsx, u, t);
    g.decoded_textures_valid |= 1u << u;
    eng_unit* n = &s_unit[u];
    n->rev = ++s_unit_rev;
    eng_decode_sampler(t->filter, t->wrap, t->control0, &n->samp);
    n->samp.border = eng_border_class(t->format, t->border_color);
    n->base_fmt = (u8)(t->format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM);
    n->compressed = n->base_fmt == RSX_TEX_FMT_DXT1 || n->base_fmt == RSX_TEX_FMT_DXT23 ||
                    n->base_fmt == RSX_TEX_FMT_DXT45;
    /* Shadow-map units: a depth-format texture (DEPTH24_D8, DEPTH16 and
     * their float variants) whose TEXTURE_ADDRESS carries a compare function
     * (bits 28-31, CELL_GCM_TEXTURE_ZFUNC_*; 0 = NEVER = no comparison). Such
     * a unit returns the comparison result, not the depth (see
     * rsx_fp_set_shadow_units). RSX_NO_SHADOW_CMP=1 turns it off. */
    { static int off = -1; if (off < 0) off = getenv("RSX_NO_SHADOW_CMP") ? 1 : 0;
      const u32 zf = (t->wrap >> 28) & 0xFu;
      n->shadow = (u8)(!off && n->base_fmt >= 0x90u && n->base_fmt <= 0x93u && zf <= 7u ? zf : 0u); }
    /* A cube face is square by construction, so a non-square image cannot be
     * one; the fragment program is compiled against this mask and a
     * texturecube slot filled with a 2D texture is a validation failure, not
     * a wrong pixel. */
    n->cube = t->cubemap && t->width && t->width == t->height;
    /* A 3D texture (SET_TEXTURE_FORMAT dimension 3 with a depth), under
     * eng_texture_upload's own test. */
    n->volume = 0;
    if (!t->cubemap && t->dimension == 3 && t->depth > 1 && t->width && t->height) {
        rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
        n->volume = rsx_texture_mip_chain(t->format, t->width, t->height, t->mipmaps, t->pitch, lv) &&
                    (lv[0].tl.compressed || lv[0].tl.bytes_per_texel);
    }
    n->unnorm = (t->format & RSX_TEX_FMT_UNNORM) && t->width && t->height;
    n->texel_ops = eng_unit_texel_ops(t);
    n->video = (t->format & 0x9Fu) == 0x81u && t->width >= 256;
}

static void eng_get_texture(u32 unit, rsx_dsp_texture* out)
{
#ifdef RSX_DRAW_ENGINE_TEXTURE_DECODE_TEST
    if (s_texture_decode_bypass == 1) {
        s_texture_decodes++;
        rsx_dsp_get_texture(&g.rsx, unit, out);
        return;
    }
#endif
    if (!(g.decoded_textures_valid & (1u << unit))) eng_unit_decode(unit);
    *out = g.decoded_textures[unit];
}

/* The units that are switched on (CONTROL0 bit 31) and that `reads` names,
 * every one of them decoded. */
static u32 eng_units(u32 reads)
{
    u32 stale = ~g.decoded_textures_valid & 0xFFFFu;
#ifdef RSX_DRAW_ENGINE_TEXTURE_DECODE_TEST
    if (s_texture_decode_bypass == 1) stale = 0xFFFFu;
#endif
    u32 on = s_units_on;
    for (u32 m = stale; m; m &= m - 1u) {
        const u32 u = (u32)__builtin_ctz(m);
        on = (on & ~(1u << u)) | ((rsx_dsp_reg(&g.rsx, 0x1A00u + u * 0x20u + 0x0Cu) >> 31) << u);
    }
    s_units_on = on;
    on &= reads;
    for (u32 m = on & stale; m; m &= m - 1u) eng_unit_decode((u32)__builtin_ctz(m));
    return on;
}

#ifdef RSX_DRAW_ENGINE_TEXTURE_DECODE_TEST
void rsx_draw_engine_test_get_texture(u32 unit, rsx_dsp_texture* out)
{ eng_get_texture(unit, out); }
#endif

/* The NV4097 registers whose writes mean more to the engine than the store
 * (rsx_draw_engine_method), by method >> 2: nearly all are 0, so the walker
 * pays one byte load a word for them.
 *  - a texture unit's block or its SIZE1 word: the decode memo above;
 *  - the two scissor registers, counted in rsx.seen[]: one written with a
 *    zero width or height is an empty scissor, one never written is none
 *    (eng_scissor_rect);
 *  - ATTR3's current value in any of its SET_VERTEX_DATA encodings, counted
 *    on its first 4F slot: an explicit current colour is kept as written,
 *    where an unwritten one reads white (rsx_vertex_fetch_default).
 * rsx_dispatch_method does not count writes here, so these are the counts
 * those two readers get. */
enum { ENG_MW_TEXTURE = 1, ENG_MW_COUNT = 2, ENG_MW_ATTR3 = 3 };
static u8 s_method_watch[0x2000u >> 2];

static void eng_method_watch_init(void)
{
    static const u16 attr3[] = {
        0x1C30, 0x1C34, 0x1C38, 0x1C3C,   /* DATA4F */
        0x1530, 0x1534, 0x1538,           /* DATA3F */
        0x1898, 0x189C,                   /* DATA2F */
        0x1E4C,                           /* DATA1F */
        0x190C,                           /* DATA2S */
        0x194C,                           /* DATA4UB */
        0x1998, 0x199C,                   /* DATA4S */
        0x0A98, 0x0A9C,                   /* DATA_SCALED4S */
    };
    memset(s_method_watch, 0, sizeof s_method_watch);
    for (u32 m = 0x1A00u; m < 0x1C00u; m += 4u) s_method_watch[m >> 2] = ENG_MW_TEXTURE;
    for (u32 m = 0x1840u; m < 0x1880u; m += 4u) s_method_watch[m >> 2] = ENG_MW_TEXTURE;
    s_method_watch[M_SCISSOR_HORIZONTAL >> 2] = ENG_MW_COUNT;
    s_method_watch[M_SCISSOR_VERTICAL >> 2] = ENG_MW_COUNT;
    for (u32 i = 0; i < sizeof attr3 / sizeof attr3[0]; i++) s_method_watch[attr3[i] >> 2] = ENG_MW_ATTR3;
}

/* What a packet's word means to rsx_draw_engine_method_run, by method >> 2:
 *  - STORE: the store into the register file and nothing more, here or in the
 *    dispatcher;
 *  - TEXTURE: the store, and the decode memo above when the value changes;
 *  - CONST, PROGRAM: the two upload windows (rsx_dispatch_upload_run);
 *  - BATCH: a draw's vertex or index batch;
 *  - CALL: rsx_draw_engine_method, as for a word on its own.
 * RSX_METHOD_RUNS=0 makes every word a CALL. */
enum { ENG_RUN_STORE = 0, ENG_RUN_TEXTURE, ENG_RUN_CONST, ENG_RUN_PROGRAM, ENG_RUN_BATCH, ENG_RUN_CALL };
static u8 s_run_class[0x2000u >> 2];

static void eng_run_class_init(void)
{
    const char* e = getenv("RSX_METHOD_RUNS");
    if (e && e[0] == '0') { memset(s_run_class, ENG_RUN_CALL, sizeof s_run_class); return; }
    for (u32 m = 0; m < 0x2000u; m += 4u) {
        u8 c = rsx_dispatch_is_store(m) ? ENG_RUN_STORE : ENG_RUN_CALL;
        if (s_method_watch[m >> 2] == ENG_MW_TEXTURE && c == ENG_RUN_STORE) c = ENG_RUN_TEXTURE;
        else if (s_method_watch[m >> 2]) c = ENG_RUN_CALL;
        if (m >= 0x1F00u && m < 0x1F80u) c = ENG_RUN_CONST;
        if (m >= 0x0B80u && m < 0x0C00u) c = ENG_RUN_PROGRAM;
        if (m == 0x1814u || m == 0x1824u) c = ENG_RUN_BATCH;
        s_run_class[m >> 2] = c;
    }
    /* What rsx_draw_engine_method itself looks at: occlusion queries and
     * their fence, and the invalidations RSX_SNAP_STATS counts. */
    static const u16 own[] = { 0x17C8, 0x1800, 0x1D70, 0x1D84 };
    for (u32 i = 0; i < sizeof own / sizeof own[0]; i++) s_run_class[own[i] >> 2] = ENG_RUN_CALL;
    if (getenv("RSX_SNAP_STATS")) s_run_class[0x1FD8u >> 2] = ENG_RUN_CALL;
}

/* Before the store, so the texture memo can compare with what is there. */
static void eng_method_watched(u32 m, u32 arg)
{
    switch (s_method_watch[m >> 2]) {
    case ENG_MW_TEXTURE: eng_texture_decode_invalidate(m, arg); break;
    case ENG_MW_COUNT:   g.rsx.seen[m >> 2]++; break;
    case ENG_MW_ATTR3:   g.rsx.seen[0x1C30u >> 2]++; break;
    default: break;
    }
}

/* A unit's texel conversions for rsx_fp_set_texel_ops: TEXTURE_ADDRESS gamma
 * (bits 20-23, R G B A) and UNSIGNED_REMAP_BIASED expansion (bits 12-15 == 1),
 * on the formats the RSX applies them to (RPCS3 get_format_features: gamma
 * and expansion on the 8-bit and compressed colour formats, expansion alone
 * on depth, X16, Y16_X16 and HILO8, neither on float formats). Expansion
 * skips channels the remap fills with a constant and channels gamma already
 * converts. RSX_NO_TEXEL_OPS=1 turns both off, RSX_NO_TEX_GAMMA=1 gamma only. */
static u32 eng_unit_texel_ops(const rsx_dsp_texture* t)
{
    static int off = -1, no_gamma = -1;
    if (off < 0) { off = getenv("RSX_NO_TEXEL_OPS") ? 1 : 0; no_gamma = getenv("RSX_NO_TEX_GAMMA") ? 1 : 0; }
    if (off) return 0;
    const u32 base = t->format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM;
    int can_gamma = 0, can_expand = 0, wide = 0;
    switch (base) {
    case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87:
    case 0x88: case 0x8B: case 0x8D: case 0x8E: case 0x8F: case 0x97: case 0x9D: case 0x9E:
        can_gamma = can_expand = 1; break;
    case 0x90: case 0x91: case 0x92: case 0x93: case 0x98:
        can_expand = 1; break;
    case 0x94: case 0x95:
        can_expand = 1; wide = 1; break;
    default: break;
    }
    const u32 gamma = can_gamma && !no_gamma ? (t->wrap >> 20) & 0xFu : 0u;
    u32 expand = 0;
    if (can_expand && ((t->wrap >> 12) & 0xFu) == 1u) {
        const u32 r = t->remap & 0xFFFFu;
        const u32 op_r = (r >> 10) & 3u, op_g = (r >> 12) & 3u, op_b = (r >> 14) & 3u, op_a = (r >> 8) & 3u;
        expand = (op_r == 2u ? 1u : 0u) | (op_g == 2u ? 2u : 0u) | (op_b == 2u ? 4u : 0u) | (op_a == 2u ? 8u : 0u);
        expand &= ~gamma;
    }
    if (!gamma && !expand) return 0;
    return gamma | (expand << 4) | (wide ? 0x100u : 0u);
}

/* A fragment program's identity across draws: its structure without the
 * inline constants (which titles patch per draw), as the pipeline log prints
 * it ("fp-struct="). Per-title corrections name programs by it. */
static u64 eng_fp_struct_id(const u8* fp_uc, u32 fp_size)
{
    return fp_uc ? rsx_fp_structural_hash(fp_uc, fp_size, 1469598103934665603ull) : 0;
}

/* RSX_FP_SAT_ALPHA=<fp-struct>[,<fp-struct>...]: clamp those programs' first
 * colour export alpha to [0, 1]. A per-title correction, set by the title's
 * runner: Drakengard 3's point-light shaft mask writes
 * max(distance / radius, behind-the-light)^4 unclamped into an FP16 target,
 * and its composite multiplies the scene by about 0.3 + 1.05 * mask^2 -- the
 * smoky doorway and the windows of the village interior came out 15-70x too
 * bright. Nothing in the microcode or the FP16 path bounds it, and RPCS3 does
 * not either; clamped, the room matches the original by eye. */
static int eng_fp_sat_alpha(const u8* fp_uc, u32 fp_size)
{
    static u64 ids[16]; static int n = -1;
    if (n < 0) {
        n = 0;
        const char* e = getenv("RSX_FP_SAT_ALPHA");
        while (e && *e && n < 16) {
            char* end; const u64 v = strtoull(e, &end, 16);
            if (end == e) break;
            ids[n++] = v;
            e = (*end == ',') ? end + 1 : end;
        }
    }
    if (!n) return 0;
    const u64 id = eng_fp_struct_id(fp_uc, fp_size);
    for (int i = 0; i < n; i++) if (ids[i] == id) return 1;
    return 0;
}

/* RSX_FP_OVERRIDE_DIR=<dir>: a fragment program with a file <dir>/<fp-struct>.hlsl
 * (its structural id, 16 lower-case hex digits) gets that text in place of
 * its translation -- a title's own version of one of its shaders, written
 * against the translation's bindings (the PSInput, rsx_tex/rsx_samp and
 * PSConstants of rsx_fp_decompiler.c's output, which the file starts from).
 * Read at pipeline creation; 1 when *hlsl now holds the file's text. A file
 * that names rsx_hdr_plane writes the backend's HDR plane at its second
 * target (rsx_d3d12_engine.c, rsx_vulkan_encode.inc, rsx_metal_backend.m). */
static int eng_fp_override(const u8* fp_uc, u32 fp_size, char* hlsl, size_t cap)
{
    static const char* dir = (const char*)1;
    if (dir == (const char*)1) { dir = getenv("RSX_FP_OVERRIDE_DIR"); if (dir && !*dir) dir = NULL; }
    if (!dir || !fp_uc) return 0;
    const u64 id = eng_fp_struct_id(fp_uc, fp_size);
    char path[1100];
    snprintf(path, sizeof path, "%s/%016llx.hlsl", dir, (unsigned long long)id);
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    char* text = (char*)malloc(cap);
    size_t n = text ? fread(text, 1, cap, f) : 0;
    fclose(f);
    if (!text || !n || n >= cap) {
        fprintf(stderr, "[rsx engine] fp-struct=%016llx: %s unreadable or too long, the translation kept\n",
                (unsigned long long)id, path);
        free(text);
        return 0;
    }
    text[n] = 0;
    /* RSX_FP_OVERRIDE_DEFINES=<NAME>[,<NAME>...]: "#define NAME 1" above the
     * file's text, for a file that has more than one version of itself; and
     * RSX_HDR_PLANE_PACKED above one that writes the HDR plane, where the
     * backend's plane is the packed one (rsx_draw_backend.hdr_plane_packed). */
    size_t at = 0;
    if (g.be && g.be->hdr_plane_packed && strstr(text, "rsx_hdr_plane")) {
        static const char kPacked[] = "#define RSX_HDR_PLANE_PACKED 1\n";
        memcpy(hlsl, kPacked, sizeof kPacked - 1);
        at = sizeof kPacked - 1;
    }
    const char* defs = getenv("RSX_FP_OVERRIDE_DEFINES");
    while (defs && *defs) {
        const char* end = defs + strcspn(defs, ", ");
        if (end > defs) {
            const int k = snprintf(hlsl + at, cap - at, "#define %.*s 1\n", (int)(end - defs), defs);
            if (k < 0 || (size_t)k >= cap - at) { at = 0; break; }
            at += (size_t)k;
        }
        defs = *end ? end + 1 : end;
    }
    if (at + n >= cap) at = 0;
    memcpy(hlsl + at, text, n);
    hlsl[at + n] = 0;
    free(text);
    static u64 said[32]; static u32 nsaid;
    int seen = 0;
    for (u32 i = 0; i < nsaid; i++) seen |= said[i] == id;
    if (!seen && nsaid < 32) {
        said[nsaid++] = id;
        fprintf(stderr, "[rsx engine] fp-struct=%016llx: %s in place of its translation\n", (unsigned long long)id, path);
    }
    return 1;
}

/* ---- pipelines ----------------------------------------------------------- */

static u32 eng_vtex_mask(void)
{
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_VERTEX_TEXTURES; u++) {
        const u32 base = 0x0900u + u * 0x20u;   /* as rsx_dsp_get_vertex_texture reads it */
        if (!(rsx_dsp_reg(&g.rsx, base + 0x0Cu) >> 31)) continue;
        const u32 rect = rsx_dsp_reg(&g.rsx, base + 0x18u);
        if ((rect >> 16) && (rect & 0xFFFFu)) mask |= 1u << u;
    }
    return mask;
}

/* What the fragment program is compiled against beyond its own words: which of
 * the units it samples are shadow maps, cube maps, 3D textures, addressed in
 * texels, or converted as they are read. Worked out again only when a unit
 * was decoded anew or other units are sampled, and given a number (`id`) that
 * is the same for the same content: 0 when there is no room for another. */
typedef struct {
    u32 cube, volume, shadow, unnorm, texop;
    u8  funcs[16];
    u32 unnorm_dim[16][2], unnorm_depth[16], texel_ops[16];
} eng_unit_masks;

/* A set of byte records of one size, each with a number from 1 up: equal
 * records have the same one. */
typedef struct { u8* items; u32* slots; u32 n, size, max; } eng_set;
static u64 eng_vc_hash(const u8* p, size_t n, u64 seed);
static u32 eng_set_id(eng_set* s, const void* item)
{
    if (!s->items) {
        s->items = (u8*)malloc((size_t)s->size * s->max);
        s->slots = (u32*)calloc((size_t)s->max * 2u, sizeof(u32));
        if (!s->items || !s->slots) { free(s->items); free(s->slots); s->items = NULL; s->slots = NULL; return 0; }
        s->n = 0;
    }
    const u64 h = eng_vc_hash((const u8*)item, s->size, 0x9E3779B97F4A7C15ull);
    const u32 m = s->max * 2u - 1u;         /* max is a power of two */
    u32 i = (u32)(h ^ (h >> 32)) & m;
    for (; s->slots[i]; i = (i + 1u) & m)
        if (!memcmp(s->items + (size_t)(s->slots[i] - 1u) * s->size, item, s->size)) return s->slots[i];
    if (s->n >= s->max) return 0;
    memcpy(s->items + (size_t)s->n * s->size, item, s->size);
    s->slots[i] = ++s->n;
    return s->n;
}
static void eng_set_free(eng_set* s)
{
    free(s->items); free(s->slots);
    s->items = NULL; s->slots = NULL; s->n = 0;
}
static eng_set s_um_set = { NULL, NULL, 0, sizeof(eng_unit_masks), 1024u };
static eng_set s_rs_set = { NULL, NULL, 0, sizeof(rsx_be_render_state), 4096u };

/* Texel-addressed units (RSX_TEX_FMT_UNNORM): the decompiler scales their
 * coordinates by 1/size. The D3D12 path patched this in; this engine never
 * did, so every post-process pass that samples a render target in texels
 * -- downsampling, blur, bloom, the luminance chain -- read coordinates
 * hundreds of times out of range and got one clamped edge texel. The
 * near-black luminance then drove Drakengard 3's exposure up until the
 * village interior washed out to white. RSX_NO_UNNORM=1 turns it off.
 * A volume unit (Texture3D) is sampled with three coordinates, all in
 * texels, so it is divided by its depth too (RPCS3's texture cache scales
 * a 3D texture's r by 1/depth the same way); its depth is kept apart
 * (unnorm_depth) so the key of every 2D-only pipeline stays as it was. */
static const eng_unit_masks* eng_unit_masks_get(u32* id);
static int eng_render_states_kept(void) { return s_rs_set.items != NULL; }
static u32 eng_render_state_id(const rsx_be_render_state* rs)
{
    rsx_be_render_state k = *rs;   /* zeroed before it was decoded: its bytes are its fields */
    k.alpha_ref_raw = k.alpha_ref_format = 0;
    return eng_set_id(&s_rs_set, &k);
}

static const eng_unit_masks* eng_unit_masks_get(u32* id)
{
    static struct { int valid; u32 rev, units, vol_ok, id; eng_unit_masks m; } um;
    static int no_unnorm = -1;
    if (no_unnorm < 0) no_unnorm = getenv("RSX_NO_UNNORM") ? 1 : 0;
    const u32 units = eng_units(eng_fp_reads());
    /* Volumes only when the backend can create one: otherwise the first slice
     * stays a 2D texture and the program samples it in 2D, as before. The
     * units sink_bind_textures binds, so the program declares a Texture3D
     * exactly where one is bound. */
    const u32 vol_ok = g.be->texture_create_3d && g.be->texture_upload_3d;
    if (um.valid && um.rev == s_unit_rev && um.units == units && um.vol_ok == vol_ok && s_um_set.items) {
        *id = um.id;
        return &um.m;
    }
    eng_unit_masks* o = &um.m;
    memset(o, 0, sizeof *o);
    for (u32 m = units; m; m &= m - 1u) {
        const u32 u = (u32)__builtin_ctz(m), bit = 1u << u;
        const eng_unit* n = &s_unit[u];
        const rsx_dsp_texture* t = &g.decoded_textures[u];
        if (n->cube) o->cube |= bit;
        if (n->volume && vol_ok) o->volume |= bit;
        if (n->shadow) { o->shadow |= bit; o->funcs[u] = n->shadow; }
        if (n->texel_ops) { o->texop |= bit; o->texel_ops[u] = n->texel_ops; }
        if (n->unnorm && !no_unnorm && !(o->cube & bit)) {
            const int volume = (o->volume & bit) != 0;
            if (volume && !t->depth) continue;
            o->unnorm |= bit; o->unnorm_dim[u][0] = t->width; o->unnorm_dim[u][1] = t->height;
            if (volume) o->unnorm_depth[u] = t->depth;
        }
    }
    um.valid = 1; um.rev = s_unit_rev; um.units = units; um.vol_ok = vol_ok;
    um.id = *id = eng_set_id(&s_um_set, o);
    return o;
}

/* User clip planes. NV4097_SET_USER_CLIP_PLANE_CONTROL (0x1478) holds one
 * 4-bit op per plane (bits 0..23, planes 0..5): 0 disabled, 1 ENABLE_LT, 2
 * ENABLE_GE. The vertex program writes the six distances into o[5].yzw and
 * o[6].yzw (o[5].x is fog, o[6].x the point size). As RPCS3 does
 * (fill_user_clip_data + the VP reg_table): GE keeps d >= 0 (factor +1), LT
 * keeps d <= 0 (factor -1), a disabled plane never clips. A planar
 * reflection clips its mirrored scene at the mirror plane this way; ignored,
 * everything behind the plane was drawn into the reflection.
 * Returns the op per plane, two bits each (0 = no plane enabled), the form
 * rsx_vp_apply_user_clip takes. It changes the vertex program the decompiler
 * makes, so it is pipeline identity and part of the guest pipeline list.
 * PS3RECOMP_ENG_USER_CLIP=0 ignores the register (the old behaviour). */
static u32 eng_user_clip_key(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_USER_CLIP"); on = e ? atoi(e) : 1; }
    if (!on) return 0;
    const u32 ctl = rsx_dsp_reg(&g.rsx, 0x1478u);
    u32 key = 0;
    for (u32 p = 0; p < 6; p++) {
        const u32 op = (ctl >> (p * 4u)) & 0xFu;
        if (op == 1u || op == 2u) key |= op << (p * 2u);
    }
    return key;
}

/* Are both of the guest's own programs resident? One answer, used by the
 * layout and by the pipeline, because they must not disagree: the built-in
 * program declares all sixteen inputs, so narrowing the layout for it would
 * leave the pipeline's vertex descriptor short of what the shader reads. */
/* What every draw would otherwise work out again from the resident vertex
 * program -- its size, the inputs it reads, its hash -- for as long as no
 * program word is uploaded (rsx.vp_gen) and the start slot stays put.
 * RSX_VP_INFO_NOCACHE=1 recomputes them on every draw. */
static struct {
    int valid;
    u32 gen, start, instrs;
    int mask_valid; u32 input_mask;
    int hash_valid; u64 hash;
    int bb_valid, bb_used;   /* rsx_vp_uses_branch_bits */
    int view_valid, view;    /* reads the view-projection constants (eng_view_first) */
    int rows_valid; rsx_vs_rows rows; /* the constant rows it can read (eng_vp_rows_scan) */
    u32 id;                  /* the known program's (eng_vp_known), 0 none */
} s_vpi;

/* The constant rows a vertex program can read, as runs: every row a source
 * of type constant names (D1 const_src; the three sources' assembly as in
 * rsx_vp_decompiler.c). A constant source indexed
 * with an address register (D3 index_const) can read any row: n = 0, all of
 * them, as for more runs than RSX_VS_ROW_RUNS. Every instruction the
 * decompiler sees (instrs, through the END) is looked at. The tail rows after them (the
 * viewport transform, the point size) are every program's and not counted.
 * UE3's programs read a few rows near 0 and its view constants near 464:
 * 16 rows in 3 runs at the median, against the block's 512. */
static void eng_vp_rows_scan(const u8* uc, u32 instrs, rsx_vs_rows* out)
{
    u32 used[RSX_DSP_NUM_CONSTANTS / 32u];
    u32 n = 0;
    u64 sig = 0xcbf29ce484222325ull;
    memset(used, 0, sizeof used);
    memset(out, 0, sizeof *out);
    for (u32 i = 0; i < instrs; i++) {
        const u8* w = uc + (size_t)i * 16u;
        const u32 d1 = (u32)w[4] | ((u32)w[5] << 8) | ((u32)w[6] << 16) | ((u32)w[7] << 24);
        const u32 d2 = (u32)w[8] | ((u32)w[9] << 8) | ((u32)w[10] << 16) | ((u32)w[11] << 24);
        const u32 d3 = (u32)w[12] | ((u32)w[13] << 8) | ((u32)w[14] << 16) | ((u32)w[15] << 24);
        const u32 src0 = ((d2 >> 23) & 0x1FFu) | ((d1 & 0xFFu) << 9);
        const u32 src1 = (d2 >> 6) & 0x1FFFFu;
        const u32 src2 = ((d3 >> 21) & 0x7FFu) | ((d2 & 0x3Fu) << 11);
        const u32 c = ((d1 >> 12) & 0x3FFu) & (RSX_DSP_NUM_CONSTANTS - 1u);
        if ((src0 & 3u) == 3u || (src1 & 3u) == 3u || (src2 & 3u) == 3u) {
            if ((d3 >> 1) & 1u) return;                  /* indexed: all rows */
            used[c >> 5] |= 1u << (c & 31u);
        }
    }
    for (u32 c = 0; c < RSX_DSP_NUM_CONSTANTS;) {
        u32 lo;
        if (!((used[c >> 5] >> (c & 31u)) & 1u)) { c++; continue; }
        lo = c;
        while (c < RSX_DSP_NUM_CONSTANTS && ((used[c >> 5] >> (c & 31u)) & 1u)) c++;
        if (n == RSX_VS_ROW_RUNS) { memset(out, 0, sizeof *out); return; }
        out->lo[n] = (u16)lo;
        out->cnt[n] = (u16)(c - lo);
        sig = (sig ^ (((u64)lo << 16) | (c - lo))) * 0x100000001b3ull;
        n++;
    }
    if (!n) {                                               /* reads no constant: one empty run */
        out->lo[0] = 0; out->cnt[0] = 0; n = 1;
        sig = (sig ^ 0xFFFFFFFFull) * 0x100000001b3ull;
    }
    out->n = n;
    out->sig = sig ? sig : 1u;
}

/* The vertex programs seen before, by their words: what s_vpi holds about
 * each, so that a program uploaded again -- a title uploads the one it is
 * about to use, the same few hundred over and over -- is looked up instead of
 * worked out again. Found by a hash of its words and then compared word for
 * word. RSX_VP_KNOWN=0 works every upload out again. */
typedef struct eng_vprog {
    struct eng_vprog* next;
    u64 h, hash;
    u32 id, instrs, input_mask;
    int bb_used;
    rsx_vs_rows rows;        /* eng_vp_rows_scan */
    u32 words[];             /* instrs * 4 */
} eng_vprog;
#define ENG_VPROG_BUCKETS 1024u
#define ENG_VPROG_MAX     4096u
static eng_vprog* s_vprog[ENG_VPROG_BUCKETS];
static u32 s_vprog_n;

static inline u64 eng_vc_mum(u64 a, u64 b);
static u32 eng_vp_input_mask(const u8* uc, u32 instrs);

static const eng_vprog* eng_vp_known(const u32* uc, u32 max_instrs)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_VP_KNOWN"); on = !(e && e[0] == '0'); }
    if (!on || eng_slow()) return NULL;
    u64 h = 0xa0761d6478bd642full;
    u32 n = 0, end = 0;
    while (n < max_instrs && !end) {
        u64 w[2];
        memcpy(w, uc + (size_t)n * 4u, 16);
        h = eng_vc_mum(w[0] ^ h ^ 0xe7037ed1a0b428dbull, w[1] ^ 0x8ebc6af09c88c6e3ull);
        end = uc[(size_t)n * 4u + 3u] & 1u;   /* D3.end */
        n++;
    }
    if (!end) return NULL;
    eng_vprog** head = &s_vprog[(u32)(h ^ (h >> 32)) & (ENG_VPROG_BUCKETS - 1u)];
    for (eng_vprog* p = *head; p; p = p->next)
        if (p->h == h && p->instrs == n && !memcmp(p->words, uc, (size_t)n * 16u)) return p;
    if (s_vprog_n >= ENG_VPROG_MAX) return NULL;
    eng_vprog* p = (eng_vprog*)malloc(sizeof *p + (size_t)n * 16u);
    if (!p) return NULL;
    memcpy(p->words, uc, (size_t)n * 16u);
    p->h = h;
    p->instrs = n;
    p->input_mask = eng_vp_input_mask((const u8*)uc, n);
    p->hash = eng_fnv1a(uc, n * 16u, 1469598103934665603ull);
    p->bb_used = rsx_vp_uses_branch_bits((const u8*)uc, n * 16u) ? 1 : 0;
    eng_vp_rows_scan((const u8*)uc, n, &p->rows);
    p->id = ++s_vprog_n;
    p->next = *head;
    *head = p;
    return p;
}

static void eng_vp_known_forget(void)
{
    for (u32 i = 0; i < ENG_VPROG_BUCKETS; i++)
        while (s_vprog[i]) {
            eng_vprog* p = s_vprog[i];
            s_vprog[i] = p->next;
            free(p);
        }
    s_vprog_n = 0;
}

static int eng_vp_info_current(u32 start)
{
    static int off = -1;
    if (off < 0) off = getenv("RSX_VP_INFO_NOCACHE") ? 1 : 0;
    if (!off && s_vpi.valid && s_vpi.gen == g.rsx.vp_gen && s_vpi.start == start)
        return 1;
    s_vpi.valid = 0;
    s_vpi.mask_valid = s_vpi.hash_valid = s_vpi.bb_valid = s_vpi.view_valid = s_vpi.rows_valid = 0;
    s_vpi.id = 0;
    return 0;
}

/* Whether the resident vertex program reads the title's view-projection
 * constants: a draw of the view, when it also tests depth into a target the
 * size of the frame (see rsx_view_constants_set). */
static int eng_vp_reads_view(const u8* vp_uc, u32 vp_instrs)
{
    const int first = eng_view_first();
    if (first < 0 || !vp_uc || !vp_instrs) return 0;
    if (s_vpi.valid && s_vpi.view_valid) return s_vpi.view;
    const int v = rsx_vp_reads_constants(vp_uc, vp_instrs * 16u, (u32)first, 4u) ? 1 : 0;
    if (s_vpi.valid) { s_vpi.view = v; s_vpi.view_valid = 1; }
    return v;
}

/* SET_TRANSFORM_BRANCH_BITS (0x1FF8) for a vertex program that tests it with
 * BRB or CLB, 0 for one that does not: the decompiler bakes the outcome into
 * the program (rsx_vp_set_branch_bits), so the bits are pipeline identity
 * only where they are read. Whether the program reads them is kept with the
 * rest of what is known about the resident program (s_vpi). */
static u32 eng_vp_branch_bits(const u8* vp_uc, u32 vp_instrs)
{
    int used;
    if (s_vpi.valid && s_vpi.bb_valid) {
        used = s_vpi.bb_used;
    } else {
        used = rsx_vp_uses_branch_bits(vp_uc, vp_instrs * 16u) ? 1 : 0;
        if (s_vpi.valid) { s_vpi.bb_used = used; s_vpi.bb_valid = 1; }
    }
    return used ? rsx_dsp_reg(&g.rsx, 0x1FF8u) : 0u;
}

/* The answer for the draw being issued: the layout, the pipeline and the
 * snapshot check each ask, and nothing a draw does changes it. s_draw_open
 * is set by sink_end around the draw, so a question asked outside one is
 * answered afresh. */
static int s_draw_open;
static struct { int valid, ret; const u8* vp; u32 vp_instrs; const u8* fp; u32 fp_size;
                int tex_valid; u32 tex;
                int scanned, scan_ok; u64 fp_key;
                const rsx_fp_program* known; } s_progs;

/* The draw's fragment program among those seen before (rsx_fp_program_known),
 * its constants in g.fp_constants; NULL for one that has to be scanned.
 * RSX_FP_KNOWN=0 scans every draw's. RSX_FP_KNOWN_CHECK=1 scans them all the
 * same and reports any that differs from what was kept. */
static const rsx_fp_program* eng_fp_known(const u8* uc, u32 location, u32 offset)
{
    static int on = -1, check = 0;
    if (on < 0) {
        const char* e = getenv("RSX_FP_KNOWN");
        on = !(e && e[0] == '0');
        check = getenv("RSX_FP_KNOWN_CHECK") ? 1 : 0;
    }
    if (!on) return NULL;
    const rsx_fp_program* p = rsx_fp_program_known(uc, ENG_FP_MAX_BYTES, ((u64)location << 32) | offset,
                                                   &g.fp_constants);
    if (p && check) {
        static rsx_fp_constant_block cb;
        static unsigned long long n, bad;
        u64 key = 0; u32 tex = ~0u;
        const u32 size = rsx_fp_program_size(uc, ENG_FP_MAX_BYTES);
        const int count = rsx_fp_scan(uc, size, &cb, &key, &tex);
        n++;
        if (size != p->size || key != p->key || tex != p->tex || count != (int)g.fp_constants.count ||
            memcmp(cb.values, g.fp_constants.values, (size_t)g.fp_constants.count * 16u)) {
            if (bad++ < 20)
                fprintf(stderr, "[fp-known] MISMATCH frame %u at %u:%08X: size %u/%u constants %d/%u\n", g.frames,
                        location, offset, size, p->size, count, g.fp_constants.count);
        }
        if ((n & 0x3FFF) == 0)
            fprintf(stderr, "[fp-known] %llu programs checked, %llu wrong\n", n, bad);
    }
    return p;
}

static int eng_guest_programs_uncached(const u8** out_vp, u32* out_vp_instrs,
                                       const u8** out_fp, u32* out_fp_size,
                                       const rsx_fp_program** out_known);
static int eng_guest_programs(const u8** out_vp, u32* out_vp_instrs,
                              const u8** out_fp, u32* out_fp_size)
{
    if (!s_draw_open || eng_slow())
        return eng_guest_programs_uncached(out_vp, out_vp_instrs, out_fp, out_fp_size, NULL);
    if (!s_progs.valid) {
        s_progs.known = NULL;
        s_progs.ret = eng_guest_programs_uncached(&s_progs.vp, &s_progs.vp_instrs,
                                                  &s_progs.fp, &s_progs.fp_size, &s_progs.known);
        s_progs.valid = 1;
        /* The fragment program's one pass, here where the draw first asks:
         * its constants (into g.fp_constants, which only this draw reads),
         * its pipeline key and the units it samples. */
        s_progs.scanned = 0;
        if (s_progs.known) {
            s_progs.scan_ok = s_progs.scanned = 1;
            s_progs.fp_key = s_progs.known->key;
            if (s_progs.known->tex != ~0u) { s_progs.tex = s_progs.known->tex; s_progs.tex_valid = 1; }
        } else if (s_progs.fp && s_progs.fp_size) {
            u32 tex = ~0u;
            s_progs.scan_ok = rsx_fp_scan(s_progs.fp, s_progs.fp_size, &g.fp_constants, &s_progs.fp_key, &tex) >= 0;
            s_progs.scanned = 1;
            if (tex != ~0u) { s_progs.tex = tex; s_progs.tex_valid = 1; }
        }
    }
    if (out_vp) *out_vp = s_progs.vp;
    if (out_vp_instrs) *out_vp_instrs = s_progs.vp_instrs;
    if (out_fp) *out_fp = s_progs.fp;
    if (out_fp_size) *out_fp_size = s_progs.fp_size;
    return s_progs.ret;
}

/* The texture units the draw's fragment program samples. A unit can stay
 * switched on with a stale binding from an earlier pass (a shadow pass keeps
 * its map bound); binding it anyway cost a cache check and a hash or an
 * upload, a depth target's resolve on an MSAA run, and a pipeline variant
 * for its type. Units not sampled are left unbound and out of the program's
 * texture masks. The built-in program, and RSX_BIND_UNREAD=1 or
 * RSX_ENGINE_SLOW=1, take every unit that is on, as before. */
int g_rsx_bind_unread = -1;   /* DOD3_AB=texreads switches it in a run */
static u32 eng_fp_reads(void)
{
    if (g_rsx_bind_unread < 0) g_rsx_bind_unread = getenv("RSX_BIND_UNREAD") ? 1 : 0;
    if (g_rsx_bind_unread || eng_slow()) return 0xFFFFu;
    if (s_draw_open && s_progs.tex_valid) return s_progs.tex;
    const u8* vp = NULL; const u8* fp = NULL; u32 vn = 0, fs = 0;
    if (s_draw_open) {   /* the lookup's scan may have answered */
        eng_guest_programs(&vp, &vn, &fp, &fs);
        if (s_progs.tex_valid) return s_progs.tex;
    }
    const u32 m = eng_guest_programs(&vp, &vn, &fp, &fs) && fp ? rsx_fp_texture_mask(fp, fs) : 0xFFFFu;
    if (s_draw_open) { s_progs.tex = m; s_progs.tex_valid = 1; }
    return m;
}

static int eng_guest_programs_uncached(const u8** out_vp, u32* out_vp_instrs,
                                       const u8** out_fp, u32* out_fp_size,
                                       const rsx_fp_program** out_known)
{
    const rsx_fp_program* known = NULL;
    const u8* vp_uc = NULL;
    u32 vp_instrs = 0;
    const u32 start = rsx_dsp_vp_start(&g.rsx);
    if (start < RSX_DSP_VP_INSTR) {
        vp_uc = (const u8*)(g.rsx.vp + start * 4);
        if (eng_vp_info_current(start)) {
            vp_instrs = s_vpi.instrs;
        } else {
            const eng_vprog* p = eng_vp_known(g.rsx.vp + start * 4u, RSX_DSP_VP_INSTR - start);
            vp_instrs = p ? p->instrs : rsx_vp_program_size_instrs(
                vp_uc, (RSX_DSP_VP_INSTR - start) * 16u);
            s_vpi.valid = 1;
            s_vpi.gen = g.rsx.vp_gen;
            s_vpi.start = start;
            s_vpi.instrs = vp_instrs;
            if (p) {
                s_vpi.mask_valid = s_vpi.hash_valid = s_vpi.bb_valid = s_vpi.rows_valid = 1;
                s_vpi.input_mask = p->input_mask;
                s_vpi.hash = p->hash;
                s_vpi.bb_used = p->bb_used;
                s_vpi.rows = p->rows;
                s_vpi.id = p->id;
            }
        }
    }

    /* A zero SET_SHADER_PROGRAM is "none", not "the program at offset 0": the
     * register carries the location in its low two bits, so a real program can
     * never read back as zero. */
    const u8* fp_uc = NULL;
    u32 fp_size = 0;
    if (rsx_dsp_reg(&g.rsx, 0x08E4)) {
        u32 fp_loc = 0;
        const u32 fp_off = rsx_dsp_fragment_program(&g.rsx, &fp_loc);
        fp_uc = eng_guest_ptr(NULL, fp_loc, fp_off, 16);
        /* in tiled main memory: as far as the size scan may look, detiled */
        const int fp_tiled = fp_uc && eng_tiled(fp_loc, fp_off, ENG_FP_MAX_BYTES);
        if (fp_tiled) fp_uc = eng_fetch_detiled(fp_loc, fp_off, ENG_FP_MAX_BYTES);
        if (fp_uc && !fp_tiled && out_known) known = eng_fp_known(fp_uc, fp_loc, fp_off);
        fp_size = known ? known->size : fp_uc ? rsx_fp_program_size(fp_uc, ENG_FP_MAX_BYTES) : 0;
        if (fp_size && !fp_tiled) fp_uc = eng_guest_ptr(NULL, fp_loc, fp_off, fp_size);
        if (!fp_uc) { fp_size = 0; known = NULL; }
    }
    if (out_known) *out_known = known;

    if (out_vp) *out_vp = vp_uc;
    if (out_vp_instrs) *out_vp_instrs = vp_instrs;
    if (out_fp) *out_fp = fp_uc;
    if (out_fp_size) *out_fp_size = fp_size;
    return vp_instrs && fp_size;
}

/* The layout the active vertex program actually reads. An uncertain analysis
 * falls back to all sixteen registers (rsx_live_draw.c:3625-3643). */
static u32 eng_vp_input_mask(const u8* uc, u32 instrs)
{
    rsx_vp_input_analysis analysis = { 0xFFFFu, 0 };
    if (rsx_vp_analyze_inputs(uc, instrs * 16u, &analysis) == (int)instrs &&
        analysis.exact && analysis.input_mask)
        return analysis.input_mask;
    return 0xFFFFu;
}

static void eng_vertex_layout(rsx_vertex_layout_plan* layout)
{
    u32 mask = 0xFFFFu;
    const u8* uc = NULL;
    u32 instrs = 0;
    if (eng_guest_programs(&uc, &instrs, NULL, NULL)) {
        if (s_vpi.valid && s_vpi.mask_valid) {
            mask = s_vpi.input_mask;
        } else {
            mask = eng_vp_input_mask(uc, instrs);
            if (s_vpi.valid) { s_vpi.input_mask = mask; s_vpi.mask_valid = 1; }
        }
    }
    /* A plan depends on the mask alone: the last one again when it is the same. */
    static rsx_vertex_layout_plan last;
    static int have;
    if (!have || last.mask != mask) { rsx_vertex_layout_plan_init(&last, mask); have = 1; }
    *layout = last;
}

/* What a draw runs before a title has loaded programs of its own.
 *
 * The reference engine has no fallback and drops such a draw, because a title
 * always has both programs resident by the time it draws anything. A general
 * toolkit does not get to assume that: the host harness's fixed-function modes
 * are exactly this case, and so is the first frame of a title that clears and
 * flips before its first SET_TRANSFORM_PROGRAM. It is written in the same HLSL
 * shape the decompilers emit -- ATTRn inputs, the COLOR0/TEXCOORD varyings, the
 * VPConst block and the viewport epilogue -- so it goes through the one
 * pipeline_create the backend already implements rather than needing a second
 * entry point for a built-in shader.
 *
 * Vertex constant rows 0..3 are the transform when the guest programmed them
 * and identity when it did not: an all-zero matrix would collapse every vertex
 * onto the origin. */
static const char* const kEngFixedVS =
"struct VSInput {\n"
"    float4 a0:ATTR0;  float4 a1:ATTR1;  float4 a2:ATTR2;  float4 a3:ATTR3;\n"
"    float4 a4:ATTR4;  float4 a5:ATTR5;  float4 a6:ATTR6;  float4 a7:ATTR7;\n"
"    float4 a8:ATTR8;  float4 a9:ATTR9;  float4 a10:ATTR10; float4 a11:ATTR11;\n"
"    float4 a12:ATTR12; float4 a13:ATTR13; float4 a14:ATTR14; float4 a15:ATTR15;\n"
"};\n"
"struct VSOutput {\n"
"    float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1;\n"
"    float4 fog:FOG;\n"
"    float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
"    float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7;\n"
"    float4 t8:TEXCOORD8; float4 t9:TEXCOORD9;\n"
RSX_VP_HLSL_PSIZE_MEMBER
"};\n"
"cbuffer VPConst : register(b0) {\n"
"    float4 vp_c[512];\n"
"    float4 vp_posscale;\n"
"    float4 vp_posoffset;\n"
RSX_VP_HLSL_PSIZE_ROW
"};\n"
RSX_VP_HLSL_PSIZE_FUNC
"VSOutput main(VSInput input) {\n"
"    float4 _p = float4(dot(vp_c[0], input.a0), dot(vp_c[1], input.a0),\n"
"                       dot(vp_c[2], input.a0), dot(vp_c[3], input.a0));\n"
"    float _m = dot(abs(vp_c[0]), 1.0) + dot(abs(vp_c[1]), 1.0)\n"
"             + dot(abs(vp_c[2]), 1.0) + dot(abs(vp_c[3]), 1.0);\n"
"    if (_m == 0.0) _p = input.a0;\n"
"    VSOutput Out;\n"
"    Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);\n"
"    Out.col0 = input.a3; Out.col1 = float4(0,0,0,1); Out.fog = (float4)0;\n"
"    Out.t0 = input.a8; Out.t1 = (float4)0; Out.t2 = (float4)0; Out.t3 = (float4)0;\n"
"    Out.t4 = (float4)0; Out.t5 = (float4)0; Out.t6 = (float4)0; Out.t7 = (float4)0;\n"
"    Out.t8 = (float4)0; Out.t9 = (float4)0;\n"
/* No vertex program, so no o[6]: always the guest's register, whatever the
 * output mask a previous program left says. */
RSX_VP_HLSL_PSIZE_STORE("vp_pointsize.x")
"    return Out;\n"
"}\n";

static const char* const kEngFixedPS =
"struct PSInput {\n"
"    float4 position : SV_POSITION; float4 col0 : COLOR0; float4 col1 : COLOR1;\n"
"    float4 fog : FOG;\n"
"    float4 tc0:TEXCOORD0; float4 tc1:TEXCOORD1; float4 tc2:TEXCOORD2; float4 tc3:TEXCOORD3;\n"
"    float4 tc4:TEXCOORD4; float4 tc5:TEXCOORD5; float4 tc6:TEXCOORD6; float4 tc7:TEXCOORD7;\n"
"    float4 tc8:TEXCOORD8; float4 tc9:TEXCOORD9;\n"
"};\n"
"float4 main(PSInput input) : SV_TARGET { return input.col0; }\n";

/* The pipeline for this draw, built once per distinct key. A negative result
 * is cached too (handle 0), so a program pair that will not translate is not
 * retried on every draw of every frame. */
/* ---- asynchronous pipeline builds ------------------------------------------
 *
 * A pipeline the cache has not seen means translating its programs (HLSL ->
 * SPIR-V -> MSL) and compiling them, and the first time on a machine that is
 * 200-450 ms a pipeline: Drakengard 3 froze for 0.7 s entering an area with a
 * handful of new effects. The walker now hands the build to a worker and
 * waits for it out of a budget of RSX_ASYNC_WAIT_MS a frame (default 8) -- a
 * cached shader is ready well inside that, so nothing changes for it -- and
 * a slow one is skipped until it is ready: the effect appears a few frames
 * late, the first time, instead of the game stopping. An opaque draw is not
 * skipped but waits for its build (eng_pipe_must_wait: skipped, it showed
 * black). RSX_ASYNC_SHADERS=0 builds on the walker as
 * before. Metal, D3D12 and Vulkan: their pipeline_create are thread-safe. On
 * where one of them is what a port runs on: macOS, Windows, the consoles and
 * Linux. Linux had been left out, and there every new pipeline stopped the
 * walker: on a Steam Deck with no caches, Drakengard 3's start and first
 * battle built 204 pipelines in 10.1 s (glslang about 30 ms each, RADV about
 * 20), 22 frames of 100 ms or more; built here, 8, all of them loads. */
#if defined(__APPLE__) || defined(_WIN32) || defined(PS3RECOMP_HOST_CONSOLE) || defined(__linux__)
#define ENG_ASYNC_BUILDS 1
#if defined(_WIN32)
/* The pthread names the worker was written with, over Win32: an SRW lock,
 * condition variables and CreateThread. The timed wait takes a deadline the
 * caller computed with timespec_get, so it is converted to a span here. */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef SRWLOCK pj_mutex_t;
typedef CONDITION_VARIABLE pj_cond_t;
typedef HANDLE pj_thread_t;
#define PJ_MUTEX_INIT SRWLOCK_INIT
#define PJ_COND_INIT  CONDITION_VARIABLE_INIT
static void pj_lock(pj_mutex_t* m)   { AcquireSRWLockExclusive(m); }
static void pj_unlock(pj_mutex_t* m) { ReleaseSRWLockExclusive(m); }
static void pj_wait(pj_cond_t* c, pj_mutex_t* m) { SleepConditionVariableSRW(c, m, INFINITE, 0); }
static int  pj_timedwait(pj_cond_t* c, pj_mutex_t* m, const struct timespec* dl)
{
    struct timespec now; timespec_get(&now, TIME_UTC);
    long long ms = (long long)(dl->tv_sec - now.tv_sec) * 1000LL + (dl->tv_nsec - now.tv_nsec) / 1000000LL;
    if (ms <= 0) return 1;
    return SleepConditionVariableSRW(c, m, (DWORD)ms, 0) ? 0 : 1;
}
static void pj_signal(pj_cond_t* c)    { WakeConditionVariable(c); }
static void pj_broadcast(pj_cond_t* c) { WakeAllConditionVariable(c); }
#else
#include <pthread.h>
typedef pthread_mutex_t pj_mutex_t;
typedef pthread_cond_t  pj_cond_t;
typedef pthread_t       pj_thread_t;
#define PJ_MUTEX_INIT PTHREAD_MUTEX_INITIALIZER
#define PJ_COND_INIT  PTHREAD_COND_INITIALIZER
static void pj_lock(pj_mutex_t* m)   { pthread_mutex_lock(m); }
static void pj_unlock(pj_mutex_t* m) { pthread_mutex_unlock(m); }
static void pj_wait(pj_cond_t* c, pj_mutex_t* m) { pthread_cond_wait(c, m); }
static int  pj_timedwait(pj_cond_t* c, pj_mutex_t* m, const struct timespec* dl) { return pthread_cond_timedwait(c, m, dl); }
static void pj_signal(pj_cond_t* c)    { pthread_cond_signal(c); }
static void pj_broadcast(pj_cond_t* c) { pthread_cond_broadcast(c); }
#endif

/* ---- the query fence without the wait (RSX_QUERY_ASYNC, rsx_query_fence.h) --
 * Chapter 5's "One" on an M1 Pro spent 16 of a 20 ms frame with the walker
 * waiting at that fence while the GPU ran, the GPU then idle while the
 * walker recorded the rest. The counts and the held label land from the
 * backend (eng_fence_land); the walker's writes after it wait in
 * eng_fence_drain. DOD3_AB=queryasync switches it in a run. */
int g_rsx_query_async = -1;
rsx_vs_rows g_rsx_vs_rows;
int g_rsx_vs_cb_trim = -1;
static pj_mutex_t s_fence_mu = PJ_MUTEX_INIT;
static pj_cond_t  s_fence_cv = PJ_COND_INIT;
typedef struct eng_fence { u32 ea, val; void* copies; } eng_fence;
static void eng_fence_land(void* arg)
{
    eng_fence* f = (eng_fence*)arg;
    g_rsx_qfence.land(f->ea, f->val, f->copies);     /* the title's copies, then the label */
    free(f);
    pj_lock(&s_fence_mu);
    __atomic_sub_fetch(&g_rsx_qfence.pending, 1, __ATOMIC_ACQ_REL);
    pj_broadcast(&s_fence_cv);
    pj_unlock(&s_fence_mu);
}
static void eng_fence_drain(void)
{
    if (!__atomic_load_n(&g_rsx_qfence.pending, __ATOMIC_ACQUIRE)) return;
    pj_lock(&s_fence_mu);
    while (__atomic_load_n(&g_rsx_qfence.pending, __ATOMIC_ACQUIRE)) pj_wait(&s_fence_cv, &s_fence_mu);
    pj_unlock(&s_fence_mu);
}
static int eng_query_async(void)
{
    if (g_rsx_query_async < 0) { const char* e = getenv("RSX_QUERY_ASYNC"); g_rsx_query_async = !(e && e[0] == '0'); }
    return g_rsx_query_async;
}
typedef struct eng_pipe_job {
    char* vs; char* ps;
    rsx_be_render_state rs;
    rsx_vertex_layout_plan layout;
    u32 stride; rsx_be_format rt_fmt; u32 rt_count;
    u32 handle; int done;
    u32 frame;
    int ahead;               /* of the list built ahead: nobody waits for it, the worker frees it */
    int waited_out;          /* an opaque draw waited the longest for it: no draw waits again */
    const struct eng_text *tvs, *tps;   /* an `ahead` job's texts, instead of vs and ps */
    struct eng_pipe_job* next;
} eng_pipe_job;
/* A list's programs wait packed, each text once: its 1,897 pipelines' texts
 * whole are more than a console's heap holds. */
typedef struct eng_text { struct eng_text* next; u64 hash; u32 n, packed; u8 data[]; } eng_text;
static eng_text* s_texts[1024];
static size_t s_texts_bytes;
static pj_mutex_t s_pj_mu = PJ_MUTEX_INIT;
static pj_cond_t  s_pj_work = PJ_COND_INIT, s_pj_done = PJ_COND_INIT;
static eng_pipe_job *s_pj_head, *s_pj_tail;
/* RSX_GUEST_PREWARM's builds: taken only while no draw's is waiting. */
static eng_pipe_job *s_pj_ahead_head, *s_pj_ahead_tail;
static u32 s_pj_ahead_queued, s_pj_ahead_built, s_pj_ahead_failed;
static int s_pj_ahead_all;   /* the whole list is queued */
static struct timespec s_pj_ahead_t0;
static int s_pj_started, s_pj_quit;
#define PJ_MAX_THREADS 8
static pj_thread_t s_pj_threads[PJ_MAX_THREADS];
static int s_pj_nthreads;
/* RSX_ASYNC_THREADS=<n>: build workers (default: the cores less two, 2..8).
 * Both backends compile outside their locks, so builds overlap. */
static int eng_pipe_nthreads(void)
{
    const char* e = getenv("RSX_ASYNC_THREADS");
    int n = e ? atoi(e) : 0;
    if (n <= 0) {
#if defined(_WIN32)
        SYSTEM_INFO si; GetSystemInfo(&si); n = (int)si.dwNumberOfProcessors - 2;
#elif defined(PS3RECOMP_HOST_CONSOLE)
        n = ps3_console_cpu_count() / 3;   /* the title's own threads want the rest */
#else
        n = (int)sysconf(_SC_NPROCESSORS_ONLN) - 2;
#endif
        if (n < 2) n = 2;
    }
    if (n < 1) n = 1;
    if (n > PJ_MAX_THREADS) n = PJ_MAX_THREADS;
    return n;
}

static const eng_text* eng_text_keep(const char* text)
{
    const u32 n = (u32)strlen(text);
    const u64 hash = eng_fnv1a((const u8*)text, n, 1469598103934665603ull);
    eng_text** bucket = &s_texts[hash & 1023];
    for (eng_text* t = *bucket; t; t = t->next) if (t->hash == hash && t->n == n) return t;
    eng_text* t = NULL;
#if defined(PS3RECOMP_HAVE_ZLIB)
    uLongf z = compressBound(n);
    t = (eng_text*)malloc(sizeof *t + z);
    if (!t) return NULL;
    if (compress2(t->data, &z, (const Bytef*)text, n, 1) != Z_OK) { free(t); return NULL; }
    t->packed = (u32)z;
    eng_text* less = (eng_text*)realloc(t, sizeof *t + z);
    if (less) t = less;
#else
    t = (eng_text*)malloc(sizeof *t + n);
    if (!t) return NULL;
    memcpy(t->data, text, n);
    t->packed = n;
#endif
    t->hash = hash; t->n = n;
    t->next = *bucket; *bucket = t;
    s_texts_bytes += sizeof *t + t->packed;
    return t;
}
static char* eng_text_open(const eng_text* t)
{
    char* text = (char*)malloc((size_t)t->n + 1);
    if (!text) return NULL;
#if defined(PS3RECOMP_HAVE_ZLIB)
    uLongf n = t->n;
    if (uncompress((Bytef*)text, &n, t->data, t->packed) != Z_OK || n != t->n) { free(text); return NULL; }
#else
    memcpy(text, t->data, t->n);
#endif
    text[t->n] = 0;
    return text;
}
/* Room for what nobody has asked for yet: where the heap is a budget (a
 * console's), its last 96 MiB are the title's. */
static int eng_heap_room(void)
{
#if defined(PS3RECOMP_HOST_CONSOLE)
    size_t left = 0, all = 0;
    ps3_console_heap_budget(&left, &all);
    return !all || left >= ((size_t)96 << 20);
#else
    return 1;
#endif
}
static void eng_texts_free(void)   /* when no job names one any more */
{
    for (u32 i = 0; i < 1024; i++)
        while (s_texts[i]) { eng_text* t = s_texts[i]; s_texts[i] = t->next; free(t); }
    s_texts_bytes = 0;
}
static int eng_async_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_ASYNC_SHADERS"); on = !(e && e[0] == '0'); }
    return on;
}
#if defined(_WIN32)
static DWORD WINAPI eng_pipe_worker(LPVOID arg)
#else
static void* eng_pipe_worker(void* arg)
#endif
{
    (void)arg;
#if defined(__APPLE__)
    pthread_setname_np("rsx pipeline build");
#elif defined(__linux__)
    pthread_setname_np(pthread_self(), "rsx pipe build");
#endif
    for (;;) {
        pj_lock(&s_pj_mu);
        while (!s_pj_head && !s_pj_ahead_head && !s_pj_quit) pj_wait(&s_pj_work, &s_pj_mu);
        eng_pipe_job* j = s_pj_head;
        if (j) {
            s_pj_head = j->next;
            if (!s_pj_head) s_pj_tail = NULL;
        } else if (!s_pj_quit) {
            j = s_pj_ahead_head;
            s_pj_ahead_head = j->next;
            if (!s_pj_ahead_head) s_pj_ahead_tail = NULL;
        }
        pj_unlock(&s_pj_mu);
        if (!j) return 0;   /* the end: what was left of the list is dropped (eng_pipe_stop) */
        struct timespec t0, t1;
        timespec_get(&t0, TIME_UTC);
        if (j->ahead && eng_heap_room()) { j->vs = eng_text_open(j->tvs); j->ps = eng_text_open(j->tps); }
        const u32 h = j->vs && j->ps ? g.be->pipeline_create(g.be->user, j->vs, j->ps, &j->rs,
                                                             &j->layout, j->stride, j->rt_fmt, j->rt_count) : 0;
        timespec_get(&t1, TIME_UTC);
        const double ms = (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
        if (ms >= 20.0 && !j->ahead)
            fprintf(stderr, "[pipe-slow] async build took %.1f ms (asked for in frame %u, ready in frame %u)%s\n",
                    ms, j->frame, g.frames, h ? "" : " -- FAILED");
        free(j->vs); free(j->ps); j->vs = j->ps = NULL;
        if (j->ahead) {
            free(j);
            pj_lock(&s_pj_mu);
            if (h) s_pj_ahead_built++; else s_pj_ahead_failed++;
            const int last = s_pj_ahead_all && s_pj_ahead_built + s_pj_ahead_failed == s_pj_ahead_queued;
            const u32 built = s_pj_ahead_built, queued = s_pj_ahead_queued;
            if (last) eng_texts_free();
            pj_unlock(&s_pj_mu);
            if (last)
                fprintf(stderr, "[rsx engine] %u of %u listed pipelines built ahead, %.1f s after the engine came up\n", built,
                        queued, (double)(t1.tv_sec - s_pj_ahead_t0.tv_sec) + (double)(t1.tv_nsec - s_pj_ahead_t0.tv_nsec) / 1e9);
            continue;
        }
        pj_lock(&s_pj_mu);
        j->handle = h;
        __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
        pj_broadcast(&s_pj_done);
        pj_unlock(&s_pj_mu);
    }
}
static eng_pipe_job* eng_pipe_job_new(const char* vs, const char* ps, const rsx_be_render_state* rs,
                                      const rsx_vertex_layout_plan* layout, u32 stride,
                                      rsx_be_format rt_fmt, u32 rt_count)
{
    eng_pipe_job* j = (eng_pipe_job*)calloc(1, sizeof *j);
    if (!j) return NULL;
    j->vs = strdup(vs); j->ps = strdup(ps);
    if (!j->vs || !j->ps) { free(j->vs); free(j->ps); free(j); return NULL; }
    j->rs = *rs; j->layout = *layout; j->stride = stride; j->rt_fmt = rt_fmt; j->rt_count = rt_count;
    j->frame = g.frames;
    return j;
}
/* With the lock held: the workers, the first time. 0 when there are none. */
static int eng_pipe_start_locked(void)
{
    if (!s_pj_started) {
        s_pj_started = 1; s_pj_quit = 0;
        const int want = eng_pipe_nthreads();
        s_pj_nthreads = 0;
        for (int t = 0; t < want; t++) {
#if defined(_WIN32)
            s_pj_threads[t] = CreateThread(NULL, 64u << 20, eng_pipe_worker, NULL, 0, NULL);
            if (!s_pj_threads[t]) break;
#else
            pthread_attr_t at; pthread_attr_init(&at);
            pthread_attr_setstacksize(&at, 64u << 20);   /* glslang and spirv-opt recurse deeply */
            const int rc = pthread_create(&s_pj_threads[t], &at, eng_pipe_worker, NULL);
            pthread_attr_destroy(&at);
            if (rc != 0) break;
#endif
            s_pj_nthreads++;
        }
        if (!s_pj_nthreads) s_pj_started = -1;
    }
    return s_pj_started > 0;
}
/* Queue a build ahead of any draw that needs it. 1 when it was queued. */
static int eng_pipe_ahead(const char* vs, const char* ps, const rsx_be_render_state* rs,
                          const rsx_vertex_layout_plan* layout, u32 stride, rsx_be_format rt_fmt, u32 rt_count)
{
    eng_pipe_job* j = (eng_pipe_job*)calloc(1, sizeof *j);
    if (!j) return 0;
    j->tvs = eng_text_keep(vs); j->tps = eng_text_keep(ps);
    if (!j->tvs || !j->tps) { free(j); return 0; }
    j->rs = *rs; j->layout = *layout; j->stride = stride; j->rt_fmt = rt_fmt; j->rt_count = rt_count;
    j->ahead = 1;
    pj_lock(&s_pj_mu);
    if (!eng_pipe_start_locked()) { pj_unlock(&s_pj_mu); free(j); return 0; }
    if (!s_pj_ahead_queued) timespec_get(&s_pj_ahead_t0, TIME_UTC);
    s_pj_ahead_queued++;
    if (s_pj_ahead_tail) s_pj_ahead_tail->next = j; else s_pj_ahead_head = j;
    s_pj_ahead_tail = j;
    pj_signal(&s_pj_work);
    pj_unlock(&s_pj_mu);
    return 1;
}
/* Queue a build and wait for it a little; the job is the entry's until done. */
static eng_pipe_job* eng_pipe_submit(const char* vs, const char* ps, const rsx_be_render_state* rs,
                                     const rsx_vertex_layout_plan* layout, u32 stride,
                                     rsx_be_format rt_fmt, u32 rt_count)
{
    eng_pipe_job* j = eng_pipe_job_new(vs, ps, rs, layout, stride, rt_fmt, rt_count);
    if (!j) return NULL;
    pj_lock(&s_pj_mu);
    if (!eng_pipe_start_locked()) { pj_unlock(&s_pj_mu); free(j->vs); free(j->ps); free(j); return NULL; }
    if (s_pj_tail) s_pj_tail->next = j; else s_pj_head = j;
    s_pj_tail = j;
    pj_signal(&s_pj_work);
    /* The wait is a budget for the frame, not for each build: 38 new
     * effects at once had waited 8 ms apiece, 300 ms in one frame. */
    static long wait_ms = -1;
    static u32 budget_frame;
    static long left_us;
    if (wait_ms < 0) { const char* e = getenv("RSX_ASYNC_WAIT_MS"); wait_ms = e ? atol(e) : 8; }
    if (budget_frame != g.frames) { budget_frame = g.frames; left_us = wait_ms * 1000L; }
    if (left_us > 0) {
        struct timespec t0, dl; timespec_get(&t0, TIME_UTC);
        dl = t0;
        dl.tv_nsec += (left_us % 1000000L) * 1000L; dl.tv_sec += left_us / 1000000L + dl.tv_nsec / 1000000000L;
        dl.tv_nsec %= 1000000000L;
        while (!j->done) if (pj_timedwait(&s_pj_done, &s_pj_mu, &dl) != 0) break;
        struct timespec t1; timespec_get(&t1, TIME_UTC);
        left_us -= (long)((t1.tv_sec - t0.tv_sec) * 1000000L + (t1.tv_nsec - t0.tv_nsec) / 1000L);
    }
    pj_unlock(&s_pj_mu);
    return j;
}
static void eng_pipe_stop(void)
{
    pj_lock(&s_pj_mu);
    const int started = s_pj_started > 0;
    s_pj_quit = 1;
    pj_broadcast(&s_pj_work);
    pj_unlock(&s_pj_mu);
    for (int t = 0; started && t < s_pj_nthreads; t++) {
#if defined(_WIN32)
        WaitForSingleObject(s_pj_threads[t], INFINITE); CloseHandle(s_pj_threads[t]); s_pj_threads[t] = NULL;
#else
        pthread_join(s_pj_threads[t], NULL);
#endif
    }
    s_pj_nthreads = 0;
    s_pj_started = 0;
    while (s_pj_ahead_head) {   /* not reached: nobody asked for them */
        eng_pipe_job* j = s_pj_ahead_head;
        s_pj_ahead_head = j->next;
        free(j);
    }
    eng_texts_free();
    s_pj_ahead_tail = NULL;
    s_pj_ahead_queued = s_pj_ahead_built = s_pj_ahead_failed = 0;
    s_pj_ahead_all = 0;
}
/* Whether a draw may be skipped while its pipeline builds. A blended draw --
 * an effect, a decal, a light added over a lit surface -- comes in a few
 * frames late, the first time, and nothing else shows. An opaque one does not
 * come in late: Drakengard 3 lays its scene's depth down first (the depth
 * pre-pass), so where an opaque draw is skipped the depth test keeps out what
 * lies behind it and the target's clear shows through -- the mesh drawn
 * black, a character or a part of one, for as long as the build takes (the
 * first fight of a new game on an empty cache: Zero's cape, 15 frames). Such
 * a draw waits for its build instead (a hitch, the first time). A draw that
 * writes no colour (the depth pass itself) is still skipped.
 * RSX_ASYNC_OPAQUE_WAIT=0 skips every draw as before. */
static int eng_pipe_must_wait(const rsx_be_render_state* rs)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_ASYNC_OPAQUE_WAIT"); on = !(e && e[0] == '0'); }
    return on && rs && !rs->blend_enable && (rs->color_mask || rs->color_mask_mrt);
}
/* Until the job is done, at most 10 s, once (a build that never finishes skips
 * its draws, as any other's); how long it took, in ms. */
static double eng_pipe_wait_done(eng_pipe_job* j, double remaining_ms)
{
    if (j->waited_out || __atomic_load_n(&j->done, __ATOMIC_ACQUIRE)) return 0.0;
    struct timespec t0, dl, t1;
    timespec_get(&t0, TIME_UTC);
    if (!(remaining_ms > 0.0)) return 0.0;
    if (remaining_ms > 10000.0) remaining_ms = 10000.0;
    dl = t0;
    dl.tv_sec += (long)(remaining_ms / 1000.0);
    dl.tv_nsec += (long)((remaining_ms - (long)(remaining_ms / 1000.0) * 1000.0) * 1e6);
    if (dl.tv_nsec >= 1000000000L) { dl.tv_nsec -= 1000000000L; dl.tv_sec++; }
    pj_lock(&s_pj_mu);
    while (!j->done) if (pj_timedwait(&s_pj_done, &s_pj_mu, &dl) != 0) break;
    pj_unlock(&s_pj_mu);
    timespec_get(&t1, TIME_UTC);
    const double ms = (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    const int done = __atomic_load_n(&j->done, __ATOMIC_ACQUIRE);
    if (!done && remaining_ms >= 10000.0) j->waited_out = 1;
    s_pt_win.wait_ms += ms; s_pt_run.wait_ms += ms;
    if (ms >= 20.0)
        fprintf(stderr, "[pipe-wait] frame %u: an opaque draw waited %.1f ms for its pipeline%s\n", g.frames, ms,
                done ? "" : " -- still not built, skipped until it is");
    return ms;
}
static double eng_pipe_wait_budgeted(eng_pipe_job* j)
{
    static double s_wait_budget = -1.0;
    static u32 s_wait_frame = ~0u;
    static double s_wait_ms = 0.0;
    if (s_wait_budget < 0.0) {
        const char* e = getenv("RSX_PIPE_WAIT_MS");
#ifdef __ANDROID__
        s_wait_budget = (e && *e) ? atof(e) : 80.0;
#else
        s_wait_budget = (e && *e) ? atof(e) : 10000.0;
#endif
    }
    if (s_wait_frame != g.frames) {
        s_wait_frame = g.frames;
        s_wait_ms = 0.0;
    }
    if (s_wait_budget <= 0.0 || s_wait_ms >= s_wait_budget) return 0.0;
    const double ms = eng_pipe_wait_done(j, s_wait_budget - s_wait_ms);
    s_wait_ms += ms;
    return ms;
}
/* An entry whose build is in flight: its handle once done (and the job
 * freed), else 0. `wait`: an opaque draw's (eng_pipe_must_wait), done first. */
static u32 eng_pipe_poll(eng_pipeline* p, int wait)
{
    if (!p->pending) return p->handle;
    if (wait) eng_pipe_wait_budgeted(p->job);
    if (!__atomic_load_n(&p->job->done, __ATOMIC_ACQUIRE)) return 0;
    p->handle = p->job->handle;
    p->pending = 0;
    free(p->job); p->job = NULL;
    return p->handle;
}
#else
static int eng_async_on(void) { return 0; }
static void eng_pipe_stop(void) {}
static int eng_pipe_must_wait(const rsx_be_render_state* rs) { (void)rs; return 0; }
static u32 eng_pipe_poll(eng_pipeline* p, int wait) { (void)wait; return p->handle; }
#endif

/* ---- the guest pipeline list ------------------------------------------------
 *
 * A backend's caches (the D3D12 bytecode cache, its pipeline-state list) hold
 * what the decompilers MADE of the title's programs, so a change to a
 * decompiler leaves them stale, and only playing everything again refilled
 * them. This keeps what the title GAVE: every pipeline the engine builds is
 * written once, by its key, as a line of <dir>/guest_pipelines.txt -- the
 * programs by hash (their bytes once each in <dir>/guest_programs.bin), every
 * input the decompilers take, the vertex layout, the target format and the
 * render state by field name -- with the hashes of the HLSL made of it then.
 * RSX_GUEST_REBUILD=1 runs the whole list through the decompilers and the
 * backend's pipeline_create as they are now, when the engine starts, and
 * exits: the bytecode cache and the backend's pipeline list are made again
 * without playing, and <dir>/guest_remap.txt says which HLSL hashes became
 * which. RPCS3 keeps its shader cache the same way (the guest programs and
 * pipeline descriptions, recompiled when the emulator changes).
 *
 * <dir> is PS3RECOMP_GUEST_DIR, else PS3RECOMP_DXBC_CACHE. PS3RECOMP_GUEST_LIST=0
 * records nothing. */
#define ENG_RS_FIELDS(X) \
    X(alpha_test_enable) X(alpha_func) X(alpha_ref_raw) X(alpha_ref_format) \
    X(blend_enable) X(sf_rgb) X(df_rgb) X(sf_a) X(df_a) X(eq_rgb) X(eq_a) \
    X(depth_test) X(depth_write) X(depth_func) X(cull_enable) X(cull_face) X(front_face) \
    X(color_mask) X(color_mask_mrt) X(blend_mrt) X(rt_fp16) X(stencil_enable) X(stencil_two_sided) \
    X(s_func) X(s_func_mask) X(s_write_mask) X(s_fail) X(s_zfail) X(s_zpass) \
    X(bs_func) X(bs_fail) X(bs_zfail) X(bs_zpass)
/* Fields decoded later than those: listed only when set, so the line of a
 * pipeline without them reads as it always did. */
#define ENG_RS_FIELDS_LATER(X) X(depth_bounds_test) X(depth_clamp)
#define GL_SET_SIZE 65536u   /* power of two */
#define GL_PROG_MAGIC 0x47505247u

static int s_gl_on = -1;
static char s_gl_dir[1024];
static FILE* s_gl_lines;
static FILE* s_gl_progs;
static u64* s_gl_keys;       /* pipeline keys listed (open addressing, 0 = empty) */
static u64* s_gl_progset;    /* program hashes stored, the kind folded in */
static u32 s_gl_nkeys, s_gl_nprogs;

static const char* eng_guest_dir(void)
{
    const char* d = getenv("PS3RECOMP_GUEST_DIR");
    if (!d || !*d) d = getenv("PS3RECOMP_DXBC_CACHE");
    return d && *d ? d : NULL;
}

/* v into the set unless there; 1 when it was added. */
static int gl_set_add(u64* set, u32* n, u64 v)
{
    if (!v) v = 1;
    if (*n + 1u >= GL_SET_SIZE / 2u) return 0;   /* full enough: stop listing */
    for (u32 i = (u32)(v ^ (v >> 29)) & (GL_SET_SIZE - 1u);; i = (i + 1u) & (GL_SET_SIZE - 1u)) {
        if (set[i] == v) return 0;
        if (!set[i]) { set[i] = v; (*n)++; return 1; }
    }
}

static int gl_open(void)
{
    if (s_gl_on >= 0) return s_gl_on;
    s_gl_on = 0;
    const char* off = getenv("PS3RECOMP_GUEST_LIST");
    const char* dir = eng_guest_dir();
    if ((off && off[0] == '0') || !dir) return 0;
    snprintf(s_gl_dir, sizeof s_gl_dir, "%s", dir);
    s_gl_keys = (u64*)calloc(GL_SET_SIZE, sizeof(u64));
    s_gl_progset = (u64*)calloc(GL_SET_SIZE, sizeof(u64));
    if (!s_gl_keys || !s_gl_progset) return 0;
    char path[1100];
    /* What earlier sessions listed. */
    snprintf(path, sizeof path, "%s/guest_pipelines.txt", s_gl_dir);
    FILE* f = fopen(path, "r");
    if (f) {
        char line[512];   /* only the key at the front of a line matters here */
        int at_start = 1;
        while (fgets(line, sizeof line, f)) {
            unsigned long long k;
            if (at_start && line[0] == 'P' && sscanf(line, "P %llx", &k) == 1) gl_set_add(s_gl_keys, &s_gl_nkeys, (u64)k);
            at_start = strchr(line, '\n') != NULL;
        }
        fclose(f);
    }
    snprintf(path, sizeof path, "%s/guest_programs.bin", s_gl_dir);
    f = fopen(path, "rb");
    if (f) {
        u32 h[4];
        while (fread(h, 4, 4, f) == 4 && h[0] == GL_PROG_MAGIC) {
            gl_set_add(s_gl_progset, &s_gl_nprogs, ((u64)h[3] << 32 | h[2]) ^ (u64)(h[1] >> 24));
            if (fseek(f, (long)(h[1] & 0xFFFFFFu), SEEK_CUR) != 0) break;
        }
        fclose(f);
    }
    s_gl_progs = fopen(path, "ab");
    snprintf(path, sizeof path, "%s/guest_pipelines.txt", s_gl_dir);
    s_gl_lines = fopen(path, "a");
    s_gl_on = s_gl_lines && s_gl_progs;
    return s_gl_on;
}

/* A program's bytes into guest_programs.bin once: magic, kind << 24 | size,
 * then the 64-bit hash (low word first) and the bytes. */
static u64 gl_program(char kind, const u8* p, u32 n)
{
    const u64 h = eng_fnv1a(p, n, 1469598103934665603ull);
    if (gl_set_add(s_gl_progset, &s_gl_nprogs, h ^ (u64)(u8)kind)) {
        const u32 head[4] = { GL_PROG_MAGIC, ((u32)(u8)kind << 24) | (n & 0xFFFFFFu), (u32)h, (u32)(h >> 32) };
        fwrite(head, 4, 4, s_gl_progs);
        fwrite(p, 1, n, s_gl_progs);
        fflush(s_gl_progs);
    }
    return h;
}

static u64 gl_text_hash(const char* s)
{
    return eng_fnv1a(s, (u32)strlen(s), 1469598103934665603ull);
}

/* A guest pipeline's key from the inputs the list keeps: the same steps as
 * eng_pipeline_get's (a guest pair, not RSX_ENGINE_SLOW), so that a list
 * line gives the key the engine will name that pipeline by. vp_hash is the
 * vertex program's FNV-1a (its list hash), fp_key the fragment program's
 * structural key (rsx_fp_scan). eng_guest_record checks the two agree. */
static u64 gl_key(u64 vp_hash, u64 fp_key, u32 fp_ctrl, u32 cube_mask, u32 vol_mask, u32 vtex_mask,
                  u32 shadow_mask, const u8* shadow_funcs, u32 unnorm_mask, u32 unnorm_dim[16][3],
                  u32 texop_mask, const u32* texel_ops, u32 ucp, u32 vp_bb,
                  const rsx_vertex_layout_plan* layout, rsx_be_format rt_fmt, u32 rt_count,
                  const rsx_be_render_state* rs)
{
#define UM_SIZE(f) sizeof(((const eng_unit_masks*)0)->f)
    u64 key = vp_hash;
    key = eng_fnv1a(&fp_key, sizeof fp_key, key);
    const u32 fp_ctrl_key = fp_ctrl & 0x40u;
    key = eng_fnv1a(&fp_ctrl_key, sizeof fp_ctrl_key, key);
    key = eng_fnv1a(&cube_mask, sizeof cube_mask, key);
    key = eng_fnv1a(&vtex_mask, sizeof vtex_mask, key);
    if (vol_mask) key = eng_fnv1a(&vol_mask, sizeof vol_mask, key);
    if (shadow_mask) {
        key = eng_fnv1a(&shadow_mask, sizeof shadow_mask, key);
        key = eng_fnv1a(shadow_funcs, UM_SIZE(funcs), key);
    }
    if (unnorm_mask) {
        u32 dim[16][2], depth[16];
        for (u32 u = 0; u < 16; u++) { dim[u][0] = unnorm_dim[u][0]; dim[u][1] = unnorm_dim[u][1]; depth[u] = unnorm_dim[u][2]; }
        key = eng_fnv1a(&unnorm_mask, sizeof unnorm_mask, key);
        key = eng_fnv1a(dim, UM_SIZE(unnorm_dim), key);
        if (unnorm_mask & vol_mask) key = eng_fnv1a(depth, UM_SIZE(unnorm_depth), key);
    }
    if (texop_mask) {
        key = eng_fnv1a(&texop_mask, sizeof texop_mask, key);
        key = eng_fnv1a(texel_ops, UM_SIZE(texel_ops), key);
    }
    if (ucp) key = eng_fnv1a(&ucp, sizeof ucp, key);
    if (vp_bb) {
        static const u32 bb_tag = 0x53544242u;   /* "BBTS" */
        key = eng_fnv1a(&bb_tag, sizeof bb_tag, key);
        key = eng_fnv1a(&vp_bb, sizeof vp_bb, key);
    }
    key = eng_fnv1a(&layout->mask, sizeof layout->mask, key);
    key = eng_fnv1a(&layout->stride, sizeof layout->stride, key);
    key = eng_fnv1a(&rt_fmt, sizeof rt_fmt, key);
    key = eng_fnv1a(&rt_count, sizeof rt_count, key);
#undef UM_SIZE
    return rsx_draw_engine_hash_render_state(rs, key);
}

/* The guest list's line for a pipeline (no newline) into out: what
 * eng_guest_record appends and a new pipeline's log line carries. */
static void gl_format(char* out, size_t cap, u64 key, u64 vh, u32 vp_instrs, u64 fh, u32 fp_size,
                      u32 fp_ctrl, u32 cube_mask, u32 vol_mask, u32 vtex_mask,
                      u32 shadow_mask, const u8* shadow_funcs, u32 unnorm_mask, u32 unnorm_dim[16][3],
                      u32 texop_mask, const u32* texel_ops, u32 ucp, u32 vp_bb,
                      const rsx_vertex_layout_plan* layout,
                      rsx_be_format rt_fmt, u32 rt_count, const rsx_be_render_state* rs)
{
    size_t at = 0;
#define GL_OUT(...) do { if (at < cap) { const int w_ = snprintf(out + at, cap - at, __VA_ARGS__); \
                         if (w_ > 0) at += (size_t)w_; } } while (0)
    GL_OUT("P %016llx vp=%016llx:%u:%u fp=%016llx:%u ctrl=%x cube=%x vol=%x vtex=%x shadow=%x:",
           (unsigned long long)key, (unsigned long long)vh, vp_instrs, rsx_dsp_vp_start(&g.rsx),
           (unsigned long long)fh, fp_size, fp_ctrl, cube_mask, vol_mask, vtex_mask, shadow_mask);
    for (int i = 0; i < 16; i++) GL_OUT("%02x", shadow_funcs[i]);
    GL_OUT(" unnorm=%x:", unnorm_mask);
    /* A volume unit's depth only where there is one, so a 2D-only line reads
     * as it always did. */
    for (int i = 0; i < 16; i++) {
        GL_OUT("%s%ux%u", i ? "," : "", unnorm_dim[i][0], unnorm_dim[i][1]);
        if (unnorm_dim[i][2]) GL_OUT("x%u", unnorm_dim[i][2]);
    }
    GL_OUT(" texop=%x:", texop_mask);
    for (int i = 0; i < 16; i++) GL_OUT("%s%x", i ? "," : "", texop_mask ? texel_ops[i] : 0u);
    /* The vertex program's own inputs, each only when it applies. */
    if (ucp) GL_OUT(" ucp=%x", ucp);
    if (vp_bb) GL_OUT(" bb=%x", vp_bb);
    GL_OUT(" layout=%x,%u,%u:", layout->mask, layout->stride, (unsigned)layout->count);
    for (u32 i = 0; i < layout->count && i < RSX_DSP_NUM_VERTEX_ATTR; i++) GL_OUT("%s%u", i ? "," : "", layout->attrs[i]);
    GL_OUT(" rt=%u,%u vs=%016llx ps=%016llx rs=", (unsigned)rt_fmt, rt_count,
           (unsigned long long)gl_text_hash(s_vs_hlsl), (unsigned long long)gl_text_hash(s_ps_hlsl));
    int first = 1;
#define GL_PUT(n) GL_OUT("%s" #n "=%x", first ? "" : ",", rs->n); first = 0;
    ENG_RS_FIELDS(GL_PUT)
#undef GL_PUT
#define GL_PUT(n) if (rs->n) GL_OUT("," #n "=%x", rs->n);
    ENG_RS_FIELDS_LATER(GL_PUT)
#undef GL_PUT
#undef GL_OUT
}

/* The pipelines a release's shader caches were built from, by key
 * (rsx_draw_engine_known_pipelines; RSX_GUEST_REBUILD writes them to
 * guest_keys.txt). A guest pipeline the engine translates that is not among
 * them is logged once a run as "[shaders] new pipeline <n>: <its list line>",
 * so that a player's log says what to add to the list the next release's
 * caches are built from. No keys given: nothing is logged. */
static u64* s_known_keys;
static u64* s_new_logged;    /* new keys logged this run (gl_set_add) */
static u32 s_new_n;

static int u64_cmp(const void* a, const void* b)
{
    const u64 x = *(const u64*)a, y = *(const u64*)b;
    return x < y ? -1 : x > y;
}

void rsx_draw_engine_known_pipelines(const unsigned long long* keys, unsigned n)
{
    free(s_known_keys); s_known_keys = NULL; s_known_n = 0;
    if (!keys || !n) return;
    s_known_keys = (u64*)malloc((size_t)n * sizeof(u64));
    if (!s_known_keys) return;
    for (unsigned i = 0; i < n; i++) s_known_keys[i] = (u64)keys[i];
    qsort(s_known_keys, n, sizeof(u64), u64_cmp);
    s_known_n = n;
    fprintf(stderr, "[shaders] %u pipelines known to this release's shader caches; any other the game meets is"
                    " logged as a new pipeline\n", n);
}

static int eng_key_known(u64 key)
{
    u32 lo = 0, hi = s_known_n;
    while (lo < hi) {
        const u32 mid = lo + (hi - lo) / 2u;
        if (s_known_keys[mid] < key) lo = mid + 1u; else hi = mid;
    }
    return lo < s_known_n && s_known_keys[lo] == key;
}

/* The inputs of a guest pipeline the engine has just translated: into the
 * guest list once per key, and into the log once a run when the release's
 * caches do not have it. fp_key is the structural key the engine's own key
 * took (0 under RSX_ENGINE_SLOW, which keys otherwise: no check then). */
static void eng_guest_record(u64 key, u64 fp_key, const u8* vp_uc, u32 vp_instrs, const u8* fp_uc, u32 fp_size,
                             u32 fp_ctrl, u32 cube_mask, u32 vol_mask, u32 vtex_mask,
                             u32 shadow_mask, const u8* shadow_funcs, u32 unnorm_mask, u32 unnorm_dim[16][3],
                             u32 texop_mask, const u32* texel_ops, u32 ucp, u32 vp_bb,
                             const rsx_vertex_layout_plan* layout,
                             rsx_be_format rt_fmt, u32 rt_count, const rsx_be_render_state* rs)
{
    const int to_list = gl_open() && gl_set_add(s_gl_keys, &s_gl_nkeys, key);
    const int to_log = s_known_n && !eng_key_known(key);
    if (!to_list && !to_log) return;
    static char line[4096];
    u64 vh, fh;
    if (to_list) {
        vh = gl_program('V', vp_uc, vp_instrs * 16u);
        fh = gl_program('F', fp_uc, fp_size);
    } else {
        vh = eng_fnv1a(vp_uc, vp_instrs * 16u, 1469598103934665603ull);
        fh = eng_fnv1a(fp_uc, fp_size, 1469598103934665603ull);
    }
    gl_format(line, sizeof line, key, vh, vp_instrs, fh, fp_size, fp_ctrl, cube_mask, vol_mask, vtex_mask,
              shadow_mask, shadow_funcs, unnorm_mask, unnorm_dim, texop_mask, texel_ops, ucp, vp_bb,
              layout, rt_fmt, rt_count, rs);
    if (to_list) { fputs(line, s_gl_lines); fputc('\n', s_gl_lines); fflush(s_gl_lines); }
    if (!to_log) return;
    /* The list's key must be the engine's, or guest_keys.txt names other
     * pipelines than the ones a run meets. */
    { static int said;
      const u64 k2 = fp_key ? gl_key(vh, fp_key, fp_ctrl, cube_mask, vol_mask, vtex_mask, shadow_mask, shadow_funcs,
                                     unnorm_mask, unnorm_dim, texop_mask, texel_ops, ucp, vp_bb,
                                     layout, rt_fmt, rt_count, rs) : key;
      if (k2 != key && !said) {
          said = 1;
          fprintf(stderr, "[shaders] the guest list's key %016llx is not the engine's %016llx: gl_key and"
                          " eng_pipeline_get differ\n", (unsigned long long)k2, (unsigned long long)key);
      } }
    if (!s_new_logged && !(s_new_logged = (u64*)calloc(GL_SET_SIZE, sizeof(u64)))) return;
    if (!gl_set_add(s_new_logged, &s_new_n, key)) return;
    s_pt_win.newp++; s_pt_run.newp++;
    enum { NEW_LOG_MAX = 2000 };
    if (s_new_n <= NEW_LOG_MAX) fprintf(stderr, "[shaders] new pipeline %u: %s\n", s_new_n, line);
    if (s_new_n == NEW_LOG_MAX)
        fprintf(stderr, "[shaders] %u new pipelines this run: the rest are not logged (are this build's known"
                        " pipelines out of date?)\n", s_new_n);
}

/* The decompilers' input for a program pair, as eng_pipeline_get gives it;
 * the HLSL into s_vs_hlsl / s_ps_hlsl, the fragment program's structural key
 * into *out_fp_key. 0 on success. */
static int gl_translate(const u8* vp, u32 vp_instrs, u32 vp_start, const u8* fp, u32 fp_size, u32 fp_ctrl, u32 cube_mask,
                        u32 vol_mask, u32 vtex_mask, u32 shadow_mask, const u8* shadow_funcs, u32 unnorm_mask,
                        u32 unnorm_dim[16][3], u32 texop_mask, u32* texel_ops, u32 ucp, u32 vp_bb,
                        const rsx_vertex_layout_plan* layout, const rsx_be_render_state* rs, u64* out_fp_key)
{
    u64 fp_key = 0;
    if (rsx_fp_scan(fp, fp_size, &g.fp_constants, &fp_key, NULL) < 0) return -1;
    *out_fp_key = fp_key;
    rsx_vp_set_branch_base(vp_start);
    rsx_vp_set_branch_bits(vp_bb);
    int vi = rsx_vp_decompile_compact_ex(vp, vp_instrs * 16u, vtex_mask, layout->mask, s_vs_hlsl, sizeof s_vs_hlsl);
    rsx_vp_set_branch_base(0);
    rsx_vp_set_branch_bits(0);
    if (vi > 0 && ucp && rsx_vp_apply_user_clip(s_vs_hlsl, sizeof s_vs_hlsl, ucp) < 0) vi = -1;
    u32 nconst = 0;
    rsx_fp_set_shadow_units(shadow_mask, shadow_funcs);
    rsx_fp_set_unnorm_units(unnorm_mask, unnorm_dim);
    rsx_fp_set_texel_ops(texop_mask ? texel_ops : NULL);
    rsx_fp_set_saturate_alpha(eng_fp_sat_alpha(fp, fp_size));
    rsx_fp_set_volume_units(vol_mask);
    int fi = rsx_fp_decompile_buffered_ex(fp, fp_size, fp_ctrl, cube_mask, s_ps_hlsl, sizeof s_ps_hlsl, &nconst);
    if (fi > 0) eng_fp_override(fp, fp_size, s_ps_hlsl, sizeof s_ps_hlsl);
    rsx_fp_set_shadow_units(0, NULL);
    rsx_fp_set_unnorm_units(0, NULL);
    rsx_fp_set_texel_ops(NULL);
    rsx_fp_set_saturate_alpha(0);
    rsx_fp_set_volume_units(0);
    if (fi > 0 && nconst != g.fp_constants.count) fi = -1;
    if (fi > 0 && rs->alpha_test_enable &&
        rsx_fp_apply_alpha_test_buffered(s_ps_hlsl, sizeof s_ps_hlsl, rs->alpha_func) < 0)
        fi = -1;
    return vi > 0 && fi > 0 ? 0 : -1;
}

/* "name=value" out of a line's field list; 0 when absent. */
static const char* gl_field(const char* line, const char* name)
{
    char pat[32];
    snprintf(pat, sizeof pat, " %s=", name);
    const char* p = strstr(line, pat);
    return p ? p + strlen(pat) : NULL;
}

/* RSX_GUEST_REBUILD=1: the list through the decompilers and the backend, and
 * every build waited for. `ahead` (RSX_GUEST_PREWARM=<folder of a list>): the
 * list queued for the build workers as the engine comes up, so that a title's
 * pipelines are there before its first draw with them; a draw's own build
 * still goes first. Only the decompiling is done here, before any draw. */
static void eng_guest_rebuild(const char* dir, int ahead)
{
    if (!dir) { fprintf(stderr, "[rsx engine] guest rebuild: no PS3RECOMP_GUEST_DIR / PS3RECOMP_DXBC_CACHE\n"); return; }
    struct timespec t0; timespec_get(&t0, TIME_UTC);
    char path[1100];
    snprintf(path, sizeof path, "%s/guest_programs.bin", dir);
    FILE* f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "[rsx engine] guest rebuild: no %s\n", path); return; }
    fseek(f, 0, SEEK_END); const long size = ftell(f); fseek(f, 0, SEEK_SET);
    u8* progs = (u8*)malloc((size_t)size + 1);
    if (!progs || fread(progs, 1, (size_t)size, f) != (size_t)size) { fclose(f); free(progs); return; }
    fclose(f);
    snprintf(path, sizeof path, "%s/guest_pipelines.txt", dir);
    f = fopen(path, "r");
    if (!f) { free(progs); return; }
    snprintf(path, sizeof path, "%s/guest_remap.txt", dir);
    FILE* remap = ahead ? NULL : fopen(path, "w");
    /* Each line's key as this build makes it: the release's known pipelines
     * (rsx_draw_engine_known_pipelines). */
    snprintf(path, sizeof path, "%s/guest_keys.txt", dir);
    FILE* keys = ahead ? NULL : fopen(path, "w");
    /* a program's bytes by its hash and kind: a walk of the records (few
     * thousand, once per line is fine for a tool) */
    #define GL_FIND(kind, hash, out_p, out_n) do { out_p = NULL; out_n = 0; \
        for (long o = 0; o + 16 <= size; ) { u32 h4[4]; memcpy(h4, progs + o, 16); \
            if (h4[0] != GL_PROG_MAGIC) break; const u32 n_ = h4[1] & 0xFFFFFFu; \
            if ((char)(h4[1] >> 24) == (kind) && (((u64)h4[3] << 32) | h4[2]) == (hash)) { out_p = progs + o + 16; out_n = n_; break; } \
            o += 16 + (long)n_; } } while (0)
    static char line[16384];
    u32 lines = 0, built = 0, failed = 0, missing = 0, changed = 0, queued = 0;
#if defined(ENG_ASYNC_BUILDS)
    eng_pipe_job** jobs = NULL; u32 njobs = 0, capjobs = 0;
#endif
    while (fgets(line, sizeof line, f)) {
        if (line[0] != 'P') continue;
        lines++;
        unsigned long long key, vh, fh, ovs = 0, ops = 0;
        unsigned vp_instrs = 0, vp_start = 0, fp_size = 0;
        if (sscanf(line, "P %llx vp=%llx:%u:%u fp=%llx:%u", &key, &vh, &vp_instrs, &vp_start, &fh, &fp_size) != 6) { failed++; continue; }
        const u8 *vp, *fp; u32 vn, fn;
        GL_FIND('V', (u64)vh, vp, vn);
        GL_FIND('F', (u64)fh, fp, fn);
        if (!vp || !fp || vn != vp_instrs * 16u || fn != fp_size) { missing++; continue; }
        unsigned fp_ctrl = 0, cube = 0, vol = 0, vtex = 0, shadow = 0, unnorm = 0, texop = 0;
        const char* p;
        if ((p = gl_field(line, "ctrl"))) sscanf(p, "%x", &fp_ctrl);
        if ((p = gl_field(line, "cube"))) sscanf(p, "%x", &cube);
        if ((p = gl_field(line, "vol"))) sscanf(p, "%x", &vol);
        if ((p = gl_field(line, "vtex"))) sscanf(p, "%x", &vtex);
        u8 sfuncs[16] = { 0 };
        if ((p = gl_field(line, "shadow")) && sscanf(p, "%x", &shadow) == 1 && (p = strchr(p, ':')))
            for (int i = 0; i < 16; i++) { unsigned b = 0; if (sscanf(p + 1 + 2 * i, "%2x", &b) == 1) sfuncs[i] = (u8)b; }
        u32 udim[16][3]; memset(udim, 0, sizeof udim);
        if ((p = gl_field(line, "unnorm")) && sscanf(p, "%x", &unnorm) == 1 && (p = strchr(p, ':')))
            for (int i = 0; i < 16 && p; i++) {
                unsigned w = 0, h = 0, d = 0;
                const int got = sscanf(p + 1, "%ux%ux%u", &w, &h, &d);
                if (got >= 2) { udim[i][0] = w; udim[i][1] = h; udim[i][2] = got == 3 ? d : 0u; }
                p = strchr(p + 1, ',');
            }
        unsigned ucp = 0, vp_bb = 0;   /* absent on a line from before they were listed: 0 */
        if ((p = gl_field(line, "ucp"))) sscanf(p, "%x", &ucp);
        if ((p = gl_field(line, "bb"))) sscanf(p, "%x", &vp_bb);
        u32 tops[16]; memset(tops, 0, sizeof tops);
        if ((p = gl_field(line, "texop")) && sscanf(p, "%x", &texop) == 1 && (p = strchr(p, ':')))
            for (int i = 0; i < 16 && p; i++) {
                unsigned v = 0;
                if (sscanf(p + 1, "%x", &v) == 1) tops[i] = v;
                p = strchr(p + 1, ',');
            }
        rsx_vertex_layout_plan layout;
        memset(&layout, 0, sizeof layout);
        memset(layout.slot_by_attr, -1, sizeof layout.slot_by_attr);
        unsigned lm = 0, ls = 0, lc = 0;
        if ((p = gl_field(line, "layout")) && sscanf(p, "%x,%u,%u", &lm, &ls, &lc) == 3) {
            layout.mask = lm; layout.stride = ls; layout.count = (u8)(lc < RSX_DSP_NUM_VERTEX_ATTR ? lc : RSX_DSP_NUM_VERTEX_ATTR);
            p = strchr(p, ':');
            for (u32 i = 0; p && i < layout.count; i++) {
                unsigned a = 0;
                if (sscanf(p + 1, "%u", &a) == 1 && a < RSX_DSP_NUM_VERTEX_ATTR) { layout.attrs[i] = (u8)a; layout.slot_by_attr[a] = (s8)i; }
                p = strchr(p + 1, ',');
            }
        }
        unsigned rtf = 0, rtc = 1;
        if ((p = gl_field(line, "rt"))) sscanf(p, "%u,%u", &rtf, &rtc);
        if ((p = gl_field(line, "vs"))) sscanf(p, "%llx", &ovs);
        if ((p = gl_field(line, "ps"))) sscanf(p, "%llx", &ops);
        rsx_be_render_state rs;
        memset(&rs, 0, sizeof rs);
        if ((p = gl_field(line, "rs"))) {
            char nm[40]; unsigned v; int used;
            while (sscanf(p, "%39[a-z_0-9]=%x%n", nm, &v, &used) == 2) {
#define GL_GET(n) if (!strcmp(nm, #n)) rs.n = v;
                ENG_RS_FIELDS(GL_GET)
                ENG_RS_FIELDS_LATER(GL_GET)
#undef GL_GET
                p += used;
                if (*p != ',') break;
                p++;
            }
        }
        u64 fp_key = 0;
        if (gl_translate(vp, vp_instrs, vp_start, fp, fp_size, fp_ctrl, cube, vol, vtex, shadow, sfuncs, unnorm, udim,
                         texop, tops, ucp, vp_bb, &layout, &rs, &fp_key) != 0) { failed++; continue; }
        if (keys)
            fprintf(keys, "%016llx\n", (unsigned long long)gl_key((u64)vh, fp_key, fp_ctrl, cube, vol, vtex, shadow,
                    sfuncs, unnorm, udim, texop, tops, ucp, vp_bb, &layout, (rsx_be_format)rtf, rtc, &rs));
        const u64 nvs = gl_text_hash(s_vs_hlsl), nps = gl_text_hash(s_ps_hlsl);
        if (remap && (nvs != ovs || nps != ops)) {
            changed++;
            fprintf(remap, "%016llx %016llx %016llx %016llx\n", ovs, (unsigned long long)nvs, ops, (unsigned long long)nps);
        }
#if defined(ENG_ASYNC_BUILDS)
        if (ahead) {
            if (eng_pipe_ahead(s_vs_hlsl, s_ps_hlsl, &rs, &layout, layout.stride, (rsx_be_format)rtf, rtc)) queued++;
            else failed++;
            continue;
        }
        if (eng_async_on()) {
            eng_pipe_job* j = eng_pipe_submit(s_vs_hlsl, s_ps_hlsl, &rs, &layout, layout.stride, (rsx_be_format)rtf, rtc);
            if (j) {
                if (njobs == capjobs) { capjobs = capjobs ? capjobs * 2 : 1024; jobs = (eng_pipe_job**)realloc(jobs, capjobs * sizeof *jobs); }
                if (jobs) jobs[njobs++] = j;
                continue;
            }
        }
#endif
        if (g.be->pipeline_create(g.be->user, s_vs_hlsl, s_ps_hlsl, &rs, &layout, layout.stride,
                                  (rsx_be_format)rtf, rtc)) built++;
        else failed++;
    }
#undef GL_FIND
#if defined(ENG_ASYNC_BUILDS)
    for (u32 i = 0; i < njobs; i++) {
        while (!__atomic_load_n(&jobs[i]->done, __ATOMIC_ACQUIRE)) {
            pj_lock(&s_pj_mu);
            if (!jobs[i]->done) pj_wait(&s_pj_done, &s_pj_mu);
            pj_unlock(&s_pj_mu);
        }
        if (jobs[i]->handle) built++; else failed++;
        free(jobs[i]);
    }
    free(jobs);
#endif
    fclose(f);
    if (remap) fclose(remap);
    if (keys) fclose(keys);
    free(progs);
    if (ahead) {
#if defined(ENG_ASYNC_BUILDS)
        pj_lock(&s_pj_mu); s_pj_ahead_all = 1; pj_unlock(&s_pj_mu);
        const double text_mb = (double)s_texts_bytes / 1e6;
#else
        const double text_mb = 0.0;
#endif
        struct timespec t1; timespec_get(&t1, TIME_UTC);
        fprintf(stderr, "[rsx engine] %u of %u listed pipelines decompiled in %.2f s and queued to be built ahead "
                        "(%u failed, %u with a program missing; %.1f MB of text)\n", queued, lines,
                (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9, failed, missing,
                text_mb);
        return;
    }
    fprintf(stderr, "[rsx engine] guest rebuild: %u pipelines listed, %u built, %u failed, %u with a program missing; "
                    "%u now translate differently (guest_remap.txt); their keys in guest_keys.txt\n",
            lines, built, failed, missing, changed);
}

/* The pipelines by what decided them, each part a small number that stands
 * for its content: the vertex program (s_vpi.id), the fragment program
 * (rsx_fp_program.id), the render state, the unit masks. Equal numbers are
 * equal content, so a hit is the pipeline the full key would name, without
 * hashing any of it. Direct mapped. RSX_PIPE_FAST=0 hashes every draw's. */
typedef struct { u32 vp, fp, rs, um, misc, ucp, vp_bb, vp_start, pipe; } eng_pipe_fast;
#define ENG_PIPE_FAST 8192u
static eng_pipe_fast s_pipe_fast[ENG_PIPE_FAST];

static eng_pipe_fast* eng_pipe_fast_slot(const eng_pipe_fast* k)
{
    u64 h = (((u64)k->vp << 32) | k->fp) * 0x9E3779B97F4A7C15ull;
    h ^= (((u64)k->rs << 32) | k->um) * 0xC2B2AE3D27D4EB4Full;
    h ^= (((u64)k->misc << 32) | k->vp_bb) * 0xD6E8FEB86659FD93ull;
    h ^= h >> 32;
    h = (h ^ k->ucp) * 0x9E3779B97F4A7C15ull;
    return &s_pipe_fast[(u32)(h >> 48) & (ENG_PIPE_FAST - 1u)];
}

static u32 eng_pipeline_get(const rsx_vertex_layout_plan* layout,
                            const rsx_be_render_state* rs, u32 rs_id,
                            rsx_be_format rt_fmt, u32 rt_count, int* out_fixed)
{
    *out_fixed = 1;
    const u8* vp_uc = NULL;
    const u8* fp_uc = NULL;
    u32 vp_instrs = 0, fp_size = 0;
    /* No resident program pair means the built-in one; see kEngFixedVS. */
    const int fixed = !eng_guest_programs(&vp_uc, &vp_instrs, &fp_uc, &fp_size);

    const u32 fp_ctrl  = rsx_dsp_shader_control(&g.rsx);
    u32 um_id = 0;
    const eng_unit_masks* um = eng_unit_masks_get(&um_id);
    const u32 cube_mask = um->cube, vol_mask = um->volume, shadow_mask = um->shadow;
    const u32 unnorm_mask = um->unnorm, texop_mask = um->texop;
    const u8* const shadow_funcs = um->funcs;
    const u32 (*const unnorm_dim)[2] = um->unnorm_dim;
    const u32* const unnorm_depth = um->unnorm_depth;
    const u32* const texel_ops = um->texel_ops;
    const u32 vtex_mask = eng_vtex_mask();
    /* The vertex program's inputs beyond its bytes: the user clip planes and,
     * for a program that tests them, the branch bits. */
    const u32 ucp = fixed ? 0u : eng_user_clip_key();
    const u32 vp_start = fixed ? 0 : rsx_dsp_vp_start(&g.rsx);
    const u32 vp_bb = fixed ? 0u : eng_vp_branch_bits(vp_uc, vp_instrs);
    const int unnorm_vol = (unnorm_mask & vol_mask) != 0;
    const int slow = eng_slow();
    const int must_wait = eng_pipe_must_wait(rs);
    rsx_be_render_state rs_norm;
    if (g.be && g.be->has_eds) {
        rs_norm = *rs;
        rs_norm.cull_enable = 0;
        rs_norm.cull_face = 0;
        rs_norm.front_face = 0;
        rs_norm.depth_test = 0;
        rs_norm.depth_write = 0;
        rs_norm.depth_func = 0;
        rs = &rs_norm;
        if (rs_id) rs_id = eng_render_state_id(rs);
    }

    eng_pipe_fast want, *fast = NULL;
    { static int on = -1;
      if (on < 0) { const char* e = getenv("RSX_PIPE_FAST"); on = !(e && e[0] == '0'); }
      if (on && !slow && !fixed && s_draw_open && s_progs.valid && s_progs.known && s_vpi.valid && s_vpi.id &&
          rs_id && um_id) {
          want.vp = s_vpi.id; want.fp = s_progs.known->id; want.rs = rs_id; want.um = um_id;
          want.misc = layout->mask | (vtex_mask << 16) | (rt_count << 20) | ((u32)rt_fmt << 23) |
                      ((fp_ctrl & 0x40u) << 24);   /* bit 30 */
          want.ucp = ucp; want.vp_bb = vp_bb; want.vp_start = vp_start;
          fast = eng_pipe_fast_slot(&want);
          if (fast->vp == want.vp && fast->fp == want.fp && fast->rs == want.rs && fast->um == want.um &&
              fast->misc == want.misc && fast->ucp == want.ucp && fast->vp_bb == want.vp_bb && fast->vp_start == want.vp_start) {
              eng_pipeline* p = &g.pipelines[fast->pipe];
              *out_fixed = p->fixed;
              return eng_pipe_poll(p, must_wait);
          }
      } }

    u64 fp_key = 0;
    if (fixed) g.fp_constants.count = 0;   /* a guest program's are already in (the lookup's scan) */
    if (!fixed) {
        if (slow) {
            if (rsx_fp_collect_constants(fp_uc, fp_size, &g.fp_constants) < 0) return 0;
        } else if (s_draw_open && s_progs.valid && s_progs.scanned && s_progs.fp == fp_uc &&
                   s_progs.fp_size == fp_size) {
            if (!s_progs.scan_ok) return 0;
            fp_key = s_progs.fp_key;
        } else if (rsx_fp_scan(fp_uc, fp_size, &g.fp_constants, &fp_key, NULL) < 0) {
            return 0;
        }
    }

    /* Identity: the vertex program's own bytes, the fragment program's
     * STRUCTURE (its inline constants are hoisted into the buffered block, so
     * a constant change must not be a new pipeline), the export-width bit of
     * SHADER_CONTROL, the cube, volume and vertex-texture masks, the input layout,
     * and the structural render state. */
    u64 key;
    key = 1469598103934665603ull;
    if (fixed) {
        static const u32 fixed_tag = 0x4E464958u;   /* "XIFN" */
        key = eng_fnv1a(&fixed_tag, sizeof fixed_tag, key);
    } else {
        if (s_vpi.valid && s_vpi.hash_valid) {
            key = s_vpi.hash;
        } else {
            key = eng_fnv1a(vp_uc, vp_instrs * 16u, key);
            if (s_vpi.valid) { s_vpi.hash = key; s_vpi.hash_valid = 1; }
        }
        if (slow) {
            key = rsx_fp_structural_hash(fp_uc, fp_size, key);
            if (!key) return 0;
        } else {
            key = eng_fnv1a(&fp_key, sizeof fp_key, key);
        }
        const u32 fp_ctrl_key = fp_ctrl & 0x40u;
        key = eng_fnv1a(&fp_ctrl_key, sizeof fp_ctrl_key, key);
        key = eng_fnv1a(&cube_mask, sizeof cube_mask, key);
        key = eng_fnv1a(&vtex_mask, sizeof vtex_mask, key);
        if (vol_mask) key = eng_fnv1a(&vol_mask, sizeof vol_mask, key);
        if (shadow_mask) {
            key = eng_fnv1a(&shadow_mask, sizeof shadow_mask, key);
            key = eng_fnv1a(shadow_funcs, sizeof um->funcs, key);
        }
        if (unnorm_mask) {
            key = eng_fnv1a(&unnorm_mask, sizeof unnorm_mask, key);
            key = eng_fnv1a(unnorm_dim, sizeof um->unnorm_dim, key);
            if (unnorm_vol) key = eng_fnv1a(unnorm_depth, sizeof um->unnorm_depth, key);
        }
        if (texop_mask) {
            key = eng_fnv1a(&texop_mask, sizeof texop_mask, key);
            key = eng_fnv1a(texel_ops, sizeof um->texel_ops, key);
        }
        /* Each only when it applies, so every other pipeline keeps its key. */
        if (ucp) key = eng_fnv1a(&ucp, sizeof ucp, key);
        if (vp_start) key = eng_fnv1a(&vp_start, sizeof vp_start, key);
        if (vp_bb) {
            static const u32 bb_tag = 0x53544242u;   /* "BBTS" */
            key = eng_fnv1a(&bb_tag, sizeof bb_tag, key);
            key = eng_fnv1a(&vp_bb, sizeof vp_bb, key);
        }
    }
    key = eng_fnv1a(&layout->mask, sizeof layout->mask, key);
    key = eng_fnv1a(&layout->stride, sizeof layout->stride, key);
    key = eng_fnv1a(&rt_fmt, sizeof rt_fmt, key);
    /* How many colour attachments the pass will have is pipeline identity:
     * a host API matches the two against each other. */
    key = eng_fnv1a(&rt_count, sizeof rt_count, key);
    key = rsx_draw_engine_hash_render_state(rs, key);
    if (slow) {
        for (u32 i = 0; i < g.n_pipelines; i++)
            if (g.pipelines[i].key == key) {
                *out_fixed = g.pipelines[i].fixed;
                return eng_pipe_poll(&g.pipelines[i], must_wait);
            }
    } else {
        eng_pipeline* p = eng_pipe_find(key);
        if (p) {
            if (fast) { *fast = want; fast->pipe = (u32)(p - g.pipelines); }
            *out_fixed = p->fixed;
            return eng_pipe_poll(p, must_wait);
        }
    }
    if (g.n_pipelines >= ENG_MAX_PIPELINES) return 0;

    u32 handle = 0;
    int vi = 1, fi = 1;
    u32 nconst = 0;
    struct timespec t_create0, t_create1;
    timespec_get(&t_create0, TIME_UTC);
    if (fixed) {
        snprintf(s_vs_hlsl, sizeof s_vs_hlsl, "%s", kEngFixedVS);
        snprintf(s_ps_hlsl, sizeof s_ps_hlsl, "%s", kEngFixedPS);
    } else {
        /* The decompiler's unnormalised-unit input: width, height and, for a
         * volume unit, depth. */
        u32 unnorm_whd[16][3];
        for (u32 u = 0; u < 16; u++) {
            unnorm_whd[u][0] = unnorm_dim[u][0]; unnorm_whd[u][1] = unnorm_dim[u][1];
            unnorm_whd[u][2] = unnorm_depth[u];
        }
        rsx_vp_set_branch_base(vp_start);
        rsx_vp_set_branch_bits(vp_bb);
        vi = rsx_vp_decompile_compact_ex(vp_uc, vp_instrs * 16u, vtex_mask,
                                         layout->mask, s_vs_hlsl,
                                         sizeof s_vs_hlsl);
        rsx_vp_set_branch_base(0);
        rsx_vp_set_branch_bits(0);
        if (vi > 0 && ucp && rsx_vp_apply_user_clip(s_vs_hlsl, sizeof s_vs_hlsl, ucp) < 0) {
            vi = -1;
            static u32 said;
            if (PS3_LOG_FIRST(said, 8))
                fprintf(stderr, "[rsx engine] user clip planes 0x%06X: vertex program text not in the"
                                " decompiler's form, draw skipped\n", rsx_dsp_reg(&g.rsx, 0x1478u));
        }
        rsx_fp_set_shadow_units(shadow_mask, shadow_funcs);
        rsx_fp_set_unnorm_units(unnorm_mask, unnorm_whd);
        rsx_fp_set_texel_ops(texop_mask ? texel_ops : NULL);
        rsx_fp_set_saturate_alpha(eng_fp_sat_alpha(fp_uc, fp_size));
        rsx_fp_set_volume_units(vol_mask);
        fi = rsx_fp_decompile_buffered_ex(fp_uc, fp_size, fp_ctrl, cube_mask,
                                          s_ps_hlsl, sizeof s_ps_hlsl, &nconst);
        if (fi > 0) eng_fp_override(fp_uc, fp_size, s_ps_hlsl, sizeof s_ps_hlsl);
        rsx_fp_set_shadow_units(0, NULL);
        rsx_fp_set_unnorm_units(0, NULL);
        rsx_fp_set_texel_ops(NULL);
        rsx_fp_set_saturate_alpha(0);
        rsx_fp_set_volume_units(0);
        if (unnorm_mask) { static int n = 0; if (n < 6 && ++n)
            fprintf(stderr, "[rsx engine] unnormalised units 0x%X (unit %u %ux%u)\n", unnorm_mask,
                    __builtin_ctz(unnorm_mask), unnorm_dim[__builtin_ctz(unnorm_mask)][0], unnorm_dim[__builtin_ctz(unnorm_mask)][1]); }
        if (shadow_mask) { static int n = 0; if (n < 6 && ++n)
            fprintf(stderr, "[rsx engine] shadow-compare units 0x%X (func of first: %u)\n",
                    shadow_mask, shadow_funcs[__builtin_ctz(shadow_mask)]); }
        if (fi > 0 && nconst != g.fp_constants.count) fi = -1;
        if (fi > 0 && rs->alpha_test_enable &&
            rsx_fp_apply_alpha_test_buffered(s_ps_hlsl, sizeof s_ps_hlsl,
                                             rs->alpha_func) < 0)
            fi = -1;
        if (vi > 0 && fi > 0)
            eng_guest_record(key, slow ? 0 : fp_key, vp_uc, vp_instrs, fp_uc, fp_size, fp_ctrl, cube_mask, vol_mask, vtex_mask,
                             shadow_mask, shadow_funcs, unnorm_mask, unnorm_whd, texop_mask, texel_ops,
                             ucp, vp_bb, layout, rt_fmt, rt_count, rs);
    }
    struct eng_pipe_job* job = NULL;
#if defined(ENG_ASYNC_BUILDS)
    if (vi > 0 && fi > 0 && !fixed && eng_async_on()) {
        job = eng_pipe_submit(s_vs_hlsl, s_ps_hlsl, rs, layout, layout->stride, rt_fmt, rt_count);
        if (job && must_wait) eng_pipe_wait_budgeted(job);
        if (job && __atomic_load_n(&job->done, __ATOMIC_ACQUIRE)) {
            handle = job->handle; free(job); job = NULL;
        } else if (job) {
            handle = 0;                          /* not ready: this draw is skipped */
        }
    }
    if (!job && handle == 0)
#endif
    if (vi > 0 && fi > 0)
        handle = g.be->pipeline_create(g.be->user, s_vs_hlsl, s_ps_hlsl, rs,
                                       layout, layout->stride, rt_fmt, rt_count);
    timespec_get(&t_create1, TIME_UTC);
    /* RSX_PIPE_LOG=1 lifts the cap: the draw trace names pipelines by handle,
     * and the fragment program's FNV hash is what the shader dump files carry. */
    { static u32 logs = 0; static int uncapped = -1;
      if (uncapped < 0) uncapped = getenv("RSX_PIPE_LOG") ? 1 : 0;
      if (uncapped || logs++ < 32) {
        unsigned long long fh = 1469598103934665603ull;
        for (u32 i = 0; fp_uc && i < fp_size; i++) fh = (fh ^ fp_uc[i]) * 1099511628211ull;
        /* The HLSL hashes are the names the shader dump files carry
         * (PS3RECOMP_METAL_SHADER_DUMP writes vp_<hash>.msl / fp_<hash>.msl). */
        unsigned long long vh = 1469598103934665603ull, ph = 1469598103934665603ull;
        for (const char* c = s_vs_hlsl; *c; c++) vh = (vh ^ (unsigned char)*c) * 1099511628211ull;
        for (const char* c = s_ps_hlsl; *c; c++) ph = (ph ^ (unsigned char)*c) * 1099511628211ull;
        fprintf(stderr, "[rsx engine] pipeline %016llx: %s vp %d, fp %d,"
                        " %u constants -> %s handle=%u fp-hash=%016llx fp-size=%u blend=%u(%X/%X) vp-hlsl=%016llx fp-hlsl=%016llx vp-start=%u vp-instrs=%u"
                        " prec(h/x12/x9)=%u/%u/%u exptex=%u fp-struct=%016llx\n",
                (unsigned long long)key, fixed ? "built-in" : "guest",
                vi, fi, nconst, handle ? "ok" : job ? "compiling (draw skipped until it is)" : "FAILED (draw dropped)",
                handle, fh, fp_size,
                rs->blend_enable, rs->sf_rgb, rs->df_rgb, vh, ph, rsx_dsp_vp_start(&g.rsx), vp_instrs,
                g_rsx_fp_stats.prec[1], g_rsx_fp_stats.prec[2], g_rsx_fp_stats.prec[3], g_rsx_fp_stats.exp_tex,
                (unsigned long long)eng_fp_struct_id(fp_uc, fp_size));
        /* RSX_VP_HEX=<vp-hlsl hash>: that program's microcode, four words per
         * instruction, for decoding a field by hand against the decompiler. */
        { static unsigned long long want = 0; static int got = -1;
          if (got < 0) { const char* e = getenv("RSX_VP_HEX"); want = e ? strtoull(e, 0, 16) : 0; got = 0; }
          if (want && vh == want && !got && vp_uc) { got = 1;
              fprintf(stderr, "[vp-hex] vp-hlsl=%016llx start=%u instrs=%u\n", vh, rsx_dsp_vp_start(&g.rsx), vp_instrs);
              for (u32 i = 0; i < vp_instrs; i++) {
                  const u32* w = (const u32*)(vp_uc + i * 16);
                  fprintf(stderr, "[vp-hex] %3u: %08X %08X %08X %08X\n", i, w[0], w[1], w[2], w[3]); } } } } }

    g.pipelines[g.n_pipelines].key = key;
    g.pipelines[g.n_pipelines].handle = handle;
    g.pipelines[g.n_pipelines].fixed = (u8)fixed;
    g.pipelines[g.n_pipelines].pending = job ? 1 : 0;
    g.pipelines[g.n_pipelines].job = job;
    { u64 vf = 1469598103934665603ull, vh2 = 1469598103934665603ull;
      for (u32 i = 0; vp_uc && i < vp_instrs * 16u; i++) vf = (vf ^ vp_uc[i]) * 1099511628211ull;
      for (const char* c = s_vs_hlsl; *c; c++) vh2 = (vh2 ^ (unsigned char)*c) * 1099511628211ull;
      g.pipelines[g.n_pipelines].vp_fnv = vf;
      g.pipelines[g.n_pipelines].vp_hlsl = fixed ? 0 : vh2;
      u64 fh2 = 1469598103934665603ull;
      for (const char* c = s_ps_hlsl; *c; c++) fh2 = (fh2 ^ (unsigned char)*c) * 1099511628211ull;
      g.pipelines[g.n_pipelines].fp_hlsl = fixed ? 0 : fh2; }
    /* A pipeline built mid-game stalls the FIFO walker for as long as it
     * takes (decompile, translate, Metal compile): name every slow one. */
    { static double total_ms = 0;
      const double ms = (double)(t_create1.tv_sec - t_create0.tv_sec) * 1e3 +
                        (double)(t_create1.tv_nsec - t_create0.tv_nsec) / 1e6;
      total_ms += ms;
      s_fstat.pipes++; s_fstat.pipe_ms += ms;
      s_pt_win.pipes++; s_pt_win.pipe_ms += ms; s_pt_run.pipes++; s_pt_run.pipe_ms += ms;
      if (ms >= 20.0)
          fprintf(stderr, "[pipe-slow] frame %u: new pipeline took %.1f ms (vp-hlsl %016llx fp-hlsl %016llx); %u built, %.0f ms in all\n",
                  g.frames, ms, (unsigned long long)g.pipelines[g.n_pipelines].vp_hlsl,
                  (unsigned long long)g.pipelines[g.n_pipelines].fp_hlsl, g.n_pipelines + 1, total_ms); }
    eng_pipe_index_add(g.n_pipelines);
    if (fast) { *fast = want; fast->pipe = g.n_pipelines; }
    g.n_pipelines++;
    *out_fixed = fixed;
    return handle;
}

/* ---- draw accumulation --------------------------------------------------- */

static void dc_reset(void)
{
    dc.n_arr = dc.n_idx = dc.n_packets = 0;
    dc.n_refs = dc.n_source_refs = dc.n_verts = dc.n_cuts = 0;
    dc.out_verts = NULL;
    dc.refs_remapped = 0;
    dc.fetch_ok = 1;
    dc.inl = NULL;
    dc.inl_bytes = 0;
}

/* Room for `need` references in dc.refs, grown as dc_push_ref grows it. */
static int dc_reserve_refs(u64 need)
{
    if (need <= dc.cap_refs) return 1;
    if (need > 0xFFFFFFFFull) return 0;
    u32 next = dc.cap_refs ? dc.cap_refs : 4096u;
    while (next < need) next = next * 2u > next ? next * 2u : (u32)need;
    rsx_vertex_ref* r = (rsx_vertex_ref*)realloc(dc.refs, (size_t)next * sizeof(*r));
    if (!r) return 0;
    dc.refs = r;
    dc.cap_refs = next;
    return 1;
}

/* A mapped run of big-endian indices into dc.refs (room reserved), a restart
 * index becoming a cut at the reference position it falls on. Out of line
 * and one loop per width and restart mode: inlined into the fetch, the width
 * was tested and each index assembled a byte at a time on every index (after
 * NoahBPeterson's fork of ps3recomp, where it was 11.6% of the RSX thread). */
#define DC_DECODE(T, BSWAP, RESTART)                                              \
    for (u32 i = 0; i < count; i++) {                                             \
        T raw; memcpy(&raw, run + (size_t)i * sizeof(T), sizeof(T));             \
        const u32 index = (u32)BSWAP(raw);                                        \
        if (RESTART && index == restart_val) {                                    \
            if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts, n)) {   \
                dc.n_refs = n; return 0;                                          \
            }                                                                     \
            continue;                                                             \
        }                                                                         \
        out[n].vertex_id = index;                                                 \
        out[n].base_index = base_index;                                           \
        n++;                                                                      \
    }
static __attribute__((noinline)) int dc_decode_indices(const u8* run, u32 count, int is_u32,
                                                       int restart_en, u32 restart_val,
                                                       u32 base_index)
{
    rsx_vertex_ref* const out = dc.refs;
    u32 n = dc.n_refs;
    if (is_u32) {
        if (restart_en) { DC_DECODE(u32, __builtin_bswap32, 1) }
        else            { DC_DECODE(u32, __builtin_bswap32, 0) }
    } else {
        if (restart_en) { DC_DECODE(u16, __builtin_bswap16, 1) }
        else            { DC_DECODE(u16, __builtin_bswap16, 0) }
    }
    dc.n_refs = n;
    return 1;
}
#undef DC_DECODE

static int dc_push_ref(u32 vertex_id, u32 base_index)
{
    if (dc.n_refs >= dc.cap_refs) {
        const u32 next = dc.cap_refs ? dc.cap_refs * 2u : 4096u;
        rsx_vertex_ref* r = (rsx_vertex_ref*)realloc(dc.refs,
                                                     (size_t)next * sizeof(*r));
        if (!r) return 0;
        dc.refs = r;
        dc.cap_refs = next;
    }
    dc.refs[dc.n_refs].vertex_id = vertex_id;
    dc.refs[dc.n_refs].base_index = base_index;
    dc.n_refs++;
    return 1;
}

static int dc_reserve_verts(u64 bytes)
{
    if (bytes <= dc.verts_cap) return 1;
    u64 next = dc.verts_cap ? dc.verts_cap : (1u << 20);
    while (next < bytes) next *= 2u;
    u8* v = (u8*)realloc(dc.verts, (size_t)next);
    if (!v) return 0;
    dc.verts = v;
    dc.verts_cap = next;
    return 1;
}

static int dc_reserve_indices(u32 count)
{
    if (count <= g.index_cap) return 1;
    u32 next = g.index_cap ? g.index_cap : 4096u;
    while (next < count) next *= 2u;
    u32* p = (u32*)realloc(g.indices, (size_t)next * sizeof(u32));
    if (!p) return 0;
    g.indices = p;
    g.index_cap = next;
    return 1;
}

/* Turn this group's batches into a reference list, recording a CUT rather
 * than fetching a phantom vertex wherever the restart sentinel appears, then
 * collapse repeated references and fetch each unique vertex once.
 * rsx_live_draw.c's fetch_batches_hoisted (4165-4292). */
/* RSX_VFETCH_CHECK totals, printed at exit. */
static unsigned long *s_vfc_draws, *s_vfc_bad, *s_vfc_bytes;
static void eng_vfetch_check_summary(void)
{
    if (s_vfc_draws)
        fprintf(stderr, "[vfetch-check] total: %lu draws compared, %lu mismatched (%lu bytes)\n",
                *s_vfc_draws, *s_vfc_bad, *s_vfc_bytes);
}

/* ---- vertex cache -------------------------------------------------------- *
 *
 * Most of what a frame draws is the same static meshes from the same guest
 * vertex and index buffers, frame after frame, and converting them again was
 * most of the draw engine's time: a Drakengard 3 battle frame decodes ~280k
 * vertices (19 MB) from ~560k index references. A draw is keyed on everything
 * that decides its conversion other than memory -- the vertex layout, every
 * fetched attribute's descriptor and default, the index array and the batch
 * ranges -- and an entry is reused only when a hash of the bytes it read (the
 * index ranges, then each attribute's vertex span) still matches. The hash is
 * taken BEFORE the conversion reads memory, so a guest write racing it can
 * only cause a miss later, never a stale hit. RSX_VCACHE=0 turns it off;
 * RSX_VCACHE_CHECK=1 converts every hit again and compares. */
typedef struct { u32 location, start, len; } EngVCSpan;
/* What a hit reads is in the entry's first 128 bytes (with up to three spans),
 * and the table starts on a cache line: at a thousand draws a frame the misses
 * of these reads were a fifth of the draw preparation's own time, and
 * sink_end_impl asks for both lines ahead of the lookup. */
typedef struct {
    u64 key, content;                       /* key 0: empty slot            */
    u64 watch_stamp;                        /* write-watch stamp at the last hash */
    int watched;                            /* 1: every page was watched then */
    u32 last_frame;
    u32 n_verts, stride, n_source_refs, n_draw;
    int indexed;
    u32 n_spans;
    u32 buf;                                /* backend buffer, or 0          */
    u32 ib_off;                             /* the indices' offset in it     */
    u8* verts;
    u32* indices;
    size_t bytes;
    EngVCSpan span[RSX_DSP_NUM_VERTEX_ATTR];
    u8 pad[40];                             /* a whole number of 64-byte lines */
} EngVCEntry;
typedef struct {
    int ok;
    u64 content;
    u32 n_spans;
    EngVCSpan span[RSX_DSP_NUM_VERTEX_ATTR];
} EngVCFill;
#define ENG_VC_SLOTS  8192u                 /* power of two                 */
#define ENG_VC_BUDGET ((size_t)384 << 20)
#define ENG_VC_GPU_MIN ((size_t)64 << 10)    /* entries this big get a buffer */
static EngVCEntry* s_vc;
static void* s_vc_mem;                      /* what it was allocated as      */
static u32 s_vc_count;
static size_t s_vc_bytes;
static struct { unsigned long long hit, miss, stored, uncacheable, check_bad, stale, hit_watch; } s_vcstat;

static inline u64 eng_vc_mum(u64 a, u64 b)
{
    const __uint128_t r = (__uint128_t)a * b;
    return (u64)r ^ (u64)(r >> 64);
}

/* Four independent 128-bit-multiply lanes over 64-byte blocks; every byte
 * reaches every bit of the result, unlike the texture mutation hash. */
static u64 eng_vc_hash(const u8* p, size_t n, u64 seed)
{
    const u64 s0 = 0xa0761d6478bd642full, s1 = 0xe7037ed1a0b428dbull,
              s2 = 0x8ebc6af09c88c6e3ull, s3 = 0x589965cc75374cc3ull;
    u64 a = seed ^ s0, b = seed ^ s1, c = seed ^ s2, d = seed ^ s3;
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        u64 w[8];
        memcpy(w, p + i, sizeof w);
        a = eng_vc_mum(w[0] ^ s0, w[1] ^ a);
        b = eng_vc_mum(w[2] ^ s1, w[3] ^ b);
        c = eng_vc_mum(w[4] ^ s2, w[5] ^ c);
        d = eng_vc_mum(w[6] ^ s3, w[7] ^ d);
    }
    for (; i + 8 <= n; i += 8) {
        u64 w; memcpy(&w, p + i, 8);
        a = eng_vc_mum(w ^ s1, a ^ s2);
    }
    if (i < n) {
        u64 w = 0; memcpy(&w, p + i, n - i);
        b = eng_vc_mum(w ^ s3, b ^ s0);
    }
    const u64 h = eng_vc_mum(a ^ s1, b ^ s2) ^ eng_vc_mum(c ^ s3, d ^ s0);
    return eng_vc_mum(h ^ (u64)n, s1 ^ seed);
}

static int eng_vc_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_VCACHE"); on = !(e && e[0] == '0'); }
    return on;
}
static unsigned long long s_vc_checked, s_vc_check_bad_total;
static void eng_vc_check_summary(void)
{
    fprintf(stderr, "[vcache-check] %llu hits converted again, %llu mismatched\n",
            s_vc_checked, s_vc_check_bad_total);
}
static int eng_vc_checking(void)
{
    static int on = -1;
    if (on < 0) { on = getenv("RSX_VCACHE_CHECK") ? 1 : 0; if (on) atexit(eng_vc_check_summary); }
    return on;
}

/* Everything other than memory that decides the draw's conversion; 0 for a
 * draw the cache does not take (an inline stream, or no batches). */
static u64 eng_vc_key(const rsx_vertex_layout_plan* layout, u32 prim, int rebuild)
{
    /* A capture records the guest pages a draw reads (eng_guest_ptr); a
     * cache hit reads none, so while one runs every draw converts afresh. */
    if (!eng_vc_enabled() || g_rsx_capture_on || dc.inl || dc.inl_bytes) return 0;
    if (!dc.n_arr && !dc.n_idx) return 0;
    /* Nor while a tile is bound over main memory: a source inside one is read
     * through the tiling (eng_fetch_ptr), from other bytes than the range the
     * cache hashes and watches. */
    if (rsx_tiling_active()) return 0;
    u32 m[8 + RSX_DSP_NUM_VERTEX_ATTR * 6 + 2 * ENG_MAX_BATCHES * 2 + 16];
    u32 n = 0;
    m[n++] = prim; m[n++] = (u32)rebuild;
    m[n++] = layout->mask;                  /* the stride and the slots follow from it */
    m[n++] = rsx_dsp_vertex_data_base_offset(&g.rsx); m[n++] = rsx_dsp_reg(&g.rsx, 0x1FC0);
    /* The registers rsx_dsp_get_vertex_attr decodes (VTXFMT without its one
     * unused bit, VTXBUF_OFFSET with the location). The current value only
     * for an attribute that has no array: it feeds nothing else a cached
     * draw can hold (an array that cannot be read is not cached). */
    for (u32 slot = 0; slot < layout->count; slot++) {
        const u32 attr = layout->attrs[slot];
        const u32 fmt = rsx_dsp_reg(&g.rsx, 0x1740u + attr * 4u) & ~8u;
        m[n++] = fmt;
        m[n++] = rsx_dsp_reg(&g.rsx, 0x1680u + attr * 4u);
        if (!(fmt & 7u) || !(fmt & 0xF0u)) {
            float value[4];
            rsx_vertex_fetch_default(&g.rsx, attr, value);
            memcpy(&m[n], value, 16); n += 4;
        }
    }
    m[n++] = dc.n_arr;
    for (u32 b = 0; b < dc.n_arr; b++) { m[n++] = dc.arr[b].first; m[n++] = dc.arr[b].count; }
    m[n++] = dc.n_idx;
    for (u32 b = 0; b < dc.n_idx; b++) { m[n++] = dc.idx[b].first; m[n++] = dc.idx[b].count; }
    if (dc.n_idx) {
        rsx_dsp_index_array ia;
        rsx_dsp_get_index_array(&g.rsx, &ia);
        m[n++] = ia.offset; m[n++] = ia.location; m[n++] = ia.is_u32;
        m[n++] = rsx_dsp_vertex_data_base_index(&g.rsx);
        m[n++] = (u32)rsx_dsp_restart_index_enabled(&g.rsx, ia.is_u32);
        m[n++] = rsx_dsp_restart_index(&g.rsx);
    }
    const u64 k = eng_vc_hash((const u8*)m, (size_t)n * 4u, 0x5643414348450001ull);
    return k ? k : 1;
}

/* The index bytes the draw reads, batch by batch; 0 when a batch is not one
 * contiguous guest range. */
static int eng_vc_hash_indices(u64* h)
{
    if (!dc.n_idx) return 1;
    rsx_dsp_index_array ia;
    rsx_dsp_get_index_array(&g.rsx, &ia);
    const u32 esz = ia.is_u32 ? 4u : 2u;
    const u32 ia_loc = ia.location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL;
    for (u32 b = 0; b < dc.n_idx; b++) {
        const u64 start = (u64)ia.offset + (u64)dc.idx[b].first * esz;
        const u64 bytes = (u64)dc.idx[b].count * esz;
        if (!bytes) continue;
        if (start + bytes > 0x100000000ull) return 0;
        const u8* p = eng_guest_ptr(NULL, ia_loc, (u32)start, (u32)bytes);
        if (!p) return 0;
        *h = eng_vc_hash(p, (size_t)bytes, *h);
    }
    return 1;
}

static int eng_vc_hash_spans(const EngVCSpan* sp, u32 n, u64* h)
{
    for (u32 i = 0; i < n; i++) {
        const u8* p = eng_guest_ptr(NULL, sp[i].location, sp[i].start, sp[i].len);
        if (!p) return 0;
        *h = eng_vc_hash(p, sp[i].len, *h);
    }
    return 1;
}

/* An empty table in s_vc, on a cache line; 0 when there is no memory. */
static int eng_vc_table(void)
{
    void* m = calloc(1, (size_t)ENG_VC_SLOTS * sizeof(EngVCEntry) + 64u);
    if (!m) return 0;
    s_vc_mem = m;
    s_vc = (EngVCEntry*)(void*)(((uintptr_t)m + 63u) & ~(uintptr_t)63u);
    return 1;
}

static inline void eng_vc_prefetch(u64 key)
{
    if (!s_vc) return;
    const u8* p = (const u8*)&s_vc[(u32)key & (ENG_VC_SLOTS - 1u)];
    __builtin_prefetch(p);
    __builtin_prefetch(p + 64);
}

static EngVCEntry* eng_vc_slot(u64 key)
{
    if (!s_vc && !eng_vc_table()) return NULL;
    u32 i = (u32)key & (ENG_VC_SLOTS - 1u);
    for (u32 probe = 0; probe < ENG_VC_SLOTS; probe++) {
        EngVCEntry* e = &s_vc[i];
        if (!e->key || e->key == key) return e;
        i = (i + 1u) & (ENG_VC_SLOTS - 1u);
    }
    return NULL;
}

/* Arm the texture write-watch (vm_watch) over everything validating an entry
 * would hash -- its vertex spans and this draw's index ranges -- and return
 * the combined stamp; *trusted is 1 when every page is watched. Armed before
 * any hash, so a write during or after one changes the next stamp. */
int g_eng_vc_watch = 1;   /* DOD3_AB=vcwatch switches it in a run */
static u64 eng_vc_arm(const EngVCEntry* e, int* trusted)
{
    *trusted = 0;
    if (!g_eng_vc_watch || !eng_tex_watch_on() || g_rsx_capture_on) return 0;
    int ok = 1;
    u64 st = 0x5643574154434801ull;
    for (u32 i = 0; i < e->n_spans; i++) {
        u64 x = 0;
        if (!eng_tex_watch_arm(e->span[i].location, e->span[i].start, e->span[i].len, &x)) ok = 0;
        st = eng_vc_mum(st ^ x, 0x9E3779B97F4A7C15ull) + e->span[i].start;
    }
    if (dc.n_idx) {
        rsx_dsp_index_array ia;
        rsx_dsp_get_index_array(&g.rsx, &ia);
        const u32 esz = ia.is_u32 ? 4u : 2u;
        const u32 ia_loc = ia.location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL;
        for (u32 b = 0; b < dc.n_idx; b++) {
            const u64 start = (u64)ia.offset + (u64)dc.idx[b].first * esz;
            const u64 bytes = (u64)dc.idx[b].count * esz;
            if (!bytes) continue;
            if (start + bytes > 0x100000000ull) return 0;
            u64 x = 0;
            if (!eng_tex_watch_arm(ia_loc, (u32)start, (u32)bytes, &x)) ok = 0;
            st = eng_vc_mum(st ^ x, 0x9E3779B97F4A7C15ull) + start;
        }
    }
    *trusted = ok;
    return st;
}

/* A valid entry for the key: present, and the bytes it read unchanged --
 * known from the write-watch when every page it reads is watched and none
 * was written since the last check, otherwise by hashing them again (the
 * texture cache does the same; RSX_TEX_WATCH=0 turns both off). */
static EngVCEntry* eng_vc_lookup(u64 key)
{
    EngVCEntry* e = eng_vc_slot(key);
    if (!e || e->key != key) return NULL;
    int trusted = 0;
    const u64 st = eng_vc_arm(e, &trusted);
    if (trusted && e->watched && st == e->watch_stamp) {
        /* RSX_VC_WATCH_CHECK=1: hash anyway and count the hits the watch got
         * wrong (a write it never saw) as check mismatches. */
        static int chk = -1;
        if (chk < 0) chk = getenv("RSX_VC_WATCH_CHECK") ? 1 : 0;
        if (chk) {
            u64 hc = key;
            if (!eng_vc_hash_indices(&hc) || !eng_vc_hash_spans(e->span, e->n_spans, &hc) || hc != e->content) {
                s_vcstat.check_bad++;
                e->watched = 0;
                return NULL;
            }
        }
        s_vcstat.hit_watch++;
        e->last_frame = g.frames;
        return e;
    }
    u64 h = key;
    if (!eng_vc_hash_indices(&h) || !eng_vc_hash_spans(e->span, e->n_spans, &h) ||
        h != e->content) {
        s_vcstat.stale++;
        e->watched = 0;
        return NULL;
    }
    e->watch_stamp = st;
    e->watched = trusted;
    e->last_frame = g.frames;
    return e;
}

/* An entry reused (its second draw) and at least RSX_VCACHE_PROMOTE bytes
 * (default 4 KB, 0 never) gets a buffer of its own then, as one of
 * ENG_VC_GPU_MIN does when it is stored: from there on it is drawn in place
 * instead of copied into the per-submit arena at every draw. Doing it at the
 * second use leaves the entries drawn once as cheap as before. */
#define ENG_VC_PROMOTE_MIN ((size_t)4 << 10)
static size_t eng_vc_promote_min(void)
{
    static size_t v = (size_t)-1;
    if (v == (size_t)-1) { const char* e = getenv("RSX_VCACHE_PROMOTE");
                           v = e ? (size_t)strtoull(e, 0, 0) : ENG_VC_PROMOTE_MIN; }
    return v;
}
static void eng_vc_promote(EngVCEntry* e)
{
    if (!g.be->buffer_wrap || !g.be->draw_buffer || !g.be->buffer_release) return;
    const size_t vb = (size_t)e->n_verts * e->stride;
    const size_t ib = e->indexed ? (size_t)e->n_draw * sizeof(u32) : 0;
#ifdef _WIN32
    const size_t page = 4096u;
#else
    const size_t page = (size_t)getpagesize();
#endif
    const u32 ib_off = (u32)((vb + 255u) & ~(size_t)255u);
    const size_t total = ((size_t)ib_off + ib + page - 1u) & ~(page - 1u);
    if (total > 0xFFFFFFFFu) return;
    void* mem = NULL;
#ifdef _WIN32
    mem = _aligned_malloc(total, page);
    if (!mem) return;
#else
    if (posix_memalign(&mem, page, total) != 0) return;
#endif
    memcpy(mem, e->verts, vb);
    if (ib) memcpy((u8*)mem + ib_off, e->indices, ib);
    const double t_wrap = eng_now_ms();
    const u32 buf = g.be->buffer_wrap(g.be->user, mem, (u32)total);
    s_fstat.vc_wrap_ms += eng_now_ms() - t_wrap;
    if (!buf) {
#ifdef _WIN32
        _aligned_free(mem);
#else
        free(mem);
#endif
        return;
    }
    /* As eng_vc_store keeps them: the buffer's memory, which a backend that
     * copies (D3D12) has already let go of -- nothing reads them for an
     * entry with a buffer. */
    free(e->verts); free(e->indices);
    e->verts = (u8*)mem;
    e->indices = ib ? (u32*)((u8*)mem + ib_off) : NULL;
    e->buf = buf;
    e->ib_off = ib_off;
}

static void eng_vc_free(EngVCEntry* e)
{
    if (e->buf) g.be->buffer_release(g.be->user, e->buf);   /* frees later */
    else { free(e->verts); free(e->indices); }
    s_vc_bytes -= e->bytes;
    memset(e, 0, sizeof *e);
}

/* Over budget, or the table filling up: keep what the last two frames drew,
 * re-inserted so the probe chains stay intact, and drop the rest -- or
 * everything, when even the recent draws would leave it nearly full again. */
static void eng_vc_evict(void)
{
    const double t0 = eng_now_ms();
    const u32 before = s_vc_count;
    size_t recent = 0;
    u32 n_recent = 0;
    for (u32 i = 0; i < ENG_VC_SLOTS; i++)
        if (s_vc[i].key && s_vc[i].last_frame + 1u >= g.frames) { recent += s_vc[i].bytes; n_recent++; }
    const int keep_none = recent > ENG_VC_BUDGET / 2u || n_recent > ENG_VC_SLOTS / 2u;
    EngVCEntry* old = s_vc;
    void* old_mem = s_vc_mem;
    if (!eng_vc_table()) return;
    s_vc_count = 0;
    for (u32 i = 0; i < ENG_VC_SLOTS; i++) {
        EngVCEntry* e = &old[i];
        if (!e->key) continue;
        if (keep_none || e->last_frame + 1u < g.frames) { eng_vc_free(e); continue; }
        EngVCEntry* d = eng_vc_slot(e->key);
        if (!d) { eng_vc_free(e); continue; }
        *d = *e;
        s_vc_count++;
    }
    free(old_mem);
    s_fstat.vc_evicts++; s_fstat.vc_evict_ms += eng_now_ms() - t0; s_fstat.vc_evicted += before - s_vc_count;
}

/* RSX_VCACHE_GPU_MIN=<bytes>: the smallest entry given a buffer of its own. */
static size_t eng_vc_gpu_min(void)
{
    static size_t v = 0;
    if (!v) { const char* e = getenv("RSX_VCACHE_GPU_MIN");
              v = e ? (size_t)strtoull(e, 0, 0) : ENG_VC_GPU_MIN; if (!v) v = 1; }
    return v;
}

static void eng_vc_store(u64 key, const EngVCFill* f, const u8* verts,
                         u32 n_verts, u32 stride, u32 n_source_refs,
                         int indexed, const u32* indices, u32 n_draw)
{
    if (s_vc_bytes > ENG_VC_BUDGET || s_vc_count >= ENG_VC_SLOTS * 3u / 4u)
        eng_vc_evict();
    EngVCEntry* e = eng_vc_slot(key);
    if (!e) return;
    if (e->key) { eng_vc_free(e); s_vc_count--; }
    const size_t vb = (size_t)n_verts * stride;
    const size_t ib = indexed ? (size_t)n_draw * sizeof(u32) : 0;
    u8* v = NULL;
    u32* x = NULL;
    u32 buf = 0, ib_off = 0;
    /* A large entry lives in a buffer of its own that the GPU reads in place,
     * where a small one is copied into the per-submit arena with the rest. */
    if (vb + ib >= eng_vc_gpu_min() && g.be->buffer_wrap && g.be->draw_buffer &&
        g.be->buffer_release) {
        /* Page-aligned, a whole number of pages: what buffer_wrap takes. On
         * Windows the memory comes from _aligned_malloc and the backend frees
         * it with _aligned_free; elsewhere posix_memalign and free. */
#ifdef _WIN32
        const size_t page = 4096u;
#else
        const size_t page = (size_t)getpagesize();
#endif
        ib_off = (u32)((vb + 255u) & ~(size_t)255u);
        const size_t total = ((size_t)ib_off + ib + page - 1u) & ~(page - 1u);
        void* mem = NULL;
#ifdef _WIN32
        if (total <= 0xFFFFFFFFu) mem = _aligned_malloc(total, page);
        if (mem) {
#else
        if (total <= 0xFFFFFFFFu && posix_memalign(&mem, page, total) == 0) {
#endif
            memcpy(mem, verts, vb);
            if (ib) memcpy((u8*)mem + ib_off, indices, ib);
            { const double t_wrap = eng_now_ms();
              buf = g.be->buffer_wrap(g.be->user, mem, (u32)total);
              s_fstat.vc_wrap_ms += eng_now_ms() - t_wrap; }
            if (buf) { v = (u8*)mem; x = ib ? (u32*)((u8*)mem + ib_off) : NULL; }
#ifdef _WIN32
            else _aligned_free(mem);
#else
            else free(mem);
#endif
        }
    }
    if (!buf) {
        ib_off = 0;
        v = (u8*)malloc(vb ? vb : 1);
        x = ib ? (u32*)malloc(ib) : NULL;
        if (!v || (ib && !x)) { free(v); free(x); return; }
        memcpy(v, verts, vb);
        if (ib) memcpy(x, indices, ib);
    }
    e->key = key;
    e->content = f->content;
    e->watch_stamp = 0; e->watched = 0;   /* validated by hashing until a lookup arms the watch */
    e->last_frame = g.frames;
    e->n_verts = n_verts; e->stride = stride;
    e->n_source_refs = n_source_refs;
    e->indexed = indexed; e->n_draw = n_draw;
    e->n_spans = f->n_spans;
    memcpy(e->span, f->span, sizeof e->span);
    e->verts = v; e->indices = x;
    e->buf = buf; e->ib_off = ib_off;
    e->bytes = vb + ib;
    s_vc_bytes += e->bytes;
    s_vc_count++;
    s_vcstat.stored++;
    s_fstat.vc_store++; s_fstat.vc_bytes += vb + ib;
}

/* Whether a conversion that missed the cache is worth keeping. Most misses of
 * a frame are vertices a title writes anew for every frame (particles, the
 * interface, a ring buffer's next addresses): kept, they cost an allocation
 * and a copy each and never hit -- in captures of Drakengard 3, 95 to 99% of
 * the entries thrown out had not been used once. So a small one is kept only
 * when the same bytes come by a second time, which the content hash the miss
 * has already taken tells; a mesh that stays is converted twice instead of
 * once. A large one (what would get a buffer of its own) is kept at once: those
 * are mostly meshes, and converting one twice is dear. So is everything past
 * ENG_VC_PUT_OFF in one frame, several times what misses in an ordinary one:
 * a new scene's meshes, which the next frame would all convert again.
 * RSX_VCACHE_SECOND=0 keeps everything the first time. */
#define ENG_VC_SEEN    16384u               /* power of two */
#define ENG_VC_PUT_OFF 512u
static u64 s_vc_seen[ENG_VC_SEEN];
static int eng_vc_keep(u64 content, size_t bytes)
{
    static int second = -1;
    if (second < 0) { const char* e = getenv("RSX_VCACHE_SECOND"); second = !(e && e[0] == '0'); }
    if (!second || bytes >= eng_vc_gpu_min()) return 1;
    u64* s = &s_vc_seen[(u32)(content ^ (content >> 32)) & (ENG_VC_SEEN - 1u)];
    if (*s == content) return 1;
    static u32 frame, n;
    if (frame != g.frames) { frame = g.frames; n = 0; }
    if (n >= ENG_VC_PUT_OFF) return 1;
    n++;
    *s = content;
    return 0;
}

/* The prepared plan's vertex spans, merged where interleaved attributes
 * overlap, hashed into the fill. 0 when an attribute has no single span. */
static int eng_vc_fill_spans(EngVCFill* f, const rsx_vertex_fetch_plan* plan)
{
    EngVCSpan sp[RSX_DSP_NUM_VERTEX_ATTR];
    u32 n = 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const rsx_vertex_fetch_attr* a = &plan->attr[plan->layout.attrs[slot]];
        if (!a->desc.type || !a->desc.size) continue;
        if (!a->stable_base || !a->elem_size) return 0;
        /* As the fetch plan resolves it: the sum wraps at 2^28. */
        const u64 prefix = rsx_dsp_resolve_vertex_offset(plan->base_offset, a->desc.offset);
        const u64 start = prefix + (u64)a->stable_first * a->stride;
        const u64 end = prefix + (u64)a->stable_last * a->stride + a->elem_size;
        if (end <= start || end > 0x100000000ull) return 0;
        EngVCSpan s = { a->desc.location, (u32)start, (u32)(end - start) };
        u32 k = n;
        while (k > 0 && (sp[k - 1].location > s.location ||
                         (sp[k - 1].location == s.location && sp[k - 1].start > s.start))) {
            sp[k] = sp[k - 1]; k--;
        }
        sp[k] = s; n++;
    }
    f->n_spans = 0;
    for (u32 i = 0; i < n; i++) {
        EngVCSpan* last = f->n_spans ? &f->span[f->n_spans - 1] : NULL;
        if (last && last->location == sp[i].location &&
            sp[i].start <= last->start + last->len) {
            const u32 end = sp[i].start + sp[i].len;
            if (end > last->start + last->len) last->len = end - last->start;
        } else {
            f->span[f->n_spans++] = sp[i];
        }
    }
    return eng_vc_hash_spans(f->span, f->n_spans, &f->content);
}

static void dc_fetch(const rsx_vertex_layout_plan* layout, int allow_remap,
                     EngVCFill* vc_fill)
{
    /* The index bytes are hashed before they are read; see the cache note. */
    if (vc_fill && vc_fill->ok && !eng_vc_hash_indices(&vc_fill->content))
        vc_fill->ok = 0;

    for (u32 b = 0; b < dc.n_arr && dc.fetch_ok; b++)
        for (u32 i = 0; i < dc.arr[b].count && dc.fetch_ok; i++)
            if (!dc_push_ref(dc.arr[b].first + i, 0)) dc.fetch_ok = 0;

    if (dc.n_idx && dc.fetch_ok) {
        const u32 base_index = rsx_dsp_vertex_data_base_index(&g.rsx);
        rsx_dsp_index_array ia;
        rsx_dsp_get_index_array(&g.rsx, &ia);
        const u32 esz = ia.is_u32 ? 4u : 2u;
        const int restart_en = rsx_dsp_restart_index_enabled(&g.rsx, ia.is_u32);
        const u32 restart_val = rsx_dsp_restart_index(&g.rsx);
        /* The index array's location field is a DMA selector, not the
         * rsx_dsp location enum: 0 selects local memory. */
        const u32 ia_loc = ia.location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL;

        for (u32 b = 0; b < dc.n_idx && dc.fetch_ok; b++) {
            const u32 first = dc.idx[b].first, count = dc.idx[b].count;
            const u64 start = (u64)ia.offset + (u64)first * esz;
            const u64 bytes = (u64)count * esz;
            const u8* run = NULL;
            if (count && start <= 0xFFFFFFFFull && bytes <= 0xFFFFFFFFull &&
                start + bytes <= 0x100000000ull)
                run = eng_fetch_ptr(NULL, ia_loc, (u32)start, (u32)bytes);
            if (run && count && !eng_slow()) {
                if (!dc_reserve_refs((u64)dc.n_refs + count) ||
                    !dc_decode_indices(run, count, ia.is_u32, restart_en, restart_val, base_index))
                    dc.fetch_ok = 0;
                continue;
            }
            for (u32 i = 0; i < count && dc.fetch_ok; i++) {
                const u8* p = run ? run + (size_t)i * esz
                    : eng_fetch_ptr(NULL, ia_loc, ia.offset + (first + i) * esz, esz);
                if (!p) { dc.fetch_ok = 0; break; }
                const u32 index = ia.is_u32
                    ? (((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3])
                    : (u32)((p[0] << 8) | p[1]);
                if (restart_en && index == restart_val) {
                    if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts,
                                              dc.n_refs))
                        dc.fetch_ok = 0;
                    continue;
                }
                if (!dc_push_ref(index, base_index)) dc.fetch_ok = 0;
            }
        }
    }
    if (!dc.fetch_ok) return;

    dc.n_source_refs = dc.n_refs;
    /* Only a topology this engine rebuilds through an index buffer may share
     * repeated references. A line strip or a point list is drawn in the order
     * it arrived, so collapsing duplicates would reorder it. */
    int repeats = dc.n_idx != 0;    /* array draws whose ranges follow one another repeat no vertex */
    for (u32 b = 1; b < dc.n_arr && !repeats; b++)
        repeats = (u64)dc.arr[b].first < (u64)dc.arr[b - 1].first + dc.arr[b - 1].count;
    if (allow_remap && dc.n_refs > 1 && (repeats || eng_slow())) {
        u32 unique = dc.n_refs;
        if (rsx_vertex_remap_build(&dc.ref_remap, dc.refs, dc.n_refs, &unique)) {
            dc.refs_remapped = unique < dc.n_refs;
            dc.n_refs = unique;
        }
    }

    dc.layout = *layout;
    rsx_vertex_fetch_plan_init(&dc.fetch_plan, &g.rsx, layout, eng_fetch_ptr, NULL);
    rsx_vertex_fetch_plan_set_inline(&dc.fetch_plan, &g.rsx, dc.inl, dc.inl_bytes);
    rsx_vertex_fetch_plan_prepare(&dc.fetch_plan, dc.refs, dc.n_refs);
    if (vc_fill && vc_fill->ok && !eng_vc_fill_spans(vc_fill, &dc.fetch_plan))
        vc_fill->ok = 0;
    if (!dc_reserve_verts((u64)dc.n_refs * layout->stride)) {
        dc.fetch_ok = 0;
        return;
    }
    /* rsx_vertex_fetch_all decodes attribute by attribute (one format
     * dispatch per attribute, not per component per vertex); it was the
     * largest share of the draw engine's time. RSX_VFETCH_ONE=1 keeps the
     * per-vertex rsx_vertex_fetch_one path; RSX_VFETCH_CHECK=1 runs both on
     * every draw and reports any byte that differs. */
    static int vf_mode = -1;
    if (vf_mode < 0) vf_mode = getenv("RSX_VFETCH_ONE") ? 1 : getenv("RSX_VFETCH_CHECK") ? 2 : 0;
    if (vf_mode == 1) {
        for (u32 i = 0; i < dc.n_refs; i++) {
            u8* dst = layout->stride ? dc.verts + (u64)i * layout->stride : NULL;
            if (!rsx_vertex_fetch_one(&dc.fetch_plan, &dc.refs[i], dst)) {
                dc.fetch_ok = 0;
                return;
            }
        }
    } else {
        const int ok = rsx_vertex_fetch_all(&dc.fetch_plan, dc.refs, dc.n_refs, dc.verts);
        if (vf_mode == 2) {
            static u8* ref_buf; static u64 ref_cap;
            static unsigned long draws, bad_draws, bad_bytes;
            static int summary_armed = 0;
            if (!summary_armed) { summary_armed = 1; atexit(eng_vfetch_check_summary); }
            s_vfc_draws = &draws; s_vfc_bad = &bad_draws; s_vfc_bytes = &bad_bytes;
            const u64 bytes = (u64)dc.n_refs * layout->stride;
            int ref_ok = 1;
            if (bytes > ref_cap) { free(ref_buf); ref_buf = (u8*)malloc(bytes); ref_cap = ref_buf ? bytes : 0; }
            if (ref_buf || !bytes) {
                for (u32 i = 0; i < dc.n_refs && ref_ok; i++)
                    if (!rsx_vertex_fetch_one(&dc.fetch_plan, &dc.refs[i],
                                              layout->stride ? ref_buf + (u64)i * layout->stride : NULL))
                        ref_ok = 0;
                draws++;
                unsigned long nb = 0;
                if (ok == ref_ok && ok)
                    for (u64 k = 0; k < bytes; k++) nb += dc.verts[k] != ref_buf[k];
                if (ok != ref_ok || nb) {
                    bad_draws++; bad_bytes += nb;
                    if (bad_draws <= 8)
                        fprintf(stderr, "[vfetch-check] f%u MISMATCH: fetch_all ok=%d fetch_one ok=%d, %lu of %llu bytes differ (verts=%u stride=%u)\n",
                                g.frames, ok, ref_ok, nb, (unsigned long long)bytes, dc.n_refs, layout->stride);
                }
                if ((draws % 20000) == 0)
                    fprintf(stderr, "[vfetch-check] %lu draws compared, %lu mismatched (%lu bytes)\n", draws, bad_draws, bad_bytes);
            }
        }
        if (!ok) {
            dc.fetch_ok = 0;
            return;
        }
    }
    dc.n_verts = dc.n_refs;
}

/* ---- sink ---------------------------------------------------------------- */

static void sink_begin(void* user, const rsx_dispatch* r, u32 prim)
{
    (void)user; (void)r; (void)prim;
    dc_reset();
}

static void eng_warn_batch_limit(void)
{
    static int warned;
    if (!warned) {
        warned = 1;
        fprintf(stderr, "[rsx] draw exceeded %u batches, dropping excess packets\n", (unsigned)ENG_MAX_BATCHES);
    }
}

static void sink_draw_arrays(void* user, const rsx_dispatch* r, u32 first, u32 count)
{
    (void)user; (void)r;
    dc.n_packets++;
    if (dc.n_arr >= ENG_MAX_BATCHES) { eng_warn_batch_limit(); return; }
    dc.arr[dc.n_arr].first = first;
    dc.arr[dc.n_arr].count = count;
    dc.n_arr++;
}

/* INLINE_ARRAY delivers one finished stream rather than a (first, count)
 * range; queue it as an ordinary consecutive batch and let the fetch plan
 * read the vertices out of it (rsx_vertex_fetch_plan_set_inline). */
static void sink_inline_array(void* user, const rsx_dispatch* r,
                              const u8* data, u32 bytes)
{
    (void)user;
    const u32 stride = rsx_vertex_inline_layout(r, NULL);
    if (!stride || bytes < stride) return;
    dc.inl = data;
    dc.inl_bytes = bytes;
    dc.n_packets++;
    if (dc.n_arr >= ENG_MAX_BATCHES) { eng_warn_batch_limit(); return; }
    dc.arr[dc.n_arr].first = 0;
    dc.arr[dc.n_arr].count = bytes / stride;
    dc.n_arr++;
}

static void sink_draw_index(void* user, const rsx_dispatch* r, u32 first, u32 count)
{
    (void)user; (void)r;
    dc.n_packets++;
    if (dc.n_idx >= ENG_MAX_BATCHES) { eng_warn_batch_limit(); return; }
    dc.idx[dc.n_idx].first = first;
    dc.idx[dc.n_idx].count = count;
    dc.n_idx++;
}

/* Which texture units this draw binds, and from where: a unit naming a
 * registered colour surface samples that live target rather than guest
 * memory (every post-process, shadow and reflection in a PS3 title is a
 * render-to-texture read back through a texture unit), a unit naming a
 * tracked zeta in DEPTH24_D8 samples its snapshot, and everything else is a
 * guest upload (rsx_live_draw.c:5986-6062). */
static int s_zeta_alias_log;   /* print the next pipeline's fragment constants */
static void eng_surface_dump_now(void);   /* every registered surface, now */
static const char* s_dump_tag = "";        /* file-name suffix for the dumps above */
/* RSX_SNAP_STATS=1: every 300 frames, how many draws sampled the target they
 * write (each a full copy of it), how many texture-cache invalidations
 * (NV4097 0x1FD8) the title sent, and how many of those copies came with no
 * invalidation since the previous copy of the same target. */
static int s_snap_stats = -1;
static unsigned long s_snap_n, s_snap_noinval, s_inval_n[4], s_snap_unused, s_snap_alpha_n;
static u32 s_snap_last_surface = ~0u; static unsigned long s_inval_at_last_snap = ~0ul, s_inval_total;
static void snap_stats_frame(void)
{
    static u32 last;
    if (g.frames - last < 300) return;
    last = g.frames;
    fprintf(stderr, "[snap-stats] 300 frames: %lu own-target copies (%lu with no texture-cache invalidation since the last), "
            "%lu own-target units the program does not sample (no copy), %lu it reads only the alpha of (an earlier copy); invalidations arg1 %lu arg2 %lu arg3 %lu other %lu\n",
            s_snap_n, s_snap_noinval, s_snap_unused, s_snap_alpha_n, s_inval_n[1], s_inval_n[2], s_inval_n[3], s_inval_n[0]);
    s_snap_n = s_snap_noinval = s_snap_unused = s_snap_alpha_n = 0; s_inval_n[0] = s_inval_n[1] = s_inval_n[2] = s_inval_n[3] = 0;
}

/* PS3RECOMP_ENG_FEEDBACK_PER_PASS=1 (off by default): own-target samples in
 * one pass share a snapshot (eng_feedback_shared). Without it every such
 * sample takes its own. */
static int eng_feedback_per_pass(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_FEEDBACK_PER_PASS"); on = e && *e && atoi(e) != 0; }
    return on;
}

/* Note the colour target set and zeta a draw or clear goes to: a change from
 * the last one starts a new pass (g.pass_serial). The zeta is told apart by
 * its location and offset registers, which is all a clear has to hand without
 * creating the target; a change of the zeta's format alone does not start a
 * pass. Only the shared copy reads the pass, so nothing is noted without it. */
static void eng_pass_note(const u32* targets, u32 n_targets)
{
    if (!eng_feedback_per_pass()) return;
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    int same = g.pass_serial && g.pass_n == n_targets &&
               g.pass_zloc == sf.zeta_location && g.pass_zoff == sf.zeta_offset;
    for (u32 k = 0; same && k < n_targets; k++) same = g.pass_targets[k] == targets[k];
    if (same) return;
    g.pass_serial++;
    g.pass_n = n_targets;
    memcpy(g.pass_targets, targets, n_targets * sizeof(u32));
    g.pass_zloc = sf.zeta_location;
    g.pass_zoff = sf.zeta_offset;
}

/* Whether surface `s`'s own-target copy may serve another sample. Only with
 * PS3RECOMP_ENG_FEEDBACK_PER_PASS=1; by default it never does.
 *
 * A host pass cannot sample a colour attachment it is writing, so a draw
 * that samples the target it draws into reads a copy of it, and the copy is
 * taken again for every such draw. A frame that draws a few hundred sprites
 * into a full-size scene target, with two fragment programs sampling that
 * target, then copies the whole target a few hundred times.
 *
 * Opted in, the copy is made once per pass and shared by every own-target
 * sample in it, so it shows the target as it was at the pass's first such
 * draw, not as the draws before it in the same pass left it. A new pass (the
 * colour set or zeta changed, or a frame was presented), a clear of the
 * target and its re-creation each retire the copy. The copy is the
 * backend's: color_snapshot keeps one per target and refills it when asked,
 * so sharing is binding the handle again without asking. */
static int eng_feedback_shared(const eng_surface* s)
{
    return eng_feedback_per_pass() && s->feedback && s->feedback_pass &&
           s->feedback_pass == g.pass_serial;
}

/* An own-target copy that only its alpha is read from.
 *
 * Unreal Engine 3 keeps the scene's depth in the alpha of its half-float
 * colour target, and its soft particles read that to fade where they meet the
 * scene: a draw that samples the target it writes, as above -- but the fetch
 * writes a register's w and nothing else, and the particle itself blends its
 * colour and leaves the alpha alone (zero times its own, one times the
 * target's). So the copy the particle before it took still has the right
 * alpha, however many have been drawn over the colour since, and is bound
 * again instead of being refilled: in an explosion or a burst of sparks that
 * is a hundred copies a frame, each two waits for an idle pipe.
 *
 * The copy is good (feedback_alpha) from when it is taken until something may
 * have written the target's alpha -- a draw that does not leave it alone, a
 * clear, the target made again -- or the frame ends. RSX_SNAP_ALPHA=0: every
 * such draw takes its own. */
int g_rsx_snap_alpha = -1;
static int eng_feedback_alpha_on(void)
{
    if (g_rsx_snap_alpha < 0) { const char* e = getenv("RSX_SNAP_ALPHA"); g_rsx_snap_alpha = !(e && e[0] == '0'); }
    return g_rsx_snap_alpha;
}
/* A program RSX_FP_OVERRIDE_DIR has a file for may read what the title's own
 * does not. */
static int eng_fp_has_override(const rsx_fp_program* p, const u8* uc)
{
    static u8 known[8192 + 1];   /* by rsx_fp_program.id: 1 no, 2 yes */
    if (p->id >= sizeof known) return 1;
    if (!known[p->id]) {
        const char* dir = getenv("RSX_FP_OVERRIDE_DIR");
        known[p->id] = 1;
        if (dir && *dir) {
            char path[1100];
            snprintf(path, sizeof path, "%s/%016llx.hlsl", dir, (unsigned long long)eng_fp_struct_id(uc, p->size));
            FILE* f = fopen(path, "rb");
            if (f) { fclose(f); known[p->id] = 2; }
        }
    }
    return known[p->id] == 2;
}
/* Whether the draw takes nothing but the target's alpha from unit u. */
static int eng_reads_alpha_only(u32 u, const rsx_dsp_texture* t, const eng_surface* s)
{
    if (!eng_feedback_alpha_on() || eng_slow() || s->fmt != RSX_BE_FMT_R16G16B16A16F) return 0;
    const rsx_fp_program* p = s_draw_open && s_progs.valid ? s_progs.known : NULL;
    if (!p || ((p->rgb >> u) & 1u) || !s_progs.fp || eng_fp_has_override(p, s_progs.fp)) return 0;
    u8 sel[4];               /* A, R, G, B: where each comes from */
    rsx_texture_component_remap(t->remap & 0xFFFFu, t->format & 0x9Fu, sel);
    return sel[0] == 3u || sel[0] == RSX_REMAP_ZERO || sel[0] == RSX_REMAP_ONE;
}
/* Whether a draw in this state leaves its first target's alpha as it was. */
static int eng_keeps_alpha(const rsx_be_render_state* rs)
{
    if (!((rs->color_mask >> 24) & 0xFFu)) return 1;
    return rs->rt_fp16 && rs->blend_enable && rs->sf_a == 0u && rs->df_a == 1u && rs->eq_a == 0x8006u;
}

/* Whether a surface or a zeta may be at this address: a bit a hash of the
 * address, for all of them, set again when the tables change. No: there is
 * none. Yes: look. A draw's textures are nearly all "no", and each was looked
 * for in both tables. */
static int eng_target_maybe(u32 location, u32 offset)
{
    static u64 bits[32];
    static u32 gen;
#define ENG_TARGET_BIT(l, o) ((u32)((((u64)(o) << 1 | (l)) * 0x9E3779B97F4A7C15ull) >> 53))
    if (gen != s_targets_gen) {
        gen = s_targets_gen;
        memset(bits, 0, sizeof bits);
        for (u32 i = 0; i < g.n_surfaces; i++) {
            const u32 b = ENG_TARGET_BIT(g.surfaces[i].location, g.surfaces[i].offset);
            bits[b >> 6] |= 1ull << (b & 63u);
        }
        for (u32 i = 0; i < g.n_zdepths; i++) {
            const u32 b = ENG_TARGET_BIT(g.zdepths[i].location, g.zdepths[i].offset);
            bits[b >> 6] |= 1ull << (b & 63u);
        }
    }
    const u32 b = ENG_TARGET_BIT(location, offset);
#undef ENG_TARGET_BIT
    return (int)((bits[b >> 6] >> (b & 63u)) & 1u);
}

static u32 sink_bind_textures(const u32* target_slots, u32 n_targets,
                              u32 current_zslot,
                              u32 textures[RSX_BE_MAX_TEXTURES],
                              rsx_be_sampler_desc samplers[RSX_BE_MAX_TEXTURES])
{
    /* Per unit, the cache entry it was bound to last time and everything that
     * answer rested on: the unit's registers, the target tables (it names
     * none of them) and the texture cache. In the frame the entry's bytes
     * were checked in, it is bound again without looking anything up. */
    static struct { u32 rev, targets, frame, tex, tex_gen, standin; } bound[RSX_BE_MAX_TEXTURES];
    eng_pass_note(target_slots, n_targets);
    const u32 mask = eng_units(eng_fp_reads());   /* on, and sampled */
    const u32 standin = s_standin_gen;
    for (u32 left = mask; left; left &= left - 1u) {
        const u32 u = (u32)__builtin_ctz(left);
        samplers[u] = s_unit[u].samp;
        if (bound[u].rev == s_unit[u].rev && bound[u].targets == s_targets_gen && bound[u].frame == g.frames &&
            bound[u].tex_gen == s_tex_gen && bound[u].standin == standin && !eng_slow()) {
            eng_texture* e = &g.textures[bound[u].tex];
            if (e->handle) {
                e->last_use_serial = ++g.texture_use_serial;
                textures[u] = e->handle;
                continue;
            }
        }
        const rsx_dsp_texture t = g.decoded_textures[u];

        int sampled = -1, unused_own = 0;
        /* DXT data is never a render target's output: no surface colour
         * format is block-compressed, so whatever a compressed texture names
         * came from memory. Matching it against a target at the same offset
         * found the current colour target and dropped the draw as an
         * incompatible feedback read (a 16x16 DXT1 texture over a 1280x720
         * target in Resistance: Fall of Man). Neither colour nor depth
         * surfaces are looked up for it. */
        const u32 base_fmt = s_unit[u].base_fmt;
        const int compressed = s_unit[u].compressed;
        int plain = 1;       /* it names no target the engine keeps */
        const int maybe = eng_slow() || eng_target_maybe(t.location, t.offset);
        for (u32 i = 0; i < g.n_surfaces && !compressed && maybe; i++) {
            if (!g.surfaces[i].handle || g.surfaces[i].location != t.location ||
                g.surfaces[i].offset != t.offset)
                continue;
            plain = 0;
            g.surfaces[i].last_use = g.frames;
            /* Not one this draw writes: reading a target a pass is writing
             * is undefined on every API, and an MRT set writes more than
             * one of them. */
            int own = 0;
            for (u32 k = 0; k < n_targets; k++) if (target_slots[k] == i) own = 1;
            if (own) {
                /* A unit left enabled from an earlier pass that this
                 * program never samples: nothing to copy, and a full copy
                 * of a 4K target is ~0.1 ms of GPU. (Drakengard 3's ~95
                 * own-target copies a frame in its destruction scenes are
                 * not this case -- each of those programs samples the scene
                 * at an offset, heat haze, and needs the copy.)
                 * RSX_SNAP_ALL=1 copies regardless. */
                { static int all = -1; if (all < 0) all = getenv("RSX_SNAP_ALL") ? 1 : 0;
                  const u8* vpu; u32 vpn; const u8* fpu = NULL; u32 fpn = 0;
                  const int got = !all && eng_guest_programs(&vpu, &vpn, &fpu, &fpn);
                  if (got && fpu &&
                      !(((s_progs.tex_valid ? s_progs.tex : rsx_fp_texture_mask(fpu, fpn)) >> u) & 1u)) {
                      if (s_snap_stats > 0) s_snap_unused++;
                      unused_own = 1;
                      break;
                  } }
                /* The draw samples the target it writes. Drakengard 3's
                 * post-process runs in place in the back buffer it then
                 * flips; binding the live target is undefined, and the old
                 * fallback -- the guest's stale bytes -- came out white on
                 * every such frame. Sample a copy taken at this point. */
                if (s_snap_stats < 0) s_snap_stats = getenv("RSX_SNAP_STATS") ? 1 : 0;
                /* The copy an earlier draw of this pass took, when shared
                 * (eng_feedback_shared); else a new one, counted. */
                u32 snap = eng_feedback_shared(&g.surfaces[i]) ? g.surfaces[i].feedback : 0;
                /* ... or an earlier one whose alpha is still the target's,
                 * when that is all this draw reads (eng_reads_alpha_only). */
                if (!snap && g.surfaces[i].feedback && g.surfaces[i].feedback_alpha == g.frames + 1u &&
                    eng_reads_alpha_only(u, &t, &g.surfaces[i])) {
                    snap = g.surfaces[i].feedback;
                    s_snap_alpha_n++;
                }
                if (!snap) {
                    if (s_snap_stats) {
                        s_snap_n++;
                        if (s_snap_last_surface == i && s_inval_at_last_snap == s_inval_total) s_snap_noinval++;
                        s_snap_last_surface = i; s_inval_at_last_snap = s_inval_total;
                        snap_stats_frame();
                    }
                    snap = g.be->color_snapshot
                        ? g.be->color_snapshot(g.be->user, g.surfaces[i].handle) : 0;
                    g.surfaces[i].feedback = snap;
                    g.surfaces[i].feedback_pass = snap ? g.pass_serial : 0;
                    g.surfaces[i].feedback_alpha = snap ? g.frames + 1u : 0;
                }
                if (snap) {
                    const u32 view = g.be->surface_view
                        ? g.be->surface_view(g.be->user, snap, t.remap & 0xFFFFu, t.format) : 0;
                    textures[u] = view ? view : snap;
                    { static int _n = 0; if (_n < 4 && ++_n)
                        fprintf(stderr, "[rsx engine] unit %u samples its own target s%u: bound a copy\n", u, i); }
                }
                break;
            }
            sampled = (int)i;
            break;
        }
        if (unused_own) continue;   /* bound to nothing: the program never reads it */
        if (textures[u]) continue;
        if (sampled >= 0) {
            const u32 view = g.be->surface_view
                ? g.be->surface_view(g.be->user, g.surfaces[sampled].handle,
                                     t.remap & 0xFFFFu, t.format)
                : 0;
            textures[u] = view ? view : g.surfaces[sampled].handle;
            continue;
        }
        /* A non-depth format over a tracked zeta: the title reads its depth
         * buffer's bytes as colour (UE3 decodes D24 from A8R8G8B8 with a dot
         * product). Report each (offset, format) once. */
        if (!compressed && base_fmt != RSX_TEX_FMT_DEPTH24_D8 && base_fmt != 0x92u) {
            for (u32 i = 0; i < g.n_zdepths && maybe; i++)
                if (g.zdepths[i].location == t.location && g.zdepths[i].offset == t.offset) {
                    plain = 0;
                    g.zdepths[i].last_use = g.frames;
                    static u32 seen[16][2]; static u32 nseen = 0; int dup = 0;
                    for (u32 k = 0; k < nseen; k++) if (seen[k][0] == t.offset && seen[k][1] == t.format) dup = 1;
                    /* Bind the depth packed as those bytes, through the unit's
                     * own remap, when it is A8R8G8B8. The packed image is a
                     * copy, so this also works for the zeta the draw has bound:
                     * UE3's shadow projection keeps the scene depth attached
                     * for its stencil test while it reads that depth back,
                     * and skipping the zeta-in-use case handed it the guest
                     * bytes (all zero), so it rebuilt every receiver at the
                     * near plane and no character cast a shadow.
                     * RSX_NO_DEPTH_AS_COLOR=1 leaves the guest bytes. */
                    { static int off = -1; if (off < 0) off = getenv("RSX_NO_DEPTH_AS_COLOR") ? 1 : 0;
                      if (!off && base_fmt == 0x85u) {
                          const u32 pk = eng_zdepth_packed(i, t.width, t.height);
                          if (pk) {
                              const u32 view = g.be->surface_view
                                  ? g.be->surface_view(g.be->user, pk, t.remap & 0xFFFFu, t.format) : 0;
                              textures[u] = view ? view : pk;
                          }
                      } }
                    if (!dup && nseen < 16) { seen[nseen][0] = t.offset; seen[nseen][1] = t.format; nseen++;
                        fprintf(stderr, "[rsx engine] unit %u reads zeta %u (loc %u off 0x%08X %ux%u) as format 0x%02X %ux%u remap 0x%04X -- depth as colour\n",
                                u, i, t.location, t.offset, g.zdepths[i].w, g.zdepths[i].h, t.format, t.width, t.height, t.remap & 0xFFFFu);
                        s_zeta_alias_log = 1; }
                    break;
                }
        }
        if (textures[u]) continue;
        if (base_fmt == RSX_TEX_FMT_DEPTH24_D8) {
            int found = 0;
            for (u32 i = 0; i < g.n_zdepths; i++)
                if (g.zdepths[i].location == t.location &&
                    g.zdepths[i].offset == t.offset && current_zslot != i) {
                    found = 1;
                    g.zdepths[i].last_use = g.frames;
                    const u32 snap = eng_zdepth_snapshot(i, t.width, t.height);
                    if (snap) textures[u] = snap;
                    else { static int n = 0; if (n < 6 && ++n)
                        fprintf(stderr, "[rsx engine] depth texture unit %u (loc %u off 0x%08X %ux%u): tracked zeta %u has no snapshot (handle %u had_write %u)\n",
                                u, t.location, t.offset, t.width, t.height, i, g.zdepths[i].handle, g.zdepths[i].had_write); }
                    break;
                }
            if (!found) { static int n = 0; if (n < 6 && ++n) {
                fprintf(stderr, "[rsx engine] depth texture unit %u (loc %u off 0x%08X %ux%u zfunc %u): no tracked zeta matches; zetas:",
                        u, t.location, t.offset, t.width, t.height, (t.wrap >> 28) & 0xFu);
                for (u32 i = 0; i < g.n_zdepths; i++) fprintf(stderr, " %u:%u/0x%08X/%ux%u%s", i, g.zdepths[i].location, g.zdepths[i].offset, g.zdepths[i].w, g.zdepths[i].h, current_zslot == i ? "(bound)" : "");
                fputc('\n', stderr); } }
            if (textures[u]) continue;
        }
        textures[u] = eng_texture_slot(t.location, t.offset, t.format,
                                       t.width, t.height, t.mipmaps, t.pitch,
                                       (int)t.cubemap, t.remap & 0xFFFFu,
                                       (t.dimension == 3 && !t.cubemap) ? t.depth : 1u);
        bound[u].rev = 0;   /* (s_unit_rev starts at 1) */
        if (plain && textures[u] && s_tex_entry != ENG_INVALID && base_fmt != RSX_TEX_FMT_DEPTH24_D8 &&
            g.textures[s_tex_entry].last_hash_frame == g.frames) {
            bound[u].rev = s_unit[u].rev; bound[u].targets = s_targets_gen; bound[u].frame = g.frames;
            bound[u].tex = s_tex_entry; bound[u].tex_gen = s_tex_gen; bound[u].standin = standin;
        }
    }
    return mask;
}

static u32 sink_bind_vertex_textures(
    u32 vtex_mask, u32 textures[RSX_BE_MAX_VERTEX_TEXTURES],
    rsx_be_sampler_desc samplers[RSX_BE_MAX_VERTEX_TEXTURES])
{
    u32 bound = 0;
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) {
        if (!((vtex_mask >> u) & 1u)) continue;
        rsx_dsp_vertex_texture vt;
        rsx_dsp_get_vertex_texture(&g.rsx, u, &vt);
        eng_decode_sampler(vt.filter, vt.wrap, vt.control0, &samplers[u]);
        samplers[u].border = eng_border_class(vt.format, vt.border_color);
        /* A vertex unit has no crossbar, so its remap is the identity. */
        textures[u] = eng_texture_slot(vt.location, vt.offset, vt.format,
                                       vt.width, vt.height, vt.mipmaps,
                                       vt.pitch, 0, 0xAAE4u, 1u);
        if (textures[u]) bound |= 1u << u;
    }
    return bound;
}

/* RSX_DRAW_STATS=1: every 120 frames, how many draws reached the backend and
 * how many were dropped at each silent return below (a dropped draw is an
 * object missing from the frame, and until now nothing said so).
 * RSX_DRAW_TRACE_FRAME=<n>: every draw of frame n in full -- primitive,
 * counts, the enabled vertex attributes (type/size/stride/location/offset),
 * the index array, textures and the outcome. */
static struct { unsigned long issued, drop_topo, drop_fetch, drop_targets, drop_pipeline, drop_empty;
                unsigned long long refs, verts, vbytes; } s_dstat;
static unsigned s_surf_draws[ENG_MAX_SURFACES];   /* draws per surface since the last present */
/* GPU-skinned colour draws since the last present (bone indices in attribute
 * 7 as unnormalised bytes, colour writes on) and their vertex total: whether a
 * character that vanished from the picture is still being submitted. */
static unsigned s_skin_draws, s_skin_verts;
static int s_dstat_on = -1; static long s_dtrace_frame = -2;
static void eng_draw_stats_tick(void)
{
    if (s_dstat_on < 0) s_dstat_on = getenv("RSX_DRAW_STATS") ? 1 : 0;
    if (s_dtrace_frame == -2) { const char* e = getenv("RSX_DRAW_TRACE_FRAME"); s_dtrace_frame = e ? atol(e) : -1; }
}
uint32_t g_rsx_engine_frame = 0;   /* the present count, for frame-gated logs elsewhere */
uint32_t g_rsx_engine_hitches = 0; /* presents more than 25 ms after the one before */
/* Set by the host: called with a frame's time when RSX_HITCH_LOG reports it
 * (main.cpp hands it to the sampling profiler's slow-frame report). */
void (*g_rsx_hitch_hook)(double frame_ms) = 0;
double g_rsx_frame_gpu_wait_ms = 0.0;   /* a backend's blocking GPU waits since the last present */
double g_rsx_frame_pso_ms = 0.0;        /* a backend's pipeline states built on the walker since then */
static void eng_draw_stats_report(void)
{
    if (s_dstat_on != 1 || (g.frames % 120u) != 0u) return;
    fprintf(stderr, "[draw-stats] frame %u: issued %lu, dropped topo=%lu fetch=%lu targets=%lu pipeline=%lu empty=%lu; "
            "refs %llu, vertices %llu (%llu KB); vcache hit %llu (%llu by the write-watch) miss %llu uncacheable %llu stored %llu (stale %llu), %u entries %zu MB, check mismatches %llu\n",
            g.frames, s_dstat.issued, s_dstat.drop_topo, s_dstat.drop_fetch, s_dstat.drop_targets,
            s_dstat.drop_pipeline, s_dstat.drop_empty, s_dstat.refs, s_dstat.verts, s_dstat.vbytes >> 10,
            s_vcstat.hit, s_vcstat.hit_watch, s_vcstat.miss, s_vcstat.uncacheable, s_vcstat.stored, s_vcstat.stale, s_vc_count, s_vc_bytes >> 20,
            s_vcstat.check_bad);
    memset(&s_vcstat, 0, sizeof s_vcstat);
    memset(&s_dstat, 0, sizeof s_dstat);
}
/* Retroactive trace: with RSX_TRACE_ON_WHITE set, every draw and clear is
 * also formatted into a ring of the last 512 records, and a present that
 * reads back white dumps the ring -- the draws that PRODUCED the white
 * buffer, which a trace armed after the fact can never show. */
#define ENG_RING_N 512
static char s_ring[ENG_RING_N][400];
static u32  s_ring_head = 0, s_ring_used = 0;
static int  s_ring_on = -1;
static void eng_ring_push(const char* line)
{
    size_t n = strlen(line); if (n >= sizeof s_ring[0]) n = sizeof s_ring[0] - 1;
    memcpy(s_ring[s_ring_head], line, n); s_ring[s_ring_head][n] = 0;
    s_ring_head = (s_ring_head + 1) % ENG_RING_N; if (s_ring_used < ENG_RING_N) s_ring_used++;
}
static void eng_ring_dump(const char* why)
{
    fprintf(stderr, "[ring] ---- %s: last %u records ----\n", why, s_ring_used);
    for (u32 i = 0; i < s_ring_used; i++)
        fprintf(stderr, "[ring] %s\n", s_ring[(s_ring_head + ENG_RING_N - s_ring_used + i) % ENG_RING_N]);
    fprintf(stderr, "[ring] ---- end ----\n");
}
static void eng_ring_draw(const char* outcome, u32 prim, int indexed, u32 n_draw, u32 pipeline, u32 tex_mask)
{
    if (s_ring_on < 0) s_ring_on = (getenv("RSX_TRACE_ON_WHITE") || getenv("RSX_TRACE_ON_COLOR")) ? 1 : 0;
    if (!s_ring_on) return;
    rsx_be_render_state trs; rsx_draw_engine_decode_render_state(&g.rsx, &trs);
    u32 tt[RSX_BE_MAX_COLOR_TARGETS]; const u32 tn = eng_current_target_set(tt);
    rsx_dsp_surface tsf; rsx_dsp_get_surface(&g.rsx, &tsf);
    char line[400]; int o = snprintf(line, sizeof line,
        "f%u %s prim=%u verts=%u idx=%d n=%u pipe=%u tex=0x%X target=s%d(fmt%u) zeta=0x%08X clip=%ux%u blend=%u(%X/%X) alpha=%u(f%X ref=0x%X fmt%u -> %.4g) depth=%u/%u/%X cull=%u mask=0x%X",
        g.frames, outcome, prim, dc.n_verts, indexed, n_draw, pipeline, tex_mask,
        tn ? (int)tt[0] : -1, tn ? (u32)g.surfaces[tt[0]].fmt : 0, tsf.zeta_offset, tsf.clip_w, tsf.clip_h,
        trs.blend_enable, trs.sf_rgb, trs.df_rgb, trs.alpha_test_enable, trs.alpha_func, trs.alpha_ref_raw, trs.alpha_ref_format, (double)rsx_fp_alpha_ref(trs.alpha_ref_raw, trs.alpha_ref_format), trs.depth_test, trs.depth_write, trs.depth_func,
        trs.cull_enable, trs.color_mask);
    if (dc.n_verts && dc.n_verts <= 4 && dc.out_verts && dc.layout.stride && o > 0 && o < (int)sizeof line - 40) {
        const float* v = (const float*)dc.out_verts;
        for (u32 k = 0; k < 8 && k < dc.layout.stride / 4 && o < (int)sizeof line - 12; k++)
            o += snprintf(line + o, sizeof line - o, "%s%.3g", k ? " " : " v0=", v[k]);
    }
    eng_ring_push(line);
}
static void eng_draw_trace(const char* outcome, u32 prim, int indexed, u32 n_draw, u32 pipeline, u32 tex_mask)
{
    eng_ring_draw(outcome, prim, indexed, n_draw, pipeline, tex_mask);
    /* RSX_TRACE_SKINNED_FROM=<frame>: from that frame on, the first 40 draws
     * into a full-size target that carry an unnormalised-byte attribute (a
     * GPU-skinned mesh's bone indices), whatever frame they fall in. */
    int skinned_pick = 0;
    { static long from = -2; static int left = 40;
      if (from == -2) { const char* e = getenv("RSX_TRACE_SKINNED_FROM"); from = e ? atol(e) : -1; }
      if (from >= 0 && (long)g.frames >= from && left > 0) {
          u32 tt[RSX_BE_MAX_COLOR_TARGETS]; const u32 tn = eng_current_target_set(tt);
          if (tn && g.surfaces[tt[0]].w >= 1280) {
              /* Bone indices ride in attribute 7 as unnormalised bytes; a rigid
               * mesh's packed tangents are unnormalised bytes too, in 2 and 5. */
              rsx_dsp_vertex_attr a; rsx_dsp_get_vertex_attr(&g.rsx, 7, &a);
              if (a.type == 7) { skinned_pick = 1; left--; } } } }
    /* Four consecutive frames: a title that presents each rendered frame
     * twice has every other frame empty of draws. */
    if (!skinned_pick && (s_dtrace_frame < 0 || (long)g.frames < s_dtrace_frame || (long)g.frames >= s_dtrace_frame + 4)) return;
    rsx_dsp_index_array ia; rsx_dsp_get_index_array(&g.rsx, &ia);
    rsx_be_render_state trs; rsx_draw_engine_decode_render_state(&g.rsx, &trs);
    u32 ttargets[RSX_BE_MAX_COLOR_TARGETS]; const u32 tnt = eng_current_target_set(ttargets);
    fprintf(stderr, "[draw-trace] f%u %s prim=%u packets=%u refs=%u verts=%u indexed=%d n=%u pipe=%u tex=0x%X idx(loc=%u off=0x%08X u32=%d)"
            " target=s%d(%ux%u fmt%u) blend=%u(%X/%X eq%X) alpha=%u(f%X ref=0x%X fmt%u -> %.4g) depth=%u/%u cull=%u mask=0x%X",
            g.frames, outcome, prim, dc.n_packets, dc.n_source_refs, dc.n_verts, indexed, n_draw, pipeline, tex_mask,
            ia.location, ia.offset, ia.is_u32,
            tnt ? (int)ttargets[0] : -1, tnt ? g.surfaces[ttargets[0]].w : 0, tnt ? g.surfaces[ttargets[0]].h : 0,
            tnt ? (u32)g.surfaces[ttargets[0]].fmt : 0,
            trs.blend_enable, trs.sf_rgb, trs.df_rgb, trs.eq_rgb, trs.alpha_test_enable, trs.alpha_func, trs.alpha_ref_raw, trs.alpha_ref_format, (double)rsx_fp_alpha_ref(trs.alpha_ref_raw, trs.alpha_ref_format), trs.depth_test, trs.depth_write,
            trs.cull_enable, trs.color_mask);
    /* The first decoded vertex of a small draw: a full-screen quad's position
     * and its vertex colour are what decide whether it covers the frame. */
    if (dc.n_verts && dc.n_verts <= 8 && dc.out_verts && dc.layout.stride) {
        /* Every vertex of a small draw, first 8 floats each: a quad's four
         * corners and colours say whether it covers the frame and with what. */
        for (u32 n = 0; n < dc.n_verts; n++) {
            const float* v = (const float*)(dc.out_verts + (size_t)n * dc.layout.stride);
            fprintf(stderr, " v%u=[", n);
            for (u32 k = 0; k < dc.layout.stride / 4 && k < 8; k++) fprintf(stderr, "%s%.3g", k ? " " : "", v[k]);
            fprintf(stderr, "]");
        }
    }
    fprintf(stderr, " attrs:");
    for (u32 i = 0; i < 16; i++) {
        rsx_dsp_vertex_attr a; rsx_dsp_get_vertex_attr(&g.rsx, i, &a);
        if (!a.type) continue;
        fprintf(stderr, " %u:t%u/%u/s%u/L%u/0x%08X", i, a.type, a.size, a.stride, a.location, a.offset);
    }
    /* For a quad-sized draw (a movie, a post-process or UI pass), each bound
     * texture: location, offset, format, size, and the mean of its first
     * row -- whether the planes a video quad samples hold any picture. */
    static int tex_all = -1; if (tex_all < 0) tex_all = getenv("RSX_TRACE_TEXUNITS") ? 1 : 0;
    if (dc.n_verts && (dc.n_verts <= 8 || tex_all)) {
        fprintf(stderr, " texunits:");
        for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
            if (!(tex_mask & (1u << u))) continue;
            rsx_dsp_texture t; eng_get_texture(u, &t);
            const u32 row = t.pitch ? t.pitch : t.width;
            const u8* p = (t.width && row) ? eng_guest_ptr(NULL, t.location, t.offset, row) : NULL;
            unsigned long sum = 0; for (u32 k = 0; p && k < row && k < 4096; k++) sum += p[k];
            int surf = -1, zeta = -1;
            for (u32 k = 0; k < g.n_surfaces; k++) if (g.surfaces[k].handle && g.surfaces[k].location == t.location && g.surfaces[k].offset == t.offset) surf = (int)k;
            for (u32 k = 0; k < g.n_zdepths; k++) if (g.zdepths[k].handle && g.zdepths[k].location == t.location && g.zdepths[k].offset == t.offset) zeta = (int)k;
            if (surf >= 0) fprintf(stderr, " [surface s%d fmt%u]", surf, (u32)g.surfaces[surf].fmt);
            if (zeta >= 0) fprintf(stderr, " [zeta z%d]", zeta);
            fprintf(stderr, " %u:L%u/0x%08X/f%02X/%ux%u/p%u/mips%u/filt%08X/ctl%08X/remap%04X/addr%08X/ea%08X/m%lu", u, t.location, t.offset, t.format, t.width, t.height, t.pitch, t.mipmaps, t.filter, t.control0, t.remap & 0xFFFFu, t.wrap,
                    cellGcmResolveLocated(t.location == RSX_LOCATION_LOCAL, t.offset),
                    p ? sum / (row < 4096 ? row : 4096) : 9999ul);
        }
    }
    fputc('\n', stderr);
    /* A GPU-skinned draw (an unnormalised-byte attribute carries its bone
     * indices): the constants Drakengard 3's skinning program reads -- bone
     * rows from c207, the unpack factors in c463, position scale/offset in
     * c465/c466 -- as the dispatcher holds them for this draw. */
    { int skinned = 0;
      for (u32 i = 0; i < 16 && !skinned; i++) { rsx_dsp_vertex_attr a; rsx_dsp_get_vertex_attr(&g.rsx, i, &a); if (a.type == 7) skinned = 1; }
      if (skinned) {
          static const u32 slots[] = { 200, 201, 202, 203, 204, 205, 206, 207, 208, 209, 210, 211, 212, 429, 430, 431, 432, 462, 463, 464, 465, 466, 467 };
          { const u8* vu = NULL; const u8* fu = NULL; u32 vi2 = 0, fs2 = 0;
            u64 vf = 1469598103934665603ull;
            if (eng_guest_programs(&vu, &vi2, &fu, &fs2))
                for (u32 i = 0; i < vi2 * 16u; i++) vf = (vf ^ vu[i]) * 1099511628211ull;
            u64 pf = 0, ph2 = 0;
            for (u32 i = 0; i < g.n_pipelines; i++) if (g.pipelines[i].handle == pipeline) { pf = g.pipelines[i].vp_fnv; ph2 = g.pipelines[i].vp_hlsl; break; }
            fprintf(stderr, "[draw-trace]   vp resident=%016llx (start=%u instrs=%u) pipeline's=%016llx %s vp-hlsl=%016llx\n",
                    (unsigned long long)vf, rsx_dsp_vp_start(&g.rsx), vi2, (unsigned long long)pf, vf == pf ? "same" : "DIFFERENT",
                    (unsigned long long)ph2); }
          fprintf(stderr, "[draw-trace]   constants:");
          for (u32 k = 0; k < sizeof slots / sizeof slots[0]; k++) {
              const float* c = (const float*)g.rsx.constants[slots[k]];
              fprintf(stderr, " c%u=(%.3g %.3g %.3g %.3g)", slots[k], c[0], c[1], c[2], c[3]); }
          fputc('\n', stderr); } }
}
/* PS3RECOMP_ENG_POLY_OFFSET=0: draw without the guest's polygon offset (the
 * behaviour before it was honoured). */
static int eng_poly_offset_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("PS3RECOMP_ENG_POLY_OFFSET");
        on = !(e && *e && atoi(e) == 0);
    }
    return on;
}

/* The guest scissor intersected with a w x h target, as out[x, y, w, h]. The
 * nv40 reset is a full 4096x4096 window and a never-written register reads 0
 * here, which is no scissor: only a real game scissor narrows anything
 * (rsx_live_draw.c:6180-6197). A register the game WROTE with a zero width or
 * height is a different thing, an empty scissor, and comes back as a
 * zero-sized rectangle: the draw is dropped (sink_end) and a clear does
 * nothing (eng_clear_rect). A game's empty gauge fill (a long quad cut down
 * to the gauge's value) is exactly that, and drawn unclipped it ran to the
 * edge of the screen. Only a register written with a zero dimension makes it
 * empty, so a title that writes one register and never the other keeps
 * drawing as before. The writes are counted by rsx_draw_engine_method. */
static int eng_scissor_written_empty(u32 hr, u32 vr)
{
    return (!(hr >> 16) && g.rsx.seen[M_SCISSOR_HORIZONTAL >> 2]) ||
           (!(vr >> 16) && g.rsx.seen[M_SCISSOR_VERTICAL >> 2]);
}

static void eng_scissor_rect(u32 w, u32 h, u32 out[4])
{
    u32 sx = 0, sy = 0, sw = w, sh = h;
    const u32 hr = rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL);
    const u32 vr = rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL);
    const u32 gx = hr & 0xFFFFu, gw = hr >> 16;
    const u32 gy = vr & 0xFFFFu, gh = vr >> 16;
    if (eng_scissor_written_empty(hr, vr)) {
        sw = sh = 0;
    } else if (gw > 0 && gh > 0) {
        u32 right = sx + sw, bottom = sy + sh;
        if (gx > sx) sx = gx;
        if (gy > sy) sy = gy;
        if (gx + gw < right)  right = gx + gw;
        if (gy + gh < bottom) bottom = gy + gh;
        sw = right > sx ? right - sx : 0;
        sh = bottom > sy ? bottom - sy : 0;
    }
    out[0] = sx; out[1] = sy; out[2] = sw; out[3] = sh;
}

/* The vp_pointsize row for the draw being recorded; see rsx_vp_decompiler.h. */
static void eng_point_row(float row[RSX_VP_POINT_SIZE_ROW_FLOATS])
{
    const u32 bits = rsx_dsp_reg(&g.rsx, M_POINT_SIZE);
    float size;
    memcpy(&size, &bits, sizeof size);
    row[0] = size;
    row[1] = (rsx_dsp_reg(&g.rsx, M_VERTEX_OUTPUT_MASK) & RSX_VP_OUTPUT_MASK_POINT_SIZE) ? 1.0f : 0.0f;
    row[2] = RSX_VP_POINT_SIZE_MAX;
    row[3] = 0.0f;
}

static void sink_end_impl(void* user, const rsx_dispatch* r);
/* Timed, for the slow-frame report: how much of a frame the walker spent
 * issuing draws (conversion, hashing, cache, records). Only when one of the
 * two logs that print it is on: two clock reads a draw are not free. */
static int eng_draws_timed(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("RSX_HITCH_LOG");
        const char* s = getenv("DOD3_STUTTER_MS");
        on = (e && *e) || (s && *s);
    }
    return on;
}
static void sink_end(void* user, const rsx_dispatch* r)
{
    const int timed = eng_draws_timed();
    const double t0 = timed ? eng_now_ms() : 0.0;
#ifdef RSX_DRAW_ENGINE_TEXTURE_DECODE_TEST
    /* A within-draw-only memo, as a second baseline for the decode test;
     * normal builds are unchanged. */
    if (s_texture_decode_bypass == 2) g.decoded_textures_valid = 0;
#endif
    s_progs.valid = 0;
    s_progs.tex_valid = 0;
    eng_arena_reset();   /* the detiled copies the draw before this one read */
    s_draw_open = 1;
    sink_end_impl(user, r);
    s_draw_open = 0;
    s_fstat.draws++;
    if (timed) s_fstat.draw_ms += eng_now_ms() - t0;
    s_frame_draws++;
}
/* 2^(ex - 15) for a half float's exponent field 1..30, as the float with that
 * exponent: no libm, which the standalone draw-engine test is linked without
 * on Linux, and exact where pow(2.0, n) is only promised to be close. */
static inline float eng_half_pow2(unsigned ex)
{
    union { u32 u; float f; } p;
    p.u = (ex + 112u) << 23;
    return p.f;
}

static void sink_end_impl(void* user, const rsx_dispatch* r)
{
    (void)user; (void)r;
    if (!g.ready || !dc.n_packets) return;
    eng_draw_stats_tick();

    const u32 prim = g.rsx.current_primitive;
    /* Everything that becomes triangles -- lists, strips, fans, quads, quad
     * strips and polygons -- is REBUILT into one triangle list through an
     * index buffer. A host strip topology cannot express a restart cut, which
     * is the whole reason the reference engine rebuilds them, and rebuilding
     * is also what lets repeated references share an uploaded vertex. Points
     * and lines pass through as the guest issued them, and anything left that
     * would need an expansion this engine does not have is dropped rather
     * than drawn as something else. */
    rsx_topology topology = RSX_TOPOLOGY_TRIANGLES;
    int scratch = 0;
    const int rebuild = eng_topology_rebuild(prim, 0, &scratch) != 0;
    if (!rebuild) {
        if (rsx_primitive_needs_expansion(prim)) { s_dstat.drop_topo++; eng_draw_trace("DROP-topology", prim, 0, 0, 0, 0); return; }
        topology = rsx_primitive_topology(prim);
        if (topology == RSX_TOPOLOGY_UNSUPPORTED) { s_dstat.drop_topo++; eng_draw_trace("DROP-topology", prim, 0, 0, 0, 0); return; }
    }

    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    u32 targets[RSX_BE_MAX_COLOR_TARGETS];
    const u32 n_targets = eng_draw_targets(&sf, targets);
    if (!n_targets) {
        s_dstat.drop_targets++; eng_draw_trace("DROP-targets", prim, 0, 0, 0, 0);
        if (g.q_cur) g.q_attempts++;   /* not drawn: an open query reports "visible" */
        return;
    }
    const u32 target = targets[0];

    /* An empty scissor (eng_scissor_rect: a written zero width or height, or
     * one wholly outside the target) draws nothing. The backend reads a zero
     * rectangle as "no scissor", so the draw is dropped here, before the
     * vertices are fetched or any texture is bound (a draw that samples its own
     * target would copy the whole target first). Not counted in guest_draws,
     * nor against an open occlusion query: it drew nothing. */
    u32 scissor[4];
    eng_scissor_rect(g.surfaces[target].w, g.surfaces[target].h, scissor);
    if (!scissor[2] || !scissor[3]) {
        s_dstat.drop_empty++; eng_draw_trace("DROP-scissor", prim, 0, 0, 0, 0);
        return;
    }

    rsx_vertex_layout_plan layout;
    eng_vertex_layout(&layout);

    /* A cache hit supplies the converted vertices and the rebuilt index list;
     * a miss converts and, once the indices are written, stores both. Under
     * RSX_VCACHE_CHECK a hit is converted anyway and compared at that point. */
    const u64 vc_key = eng_vc_key(&layout, prim, rebuild);
    /* The entry is on its way from memory while the render state is found.
     * (Not earlier: a draw dropped above reads no program and no vertices.) */
    if (vc_key) eng_vc_prefetch(vc_key);
    u32 rs_id = 0;
    const rsx_be_render_state* const rs = eng_draw_render_state(&rs_id);
    rsx_dsp_viewport vp;
    rsx_dsp_get_viewport(&g.rsx, &vp);

    EngVCEntry* vce = vc_key ? eng_vc_lookup(vc_key) : NULL;
    EngVCEntry* vc_check = NULL;
    if (vce && eng_vc_checking()) { vc_check = vce; vce = NULL; }
    EngVCFill vcf;
    vcf.ok = vc_key != 0;
    vcf.content = vc_key;
    vcf.n_spans = 0;
    const u8* draw_verts = NULL;
    const u32* draw_indices = NULL;
    int indexed = 0;
    u32 n_draw = 0;
    if (vce) {
        s_vcstat.hit++;
        if (!vce->buf && !eng_slow()) {
            const size_t pm = eng_vc_promote_min();
            if (pm && vce->bytes >= pm) eng_vc_promote(vce);
        }
        dc.fetch_ok = 1;
        dc.n_verts = vce->n_verts;
        dc.n_source_refs = vce->n_source_refs;
        indexed = vce->indexed;
        n_draw = vce->n_draw;
        draw_verts = vce->verts;
        draw_indices = vce->indices;
        dc.out_verts = draw_verts;
        dc.layout = layout;
    } else {
        if (vc_key) s_vcstat.miss++; else s_vcstat.uncacheable++;
        /* RSX_VCACHE_LOG_MISS=<frame>: every miss of that frame. */
        { static long lf = -2; if (lf == -2) { const char* e = getenv("RSX_VCACHE_LOG_MISS"); lf = e ? atol(e) : -1; }
          if (lf >= 0 && (long)g.frames == lf) {
              rsx_dsp_index_array ia; rsx_dsp_get_index_array(&g.rsx, &ia);
              char buf[512]; int o = snprintf(buf, sizeof buf, "[vc-miss] prim %u arr %u idx %u", prim, dc.n_arr, dc.n_idx);
              if (dc.n_idx) o += snprintf(buf + o, sizeof buf - o, " ia %u:%08X first %u count %u base %u", ia.location, ia.offset, dc.idx[0].first, dc.idx[0].count, rsx_dsp_vertex_data_base_index(&g.rsx));
              if (dc.n_arr) o += snprintf(buf + o, sizeof buf - o, " arr first %u count %u", dc.arr[0].first, dc.arr[0].count);
              o += snprintf(buf + o, sizeof buf - o, " mask %04X baseoff %08X", layout.mask, rsx_dsp_vertex_data_base_offset(&g.rsx));
              for (u32 a = 0; a < 16 && o < (int)sizeof buf - 40; a++) if ((layout.mask >> a) & 1u) {
                  rsx_dsp_vertex_attr va; rsx_dsp_get_vertex_attr(&g.rsx, a, &va);
                  o += snprintf(buf + o, sizeof buf - o, " a%u=%u:%08X/%u/t%u", a, va.location, va.offset, va.stride, va.type); }
              fprintf(stderr, "%s\n", buf); } }
        dc_fetch(&layout, rebuild, vc_key ? &vcf : NULL);
        draw_verts = dc.verts;
        dc.out_verts = draw_verts;
    }
    if (s_dstat_on == 1 && dc.fetch_ok) {
        s_dstat.refs += dc.n_source_refs; s_dstat.verts += dc.n_verts;
        s_dstat.vbytes += (unsigned long long)dc.n_verts * layout.stride;
    }
    if (!dc.n_verts || !dc.fetch_ok) { s_dstat.drop_fetch++; eng_draw_trace(dc.fetch_ok ? "DROP-noverts" : "DROP-fetch", prim, 0, 0, 0, 0); return; }

    if (!vce) {
        n_draw = dc.n_source_refs;
        if (rebuild) {
            if (!eng_topology_rebuild(prim, dc.refs_remapped, &indexed)) { s_dstat.drop_topo++; eng_draw_trace("DROP-rebuild", prim, 0, 0, 0, 0); return; }
            n_draw = indexed
                ? rsx_draw_engine_topology_index_count(prim, dc.n_source_refs,
                                                       dc.cuts, dc.n_cuts)
                : dc.n_source_refs - dc.n_source_refs % 3u;
        }
    }
    if (!n_draw) { s_dstat.drop_empty++; eng_draw_trace("DROP-empty", prim, indexed, 0, 0, 0); return; }
    if (g.q_cur) g.q_attempts++;

    /* RSX_SKIP_BLEND=<sf>/<df> (hex blend factors): drop every blended draw
     * using that pair -- an experiment switch to tell whether one blend mode's
     * draws are what wrecks a frame. */
    { static long sk_sf = -2, sk_df = 0;
      if (sk_sf == -2) { const char* e = getenv("RSX_SKIP_BLEND"); sk_sf = -1;
          if (e) { char* d; sk_sf = strtol(e, &d, 16); if (*d == '/') sk_df = strtol(d + 1, 0, 16); } }
      if (sk_sf >= 0 && rs->blend_enable && (long)rs->sf_rgb == sk_sf && (long)rs->df_rgb == sk_df) {
          static unsigned long nskip = 0; if (++nskip <= 4 || (nskip % 1000) == 0)
              fprintf(stderr, "[rsx engine] RSX_SKIP_BLEND: dropped draw #%lu (blend %lX/%lX)\n", nskip, sk_sf, sk_df);
          return; } }

    const u32 zslot = eng_draw_zdepth(&sf);

    /* Textures before any pipeline or target binding: a cache refresh can
     * replace a resource, and the backend is free to submit while doing it. */
    u32 textures[RSX_BE_MAX_TEXTURES];
    rsx_be_sampler_desc samplers[RSX_BE_MAX_TEXTURES];
    u32 vtextures[RSX_BE_MAX_VERTEX_TEXTURES];
    rsx_be_sampler_desc vsamplers[RSX_BE_MAX_VERTEX_TEXTURES];
    memset(textures, 0, sizeof textures);      /* (a sampler is read for a unit in the mask alone) */
    memset(vtextures, 0, sizeof vtextures);
    const u32 tex_mask = sink_bind_textures(targets, n_targets, zslot,
                                            textures, samplers);
    const u32 vtex_mask = sink_bind_vertex_textures(eng_vtex_mask(), vtextures,
                                                    vsamplers);

    /* A guest program pair that will not translate has no fallback: the draw
     * is dropped, as the reference engine drops it. Substituting the built-in
     * program would draw the geometry in the wrong colours, which is harder to
     * see than a missing object and hides the translation failure. */
    int pipeline_is_fixed = 1;
    /* The pipeline's colour attachment format must be the format of the
     * texture that is really bound, which is the one the surface was
     * registered with. A pass that declares another format for the same
     * offset -- Drakengard 3's depth pre-pass binds a display buffer -- would
     * otherwise get a pipeline whose attachment format disagrees with the
     * attachment, and what Metal then renders is undefined. */
    rsx_be_format rt_fmt = eng_surface_format(sf.color_format);
    if (g.surfaces[target].fmt != RSX_BE_FMT_NONE && g.surfaces[target].fmt != rt_fmt) {
        static unsigned long n_mismatch = 0;
        if (++n_mismatch <= 12 || (n_mismatch % 5000) == 0)
            fprintf(stderr, "[rsx engine] surface s%u (off=0x%08X) declared fmt %u but registered as %u -- using the registered one (#%lu, mask=0x%X)\n",
                    target, g.surfaces[target].offset, (unsigned)rt_fmt, (unsigned)g.surfaces[target].fmt,
                    n_mismatch, rs->color_mask);
        rt_fmt = g.surfaces[target].fmt;
    }
    const u32 pipeline = eng_pipeline_get(&layout, rs, rs_id, rt_fmt,
                                          n_targets, &pipeline_is_fixed);
    if (!pipeline) { s_dstat.drop_pipeline++; eng_draw_trace("DROP-pipeline", prim, indexed, n_draw, 0, tex_mask); return; }
    /* RSX_SURF_DUMP_AT_FP=<hash>: the first time (from RSX_SURF_DUMP_FROM) a
     * draw with that fragment program is about to run, finish the GPU work
     * recorded so far and dump every surface -- what the draw will read. */
    /* RSX_SURF_DUMP_AT_FP_EVERY=1: once per frame instead of once per run. */
    { static int armed = -1, every = 0; static unsigned long long want = 0; static u32 last_frame = ~0u;
      if (armed < 0) { const char* e = getenv("RSX_SURF_DUMP_AT_FP"); want = e ? strtoull(e, 0, 16) : 0; armed = want ? 1 : 0;
                       every = getenv("RSX_SURF_DUMP_AT_FP_EVERY") ? 1 : 0; }
      if (armed == 1 && (!every || last_frame != g.frames)) {
          const char* e = getenv("RSX_SURF_DUMP_FROM"); const long from = e ? atol(e) : 0;
          u64 fh = 0;
          for (u32 i = 0; i < g.n_pipelines; i++) if (g.pipelines[i].handle == pipeline) { fh = g.pipelines[i].fp_hlsl; break; }
          if (fh == want && (long)g.frames >= from) {
              if (every) last_frame = g.frames; else armed = 0;
              if (g.be->submit_and_wait) g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
              fprintf(stderr, "[surf-dump] before the first draw with fp-hlsl %016llx in frame %u\n", want, g.frames);
              s_dump_tag = "_pre"; eng_surface_dump_now(); s_dump_tag = "";
          } } }
    /* RSX_SKIP_FP=<hash>[,<hash>...]: drop every draw whose fragment program
     * translates to that HLSL hash (the fp-hlsl the pipeline log prints) --
     * to find which pass produces an artefact. */
    { static int n = -1; static unsigned long long want[16];
      if (n < 0) { n = 0; const char* e = getenv("RSX_SKIP_FP");
          while (e && *e && n < 16) { char* d; want[n++] = strtoull(e, &d, 16); e = (*d == ',') ? d + 1 : NULL; } }
      if (n) { u64 fh = 0;
          for (u32 i = 0; i < g.n_pipelines; i++) if (g.pipelines[i].handle == pipeline) { fh = g.pipelines[i].fp_hlsl; break; }
          for (int k = 0; k < n; k++) if (fh && fh == want[k]) return; } }

    if (indexed && !vce) {
        if (!dc_reserve_indices(n_draw)) return;
        rsx_draw_engine_write_topology_indices(
            prim, dc.n_source_refs, dc.cuts, dc.n_cuts,
            dc.refs_remapped ? dc.ref_remap.occurrence_to_unique : NULL,
            g.indices);
        draw_indices = g.indices;
    }
    if (vc_check) {
        const int same = vc_check->n_verts == dc.n_verts && vc_check->stride == layout.stride &&
            vc_check->indexed == indexed && vc_check->n_draw == n_draw &&
            !memcmp(vc_check->verts, dc.verts, (size_t)dc.n_verts * layout.stride) &&
            (!indexed || !memcmp(vc_check->indices, g.indices, (size_t)n_draw * sizeof(u32)));
        s_vc_checked++;
        if (!same) s_vc_check_bad_total++;
        if (!same && ++s_vcstat.check_bad <= 8)
            fprintf(stderr, "[vcache-check] f%u MISMATCH: cached %u verts/%u draw (indexed %d), converted %u/%u (%d)\n",
                    g.frames, vc_check->n_verts, vc_check->n_draw, vc_check->indexed,
                    dc.n_verts, n_draw, indexed);
    } else if (!vce && vcf.ok && dc.fetch_ok) {
        if (eng_slow() || eng_vc_keep(vcf.content, (size_t)dc.n_verts * layout.stride +
                                                   (indexed ? (size_t)n_draw * sizeof(u32) : 0)))
            eng_vc_store(vc_key, &vcf, dc.verts, dc.n_verts, layout.stride,
                         dc.n_source_refs, indexed, g.indices, n_draw);
    }

    /* The transform constant block, then the viewport epilogue the vertex
     * program's tail multiplies by: RSX window coordinates mapped into the
     * host's clip space (rsx_live_draw.c:6143-6156). */
    const float W = sf.clip_w ? (float)sf.clip_w : (float)g.width;
    const float H = sf.clip_h ? (float)sf.clip_h : (float)g.height;
    float xf[8] = { 1, 1, 1, 0, 0, 0, 0, 0 };
    int motion_prev = 0;   /* an opaque draw of the view: last frame's constants go to the backend (below) */
    g_rsx_view_draw = 0;
    if (vp.scale[0] != 0.0f || vp.translate[0] != 0.0f) {
        xf[0] = vp.scale[0] / (W * 0.5f);
        xf[1] = -(vp.scale[1] / (H * 0.5f));
        xf[2] = vp.scale[2];
        xf[4] = (vp.translate[0] - W * 0.5f) / (W * 0.5f);
        xf[5] = -((vp.translate[1] - H * 0.5f) / (H * 0.5f));
        xf[6] = vp.translate[2];
        /* A draw a host marked (rsx_canvas_remap_set): its window
         * coordinates scaled by k and moved, and nothing else the program
         * computes changed. */
        const u32 mark = g_rsx_canvas_mark, at = g.rsx.canvas_mark_at;
        if (mark && at && g.rsx.constants[(at - 1u) >> 2][(at - 1u) & 3u] == mark) {
            const float k = s_canvas_remap[0], mx = s_canvas_remap[1], my = s_canvas_remap[2];
            xf[0] = k * vp.scale[0] / (W * 0.5f);
            xf[1] = -(k * vp.scale[1] / (H * 0.5f));
            xf[4] = (mx + k * vp.translate[0] - W * 0.5f) / (W * 0.5f);
            xf[5] = -((my + k * vp.translate[1] - H * 0.5f) / (H * 0.5f));
        }
        /* A draw of the title's view (rsx_view_constants_set): the frame's
         * sub-pixel offset, and its matrix kept for the backend's upscaler. */
        if (eng_view_first() >= 0 && rs->depth_test && !pipeline_is_fixed &&
            g.surfaces[target].w == g.width && g.surfaces[target].h == g.height) {
            const u8* vu = NULL; u32 vn = 0;
            if (eng_guest_programs(&vu, &vn, NULL, NULL) && eng_vp_reads_view(vu, vn)) {
                motion_prev = rs->depth_write && g_rsx_motion_on && g.be->bind_vs_constants_prev;
                g_rsx_view_draw = rs->depth_write ? 1 : 0;
                if (rs->depth_write) {
                    memcpy(s_view_proj, g.rsx.constants[eng_view_first()], sizeof s_view_proj);
                    if (s_view_trans >= 0) memcpy(s_view_pre, g.rsx.constants[s_view_trans], sizeof s_view_pre);
                    else memset(s_view_pre, 0, sizeof s_view_pre);
                    memcpy(s_view_xf, xf, sizeof s_view_xf);
                    s_view_draws++;
                    /* RSX_VIEW_LOG=<frame>: the first such draw of each of 60 frames
                     * from that one, with the six constants from the view's first. */
                    { static int lg = -1; static u32 last = ~0u, from = 0;
                      if (lg < 0) { const char* e = getenv("RSX_VIEW_LOG"); lg = e ? 60 : 0; from = e ? (u32)atoi(e) : 0; }
                      if (lg > 0 && last != g.frames && g.frames >= from) { last = g.frames; lg--;
                          fprintf(stderr, "[view] f%u", g.frames);
                          for (int k = 0; k < 6; k++) {
                              const float* c = (const float*)g.rsx.constants[eng_view_first() + k];
                              fprintf(stderr, " c%d=(%.9g %.9g %.9g %.9g)", eng_view_first() + k,
                                      (double)c[0], (double)c[1], (double)c[2], (double)c[3]); }
                          fprintf(stderr, " xf=(%.6g %.6g %.6g | %.6g %.6g %.6g)\n", (double)xf[0], (double)xf[1], (double)xf[2],
                                  (double)xf[4], (double)xf[5], (double)xf[6]); } }
                }
                xf[4] += g_rsx_jitter[0];
                xf[5] += g_rsx_jitter[1];
                /* RSX_JITTER_LOG=<frame>: for 3 frames from that one, each run of
                 * draws that took the offset, by target, clip and viewport. */
                { static int lg = -1; static u32 from = 0; static u32 k_t = ~0u, k_cw, k_ch, k_dw, k_n, k_f; static float k_vs[2];
                  if (lg < 0) { const char* e = getenv("RSX_JITTER_LOG"); lg = e ? 1 : 0; from = e ? (u32)atoi(e) : 0; }
                  if (lg && g.frames >= from && g.frames < from + 3u) {
                      if (k_t != target || k_cw != sf.clip_w || k_ch != sf.clip_h || k_dw != (u32)rs->depth_write ||
                          k_vs[0] != vp.scale[0] || k_vs[1] != vp.scale[1] || k_f != g.frames) {
                          if (k_n) fprintf(stderr, " x%u\n", k_n);
                          k_t = target; k_cw = sf.clip_w; k_ch = sf.clip_h; k_dw = (u32)rs->depth_write;
                          k_vs[0] = vp.scale[0]; k_vs[1] = vp.scale[1]; k_f = g.frames; k_n = 0;
                          fprintf(stderr, "[jitter] f%u target %u:0x%08X %ux%u fmt %d clip %ux%u viewport scale %.1f %.1f at %.1f %.1f, depth write %d, zeta 0x%08X",
                                  g.frames, g.surfaces[target].location, g.surfaces[target].offset, g.surfaces[target].w,
                                  g.surfaces[target].h, (int)g.surfaces[target].fmt, sf.clip_w, sf.clip_h,
                                  (double)vp.scale[0], (double)vp.scale[1], (double)vp.translate[0], (double)vp.translate[1],
                                  rs->depth_write, sf.zeta_offset);
                      }
                      k_n++;
                  } }
            }
        }
    }
    /* The 8 KB block is staged again only when a constant, the viewport or
     * the point size changed since the last draw; otherwise the backend
     * rebinds what it already staged. RSX_VS_CB_ALWAYS=1 stages it
     * every draw. */
    static int vs_cb_always = -1;
    if (vs_cb_always < 0) vs_cb_always = getenv("RSX_VS_CB_ALWAYS") ? 1 : 0;
    float point_row[RSX_VP_POINT_SIZE_ROW_FLOATS];
    eng_point_row(point_row);
    const int vs_cb_same = !vs_cb_always && g.vp_cb_valid &&
        g.vp_cb_gen == g.rsx.const_gen &&
        !memcmp(g.rsx.constants[RSX_DSP_NUM_CONSTANTS], xf, sizeof xf) &&
        !memcmp(g.rsx.constants[RSX_DSP_NUM_CONSTANTS + 2], point_row, sizeof point_row);
    if (!vs_cb_same) {
        memcpy(g.rsx.constants[RSX_DSP_NUM_CONSTANTS], xf, sizeof xf);
        memcpy(g.rsx.constants[RSX_DSP_NUM_CONSTANTS + 2], point_row, sizeof point_row);
        g.vp_cb_gen = g.rsx.const_gen;
        g.vp_cb_valid = 1;
        g.vp_cb_bound = 0;
    }

    /* The buffered fragment constants, then fp_alpha: the layout
     * rsx_fp_decompile_buffered_ex compiled the shader against. */
    const u32 nslots = g.fp_constants.count ? g.fp_constants.count : 1u;
    const u32 fp_bytes = (nslots + 1u) * 16u;
    u8* fp_block;
    if (nslots < RSX_FP_MAX_INLINE_CONSTANTS) {   /* room behind them: the block where they lie */
        fp_block = (u8*)g.fp_constants.values;
        if (!g.fp_constants.count) memset(fp_block, 0, 16);
    } else {
        if (g.fp_cb_cap < fp_bytes) {
            u8* n = (u8*)realloc(g.fp_cb, fp_bytes);
            if (!n) return;
            g.fp_cb = n;
            g.fp_cb_cap = fp_bytes;
        }
        fp_block = g.fp_cb;
        memcpy(fp_block, g.fp_constants.values, g.fp_constants.count * 16u);
    }
    /* RSX_FPCONST_AT_FP=<hash>: the fragment constants of the first 3 draws
     * (from RSX_SURF_DUMP_FROM) whose program translates to that hash. */
    { static int left = -1; static unsigned long long want = 0;
      if (left < 0) { const char* e = getenv("RSX_FPCONST_AT_FP"); want = e ? strtoull(e, 0, 16) : 0; left = want ? 3 : 0; }
      if (left > 0) {
          const char* e = getenv("RSX_SURF_DUMP_FROM"); const long from = e ? atol(e) : 0;
          u64 fh = 0;
          for (u32 i = 0; i < g.n_pipelines; i++) if (g.pipelines[i].handle == pipeline) { fh = g.pipelines[i].fp_hlsl; break; }
          if (fh == want && (long)g.frames >= from) { left--;
              fprintf(stderr, "[fpconst] f%u fp %016llx:", g.frames, want);
              for (u32 k = 0; k < g.fp_constants.count; k++) {
                  const float* c = (const float*)g.fp_constants.values[k];
                  fprintf(stderr, " c%u=(%.6g %.6g %.6g %.6g)", k, c[0], c[1], c[2], c[3]); }
              fputc('\n', stderr); } } }
    if (s_zeta_alias_log) { s_zeta_alias_log = 0;
        fprintf(stderr, "[rsx engine]   its fragment constants:");
        for (u32 k = 0; k < g.fp_constants.count && k < 6; k++) {
            const float* c = (const float*)g.fp_constants.values[k];
            fprintf(stderr, " c%u=(%.6g %.6g %.6g %.6g)", k, c[0], c[1], c[2], c[3]); }
        fputc('\n', stderr); }
    { float* alpha = (float*)(fp_block + nslots * 16u);
      alpha[0] = rsx_fp_alpha_ref(rs->alpha_ref_raw, rs->alpha_ref_format);
      /* Window convention for WPOS (rsx_fp_decompiler.c, _rsx_wpos): SET_SHADER_WINDOW
       * height in bits 0-11, origin (1 = BOTTOM) in 12-15, pixel centers (1 = INTEGER)
       * in 16-19. PS3RECOMP_ENG_WPOS_WINDOW=0 leaves both lanes 0: WPOS reads the
       * host position, as before. */
      static int wpos_window = -1;
      if (wpos_window < 0) { const char* e = getenv("PS3RECOMP_ENG_WPOS_WINDOW"); wpos_window = !(e && *e && atoi(e) == 0); }
      const u32 win = wpos_window ? rsx_dsp_reg(&g.rsx, 0x1D88) : 0u;
      alpha[1] = ((win >> 12) & 0xFu) ? (float)(win & 0xFFFu) : 0.0f;
      alpha[2] = ((win >> 16) & 0xFu) ? -0.5f : 0.0f;
      /* fp_alpha.w: the reciprocal of the backend's internal resolution. A
       * WPOS-dividing fragment program multiplies the host position by it
       * (PSConstants, rsx_vulkan_engine.c), so a rescale changes a value and
       * not the program. 1.0 at the guest's own size, and exact there. */
      alpha[3] = g_rsx_backend_scale > 0.0f ? 1.0f / g_rsx_backend_scale : 1.0f; }

    /* The depth attachment is cleared the first time it is bound, so a title
     * that never clears its shadow zeta still tests against something. */
    const u32 depth_handle = (zslot != ENG_INVALID) ? g.zdepths[zslot].handle : 0;
    if (zslot != ENG_INVALID && !g.zdepths[zslot].cleared) {
        g.be->clear_depth_stencil(g.be->user, depth_handle,
                                  RSX_BE_CLEAR_DEPTH | RSX_BE_CLEAR_STENCIL,
                                  1.0f, 0);
        g.zdepths[zslot].cleared = 1;
        g.zdepths[zslot].had_write = 0;
    }

    u32 handles[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 i = 0; i < n_targets; i++) handles[i] = g.surfaces[targets[i]].handle;
    g.be->bind_targets(g.be->user, handles, n_targets, depth_handle);
    g.be->bind_pipeline(g.be->user, pipeline);
    if (g_rsx_vs_cb_trim < 0) {
        const char* e = getenv("RSX_VS_CB_TRIM");
        g_rsx_vs_cb_trim = !(e && e[0] == '0');
    }
    g_rsx_vs_rows.n = 0;
    g_rsx_vs_rows.sig = 0;
    if (g_rsx_vs_cb_trim && !eng_slow()) {
        const u8* vuc = NULL;
        u32 vn = 0;
        if (eng_guest_programs(&vuc, &vn, NULL, NULL) && vuc) {
            if (s_vpi.valid && s_vpi.rows_valid) {
                g_rsx_vs_rows = s_vpi.rows;
            } else {
                eng_vp_rows_scan(vuc, vn, &g_rsx_vs_rows);
                if (s_vpi.valid) { s_vpi.rows = g_rsx_vs_rows; s_vpi.rows_valid = 1; }
            }
        }
    }
    if (vs_cb_always || !g.vp_cb_bound || !g.be->reuse_vs_constants ||
        !g.be->reuse_vs_constants(g.be->user))
        g.be->bind_vs_constants(g.be->user, g.rsx.constants, ENG_VP_CB_BYTES);
    g.vp_cb_bound = 1;
    /* (after bind_targets: a backend may hand its work over there, and what
     * is staged before that is not this draw's) */
    if (motion_prev) eng_motion_prev(s_vpi.valid && s_vpi.hash_valid ? s_vpi.hash : 0, n_draw);
    g.be->bind_ps_constants(g.be->user, fp_block, fp_bytes);
    g.be->bind_textures(g.be->user, textures, samplers, tex_mask);
    g.be->bind_vertex_textures(g.be->user, vtextures, vsamplers, vtex_mask);
    g.be->set_viewport(g.be->user, 0.0f, 0.0f, W, H);
    /* A movie's picture: a quad sampling two or more of its planes (8-bit,
     * 256 wide and up, as g_rsx_video_plane_uploads counts them). The
     * present shows the frame it is in whole (rsx_present_layout). */
    if (!__atomic_load_n(&s_frame_video, __ATOMIC_RELAXED) && tex_mask && dc.n_verts && dc.n_verts <= 8) {
        u32 planes = 0;
        for (u32 m = tex_mask; m; m &= m - 1u) planes += s_unit[__builtin_ctz(m)].video;
        if (planes >= 2) __atomic_store_n(&s_frame_video, 1, __ATOMIC_RELEASE);
    }

    /* The guest scissor intersected with the surface (eng_scissor_rect),
     * never empty here: such a draw was dropped above. */
    g.be->set_scissor(g.be->user, scissor[0], scissor[1], scissor[2], scissor[3]);
    /* Dynamic, and deliberately outside the pipeline key. */
    g.be->set_stencil_ref(g.be->user,
                          rsx_dsp_reg(&g.rsx, M_STENCIL_FUNC_REF) & 0xFFu);
    /* The bounds too: a deferred renderer moves them between its light and
     * sky passes without changing anything else. Raw floats, as written. */
    if (g.be->set_depth_bounds) {
        const u32 lo = rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MIN);
        const u32 hi = rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MAX);
        float fmin, fmax;
        memcpy(&fmin, &lo, sizeof fmin);
        memcpy(&fmax, &hi, sizeof fmax);
        g.be->set_depth_bounds(g.be->user, fmin, fmax);
    }
    /* And the blend constant, which the CONSTANT_COLOR / CONSTANT_ALPHA
     * factors multiply by: A8R8G8B8 in SET_BLEND_COLOR, or on a half-float
     * target 16 bits a channel, R and G there and B and A in _COLOR2. A title
     * fades decals and weights its bloom passes with it. */
    if (g.be->set_blend_color) {
        const u32 c  = rsx_dsp_reg(&g.rsx, M_BLEND_COLOR);
        const u32 c2 = rsx_dsp_reg(&g.rsx, M_BLEND_COLOR2);
        float k[4];
        if (rs->rt_fp16) {
            k[0] = (float)(c & 0xFFFFu) / 65535.0f;  k[1] = (float)(c >> 16) / 65535.0f;
            k[2] = (float)(c2 & 0xFFFFu) / 65535.0f; k[3] = (float)(c2 >> 16) / 65535.0f;
        } else {
            k[0] = (float)((c >> 16) & 0xFFu) / 255.0f; k[1] = (float)((c >> 8) & 0xFFu) / 255.0f;
            k[2] = (float)(c & 0xFFu) / 255.0f;         k[3] = (float)(c >> 24) / 255.0f;
        }
        g.be->set_blend_color(g.be->user, k);
    }

    /* Polygon offset: dynamic state, like the stencil reference. The
     * enable that applies is the one for what the primitive rasterises as. */
    if (g.be->set_depth_bias) {
        float slope = 0.0f, units = 0.0f;
        const u32 en = topology == RSX_TOPOLOGY_POINTS ? M_POLY_OFFSET_POINT
                     : (topology == RSX_TOPOLOGY_LINES || topology == RSX_TOPOLOGY_LINE_STRIP)
                       ? M_POLY_OFFSET_LINE : M_POLY_OFFSET_FILL;
        if (eng_poly_offset_on() && (rsx_dsp_reg(&g.rsx, en) & 1u)) {
            const u32 f = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_FACTOR);
            const u32 b = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_BIAS);
            memcpy(&slope, &f, sizeof slope);
            memcpy(&units, &b, sizeof units);
            if (slope != slope) slope = 0.0f;   /* NaN */
            if (units != units) units = 0.0f;
        }
        g.be->set_depth_bias(g.be->user, slope, units,
                             /* SURFACE_FORMAT depth: 1 Z16, 2 Z24S8 */
                             sf.depth_format == 1u ? 16u : 24u);
    }

    const u32 uploaded = indexed ? dc.n_verts : n_draw;
    if (g.q_cur && g.be->query_set) { g.be->query_set(g.be->user, g.q_cur); g.q_draws++; }
    for (u32 i = 0; i < n_targets; i++)
        if (g.surfaces[targets[i]].feedback_alpha && (i || !eng_keeps_alpha(rs))) g.surfaces[targets[i]].feedback_alpha = 0;
    if (g.be->set_render_state) g.be->set_render_state(g.be->user, rs);
    if (vce && vce->buf)
        g.be->draw_buffer(g.be->user, topology, vce->buf, 0, uploaded,
                          layout.stride, vce->ib_off, indexed ? n_draw : 0);
    else
        g.be->draw(g.be->user, topology, draw_verts, uploaded, layout.stride,
                   indexed ? draw_indices : NULL, indexed ? n_draw : 0);
    /* Counted only when the draw ran the guest's OWN programs, which is what
     * the test hook means: a draw through the built-in pair is a draw, not
     * evidence that the decompile-translate-compile path worked. */
    if (!pipeline_is_fixed) g.guest_draws++;
    s_dstat.issued++;
    if (target < ENG_MAX_SURFACES) s_surf_draws[target]++;
    if (rs->color_mask && (rsx_dsp_reg(&g.rsx, 0x1740u + 7u * 4u) & 7u) == 7u) {   /* attribute 7's type */
        s_skin_draws++; s_skin_verts += dc.n_verts; }
    eng_draw_trace(pipeline_is_fixed ? "OK-fixed" : "OK", prim, indexed, n_draw, pipeline, tex_mask);
    /* RSX_PICK=<x>,<y>,<frame>: after every draw of that frame into a
     * full-size target, finish the GPU work and read pixel (x, y) of the
     * draw's first target back -- which draws touch a pixel, and what each
     * one leaves there. Slow (a GPU sync per draw); for tools/rsx_replay. */
    { static int px = -2, py = 0; static long pf = -1; static u32 last[4]; static u32 last_surf = ENG_INVALID; static u32 idx;
      if (px == -2) { const char* e = getenv("RSX_PICK"); px = -1;
          if (e && sscanf(e, "%d,%d,%ld", &px, &py, &pf) != 3) px = -1; }
      if (px >= 0 && (long)g.frames == pf && target < g.n_surfaces) {
          const eng_surface* ts = &g.surfaces[target];
          idx++;
          /* A smaller target (a downsample) is read at the same place in
           * the picture: the pick scaled to its size. */
          const u32 qx = ts->w >= 1280 ? (u32)px : (u32)((u64)px * ts->w / 1280u);
          const u32 qy = ts->h >= 720 ? (u32)py : (u32)((u64)py * ts->h / 720u);
          if (qx < ts->w && qy < ts->h) {
              if (g.be->submit_and_wait) g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
              u8 b[16]; memset(b, 0, sizeof b);
              const u32 bpp = ts->fmt == RSX_BE_FMT_R16G16B16A16F ? 8u : 4u;
              g.be->readback(g.be->user, ts->handle, qx, qy, 1, 1, b, bpp);
              u32 cur[4] = {0, 0, 0, 0}; memcpy(cur, b, bpp);
              if (target != last_surf || memcmp(cur, last, sizeof cur)) {
                  float c[4] = {0, 0, 0, 0};
                  if (bpp == 8) for (int k = 0; k < 4; k++) {
                      const u16 v = ((const u16*)b)[k]; const u32 ex = (v >> 10) & 0x1F, mant = v & 0x3FF;
                      float o = ex == 0 ? mant / 1024.0f / 16384.0f : ex == 31 ? 65504.0f : (1.0f + mant / 1024.0f) * eng_half_pow2(ex);
                      c[k] = (v & 0x8000) ? -o : o; }
                  else for (int k = 0; k < 4; k++) c[k] = b[k] / 255.0f;
                  u64 fh = 0;
                  for (u32 i = 0; i < g.n_pipelines; i++) if (g.pipelines[i].handle == pipeline) { fh = g.pipelines[i].fp_hlsl; break; }
                  rsx_dsp_surface psf; rsx_dsp_get_surface(&g.rsx, &psf);
                  fprintf(stderr, "[pick] f%u draw %u pipe %u fp %016llx -> s%u(rsxfmt 0x%X engfmt %u) = (%.4g %.4g %.4g %.4g) blend=%u(%X/%X) depth=%u/%u/%X mask=0x%X tex=0x%X verts=%u\n",
                          g.frames, idx, pipeline, (unsigned long long)fh, target, psf.color_format, (u32)ts->fmt, c[0], c[1], c[2], c[3],
                          rs->blend_enable, rs->sf_rgb, rs->df_rgb, rs->depth_test, rs->depth_write, rs->depth_func, rs->color_mask, tex_mask, dc.n_verts);
                  memcpy(last, cur, sizeof cur); last_surf = target;
              }
          }
      } }

    if (zslot != ENG_INVALID && rs->depth_test && rs->depth_write) {
        /* New depth: any snapshot taken before this draw is stale. Only a
         * depth CLEAR used to invalidate them, so a title that never clears
         * a depth buffer between reads (Drakengard 3's battle areas) read a
         * snapshot from long before: the character shadow projection
         * rebuilt every receiver at the near plane, landed outside its
         * shadow map, and no character cast a shadow. */
        g.zdepths[zslot].had_write = 1;
        g.zdepths[zslot].snapshot_valid = 0;
        g.zdepths[zslot].packed_valid = 0;
    }
}

/* What a CLEAR_SURFACE may write in a w x h target: from the origin to the
 * surface clip (the whole target when the clip is 0), within the guest
 * scissor. The nv40 reset is a full 4096x4096 window and a never-written
 * register reads 0, which the w == 0 test treats as no scissor; one written
 * with a zero width or height is an empty scissor, and the clear writes
 * nothing (eng_scissor_rect). Returns 0 when
 * the scissor leaves nothing, 1 for a whole-target clear, 2 for part of it,
 * out[] = x, y, w, h in target pixels. `can_part` 0 (the backend has no
 * rectangle clear), RSX_CLEAR_NO_SCISSOR=1 or PS3RECOMP_ENG_RECT_CLEAR=0
 * makes every clear whole. */
static int eng_clear_rect(const rsx_dsp_surface* sf, u32 w, u32 h, u32 out[4], int can_part)
{
    out[0] = out[1] = 0; out[2] = w; out[3] = h;
    static int off = -1;
    if (off < 0) {
        const char* e = getenv("PS3RECOMP_ENG_RECT_CLEAR");
        off = getenv("RSX_CLEAR_NO_SCISSOR") || (e && *e && atoi(e) == 0) ? 1 : 0;
    }
    const u32 hr = rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL);
    const u32 vr = rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL);
    const u32 gx = hr & 0xFFFFu, gw = hr >> 16, gy = vr & 0xFFFFu, gh = vr >> 16;
    if (off) return 1;
    if (eng_scissor_written_empty(hr, vr)) return 0;
    if (!can_part || !gw || !gh) return 1;
    const u32 sw = sf->clip_w ? sf->clip_w : w;
    const u32 sh = sf->clip_h ? sf->clip_h : h;
    u32 right = sw, bottom = sh;
    const u32 cx = gx, cy = gy;
    if (gx + gw < right)  right = gx + gw;
    if (gy + gh < bottom) bottom = gy + gh;
    const u32 cw = right > cx ? right - cx : 0;
    const u32 ch = bottom > cy ? bottom - cy : 0;
    /* Whole-target clears keep the load-action path. */
    if (cx == 0 && cy == 0 && cw >= w && ch >= h) return 1;
    if (!cw || !ch) return 0;
    out[0] = cx; out[1] = cy; out[2] = cw; out[3] = ch;
    return 2;
}

static void sink_clear(void* user, const rsx_dispatch* r, u32 mask)
{
    (void)user; (void)r;
    if (!g.ready) return;
    u32 targets[RSX_BE_MAX_COLOR_TARGETS];
    const u32 n_targets = eng_current_target_set(targets);
    if (s_ring_on < 0) s_ring_on = (getenv("RSX_TRACE_ON_WHITE") || getenv("RSX_TRACE_ON_COLOR")) ? 1 : 0;
    if (s_ring_on) { char line[160];
        snprintf(line, sizeof line, "f%u CLEAR mask=0x%X color=0x%08X target=s%d", g.frames, mask,
                 rsx_dsp_clear_color(&g.rsx), n_targets ? (int)targets[0] : -1);
        eng_ring_push(line); }
    if (!n_targets) return;
    eng_pass_note(targets, n_targets);

    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    if (mask & (RSX_CLEAR_COLOR_R | RSX_CLEAR_COLOR_G |
                RSX_CLEAR_COLOR_B | RSX_CLEAR_COLOR_A)) {
        const u32 c = rsx_dsp_clear_color(&g.rsx);
        const float rgba[4] = {
            (float)((c >> 16) & 0xFF) / 255.0f,
            (float)((c >>  8) & 0xFF) / 255.0f,
            (float)( c        & 0xFF) / 255.0f,
            (float)((c >> 24) & 0xFF) / 255.0f,
        };
        /* Every target the set names, not only A: a deferred pass clears its
         * whole G-buffer in one CLEAR_SURFACE, and B, C and D would otherwise
         * keep whatever the last frame left in them. Each only where the
         * scissor lets the clear through, as for depth below, when the
         * backend can clear part of a target: Resistance: Fall of Man's
         * co-op split screen clears and renders each half of one target with
         * the scissor on that half, and cleared whole, the second clear wiped
         * player 1's view. */
        for (u32 i = 0; i < n_targets; i++) {
            const eng_surface* s = &g.surfaces[targets[i]];
            u32 rc[4];
            const int part = eng_clear_rect(&sf, s->w, s->h, rc, g.be->clear_color_rect != NULL);
            if (!part) continue;
            if (part == 2)
                g.be->clear_color_rect(g.be->user, s->handle, rgba, rc[0], rc[1], rc[2], rc[3]);
            else
                g.be->clear_color(g.be->user, s->handle, rgba);
            g.surfaces[targets[i]].feedback_pass = 0;   /* its content was replaced */
            g.surfaces[targets[i]].feedback_alpha = 0;
        }
    }
    if (mask & (RSX_CLEAR_DEPTH | RSX_CLEAR_STENCIL)) {
        const u32 zslot = eng_zdepth_get(sf.zeta_location, sf.zeta_offset,
                                         sf.clip_w, sf.clip_h);
        if (zslot == ENG_INVALID) return;
        u32 flags = 0;
        if (mask & RSX_CLEAR_DEPTH)   flags |= RSX_BE_CLEAR_DEPTH;
        if (mask & RSX_CLEAR_STENCIL) flags |= RSX_BE_CLEAR_STENCIL;
        /* ZSTENCIL_CLEAR_VALUE is laid out by the zeta format (SURFACE_FORMAT
         * depth field 1 = Z16: the low 16 bits are the depth, no stencil;
         * otherwise Z24S8: depth24 << 8 | stencil8). Read as Z24S8, a Z16
         * surface's 0xFFFF -- its far plane -- would clear it to
         * 255/16777215, nearly the near plane. The nv40 reset 0xFFFFFF00
         * seeded by rsx_dispatch_init clears to 1.0 / 0, and the FIFO walker
         * writes it again at every flip, as the RSX does. A 0 is the near
         * plane: a title that sets 0 and never writes the register again gets
         * the far plane back from the next flip, not from here. */
        const u32 zs = rsx_dsp_reg(&g.rsx, M_ZSTENCIL_CLEAR);
        const int z16 = sf.depth_format == 1u;
        const float zval = z16 ? (float)(zs & 0xFFFFu) / 65535.0f
                               : (float)(zs >> 8) / 16777215.0f;
        const u8 sval = z16 ? 0 : (u8)(zs & 0xFFu);
        /* CLEAR_SURFACE honours the scissor. Drakengard 3 packs its shadow
         * maps into one 512x512 depth target and clears each region just
         * before drawing it; cleared whole, the last region's clear wiped the
         * character shadows drawn earlier in the frame whenever the
         * projections came after it, and they flickered in and out. The
         * scissor is the draws' (guest scissor within the surface);
         * RSX_CLEAR_NO_SCISSOR=1 clears the whole target as before. */
        u32 rc[4];
        const int part = eng_clear_rect(&sf, g.zdepths[zslot].w, g.zdepths[zslot].h, rc,
                                        g.be->clear_depth_stencil_rect != NULL);
        if (!part) return;   /* scissored away entirely */
        const int partial = part == 2;
        if (partial) {
            /* The rest of a target nothing initialised yet starts as the
             * first bind would leave it (sink_end). */
            if (!g.zdepths[zslot].cleared)
                g.be->clear_depth_stencil(g.be->user, g.zdepths[zslot].handle,
                                          RSX_BE_CLEAR_DEPTH | RSX_BE_CLEAR_STENCIL, 1.0f, 0);
            g.be->clear_depth_stencil_rect(g.be->user, g.zdepths[zslot].handle, flags,
                                           zval, sval, rc[0], rc[1], rc[2], rc[3]);
        } else {
            g.be->clear_depth_stencil(g.be->user, g.zdepths[zslot].handle, flags,
                                      zval, sval);
        }
        g.zdepths[zslot].cleared = 1;
        if (mask & RSX_CLEAR_DEPTH) {
            /* A clear invalidates the older published depth image; the next
             * texture consumer resolves the newly written pass exactly once.
             * A partial clear leaves the rest of the target's depth in place,
             * so it still counts as written. */
            if (!partial) g.zdepths[zslot].had_write = 0;
            g.zdepths[zslot].snapshot_valid = 0;
            g.zdepths[zslot].packed_valid = 0;
        }
    }
}

/* Resolve a flip's buffer id to a REGISTERED surface rather than whatever is
 * currently bound: the live target at that instant is often an offscreen
 * shadow or post-process surface, and copying it presents black despite the
 * scene's draws having executed (rsx_live_draw.c:7557-7570). */
static u32 eng_present_surface(u32 buffer_id)
{
    if (buffer_id < 8 && g.display_buffers[buffer_id].valid) {
        const eng_display_buffer* d = &g.display_buffers[buffer_id];
        for (u32 i = 0; i < g.n_surfaces; i++)
            if (g.surfaces[i].handle && g.surfaces[i].location == d->location &&
                g.surfaces[i].offset == d->offset)
                return i;
    }
    return eng_current_surface();
}

/* RSX_SURF_DUMP_DIR=<dir> [RSX_SURF_DUMP_FROM=<frame> RSX_SURF_DUMP_EVERY=<n>
 * RSX_SURF_DUMP_COUNT=<k>]: after a present, read every registered colour
 * surface back and write it as a PPM (an FP16 target clamped to 0..1), with a
 * log line carrying its mean and maximum. The whole post-process chain of one
 * frame side by side: which stage goes white is then a matter of looking. */
static void eng_surface_dump_frame(void)
{
    static const char* dir = (const char*)1; static long from, every, count, done;
    if (dir == (const char*)1) {
        dir = getenv("RSX_SURF_DUMP_DIR");
        const char* e;
        from  = (e = getenv("RSX_SURF_DUMP_FROM"))  ? atol(e) : 0;
        every = (e = getenv("RSX_SURF_DUMP_EVERY")) ? atol(e) : 240; if (every <= 0) every = 240;
        count = (e = getenv("RSX_SURF_DUMP_COUNT")) ? atol(e) : 8;
    }
    /* RSX_SURF_DUMP_BRIGHT=<mean>: instead of a frame schedule, dump when the
     * presented frame's mean brightness (0-255) is at least <mean>, from
     * RSX_SURF_DUMP_FROM on, at least RSX_SURF_DUMP_EVERY frames apart -- the
     * scene you are after, wherever the run's timing put it. */
    static long bright = -2, last_dump = -1000000;
    if (bright == -2) { const char* e = getenv("RSX_SURF_DUMP_BRIGHT"); bright = e ? atol(e) : -1; }
    if (!dir || !*dir || done >= count || (long)g.frames < from) return;
    if (bright >= 0) {
        if ((long)g.frames - last_dump < every) return;
        const eng_surface* ps = &g.surfaces[g.last_present_surface];
        if (ps->fmt != RSX_BE_FMT_R8G8B8A8 || !ps->w || !ps->h) return;
        u8* buf = (u8*)malloc((size_t)ps->w * ps->h * 4);
        if (!buf) return;
        g.be->readback(g.be->user, ps->handle, 0, 0, ps->w, ps->h, buf, ps->w * 4);
        unsigned long long sum = 0; u32 n = 0;
        for (u32 q = 0; q < ps->w * ps->h; q += 61) { sum += buf[q * 4] + buf[q * 4 + 1] + buf[q * 4 + 2]; n += 3; }
        free(buf);
        if (!n || (long)(sum / n) < bright) return;
        last_dump = (long)g.frames;
        fprintf(stderr, "[surf-dump] frame %u presented mean %llu >= %ld: dumping\n", g.frames, sum / n, bright);
    } else if (((long)g.frames - from) % every) return;
    done++;
    eng_surface_dump_now();
}

static void eng_surface_dump_now(void)
{
    static const char* dir = (const char*)1;
    if (dir == (const char*)1) dir = getenv("RSX_SURF_DUMP_DIR");
    if (!dir || !*dir) return;
    for (u32 i = 0; i < g.n_surfaces; i++) {
        const eng_surface* sf = &g.surfaces[i];
        if (!sf->handle || !sf->w || !sf->h) continue;
        const int fp16 = sf->fmt == RSX_BE_FMT_R16G16B16A16F;
        const int f32  = sf->fmt == RSX_BE_FMT_R32F;
        if (!fp16 && !f32 && sf->fmt != RSX_BE_FMT_R8G8B8A8) continue;
        const u32 bpp = fp16 ? 8u : 4u;
        u8* buf = (u8*)malloc((size_t)sf->w * sf->h * bpp);
        if (!buf) continue;
        memset(buf, 0, (size_t)sf->w * sf->h * bpp);
        g.be->readback(g.be->user, sf->handle, 0, 0, sf->w, sf->h, buf, sf->w * bpp);
        double sum[3] = {0, 0, 0}, mx[3] = {0, 0, 0}; unsigned long nan = 0;
        double asum = 0, amin = 1e30, amax = -1e30;
        char path[1024];
        snprintf(path, sizeof path, "%s/f%06u%s_s%02u_%ux%u_%s.ppm", dir, g.frames, s_dump_tag, i, sf->w, sf->h,
                 fp16 ? "fp16" : f32 ? "r32f" : "rgba8");
        FILE* f = fopen(path, "wb");
        if (f) fprintf(f, "P6\n%u %u\n255\n", sf->w, sf->h);
        for (u32 p = 0; p < sf->w * sf->h; p++) {
            float c[3];
            if (fp16) {
                const u16* h = (const u16*)(buf + (size_t)p * 8);
                float a4[4];
                for (int k = 0; k < 4; k++) {
                    u16 v = h[k]; u32 sgn = (v >> 15) & 1, ex = (v >> 10) & 0x1F, mant = v & 0x3FF; float out;
                    if (ex == 0) out = (float)mant / 1024.0f / 16384.0f;
                    else if (ex == 31) { out = mant ? 0.0f : 1e30f; if (mant) nan++; }
                    else out = (1.0f + mant / 1024.0f) * eng_half_pow2(ex);
                    a4[k] = sgn ? -out : out;
                }
                c[0] = a4[0]; c[1] = a4[1]; c[2] = a4[2];
                asum += a4[3]; if (a4[3] < amin) amin = a4[3]; if (a4[3] > amax) amax = a4[3];
            } else if (f32) {
                float v; memcpy(&v, buf + (size_t)p * 4, 4); c[0] = c[1] = c[2] = v;
            } else {
                c[0] = buf[p * 4] / 255.0f; c[1] = buf[p * 4 + 1] / 255.0f; c[2] = buf[p * 4 + 2] / 255.0f;
            }
            u8 rgb[3];
            for (int k = 0; k < 3; k++) {
                if (c[k] == c[k]) { sum[k] += c[k]; if (c[k] > mx[k]) mx[k] = c[k]; }
                float t = c[k] < 0 ? 0 : c[k] > 1 ? 1 : c[k]; rgb[k] = (u8)(t * 255.0f + 0.5f);
            }
            if (f) fwrite(rgb, 1, 3, f);
        }
        if (f) fclose(f);
        const double n = (double)sf->w * sf->h;
        fprintf(stderr, "[surf-dump] f%u s%u %ux%u %s off=0x%08X mean=(%.3f %.3f %.3f) max=(%.2f %.2f %.2f) nan=%lu",
                g.frames, i, sf->w, sf->h, fp16 ? "fp16" : f32 ? "r32f" : "rgba8", sf->offset,
                sum[0] / n, sum[1] / n, sum[2] / n, mx[0], mx[1], mx[2], nan);
        if (fp16) fprintf(stderr, " alpha mean=%.4g min=%.4g max=%.4g", asum / n, amin, amax);
        fprintf(stderr, " -> %s\n", path);
        /* An FP16 target's alpha as its own image, scaled to its maximum:
         * UE3 on PS3 keeps scene depth there. */
        if (fp16 && amax > 0) {
            char apath[1100]; snprintf(apath, sizeof apath, "%s.alpha.ppm", path);
            FILE* af = fopen(apath, "wb");
            if (af) { fprintf(af, "P6\n%u %u\n255\n", sf->w, sf->h);
                for (u32 p = 0; p < sf->w * sf->h; p++) {
                    const u16 v = ((const u16*)(buf + (size_t)p * 8))[3];
                    u32 ex = (v >> 10) & 0x1F, mant = v & 0x3FF; float out;
                    if (ex == 0) out = (float)mant / 1024.0f / 16384.0f; else if (ex == 31) out = 0; else out = (1.0f + mant / 1024.0f) * eng_half_pow2(ex);
                    if (v & 0x8000) out = -out;
                    float t = out / (float)amax; t = t < 0 ? 0 : t > 1 ? 1 : t; u8 g8 = (u8)(t * 255.0f + 0.5f); u8 px3[3] = { g8, g8, g8 };
                    fwrite(px3, 1, 3, af); }
                fclose(af); } }
        free(buf);
    }
}
static const char* s_present_src = "host";   /* "fifo": the title's own flip method */
static void eng_present_ex(u32 buffer_id, int repeat)
{
    if (!g.ready) return;
    const u32 target = eng_present_surface(buffer_id);
    if (target == ENG_INVALID) return;
    if (!repeat && getenv("PS3RECOMP_METAL_FRAME_DUMP") && g.frames % 120 == 0) {
        u32 current = eng_current_surface();
        fprintf(stderr, "[rsx capture] frame=%u buffer=%u selected=%u current=%u draws=%u surfaces=%u\n",
                g.frames, buffer_id, target, current, g.guest_draws, g.n_surfaces);
        for (u32 i = 0; i < g.n_surfaces; ++i)
            fprintf(stderr, "[rsx capture] surface %u loc=%u offset=%08X size=%ux%u handle=%u\n",
                    i, g.surfaces[i].location, g.surfaces[i].offset,
                    g.surfaces[i].w, g.surfaces[i].h, g.surfaces[i].handle);
    }
    g.last_present_surface = target;
    g.surfaces[target].last_use = g.frames;
    const int saved_frame_video = __atomic_load_n(&s_frame_video, __ATOMIC_RELAXED);
    if (repeat && !saved_frame_video) {
        const int last_video = __atomic_load_n(&s_last_present_video, __ATOMIC_RELAXED);
        __atomic_store_n(&s_frame_video, last_video, __ATOMIC_RELEASE);
    }
    g.be->present(g.be->user, g.surfaces[target].handle);
    if (repeat) {
        __atomic_store_n(&s_frame_video, saved_frame_video, __ATOMIC_RELEASE);
        return;
    }
    s_view_draws = 0;
    g_rsx_frame_draws = s_frame_draws; s_frame_draws = 0;
    { const int was_video = saved_frame_video;
      __atomic_store_n(&s_last_present_video, was_video, __ATOMIC_RELEASE);
      __atomic_store_n(&s_frame_video, 0, __ATOMIC_RELEASE);
      if (was_video) s_movie.novideo = 0;
      else if (s_movie.novideo < 1000000u) s_movie.novideo++; }
    /* DOD3_STUTTER_MS=<n>: a frame longer than n ms says what the walker did
     * in it -- texture uploads, vertex conversions stored, pipelines built --
     * beside the guest threads' report ([stutter], ppu_hle.cpp). */
    { static int thr = -1; static double last;
      if (thr < 0) { const char* e = getenv("DOD3_STUTTER_MS"); thr = e ? atoi(e) : 0; }
      if (thr > 0) {
          struct timespec ts; timespec_get(&ts, TIME_UTC);
          const double now = (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
          if (last > 0 && now - last > thr)
              { extern double g_jc_walk_ms; extern unsigned g_jc_walks;
              fprintf(stderr, "[stutter-rsx] frame %u took %.0f ms: %u textures uploaded (%llu KB), "
                      "%u vertex conversions stored (%llu KB), %u pipelines built (%.0f ms), "
                      "%u cache evictions (%u entries, %.1f ms), %u draws in %.1f ms of walker; "
                      "%u job-chain walks, %.1f ms, on the render thread\n",
                      g.frames, now - last, s_fstat.tex, (unsigned long long)(s_fstat.tex_bytes >> 10),
                      s_fstat.vc_store, (unsigned long long)(s_fstat.vc_bytes >> 10),
                      s_fstat.pipes, s_fstat.pipe_ms, s_fstat.vc_evicts, s_fstat.vc_evicted, s_fstat.vc_evict_ms,
                      s_fstat.draws, s_fstat.draw_ms, g_jc_walks, g_jc_walk_ms); }
          last = now;
          memset(&s_fstat, 0, sizeof s_fstat);
          { extern double g_jc_walk_ms; extern unsigned g_jc_walks; g_jc_walk_ms = 0; g_jc_walks = 0; }
      } }
#if defined(PS3RECOMP_HOST_CONSOLE)
    ps3_console_prof_frame();
#endif
    /* Every 5 s: presents per second and frame times, worst included -- the
     * numbers a player feels. RSX_FRAMETIME=0 turns the line off. */
    { static int on = -1; static double win_start, last, worst, first; static u32 n, slow;
      if (on < 0) { const char* e = getenv("RSX_FRAMETIME"); on = !(e && e[0] == '0'); }
      if (on) {
          struct timespec ts; timespec_get(&ts, TIME_UTC);
          const double now = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
          if (s_ft_restart) {   /* after the wait for the shaders: from here, as at a first frame */
              s_ft_restart = 0;
              last = 0.0; n = 0; slow = 0; worst = 0.0;
              const int armed = s_run.armed;
              memset(&s_run, 0, sizeof s_run);
              s_run.armed = armed;
          }
          if (last > 0.0) {
              const double ft = (now - last) * 1000.0;
              eng_session_frame(now, ft);
              if (ft > worst) worst = ft;
              if (ft > 34.0) slow++;
              if (ft > 25.0) g_rsx_engine_hitches++;
              /* RSX_HITCH_LOG=<ms>: each present that came later than that,
               * with its frame number -- nothing else switched on, so the
               * log does not make hitches of its own. */
              { static double hl = -1.0;
                if (hl < 0.0) { const char* e = getenv("RSX_HITCH_LOG"); hl = e ? atof(e) : 0.0; }
                if (hl > 0.0 && ft > hl && g_rsx_hitch_hook) g_rsx_hitch_hook(ft);
                /* With the walker's blocking GPU waits in the frame (the
                 * D3D12 backend adds them up; 0 elsewhere). */
                if (hl > 0.0 && ft > hl)
                    fprintf(stderr, "[hitch] frame %u: %.1f ms (walker blocked on the GPU %.1f ms of it; "
                            "%u textures uploaded %llu KB in %.1f ms (%.1f creating them, %.1f decoding, %.1f staging), "
                            "%u vertex conversions %llu KB (%.1f ms into buffers), %u pipelines built %.1f ms, "
                            "%u draws %.1f ms, pipeline states %.1f ms)\n",
                            g.frames, ft, g_rsx_frame_gpu_wait_ms,
                            s_fstat.tex, (unsigned long long)(s_fstat.tex_bytes >> 10), s_fstat.tex_ms, s_fstat.tex_create_ms,
                            s_fstat.tex_decode_ms, s_fstat.tex_stage_ms,
                            s_fstat.vc_store, (unsigned long long)(s_fstat.vc_bytes >> 10), s_fstat.vc_wrap_ms,
                            s_fstat.pipes, s_fstat.pipe_ms, s_fstat.draws, s_fstat.draw_ms, g_rsx_frame_pso_ms);
                g_rsx_frame_gpu_wait_ms = 0.0; g_rsx_frame_pso_ms = 0.0;
                /* The stutter report resets these per frame; without it, here. */
                { static int st = -1; if (st < 0) st = getenv("DOD3_STUTTER_MS") ? 1 : 0;
                  if (!st) memset(&s_fstat, 0, sizeof s_fstat); } }
              n++;
          } else {
              win_start = first = now;
              eng_session_frame(now, -1.0);
          }
          last = now;
          if (now - win_start >= 5.0 && n) {
              const double span = now - win_start;
              fprintf(stderr, "[frametime] t=%.0fs %.1f fps, mean %.1f ms, worst %.1f ms, %u of %u frames over 34 ms",
                      now - first, n / span, span * 1000.0 / n, worst, slow, n);
              /* The texture write-watch's work in the window, when it runs. */
              if (eng_tex_watch_on()) {
                  static uint64_t f0;
                  static unsigned long long s0;
                  uint64_t f = 0, pp = 0;          /* vm_watch_stats takes uint64_t: unsigned long on Linux */
                  vm_watch_stats(&f, &pp);
                  fprintf(stderr, "; watch: %llu faults, %llu hashes saved, %llu pages protected in all",
                          (unsigned long long)(f - f0), s_tex_skips_total - s0, (unsigned long long)pp);
                  f0 = f; s0 = s_tex_skips_total;
              }
              /* The window's pipelines, when there were any: a stutter that
               * comes with them is shaders being made. */
              if (s_pt_win.pipes || s_pt_win.wait_ms >= 1.0) {
                  fprintf(stderr, "; %u pipelines first drawn", s_pt_win.pipes);
                  if (s_known_n) fprintf(stderr, " (%u not in the release's list)", s_pt_win.newp);
                  fprintf(stderr, ", %.0f ms making them, opaque draws waited %.0f ms", s_pt_win.pipe_ms, s_pt_win.wait_ms);
              }
              memset(&s_pt_win, 0, sizeof s_pt_win);
              fputc('\n', stderr);
              win_start = now; worst = 0.0; n = 0; slow = 0;
          }
      } }
    g.q_unflushed = 0;   /* the present's command buffer carries them */
    eng_surface_dump_frame();
    /* RSX_PRESENT_LOG=<from frame>: one line per present from that frame on:
     * the guest's buffer id, the surface it resolved to, the draws each
     * 1280x720 colour surface received since the last present, and the mean
     * brightness of what was presented. The dump strides of 120 and 240
     * frames are multiples of a three-buffer rotation, so they could not
     * tell "one buffer in three is white" from "a white episode". */
    { static long from = -2; if (from == -2) { const char* e = getenv("RSX_PRESENT_LOG"); from = e ? atol(e) : -1; }
      if (from >= 0 && (long)g.frames >= from) {
          double mean = -1.0;
          const eng_surface* ps = &g.surfaces[target];
          if (ps->fmt == RSX_BE_FMT_R8G8B8A8 && ps->w && ps->h) {
              u8* buf = (u8*)malloc((size_t)ps->w * ps->h * 4);
              if (buf) { g.be->readback(g.be->user, ps->handle, 0, 0, ps->w, ps->h, buf, ps->w * 4);
                  unsigned long long sum = 0; u32 n = 0;
                  for (u32 p = 0; p < ps->w * ps->h; p += 61) { sum += buf[p * 4] + buf[p * 4 + 1] + buf[p * 4 + 2]; n += 3; }
                  mean = n ? (double)sum / n : 0.0; free(buf); } }
          fprintf(stderr, "[present] f=%u buffer=%u -> s%u(off=%08X) %s mean=%.0f skin=%u/%u draws:", g.frames, buffer_id, target, ps->offset, s_present_src, mean, s_skin_draws, s_skin_verts);
          for (u32 i = 0; i < g.n_surfaces; i++)
              if (s_surf_draws[i]) fprintf(stderr, " s%u=%u", i, s_surf_draws[i]);
          fputc('\n', stderr);
      }
      memset(s_surf_draws, 0, sizeof s_surf_draws); s_skin_draws = s_skin_verts = 0; }
    /* RSX_TRACE_ON_WHITE=1: read the presented frame back; when it comes out
     * (nearly) all white, trace the next four frames draw by draw. */
    if (s_ring_on > 0) { char line[120];
        snprintf(line, sizeof line, "f%u PRESENT buffer=%u -> s%u(off=%08X)", g.frames, buffer_id, target, g.surfaces[target].offset);
        eng_ring_push(line); }
    { static long on = -1; static int cr = -1, cg = 0, cb = 0, ctol = 12;
      if (on < 0) { const char* e = getenv("RSX_TRACE_ON_WHITE"); on = e ? atol(e) : 0;
          /* RSX_TRACE_ON_COLOR=r,g,b[,tol]: the same trigger for a frame whose
           * mean colour is within tol of r,g,b. The all-green Bink cutscene
           * is (0,135,0): the YUV->RGB of three planes that read as zero. */
          if ((e = getenv("RSX_TRACE_ON_COLOR"))) {
              if (sscanf(e, "%d,%d,%d,%d", &cr, &cg, &cb, &ctol) >= 3) { if (!on) on = 1; } else cr = -1; } }
      /* The value is the first frame to watch from (a title's own fade-from-
       * white at a level start is not the bug); each episode traces four
       * frames and the watch re-arms 600 frames later. */
      static int armed = 0; static u32 armed_at = 0;
      if (armed && g.frames > armed_at + 600u) armed = 0;
      if (on > 0 && (long)g.frames >= on && !armed && g.surfaces[target].fmt == RSX_BE_FMT_R8G8B8A8 && g.surfaces[target].w && g.surfaces[target].h) {
          const u32 w = g.surfaces[target].w, h = g.surfaces[target].h;
          u8* buf = (u8*)malloc((size_t)w * h * 4);
          if (buf) {
              g.be->readback(g.be->user, g.surfaces[target].handle, 0, 0, w, h, buf, w * 4);
              unsigned long long sr = 0, sg = 0, sb = 0; const u32 step = 61;
              u32 n = 0;
              for (u32 p = 0; p < w * h; p += step) { sr += buf[p * 4]; sg += buf[p * 4 + 1]; sb += buf[p * 4 + 2]; n++; }
              const double mr = n ? (double)sr / n : 0.0, mg = n ? (double)sg / n : 0.0, mb = n ? (double)sb / n : 0.0;
              const double mean = (mr + mg + mb) / 3.0;
              const int white = mean > 250.0;
              const int colour = cr >= 0 && mr >= cr - ctol && mr <= cr + ctol && mg >= cg - ctol && mg <= cg + ctol &&
                                 mb >= cb - ctol && mb <= cb + ctol;
              if (white || colour) {
                  eng_ring_dump(white ? "white present" : "colour present");
                  armed = 1; armed_at = g.frames; s_dtrace_frame = (long)g.frames + 1;
                  fprintf(stderr, "[draw-trace] frame %u presented %s (mean %.0f,%.0f,%.0f): tracing frames %ld..%ld\n",
                          g.frames, white ? "WHITE" : "the watched colour", mr, mg, mb, s_dtrace_frame, s_dtrace_frame + 3);
              }
              free(buf);
          }
      } }
    /* RSX_TRACE_BUSY=<draws>[,<from frame>]: trace the four frames after the
     * first one (from that frame on) that issued more than <draws> draws --
     * a gameplay frame, wherever the run's timing put it. Once per run. */
    { static long busy = -2, bfrom = 0; static int done = 0;
      if (busy == -2) { const char* e = getenv("RSX_TRACE_BUSY"); busy = -1;
          if (e) { char* d; busy = strtol(e, &d, 0); if (*d == ',') bfrom = strtol(d + 1, 0, 0); } }
      if (busy > 0 && (g.frames % 250) == 0)
          fprintf(stderr, "[draw-trace] busy watch: frame %u guest_draws=%u\n", g.frames, g.guest_draws);
      if (busy > 0 && !done && (long)g.frames >= bfrom && (long)g.guest_draws > busy) {
          done = 1; s_dtrace_frame = (long)g.frames + 1;
          fprintf(stderr, "[draw-trace] frame %u issued %u draws: tracing frames %ld..%ld\n",
                  g.frames, g.guest_draws, s_dtrace_frame, s_dtrace_frame + 3); } }
    /* Frame capture (rsx_capture.h): starts, counts and ends at presents. */
    { double cmean = -1.0;
      if (rsx_capture_wants_mean(g.frames)) {
          const eng_surface* ps = &g.surfaces[target];
          if (ps->fmt == RSX_BE_FMT_R8G8B8A8 && ps->w && ps->h) {
              u8* buf = (u8*)malloc((size_t)ps->w * ps->h * 4);
              if (buf) { g.be->readback(g.be->user, ps->handle, 0, 0, ps->w, ps->h, buf, ps->w * 4);
                  unsigned long long sum = 0; u32 n = 0;
                  for (u32 p = 0; p < ps->w * ps->h; p += 61) { sum += buf[p * 4] + buf[p * 4 + 1] + buf[p * 4 + 2]; n += 3; }
                  cmean = n ? (double)sum / n : 0.0; free(buf); } } }
      u32 db[8][6];
      for (u32 i = 0; i < 8; i++) {
          const eng_display_buffer* d = &g.display_buffers[i];
          db[i][0] = (u32)d->valid; db[i][1] = d->location; db[i][2] = d->offset;
          db[i][3] = d->pitch; db[i][4] = d->width; db[i][5] = d->height; }
      rsx_capture_present(g.frames, cmean, g.rsx.regs, RSX_DSP_NUM_REGS, g.rsx.vp, RSX_DSP_VP_WORDS,
                          &g.rsx.constants[0][0], RSX_DSP_NUM_CONSTANTS * 4u, &db[0][0], 8); }
    g.frames++;
    g_rsx_engine_frame = g.frames;
    eng_draw_stats_report();
    g.pass_serial++;    /* a frame ends every pass: no copy is shared into the next */
    g.last_guest_draws = g.guest_draws;
    g.guest_draws = 0;
}

static void eng_present(u32 buffer_id)
{
    eng_present_ex(buffer_id, 0);
}

static void sink_flip(void* user, const rsx_dispatch* r, u32 arg)
{
    (void)user; (void)r;
    g.rsx.canvas_mark_at = 0;   /* a mark the frame's last draws left: not the next frame's */
    g.last_flip_buffer = arg & 7u;
    g.sink_flips++;
    if (s_churn_on) { s_churn_flips++; eng_churn_report(0); }
    s_present_src = "fifo";
    eng_present(g.last_flip_buffer);
    s_present_src = "host";
}

/* A title whose FIFO carries its flips -- the 0xE944 method, or the
 * 0xFEADxxxx word libgcm's flip and prepare-flip commands write -- presents
 * through sink_flip or rsx_draw_engine_fifo_flip, in order with its draws.
 * Once that has happened the host clock's presents are not harmless repeats:
 * by the time the clock runs, the drain may have gone through several more
 * frames of commands, and the buffer it names then holds a later frame's
 * clear. Drakengard 3 clears each display buffer to white for its
 * light-attenuation pass before drawing into it, so those late presents
 * flashed white, cyan (a shadow mask) and half-built frames between the
 * real ones, and its characters and distant buildings seemed to flicker. */
static int eng_host_present_allowed(void)
{
    if (!g.sink_flips) return 1;
    static int said = 0;
    if (!said++) fprintf(stderr, "[rsx engine] host presents ignored from now on: this title flips through its FIFO\n");
    return 0;
}

/* ---- public API ---------------------------------------------------------- */

void rsx_draw_engine_set_backend(const rsx_draw_backend* backend)
{
    g.be = backend;
}

void rsx_draw_engine_set_default(int on)
{
    g.default_on = on;
}

/* RSX_QUERY_NOSYNC (see the fence in rsx_draw_engine_method): -1 undecided.
 * A global so a host can switch it in a run. */
int g_rsx_query_nosync = -1;

int rsx_draw_engine_enabled(void)
{
    static int cached = -1;
    static int env_seen = 0;
    static int env_on = 0;
    if (!env_seen) {
        const char* e = getenv("PS3RECOMP_RSX_ENGINE");
        env_seen = 1;
        if (e && *e) env_on = (strcmp(e, "dispatch") == 0) ? 1 : -1;
    }
    /* The environment is authoritative in both directions; without it the
     * backend's own default decides. Cached after the first backend has
     * registered, so the FIFO walker pays one compare. */
    const int on = env_on > 0 ? 1 : (env_on < 0 ? 0 : g.default_on);
    if (!g.be) return 0;
    if (cached < 0) cached = on;
    return cached;
}

int rsx_draw_engine_init(u32 width, u32 height)
{
    if (!g.be) return -1;
    g.width  = width  ? width  : 1280;
    g.height = height ? height : 720;
    { const char* e = getenv("PS3RECOMP_RSX_TARGET_CHURN");
      s_churn_on = e && !strcmp(e, "1");
      eng_churn_reset(s_churn_on ? eng_churn_now_ns() : 0); }
    { const char* e = getenv("RSX_LOW_VRAM");
      s_tex_cache_limit = (e && !strcmp(e, "1") && ENG_MAX_TEXTURES > 512u) ? 512u : ENG_MAX_TEXTURES; }
    eng_method_watch_init();
    eng_run_class_init();
    g.vp_cb_valid = 0;
    g.vp_cb_bound = 0;
    if (g.be->init && g.be->init(g.be->user, g.width, g.height) != 0)
        return -1;
    rsx_dispatch_sink sink;
    memset(&sink, 0, sizeof sink);
    sink.clear            = sink_clear;
    sink.begin            = sink_begin;
    sink.end              = sink_end;
    sink.draw_arrays      = sink_draw_arrays;
    sink.draw_index_array = sink_draw_index;
    sink.inline_array     = sink_inline_array;
    sink.flip             = sink_flip;
    rsx_dispatch_init(&g.rsx, &sink);
    g.decoded_textures_valid = 0;
    g.ready = 1;
    fprintf(stderr, "[rsx engine] register-file draw engine up (%ux%u)\n",
            g.width, g.height);
    /* RSX_GUEST_REBUILD=1: a tool run -- the guest pipeline list made again
     * through the current decompilers and backend, then the process ends. */
    { const char* rb = getenv("RSX_GUEST_REBUILD");
      if (rb && rb[0] == '1') { eng_guest_rebuild(eng_guest_dir(), 0); fflush(stdout); fflush(stderr); exit(0); } }
#if defined(ENG_ASYNC_BUILDS)
    { const char* list = getenv("RSX_GUEST_PREWARM");
      if (list && *list && eng_async_on()) eng_guest_rebuild(list, 1); }
#endif
    return 0;
}

static u32 s_blank_target;   /* rsx_draw_engine_present_blank's, until the shutdown */

void rsx_draw_engine_shutdown(void)
{
    if (!g.be) return;
    eng_pipe_stop();
    for (u32 i = 0; i < g.n_pipelines; i++)
        if (g.pipelines[i].pending) eng_pipe_poll(&g.pipelines[i], 0);
    eng_churn_report(1);
    s_churn_on = 0;
    s_tex_cache_limit = ENG_MAX_TEXTURES;
    if (g.ready && g.be->submit_and_wait)
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_SHUTDOWN);
    for (u32 i = 0; i < g.n_textures; i++) {
        if (g.textures[i].handle) g.be->texture_release(g.be->user, g.textures[i].handle);
        if (!s_guest_reader && eng_tex_watch_on()) {
            u32 ea = 0, span = 0;
            if (eng_tex_guest_range(&g.textures[i], &ea, &span))
                vm_watch_unarm(ea, span);
        }
    }
    for (u32 i = 0; i < g.n_pipelines; i++)
        if (g.pipelines[i].handle) g.be->pipeline_release(g.be->user, g.pipelines[i].handle);
    for (u32 i = 0; i < g.n_surfaces; i++)
        if (g.surfaces[i].handle) g.be->color_target_release(g.be->user, g.surfaces[i].handle);
    if (s_blank_target) g.be->color_target_release(g.be->user, s_blank_target);
    s_blank_target = 0;
    for (u32 i = 0; i < g.n_zdepths; i++)
        if (g.zdepths[i].handle) g.be->depth_target_release(g.be->user, g.zdepths[i].handle);
    if (s_vc) {
        for (u32 i = 0; i < ENG_VC_SLOTS; i++) if (s_vc[i].key) eng_vc_free(&s_vc[i]);
        free(s_vc_mem); s_vc_mem = NULL; s_vc = NULL; s_vc_count = 0; s_vc_bytes = 0;
    }
    if (g.ready && g.be->shutdown) g.be->shutdown(g.be->user);
    eng_vp_known_forget();
    rsx_fp_programs_forget();
    eng_set_free(&s_um_set);
    eng_set_free(&s_rs_set);
    memset(s_pipe_fast, 0, sizeof s_pipe_fast);
    s_targets_gen++;
    s_tex_gen++;
    s_vpi.valid = 0;
    s_progs.valid = 0;

    rsx_draw_engine_set_guest_memory(NULL, NULL);
    free(dc.refs); free(dc.cuts); free(dc.verts);
    rsx_vertex_remap_destroy(&dc.ref_remap);
    memset(&dc, 0, sizeof dc);
    free(g.tex_staging); free(g.fp_cb); free(g.indices);
    const rsx_draw_backend* be = g.be;
    memset(&g, 0, sizeof g);
    g.be = be;
}

void rsx_draw_engine_method(u32 method, u32 arg)
{
    if (!g.ready) return;
    /* The subchannel is a binding slot, not an engine selector, and a title
     * whose SPU-built command lists bind NV4097 elsewhere would otherwise
     * store its state in the wrong register bank.  Standard NV4097 methods
     * (< 0x2000) strip the subchannel with & 0x1FFC.  Driver methods
     * (0xE9xx, 0xEBxx) encode the subchannel bits as part of the address;
     * preserve them with the wider mask. */
    u32 m = (method >= 0xE000u) ? (method & 0xFFFCu) : (method & 0x1FFCu);
    if (m < 0x2000u && s_method_watch[m >> 2]) eng_method_watched(m, arg);
    if (m == 0x1FD8u && s_snap_stats > 0) { s_inval_n[arg < 4 ? arg : 0]++; s_inval_total++; }
    /* Recorded after the dispatch, behind the pages it read (rsx_capture.c),
     * and only when the capture was already running when it began. */
    const int cap = g_rsx_capture_on;
    /* A plain register: the store is all that is left to do. */
    if (m < 0x2000u && s_run_class[m >> 2] == ENG_RUN_STORE && !cap) { g.rsx.regs[m >> 2] = arg; return; }
    /* Occlusion-query methods in the draw trace: CLEAR_REPORT_VALUE (0x17C8),
     * GET_REPORT (0x1800), SET_ZPASS_PIXEL_COUNT_ENABLE (0x1D84). */
    /* Occlusion queries: CLEAR_REPORT_VALUE(ZPASS) opens a counter for the
     * draws that follow, GET_REPORT(ZPASS) closes it and asks the backend for
     * its total under that report index (rsx_draw_engine_query_result). The
     * title never sets ZPASS_PIXEL_COUNT_ENABLE and still expects counts, so
     * an open query counts regardless. A query whose draws never reached the
     * backend -- dropped, not drawn -- reports "visible": a bug of ours must
     * not hide the object. */
    if (m == 0x17C8u && arg == 1u && g.be->query_begin) {
        g.q_cur = g.be->query_begin(g.be->user);
        g.q_attempts = g.q_draws = 0;
    } else if (m == 0x1800u && (arg >> 24) == 1u && g.q_cur) {
        const u32 index = (arg & 0xFFFFFFu) / 16u;
        if (g.q_draws && g.q_draws >= g.q_attempts) { g.be->query_report(g.be->user, g.q_cur, index); g.q_unflushed++; }
        else rsx_draw_engine_query_result(index, 0xFFFFu);
        g.q_cur = 0;
        if (g.be->query_set) g.be->query_set(g.be->user, 0);
    } else if (m == 0x1D70u && g.q_unflushed && g.be->submit_and_wait) {
        /* BACK_END_WRITE_SEMAPHORE_RELEASE after occlusion queries: the title
         * reads a fence the GPU writes once it is past the query block, then
         * trusts the report values. The walker writes the fence as soon as it
         * reaches it, long before the counts come back, so Drakengard 3 read
         * last frame's values -- another object's, since report indices are a
         * per-frame pool -- and culled whatever drew a 0: characters and props
         * flickered out for single frames. Finish the GPU work up to here and
         * deliver the counts before the fence lands. RSX_QUERY_NOSYNC=1 off. */
        if (g_rsx_query_nosync < 0) g_rsx_query_nosync = getenv("RSX_QUERY_NOSYNC") ? 1 : 0;
        if (!g_rsx_query_nosync) {
            /* RSX_QUERY_ASYNC: the counts, the copies of them queued before
             * this fence (gcm_report_copies_take) and then this label land
             * from the backend once the GPU is past the queries; the walker
             * goes on. The walker's target says no -- and the wait stays --
             * for a main-memory semaphore or reports written by DMA into the
             * title's own memory. */
            eng_fence* f = NULL;
            if (eng_query_async() && g.be->submit_fenced && g_rsx_qfence.target && g_rsx_qfence.land &&
                (f = (eng_fence*)malloc(sizeof *f)) != NULL && g_rsx_qfence.target(arg, &f->ea, &f->val)) {
                eng_fence_drain();                      /* one held at a time: in order */
                f->copies = g_rsx_qfence.copies_take ? g_rsx_qfence.copies_take() : NULL;
                g_rsx_qfence.drain = eng_fence_drain;
                pj_lock(&s_fence_mu);
                __atomic_add_fetch(&g_rsx_qfence.pending, 1, __ATOMIC_ACQ_REL);
                pj_unlock(&s_fence_mu);
                g_rsx_qfence.label_skip = 1;
                g.be->submit_fenced(g.be->user, eng_fence_land, f);
            } else {
                free(f);
                g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_QUERY_FENCE);
            }
        }
        g.q_unflushed = 0;
    }
    if ((m == 0x17C8u || m == 0x1800u || m == 0x1D84u) && s_dtrace_frame >= 0 &&
        (long)g.frames >= s_dtrace_frame && (long)g.frames < s_dtrace_frame + 4)
        fprintf(stderr, "[draw-trace] f%u QUERY %s 0x%08X\n", g.frames,
                m == 0x17C8u ? "CLEAR_REPORT_VALUE" : m == 0x1800u ? "GET_REPORT" : "ZPASS_ENABLE", arg);
    rsx_dispatch_method(&g.rsx, m, arg);
    if (cap) rsx_capture_method(method, arg);
}

int rsx_draw_engine_store_view(u32** regs, const u8** klass)
{
    if (!g.ready || g_rsx_capture_on) return 0;
    *regs = g.rsx.regs;
    *klass = s_run_class;
    return 1;
}

void rsx_draw_engine_method_run(u32 method, u32 step, u32 count, const u8* be)
{
    if (!g.ready) return;
    /* Driver methods, a run that would leave the register bank, and a capture
     * (which records method by method, behind the pages it read). */
    const u32 idx0 = (method & 0x1FFCu) >> 2;
    if (method >= 0xE000u || g_rsx_capture_on || idx0 + (step ? count : 1u) > (0x2000u >> 2)) {
        for (u32 i = 0; i < count; i++) {
            u32 v; memcpy(&v, be + i * 4u, 4);
            rsx_draw_engine_method(method + i * step, ps3_bswap32(v));
        }
        return;
    }
    const u32 inc = step ? 1u : 0u;
    u32 idx = idx0;
    for (u32 i = 0; i < count;) {
        u32 v; memcpy(&v, be + i * 4u, 4);
        v = ps3_bswap32(v);
        switch (s_run_class[idx]) {
        case ENG_RUN_STORE:
            g.rsx.regs[idx] = v;
            break;
        case ENG_RUN_TEXTURE:
            if (g.rsx.regs[idx] != v) {
                g.decoded_textures_valid &= ~(1u << (idx >= (0x1A00u >> 2) ? (idx - (0x1A00u >> 2)) >> 3 : idx - (0x1840u >> 2)));
                g.rsx.regs[idx] = v;
            }
            break;
        case ENG_RUN_CONST:
        case ENG_RUN_PROGRAM: {
            const u32 room = (s_run_class[idx] == ENG_RUN_CONST ? 0x1F80u >> 2 : 0x0C00u >> 2) - idx;
            const u32 n = count - i < room ? count - i : room;
            if (inc && rsx_dispatch_upload_run(&g.rsx, idx << 2, n, be + i * 4u)) {
                i += n; idx += n;
                continue;
            }
            rsx_dispatch_method(&g.rsx, idx << 2, v);
            break;
        }
        case ENG_RUN_BATCH:
            rsx_dispatch_method(&g.rsx, idx << 2, v);
            break;
        default:
            rsx_draw_engine_method(idx << 2, v);
            break;
        }
        i++; idx += inc;
    }
}

int rsx_draw_engine_upload_window(u32 method, u32 count)
{
    if (!count) return 0;
    const u32 m = method & 0x1FFCu, end = m + count * 4u;
    return (m >= 0x1F00u && end <= 0x1F80u) || (m == 0x1EFCu && count >= 2u && end <= 0x1F80u) ||
           (m >= 0x0B80u && end <= 0x0C00u);
}

void rsx_draw_engine_upload_run(u32 method, u32 count, const u8* be)
{
    if (!g.ready) return;
    /* The capture records method by method, behind the pages it read. */
    if (!g_rsx_capture_on && rsx_dispatch_upload_run(&g.rsx, method & 0x1FFCu, count, be)) return;
    for (u32 i = 0; i < count; i++) {
        const u8* p = be + i * 4u;
        rsx_draw_engine_method(method + i * 4u,
                               ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3]);
    }
}

void cellGcm_set_report_value(u32 index, u32 value);   /* cellGcmSys.c */
void rsx_draw_engine_query_result(u32 report_index, u64 count)
{
    static int log = -1; if (log < 0) log = getenv("RSX_QUERY_LOG") ? 1 : 0;
    if (log) fprintf(stderr, "[query] f%u report %u = %llu\n", g.frames, report_index, (unsigned long long)count);
    cellGcm_set_report_value(report_index, count > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)count);
}

void rsx_draw_engine_set_display_buffer(u32 buffer_id, u32 location, u32 offset,
                                        u32 pitch, u32 width, u32 height)
{
    if (buffer_id >= 8) return;
    rsx_capture_display_buffer(buffer_id, location, offset, pitch, width, height);
    eng_display_buffer* d = &g.display_buffers[buffer_id];
    d->location = location;
    d->offset = offset;
    d->pitch = pitch;
    d->width = width;
    d->height = height;
    d->valid = width && height;
}

void rsx_draw_engine_sync_queries(void)
{
    eng_fence_drain();      /* counts a held query fence is bringing */
    if (!g.ready || !g.q_unflushed || !g.be->submit_and_wait) return;
    g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_QUERY_FENCE);
    g.q_unflushed = 0;
}

void rsx_draw_engine_flush(void)
{
    if (g.ready && g.be->submit_and_wait)
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
    eng_fence_drain();
}

void rsx_draw_engine_present(void)
{
    eng_fence_drain();
    /* A host that drives the flip itself gets whichever buffer the guest's
     * own last flip named, and display buffer 0 before there has been one:
     * a runner that both consumes 0xE944 and calls here would otherwise
     * re-present a double-buffered title's OTHER scanout. Presenting twice is
     * harmless either way -- the engine never clears the surface, so a second
     * present just blits the same image again. */
    if (!eng_host_present_allowed()) return;
    eng_present(g.last_flip_buffer);
}

void rsx_draw_engine_present_buffer(u32 buffer_id)
{
    eng_fence_drain();      /* a held label before the flip, as in the FIFO */
    if (!eng_host_present_allowed()) return;
    g.rsx.canvas_mark_at = 0;
    g.last_flip_buffer = buffer_id & 7u;
    eng_present(g.last_flip_buffer);
}

void rsx_draw_engine_present_last(void)
{
    if (!g.ready || !g.be || !g.be->present) return;
    eng_present_ex(g.last_flip_buffer, 1);
}

void rsx_draw_engine_present_blank(void)
{
    if (!g.ready || !g.be || !g.be->present || !g.be->color_target_create || !g.be->clear_color) return;
    if (!s_blank_target) {
        s_blank_target = g.be->color_target_create(g.be->user, RSX_BE_FMT_R8G8B8A8, 1280, 720, NULL, 0);
        if (!s_blank_target) return;
    }
    static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    g.be->clear_color(g.be->user, s_blank_target, black);
    g.be->present(g.be->user, s_blank_target);
    s_ft_restart = 1;
}

int rsx_draw_engine_fifo_flip(u32 buffer_id)
{
    eng_fence_drain();      /* a held label before the flip, as in the FIFO */
    extern void (*g_gcm_trace_hook)(u32 type, u32 a, u32 b);
    if (g_gcm_trace_hook) g_gcm_trace_hook(8, buffer_id, g.frames);
    if (!g.ready) return 0;
    g.rsx.canvas_mark_at = 0;
    g.last_flip_buffer = buffer_id & 7u;
    g.sink_flips++;
    rsx_capture_flip(buffer_id);
    s_present_src = "fifo";
    eng_present(g.last_flip_buffer);
    s_present_src = "host";
    return 1;
}

u32 rsx_draw_engine_guest_draws(void)
{
    return g.last_guest_draws;
}

u32 rsx_draw_engine_readback_center(void)
{
    if (!g.ready || !g.be->readback) return 0;
    const u32 slot = g.last_present_surface;
    if (slot >= g.n_surfaces) return 0;
    const eng_surface* s = &g.surfaces[slot];
    if (!s->handle || s->fmt != RSX_BE_FMT_R8G8B8A8 || !s->w || !s->h) return 0;
    u8 px[4] = { 0, 0, 0, 0 };
    g.be->readback(g.be->user, s->handle, s->w / 2u, s->h / 2u, 1, 1, px, 4);
    /* Decoded rows are R,G,B,A; the guest's own clear colour is A8R8G8B8, and
     * a host comparing the two wants them in the same order. */
    return ((u32)px[3] << 24) | ((u32)px[0] << 16) |
           ((u32)px[1] << 8)  |  (u32)px[2];
}

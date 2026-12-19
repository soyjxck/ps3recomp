/* ps3recomp - Vulkan backend: "two sizes" and the temporal upscalers.
 * Included by rsx_vulkan_encode.inc (one translation unit).
 *
 * RSX_UPSCALE=taa ("Built-in") or fsr3 ("FSR") with RSX_UPSCALE_QUALITY, as
 * the Direct3D 12 engine reads them (rsx_d3d12_engine.c, "two sizes" and
 * "temporal"), done the Metal port's way (rsx_metal_backend.m, "two sizes,
 * and MetalFX's temporal upscaler"). RSX_SCALE stays the frame's size
 * (s_out_scale) and every target is made at s_scale = RSX_SCALE x the
 * scene's fraction (RSX_UPSCALE_QUALITY; quality, 1/1.5, when unset). A
 * display buffer -- a surface that has been presented -- then has a second
 * image, `out` (EngObj.out), at the frame's size: an object of its own
 * (EngObj.is_out) whose guest size is the buffer's, so the draws into it take
 * the frame's scale. The buffer's first draw of a frame with every colour
 * channel enabled that tests no depth or stencil moves its draws to `out`
 * until its present. (A draw tested against a depth target is a pass of the
 * scene and stays: in Drakengard 3's foggy stages each character's shadow is
 * projected into the buffer through a stencil-tested volume with every
 * channel enabled.) When that draw is the composite -- unblended, reading
 * another colour target of the buffer's size -- it is drawn at the scene's
 * size as before, and the upscaler makes `out` from it: from the scene drawn
 * with a sub-pixel offset that changes every frame (g_rsx_jitter, which the
 * draw engine adds to the draws of the title's view), its depth (copied
 * before the title clears it between its world and its foreground, and at
 * the composite) and each pixel's motion -- the camera's, from that depth and
 * the view of this frame and the last (rsx_view_frame), and a surface's own
 * where it was drawn again with last frame's constants ("object motion"
 * below). The title's interface is then drawn into `out` at the frame's
 * size. Otherwise (a menu, a movie) the frame moves to `out` with the
 * scene-sized image enlarged into it if a draw had covered it, and the
 * composite enlarges the scene by its own reads.
 *
 * All of it is decided as the records are made, as on Metal, so the encoder
 * thread stays on: a draw's target and the textures it reads are rewritten
 * there, and the records of their own -- the depth kept (an
 * ENG_REC_DEPTH_RESOLVE into s_up_z_obj), the scene carried into `out`
 * (ENG_REC_RES_TO_OUT), the upscale (ENG_REC_UPSCALE) -- go into the stream
 * where they happen. Every image they use is made here as well; the encoder
 * only runs them. Not with HDR (RSX_HDR wins) nor MSAA.
 *
 * The upscalers: taa, the engine's own accumulation (rsx_temporal_passes.h's
 * ps_taa and ps_taa_out, the Direct3D 12 engine's "Built-in", the same
 * shaders through glslang); fsr3, AMD's FSR 3.1 compiled in
 * (rsx_vulkan_fsr3.cpp, third_party/fidelityfx_vk), taa where it is not built
 * or fails. xess and dlss (Windows' Direct3D 12 libraries) mean fsr3 here;
 * fsr (FSR 1.0) is the Direct3D 12 engine's alone and means off. The mip
 * bias of the scene's own textures goes with them (eng_mip_bias).
 *
 * Switches as on Direct3D 12: RSX_TAA_SHARPNESS (0..1, 0.5),
 * RSX_UPSCALE_SHARPNESS (FSR's own, 0..1, 0.3), RSX_MIP_BIAS=<n>,
 * RSX_JITTER=0, RSX_UP_JITTER_SIGN=<x>,<y>, RSX_TEMPORAL_LOG=<present>,
 * RSX_TEMPORAL_SHOW=motion, RSX_OBJECT_MOTION=0|1 (on, but off on a games
 * console), RSX_OBJECT_MOTION_MAX=<pipelines> (256; 64 on a console).
 * FSR's own (rsx_vulkan_fsr3.cpp, rsx_vulkan_encode.inc): RSX_FSR3_DEBUG=1
 * (the SDK's checks of its inputs, in the log), RSX_FSR3_VIEW=1 (its debug
 * view), RSX_FSR3_WAVE=0|1 (the pyramids' quad operations), RSX_FSR3_FP16=0. */

#include "rsx_temporal_passes.h"

static int eng_up_fsr3_failed;             /* FSR could not run: the accumulation from the next frame */
static int s_up_fsr3_used;                 /* FSR 3.1's context is up (it holds the SDK's images) */
static void eng_up_release_objects(void);  /* below */
typedef struct EngUpInfo EngUpInfo;
static int  eng_sgsr2_pipelines(VkFormat hist_fmt);
static int  eng_sgsr2_info_fill(EngUpInfo* u, const double m[16], const double ml[16],
                                const double inv[16], const double unxf[16],
                                const double rexf[16], int have_last);
static int  eng_up_sgsr2(const EngRecord* r, const EngUpInfo* u);
static void eng_sgsr2_release_objects(void);
static void eng_sgsr2_release_device(void);
static u64  eng_sgsr2_memory_bytes(void);

/* ---- the passes ------------------------------------------------------------------
 * kTemporalHLSL's entries as fragment shaders of the engine's binding plan:
 * the entry named main, its two samplers the one linear sampler at s0 (a
 * helper set has one sampler for all its units), its constants at b1, the
 * fragment stage's buffer, filled per pass (eng_up_constants). */
static VkShaderModule s_up_ps_motion, s_up_ps_taa, s_up_ps_taa_out, s_up_ps_in, s_up_ps_show;
static VkPipeline s_motion_pso, s_taa_pso, s_taa_out_pso, s_up_in_pso, s_show_pso;
static int s_up_passes;                    /* 0 not tried, 1 made, -1 failed */
static int s_up_show = -1;                 /* RSX_TEMPORAL_SHOW=motion */

/* `src` with each `from` replaced by `to`; malloc'd. */
static char* eng_text_replace(const char* src, const char* from, const char* to)
{
    const size_t fl = strlen(from), tl = strlen(to);
    size_t n = 0;
    for (const char* q = src; (q = strstr(q, from)) != NULL; q += fl) n++;
    char* out = (char*)malloc(strlen(src) + n * (tl > fl ? tl - fl : 0) + 1);
    if (!out) return NULL;
    char* d = out;
    for (const char* q = src;;) {
        const char* hit = strstr(q, from);
        if (!hit) { strcpy(d, q); break; }
        memcpy(d, q, (size_t)(hit - q)); d += hit - q;
        memcpy(d, to, tl); d += tl;
        q = hit + fl;
    }
    return out;
}
static VkShaderModule eng_up_module(const char* entry, const char* what)
{
    static const char* const edits[][2] = {
        { "SamplerState pt : register(s0);", "#define pt lin" },
        { "register(s1)", "register(s0)" },
        { "register(b0)", "register(b1)" },
    };
    char* t = eng_text_replace(kTemporalHLSL, edits[0][0], edits[0][1]);
    for (u32 k = 1; t && k < sizeof edits / sizeof edits[0]; k++) {
        char* n = eng_text_replace(t, edits[k][0], edits[k][1]);
        free(t); t = n;
    }
    /* "float4 ps_taa(" -> "float4 main(": the type kept */
    const char* sp = strchr(entry, ' ');
    char main_sig[32];
    if (!sp || (size_t)(sp - entry) > 16) { free(t); return VK_NULL_HANDLE; }
    snprintf(main_sig, sizeof main_sig, "%.*s main(", (int)(sp - entry), entry);
    char* m = t ? eng_text_replace(t, entry, main_sig) : NULL;
    free(t);
    if (!m) return VK_NULL_HANDLE;
    const VkShaderModule mod = eng_module(m, RSX_SPV_STAGE_FRAGMENT, what);
    free(m);
    return mod;
}
/* Made once, on the walker, as the upscaler is first wanted (or at start). */
static int eng_up_passes_ready(void)
{
    if (!s_up_passes) {
        s_up_passes = -1;
        if (!s_helper_vs) return 0;
        s_up_ps_motion  = eng_up_module("float2 ps_motion(", "temporal motion");
        s_up_ps_taa     = eng_up_module("float4 ps_taa(", "temporal accumulation");
        s_up_ps_taa_out = eng_up_module("float4 ps_taa_out(", "temporal output");
        s_up_ps_in      = eng_up_module("float4 ps_up_in(", "upscaler input");
        s_up_ps_show    = eng_up_module("float4 ps_motion_show(", "motion shown");
        s_motion_pso  = s_up_ps_motion ? eng_helper_pso(s_up_ps_motion, VK_FORMAT_R16G16_SFLOAT) : VK_NULL_HANDLE;
        s_taa_pso     = s_up_ps_taa ? eng_helper_pso(s_up_ps_taa, VK_FORMAT_R16G16B16A16_SFLOAT) : VK_NULL_HANDLE;
        s_taa_out_pso = s_up_ps_taa_out ? eng_helper_pso(s_up_ps_taa_out, VK_FORMAT_R8G8B8A8_UNORM) : VK_NULL_HANDLE;
        s_up_in_pso   = s_up_ps_in ? eng_helper_pso(s_up_ps_in, VK_FORMAT_R16G16B16A16_SFLOAT) : VK_NULL_HANDLE;
        s_show_pso    = s_up_ps_show ? eng_helper_pso(s_up_ps_show, VK_FORMAT_R8G8B8A8_UNORM) : VK_NULL_HANDLE;
        if (!s_motion_pso || !s_taa_pso || !s_taa_out_pso) {
            fprintf(stderr, "[rsx engine/vulkan] the temporal upscaler's passes did not build: the scene is enlarged plainly\n");
            return 0;
        }
        if (s_up_show < 0) { const char* e = getenv("RSX_TEMPORAL_SHOW"); s_up_show = e && !strcmp(e, "motion"); }
        s_up_passes = 1;
    }
    if (s_up_passes <= 0) return 0;
    if (s_up_mode == RSX_UPSCALE_SGSR2) return eng_sgsr2_pipelines(VK_FORMAT_R8G8B8A8_UNORM);
    return 1;
}

/* The passes' constants: ENG_UP_AREAS areas of 256 bytes a frame slot, read
 * through the fragment buffer's whole range (ENG_CB_UP in a set's key). */
#define ENG_UP_AREAS 8u
static MemAlloc s_up_cb_mem; static u32 s_up_cb_used;   /* (s_up_cb: rsx_vulkan_encode.inc, beside ENG_CB_UP) */
static u32 eng_up_constants(const float* k, u32 n)
{
    u8* base = s_up_cb ? mem_ptr(&s_up_cb_mem) : NULL;
    if (!base || s_up_cb_used >= ENG_UP_AREAS) return ~0u;
    const u32 off = (s_slot * ENG_UP_AREAS + s_up_cb_used++) * 256u;   /* this slot's: its last submit has run */
    float* dst = (float*)(base + off);
    memset(dst, 0, 256);
    memcpy(dst, k, (n < 64 ? n : 64) * sizeof(float));
    return off;
}

/* A fullscreen pass of the upscaler: `tex` (engine objects, 0 for none) at
 * t0..t(n-1), the constants at b1, into the whole of `dst`. Encode time. */
static int eng_up_pass(VkPipeline pso, u32 dst_h, const u32* tex, u32 n, const float* k, u32 nk)
{
    EngObj* d = eng_obj(dst_h);
    if (!pso || !d || !d->img || n > 4) return 0;
    const EngObj* t[4] = { NULL, NULL, NULL, NULL };
    for (u32 u = 0; u < n; u++) t[u] = tex[u] ? eng_owner(tex[u]) : NULL;
    u32 off = 0;
    if (nk && (off = eng_up_constants(k, nk)) == ~0u) return 0;
    render_end();
    for (u32 u = 0; u < n; u++) if (t[u]) obj_layout((EngObj*)t[u], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    obj_layout(d, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    render_begin(&dst_h, 1, 0, d->w, d->h, 0, 0);
    st_pipeline(pso);
    VkViewport vp = { 0.0f, (float)d->h, (float)d->w, -(float)d->h, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { d->w, d->h } };
    st_viewport(&vp, &sc, 0);
    st_eds_default();
    st_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    const int ok = eng_helper_set_n(t, n, ENG_SMP_LINEAR, nk ? ENG_CB_UP : 0u, off);
    if (ok) vkCmdDraw(s_cmd, 3, 1, 0, 0);
    render_end();
    return ok;
}

/* ---- the targets ------------------------------------------------------------------ */

/* The upscaler's own images, made on the walker as the records are: the kept
 * depth (R32F, the scene's size), the motion (RG16F, the scene's size), the
 * accumulation's two results (RGBA16F, the frame's size), FSR's input
 * (RGBA16F, the scene's) and output (RGBA16F with storage, the frame's), and
 * the surfaces' own motion (RGBA32F, the scene's). Objects without a guest
 * size, so eng_rescale leaves them alone; made again here when a size
 * changes; zeroed in the next list. */
#ifdef ENG_VK_FG
static u32 s_fg_scene, s_fg_output, s_fg_surface;
static int s_fg_pair, s_fg_original, s_fg_consumed;
static double s_fg_period, s_fg_last;
#endif
static u32 s_up_z_obj, s_mv_obj, s_hist_obj[2], s_up_in_obj, s_up_out_obj, s_om_obj;
static u32 eng_up_target(u32* slot, VkFormat fmt, u32 w, u32 h, int storage)
{
    EngObj* o = eng_obj(*slot);
    if (o && !o->retired && o->img && o->w == w && o->h == h && o->fmt == fmt) return *slot;
    if (o) eng_obj_release(NULL, *slot);
    *slot = 0;
    const VkImageUsageFlags use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                  (storage ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    const u32 h2 = eng_image(OBJ_COLOR, fmt, w, h, 1, 1, use);
    if (!h2) return 0;
    o = &s_obj[h2 - 1];
    o->gw = o->gh = 0;
    o->view = make_view(o->img, fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
    o->att = storage ? VK_NULL_HANDLE : make_view(o->img, fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
    eng_clear_new(h2);
    *slot = h2;
    return h2;
}
/* What a frame's upscaling costs in the GPU's memory, for the log. */
static void eng_up_log_memory(void)
{
    const u32 objs[7] = { s_up_z_obj, s_mv_obj, s_hist_obj[0], s_hist_obj[1], s_up_in_obj, s_up_out_obj, s_om_obj };
    u64 bytes = eng_sgsr2_memory_bytes();
    for (u32 i = 0; i < 7; i++) { const EngObj* o = eng_obj(objs[i]); if (o) bytes += (u64)o->w * o->h * eng_bpp(o->fmt); }
    static u64 said;
    if (bytes != said) {
        said = bytes;
        fprintf(stderr, "[rsx engine/vulkan] temporal upscaling: %.1f MiB of the upscaler's own images (and a frame-size "
                        "image per display buffer)\n", (double)bytes / 1048576.0);
    }
}

/* ---- two sizes: record time ---------------------------------------------------------- */

/* The scene's depth target: the one the draws of the title's view that write
 * depth use, and how many did since it last changed or was cleared; how many
 * had gone into the copy kept this frame. A title may clear it between its
 * world and its foreground (Unreal Engine 3 does): the copy the most draws
 * went into is the scene's. */
static u32 s_zscene, s_zdraws, s_zkept;
static u32 s_present_no;                   /* presents so far */
static u32 s_read_epoch, s_read_epoch_seen;   /* moves whenever what a display buffer's reads mean may have changed */
/* The offset of the frame being recorded, in scene pixels (x right, y down:
 * the picture moved by that much); Halton(2, 3) as long as FSR would ask:
 * 8 x (frame / scene)^2 phases. */
static float s_jit_px[2];
static u32 s_jit_index;
/* The last upscaled frame's view, and its present number + 1 (0: none). */
static double s_view_last[16], s_xf_last[8];
static u32 s_view_last_frame;
static int s_hist_at; static u32 s_hist_frame;   /* the accumulation's last result, and its present + 1 */
static u32 s_om_frame;                           /* the surfaces' own motion: the present + 1 it was cleared for */
static u64 s_up_time;                            /* the last upscale's time (eng_now_us), for FSR */
/* An upscale's numbers, made at record time for its encode. */
struct EngUpInfo {
    int mode;                  /* RSX_UPSCALE_TAA, _SGSR2, or _FSR3 */
    float k[12];               /* the motion matrix's rows for x, y, w */
    float jit[2], jit_uv[2];   /* the offset in scene pixels and in UV */
    u32 rw, rh, ow, oh;
    u32 ax0, ay0, ax1, ay1;    /* active composite scissor bounds (inclusive, scene pixels) */
    int reset;                 /* no frame before it to go on from */
    float fov_y, z_near, z_far, dt_ms;
    u32 zkeep, mv, own;        /* the kept depth, the motion, the surfaces' own motion (0: none) */
    u32 hist_prev, hist_next;  /* the accumulation's (taa, sgsr2) */
    u32 up_in, up_out;         /* FSR's */
    float sgsr2_k[36];         /* SGSR2's 144-byte cbuffer */
};
#define ENG_UP_INFOS 16u
static EngUpInfo s_up_info[ENG_UP_INFOS];
static u32 s_up_next;

static u32 out_dim(u32 v) { u32 r = (u32)((float)v * s_out_scale + 0.5f); return v && !r ? 1u : r; }

static float eng_halton(u32 i, u32 base)
{
    float f = 1.0f, r = 0.0f;
    while (i) { f /= (float)base; r += f * (float)(i % base); i /= base; }
    return r;
}
/* The next frame's offset: after each present. */
static void eng_jitter_next(void)
{
    if (!s_split || s_up_mode < RSX_UPSCALE_TAA) {
        s_jit_px[0] = s_jit_px[1] = 0.0f;
        g_rsx_jitter[0] = g_rsx_jitter[1] = 0.0f;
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

static u64 eng_now_us(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (u64)ts.tv_sec * 1000000u + (u64)(ts.tv_nsec / 1000);
}

/* This frame's upscale (an EngUpInfo), from the view recorded so far: the
 * matrix that takes (u, v, depth, 1) of this frame -- its offset taken out --
 * to the title's clip space, the world, the last frame's clip space and its
 * host clip position, as the Direct3D 12 engine's eng_temporal_inputs makes
 * it, with the view's own numbers for FSR; and the images it uses. -1 when
 * the frame has no view or no depth: there is nothing to accumulate with. */
static int eng_up_info_make(u32 dh, const u32 sc[4])
{
    EngObj* d = eng_obj(dh);
    EngObj* o = d ? eng_obj(d->out) : NULL;
    if (!d || !o) return -1;
    const u32 rw = d->w, rh = d->h, ow = o->w, oh = o->h;
    if (rw != sc_dim(s_width) || rh != sc_dim(s_height)) return -1;   /* (the scene's depth is that size) */
    if (!(s_zkept || (s_zscene && s_zdraws > s_zkept))) return -1;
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
    const int have_last = s_view_last_frame && s_view_last_frame == s_present_no;   /* the frame before this one */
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
    if (!eng_m4_inverse(m, inv)) return -1;
    eng_m4_mul(unxf, uvd, a);
    eng_m4_mul(inv, a, a);
    eng_m4_mul(ml, a, a);
    eng_m4_mul(rexf, a, a);
    /* the images */
    const int fsr = s_up_mode == RSX_UPSCALE_FSR3 && !eng_up_fsr3_failed;
    const int sgsr2 = s_up_mode == RSX_UPSCALE_SGSR2;
    const u32 zk = eng_up_target(&s_up_z_obj, VK_FORMAT_R32_SFLOAT, rw, rh, 0);
    if (!zk) return -1;
    EngUpInfo tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.mode = fsr ? RSX_UPSCALE_FSR3 : sgsr2 ? RSX_UPSCALE_SGSR2 : RSX_UPSCALE_TAA;
    tmp.jit[0] = s_jit_px[0]; tmp.jit[1] = s_jit_px[1];
    tmp.jit_uv[0] = s_jit_px[0] / (float)rw; tmp.jit_uv[1] = s_jit_px[1] / (float)rh;
    tmp.rw = rw; tmp.rh = rh; tmp.ow = ow; tmp.oh = oh;
    {
        u32 ax0 = 0, ay0 = 0, ax1 = rw - 1u, ay1 = rh - 1u;
        if (sc && sc[2] && sc[3]) {
            int sx0 = (int)ceilf((float)sc[0] * s_scale - 0.5f);
            int sy0 = (int)ceilf((float)sc[1] * s_scale - 0.5f);
            int sx1 = (int)floorf((float)(sc[0] + sc[2]) * s_scale - 0.5f);
            int sy1 = (int)floorf((float)(sc[1] + sc[3]) * s_scale - 0.5f);
            if (sx0 < 0) sx0 = 0;
            if (sy0 < 0) sy0 = 0;
            if (sx1 >= (int)rw) sx1 = (int)rw - 1;
            if (sy1 >= (int)rh) sy1 = (int)rh - 1;
            if (sx0 < sx1 && sy0 < sy1) {
                ax0 = (u32)sx0; ay0 = (u32)sy0;
                ax1 = (u32)sx1; ay1 = (u32)sy1;
            }
        }
        float mrect[4];
        const double ca = rsx_present_content_aspect();
        const double fa = (double)rw / (double)rh;
        if (rsx_present_movie_picture(mrect)) {
            int px0 = (int)(mrect[0] * (float)rw + 0.5f);
            int py0 = (int)(mrect[1] * (float)rh + 0.5f);
            int px1 = (int)((mrect[0] + mrect[2]) * (float)rw + 0.5f) - 1;
            int py1 = (int)((mrect[1] + mrect[3]) * (float)rh + 0.5f) - 1;
            if (px0 < 0) px0 = 0;
            if (py0 < 0) py0 = 0;
            if (px1 >= (int)rw) px1 = (int)rw - 1;
            if (py1 >= (int)rh) py1 = (int)rh - 1;
            if (px0 < px1 && py0 < py1) {
                if ((u32)px0 > ax0) ax0 = (u32)px0;
                if ((u32)py0 > ay0) ay0 = (u32)py0;
                if ((u32)px1 < ax1) ax1 = (u32)px1;
                if ((u32)py1 < ay1) ay1 = (u32)py1;
                if (ax0 >= ax1 || ay0 >= ay1) {
                    ax0 = (u32)px0; ay0 = (u32)py0;
                    ax1 = (u32)px1; ay1 = (u32)py1;
                }
            }
        } else if (ca > 0.0 && fabs(ca - 16.0 / 9.0) > 1e-3 && (ca / fa <= 0.99 || ca / fa >= 1.01)) {
            double pic[4];
            if ((double)rw > (double)rh * ca) { pic[2] = (double)rh * ca; pic[3] = (double)rh; }
            else { pic[2] = (double)rw; pic[3] = (double)rw / ca; }
            pic[0] = ((double)rw - pic[2]) * 0.5;
            pic[1] = ((double)rh - pic[3]) * 0.5;
            int px0 = pic[0] > 1e-3 ? (int)ceil(pic[0] + 1e-3) : 0;
            int py0 = pic[1] > 1e-3 ? (int)ceil(pic[1] + 1e-3) : 0;
            int px1 = pic[0] + pic[2] < (double)rw - 1e-3 ? (int)floor(pic[0] + pic[2] - 1e-3) - 1 : (int)rw - 1;
            int py1 = pic[1] + pic[3] < (double)rh - 1e-3 ? (int)floor(pic[1] + pic[3] - 1e-3) - 1 : (int)rh - 1;
            if (px0 < 0) px0 = 0;
            if (py0 < 0) py0 = 0;
            if (px1 >= (int)rw) px1 = (int)rw - 1;
            if (py1 >= (int)rh) py1 = (int)rh - 1;
            if (px0 < px1 && py0 < py1) {
                if ((u32)px0 > ax0) ax0 = (u32)px0;
                if ((u32)py0 > ay0) ay0 = (u32)py0;
                if ((u32)px1 < ax1) ax1 = (u32)px1;
                if ((u32)py1 < ay1) ay1 = (u32)py1;
                if (ax0 >= ax1 || ay0 >= ay1) {
                    ax0 = (u32)px0; ay0 = (u32)py0;
                    ax1 = (u32)px1; ay1 = (u32)py1;
                }
            }
        }
        tmp.ax0 = ax0; tmp.ay0 = ay0; tmp.ax1 = ax1; tmp.ay1 = ay1;
    }
    tmp.reset = !have_last;
    tmp.zkeep = zk;
    /* each surface's own motion, where this frame drew any (and none carried over a cut) */
    { const EngObj* om = eng_obj(s_om_obj);
      tmp.own = om && s_om_frame == s_present_no + 1u && om->w == rw && om->h == rh && have_last ? s_om_obj : 0; }
    if (sgsr2) {
        if (!eng_sgsr2_info_fill(&tmp, m, ml, inv, unxf, rexf, have_last)) return -1;
    } else {
        const u32 mv = eng_up_target(&s_mv_obj, VK_FORMAT_R16G16_SFLOAT, rw, rh, 0);
        u32 hp = 0, hn = 0, ui = 0, uo = 0;
        if (fsr) {
            ui = eng_up_target(&s_up_in_obj, VK_FORMAT_R16G16B16A16_SFLOAT, rw, rh, 0);
            uo = eng_up_target(&s_up_out_obj, VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh, 1);
#ifdef ENG_VK_FG
            if (s_vk_fg) {
                eng_up_target(&s_fg_scene, VK_FORMAT_R8G8B8A8_UNORM, ow, oh, 0);
                eng_up_target(&s_fg_output, VK_FORMAT_R8G8B8A8_UNORM, ow, oh, 1);
            }
#endif
        } else {
            hp = eng_up_target(&s_hist_obj[s_hist_at], VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh, 0);
            hn = eng_up_target(&s_hist_obj[!s_hist_at], VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh, 0);
        }
        if (!mv || (fsr ? !ui || !uo : !hp || !hn)) return -1;
        for (int j = 0; j < 4; j++) { tmp.k[j] = (float)a[j]; tmp.k[4 + j] = (float)a[4 + j]; tmp.k[8 + j] = (float)a[12 + j]; }
        tmp.mv = mv;
        if (fsr) { tmp.up_in = ui; tmp.up_out = uo; }
        else {
            tmp.hist_prev = hp; tmp.hist_next = hn;
            if (!(s_hist_frame && s_hist_frame == s_present_no)) tmp.reset = 1;   /* (no result of the frame before) */
            s_hist_at = !s_hist_at;
            s_hist_frame = s_present_no + 1u;
        }
    }
    const u32 id = s_up_next++ % ENG_UP_INFOS;
    EngUpInfo* u = &s_up_info[id];
    *u = tmp;
    /* The view's own numbers, for FSR: a perspective matrix's rows for y and
     * w are the view's up and forward axes, the first scaled by cot(fov / 2);
     * near and far, the centre of the screen at depth 0 and 1 taken back. */
    {
        const double ry = sqrt(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
        const double rwl = sqrt(m[12] * m[12] + m[13] * m[13] + m[14] * m[14]);
        if (ry > 0.0 && rwl > 0.0) {
            u->fov_y = (float)(2.0 * atan(rwl / ry));
            double un[16];
            eng_m4_mul(inv, unxf, un);
            for (int e = 0; e < 2; e++) {
                const double dz = e ? 1.0 : 0.0;
                double pw[4];
                for (int i = 0; i < 4; i++) pw[i] = un[i * 4 + 2] * dz + un[i * 4 + 3];
                double dist = 0.0;
                if (fabs(pw[3]) > 1e-30) {
                    for (int i = 0; i < 3; i++) dist += m[12 + i] * pw[i] / pw[3];
                    dist = (dist + m[15]) / rwl;
                }
                if (e) u->z_far = dist > 0.0 && dist < 1e9 ? (float)dist : 1e9f;
                else   u->z_near = dist > 0.0 ? (float)dist : 0.0f;
            }
        }
    }
    { const u64 now = eng_now_us();
      u->dt_ms = s_up_time ? (float)((double)(now - s_up_time) / 1000.0) : 16.7f;
      if (u->dt_ms > 200.0f) u->dt_ms = 200.0f;
      s_up_time = now; }
    memcpy(s_view_last, m, sizeof s_view_last);
    memcpy(s_xf_last, xf, sizeof s_xf_last);
    s_view_last_frame = s_present_no + 1u;
    { static int lg = -1; static u32 from;   /* RSX_TEMPORAL_LOG=<present>: 40 frames' numbers from that one */
      if (lg < 0) { const char* e = getenv("RSX_TEMPORAL_LOG"); lg = e ? 40 : 0; from = e ? (u32)atoi(e) : 0; }
      if (lg > 0 && s_present_no >= from && lg--)
          fprintf(stderr, "[temporal] present %u: %s, scene %ux%u -> %ux%u, offset %.3f %.3f, reset %d, own motion %d, "
                          "fov %.3f, near %.4g, far %.4g, motion rows x (%.4g %.4g %.4g %.4g) y (%.4g %.4g %.4g %.4g) "
                          "w (%.4g %.4g %.4g %.4g)\n",
                  s_present_no, fsr ? "FSR 3.1" : sgsr2 ? "SGSR2" : "accumulation",
                  rw, rh, ow, oh, (double)u->jit[0], (double)u->jit[1],
                  u->reset, u->own != 0, (double)u->fov_y, (double)u->z_near, (double)u->z_far,
                  a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[12], a[13], a[14], a[15]); }
    eng_up_log_memory();
    return (int)id;
}

/* A display buffer's frame-size image (see the top): made at its first use,
 * at the frame's size, with the buffer's format; zeroed in the next list. */
static u32 eng_out_ready(u32 dh)
{
    EngObj* d = eng_obj(dh);
    if (!d) return 0;
    if (d->out && eng_obj(d->out)) return d->out;
    const u32 gw = d->gw, gh = d->gh;
    if (!gw || !gh || !d->img) return 0;
    const u32 w = out_dim(gw), h = out_dim(gh);
    const VkFormat fmt = d->fmt;
    const u32 oh = eng_image(OBJ_COLOR, fmt, w, h, 1, 1,
                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                             VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (!oh) return 0;
    EngObj* o = &s_obj[oh - 1];
    o->gw = gw; o->gh = gh; o->is_out = 1;
    o->view = make_view(o->img, fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
    o->att = make_view(o->img, fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, k_identity);
    eng_clear_new(oh);
    d = eng_obj(dh);
    d->out = oh;
    d->out_cur = 0;
    fprintf(stderr, "[rsx engine/vulkan] display buffer %ux%u: the frame at %ux%u, the scene at %ux%u\n",
            gw, gh, w, h, d->w, d->h);
    return oh;
}

/* Whether a read of this display buffer means its frame-size image now: after
 * this frame's draws moved to it, or while nothing has touched the
 * scene-sized one since the last present. */
static int eng_reads_out(const EngObj* d)
{
    return d->out && (d->out_draw || (d->out_cur && !d->res_fresh));
}
/* A texture a draw reads: a display buffer, or a view of one, whose frame is
 * in its frame-size image reads that image (the same view of it). */
static u32 eng_read_handle(u32 h)
{
    EngObj* o = eng_obj(h);
    if (!o) return h;
    if (o->kind == OBJ_COLOR) return o->disp && eng_reads_out(o) ? o->out : h;
    if (o->kind != OBJ_VIEW) return h;
    const EngObj* s = eng_obj(o->alias);
    if (!s || !s->disp || !eng_reads_out(s)) return h;
    if (o->view_out && eng_obj(o->view_out)) return o->view_out;
    for (u32 i = 0; i < s_view_count; i++)
        if (s_view[i].view == h) {
            const u32 v = eng_surface_view(NULL, s->out, s_view[i].remap, s_view[i].format);
            if (!v) return h;
            o = eng_obj(h);
            o->view_out = v;
            return v;
        }
    return h;
}
/* The surface a texture handle shows: itself, or a view's. */
static u32 eng_surface_of(u32 h)
{
    const EngObj* o = eng_obj(h);
    if (!o) return 0;
    return o->kind == OBJ_VIEW ? o->alias : h;
}

/* A record of its own, just before the last one (which is not fed to the
 * encoder yet); NULL with no room. */
static EngRecord* eng_rec_before_last(void)
{
    if (!s_rec_count || s_rec_count >= ENG_MAX_RECORDS) return NULL;
    s_rec[s_rec_count] = s_rec[s_rec_count - 1];
    EngRecord* r = &s_rec[s_rec_count - 1];
    s_rec_count++;
    memset(r, 0, sizeof *r);
    return r;
}
/* The scene's depth kept, as it stands, if more of the view went into it than
 * into the copy so far: a record ahead of the last one. */
static void eng_depth_keep_before_last(void)
{
    if (!s_split || s_up_mode < RSX_UPSCALE_TAA || !s_zscene || s_zdraws <= s_zkept || !s_depth_pso) return;
    const EngObj* z = eng_obj(s_zscene);
    const u32 rw = sc_dim(s_width), rh = sc_dim(s_height);
    if (!z || z->kind != OBJ_DEPTH || z->w < rw || z->h < rh) return;
    const u32 zk = eng_up_target(&s_up_z_obj, VK_FORMAT_R32_SFLOAT, rw, rh, 0);
    EngRecord* k = zk ? eng_rec_before_last() : NULL;
    if (!k) return;
    k->kind = ENG_REC_DEPTH_RESOLVE;
    k->depth = s_zscene;
    k->resolve_dst = zk;
    k->resolve_packed = 0;
    s_zkept = s_zdraws;
}

/* Whether the upscaler can make this display buffer's frame: an 8-bit one
 * (what the output pass draws), and the passes made. */
static int eng_up_ready(const EngObj* d)
{
    return s_up_mode >= RSX_UPSCALE_TAA && d->fmt == VK_FORMAT_R8G8B8A8_UNORM && eng_up_passes_ready();
}

/* The draw just recorded (the last record), as the top says; before it is
 * fed to the encoder. */
static void eng_two_draw(void)
{
    EngRecord* r = &s_rec[s_rec_count - 1];
    r->view = (u8)g_rsx_view_draw;
    if (!s_split) return;
    /* the textures it reads */
    int changed = 0;
    for (u32 m = r->bmask; m; m &= m - 1u) {
        const u32 u = (u32)__builtin_ctz(m);
        u32* t = u < 16 ? &r->tex[u] : &r->vtex[u - 16];
        const u32 n = eng_read_handle(*t);
        if (n != *t) { *t = n; changed = 1; }
    }
    /* (a set the encoder reuses by the binding's number must be of these) */
    if (changed || s_read_epoch != s_read_epoch_seen) { r->bind_seq = ++s_pending.bind_seq; s_read_epoch_seen = s_read_epoch; }
    const EngPipeline* p = r->pipeline && r->pipeline <= __atomic_load_n(&s_pipe_count, __ATOMIC_ACQUIRE)
                         ? &s_pipe[r->pipeline - 1] : NULL;
    const rsx_be_render_state* rs = p ? &p->rs : NULL;
    const u32 cm = rs ? rs->color_mask : 0;
    /* EDS removes depth state from the pipeline key. Use this draw's values. */
    const int dt = s_has_eds ? r->eds_depth_test : (rs && rs->depth_test);
    const int dw = s_has_eds ? r->eds_depth_write : (rs && rs->depth_write);
    const int zwrite = rs && dt && dw;
    const int wall0 = (cm & 0xFFu) && ((cm >> 8) & 0xFFu) && ((cm >> 16) & 0xFFu) && ((cm >> 24) & 0xFFu);
    const int blend0 = rs && rs->blend_enable;
    const int ztest = rs && (dt || rs->stencil_enable);
    EngObj* d = r->nrt == 1 ? eng_obj(r->rt[0]) : NULL;
    const u32 dh = d && d->kind == OBJ_COLOR && d->disp ? r->rt[0] : 0;
    const EngObj* z = eng_obj(r->depth);
    const int zreal = z && z->kind == OBJ_DEPTH;
    /* the scene's depth: a draw of the view that writes depth into a real depth target */
    if (r->view && zreal && r->nrt && zwrite && !(dh && d->out_draw)) {
        if (r->depth != s_zscene) s_zdraws = 0;
        s_zscene = r->depth;
        s_zdraws++;
    }
    if (!dh || !p) return;
    if (!d->out_draw) {
        /* tested against a depth target: a pass of the scene, whatever it writes */
        if (!wall0 || (zreal && ztest)) {
            if (!d->res_fresh) s_read_epoch++;
            d->res_fresh = 1;
            if (wall0) d->res_full = 1;
            return;
        }
        if (!eng_out_ready(dh)) return;
        r = &s_rec[s_rec_count - 1];
        d = eng_obj(dh);
        /* the composite: unblended, reading another colour target of the buffer's size */
        int composite = 0;
        if (!blend0)
            for (u32 m = r->bmask & 0xFFFFu; m && !composite; m &= m - 1u) {
                const u32 sf = eng_surface_of(r->tex[__builtin_ctz(m)]);
                const EngObj* so = sf ? eng_obj(sf) : NULL;
                composite = so && sf != dh && sf != d->out && so->kind == OBJ_COLOR && !so->is_out &&
                            so->gw == d->gw && so->gh == d->gh;
            }
        if (composite && eng_up_ready(d) && s_rec_count + 2 <= ENG_MAX_RECORDS) {
            const int id = eng_up_info_make(dh, r->sc);
            if (id >= 0) {
                eng_depth_keep_before_last();
                d = eng_obj(dh);
                EngRecord* u = &s_rec[s_rec_count++];
                memset(u, 0, sizeof *u);
                u->kind = ENG_REC_UPSCALE;
                u->rt[0] = dh;
                u->resolve_dst = d->out;
                u->clear_flags = (u32)id;
                d->out_draw = d->out_cur = 1;
                s_read_epoch++;
                return;   /* the composite itself stays at the scene's size */
            }
        }
        if (d->res_full && !composite) {   /* (a composite covers it all) */
            EngRecord* c = eng_rec_before_last();
            d = eng_obj(dh);
            if (c) { c->kind = ENG_REC_RES_TO_OUT; c->rt[0] = dh; c->resolve_dst = d->out; }
        }
        r = &s_rec[s_rec_count - 1];
        d->out_draw = d->out_cur = 1;
        s_read_epoch++;
    }
    r->rt[0] = d->out;
    r->depth = 0;
    r->vsp_bytes = 0;
}

/* The clear just recorded (the last record). */
static void eng_two_clear(void)
{
    if (!s_split) return;
    EngRecord* r = &s_rec[s_rec_count - 1];
    if (r->kind == ENG_REC_CLEAR_COLOR) {
        EngObj* d = eng_obj(r->rt[0]);
        if (!d || d->kind != OBJ_COLOR || !d->disp) return;
        if (d->out_draw && d->out) r->rt[0] = d->out;
        else { if (!d->res_fresh) s_read_epoch++; d->res_fresh = 1; }
    } else if ((r->kind == ENG_REC_CLEAR_DS || r->kind == ENG_REC_CLEAR_DS_RECT) && r->depth == s_zscene &&
               (r->clear_flags & RSX_BE_CLEAR_DEPTH)) {
        eng_depth_keep_before_last();
        s_zdraws = 0;
    }
}

/* The surface a present or a readback takes: its frame-size image while that
 * holds the frame. */
static u32 eng_frame_handle(u32 surface)
{
    const EngObj* d = s_split ? eng_obj(surface) : NULL;
    return d && d->out && d->out_cur && eng_obj(d->out) ? d->out : surface;
}
/* Before the present: a frame drawn whole into the scene-sized image, which
 * never moved to `out`, is that image. */
static void eng_two_presenting(u32 surface)
{
    EngObj* d = s_split ? eng_obj(surface) : NULL;
    if (d && d->res_full && !d->out_draw && d->out_cur) { d->out_cur = 0; s_read_epoch++; }
}
/* A present of `surface` (record time, after the frame's records): it is a
 * display buffer from now on, and the next frame starts afresh. */
static void eng_two_presented(u32 surface)
{
    s_present_no++;
    s_zdraws = s_zkept = 0;
    eng_jitter_next();
    EngObj* d = eng_obj(surface);
    if (!d || d->kind != OBJ_COLOR) return;
    d->disp = 1;
    d->out_draw = d->res_fresh = d->res_full = 0;
    s_read_epoch++;
}

/* An object let go (eng_obj_release): its frame-size image and that image's views go with it. */
static void eng_two_release(u32 handle)
{
    EngObj* o = eng_obj(handle);
    if (!o) return;
    const u32 out = o->out, vo = o->view_out;
    o->out = o->view_out = 0;
    o->disp = o->out_draw = o->out_cur = o->res_fresh = o->res_full = 0;
    if (out) eng_obj_release(NULL, out);
    if (vo) eng_obj_release(NULL, vo);
}
/* Every frame-size image let go (a new internal resolution: eng_rescale), made
 * again at the new size on use; and the upscaler's own images. The display
 * buffers stay display buffers. */
static void eng_two_drop(void)
{
    for (u32 k = 0; k < s_obj_count; k++) {
        EngObj* o = &s_obj[k];
        if (!o->kind || o->retired) continue;
        const u32 out = o->out, vo = o->view_out;
        o->out = o->view_out = 0;
        o->out_draw = o->out_cur = o->res_fresh = o->res_full = 0;
        if (out) eng_obj_release(NULL, out);
        if (vo) eng_obj_release(NULL, vo);
    }
    eng_up_release_objects();
    s_view_last_frame = 0; s_hist_frame = 0; s_om_frame = 0;
    s_zscene = s_zdraws = s_zkept = 0;
    eng_jitter_next();
    s_read_epoch++;
}

/* ---- the upscale: encode time ----------------------------------------------------------- */

/* ENG_REC_RES_TO_OUT (and an upscale that cannot run): a display buffer's
 * scene-sized image into its frame-size one, filtered. */
static void eng_encode_res_to_out(u32 src_h, u32 dst_h)
{
    EngObj* s = eng_owner(src_h); EngObj* d = eng_obj(dst_h);
    if (!s || !d || !s->img || !d->img) return;
    render_end();
    obj_layout(s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    obj_layout(d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    bar_flush();
    VkImageBlit bl;
    memset(&bl, 0, sizeof bl);
    bl.srcSubresource.aspectMask = bl.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bl.srcSubresource.layerCount = bl.dstSubresource.layerCount = 1;
    bl.srcOffsets[1].x = (int32_t)s->w; bl.srcOffsets[1].y = (int32_t)s->h; bl.srcOffsets[1].z = 1;
    bl.dstOffsets[1].x = (int32_t)d->w; bl.dstOffsets[1].y = (int32_t)d->h; bl.dstOffsets[1].z = 1;
    vkCmdBlitImage(s_cmd, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &bl, VK_FILTER_LINEAR);
    s_bar_global = 1;
}

static float eng_knob01(const char* name, float dflt)
{
    const char* e = getenv(name);
    const float v = e && *e ? (float)atof(e) : dflt;
    return v >= 0.0f && v <= 1.0f ? v : dflt;
}

/* The engine's own accumulation: the frame from this frame's scene and the
 * last result, then into the display buffer's frame-size image, sharpened a
 * little (RSX_TAA_SHARPNESS: 0 none to 1, default 0.5). */
static int eng_up_taa(const EngRecord* r, const EngUpInfo* u)
{
    if (!u->hist_prev || !u->hist_next) return 0;
    const float k[16] = { (float)u->rw, (float)u->rh, 1.0f / (float)u->rw, 1.0f / (float)u->rh,
                          (float)u->ow, (float)u->oh, 1.0f / (float)u->ow, 1.0f / (float)u->oh,
                          u->jit[0], u->jit[1], u->reset ? 1.0f : 0.0f, (float)u->ow / (float)u->rw,
                          (float)u->ax0, (float)u->ay0, (float)u->ax1, (float)u->ay1 };
    const u32 t[4] = { r->rt[0], u->hist_prev, u->mv, u->zkeep };
    if (!eng_up_pass(s_taa_pso, u->hist_next, t, 4, k, 16)) return 0;
    static float sharp = -1.0f;
    if (sharp < 0.0f) sharp = eng_knob01("RSX_TAA_SHARPNESS", 0.5f);
    const float ko[4] = { sharp, 0.0f, 0.0f, 0.0f };
    return eng_up_pass(s_taa_out_pso, r->resolve_dst, &u->hist_next, 1, ko, 4);
}

#ifdef PS3RECOMP_VK_FSR3
static uint64_t eng_fsr3_fence_done(void)
{
    u64 cur = 0;
    vkGetSemaphoreCounterValue(s_dev, s_timeline, &cur);
    return cur;
}
static int eng_fsr3_fence_wait(uint64_t v)
{
    fence_wait(v);
    return fence_done(v);
}
#endif
/* FSR 3.1 (rsx_vulkan_fsr3.cpp): the scene as linear light (ps_up_in), its
 * kept depth and motion; its result back through the output pass, encoded
 * (and sharpened by FSR itself, RSX_UPSCALE_SHARPNESS: 0 to 1, default 0.3). */
static int eng_up_fsr3(const EngRecord* r, const EngUpInfo* u)
{
#ifdef PS3RECOMP_VK_FSR3
    if (eng_up_fsr3_failed || !s_up_in_pso || !u->up_in || !u->up_out) return 0;
    const float kin[4] = { (float)u->ax0, (float)u->ay0, (float)u->ax1, (float)u->ay1 };
    if (!eng_up_pass(s_up_in_pso, u->up_in, &r->rt[0], 1, kin, 4)) return 0;
    EngObj* ci = eng_obj(u->up_in); EngObj* zi = eng_obj(u->zkeep);
    EngObj* mi = eng_obj(u->mv); EngObj* oi = eng_obj(u->up_out);
    if (!ci || !zi || !mi || !oi) return 0;
    render_end();
    obj_layout(ci, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    obj_layout(zi, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    obj_layout(mi, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    obj_layout(oi, VK_IMAGE_LAYOUT_GENERAL);
    s_bar_global = 1;
    bar_flush();
    static float sharp = -1.0f;
    if (sharp < 0.0f) sharp = eng_knob01("RSX_UPSCALE_SHARPNESS", 0.3f);
    static int sx = 0, sy = 0;   /* RSX_UP_JITTER_SIGN=<x>,<y>: the offset's sign as FSR is given it (a test) */
    if (!sx) {
        sx = sy = 1;
        const char* js = getenv("RSX_UP_JITTER_SIGN");
        if (js && *js) {
            sx = atoi(js) < 0 ? -1 : 1;
            const char* c = strchr(js, ',');
            sy = c && atoi(c + 1) < 0 ? -1 : 1;
        }
    }
    rsx_vk_fsr3_frame f;
    memset(&f, 0, sizeof f);
    f.cb = s_cmd;
    f.color = ci->img; f.depth = zi->img; f.motion = mi->img; f.out = oi->img;
    f.w = u->rw; f.h = u->rh; f.ow = u->ow; f.oh = u->oh;
    f.jx = u->jit[0] * (float)sx; f.jy = u->jit[1] * (float)sy;
    f.dt_ms = u->dt_ms;
    f.reset = u->reset;
    f.sharpness = sharp;
    f.fov_y = u->fov_y; f.z_near = u->z_near; f.z_far = u->z_far;
    f.fence = s_fence_value + 1u;   /* (the submit being recorded) */
#ifdef ENG_VK_FG
    f.color_view=ci->view; f.motion_view=mi->view; f.depth_view=zi->view; f.out_view=oi->view;
    f.dlss=s_vk_dlss;
    f.generate=s_vk_fg && s_fg_scene && s_fg_output;
#endif
    const int ok = rsx_vk_fsr3_dispatch(&f);
    /* FSR bound pipelines and sets of its own: all of it is bound again */
    st_reset();
    s_pass.valid = 0;
    s_bar_global = 1;
    if (!ok) {
        __atomic_store_n(&eng_up_fsr3_failed, 1, __ATOMIC_RELEASE);
        fprintf(stderr, "[rsx engine/vulkan] FSR 3.1 off: the engine's own accumulation from the next frame\n");
        return 0;
    }
    s_up_fsr3_used = 1;
    const float ko[4] = { 0.0f, 1.0f, 0.0f, 0.0f };   /* (sharpened by FSR; linear light encoded) */
    const int resolved = eng_up_pass(s_taa_out_pso, r->resolve_dst, &u->up_out, 1, ko, 4);
#ifdef ENG_VK_FG
    /* At native resolution the highlight plane follows this exact scene.
     * The HDR shader separately verifies the colour at each pixel. */
    if (resolved && s_hdr_on && s_plane_surface && eng_owner(s_plane_surface)==eng_owner(r->rt[0]) &&
        f.w==f.ow && f.h==f.oh) s_plane_surface=r->resolve_dst;
    if (resolved && f.generate && eng_up_pass(s_taa_out_pso, s_fg_scene, &u->up_out, 1, ko, 4))
        s_fg_surface = r->resolve_dst;
    if (f.dlss) return resolved;
#endif
    static int reported;
    if (resolved && !reported) {
        fprintf(stderr, "[rsx engine/vulkan] FSR 3.1 dispatch and resolve recorded (EDS=%d)\n", (int)s_has_eds);
        reported = 1;
    }
    return resolved;
#else
    (void)r; (void)u;
    return 0;
#endif
}

/* FSR 3.1's context taken down: the SDK's shared images, its internal
 * allocations and the backend scratch go (the GPU idle: its dispatches were
 * recorded into submits that may still run). Another upscaler -- or none --
 * does not carry them until shutdown. */
static void eng_up_fsr3_drop(void)
{
#ifdef PS3RECOMP_VK_FSR3
    if (!s_up_fsr3_used) return;
    vkDeviceWaitIdle(s_dev);
    rsx_vk_fsr3_release();
#endif
    s_up_fsr3_used = 0;
}

/* ENG_REC_UPSCALE: the frame-size image (resolve_dst) made from the
 * scene-sized one (rt[0]) the composite was just drawn into; enlarged plainly
 * when that cannot be. */
static void eng_encode_upscale(const EngRecord* r)
{
    const EngUpInfo* u = &s_up_info[r->clear_flags % ENG_UP_INFOS];
    if (u->mode != RSX_UPSCALE_FSR3 || eng_up_fsr3_failed) eng_up_fsr3_drop();
    const EngObj* res = eng_owner(r->rt[0]);
    const EngObj* out = eng_obj(r->resolve_dst);
    if (!res || !out) return;
    if (res->w == u->rw && res->h == u->rh && out->w == u->ow && out->h == u->oh) {
        if (u->mode == RSX_UPSCALE_SGSR2) {
            if (eng_up_sgsr2(r, u)) return;
        } else {
            /* this frame's motion: the camera's from the kept depth, a surface's own where it was drawn */
            float k[20];
            memset(k, 0, sizeof k);
            memcpy(k, u->k, 12 * sizeof(float));
            k[12] = u->jit_uv[0]; k[13] = u->jit_uv[1];
            k[14] = u->own ? 1.0f : 0.0f; k[15] = 4e-6f;   /* (depth: the same surface) */
            k[16] = (float)u->rw; k[17] = (float)u->rh; k[18] = 1.0f / (float)u->rw; k[19] = 1.0f / (float)u->rh;
            const u32 mt[2] = { u->zkeep, u->own };
            if (eng_up_pass(s_motion_pso, u->mv, mt, 2, k, 20)) {
                if (s_up_show > 0 && s_show_pso) {   /* RSX_TEMPORAL_SHOW=motion: that in the frame */
                    const float ks[4] = { (float)u->rw, (float)u->rh, 0.0f, 0.0f };
                    if (eng_up_pass(s_show_pso, r->resolve_dst, &u->mv, 1, ks, 4)) return;
                }
                if (u->mode == RSX_UPSCALE_FSR3 && eng_up_fsr3(r, u)) return;
                if (eng_up_taa(r, u)) return;
            }
        }
    }
    eng_encode_res_to_out(r->rt[0], r->resolve_dst);
}

/* ---- the mip bias -------------------------------------------------------------------------
 * Under a temporal upscaler the scene is drawn smaller than the frame, and a
 * texture's mip level is picked for that smaller size: the frame would show
 * the texture a level or two blurrier than it can. As on Direct3D 12 the
 * title's own mipmapped textures get log2(scene / frame) - 1, which the
 * accumulation and FSR resolve over their frames. RSX_MIP_BIAS=<n> sets it by
 * hand (0: none). */
static float eng_mip_bias(void)
{
    static int set = -1; static float forced;
    if (set < 0) { const char* e = getenv("RSX_MIP_BIAS"); set = e && *e; forced = set ? (float)atof(e) : 0.0f; }
    if (set) return forced < -4.0f ? -4.0f : forced > 0.0f ? 0.0f : forced;
    if (s_up_mode < RSX_UPSCALE_TAA || !s_split || s_out_scale <= 0.0f) return 0.0f;
    float b = (float)(log((double)(s_scale / s_out_scale)) / log(2.0)) - 1.0f;
    return b < -3.0f ? -3.0f : b > 0.0f ? 0.0f : b;
}

/* ---- object motion -----------------------------------------------------------------------
 *
 * The motion made from the kept depth and the view is the camera's: a
 * character running in front of it would be told it moved with the ground
 * behind. So, as the Direct3D 12 engine and Metal do, each opaque draw of the
 * view whose vertex constants changed since the last frame (the draw engine
 * hands those over: rsx_draw_backend.bind_vs_constants_prev, while
 * g_rsx_motion_on) is drawn again into a target of its own (s_om_obj,
 * RGBA32F, the scene's size) by a build of its pipeline whose vertex shader
 * is the title's vertex program twice -- once as it is, once with every
 * constant read from the last frame's -- and whose fragment shader writes
 * where the surface was minus where it is, in UV, with its depth
 * (rsx_temporal_passes.h's kVelocityPS), tested against the depth the draw
 * left. The motion pass takes a pixel's own motion where its depth is still
 * the scene's there, and the camera's elsewhere.
 *
 * As on Metal the draws are not drawn again one by one (each would end the
 * scene's rendering and begin it again): the ones of a scene pass become
 * ENG_REC_VELOCITY records of one pass after it, as the records are made.
 * Both constant sets are staged as one block, this frame's then the last
 * frame's, read through one binding (the vertex buffer's, with a range of
 * ENG_VEL_RANGE: the binding plan has no other for the vertex stage).
 *
 * The builds are made on a thread of their own, for the first
 * RSX_OBJECT_MOTION_MAX pipelines that are handed last-frame constants (256;
 * 64 on a console, where every build and the vertex programs' text kept for
 * them is taken from the title's memory); until a build is ready its draws
 * have the camera's motion. A vertex program's text is kept (once, by its
 * module) only while object motion is on. Triangles without vertex textures. */
#define ENG_VEL_PENDING 1024u
static u32 s_vel_pend[ENG_VEL_PENDING], s_vel_pend_n;   /* record indices of the scene pass's moving draws */
static u32 s_vel_pass_rt[RSX_BE_MAX_COLOR_TARGETS], s_vel_pass_nrt, s_vel_pass_depth;
static VkShaderModule s_vel_ps;
static int s_vel_max = -1;                              /* RSX_OBJECT_MOTION_MAX */
static u32 s_vel_asked;
/* the builds' thread */
enum { VEL_ASKED = 1, VEL_READY, VEL_FAILED };
static SRWLOCK s_vel_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_vel_cond = CONDITION_VARIABLE_INIT;
static HANDLE s_vel_thread; static int s_vel_quit;
static struct { u32 pipeline; int cls; } s_vel_req[512];
static u32 s_vel_head, s_vel_tail;

/* Object motion wanted (eng_read_scale): RSX_OBJECT_MOTION=0|1, on but on a
 * games console. The draw engine reads the same switch. */
static int eng_object_motion_wanted(void)
{
    const char* e = getenv("RSX_OBJECT_MOTION");
    if (e && *e) return e[0] != '0';
#ifdef PS3RECOMP_VULKAN_ENGINE_CONSOLE
    return 0;
#else
    return 1;
#endif
}

/* The vertex program's text with a second run of it on the last frame's
 * constants (vp_p, the rows after VPConst's own in the same buffer): rsx_cur
 * and rsx_prev, and a main that passes on both positions. NULL if the text
 * is not of the decompiler's shape. As the Direct3D 12 engine's
 * eng_vel_vs_text, but for where the last frame's rows are. */
static char* eng_vel_vs_text(const char* vs)
{
    static const char kOff[] = "    float4 vp_posoffset;\n";
    static const char kMain[] = "VSOutput main(VSInput input) {\n";
    /* vp_p at row RSX_DSP_NUM_CONSTANTS + RSX_DSP_TAIL_CONSTANTS (515): the
     * bound block's size (rsx_draw_engine.c ENG_VP_CB_BYTES), whether or
     * not the point-size row is declared */
    static const char kPrev[] =
        "#ifndef RSX_POINT_SIZE_BUILTIN\n"
        "    float4 rsx_vel_row_;\n"
        "#endif\n"
        "    float4 vp_p[512];\n";
    static const char kCur[] = "VSOutput rsx_cur(VSInput input) {\n";
    static const char kPrevFn[] = "#define vp_c vp_p\nVSOutput rsx_prev(VSInput input) {\n";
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
    const size_t n = (size_t)(mn - vs) + sizeof kPrev + sizeof kCur + body_len + sizeof kPrevFn + body_len + sizeof kTail + 8;
    char* out = (char*)malloc(n);
    if (!out) return NULL;
    char* w = out;
    memcpy(w, vs, (size_t)(cb_end - vs)); w += cb_end - vs;               /* up to VPConst's end */
    memcpy(w, kPrev, sizeof kPrev - 1); w += sizeof kPrev - 1;
    memcpy(w, cb_end, (size_t)(mn - cb_end)); w += mn - cb_end;           /* "};" and on to main */
    memcpy(w, kCur, sizeof kCur - 1); w += sizeof kCur - 1;
    memcpy(w, body, body_len); w += body_len;
    memcpy(w, kPrevFn, sizeof kPrevFn - 1); w += sizeof kPrevFn - 1;
    memcpy(w, body, body_len); w += body_len;
    memcpy(w, kTail, sizeof kTail);   /* with its 0 */
    return out;
}

static void eng_vel_pso_build(u32 pipeline, int cls)
{
    EngPipeline* p = &s_pipe[pipeline - 1];
    VkPipeline pso = VK_NULL_HANDLE;
    char* text = p->vs_text ? eng_vel_vs_text(p->vs_text) : NULL;
    const VkShaderModule vs = text ? eng_module(text, RSX_SPV_STAGE_VERTEX, "vpv") : VK_NULL_HANDLE;
    free(text);
    if (vs && s_vel_ps) {
        EngPipeline q;
        memcpy(&q, p, sizeof q);
        q.vs = vs; q.fs = s_vel_ps;
        q.rt_count = 1; q.rt_fmt = VK_FORMAT_R32G32B32A32_SFLOAT;
        q.no_depth = 0; q.conservative = 0; q.hdr_plane = 0;
        /* against the depth the draw itself just wrote: where it is in front */
        q.rs.blend_enable = 0; q.rs.blend_mrt = 0; q.rs.color_mask = 0xFFFFFFFFu; q.rs.color_mask_mrt = 0;
        q.rs.depth_test = 1; q.rs.depth_write = 0; q.rs.depth_func = 0x0203;   /* LEQUAL */
        q.rs.stencil_enable = 0; q.rs.stencil_two_sided = 0; q.rs.depth_bounds_test = 0;
        pso = eng_build_pso(&q, cls, s_vel_ps, VK_SAMPLE_COUNT_1_BIT, 0);
    }
    AcquireSRWLockExclusive(&s_pipe_lock);
    if (pso) p->vel_pso[cls] = pso;
    __atomic_store_n(&p->vel_state[cls], pso ? VEL_READY : VEL_FAILED, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&s_pipe_lock);
    if (!pso) {
        static int n = 0;
        if (n < 8 && ++n) fprintf(stderr, "[rsx engine/vulkan] object motion: no build for pipeline %u\n", pipeline);
    }
}
static DWORD WINAPI eng_vel_main(LPVOID arg)
{
    (void)arg;
    AcquireSRWLockExclusive(&s_vel_lock);
    for (;;) {
        while (!s_vel_quit && s_vel_head == s_vel_tail) SleepConditionVariableSRW(&s_vel_cond, &s_vel_lock, INFINITE, 0);
        if (s_vel_quit) break;
        const u32 i = s_vel_head++ % 512u;
        const u32 pl = s_vel_req[i].pipeline; const int cls = s_vel_req[i].cls;
        ReleaseSRWLockExclusive(&s_vel_lock);
        eng_vel_pso_build(pl, cls);
        AcquireSRWLockExclusive(&s_vel_lock);
    }
    ReleaseSRWLockExclusive(&s_vel_lock);
    return 0;
}
static void eng_vel_stop(void)
{
    if (!s_vel_thread) return;
    AcquireSRWLockExclusive(&s_vel_lock);
    s_vel_quit = 1;
    ReleaseSRWLockExclusive(&s_vel_lock);
    WakeConditionVariable(&s_vel_cond);
    WaitForSingleObject(s_vel_thread, INFINITE);
    CloseHandle(s_vel_thread);
    s_vel_thread = NULL; s_vel_quit = 0; s_vel_head = s_vel_tail = 0;
}
/* The draw's build when it is ready; else asked for (once) and 0. Walker. */
static VkPipeline eng_vel_pso(u32 pipeline, int cls)
{
    if (!pipeline || pipeline > __atomic_load_n(&s_pipe_count, __ATOMIC_ACQUIRE) || cls != 2) return VK_NULL_HANDLE;
    EngPipeline* p = &s_pipe[pipeline - 1];
    const u8 st = __atomic_load_n(&p->vel_state[cls], __ATOMIC_ACQUIRE);
    if (st == VEL_READY) return p->vel_pso[cls];
    if (st || !p->vs_text) return VK_NULL_HANDLE;
    if (s_vel_max < 0) {
        const char* e = getenv("RSX_OBJECT_MOTION_MAX");
#ifdef PS3RECOMP_VULKAN_ENGINE_CONSOLE
        s_vel_max = e && *e ? atoi(e) : 64;
#else
        s_vel_max = e && *e ? atoi(e) : 256;
#endif
    }
    if (s_vel_asked >= (u32)s_vel_max) {
        static int said;
        if (!said++) fprintf(stderr, "[rsx engine/vulkan] object motion: %d builds made (RSX_OBJECT_MOTION_MAX); "
                                     "the draws of other pipelines keep the camera's motion\n", s_vel_max);
        return VK_NULL_HANDLE;
    }
    if (!s_vel_ps) s_vel_ps = eng_module(kVelocityPS, RSX_SPV_STAGE_FRAGMENT, "object motion ps");
    if (!s_vel_ps) return VK_NULL_HANDLE;
    static int async = -1;
    if (async < 0) { const char* e = getenv("RSX_ASYNC_SHADERS"); async = !(e && e[0] == '0'); }
    if (async && !s_vel_thread) {
        s_vel_thread = CreateThread(NULL, 32u << 20, eng_vel_main, NULL, 0, NULL);   /* (glslang's stack) */
        if (!s_vel_thread) async = 0;
    }
    s_vel_asked++;
    __atomic_store_n(&p->vel_state[cls], VEL_ASKED, __ATOMIC_RELEASE);
    if (!async) { eng_vel_pso_build(pipeline, cls); return p->vel_pso[cls]; }
    AcquireSRWLockExclusive(&s_vel_lock);
    if (s_vel_tail - s_vel_head < 512u) {
        const u32 i = s_vel_tail++ % 512u;
        s_vel_req[i].pipeline = pipeline; s_vel_req[i].cls = cls;
    } else {
        __atomic_store_n(&p->vel_state[cls], 0, __ATOMIC_RELEASE);   /* (asked again later) */
        s_vel_asked--;
    }
    ReleaseSRWLockExclusive(&s_vel_lock);
    WakeConditionVariable(&s_vel_cond);
    return VK_NULL_HANDLE;
}

/* rsx_draw_backend.bind_vs_constants_prev: this frame's constants (as the
 * draw bound them) and the last frame's, staged as one block for the draw's
 * "again" (ENG_REC_VELOCITY). */
static void eng_bind_vs_constants_prev(void* user, const void* data, u32 bytes)
{
    (void)user;
    s_pending.vsp_bytes = 0;
    const u32 cur = (RSX_DSP_NUM_CONSTANTS + RSX_DSP_TAIL_CONSTANTS) * 16u;
    if (!g_rsx_motion_on || !s_split || !s_vs_data || s_vs_data_bytes < cur || bytes < RSX_DSP_NUM_CONSTANTS * 16u) return;
    const u32 total = cur + RSX_DSP_NUM_CONSTANTS * 16u;
    u32 off;
    if (!eng_stage_reserve(total, &off)) return;
    u8* at = eng_stage_ptr(off);
    if (!eng_late_copy(at, s_vs_data, cur)) memcpy(at, s_vs_data, cur);
    if (!eng_late_copy(at + cur, data, RSX_DSP_NUM_CONSTANTS * 16u)) memcpy(at + cur, data, RSX_DSP_NUM_CONSTANTS * 16u);
    s_pending.vsp_off = off;
    s_pending.vsp_bytes = total;
}

/* The scene pass's moving draws, drawn again: ENG_REC_VELOCITY records,
 * appended (at_end) or put before the last record. */
static void eng_vel_flush(int at_end)
{
    const u32 n = s_vel_pend_n;
    s_vel_pend_n = 0;
    if (!n || s_rec_count + n + 1 >= ENG_MAX_RECORDS) return;
    const u32 rw = sc_dim(s_width), rh = sc_dim(s_height);
    const u32 om = eng_up_target(&s_om_obj, VK_FORMAT_R32G32B32A32_SFLOAT, rw, rh, 0);
    if (!om) return;
    const int clear = s_om_frame != s_present_no + 1u;
    const u32 add = n + (clear ? 1u : 0u);
    /* room for them before the last record, which moves to the end */
    const u32 at = at_end ? s_rec_count : s_rec_count - 1u;
    if (!at_end) s_rec[s_rec_count - 1u + add] = s_rec[s_rec_count - 1u];
    u32 w = at;
    if (clear) {
        EngRecord* c = &s_rec[w++];
        memset(c, 0, sizeof *c);
        c->kind = ENG_REC_CLEAR_COLOR; c->rt[0] = om; c->nrt = 1;
        s_om_frame = s_present_no + 1u;
    }
    for (u32 k = 0; k < n; k++) {
        EngRecord* v = &s_rec[w++];
        *v = s_rec[s_vel_pend[k]];
        v->kind = ENG_REC_VELOCITY;
        v->rt[0] = om; v->nrt = 1;
        v->vs_cb_off = v->vsp_off; v->vs_cb_bytes = v->vsp_bytes;
        v->vis = 0;
    }
    s_rec_count += add;
}
/* A record about to be made, of these targets (a draw), or of anything else
 * (nrt = ~0): the scene pass's moving draws go before it when it is not of
 * the same pass. Walker. */
static void eng_vel_pass_check(const EngRecord* r, int is_draw)
{
    if (!s_vel_pend_n) return;
    if (is_draw && r->nrt == s_vel_pass_nrt && r->depth == s_vel_pass_depth &&
        !memcmp(r->rt, s_vel_pass_rt, sizeof s_vel_pass_rt)) return;
    eng_vel_flush(0);
}
/* The draw just recorded (the last record): one to draw again? */
static void eng_vel_note(void)
{
    const u32 i = s_rec_count - 1u;
    EngRecord* r = &s_rec[i];
    eng_vel_pass_check(r, 1);
    if (!r->vsp_bytes || !g_rsx_motion_on || !s_split || s_up_mode < RSX_UPSCALE_TAA || r->kind != ENG_REC_DRAW) return;
    if (!r->view || !r->nrt || (r->bmask >> 16) || topo_class(r->topology) != 2 || s_vel_pend_n >= ENG_VEL_PENDING) return;
    const EngPipeline* p = r->pipeline && r->pipeline <= __atomic_load_n(&s_pipe_count, __ATOMIC_ACQUIRE)
                         ? &s_pipe[r->pipeline - 1] : NULL;
    const EngObj* t = eng_obj(r->rt[0]);
    const EngObj* z = eng_obj(r->depth);
    const int dt = s_has_eds ? (int)r->eds_depth_test : (p ? (int)p->rs.depth_test : 0);
    const int dw = s_has_eds ? (int)r->eds_depth_write : (p ? (int)p->rs.depth_write : 0);
    if (!p || !dt || !dw || !t || !z || z->kind != OBJ_DEPTH ||
        t->w != sc_dim(s_width) || t->h != sc_dim(s_height) || z->w < t->w || z->h < t->h) return;
    if (!eng_vel_pso(r->pipeline, 2)) return;
    if (!s_vel_pend_n) {
        memcpy(s_vel_pass_rt, r->rt, sizeof s_vel_pass_rt);
        s_vel_pass_nrt = r->nrt; s_vel_pass_depth = r->depth;
    }
    s_vel_pend[s_vel_pend_n++] = i;
}

/* ENG_REC_VELOCITY: a draw again into the surfaces' own motion, against the
 * depth it left; consecutive ones share one rendering instance. */
static void eng_encode_velocity(const EngRecord* r)
{
    EngObj* om = eng_obj(r->rt[0]);
    EngObj* z = eng_owner(r->depth);
    const EngPipeline* p = r->pipeline && r->pipeline <= __atomic_load_n(&s_pipe_count, __ATOMIC_RELAXED)
                         ? &s_pipe[r->pipeline - 1] : NULL;
    const VkPipeline pso = p ? __atomic_load_n(&p->vel_pso[2], __ATOMIC_ACQUIRE) : VK_NULL_HANDLE;
    if (!om || !z || z->kind != OBJ_DEPTH || !pso || !r->vs_cb_bytes) return;
    const u32 tw = om->w < z->w ? om->w : z->w, th = om->h < z->h ? om->h : z->h;
    const int same = s_in_render && s_cur_nrt == 1 && s_cur_rt[0] == r->rt[0] && s_cur_depth == r->depth &&
                     s_cur_tw == tw && s_cur_th == th && !s_cur_ms;
    if (!same || obj_needs(om, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) ||
        obj_needs(z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)) {
        render_end();
        obj_layout(om, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        obj_layout(z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        render_begin(&r->rt[0], 1, r->depth, tw, th, 0, 0);
    }
    s_pass.valid = 0;   /* (the next draw of the title's works its pass out again) */
    const EngStage* vs_st = eng_stage_at(r->vs_cb_off);
    if (!vs_st) return;
    EngSetKey k; memset(&k, 0, sizeof k);
    VkImageView view[20] = { VK_NULL_HANDLE };
    k.vs_id = vs_st->id | 0x80000000u;   /* the vertex buffer with ENG_VEL_RANGE (eng_set_get) */
    const u64 h = key_mix(0x7E1A5C3D9B2F4E61ull, (u64)k.vs_id);
    const VkDescriptorSet set = eng_set_get(&k, h, view);
    if (!set) return;
    st_pipeline(pso);
    st_topology(topo_vk(r->topology));
    VkViewport vp; VkRect2D sc;
    eng_vp_sc(r, eng_obj_scale_kind(r->depth), tw, th, &vp, &sc);
    st_viewport(&vp, &sc, r->stencil_ref);
    st_eds(r->eds_cull, r->eds_front, 1, 0, (u8)VK_COMPARE_OP_LESS_OR_EQUAL);
    st_set(set, r->vs_cb_off - vs_st->base, 0u);
    s_st.has_bind = 0;
    EngDrawBuffers b;
    if (!eng_draw_buffers(r, &b)) return;
    st_vertices(b.vbuf, b.voff);
    eng_draw_call(r, &b);
    s_stats_draws++;
}

/* ---- start and end ------------------------------------------------------------------------ */

/* The upscaler's own images let go (a new internal resolution, the end). */
static void eng_up_release_objects(void)
{
    u32* slots[] = {
#ifdef ENG_VK_FG
        &s_fg_scene, &s_fg_output,
#endif
        &s_up_z_obj, &s_mv_obj, &s_hist_obj[0], &s_hist_obj[1], &s_up_in_obj, &s_up_out_obj, &s_om_obj };
    for (u32 i = 0; i < sizeof slots/sizeof slots[0]; i++) {
        if (*slots[i] && eng_obj(*slots[i])) eng_obj_release(NULL, *slots[i]);
        *slots[i] = 0;
    }
    eng_sgsr2_release_objects();
    s_vel_pend_n = 0;
}

/* Once the device is made (eng_init_device): the passes' constants, the
 * passes themselves when upscaling is on from the start, and FSR's device. */
static void eng_two_init(void)
{
    s_up_cb = make_constants(ENG_FRAMES * ENG_UP_AREAS * 256u + ENG_UBO_RANGE, &s_up_cb_mem);
    if (s_up_cb) memset(mem_ptr(&s_up_cb_mem), 0, ENG_FRAMES * ENG_UP_AREAS * 256u + ENG_UBO_RANGE);
    if (s_props.limits.maxUniformBufferRange < ENG_VEL_RANGE && g_rsx_motion_on) {
        fprintf(stderr, "[rsx engine/vulkan] object motion: off (uniform buffers of %u bytes at most)\n",
                s_props.limits.maxUniformBufferRange);
        g_rsx_motion_on = 0;
    }
    if (s_split && s_up_mode >= RSX_UPSCALE_TAA) eng_up_passes_ready();
}
/* Before the device goes (the GPU idle). */
static void eng_two_release_device(void)
{
    eng_vel_stop();
    VkPipeline* ps[5] = { &s_motion_pso, &s_taa_pso, &s_taa_out_pso, &s_up_in_pso, &s_show_pso };
    for (u32 i = 0; i < 5; i++) { if (*ps[i]) vkDestroyPipeline(s_dev, *ps[i], NULL); *ps[i] = VK_NULL_HANDLE; }
    s_up_passes = 0;
    s_up_ps_motion = s_up_ps_taa = s_up_ps_taa_out = s_up_ps_in = s_up_ps_show = VK_NULL_HANDLE;   /* (the module table's) */
    s_vel_ps = VK_NULL_HANDLE;
    s_vel_asked = 0;
    if (s_up_cb) vkDestroyBuffer(s_dev, s_up_cb, NULL);
    s_up_cb = VK_NULL_HANDLE;
    memset(&s_up_cb_mem, 0, sizeof s_up_cb_mem);   /* (its block is freed with the rest) */
    eng_sgsr2_release_device();
#ifdef PS3RECOMP_VK_FSR3
    rsx_vk_fsr3_release();
#endif
}

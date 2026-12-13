/* Snapdragon Game Super Resolution 2 (Qualcomm Innovation Center,
 * BSD-3-Clause -- third_party/sgsr2/LICENSE.txt) for the Vulkan present path
 * (RSX_UPSCALE=sgsr2, docs/SGSR2.md). Two full-screen fragment passes over a
 * frame drawn smaller than its place in the window:
 *
 *   convert  depth and velocity at the frame's size -> motion and the
 *            depth-clip factor (RGBA16F);
 *   upscale  the previous output, that buffer and the frame's colour -> the
 *            frame at the window's size. Its output is the next frame's
 *            history, so two output-size images are used in turn.
 *
 * The temporal part lives on the constants: clipToPrevClip (from the title's
 * view of this frame and of the last), the sub-pixel offset the draws of the
 * view took (g_rsx_jitter, which the draw engine adds), and reset, set
 * whenever the history cannot be trusted (no last frame, a size change, a
 * present that was skipped, no view recorded).
 *
 * Object motion is not made on this backend yet (bind_vs_constants_prev): the
 * convert pass reads the null velocity texture, which its shader takes as "no
 * object motion", and reprojection falls back to the depth and the clip
 * matrix. Camera motion is exact; moving characters and props are reprojected
 * as if they stood still, which the current frame's colour box clamps. */
#include "../../third_party/sgsr2/sgsr2_hlsl.h"   /* kSgsr2ConvertHLSL, kSgsr2UpscaleHLSL */

/* ---- the jitter -------------------------------------------------------------
 *
 * The next frame's sub-pixel offset, in pixels, and in clip space for the
 * draw engine (g_rsx_jitter: added to xf[4..5] of every draw of the view).
 * The sequence follows the scale: eight phases at 1:1, more as the frame
 * shrinks, so a frame at half the output walks 32 of them. */
static float s_sgsr2_jit_px[2];
static u32 s_sgsr2_jit_index;

static float eng_sgsr2_halton(u32 i, u32 base)
{
    float f = 1.0f, r = 0.0f;
    while (i) { f /= (float)base; r += f * (float)(i % base); i /= base; }
    return r;
}

/* Called once a present, after the frame is recorded: what it sets is next
 * frame's. `rw, rh` the frame's size, `ow, oh` the window's. */
static void eng_sgsr2_jitter(u32 rw, u32 rh, u32 ow, u32 oh, int on)
{
    s_jit_foreign = on && rw && rh;   /* eng_jitter_next leaves the offset set here */
    if (!on || !rw || !rh) {
        s_sgsr2_jit_px[0] = s_sgsr2_jit_px[1] = 0.0f;
        g_rsx_jitter[0] = g_rsx_jitter[1] = 0.0f;
        return;
    }
    const float ratio = ((float)ow / (float)rw) * ((float)oh / (float)rh);
    u32 phases = (u32)(8.0f * ratio + 0.5f);
    if (phases < 8) phases = 8;
    if (phases > 64) phases = 64;
    s_sgsr2_jit_index = (s_sgsr2_jit_index + 1u) % phases;
    s_sgsr2_jit_px[0] = eng_sgsr2_halton(s_sgsr2_jit_index + 1u, 2u) - 0.5f;
    s_sgsr2_jit_px[1] = eng_sgsr2_halton(s_sgsr2_jit_index + 1u, 3u) - 0.5f;
    { static int off = -1;   /* RSX_JITTER=0: the offsets left out */
      if (off < 0) { const char* e = getenv("RSX_JITTER"); off = e && e[0] == '0'; }
      if (off) s_sgsr2_jit_px[0] = s_sgsr2_jit_px[1] = 0.0f; }
    g_rsx_jitter[0] = 2.0f * s_sgsr2_jit_px[0] / (float)rw;
    g_rsx_jitter[1] = -2.0f * s_sgsr2_jit_px[1] / (float)rh;
}

/* ---- 4x4 doubles ----------------------------------------------------------
 * eng_m4_mul and eng_m4_inverse are rsx_vulkan_upscale.inc's (included before
 * this file): row-major, column vectors, the same convention as here. */

/* ---- state ----------------------------------------------------------------- */

static u32 s_sgsr2_motion;              /* RGBA16F, the frame's size */
static u32 s_sgsr2_hist[2];             /* RGBA8, the window's size */
static u32 s_sgsr2_z;                   /* R32F snapshot of the depth, the frame's size */
static u32 s_sgsr2_sharp;               /* the sharpened output, RSX_UPSCALE_SHARPNESS */
static int s_sgsr2_hist_at;             /* which of the two is this frame's output */
static int s_sgsr2_have;                /* a last frame exists */
static u32 s_sgsr2_hist_w, s_sgsr2_hist_h;
static u32 s_sgsr2_motion_w, s_sgsr2_motion_h;
static double s_sgsr2_view[16], s_sgsr2_xf[8];   /* the last frame's view, host columns */
static int s_sgsr2_view_ok;
static u32 s_sgsr2_present;             /* presents so far */
static u32 s_sgsr2_view_present;        /* the present of the last view recorded */
static int s_sgsr2_still;               /* frames the camera has not moved, in a row */

static VkPipeline s_sgsr2_convert_pso, s_sgsr2_upscale_pso;
static VkFormat s_sgsr2_pso_fmt;
static int s_sgsr2_pso_state, s_sgsr2_fail_logged;

/* The two pipelines: the convert pass writes RGBA16F, the upscale pass the
 * history's format (RGBA8, which the blit to the swap chain takes as it is). */
static int eng_sgsr2_pipelines(VkFormat hist_fmt)
{
    const VkFormat in_fmt = VK_FORMAT_R16G16B16A16_SFLOAT;
    if (s_sgsr2_pso_state && s_sgsr2_pso_fmt == hist_fmt) return s_sgsr2_pso_state > 0;
    if (s_sgsr2_convert_pso || s_sgsr2_upscale_pso) {
        vkDeviceWaitIdle(s_dev);   /* (a submit may still record with them; a format change is rare) */
        if (s_sgsr2_convert_pso) vkDestroyPipeline(s_dev, s_sgsr2_convert_pso, NULL);
        if (s_sgsr2_upscale_pso) vkDestroyPipeline(s_dev, s_sgsr2_upscale_pso, NULL);
        s_sgsr2_convert_pso = s_sgsr2_upscale_pso = VK_NULL_HANDLE;
    }
    s_sgsr2_pso_state = -1; s_sgsr2_pso_fmt = hist_fmt;
    const VkShaderModule pc = eng_module(kSgsr2ConvertHLSL, RSX_SPV_STAGE_FRAGMENT, "sgsr2 convert");
    const VkShaderModule pu = eng_module(kSgsr2UpscaleHLSL, RSX_SPV_STAGE_FRAGMENT, "sgsr2 upscale");
    if (pc) s_sgsr2_convert_pso = eng_helper_pso(pc, in_fmt);
    if (pu) s_sgsr2_upscale_pso = eng_helper_pso(pu, hist_fmt);
    if (s_sgsr2_convert_pso && s_sgsr2_upscale_pso) {
        s_sgsr2_pso_state = 1;
        fprintf(stderr, "[RSX vulkan] SGSR2 present upscale (convert + upscale, camera motion only)\n");
    }
    if (s_sgsr2_pso_state != 1 && !s_sgsr2_fail_logged) {
        s_sgsr2_fail_logged = 1;
        fprintf(stderr, "[RSX vulkan] SGSR2 present upscale: its %s pass did not build; "
                        "the frame keeps the filtered blit (the glslang log is above)\n",
                s_sgsr2_convert_pso ? "upscale" : "convert");
    }
    return s_sgsr2_pso_state > 0;
}

/* A full-screen pass into `dst_h` with up to three textures, each with the
 * sampler its unit wants (SGSR2's upscale: the history linear, the motion
 * point; the frame's colour and the depth are read with Load). */
static void eng_sgsr2_pass(VkPipeline pso, u32 dst_h, u32 ta, int sa, u32 tb, int sb, u32 tc)
{
    EngObj* dst = eng_obj(dst_h);
    EngObj* a = eng_owner(ta); EngObj* b = tb ? eng_owner(tb) : NULL; EngObj* c = tc ? eng_owner(tc) : NULL;
    if (!dst || !pso) return;
    if (ta && !a) return;
    eng_flush_pending_clear(dst);
    if (a) eng_flush_pending_clear(a);
    if (b) eng_flush_pending_clear(b);
    if (c) eng_flush_pending_clear(c);
    render_end();
    if (a) obj_layout(a, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (b) obj_layout(b, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (c) obj_layout(c, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    obj_layout(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    const u32 rt[1] = { dst_h };
    render_begin(rt, 1, 0, dst->w, dst->h, 0, 0);
    st_pipeline(pso);
    VkViewport vp = { 0.0f, (float)dst->h, (float)dst->w, -(float)dst->h, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { dst->w, dst->h } };
    st_viewport(&vp, &sc, 0);
    st_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    /* a view of a surface follows the image it has now */
    if (a && a->kind == OBJ_VIEW) eng_view_follow(a, a);
    if (eng_helper_set3(a, sa, b, sb, c, ENG_CB_HDR, s_slot * 256u + 128u)) vkCmdDraw(s_cmd, 3, 1, 0, 0);
    render_end();
}

/* The depth at the frame's size, as the standard [0,1] the convert pass
 * reads: the engine's own resolve pass, recorded here rather than through a
 * record (a present is recorded after the frame's already were). */
static u32 eng_sgsr2_depth(u32 depth, u32 w, u32 h)
{
    EngObj* z = eng_owner(depth);
    if (!z || !s_depth_pso) return 0;
    const u32 dst = eng_present_target_fmt(&s_sgsr2_z, w, h, VK_FORMAT_R32_SFLOAT);
    if (!dst) return 0;
    EngRecord r;
    memset(&r, 0, sizeof r);
    r.kind = ENG_REC_DEPTH_RESOLVE; r.depth = depth; r.resolve_dst = dst; r.resolve_packed = 0;
    eng_encode_depth_resolve(&r);
    return dst;
}

/* The 128 bytes both passes share (third_party/sgsr2/README.md), with this
 * frame's numbers. `reset` drops the history. */
static void eng_sgsr2_constants(float k[32], u32 rw, u32 rh, u32 ow, u32 oh, int reset, const double a[16])
{
    memset(k, 0, 32 * sizeof(float));
    /* clipToPrevClip: four columns, GLSL mat4 order (clipCol * v). */
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++) k[j * 4 + i] = (float)a[i * 4 + j];
    k[16] = (float)rw;  k[17] = (float)rh;
    k[18] = (float)ow;  k[19] = (float)oh;
    k[20] = 1.0f / (float)rw;  k[21] = 1.0f / (float)rh;
    k[22] = 1.0f / (float)ow;  k[23] = 1.0f / (float)oh;
    k[24] = s_sgsr2_jit_px[0]; k[25] = s_sgsr2_jit_px[1];
    k[26] = (float)ow / (float)rw;
    { const double area = (double)ow * (double)oh / ((double)rw * (double)rh);
      double v = area * area * area;
      if (v > 20.0) v = 20.0;
      k[27] = (float)v; }
    /* tan(horizontal fov / 2), from the view's own rows: row y scaled by
     * cot(fov_y / 2) against row w (eng_temporal_inputs of the D3D12 engine). */
    {
        double fov = 1.0;
        const double ry = sqrt(s_sgsr2_view[4] * s_sgsr2_view[4] + s_sgsr2_view[5] * s_sgsr2_view[5] +
                               s_sgsr2_view[6] * s_sgsr2_view[6]);
        const double rw2 = sqrt(s_sgsr2_view[12] * s_sgsr2_view[12] + s_sgsr2_view[13] * s_sgsr2_view[13] +
                                s_sgsr2_view[14] * s_sgsr2_view[14]);
        if (ry > 0.0 && rw2 > 0.0) fov = rw2 / ry;
        k[28] = (float)(fov * (double)rw / (double)rh);
    }
    k[29] = s_sgsr2_still > 5 ? 0.3f : 0.0f;
    k[30] = reset ? 1.0f : 0.0f;
    *(u32*)&k[31] = 0u;
}

static void eng_sgsr2_note_still(const double m[16]);   /* below */

/* ---- the upscale ------------------------------------------------------------
 *
 * `src_handle` is the frame (its internal size), `ow x oh` where it goes in
 * the window. Returns the image to show (a history), 0 when it could not run
 * and the caller keeps the blit. */
static u32 eng_sgsr2_upscale(u32 src_handle, u32 ow, u32 oh, u32* out_handle, int defer_sharpen)
{
    EngObj* src = eng_owner(src_handle);
    if (!src || !out_handle || !ow || !oh) return 0;
    const u32 rw = src->w, rh = src->h;
    if (!rw || !rh) return 0;
    if (!eng_sgsr2_pipelines(VK_FORMAT_R8G8B8A8_UNORM)) return 0;
    if (!s_sgsr2_scene_depth) return 0;
    float vpf[16], pre[3], xff[8];
    if (!rsx_view_frame(vpf, pre, xff)) return 0;
    const u32 z = eng_sgsr2_depth(s_sgsr2_scene_depth, rw, rh);
    if (!z) return 0;
    const u32 mo = eng_present_target_fmt(&s_sgsr2_motion, rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT);
    if (!mo) return 0;
    const u32 h0 = eng_present_target_fmt(&s_sgsr2_hist[0], ow, oh, VK_FORMAT_R8G8B8A8_UNORM);
    const u32 h1 = eng_present_target_fmt(&s_sgsr2_hist[1], ow, oh, VK_FORMAT_R8G8B8A8_UNORM);
    if (!h0 || !h1) return 0;
    const int changed = s_sgsr2_hist_w != ow || s_sgsr2_hist_h != oh ||
                        s_sgsr2_motion_w != rw || s_sgsr2_motion_h != rh;
    s_sgsr2_hist_w = ow; s_sgsr2_hist_h = oh; s_sgsr2_motion_w = rw; s_sgsr2_motion_h = rh;
    /* The history is this frame's only when the last present made one, at
     * this size, and the view was recorded for it. */
    const int reset = !s_sgsr2_have || changed || !s_sgsr2_view_ok ||
                      s_sgsr2_view_present + 1u != s_sgsr2_present;
    const u32 out = s_sgsr2_hist[s_sgsr2_hist_at];
    const u32 prev = s_sgsr2_hist[s_sgsr2_hist_at ^ 1];

    /* The title's matrix is clip = x*c0 + y*c1 + z*c2 + w*c3: its transpose
     * as a column-vector matrix, with the world translation the title applies
     * before it folded in. */
    double m[16], xf[8];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) m[i * 4 + j] = (double)vpf[j * 4 + i];
    for (int i = 0; i < 4; i++)
        m[i * 4 + 3] += m[i * 4] * (double)pre[0] + m[i * 4 + 1] * (double)pre[1] + m[i * 4 + 2] * (double)pre[2];
    for (int i = 0; i < 8; i++) xf[i] = (double)xff[i];
    if (xf[0] == 0.0 || xf[1] == 0.0 || xf[2] == 0.0) return 0;
    /* (x, y, depth, 1) of the convert pass -- the frame's own clip position,
     * which the draws of the view were given with the sub-pixel offset in --
     * -> the same position without the offset -> the title's clip space ->
     * the world -> the last frame's clip space -> its clip position. The
     * convert pass hands the matrix a clip position, not a uv: the mapping it
     * takes out here is the identity but for the offset (the uv form of this
     * chain, uvd and unxf of the D3D12 engine's eng_temporal_inputs, reads a
     * fullscreen pass's uv instead). */
    const double jx = (double)g_rsx_jitter[0], jy = (double)g_rsx_jitter[1];
    const double uvd[16] = { 1.0, 0.0, 0.0, -jx,
                             0.0, 1.0, 0.0, -jy,
                             0.0, 0.0, 1.0, 0.0,
                             0.0, 0.0, 0.0, 1.0 };
    const double unxf[16] = { 1.0 / xf[0], 0.0, 0.0, -xf[4] / xf[0],
                              0.0, 1.0 / xf[1], 0.0, -xf[5] / xf[1],
                              0.0, 0.0, 1.0 / xf[2], -xf[6] / xf[2],
                              0.0, 0.0, 0.0, 1.0 };
    const double rexf[16] = { s_sgsr2_xf[0], 0.0, 0.0, s_sgsr2_xf[4],
                              0.0, s_sgsr2_xf[1], 0.0, s_sgsr2_xf[5],
                              0.0, 0.0, s_sgsr2_xf[2], s_sgsr2_xf[6],
                              0.0, 0.0, 0.0, 1.0 };
    double inv[16], a[16];
    int ok = eng_m4_inverse(m, inv);
    if (ok) {
        eng_m4_mul(unxf, uvd, a);
        eng_m4_mul(inv, a, a);
        eng_m4_mul(s_sgsr2_view, a, a);
        eng_m4_mul(rexf, a, a);
        /* The title drew the last frame with its own offset added to the
         * clip position; the convert pass subtracts this frame's from what it
         * is given, so the two are put back here: the offset of *that* frame
         * after the chain, which is what makes a camera that has not moved
         * reproject to no motion at all (and the history accumulate). */
        a[3] += jx; a[7] += jy;
        if (reset) memset(a, 0, sizeof a), a[0] = a[5] = a[10] = a[15] = 1.0;   /* no history: any matrix */
    }
    if (!ok) return 0;

    eng_sgsr2_note_still(m);
    float k[32];
    eng_sgsr2_constants(k, rw, rh, ow, oh, reset, a);
    { static int lg = -1; static u32 n;
      if (lg < 0) { const char* e = getenv("RSX_SGSR2_LOG"); lg = e ? 40 : 0; }
      if (lg && (n < 12u || !(n % 60u))) {
          fprintf(stderr, "[sgsr2] #%u %ux%u -> %ux%u reset %d still %d jit %.3f %.3f "
                          "m(%.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g)\n",
                  n, rw, rh, ow, oh, reset, s_sgsr2_still,
                  (double)s_sgsr2_jit_px[0], (double)s_sgsr2_jit_px[1],
                  a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[12], a[13], a[14], a[15]);
      }
      n++; }
    eng_helper_constants_at32(k, 128u);
    /* convert: depth + velocity -> motion/depth-clip (a null velocity: none) */
    eng_sgsr2_pass(s_sgsr2_convert_pso, mo, z, 0, 0, 0, 0);
    /* upscale: history (linear), motion (point), the frame's colour (Load) */
    eng_sgsr2_pass(s_sgsr2_upscale_pso, out, prev, ENG_SMP_LINEAR, mo, 0, src_handle);

    /* SGSR2 sharpens nothing of its own, so RSX_UPSCALE_SHARPNESS is FSR 1.0's
     * RCAS over its result. What is kept as the history is the upscale's own
     * output, never the sharpened copy: a sharpened history would sharpen
     * again every frame. */
    u32 shown = out;
    if (!defer_sharpen && rsx_fsr_sharpness_stops() >= 0.0f) {
        const u32 sharp = eng_fsr1_sharpen(out, ow, oh, &s_sgsr2_sharp);
        if (sharp) shown = sharp;
    }

    *out_handle = shown;
    /* this frame is next frame's last */
    memcpy(s_sgsr2_view, m, sizeof s_sgsr2_view);
    memcpy(s_sgsr2_xf, xf, sizeof s_sgsr2_xf);
    s_sgsr2_view_ok = 1;
    s_sgsr2_view_present = s_sgsr2_present;
    s_sgsr2_have = 1;
    s_sgsr2_hist_at ^= 1;
    return shown;
}

/* Whether the camera is still, for the history's floor: the same test the
 * D3D12 engine's temporal path uses (the view's columns against the last
 * frame's). */
static void eng_sgsr2_note_still(const double m[16])
{
    double d = 0.0;
    for (int i = 0; i < 16; i++) d += fabs(m[i] - s_sgsr2_view[i]);
    s_sgsr2_still = d < 1e-4 ? s_sgsr2_still + 1 : 0;
}

/* Snapdragon Game Super Resolution 2 (Qualcomm Innovation Center,
 * BSD-3-Clause -- third_party/sgsr2/LICENSE.txt) on the Vulkan backend's
 * "two sizes" (s_split) temporal pipeline (RSX_UPSCALE=sgsr2, docs/SGSR2.md).
 * Two full-screen fragment passes over the 3D scene drawn at s_scale, followed
 * by s_taa_out_pso into the display buffer's frame-size image (d->out) before
 * the 2D HUD/UI is drawn at full resolution:
 *
 *   convert  kept depth (R32F) + object velocity (RGBA32F, optional) at the
 *            scene's size -> motion and the depth-clip factor (RGBA16F);
 *   upscale  previous unsharpened output (history), that buffer and the
 *            scene's colour -> this frame's SGSR2 output (RGBA8, frame size).
 *            Its output is the next frame's history, so two frame-size images
 *            are used in turn, without any HUD drawn into them.
 *   out      s_taa_out_pso copies and sharpens (RSX_UPSCALE_SHARPNESS) the
 *            history into d->out, over which the title draws its HUD at full
 *            resolution.
 *
 * The temporal part lives in EngUpInfo (recorded on the walker thread in
 * eng_up_info_make -> eng_sgsr2_info_fill): clipToPrevClip (from the title's
 * view of this frame and of the last), the sub-pixel offset the draws of the
 * view took (s_jit_px / g_rsx_jitter, from eng_jitter_next), and reset, set
 * whenever the history cannot be trusted (no last frame, a size change, a
 * present that was skipped, no view recorded). */
#include "../../third_party/sgsr2/sgsr2_hlsl.h"   /* kSgsr2ConvertHLSL, kSgsr2UpscaleHLSL */

/* ---- state ----------------------------------------------------------------- */

static u32 s_sgsr2_motion;              /* RGBA16F, the scene's size */
static u32 s_sgsr2_hist[2];             /* RGBA8, the frame's size */
static int s_sgsr2_hist_at;             /* which of the two is prev (flipped to next) */
static u32 s_sgsr2_hist_frame;          /* present + 1 of the last SGSR2 history */
static u32 s_sgsr2_hist_w, s_sgsr2_hist_h;
static u32 s_sgsr2_motion_w, s_sgsr2_motion_h;
static double s_sgsr2_view[16];         /* the last frame's view, for still-camera check */
static int s_sgsr2_view_ok;
static int s_sgsr2_still;               /* frames the camera has not moved, in a row */

static VkPipeline s_sgsr2_convert_pso, s_sgsr2_upscale_pso;
static VkFormat s_sgsr2_pso_fmt;
static int s_sgsr2_pso_state, s_sgsr2_fail_logged;

/* The two pipelines: the convert pass writes RGBA16F, the upscale pass the
 * history's format (RGBA8, matching r->rt[0] and d->out). */
static int eng_sgsr2_pipelines(VkFormat hist_fmt)
{
    const VkFormat in_fmt = VK_FORMAT_R16G16B16A16_SFLOAT;
    if (s_sgsr2_pso_state && s_sgsr2_pso_fmt == hist_fmt) return s_sgsr2_pso_state > 0;
    if (s_sgsr2_convert_pso || s_sgsr2_upscale_pso) {
        vkDeviceWaitIdle(s_dev);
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
        fprintf(stderr, "[RSX vulkan] SGSR2 upscale (convert + upscale%s)\n",
                g_rsx_motion_on ? ", camera + object motion" : ", camera motion only");
    }
    if (s_sgsr2_pso_state != 1 && !s_sgsr2_fail_logged) {
        s_sgsr2_fail_logged = 1;
        fprintf(stderr, "[RSX vulkan] SGSR2 upscale: its %s pass did not build; "
                        "the scene is enlarged plainly (the glslang log is above)\n",
                s_sgsr2_convert_pso ? "upscale" : "convert");
    }
    return s_sgsr2_pso_state > 0;
}

static u64 eng_sgsr2_memory_bytes(void)
{
    const u32 objs[3] = { s_sgsr2_motion, s_sgsr2_hist[0], s_sgsr2_hist[1] };
    u64 bytes = 0;
    for (u32 i = 0; i < 3; i++) {
        const EngObj* o = eng_obj(objs[i]);
        if (o) bytes += (u64)o->w * o->h * eng_bpp(o->fmt);
    }
    return bytes;
}

static void eng_sgsr2_release_objects(void)
{
    u32* slots[3] = { &s_sgsr2_motion, &s_sgsr2_hist[0], &s_sgsr2_hist[1] };
    for (u32 i = 0; i < 3; i++) {
        if (*slots[i] && eng_obj(*slots[i])) eng_obj_release(NULL, *slots[i]);
        *slots[i] = 0;
    }
    s_sgsr2_hist_at = 0;
    s_sgsr2_hist_frame = 0;
    s_sgsr2_hist_w = s_sgsr2_hist_h = 0;
    s_sgsr2_motion_w = s_sgsr2_motion_h = 0;
    s_sgsr2_view_ok = s_sgsr2_still = 0;
}

static void eng_sgsr2_reset_handles(void)
{
    s_sgsr2_motion = s_sgsr2_hist[0] = s_sgsr2_hist[1] = 0;
    s_sgsr2_hist_at = 0;
    s_sgsr2_hist_frame = 0;
    s_sgsr2_hist_w = s_sgsr2_hist_h = 0;
    s_sgsr2_motion_w = s_sgsr2_motion_h = 0;
    s_sgsr2_view_ok = s_sgsr2_still = 0;
}

static void eng_sgsr2_release_device(void)
{
    if (s_sgsr2_convert_pso) vkDestroyPipeline(s_dev, s_sgsr2_convert_pso, NULL);
    if (s_sgsr2_upscale_pso) vkDestroyPipeline(s_dev, s_sgsr2_upscale_pso, NULL);
    s_sgsr2_convert_pso = s_sgsr2_upscale_pso = VK_NULL_HANDLE;
    s_sgsr2_pso_state = 0;
    s_sgsr2_pso_fmt = VK_FORMAT_UNDEFINED;
    s_sgsr2_fail_logged = 0;
}

/* Whether the camera is still, for the history's floor: the same test the
 * D3D12 engine's temporal path uses (the view's columns against the last
 * frame's). */
static void eng_sgsr2_note_still(const double m[16])
{
    if (!s_sgsr2_view_ok) { s_sgsr2_still = 0; return; }
    double d = 0.0;
    for (int i = 0; i < 16; i++) d += fabs(m[i] - s_sgsr2_view[i]);
    s_sgsr2_still = d < 1e-4 ? s_sgsr2_still + 1 : 0;
}

/* The 144 bytes both passes share (third_party/sgsr2/README.md + activeBounds),
 * with this frame's numbers. `reset` drops the history. */
static void eng_sgsr2_constants(float k[36], const EngUpInfo* u,
                                const double a[16], const double view[16])
{
    const u32 rw = u->rw, rh = u->rh, ow = u->ow, oh = u->oh;
    memset(k, 0, 36 * sizeof(float));
    /* clipToPrevClip: four columns, GLSL mat4 order (clipCol * v). */
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++) k[j * 4 + i] = (float)a[i * 4 + j];
    k[16] = (float)rw;  k[17] = (float)rh;
    k[18] = (float)ow;  k[19] = (float)oh;
    k[20] = 1.0f / (float)rw;  k[21] = 1.0f / (float)rh;
    k[22] = 1.0f / (float)ow;  k[23] = 1.0f / (float)oh;
    k[24] = s_jit_px[0]; k[25] = s_jit_px[1];
    k[26] = (float)ow / (float)rw;
    { const double area = (double)ow * (double)oh / ((double)rw * (double)rh);
      double v = area * area * area;
      if (v > 20.0) v = 20.0;
      k[27] = (float)v; }
    /* tan(horizontal fov / 2), from this frame's view rows: row y scaled by
     * cot(fov_y / 2) against row w (eng_temporal_inputs of the D3D12 engine). */
    {
        double fov = 1.0;
        const double ry = sqrt(view[4] * view[4] + view[5] * view[5] + view[6] * view[6]);
        const double rw2 = sqrt(view[12] * view[12] + view[13] * view[13] + view[14] * view[14]);
        if (ry > 0.0 && rw2 > 0.0) fov = rw2 / ry;
        k[28] = (float)(fov * (double)rw / (double)rh);
    }
    k[29] = s_sgsr2_still > 5 ? 0.3f : 0.0f;
    k[30] = u->reset ? 1.0f : 0.0f;
    *(u32*)&k[31] = 0u;
    k[32] = (float)u->ax0; k[33] = (float)u->ay0;
    k[34] = (float)u->ax1; k[35] = (float)u->ay1;
}

/* Record-time setup (walker thread): allocate/resize SGSR2's targets and
 * fill EngUpInfo with its motion matrix and constant buffer. */
static int eng_sgsr2_info_fill(EngUpInfo* u, const double m[16], const double ml[16],
                               const double inv[16], const double unxf[16],
                               const double rexf[16], int have_last)
{
    const u32 rw = u->rw, rh = u->rh, ow = u->ow, oh = u->oh;
    const u32 mo = eng_up_target(&s_sgsr2_motion, VK_FORMAT_R16G16B16A16_SFLOAT, rw, rh, 0);
    const u32 hp = eng_up_target(&s_sgsr2_hist[s_sgsr2_hist_at], VK_FORMAT_R8G8B8A8_UNORM, ow, oh, 0);
    const u32 hn = eng_up_target(&s_sgsr2_hist[!s_sgsr2_hist_at], VK_FORMAT_R8G8B8A8_UNORM, ow, oh, 0);
    if (!mo || !hp || !hn) return 0;

    const int changed = s_sgsr2_hist_w != ow || s_sgsr2_hist_h != oh ||
                        s_sgsr2_motion_w != rw || s_sgsr2_motion_h != rh;
    s_sgsr2_hist_w = ow; s_sgsr2_hist_h = oh;
    s_sgsr2_motion_w = rw; s_sgsr2_motion_h = rh;

    if (!have_last || changed || !(s_sgsr2_hist_frame && s_sgsr2_hist_frame == s_present_no))
        u->reset = 1;

    /* (x, y, depth, 1) of the convert pass -- the scene's clip position, which
     * was rendered with the sub-pixel offset in -- -> unjittered clip -> title
     * clip -> world -> last frame's clip -> last frame's host clip position.
     * Then re-apply this frame's offset homogeneously (row0 += jx * row3,
     * row1 += jy * row3) so screenPos - preScreen cancels jitter at any w. */
    const double jx = (double)g_rsx_jitter[0], jy = (double)g_rsx_jitter[1];
    const double uvd[16] = { 1.0, 0.0, 0.0, -jx,
                             0.0, 1.0, 0.0, -jy,
                             0.0, 0.0, 1.0, 0.0,
                             0.0, 0.0, 0.0, 1.0 };
    double a[16];
    if (u->reset) {
        memset(a, 0, sizeof a);
        a[0] = a[5] = a[10] = a[15] = 1.0;
        s_sgsr2_still = 0;
    } else {
        eng_m4_mul(unxf, uvd, a);
        eng_m4_mul(inv, a, a);
        eng_m4_mul(ml, a, a);
        eng_m4_mul(rexf, a, a);
        for (int j = 0; j < 4; j++) {
            a[j]     += jx * a[12 + j];
            a[4 + j] += jy * a[12 + j];
        }
        memcpy(s_sgsr2_view, ml, sizeof s_sgsr2_view);
        s_sgsr2_view_ok = 1;
        eng_sgsr2_note_still(m);
    }
    memcpy(s_sgsr2_view, m, sizeof s_sgsr2_view);
    s_sgsr2_view_ok = 1;

    u->mv = mo;
    u->hist_prev = hp;
    u->hist_next = hn;
    eng_sgsr2_constants(u->sgsr2_k, u, a, m);
    s_sgsr2_hist_at = !s_sgsr2_hist_at;
    s_sgsr2_hist_frame = s_present_no + 1u;

    { static int lg = -1; static u32 n;
      if (lg < 0) { const char* e = getenv("RSX_SGSR2_LOG"); lg = e ? 40 : 0; }
      if (lg && (n < 12u || !(n % 60u))) {
          fprintf(stderr, "[sgsr2] #%u %ux%u -> %ux%u reset %d still %d jit %.3f %.3f own %d "
                          "m(%.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g | %.4g %.4g %.4g %.4g)\n",
                  n, rw, rh, ow, oh, u->reset, s_sgsr2_still,
                  (double)s_jit_px[0], (double)s_jit_px[1], u->own != 0,
                  a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[12], a[13], a[14], a[15]);
      }
      n++; }
    return 1;
}

/* A full-screen pass into `dst_h` with up to three textures, each with the
 * sampler its unit wants (SGSR2's upscale: the history linear, the motion
 * point; the frame's colour and the depth are read with Load), reading the
 * shared cbuffer from ENG_CB_UP at `cb_off`. Encode time. */
static int eng_sgsr2_pass(VkPipeline pso, u32 dst_h, u32 ta, int sa, u32 tb, int sb, u32 tc, u32 cb_off)
{
    EngObj* dst = eng_obj(dst_h);
    EngObj* a = ta ? eng_owner(ta) : NULL;
    EngObj* b = tb ? eng_owner(tb) : NULL;
    EngObj* c = tc ? eng_owner(tc) : NULL;
    if (!dst || !dst->img || !pso) return 0;
    if ((ta && !a) || (tb && !b) || (tc && !c)) return 0;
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
    st_eds_default();
    st_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    const int ok = eng_helper_set3(a, sa, b, sb, c, ENG_CB_UP, cb_off);
    if (ok) vkCmdDraw(s_cmd, 3, 1, 0, 0);
    render_end();
    return ok;
}

/* Encode-time SGSR2 upscale (ENG_REC_UPSCALE): convert -> upscale into
 * hist_next (unsharpened history) -> sharpen/output via s_taa_out_pso into
 * r->resolve_dst (d->out) before the title draws its 2D HUD. */
static int eng_up_sgsr2(const EngRecord* r, const EngUpInfo* u)
{
    if (!u->hist_prev || !u->hist_next || !u->mv || !u->zkeep) return 0;
    if (!s_sgsr2_convert_pso || !s_sgsr2_upscale_pso || !s_taa_out_pso) return 0;
    const u32 off = eng_up_constants(u->sgsr2_k, 36);
    if (off == ~0u) return 0;
    if (u->reset) {
        EngObj* po = eng_obj(u->hist_prev);
        if (po && po->img) {
            render_end();
            obj_layout(po, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            bar_flush();
            const VkClearColorValue zero = { { 0.0f, 0.0f, 0.0f, 0.0f } };
            const VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdClearColorImage(s_cmd, po->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
            s_bar_global = 1;
        }
    }
    if (!eng_sgsr2_pass(s_sgsr2_convert_pso, u->mv, u->zkeep, 0, u->own, 0, 0, off)) return 0;
    if (!eng_sgsr2_pass(s_sgsr2_upscale_pso, u->hist_next, u->hist_prev, ENG_SMP_LINEAR, u->mv, 0, r->rt[0], off)) return 0;
    const float ko[4] = { rsx_upscale_sharpness_amount(), 0.0f, 0.0f, 0.0f };
    return eng_up_pass(s_taa_out_pso, r->resolve_dst, &u->hist_next, 1, ko, 4);
}

/* FidelityFX Super Resolution 1.0 (AMD, MIT -- third_party/fsr1/LICENSE.txt)
 * for the Vulkan present path: EASU, the spatial upscale, then RCAS, the
 * sharpening pass, over a frame drawn smaller than its place in the window
 * (RSX_UPSCALE=fsr). The Direct3D 12 engine runs the same two helper passes
 * (eng_fsr1_constants and its use in rsx_d3d12_engine.c); the shader text is
 * the vendored ffx_a.h + ffx_fsr1.h, compiled here by glslang with the same
 * register conventions as the other present passes: t0 the frame, s0 a
 * linear clamp sampler, b1 the four float4s of constants the caller stages
 * through eng_helper_constants. */
#include "../../third_party/fsr1/fsr1_hlsl.h"   /* kFsr1FfxA, kFsr1FfxFsr1 */

/* FSR 1.0's constants as ffx_fsr1.h's FsrEasuCon and FsrRcasCon make them:
 * ec for EASU from iw x ih to uw x uh, rc for RCAS (RSX_FSR_SHARPNESS, in
 * stops of less sharpening; 0.25 as the effect's own default). The frame is
 * mapped whole: no viewport offset, and the input's size is its viewport's. */
static void eng_fsr1_constants(u32 iwu, u32 ihu, u32 uw, u32 uh, float ec[16], float rc[16])
{
    /* RSX_UPSCALE_SHARPNESS as RCAS's stops (rsx_draw_engine.c); negative when
     * the sharpening is off, and then the pass is not run (eng_fsr1_upscale) */
    const float sharp = rsx_fsr_sharpness_stops();
    const float iw = (float)iwu, ih = (float)ihu;
    const float e[16] = { iw / (float)uw, ih / (float)uh, 0.5f * iw / (float)uw - 0.5f, 0.5f * ih / (float)uh - 0.5f,
                          1.0f / iw, 1.0f / ih, 1.0f / iw, -1.0f / ih,
                          -1.0f / iw, 2.0f / ih, 1.0f / iw, 2.0f / ih,
                          0.0f, 4.0f / ih, 0.0f, 0.0f };
    memcpy(ec, e, sizeof e);
    memset(rc, 0, 16 * sizeof(float));
    rc[0] = (float)pow(2.0, -(double)(sharp < 0.0f ? 0.0f : sharp));
}

/* The shaders: the vendored headers' text between a head that selects their
 * HLSL path and the two glue functions they expect, then one entry point per
 * pass (both are compiled from the same ffx text, as on Direct3D 12). The
 * entry is `main` -- what the Vulkan engine's eng_module compiles -- and the
 * frame is RGBA8, as the present targets are. */
static const char kFsr1Head[] = "#define A_GPU 1\n#define A_HLSL 1\n";
static const char kFsr1Mid[] =
    "cbuffer FsrConstants : register(b1) { uint4 fc0; uint4 fc1; uint4 fc2; uint4 fc3; };\n"
    "Texture2D<float4> src : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "#define FSR_EASU_F 1\n"
    "#define FSR_RCAS_F 1\n"
    "AF4 FsrEasuRF(AF2 p) { return src.GatherRed(smp, p, ASU2(0, 0)); }\n"
    "AF4 FsrEasuGF(AF2 p) { return src.GatherGreen(smp, p, ASU2(0, 0)); }\n"
    "AF4 FsrEasuBF(AF2 p) { return src.GatherBlue(smp, p, ASU2(0, 0)); }\n"
    "AF4 FsrRcasLoadF(ASU2 p) { return src.Load(int3(p, 0)); }\n"
    "void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n";
static const char kFsr1EasuTail[] =
    "float4 main(VSOut i) : SV_Target {\n"
    "    AF3 c; FsrEasuF(c, AU2(i.pos.xy), fc0, fc1, fc2, fc3); return float4(c, 1.0);\n"
    "}\n";
static const char kFsr1RcasTail[] =
    "float4 main(VSOut i) : SV_Target {\n"
    "    AF1 r, g, b; FsrRcasF(r, g, b, AU2(i.pos.xy), fc0); return float4(r, g, b, 1.0);\n"
    "}\n";

/* Head + ffx_a + glue + ffx_fsr1 + `tail`, malloc'd for eng_module. */
static char* eng_fsr1_text(const char* tail)
{
    const char* part[5] = { kFsr1Head, kFsr1FfxA, kFsr1Mid, kFsr1FfxFsr1, tail };
    const size_t len[5] = { sizeof kFsr1Head - 1, sizeof kFsr1FfxA - 1, sizeof kFsr1Mid - 1,
                            sizeof kFsr1FfxFsr1 - 1, strlen(tail) };
    size_t n = 0;
    for (int i = 0; i < 5; i++) n += len[i];
    char* t = (char*)malloc(n + 1);
    if (!t) return NULL;
    char* w = t;
    for (int i = 0; i < 5; i++) { memcpy(w, part[i], len[i]); w += len[i]; }
    *w = 0;
    return t;
}

/* The two pipelines, made on the first present that needs them and kept for
 * the target format they were built against (the present targets are RGBA8,
 * so this is one build). state: 0 not made, 1 made, -1 could not be made --
 * a failure is not retried, and the caller keeps the blit. */
static VkPipeline s_fsr1_easu_pso, s_fsr1_rcas_pso;
static VkFormat s_fsr1_pso_fmt;
static int s_fsr1_pso_state, s_fsr1_fail_logged;
static int eng_fsr1_pipelines(VkFormat fmt)
{
    if (s_fsr1_pso_state && s_fsr1_pso_fmt == fmt) return s_fsr1_pso_state > 0;
    if (s_fsr1_easu_pso || s_fsr1_rcas_pso) {
        /* Another target format: the pipelines' only render target was the
         * old one's. Nothing records with them at a format change in practice;
         * wait so a submit still using them is done. */
        vkDeviceWaitIdle(s_dev);
        if (s_fsr1_easu_pso) vkDestroyPipeline(s_dev, s_fsr1_easu_pso, NULL);
        if (s_fsr1_rcas_pso) vkDestroyPipeline(s_dev, s_fsr1_rcas_pso, NULL);
        s_fsr1_easu_pso = s_fsr1_rcas_pso = VK_NULL_HANDLE;
    }
    s_fsr1_pso_state = -1; s_fsr1_pso_fmt = fmt;
    char* te = eng_fsr1_text(kFsr1EasuTail);
    char* tr = eng_fsr1_text(kFsr1RcasTail);
    if (te && tr) {
        const VkShaderModule pe = eng_module(te, RSX_SPV_STAGE_FRAGMENT, "fsr easu");
        const VkShaderModule pr = eng_module(tr, RSX_SPV_STAGE_FRAGMENT, "fsr rcas");
        if (pe && pr) {
            s_fsr1_easu_pso = eng_helper_pso(pe, fmt);
            s_fsr1_rcas_pso = eng_helper_pso(pr, fmt);
        }
        if (s_fsr1_easu_pso && s_fsr1_rcas_pso) {
            s_fsr1_pso_state = 1;
            fprintf(stderr, "[RSX vulkan] FSR 1.0 present upscale (EASU + RCAS)\n");
        }
    }
    free(te); free(tr);
    if (s_fsr1_pso_state != 1 && !s_fsr1_fail_logged) {
        s_fsr1_fail_logged = 1;
        fprintf(stderr, "[RSX vulkan] FSR 1.0 present upscale: its %s pass did not build; "
                        "the frame keeps the filtered blit (the glslang log is above)\n",
                s_fsr1_easu_pso ? "RCAS" : "EASU");
    }
    return s_fsr1_pso_state > 0;
}

/* The upscale: EASU from src_handle into a dst_w x dst_h target, RCAS into a
 * second of that size (the one returned). `defer_sharpen` leaves RCAS to the
 * caller, which runs it while the frame goes into the window (the swap pass,
 * eng_swap_rcas_pass): EASU's output is returned then, and the second target
 * is not made. 0 when a target or a pipeline is not there, so the caller can
 * fall back to the blit. */
static u32 s_fsr1_a_obj, s_fsr1_b_obj;   /* the two intermediates */
static u32 eng_fsr1_upscale(u32 src_handle, u32 dst_w, u32 dst_h, u32* out_handle, int defer_sharpen)
{
    if (!src_handle || !out_handle || !dst_w || !dst_h) return 0;
    const EngObj* src = eng_owner(src_handle);
    if (!src || !eng_fsr1_pipelines(VK_FORMAT_R8G8B8A8_UNORM)) return 0;
    const u32 ta = eng_present_target(&s_fsr1_a_obj, dst_w, dst_h);
    if (!ta) return 0;
    const u32 tb = defer_sharpen ? ta : eng_present_target(&s_fsr1_b_obj, dst_w, dst_h);
    if (!tb) return 0;
    float ec[16], rc[16];
    eng_fsr1_constants(src->w, src->h, dst_w, dst_h, ec, rc);
    /* Both passes are recorded before the submit runs, so their constant
     * blocks go to different addresses of this frame's slot (see
     * eng_helper_constants_at). */
    eng_helper_constants_at(ec, 16, 0u);
    eng_present_pass(s_fsr1_easu_pso, src_handle, ta);
    *out_handle = ta;
    if (defer_sharpen) return ta;                                         /* RCAS in the swap pass */
    if (rc[0] >= 0.999f && rsx_fsr_sharpness_stops() < 0.0f) return ta;   /* sharpening off: EASU alone */
    eng_helper_constants_at(rc, 16, 64u);
    eng_present_pass(s_fsr1_rcas_pso, ta, tb);
    *out_handle = tb;
    return tb;
}

/* RCAS alone over an image of any size, for an upscaler that has no
 * sharpening of its own (SGSR2): `src_h` into a present target `w` x `h`
 * of the same size, which is returned; 0 when it cannot (the caller keeps
 * its own image, unsharpened). */
static u32 eng_fsr1_sharpen(u32 src_h, u32 w, u32 h, u32* slot)
{
    const EngObj* src = eng_owner(src_h);
    if (!src || !w || !h || !eng_fsr1_pipelines(src->fmt)) return 0;
    const u32 dst = eng_present_target_fmt(slot, w, h, src->fmt);
    if (!dst) return 0;
    float ec[16], rc[16];
    eng_fsr1_constants(src->w, src->h, w, h, ec, rc);
    eng_helper_constants_at(rc, 16, 64u);
    eng_present_pass(s_fsr1_rcas_pso, src_h, dst);
    return dst;
}

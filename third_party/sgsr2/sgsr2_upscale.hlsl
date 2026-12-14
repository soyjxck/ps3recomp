// Snapdragon Game Super Resolution 2 (SGSR2), 2-pass fragment variant.
// Pass 2 of 2: upscale. History + motion/depth-clip + colour -> upscaled colour.
//
// Ported from sgsr/v2/include/glsl_2_pass_fs/sgsr2_upscale.fs
// (Qualcomm Innovation Center, Inc., BSD-3-Clause -- ../../LICENSE).
// Changes for this port:
//   * GLSL -> HLSL for glslang; fullscreen triangle instead of a vertex buffer.
//   * texelFetch() taps are clamped to the image (GLSL leaves them undefined
//     outside it).
//   * The upstream 4 corner taps guarded by "if (false)" stay out.
//   * REQUEST_NDC_Y_UP is folded in: PrevUV.y uses +0.5 * motion.y.

struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut vs_main(uint vid : SV_VertexID) {
    float2 p = float2((vid << 1) & 2, vid & 2);
    VSOut o; o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0); o.uv = float2(p.x, 1.0 - p.y); return o;
}

cbuffer Sgsr2Params : register(b1) {
    float4 clipCol0;           // clipToPrevClip's columns (GLSL mat4 order):
    float4 clipCol1;           //   clipCol0 * x + clipCol1 * y
    float4 clipCol2;           //   + clipCol2 * z + clipCol3
    float4 clipCol3;
    float2 renderSize;         // scene size, pixels
    float2 outputSize;         // upscaled size, pixels
    float2 renderSizeRcp;      // 1 / renderSize
    float2 outputSizeRcp;      // 1 / outputSize
    float2 jitterOffset;       // this frame's sub-pixel offset, pixels
    float2 scaleRatio;         // x: output/render width, y: (area ratio)^3
    float  cameraFovAngleHor;  // tan(horizontal fov / 2), radians
    float  minLerpContribution;// 2-pass history weight floor (0.3 when still)
    float  reset;              // 1: drop the history
    uint   bSameCamera;        // camera unchanged since the last frame
    float4 activeBounds;       // inclusive active scene bounds (ax0, ay0, ax1, ay1)
};

Texture2D<float4> PrevOutput  : register(t0);   // last frame's output, outputSize
Texture2D<float4> MotionDepth : register(t1);   // pass 1, renderSize: motion.xy, depthclip.z
Texture2D<float4> InputColor  : register(t2);   // this frame's scene, renderSize
// The engine's descriptor set has one sampler *array* at register s0 (the
// shifts put s0 at binding 32, and there is no single binding at 33): the two
// samplers are two entries of it. 0 is the one the history is read with
// (linear), 1 the one for the motion buffer (point): each takes its texture's
// unit -- rsx_vulkan_sgsr2.inc sets the key so.
SamplerState Clamp[2] : register(s0);
#define LinearClamp Clamp[0]
#define PointClamp  Clamp[1]

static float FastLanczos(float base) {
    const float y = base - 1.0;
    const float y2 = y * y;
    return (0.75 * y + y2) * y2;
}
static int2 ActiveMin() {
    return (activeBounds.z > activeBounds.x && activeBounds.w > activeBounds.y)
         ? int2(activeBounds.xy) : int2(0, 0);
}
static int2 ActiveMax() {
    return (activeBounds.z > activeBounds.x && activeBounds.w > activeBounds.y)
         ? int2(activeBounds.zw) : int2(renderSize) - 1;
}
static int2 ClampTap(int2 p) {
    return clamp(p, ActiveMin(), ActiveMax());
}

float4 main(VSOut i) : SV_Target {
    const float biasmaxViewportXScale = scaleRatio.x;
    const float scalefactor = scaleRatio.y;

    const float2 uv = i.uv;
    const float2 jitterUv = clamp(uv + jitterOffset * renderSizeRcp, 0.0, 1.0);
    const int2 inputPos = ClampTap(int2(jitterUv * renderSize));

    const float2 mdaUv = clamp(jitterUv, (float2(ActiveMin()) + 0.5) * renderSizeRcp,
                                         (float2(ActiveMax()) + 0.5) * renderSizeRcp);
    const float3 mda = MotionDepth.SampleLevel(PointClamp, mdaUv, 0.0).xyz;
    const float2 motion = mda.xy;
    const float depthfactor = mda.z;

    // REQUEST_NDC_Y_UP: motion is current - previous in clip space (y up).
    const float2 prevUv = clamp(float2(-0.5 * motion.x + uv.x, 0.5 * motion.y + uv.y), 0.0, 1.0);
    const float3 historyColor = PrevOutput.SampleLevel(LinearClamp, prevUv, 0.0).xyz;

    // Upsample and compute the box, as upstream: 5 taps of a fast Lanczos,
    // weighted by a depth/motion-scaled kernel, and their weighted box.
    const float biasmax = biasmaxViewportXScale;
    const float biasmin = max(1.0, 0.3 + 0.3 * biasmax);
    const float biasfactor = 0.25 * depthfactor;
    float kernelbias = lerp(biasmax, biasmin, biasfactor);
    const float motionViewportLen = length(motion * outputSize);
    const float curvebias = lerp(-2.0, -3.0, clamp(motionViewportLen * 0.02, 0.0, 1.0));

    const float2 srcpos = float2(inputPos) + 0.5 - jitterOffset;
    const float2 srcposSrcOutputPos = srcpos - uv * renderSize;
    kernelbias *= 0.5;
    const float kernelbias2 = kernelbias * kernelbias;

    float3 rectboxmin, rectboxmax;
    float3 rectboxcenter = 0.0, rectboxvar = 0.0;
    float rectboxweight = 0.0;
    float4 upsampledcw = 0.0;

    {
        const float3 samplecolor = InputColor.Load(int3(ClampTap(inputPos + int2(0, 1)), 0)).xyz;
        const float2 baseoffset = srcposSrcOutputPos + float2(0.0, 1.0);
        const float baseoffsetDot = dot(baseoffset, baseoffset);
        const float weight = FastLanczos(clamp(baseoffsetDot * kernelbias2, 0.0, 1.0));
        upsampledcw += float4(samplecolor * weight, weight);
        const float boxweight = exp(baseoffsetDot * curvebias);
        rectboxmin = samplecolor;
        rectboxmax = samplecolor;
        const float3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += samplecolor * wsample;
        rectboxweight += boxweight;
    }
    {
        const float3 samplecolor = InputColor.Load(int3(ClampTap(inputPos + int2(1, 0)), 0)).xyz;
        const float2 baseoffset = srcposSrcOutputPos + float2(1.0, 0.0);
        const float baseoffsetDot = dot(baseoffset, baseoffset);
        const float weight = FastLanczos(clamp(baseoffsetDot * kernelbias2, 0.0, 1.0));
        upsampledcw += float4(samplecolor * weight, weight);
        const float boxweight = exp(baseoffsetDot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        const float3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += samplecolor * wsample;
        rectboxweight += boxweight;
    }
    {
        const float3 samplecolor = InputColor.Load(int3(ClampTap(inputPos + int2(-1, 0)), 0)).xyz;
        const float2 baseoffset = srcposSrcOutputPos + float2(-1.0, 0.0);
        const float baseoffsetDot = dot(baseoffset, baseoffset);
        const float weight = FastLanczos(clamp(baseoffsetDot * kernelbias2, 0.0, 1.0));
        upsampledcw += float4(samplecolor * weight, weight);
        const float boxweight = exp(baseoffsetDot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        const float3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += samplecolor * wsample;
        rectboxweight += boxweight;
    }
    {
        const float3 samplecolor = InputColor.Load(int3(ClampTap(inputPos), 0)).xyz;
        const float2 baseoffset = srcposSrcOutputPos;
        const float baseoffsetDot = dot(baseoffset, baseoffset);
        const float weight = FastLanczos(clamp(baseoffsetDot * kernelbias2, 0.0, 1.0));
        upsampledcw += float4(samplecolor * weight, weight);
        const float boxweight = exp(baseoffsetDot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        const float3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += samplecolor * wsample;
        rectboxweight += boxweight;
    }
    {
        const float3 samplecolor = InputColor.Load(int3(ClampTap(inputPos + int2(0, -1)), 0)).xyz;
        const float2 baseoffset = srcposSrcOutputPos + float2(0.0, -1.0);
        const float baseoffsetDot = dot(baseoffset, baseoffset);
        const float weight = FastLanczos(clamp(baseoffsetDot * kernelbias2, 0.0, 1.0));
        upsampledcw += float4(samplecolor * weight, weight);
        const float boxweight = exp(baseoffsetDot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        const float3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += samplecolor * wsample;
        rectboxweight += boxweight;
    }

    rectboxweight = 1.0 / rectboxweight;
    rectboxcenter *= rectboxweight;
    rectboxvar = sqrt(abs(rectboxvar * rectboxweight - rectboxcenter * rectboxcenter));

    upsampledcw.xyz = clamp(upsampledcw.xyz / upsampledcw.w, rectboxmin - 0.075, rectboxmax + 0.075);
    upsampledcw.w = upsampledcw.w * (1.0 / 3.0);

    float baseupdate = 1.0 - depthfactor;
    baseupdate = min(baseupdate, lerp(baseupdate, upsampledcw.w * 10.0, clamp(10.0 * motionViewportLen, 0.0, 1.0)));
    baseupdate = min(baseupdate, lerp(baseupdate, upsampledcw.w, clamp(motionViewportLen * 0.05, 0.0, 1.0)));
    float basealpha = baseupdate;

    const float EPSILON = 1.192e-07;
    const float boxscale = max(depthfactor, clamp(motionViewportLen * 0.05, 0.0, 1.0));
    const float boxsize = lerp(scalefactor, 1.0, boxscale);
    const float3 sboxvar = rectboxvar * boxsize;
    const float3 boxmin = rectboxcenter - sboxvar;
    const float3 boxmax = rectboxcenter + sboxvar;
    rectboxmax = min(rectboxmax, boxmax);
    rectboxmin = max(rectboxmin, boxmin);

    const float3 clampedcolor = clamp(historyColor, rectboxmin, rectboxmax);
    float startLerpValue = minLerpContribution;
    if (abs(mda.x) + abs(mda.y) > 0.000001) startLerpValue = 0.0;
    const float lerpcontribution = (any(rectboxmin > historyColor) || any(historyColor > rectboxmax)) ? startLerpValue : 1.0;

    const float3 resolvedHistory = lerp(clampedcolor, historyColor, clamp(lerpcontribution, 0.0, 1.0));
    const float basemin = min(basealpha, 0.1);
    basealpha = lerp(basemin, basealpha, clamp(lerpcontribution, 0.0, 1.0));

    const float alphasum = max(EPSILON, basealpha + upsampledcw.w);
    const float alpha = clamp(upsampledcw.w / alphasum + reset, 0.0, 1.0);

    return float4(lerp(resolvedHistory, upsampledcw.xyz, alpha), 0.0);
}

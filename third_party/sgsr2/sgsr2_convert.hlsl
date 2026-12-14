// Snapdragon Game Super Resolution 2 (SGSR2), 2-pass fragment variant.
// Pass 1 of 2: convert. Depth + velocity -> motion / depth-clip buffer.
//
// Ported from sgsr/v2/include/glsl_2_pass_fs/sgsr2_convert.fs
// (Qualcomm Innovation Center, Inc., BSD-3-Clause -- ../../LICENSE).
// Changes for this port:
//   * GLSL -> HLSL for glslang; fullscreen triangle instead of a vertex buffer.
//   * textureGather() replaced by explicit Load taps: the gather component
//     order is not the same in every HLSL compiler, and the 4x4 block the
//     four gathers cover is written out directly.
//   * InputVelocity is the port's raw float2 motion (previous - current, in
//     UV, y down) rather than an encoded 16-bit pair (SGSR2_VELOCITY_UV).
//     A zero vector means "no object motion" and falls back to depth
//     reprojection, as an unwritten encoded velocity does upstream.
//   * Loads are clamped to the texture: GLSL texelFetch() outside the image
//     is undefined, a clamped tap is not.

#define SGSR2_VELOCITY_UV 1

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

Texture2D<float>  InputDepth    : register(t0);
Texture2D<float2> InputVelocity : register(t1);

static int2 ClampTap(int2 p) {
    const int2 bmin = (activeBounds.z > activeBounds.x && activeBounds.w > activeBounds.y)
                    ? int2(activeBounds.xy) : int2(0, 0);
    const int2 bmax = (activeBounds.z > activeBounds.x && activeBounds.w > activeBounds.y)
                    ? int2(activeBounds.zw) : int2(renderSize) - 1;
    return clamp(p, bmin, bmax);
}
static float DepthTap(int2 p) {
    return InputDepth.Load(int3(ClampTap(p), 0));
}
static float Min4(float a, float b, float c, float d) {
    return min(min(a, b), min(c, d));
}

float4 main(VSOut i) : SV_Target {
    const int2 ip = int2(i.uv * renderSize);

    // The 4x4 block the upstream textureGather() taps cover, written out.
    //   a b c d      rows y = ip.y - 1 .. ip.y + 2
    //   e f g h      columns x = ip.x - 1 .. ip.x + 2
    //   i j k l
    //   m n o p
    const float a = DepthTap(ip + int2(-1, -1)), b = DepthTap(ip + int2(0, -1));
    const float c = DepthTap(ip + int2( 1, -1)), d = DepthTap(ip + int2(2, -1));
    const float e = DepthTap(ip + int2(-1,  0)), f = DepthTap(ip + int2(0,  0));
    const float g = DepthTap(ip + int2( 1,  0)), h = DepthTap(ip + int2(2,  0));
    const float ii = DepthTap(ip + int2(-1, 1)), j = DepthTap(ip + int2(0, 1));
    const float k = DepthTap(ip + int2( 1,  1)), l = DepthTap(ip + int2(2, 1));
    const float m = DepthTap(ip + int2(-1,  2)), n = DepthTap(ip + int2(0, 2));
    const float o = DepthTap(ip + int2( 1,  2)), p = DepthTap(ip + int2(2, 2));

    // The four texels around the centre pixel (upstream maxC).
    const float maxC = Min4(f, g, j, k);
    // The 3x3 block around the centre: the nearest surface, for reprojection.
    const float near9 = min(maxC, min(min(a, b), min(c, min(e, ii))));
    // Each gather's four-tap minimum (upstream btmLeft4 .. topRight4).
    const float q0 = Min4(m, n, ii, j);
    const float q1 = Min4(o, p, k, l);
    const float q2 = Min4(e, f, a, b);
    const float q3 = Min4(g, h, c, d);

    float depthclip = 0.0;
    if (maxC < 1.0 - 1.0e-05) {
        const float Wdepth =
            clamp((1.37e-05 * cameraFovAngleHor * length(renderSize) * (1.0 - maxC)) / (abs(maxC - q0) + 1.19e-07), 0.0, 1.0) +
            clamp((1.37e-05 * cameraFovAngleHor * length(renderSize) * (1.0 - maxC)) / (abs(maxC - q1) + 1.19e-07), 0.0, 1.0) +
            clamp((1.37e-05 * cameraFovAngleHor * length(renderSize) * (1.0 - maxC)) / (abs(maxC - q2) + 1.19e-07), 0.0, 1.0) +
            clamp((1.37e-05 * cameraFovAngleHor * length(renderSize) * (1.0 - maxC)) / (abs(maxC - q3) + 1.19e-07), 0.0, 1.0);
        depthclip = clamp(1.0 - Wdepth * 0.25, 0.0, 1.0);
    }

    float2 motion;
#if SGSR2_VELOCITY_UV
    const float2 velocity = InputVelocity.Load(int3(ClampTap(ip), 0)).xy;
    if (any(velocity != 0.0)) {
        // UV (y down), previous - current -> clip-space NDC (y up),
        // current - previous. REQUEST_NDC_Y_UP is folded in here.
        motion = float2(-2.0 * velocity.x, 2.0 * velocity.y);
    } else
#endif
    {
        // Screen position of this pixel in Vulkan's Y-up clip space, the
        // sub-pixel offset taken out: the same convention as the port's
        // ps_motion (rsx_temporal_passes.h).
        const float2 screenPos = float2(2.0 * i.uv.x - 1.0, 1.0 - 2.0 * i.uv.y);
        const float4 preClip = clipCol0 * screenPos.x + clipCol1 * screenPos.y + clipCol2 * near9 + clipCol3;
        const float2 preScreen = preClip.xy / max(preClip.w, 1.0e-30);
        motion = screenPos - preScreen;
    }

    return float4(motion, depthclip, 0.0);
}

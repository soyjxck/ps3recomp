/* Passes for the temporal upscalers (RSX_UPSCALE=taa and the vendors'
 * libraries; rsx_d3d12_engine.c), HLSL. Fullscreen triangle as the present
 * passes: s0 point/clamp, s1 linear/clamp, constants at b0.
 *
 * ps_motion: screen-space motion of each pixel of the scene from its depth
 * and the view's matrices, for a title that renders no motion of its own.
 * t0 is the scene's depth target (standard Z); the constants hold three rows
 * of the matrix that takes (u, v, depth, 1) of this frame -- its sub-pixel
 * offset taken out -- to the same point's clip position (x, y, w) in the
 * previous frame's view, and the offset in UV. The result is where the pixel
 * was minus where it is, in UV of the frame (x right, y down), without either
 * frame's sub-pixel offset: what the libraries call motion vectors, at the
 * scene's size. That is the camera's motion; where a surface's own was drawn
 * (t1: kVelocityPS's output for the frame, when k3.z is set) and is still the
 * surface in front (its depth is this pixel's, within k3.w), that is taken
 * instead.
 *
 * kVelocityPS: the pixel shader of an "again" draw (rsx_d3d12_engine.c, object
 * motion): the vertex program was run on this frame's constants and on the
 * last frame's; the result is where the surface was minus where it is, in
 * UV, with its depth, and 1 in alpha.
 *
 * ps_taa: the engine's own accumulation, at the frame's size. t0 the scene
 * (drawn with this frame's sub-pixel offset), t1 the last result, t2 the
 * motion, t3 the depth. Each output pixel takes the scene sample nearest to
 * it, weighted by how near it fell this frame, and the last result from where
 * the pixel was (the motion of the nearest surface in a 3x3 neighbourhood),
 * clamped to the range of the scene's 3x3 neighbourhood in YCoCg, so a
 * history that no longer belongs is pulled to the present.
 *
 * ps_taa_out: the accumulated picture into the frame, sharpened a little:
 * the contrast-adaptive cross of FSR 1.0's second pass (RCAS; AMD, MIT,
 * third_party/fsr1), without its noise test. A vendor's library (linear
 * light in, linear light out) is given the scene by ps_up_in, and its result
 * comes back through ps_taa_out with k0.y set: each tap encoded first.
 *
 * ps_cover, ps_cover_take: for frame generation, which is given the frame as
 * it was before the title's interface: where the interface covers the whole
 * scene (a loading screen, a fade), that picture becomes the frame itself
 * (rsx_d3d12_engine.c, eng_fg_cover).
 *
 * With an HDR back buffer the upscaler works on the HDR picture. ps_up_in_hdr
 * makes it from the scene's 8-bit frame and the composite's HDR plane exactly
 * as the HDR present would show each pixel (kPresentHdrHLSL's texel: k0 its
 * hdr constants, k1 its hdr2), linear light with 1 at SDR white. ps_up_out_hdr
 * turns the result into what that present reads again: the frame's 8-bit
 * image at the first target and, at the second, an HDR plane of the frame's
 * size in the composite's packing (RGB9E5 colour; the 8-bit colour written,
 * bit 24 set), so the title's interface, drawn over the 8-bit image after,
 * is told from the scene as before. k1.z: the source is of another size and
 * is read filtered (no upscaler ran). */
#ifndef PS3RECOMP_RSX_TEMPORAL_PASSES_H
#define PS3RECOMP_RSX_TEMPORAL_PASSES_H

static const char kTemporalHLSL[] =
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut vs_main(uint vid : SV_VertexID) {\n"
    "    float2 p = float2((vid << 1) & 2, vid & 2);\n"
    "    VSOut o; o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0); o.uv = float2(p.x, 1.0 - p.y); return o;\n"
    "}\n"
    "SamplerState pt : register(s0);\n"
    "SamplerState lin : register(s1);\n"
    "cbuffer TemporalConstants : register(b0) { float4 k0; float4 k1; float4 k2; float4 k3; float4 k4; };\n"
    /* ---- motion from depth: k0, k1, k2 the rows for x, y, w; k3.xy the
     * sub-pixel offset in UV; k4.xy the scene's size, k4.zw its inverse ---- */
    "Texture2D<float> zsrc : register(t0);\n"
    "Texture2D<float4> own : register(t1);\n"
    "float2 ps_motion(VSOut i) : SV_Target {\n"
    "    const int2 p = int2(i.pos.xy);\n"
    "    const float d = zsrc.Load(int3(p, 0));\n"
    "    const float2 uv = (float2(p) + 0.5) * k4.zw;\n"
    "    const float4 h = float4(uv, d, 1.0);\n"
    "    const float w = dot(k2, h);\n"
    "    if (w <= 1e-6) return float2(0.0, 0.0);\n"
    "    const float2 prev = float2(dot(k0, h), dot(k1, h)) / w * float2(0.5, -0.5) + 0.5;\n"
    "    const float2 camera = prev - (uv - k3.xy);\n"
    /* Identical skinned meshes can trade draw order. A mismatched previous
     * pose projects part of an enemy onto another soldier across the screen.
     * Reject extreme motion relative to the camera, so a fast pan alone
     * never trips the guard. Measure distance in scene heights. */
    "    if (k3.z > 0.5) {\n"
    "        const float4 o = own.Load(int3(p, 0));\n"
    "        const float2 delta = (o.xy - camera) * k4.xy;\n"
    "        const float limit = k4.y * 0.125;\n"
    "        if (o.a > 0.5 && abs(o.z - d) <= k3.w && dot(delta, delta) <= limit * limit) return o.xy;\n"
    "    }\n"
    "    return camera;\n"
    "}\n"
    /* ---- accumulation: k0.xy the scene's size, k0.zw its inverse; k1.xy
     * the frame's size, k1.zw its inverse; k2.xy the sub-pixel offset in
     * scene pixels, k2.z 1 when there is no history, k2.w the frame's size
     * over the scene's; k3 active scene bounds (ax0, ay0, ax1, ay1) when
     * k3.z > k3.x && k3.w > k3.y ---- */
    "Texture2D<float4> cur : register(t0);\n"
    "Texture2D<float4> hist : register(t1);\n"
    "Texture2D<float2> mvt : register(t2);\n"
    "Texture2D<float> zt : register(t3);\n"
    "float3 to_ycc(float3 c) { return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0.0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25))); }\n"
    "float3 from_ycc(float3 c) { return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z); }\n"
    /* the last result at uv: Catmull-Rom over 5 bilinear taps (the corners left out) */
    "float3 hist_at(float2 uv) {\n"
    "    const float2 pos = uv * k1.xy;\n"
    "    const float2 c = floor(pos - 0.5) + 0.5;\n"
    "    const float2 f = pos - c;\n"
    "    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));\n"
    "    const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
    "    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));\n"
    "    const float2 w3 = f * f * (-0.5 + 0.5 * f);\n"
    "    const float2 w12 = w1 + w2;\n"
    "    const float2 t0 = (c - 1.0) * k1.zw, t3 = (c + 2.0) * k1.zw, t12 = (c + w2 / w12) * k1.zw;\n"
    "    float4 r = float4(hist.SampleLevel(lin, float2(t12.x, t0.y), 0).rgb, 1.0) * (w12.x * w0.y);\n"
    "    r += float4(hist.SampleLevel(lin, float2(t0.x, t12.y), 0).rgb, 1.0) * (w0.x * w12.y);\n"
    "    r += float4(hist.SampleLevel(lin, float2(t12.x, t12.y), 0).rgb, 1.0) * (w12.x * w12.y);\n"
    "    r += float4(hist.SampleLevel(lin, float2(t3.x, t12.y), 0).rgb, 1.0) * (w3.x * w12.y);\n"
    "    r += float4(hist.SampleLevel(lin, float2(t12.x, t3.y), 0).rgb, 1.0) * (w12.x * w3.y);\n"
    "    return max(r.rgb / r.a, 0.0);\n"
    "}\n"
    "float4 ps_taa(VSOut i) : SV_Target {\n"
    "    const float2 uv = i.uv;\n"
    "    const int2 top = int2(k0.xy) - 1;\n"
    "    const int2 bmin = (k3.z > k3.x && k3.w > k3.y) ? int2(k3.xy) : int2(0, 0);\n"
    "    const int2 bmax = (k3.z > k3.x && k3.w > k3.y) ? int2(k3.zw) : top;\n"
    /* this output pixel in the scene's texels (which hold the scene moved by the offset) */
    "    const float2 s = uv * k0.xy + k2.xy;\n"
    "    const int2 kc = clamp(int2(floor(s)), bmin, bmax);\n"
    "    const float2 away = (float2(kc) + 0.5 - s) * k2.w;\n"   /* in output pixels */
    "    const float2 suv = clamp(s * k0.zw, (float2(bmin) + 0.5) * k0.zw, (float2(bmax) + 0.5) * k0.zw);\n"
    "    const float3 now = cur.SampleLevel(lin, suv, 0).rgb;\n"
    /* the scene's 3x3 around it: its range, and the motion of its nearest surface */
    "    float3 mn = 1e9, mx = -1e9, m1 = 0.0, m2 = 0.0;\n"
    "    float zbest = 2.0; int2 zat = kc;\n"
    "    for (int y = -1; y <= 1; y++)\n"
    "        for (int x = -1; x <= 1; x++) {\n"
    "            const int2 q = clamp(kc + int2(x, y), bmin, bmax);\n"
    "            const float3 c = to_ycc(cur.Load(int3(q, 0)).rgb);\n"
    "            mn = min(mn, c); mx = max(mx, c); m1 += c; m2 += c * c;\n"
    "            const float z = zt.Load(int3(q, 0));\n"
    "            if (z < zbest) { zbest = z; zat = q; }\n"
    "        }\n"
    "    m1 /= 9.0; const float3 sd = sqrt(max(m2 / 9.0 - m1 * m1, 0.0));\n"
    "    mn = max(mn, m1 - 1.25 * sd); mx = min(mx, m1 + 1.25 * sd);\n"
    "    const float2 mv = mvt.Load(int3(zat, 0));\n"
    "    const float2 was = uv + mv;\n"
    "    const bool ok = k2.z < 0.5 && all(was > 0.0) && all(was < 1.0);\n"
    "    if (!ok) return float4(now, 1.0);\n"
    "    const float3 h = from_ycc(clamp(to_ycc(hist_at(was)), mn, mx));\n"
    /* the nearer this frame's sample fell to the pixel, the more it counts;
     * faster motion, a little more of the present */
    "    const float nearness = exp(-2.0 * dot(away, away));\n"
    "    const float speed = saturate(length(mv * k1.xy) / 24.0);\n"
    "    const float a = lerp(0.02, 0.14, nearness) + 0.10 * speed;\n"
    "    return float4(lerp(h, now, saturate(a)), 1.0);\n"
    "}\n"
    /* ---- into the frame: k0.x how much sharpening (0 none, 1 the most) ---- */
    "float3 out_tap(int2 q) {\n"
    "    const float3 c = cur.Load(int3(q, 0)).rgb;\n"
    "    return k0.y > 0.5 ? pow(saturate(c), 1.0 / 2.2) : c;\n"
    "}\n"
    "float4 ps_taa_out(VSOut i) : SV_Target {\n"
    "    const int2 p = int2(i.pos.xy);\n"
    "    uint w, h; cur.GetDimensions(w, h);\n"
    "    const int2 top = int2(w, h) - 1;\n"
    "    const float3 e = out_tap(p);\n"
    "    if (k0.x <= 0.0) return float4(saturate(e), 1.0);\n"
    "    const float3 b = out_tap(clamp(p + int2(0, -1), int2(0, 0), top));\n"
    "    const float3 d = out_tap(clamp(p + int2(-1, 0), int2(0, 0), top));\n"
    "    const float3 f = out_tap(clamp(p + int2(1, 0), int2(0, 0), top));\n"
    "    const float3 hh = out_tap(clamp(p + int2(0, 1), int2(0, 0), top));\n"
    "    const float3 mn4 = min(min(b, d), min(f, hh)), mx4 = max(max(b, d), max(f, hh));\n"
    /* the most negative lobe that keeps the result inside the cross's range */
    "    const float3 hi = min(mn4, e) / max(4.0 * mx4, 1e-5);\n"
    "    const float3 lo = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, -1e-5);\n"
    "    const float3 lim = max(-hi, lo);\n"
    "    const float lobe = max(-0.1875, min(max(lim.r, max(lim.g, lim.b)), 0.0)) * k0.x;\n"
    "    return float4(saturate((lobe * (b + d + f + hh) + e) / (4.0 * lobe + 1.0)), 1.0);\n"
    "}\n"
    /* ---- HDR in and out: k0 = (paper white / 80, peak / 80, 1 for the sRGB
     * curve, 1 when the plane is there), k1 = (-, how much of the plane's hue,
     * 1 to read the source filtered, -) ---- */
    "Texture2D<uint2> hplane : register(t1);\n"
    "float3 hdr_decode(float3 c) {\n"
    "    c = saturate(c);\n"
    "    if (k0.z > 0.5) return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);\n"
    "    return pow(c, 2.2);\n"
    "}\n"
    "float3 hdr_encode(float3 c) {\n"
    "    c = saturate(c);\n"
    "    if (k0.z > 0.5) return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;\n"
    "    return pow(c, 1.0 / 2.2);\n"
    "}\n"
    "float3 hdr_unpack(uint p) {\n"
    "    return float3(p & 511u, (p >> 9) & 511u, (p >> 18) & 511u) * exp2((float)(p >> 27) - 24.0);\n"
    "}\n"
    "uint hdr_pack(float3 c) {\n"
    "    c = clamp(c, 0.0, 65408.0);\n"
    "    const float m = max(max(c.r, c.g), c.b);\n"
    "    int e = max(-16, (int)floor(log2(max(m, 1e-30)))) + 16;\n"
    "    float d = exp2((float)(e - 24));\n"
    "    if (floor(m / d + 0.5) >= 512.0) { d *= 2.0; e += 1; }\n"
    "    const uint3 q = (uint3)floor(c / d + 0.5);\n"
    "    return q.r | (q.g << 9) | (q.b << 18) | ((uint)e << 27);\n"
    "}\n"
    "float hdr_luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }\n"
    "float4 ps_up_in_hdr(VSOut i) : SV_Target {\n"
    "    const int2 t = int2(i.pos.xy);\n"
    "    const float3 s = saturate(cur.Load(int3(t, 0)).rgb);\n"
    "    const float3 lv = hdr_decode(s);\n"
    "    if (k0.w < 0.5) return float4(lv, 1.0);\n"
    "    const uint2 p = hplane.Load(int3(t, 0));\n"
    "    const float3 q = float3(p.y & 255u, (p.y >> 8) & 255u, (p.y >> 16) & 255u);\n"
    "    const float3 dd = abs(s * 255.0 - q);\n"
    "    if ((p.y >> 24) == 0u || max(max(dd.x, dd.y), dd.z) > 3.5) return float4(lv, 1.0);\n"
    "    const float3 h = hdr_unpack(p.x) + (lv - pow(s, 2.2));\n"
    "    const float yl = hdr_luma(lv);\n"
    "    const float3 native = yl > 1e-5 ? lv * (hdr_luma(h) / yl) : h;\n"
    "    return float4(max(lerp(native, h, k1.y), 0.0), 1.0);\n"
    "}\n"
    "struct HdrOut { float4 frame : SV_Target0; uint2 plane : SV_Target1; };\n"
    "HdrOut ps_up_out_hdr(VSOut i) {\n"
    "    float3 u = k1.z > 0.5 ? cur.SampleLevel(lin, i.uv, 0).rgb : cur.Load(int3(int2(i.pos.xy), 0)).rgb;\n"
    "    u = max(u, 0.0);\n"
    "    const uint3 q = (uint3)(hdr_encode(u) * 255.0 + 0.5);\n"
    "    const float3 s = float3(q) / 255.0;\n"
    "    HdrOut o;\n"
    "    o.frame = float4(s, 1.0);\n"
    /* the present adds (decode(s) - s^2.2) to the plane's colour: taken out here */
    "    o.plane = uint2(hdr_pack(max(u - (hdr_decode(s) - pow(s, 2.2)), 0.0)), q.r | (q.g << 8) | (q.b << 16) | (1u << 24));\n"
    "    return o;\n"
    "}\n"
    /* ---- RSX_TEMPORAL_SHOW=motion: the motion in the frame, in scene pixels
     * (k0.xy the scene's size): red and green 0.5 + pixels / 32 ---- */
    "float4 ps_motion_show(VSOut i) : SV_Target {\n"
    "    const float2 m = cur.SampleLevel(pt, i.uv, 0).rg * k0.xy;\n"
    "    return float4(saturate(0.5 + m / 32.0), 0.5, 1.0);\n"
    "}\n"
    /* ---- the scene for a library: the frame's 8-bit encoding to linear light;
     * k0 = (ax0, ay0, ax1, ay1) active scene bounds when k0.z > k0.x && k0.w > k0.y ---- */
    "float4 ps_up_in(VSOut i) : SV_Target {\n"
    "    int2 p = int2(i.pos.xy);\n"
    "    if (k0.z > k0.x && k0.w > k0.y) p = clamp(p, int2(k0.xy), int2(k0.zw));\n"
    "    return float4(pow(saturate(cur.Load(int3(p, 0)).rgb), 2.2), 1.0);\n"
    "}\n"
    /* ---- frame generation: how much of the scene the title's interface
     * covers. t0 the frame before the interface, t1 the frame with it (8-bit,
     * one size); one pixel out. Over a grid of 64 x 36 points: of those where
     * the scene is not black, the share whose colour the interface changed
     * (a black cover over a black pixel changes nothing: it cannot count);
     * 1 too where the scene is black nearly everywhere ---- */
    "float ps_cover(VSOut i) : SV_Target {\n"
    "    uint w, h; cur.GetDimensions(w, h);\n"
    "    float lit = 0.0, changed = 0.0;\n"
    "    [loop] for (int y = 0; y < 36; y++) {\n"
    "        [loop] for (int x = 0; x < 64; x++) {\n"
    "            const int3 p = int3((x * 2 + 1) * int(w) / 128, (y * 2 + 1) * int(h) / 72, 0);\n"
    "            const float3 a = cur.Load(p).rgb, b = hist.Load(p).rgb;\n"
    "            if (max(a.r, max(a.g, a.b)) > 2.5 / 255.0) {\n"
    "                lit += 1.0;\n"
    "                if (any(abs(a - b) > 0.5 / 255.0)) changed += 1.0;\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    return lit < 23.0 ? 1.0 : changed / lit;\n"
    "}\n"
    /* ... and the frame with the interface (t0) written over the one before
     * it where ps_cover's result (t1) is at least k0.x ---- */
    "float4 ps_cover_take(VSOut i) : SV_Target {\n"
    "    if (hist.Load(int3(0, 0, 0)).r < k0.x) discard;\n"
    "    return cur.Load(int3(int2(i.pos.xy), 0));\n"
    "}\n";

static const char kVelocityPS[] =
    "struct VelIn { float4 pos : SV_Position; float4 cur : TEXCOORD0; float4 prev : TEXCOORD1; };\n"
    "float4 main(VelIn i) : SV_Target {\n"
    "    if (i.prev.w <= 1e-6 || i.cur.w <= 1e-6) return float4(0.0, 0.0, i.pos.z, 0.0);\n"
    "    const float2 c = i.cur.xy / i.cur.w, p = i.prev.xy / i.prev.w;\n"
    "    return float4((p - c) * float2(0.5, -0.5), i.pos.z, 1.0);\n"
    "}\n";

#endif /* PS3RECOMP_RSX_TEMPORAL_PASSES_H */

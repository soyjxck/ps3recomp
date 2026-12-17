#ifndef RSX_DEPTH_BIAS_H
#define RSX_DEPTH_BIAS_H
/* Guest polygon-offset units are steps of the zeta: 2^-16 for Z16, 2^-24 for
 * Z24S8. On a D32F target a depth-bias unit over [0.5, 1) — where a
 * perspective scene's depth sits — is 2^(e-23) with e = -1, which is 2^-24,
 * so Z24 units carry over and a Z16 unit is 256 of them. A target drawn at
 * `pixel_scale` times the guest size has 1/scale the depth slope per pixel,
 * so the slope factor grows by that scale. The same rule as the Metal
 * backend: bias 256 on Z24, or 1 on Z16, adds 2^-16 to a flat depth
 * (libs/video/tests/test_metal_poly_offset.m). */
static inline float rsx_d32_depth_bias_units(float units, unsigned depth_bits)
{
    return depth_bits == 16u ? units * 256.0f : units;
}
static inline float rsx_d32_depth_bias_slope(float slope, float pixel_scale)
{
    return slope * (pixel_scale > 0.0f ? pixel_scale : 1.0f);
}
/* The depth a constant bias of `units` adds when one unit is 2^-24. */
static inline float rsx_d32_depth_bias_delta(float units, unsigned depth_bits)
{
    return rsx_d32_depth_bias_units(units, depth_bits) * (1.0f / 16777216.0f);
}
#endif

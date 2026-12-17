/* Polygon-offset units for a D32 depth target. No GPU: the conversion the
 * Vulkan engine applies before vkCmdSetDepthBias. Bias 256 on Z24, and bias
 * 1 on Z16, are both 256 steps of 2^-24, which is 2^-16 of depth — what
 * test_metal_poly_offset reads back from a flat primitive at 0.75. */
#include "rsx_depth_bias.h"
#include <math.h>
#include <stdio.h>

static int g_failures;
#define CHECK(cond, ...) do { \
    if (cond) { printf("[PASS] " __VA_ARGS__); printf("\n"); } \
    else { g_failures++; printf("[FAIL] " __VA_ARGS__); printf("\n"); } \
} while (0)

int main(void)
{
    const float step = ldexpf(1.0f, -16);
    CHECK(rsx_d32_depth_bias_units(256.0f, 24) == 256.0f, "Z24 units pass through");
    CHECK(rsx_d32_depth_bias_units(1.0f, 16) == 256.0f, "one Z16 unit is 256 D32 units");
    CHECK(rsx_d32_depth_bias_units(0.0f, 24) == 0.0f, "no offset stays 0");
    CHECK(fabsf(rsx_d32_depth_bias_delta(256.0f, 24) - step) < 1e-12f,
          "256 Z24 units add 2^-16 (got %g)", rsx_d32_depth_bias_delta(256.0f, 24));
    CHECK(fabsf(rsx_d32_depth_bias_delta(1.0f, 16) - step) < 1e-12f,
          "1 Z16 unit adds the same 2^-16");
    CHECK(rsx_d32_depth_bias_slope(-2.0f, 1.0f) == -2.0f, "guest-sized slope is unchanged");
    CHECK(rsx_d32_depth_bias_slope(-2.0f, 1.5f) == -3.0f, "a 1.5x target grows the slope factor");
    CHECK(rsx_d32_depth_bias_slope(4.0f, 0.0f) == 4.0f, "a missing scale is 1");
    printf("%s (%d failed)\n", g_failures ? "FAILED" : "OK", g_failures);
    return g_failures ? 1 : 0;
}

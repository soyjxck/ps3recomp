/*
 * rsx_bc_decode.h against values worked out by hand from the Vulkan
 * specification's BC1-BC3 decoding: BC1's two modes, BC2's and BC3's colour
 * block always in four colours, BC2's 4-bit alpha, BC3's two alpha modes,
 * and the blocks' places in a larger image with a padded pitch.
 */
#include "rsx_bc_decode.h"

#include <stdio.h>
#include <string.h>

static int s_fail;

static void expect(const char* what, const uint8_t* px, size_t pitch, int x, int y, int r, int g, int b, int a)
{
    const uint8_t* p = px + (size_t)y * pitch + (size_t)x * 4;
    if (p[0] != r || p[1] != g || p[2] != b || p[3] != a) {
        printf("FAIL %s texel (%d,%d): %d %d %d %d, expected %d %d %d %d\n", what, x, y, p[0], p[1], p[2], p[3], r, g, b, a);
        s_fail++;
    }
}

/* A colour block: two 565 colours and the 2-bit index of each texel (row by row). */
static void color_block(uint8_t* b, uint16_t c0, uint16_t c1, const int idx[16])
{
    b[0] = (uint8_t)c0; b[1] = (uint8_t)(c0 >> 8);
    b[2] = (uint8_t)c1; b[3] = (uint8_t)(c1 >> 8);
    uint32_t bits = 0;
    for (int t = 0; t < 16; t++) bits |= (uint32_t)idx[t] << (2 * t);
    for (int i = 0; i < 4; i++) b[4 + i] = (uint8_t)(bits >> (8 * i));
}

static void test_bc1(void)
{
    const int idx[16] = { 0, 1, 2, 3 };
    uint8_t blk[8], px[64];
    /* red > blue: four colours, the two between them at 1/3 and 2/3 */
    color_block(blk, 0xF800, 0x001F, idx);
    rsx_bc_decode(1, blk, 8, 1, 1, px, 16);
    expect("bc1 four", px, 16, 0, 0, 255, 0, 0, 255);
    expect("bc1 four", px, 16, 1, 0, 0, 0, 255, 255);
    expect("bc1 four", px, 16, 2, 0, 170, 0, 85, 255);
    expect("bc1 four", px, 16, 3, 0, 85, 0, 170, 255);
    expect("bc1 four", px, 16, 3, 3, 255, 0, 0, 255);
    /* blue < red: three colours and transparent black */
    color_block(blk, 0x001F, 0xF800, idx);
    rsx_bc_decode(1, blk, 8, 1, 1, px, 16);
    expect("bc1 three", px, 16, 2, 0, 128, 0, 128, 255);
    expect("bc1 three", px, 16, 3, 0, 0, 0, 0, 0);
    /* equal colours count as three-colour mode */
    color_block(blk, 0x07E0, 0x07E0, idx);
    rsx_bc_decode(1, blk, 8, 1, 1, px, 16);
    expect("bc1 equal", px, 16, 0, 0, 0, 255, 0, 255);
    expect("bc1 equal", px, 16, 3, 0, 0, 0, 0, 0);
    /* 565's bit replication: 0x8410 is 16, 32, 16 -> 132, 130, 132 */
    color_block(blk, 0x8410, 0x0000, idx);
    rsx_bc_decode(1, blk, 8, 1, 1, px, 16);
    expect("bc1 565", px, 16, 0, 0, 132, 130, 132, 255);
}

static void test_bc2(void)
{
    int idx[16];
    for (int t = 0; t < 16; t++) idx[t] = 3;
    uint8_t blk[16], px[64];
    /* alpha t*17 for texel t; the colour block's index 3 with color0 < color1
     * is the 2/3 colour, not transparent black */
    for (int y = 0; y < 4; y++) {
        const uint32_t row = (uint32_t)(4 * y) | (uint32_t)(4 * y + 1) << 4 | (uint32_t)(4 * y + 2) << 8 | (uint32_t)(4 * y + 3) << 12;
        blk[2 * y] = (uint8_t)row; blk[2 * y + 1] = (uint8_t)(row >> 8);
    }
    color_block(blk + 8, 0x001F, 0xF800, idx);
    rsx_bc_decode(2, blk, 16, 1, 1, px, 16);
    for (int t = 0; t < 16; t++) expect("bc2", px, 16, t & 3, t >> 2, 170, 0, 85, t * 17);
}

static void bc3_block(uint8_t* b, uint8_t a0, uint8_t a1)
{
    b[0] = a0; b[1] = a1;
    uint64_t bits = 0;
    for (int t = 0; t < 16; t++) bits |= (uint64_t)(t % 8) << (3 * t);
    for (int i = 0; i < 6; i++) b[2 + i] = (uint8_t)(bits >> (8 * i));
    const int idx[16] = { 0 };
    color_block(b + 8, 0xFFFF, 0x0000, idx);
}

static void test_bc3(void)
{
    uint8_t blk[16], px[64];
    /* alpha0 > alpha1: eight values, rounded to the nearest */
    const int eight[8] = { 255, 0, 219, 182, 146, 109, 73, 36 };
    bc3_block(blk, 255, 0);
    rsx_bc_decode(3, blk, 16, 1, 1, px, 16);
    for (int t = 0; t < 16; t++) expect("bc3 eight", px, 16, t & 3, t >> 2, 255, 255, 255, eight[t % 8]);
    /* alpha0 <= alpha1: six values, then 0 and 255 */
    const int six[8] = { 0, 255, 51, 102, 153, 204, 0, 255 };
    bc3_block(blk, 0, 255);
    rsx_bc_decode(3, blk, 16, 1, 1, px, 16);
    for (int t = 0; t < 16; t++) expect("bc3 six", px, 16, t & 3, t >> 2, 255, 255, 255, six[t % 8]);
}

/* 2x2 blocks into an 8x8 image whose rows are 40 bytes: each block where it belongs. */
static void test_layout(void)
{
    const int idx[16] = { 0 };
    const uint16_t colors[4] = { 0xF800, 0x07E0, 0x001F, 0xFFFF };
    uint8_t src[2 * 2 * 8];
    for (int i = 0; i < 4; i++) color_block(src + i * 8, colors[i], 0, idx);
    uint8_t px[8 * 40];
    memset(px, 0xAB, sizeof px);
    rsx_bc_decode(1, src, 16, 2, 2, px, 40);
    expect("layout", px, 40, 0, 0, 255, 0, 0, 255);
    expect("layout", px, 40, 7, 3, 0, 255, 0, 255);
    expect("layout", px, 40, 3, 4, 0, 0, 255, 255);
    expect("layout", px, 40, 7, 7, 255, 255, 255, 255);
    /* the pitch's padding is left alone */
    if (px[32] != 0xAB || px[7 * 40 + 39] != 0xAB) {
        printf("FAIL layout: the row padding was written\n");
        s_fail++;
    }
}

int main(void)
{
    test_bc1();
    test_bc2();
    test_bc3();
    test_layout();
    if (s_fail) {
        printf("%d failed\n", s_fail);
        return 1;
    }
    printf("bc decode: all passed\n");
    return 0;
}

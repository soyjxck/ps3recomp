/*
 * BC1, BC2 and BC3 (DXT1, DXT3, DXT5) decoded to RGBA8 on the CPU.
 *
 * For a GPU without BC texture compression (Vulkan's textureCompressionBC:
 * Arm's Mali, most of Android's other GPUs but Qualcomm's Adreno), the Vulkan
 * draw engine keeps those textures as RGBA8 and decodes every upload here
 * (rsx_vulkan_engine.c, eng_upload_rows). The decoding is the Vulkan
 * specification's ("Block-Compressed Image Formats"), as a desktop GPU does
 * it, so a decoded texture matches the GPU's own decode but for rounding:
 *
 *   - colour: two RGB565 end points, bits replicated to 8 bits, and two more
 *     colours between them. BC1 with color0 <= color1 (as 16-bit numbers)
 *     has one colour between them, and its fourth is transparent black. BC2
 *     and BC3 always have two colours between them.
 *   - BC2's alpha: 4 bits a texel, times 17.
 *   - BC3's alpha: two 8-bit end points and 3-bit indices; six values
 *     between them when alpha0 > alpha1, else four, then 0 and 255.
 *
 * Header only, no state: the engine includes it, and so does its test
 * (tests/test_bc_decode.c).
 */
#ifndef RSX_BC_DECODE_H
#define RSX_BC_DECODE_H

#include <stddef.h>
#include <stdint.h>

/* RGB565 to 8 bits a channel. */
static inline void rsx_bc_565(uint16_t c, uint8_t out[3])
{
    const uint32_t r = (c >> 11) & 31u, g = (c >> 5) & 63u, b = c & 31u;
    out[0] = (uint8_t)((r << 3) | (r >> 2));
    out[1] = (uint8_t)((g << 2) | (g >> 4));
    out[2] = (uint8_t)((b << 3) | (b >> 2));
}

/* A colour block (8 bytes) into a 4x4 of RGBA8 texels at px, `pitch` bytes a
 * row. bc1: BC1's two modes; else always four colours (BC2, BC3). Alpha is
 * written too: 255, or 0 for BC1's transparent black. */
static inline void rsx_bc_color_block(const uint8_t* b, uint8_t* px, size_t pitch, int bc1)
{
    const uint16_t c0 = (uint16_t)(b[0] | (b[1] << 8)), c1 = (uint16_t)(b[2] | (b[3] << 8));
    uint8_t pal[4][4];
    rsx_bc_565(c0, pal[0]);
    rsx_bc_565(c1, pal[1]);
    pal[0][3] = pal[1][3] = 255;
    if (!bc1 || c0 > c1) {
        for (int k = 0; k < 3; k++) {
            pal[2][k] = (uint8_t)((2 * pal[0][k] + pal[1][k] + 1) / 3);
            pal[3][k] = (uint8_t)((pal[0][k] + 2 * pal[1][k] + 1) / 3);
        }
        pal[2][3] = pal[3][3] = 255;
    } else {
        for (int k = 0; k < 3; k++) pal[2][k] = (uint8_t)((pal[0][k] + pal[1][k] + 1) / 2);
        pal[2][3] = 255;
        pal[3][0] = pal[3][1] = pal[3][2] = pal[3][3] = 0;
    }
    const uint32_t idx = (uint32_t)b[4] | ((uint32_t)b[5] << 8) | ((uint32_t)b[6] << 16) | ((uint32_t)b[7] << 24);
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) {
            const uint8_t* c = pal[(idx >> (2 * (4 * y + x))) & 3u];
            uint8_t* p = px + (size_t)y * pitch + (size_t)x * 4;
            p[0] = c[0]; p[1] = c[1]; p[2] = c[2]; p[3] = c[3];
        }
}

/* BC2's alpha block (8 bytes) into the texels' alpha. */
static inline void rsx_bc2_alpha(const uint8_t* b, uint8_t* px, size_t pitch)
{
    for (int y = 0; y < 4; y++) {
        const uint32_t row = (uint32_t)b[2 * y] | ((uint32_t)b[2 * y + 1] << 8);
        for (int x = 0; x < 4; x++) px[(size_t)y * pitch + (size_t)x * 4 + 3] = (uint8_t)(((row >> (4 * x)) & 15u) * 17u);
    }
}

/* BC3's alpha block (8 bytes) into the texels' alpha. */
static inline void rsx_bc3_alpha(const uint8_t* b, uint8_t* px, size_t pitch)
{
    uint8_t a[8];
    a[0] = b[0];
    a[1] = b[1];
    if (a[0] > a[1]) {
        for (int i = 1; i < 7; i++) a[i + 1] = (uint8_t)(((7 - i) * a[0] + i * a[1] + 3) / 7);
    } else {
        for (int i = 1; i < 5; i++) a[i + 1] = (uint8_t)(((5 - i) * a[0] + i * a[1] + 2) / 5);
        a[6] = 0;
        a[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
    for (int t = 0; t < 16; t++) px[(size_t)(t >> 2) * pitch + (size_t)(t & 3) * 4 + 3] = a[(bits >> (3 * t)) & 7u];
}

/* The bytes of one block of BC `n` (1, 2 or 3). */
static inline size_t rsx_bc_block_bytes(int n) { return n == 1 ? 8u : 16u; }

/* bx x by blocks of BC `n` (1, 2 or 3) from src, `src_row` bytes a row of
 * blocks, into RGBA8 at dst, `dst_pitch` bytes a row of texels (at least
 * bx * 16): 4*bx x 4*by texels. */
static inline void rsx_bc_decode(int n, const uint8_t* src, size_t src_row, uint32_t bx, uint32_t by, uint8_t* dst,
                                 size_t dst_pitch)
{
    const size_t blk = rsx_bc_block_bytes(n);
    for (uint32_t j = 0; j < by; j++) {
        const uint8_t* s = src + (size_t)j * src_row;
        uint8_t* d = dst + (size_t)j * 4 * dst_pitch;
        for (uint32_t i = 0; i < bx; i++, s += blk) {
            uint8_t* p = d + (size_t)i * 16;
            if (n == 1) {
                rsx_bc_color_block(s, p, dst_pitch, 1);
            } else {
                rsx_bc_color_block(s + 8, p, dst_pitch, 0);
                if (n == 2) rsx_bc2_alpha(s, p, dst_pitch);
                else rsx_bc3_alpha(s, p, dst_pitch);
            }
        }
    }
}

#endif /* RSX_BC_DECODE_H */

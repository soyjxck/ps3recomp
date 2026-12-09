/*
 * spu_region_neon.h -- spu_region.h on AArch64: the SSE operations it and the
 * compiled files (spu_regions.py) use, in NEON, and MXCSR as FPCR.
 *
 * Advanced SIMD takes its rounding and its flush to zero from FPCR, as the
 * scalar unit does. RMode 3 (toward zero) with FZ (denormal operands read as
 * zero, denormal results written as zero) is to NEON what MXCSR's RC 3 with
 * FTZ and DAZ is to SSE, and FMLA rounds once, as VFMADD does. The two flush
 * rules differ in when a result counts as tiny (Arm before rounding, x86
 * after), and under rounding toward zero those are the same results: nothing
 * below 2^-126 rounds up to it.
 *
 * _mm_getcsr gives the MXCSR value for the current FPCR (RC from RMode, FTZ
 * and DAZ from FZ, every exception masked) and _mm_setcsr sets RMode and FZ
 * from one, leaving FPCR's other fields as they are, so the save, switch and
 * restore the compiled functions do around their bodies and runtime calls
 * work as written. SPR_CSR_RZ (0xFFC0) is RZ with FZ.
 *
 * Built only where CMake asks for it (SPU_REGIONS_NEON), with the same
 * -frounding-math and -ffp-contract=off as the x86 files: clang's NEON
 * arithmetic is its vector operators and fma, which that keeps on the right
 * side of each change of FPCR. GCC 12 and later build it too (the Switch's
 * devkitA64): tools/test_spu_regions.py's programs, built by GCC 16 with the
 * Switch's flags and run under qemu-aarch64 -cpu cortex-a57, end as the lifted
 * code does.
 */
#ifndef SPU_REGION_NEON_H
#define SPU_REGION_NEON_H

#include <arm_neon.h>
#include <stdint.h>
#include <stdlib.h>

typedef uint32x4_t  __m128i;
typedef float32x4_t __m128;
/* the compiled files' word shuffles cast to it, as clang's x86 headers name it */
typedef int __v4si __attribute__((__vector_size__(16)));

#define SPRN static inline __attribute__((always_inline))
#define SPRN_U8(a)  vreinterpretq_u8_u32(a)
#define SPRN_S8(a)  vreinterpretq_s8_u32(a)
#define SPRN_U16(a) vreinterpretq_u16_u32(a)
#define SPRN_S16(a) vreinterpretq_s16_u32(a)
#define SPRN_S32(a) vreinterpretq_s32_u32(a)

/* ---- MXCSR as FPCR ---- */
SPRN uint64_t sprn_fpcr(void) { uint64_t v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return v; }
/* MXCSR's RC (0 nearest, 1 down, 2 up, 3 toward zero) and FPCR's RMode (0 nearest, 1 up, 2 down, 3 toward zero) */
SPRN uint32_t sprn_rc_swap(uint32_t r) { return r == 1u ? 2u : r == 2u ? 1u : r; }
SPRN unsigned int _mm_getcsr(void) {
    const uint64_t f = sprn_fpcr();
    const uint32_t fz = (uint32_t)(f >> 24) & 1u;
    return 0x1F80u | sprn_rc_swap((uint32_t)(f >> 22) & 3u) << 13 | fz << 15 | fz << 6;
}
SPRN void _mm_setcsr(unsigned int v) {
    const uint64_t f = sprn_fpcr();
    const uint64_t n = (f & ~(uint64_t)0x1C00000u) | (uint64_t)sprn_rc_swap(v >> 13 & 3u) << 22 |
                       (uint64_t)((v >> 15 | v >> 6) & 1u) << 24;
    __asm__ volatile("msr fpcr, %0" :: "r"(n));
}

/* ---- the tests' allocation ---- */
SPRN void* _mm_malloc(size_t n, size_t a) {
    void* p = NULL;
    return posix_memalign(&p, a < sizeof(void*) ? sizeof(void*) : a, n) ? NULL : p;
}
SPRN void _mm_free(void* p) { free(p); }

/* ---- making values ---- */
SPRN __m128i _mm_setzero_si128(void) { return vdupq_n_u32(0); }
SPRN __m128i _mm_set1_epi32(int i) { return vdupq_n_u32((uint32_t)i); }
SPRN __m128i _mm_set1_epi16(short i) { return vreinterpretq_u32_u16(vdupq_n_u16((uint16_t)i)); }
SPRN __m128i _mm_set1_epi8(char i) { return vreinterpretq_u32_u8(vdupq_n_u8((uint8_t)i)); }
SPRN __m128i _mm_setr_epi32(int a, int b, int c, int d) {
    return (uint32x4_t){ (uint32_t)a, (uint32_t)b, (uint32_t)c, (uint32_t)d };
}
SPRN __m128i _mm_setr_epi8(char b0, char b1, char b2, char b3, char b4, char b5, char b6, char b7,
                           char b8, char b9, char b10, char b11, char b12, char b13, char b14, char b15) {
    return vreinterpretq_u32_u8((uint8x16_t){ (uint8_t)b0, (uint8_t)b1, (uint8_t)b2, (uint8_t)b3, (uint8_t)b4,
        (uint8_t)b5, (uint8_t)b6, (uint8_t)b7, (uint8_t)b8, (uint8_t)b9, (uint8_t)b10, (uint8_t)b11, (uint8_t)b12,
        (uint8_t)b13, (uint8_t)b14, (uint8_t)b15 });
}
SPRN __m128i _mm_cvtsi32_si128(int i) { return vsetq_lane_u32((uint32_t)i, vdupq_n_u32(0), 0); }
SPRN int _mm_cvtsi128_si32(__m128i a) { return (int)vgetq_lane_u32(a, 0); }
#define _mm_extract_epi32(a, k) ((int)vgetq_lane_u32((a), (k)))
SPRN __m128i _mm_load_si128(const __m128i* p) { return vld1q_u32((const uint32_t*)(const void*)p); }
SPRN __m128i _mm_loadu_si128(const __m128i* p) { return vld1q_u32((const uint32_t*)(const void*)p); }
SPRN void _mm_storeu_si128(__m128i* p, __m128i a) { vst1q_u32((uint32_t*)(void*)p, a); }
SPRN __m128 _mm_castsi128_ps(__m128i a) { return vreinterpretq_f32_u32(a); }
SPRN __m128i _mm_castps_si128(__m128 a) { return vreinterpretq_u32_f32(a); }

/* ---- integers ---- */
SPRN __m128i _mm_and_si128(__m128i a, __m128i b) { return vandq_u32(a, b); }
SPRN __m128i _mm_or_si128(__m128i a, __m128i b) { return vorrq_u32(a, b); }
SPRN __m128i _mm_xor_si128(__m128i a, __m128i b) { return veorq_u32(a, b); }
SPRN __m128i _mm_andnot_si128(__m128i a, __m128i b) { return vbicq_u32(b, a); }   /* ~a & b */
SPRN __m128i _mm_add_epi32(__m128i a, __m128i b) { return vaddq_u32(a, b); }
SPRN __m128i _mm_sub_epi32(__m128i a, __m128i b) { return vsubq_u32(a, b); }
SPRN __m128i _mm_add_epi16(__m128i a, __m128i b) { return vreinterpretq_u32_u16(vaddq_u16(SPRN_U16(a), SPRN_U16(b))); }
SPRN __m128i _mm_sub_epi16(__m128i a, __m128i b) { return vreinterpretq_u32_u16(vsubq_u16(SPRN_U16(a), SPRN_U16(b))); }
SPRN __m128i _mm_cmpeq_epi32(__m128i a, __m128i b) { return vceqq_u32(a, b); }
SPRN __m128i _mm_cmpeq_epi16(__m128i a, __m128i b) { return vreinterpretq_u32_u16(vceqq_u16(SPRN_U16(a), SPRN_U16(b))); }
SPRN __m128i _mm_cmpeq_epi8(__m128i a, __m128i b) { return vreinterpretq_u32_u8(vceqq_u8(SPRN_U8(a), SPRN_U8(b))); }
SPRN __m128i _mm_cmpgt_epi32(__m128i a, __m128i b) { return vcgtq_s32(SPRN_S32(a), SPRN_S32(b)); }
SPRN __m128i _mm_max_epu32(__m128i a, __m128i b) { return vmaxq_u32(a, b); }
SPRN __m128i _mm_mullo_epi32(__m128i a, __m128i b) { return vmulq_u32(a, b); }
SPRN __m128i _mm_mullo_epi16(__m128i a, __m128i b) { return vreinterpretq_u32_u16(vmulq_u16(SPRN_U16(a), SPRN_U16(b))); }
/* each word: the signed products of its two halfwords, added (wrapping, as pmaddwd does for -32768 * -32768 twice) */
SPRN __m128i _mm_madd_epi16(__m128i a, __m128i b) {
    const int16x8_t x = SPRN_S16(a), y = SPRN_S16(b);
    const int32x4_t lo = vmull_s16(vget_low_s16(x), vget_low_s16(y)), hi = vmull_high_s16(x, y);
    return vreinterpretq_u32_s32(vpaddq_s32(lo, hi));
}
/* shifts by a count that may be a variable: past the width, zero (or the sign), as SSE's */
SPRN __m128i _mm_slli_epi32(__m128i a, int n) { return vshlq_u32(a, vdupq_n_s32(n > 32 ? 32 : n)); }
SPRN __m128i _mm_srli_epi32(__m128i a, int n) { return vshlq_u32(a, vdupq_n_s32(-(n > 32 ? 32 : n))); }
SPRN __m128i _mm_srai_epi32(__m128i a, int n) { return vreinterpretq_u32_s32(vshlq_s32(SPRN_S32(a), vdupq_n_s32(-(n > 31 ? 31 : n)))); }
SPRN __m128i _mm_slli_epi16(__m128i a, int n) { return vreinterpretq_u32_u16(vshlq_u16(SPRN_U16(a), vdupq_n_s16((int16_t)(n > 16 ? 16 : n)))); }
SPRN __m128i _mm_srai_epi16(__m128i a, int n) { return vreinterpretq_u32_s16(vshlq_s16(SPRN_S16(a), vdupq_n_s16((int16_t)-(n > 15 ? 15 : n)))); }

/* ---- moving bytes and words ---- */
/* pshufb: a selector byte with its top bit set gives zero, else the byte its low four bits name */
SPRN __m128i _mm_shuffle_epi8(__m128i a, __m128i b) {
    return vreinterpretq_u32_u8(vqtbl1q_u8(SPRN_U8(a), vandq_u8(SPRN_U8(b), vdupq_n_u8(0x8F))));
}
#define _mm_shuffle_epi32(a, imm) \
    ((__m128i)__builtin_shufflevector((uint32x4_t)(a), (uint32x4_t)(a), (imm) & 3, ((imm) >> 2) & 3, ((imm) >> 4) & 3, ((imm) >> 6) & 3))
/* whole-register byte shifts by a constant: in from zero */
#define _mm_srli_si128(a, n) \
    ((n) >= 16 ? vdupq_n_u32(0) : vreinterpretq_u32_u8(vextq_u8(SPRN_U8(a), vdupq_n_u8(0), (n) & 15)))
#define _mm_slli_si128(a, n) \
    ((n) >= 16 ? vdupq_n_u32(0) : (n) == 0 ? (a) : vreinterpretq_u32_u8(vextq_u8(vdupq_n_u8(0), SPRN_U8(a), (16 - (n)) & 15)))
/* by each byte's top bit, and by each word's */
SPRN __m128i _mm_blendv_epi8(__m128i a, __m128i b, __m128i m) {
    return vreinterpretq_u32_u8(vbslq_u8(vreinterpretq_u8_s8(vshrq_n_s8(SPRN_S8(m), 7)), SPRN_U8(b), SPRN_U8(a)));
}
SPRN __m128 _mm_blendv_ps(__m128 a, __m128 b, __m128 m) {
    return vbslq_f32(vreinterpretq_u32_s32(vshrq_n_s32(vreinterpretq_s32_f32(m), 31)), b, a);
}
SPRN int _mm_movemask_ps(__m128 a) {
    static const int32_t sh[4] = { 0, 1, 2, 3 };
    return (int)vaddvq_u32(vshlq_u32(vshrq_n_u32(vreinterpretq_u32_f32(a), 31), vld1q_s32(sh)));
}

/* ---- single precision: FPCR's rounding and flush ---- */
SPRN __m128 _mm_add_ps(__m128 a, __m128 b) { return a + b; }
SPRN __m128 _mm_sub_ps(__m128 a, __m128 b) { return a - b; }
SPRN __m128 _mm_mul_ps(__m128 a, __m128 b) { return a * b; }
SPRN __m128 _mm_fmadd_ps(__m128 a, __m128 b, __m128 c)  { return vfmaq_f32(c, a, b); }             /* a*b + c */
SPRN __m128 _mm_fmsub_ps(__m128 a, __m128 b, __m128 c)  { return vfmaq_f32(vnegq_f32(c), a, b); }  /* a*b - c */
SPRN __m128 _mm_fnmadd_ps(__m128 a, __m128 b, __m128 c) { return vfmsq_f32(c, a, b); }             /* c - a*b */
SPRN __m128 _mm_cmpgt_ps(__m128 a, __m128 b) { return vreinterpretq_f32_u32(vcgtq_f32(a, b)); }
SPRN __m128 _mm_cmpeq_ps(__m128 a, __m128 b) { return vreinterpretq_f32_u32(vceqq_f32(a, b)); }

#endif /* SPU_REGION_NEON_H */

/*
 * spu_region.h -- operations for whole SPU functions compiled by
 * tools/spu_regions.py.
 *
 * spu_lifter.py emits one C function per branch target and keeps every SPU
 * register in the context. spu_regions.py compiles a whole SPU function (from
 * a call target to its returns) into one C function that keeps registers in C
 * locals, and computes single precision in the host's own single precision:
 *
 *   MXCSR is set to round toward zero, flush to zero and denormals are zero
 *   for as long as region code runs. Then addps, mulps and the fused
 *   multiply-adds give the SPU's result bit for bit -- truncation of the exact
 *   value, results below 2^-126 to zero, denormal operands as zero -- with two
 *   exceptions:
 *     - a result or an operand with biased exponent 255 (an ordinary binade on
 *       the SPU, Inf/NaN here). An operand like that gives a result that is
 *       not below FLT_MAX, and so does a result that leaves the range (it is
 *       cut to FLT_MAX). So a result whose magnitude is FLT_MAX or more is
 *       computed again by the exact integer path (spr_x_*, the one spu_fa and
 *       friends fall back to);
 *     - a zero result may be -0 here and is +0 on the SPU. SPR_CANON makes
 *       it +0. Between single precision operations that is not needed, since a
 *       zero operand's sign only reaches a zero result's sign. It is done to a
 *       result, never to a value from memory, whose -0 is what it says.
 *   Compares use the host's compares when both operands are below FLT_MAX.
 *
 * The compiled file does nothing without AVX2 and FMA: its hooks return 0 and
 * the lifted code runs as before. Compile it with -frounding-math, so that no
 * operation is moved across a change of MXCSR or folded with the wrong
 * rounding.
 *
 * On AArch64 (clang, or GCC 12 or later for its __builtin_shufflevector;
 * SPU_REGIONS_NEON from the build, with the same flags) the SSE operations
 * below are spu_region_neon.h's, in NEON, and MXCSR is FPCR: RMode toward zero
 * with FZ is the SPU's arithmetic as RC 3 with FTZ and DAZ is.
 */
#ifndef SPU_REGION_H
#define SPU_REGION_H

#include "spu_context.h"
#include "spu_helpers.h"

#if defined(__AVX2__) && defined(__FMA__) && defined(__x86_64__) && !defined(SPU_SCALAR_HELPERS) && !defined(PS3RECOMP_NO_SPU_REGIONS)
#define SPU_REGIONS_OK 1
#include <immintrin.h>
#include <cpuid.h>
#define SPR_VREG "+x"
#elif defined(__aarch64__) && (defined(__clang__) || __GNUC__ >= 12) && defined(SPU_REGIONS_NEON) && \
      !defined(SPU_SCALAR_HELPERS) && !defined(PS3RECOMP_NO_SPU_REGIONS)
#define SPU_REGIONS_OK 1
#include "spu_region_neon.h"
#define SPR_VREG "+w"
#endif

#if SPU_REGIONS_OK
typedef __m128i V;
#define SPR_I  static inline __attribute__((always_inline))
#define SPR_COLD static __attribute__((noinline, cold, unused))
#define SPR_UNLIKELY(x) __builtin_expect(!!(x), 0)

SPR_I V    spr_v(u128 a) { V v; memcpy(&v, &a, 16); return v; }
SPR_I u128 spr_u(V a)    { u128 r; memcpy(&r, &a, 16); return r; }
SPR_I __m128 spr_f(V a)  { return _mm_castsi128_ps(a); }
SPR_I V    spr_i(__m128 a) { return _mm_castps_si128(a); }
SPR_I uint32_t spr_w0(V a) { return (uint32_t)_mm_cvtsi128_si32(a); }
SPR_I V spr_c(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
    return _mm_setr_epi32((int)w0, (int)w1, (int)w2, (int)w3);
}
/* a scalar whose other lanes nothing reads */
SPR_I V spr_s(uint32_t w) { return _mm_cvtsi32_si128((int)w); }
/* lane k */
#define spr_wk(a, k) ((uint32_t)_mm_extract_epi32((a), (k)))
/* every lane the scalar */
SPR_I V spr_splat(uint32_t w) { return _mm_set1_epi32((int)w); }

/* ---- rounding mode ---- */
#define SPR_CSR_RZ 0xFFC0u              /* all exceptions masked, toward zero, FTZ, DAZ */
#define SPR_CSR_FIELDS 0xE040u          /* the fields that differ: rounding, FTZ, DAZ */
SPR_I void spr_csr(uint32_t v) { __asm__ volatile("" ::: "memory"); _mm_setcsr(v); __asm__ volatile("" ::: "memory"); }

/* ---- local store ---- */
SPR_I V spr_bsw(V a) {
    return _mm_shuffle_epi8(a, _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12));
}
SPR_I V spr_ld(const uint8_t* ls, uint32_t a) {
    return spr_bsw(_mm_loadu_si128((const __m128i*)(ls + (a & 0x3FFF0u))));
}
SPR_I void spr_st(uint8_t* ls, uint32_t a, V v) {
    _mm_storeu_si128((__m128i*)(ls + (a & 0x3FFF0u)), spr_bsw(v));
}
/* word 0 of "lqd q, then rotqby by sh": the big-endian word at q + (sh & 15); past 12 its end comes from the quadword's
 * start */
SPR_I uint32_t spr_ldw(const uint8_t* ls, uint32_t q, uint32_t sh) {
    const uint8_t* p = ls + (q & 0x3FFF0u);
    const uint32_t n = sh & 15u;
    if (__builtin_expect(n <= 12u, 1)) { uint32_t w; memcpy(&w, p + n, 4); return __builtin_bswap32(w); }
    uint64_t t; uint32_t h;                     /* bytes 8..15, then 0..3 */
    memcpy(&t, p + 8, 8); memcpy(&h, p, 4);
    t = __builtin_bswap64(t); h = __builtin_bswap32(h);
    const uint32_t k = 8u * (n - 12u);          /* 8, 16, 24 bits out of the first bytes */
    return (uint32_t)t << k | h >> (32u - k);
}
/* word k of a quadword load */
SPR_I uint32_t spr_ldk(const uint8_t* ls, uint32_t q, uint32_t k) {
    uint32_t w; memcpy(&w, ls + (q & 0x3FFF0u) + 4u * k, 4);
    return __builtin_bswap32(w);
}

/* ---- byte rotates by a variable count, as a permute of the host lanes ---- */
#define SPR_R(s, h) (char)(((((h) ^ 3) + (s)) & 15) ^ 3)
#define SPR_ROW(s) { SPR_R(s,0), SPR_R(s,1), SPR_R(s,2), SPR_R(s,3), SPR_R(s,4), SPR_R(s,5), SPR_R(s,6), SPR_R(s,7), \
                     SPR_R(s,8), SPR_R(s,9), SPR_R(s,10), SPR_R(s,11), SPR_R(s,12), SPR_R(s,13), SPR_R(s,14), SPR_R(s,15) }
static const _Alignas(16) char spr_rot_tab[16][16] = {
    SPR_ROW(0), SPR_ROW(1), SPR_ROW(2), SPR_ROW(3), SPR_ROW(4), SPR_ROW(5), SPR_ROW(6), SPR_ROW(7),
    SPR_ROW(8), SPR_ROW(9), SPR_ROW(10), SPR_ROW(11), SPR_ROW(12), SPR_ROW(13), SPR_ROW(14), SPR_ROW(15) };
SPR_I V spr_rotqby_n(V a, uint32_t n) { return _mm_shuffle_epi8(a, _mm_load_si128((const __m128i*)spr_rot_tab[n & 15u])); }
SPR_I V spr_rotqby(V a, V b) { return spr_rotqby_n(a, spr_w0(b)); }

/* ---- insert a byte/half/word/doubleword: shufb with a mask made by cbd/chd/cwd/cdd for address `a` ---- */
static const _Alignas(16) uint32_t spr_wmask[4][4] = {
    { 0xFFFFFFFFu, 0, 0, 0 }, { 0, 0xFFFFFFFFu, 0, 0 }, { 0, 0, 0xFFFFFFFFu, 0 }, { 0, 0, 0, 0xFFFFFFFFu } };
SPR_I V spr_insw(V val, V old, uint32_t a) {
    return _mm_blendv_epi8(old, _mm_shuffle_epi32(val, 0), _mm_load_si128((const __m128i*)spr_wmask[(a >> 2) & 3u]));
}
SPR_I V spr_insd(V val, V old, uint32_t a) {
    const V k = (a & 8u) ? _mm_setr_epi32(0, 0, -1, -1) : _mm_setr_epi32(-1, -1, 0, 0);
    return _mm_blendv_epi8(old, _mm_shuffle_epi32(val, 0x44), k);
}

/* ---- single precision ---- */
/* 2 * |r|'s bits, unsigned: FLT_MAX or more is >= SPR_LIM */
#define SPR_LIM 0xFEFFFFFEu
SPR_I V spr_mag(V r) { return _mm_add_epi32(r, r); }
SPR_I V spr_max(V a, V b) { return _mm_max_epu32(a, b); }
SPR_I int spr_bad(V m) {
    const V k = _mm_set1_epi32((int)SPR_LIM);
    return _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_max_epu32(m, k), m)));
}
/* the same for a compare's operands: FLT_MAX itself compares as it should, what is beyond it (biased exponent 255) does not */
SPR_I int spr_badc(V m) {
    const V k = _mm_set1_epi32((int)0xFF000000u);
    return _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_max_epu32(m, k), m)));
}
SPR_I V spr_canon(V r) { return _mm_andnot_si128(_mm_cmpeq_epi32(_mm_add_epi32(r, r), _mm_setzero_si128()), r); }
/* A value the C compiler knows nothing about. It takes floating point for IEEE's, denormals included: x * 1.0 and
 * x - 0.0 as x, x + (y & 496) as x where it sees that the mask leaves nothing, a compare and a select as minps/maxps --
 * and all of them differ here for a denormal pattern, which the SPU's arithmetic reads as zero and its selects and
 * compares leave alone. What it knows of a value comes from constants, from integer operations, from stores it
 * forwards to loads, through branches. So everything a floating point operation reads (spu_regions.py, fvec) and
 * everything it makes (here) goes through this, which is no instruction. */
SPR_I V spr_k(V c) { __asm__("" : SPR_VREG(c)); return c; }
SPR_I V spr_fa(V a, V b) { return spr_k(spr_i(_mm_add_ps(spr_f(a), spr_f(b)))); }
SPR_I V spr_fs(V a, V b) { return spr_k(spr_i(_mm_sub_ps(spr_f(a), spr_f(b)))); }
SPR_I V spr_fm(V a, V b) { return spr_k(spr_i(_mm_mul_ps(spr_f(a), spr_f(b)))); }
SPR_I V spr_fma(V a, V b, V c)  { return spr_k(spr_i(_mm_fmadd_ps(spr_f(a), spr_f(b), spr_f(c)))); }
SPR_I V spr_fms(V a, V b, V c)  { return spr_k(spr_i(_mm_fmsub_ps(spr_f(a), spr_f(b), spr_f(c)))); }
SPR_I V spr_fnms(V a, V b, V c) { return spr_k(spr_i(_mm_fnmadd_ps(spr_f(a), spr_f(b), spr_f(c)))); }
SPR_I V spr_abs(V a) { return _mm_and_si128(a, _mm_set1_epi32(0x7FFFFFFF)); }
SPR_I V spr_fcgt(V a, V b)  { return spr_k(spr_i(_mm_cmpgt_ps(spr_f(a), spr_f(b)))); }
SPR_I V spr_fceq(V a, V b)  { return spr_k(spr_i(_mm_cmpeq_ps(spr_f(a), spr_f(b)))); }
SPR_I V spr_fcmgt(V a, V b) { return spr_k(spr_i(_mm_cmpgt_ps(spr_f(spr_abs(a)), spr_f(spr_abs(b))))); }
SPR_I V spr_fcmeq(V a, V b) { return spr_k(spr_i(_mm_cmpeq_ps(spr_f(spr_abs(a)), spr_f(spr_abs(b))))); }
/* the exact forms, any operand: the host's result where it is in range, integers in the other lanes */
#define SPR_X2(name, expr) SPR_COLD V spr_x_##name(V a_, V b_) { const V f = spr_##name(a_, b_); const int m = spr_bad(spr_mag(f)); \
    if (!m) return f; \
    const u128 a = spr_u(a_), b = spr_u(b_); u128 r = spr_u(f); \
    for (int i = 0; i < 4; i++) if (m >> i & 1) { const uint32_t x = a._u32[i], y = b._u32[i]; r._u32[i] = (expr); } return spr_v(r); }
#define SPR_X3(name, expr) SPR_COLD V spr_x_##name(V a_, V b_, V c_) { const V f = spr_##name(a_, b_, c_); const int m = spr_bad(spr_mag(f)); \
    if (!m) return f; \
    const u128 a = spr_u(a_), b = spr_u(b_), c = spr_u(c_); u128 r = spr_u(f); \
    for (int i = 0; i < 4; i++) if (m >> i & 1) { const uint32_t x = a._u32[i], y = b._u32[i], z = c._u32[i]; r._u32[i] = (expr); } return spr_v(r); }
#define SPR_XC(name, expr) SPR_COLD V spr_x_##name(V a_, V b_) { const int m = spr_badc(spr_max(spr_mag(a_), spr_mag(b_))); const V f = spr_##name(a_, b_); \
    if (!m) return f; \
    const u128 a = spr_u(a_), b = spr_u(b_); u128 r = spr_u(f); \
    for (int i = 0; i < 4; i++) if (m >> i & 1) { const uint32_t x = a._u32[i], y = b._u32[i]; r._u32[i] = (expr); } return spr_v(r); }
/* A sum of two terms more than 26 binades apart is the larger one (same signs), or the next value toward zero from it
 * (the exact sum lies between the two, and truncation takes the lower). */
SPR_I uint32_t spr_sum_lane(uint32_t x, uint32_t y) {
    const uint32_t ex = (x >> 23) & 0xFFu, ey = (y >> 23) & 0xFFu;
    if (ex > ey + 26u && ey) return x - ((x ^ y) >> 31);
    if (ey > ex + 26u && ex) return y - ((x ^ y) >> 31);
    return spu__fa_lane(x, y);
}
SPR_X2(fa, spr_sum_lane(x, y))
SPR_X2(fs, spr_sum_lane(x, y ^ 0x80000000u))
SPR_X2(fm, spu__fm_lane(x, y))
SPR_X3(fma,  spu__fma_lane(x, y, z, 0, 0))
SPR_X3(fms,  spu__fma_lane(x, y, z, 0, 0x80000000u))
SPR_X3(fnms, spu__fma_lane(x, y, z, 0x80000000u, 0))
SPR_XC(fcgt,  spu__sf_key(x) >  spu__sf_key(y) ? 0xFFFFFFFFu : 0u)
SPR_XC(fceq,  spu__sf_key(x) == spu__sf_key(y) ? 0xFFFFFFFFu : 0u)
SPR_XC(fcmgt, spu__sf_mag(x) >  spu__sf_mag(y) ? 0xFFFFFFFFu : 0u)
SPR_XC(fcmeq, spu__sf_mag(x) == spu__sf_mag(y) ? 0xFFFFFFFFu : 0u)

/* in a stretch that is computed again: each operation checked by itself, the exact form only where it is needed */
#define SPR_R2(n) SPR_I V spr_r_##n(V a, V b) { const V r = spr_##n(a, b); return SPR_UNLIKELY(spr_bad(spr_mag(r))) ? spr_k(spr_x_##n(a, b)) : r; }
#define SPR_R3(n) SPR_I V spr_r_##n(V a, V b, V c) { const V r = spr_##n(a, b, c); return SPR_UNLIKELY(spr_bad(spr_mag(r))) ? spr_k(spr_x_##n(a, b, c)) : r; }
#define SPR_RC(n) SPR_I V spr_r_##n(V a, V b) { return SPR_UNLIKELY(spr_badc(spr_max(spr_mag(a), spr_mag(b)))) ? spr_k(spr_x_##n(a, b)) : spr_##n(a, b); }
SPR_R2(fa) SPR_R2(fs) SPR_R2(fm) SPR_R3(fma) SPR_R3(fms) SPR_R3(fnms) SPR_RC(fcgt) SPR_RC(fceq) SPR_RC(fcmgt) SPR_RC(fcmeq)

/* ---- everything else: spu_helpers.h, which does not depend on the rounding mode ---- */
#define SPR_H1(n) SPR_I V spr_##n(V a) { return spr_v(spu_##n(spr_u(a))); }
#define SPR_H2(n) SPR_I V spr_##n(V a, V b) { return spr_v(spu_##n(spr_u(a), spr_u(b))); }
#define SPR_H3(n) SPR_I V spr_##n(V a, V b, V c) { return spr_v(spu_##n(spr_u(a), spr_u(b), spr_u(c))); }
#define SPR_HI(n) SPR_I V spr_##n(V a, int i) { return spr_v(spu_##n(spr_u(a), i)); }
#define SPR_HK(n) SPR_I V spr_##n(int i) { return spr_v(spu_##n(i)); }
SPR_HK(il) SPR_HK(ila) SPR_HK(ilh) SPR_HK(ilhu) SPR_HK(fsmbi)
SPR_HI(iohl)
SPR_H3(addx) SPR_H3(bgx) SPR_H3(sfx) SPR_H3(cgx) SPR_H3(mpya) SPR_H3(mpyhha) SPR_H3(mpyhhau)
SPR_I V spr_a(V a, V b)  { return _mm_add_epi32(a, b); }
SPR_I V spr_sf(V a, V b) { return _mm_sub_epi32(b, a); }
SPR_I V spr_and(V a, V b) { return _mm_and_si128(a, b); }
SPR_I V spr_or(V a, V b)  { return _mm_or_si128(a, b); }
SPR_I V spr_xor(V a, V b) { return _mm_xor_si128(a, b); }
SPR_I V spr_not(V a) { return _mm_xor_si128(a, _mm_set1_epi32(-1)); }
SPR_I V spr_nor(V a, V b) { return spr_not(_mm_or_si128(a, b)); }
SPR_I V spr_nand(V a, V b) { return spr_not(_mm_and_si128(a, b)); }
SPR_I V spr_andc(V a, V b) { return _mm_andnot_si128(b, a); }
SPR_I V spr_orc(V a, V b)  { return _mm_or_si128(a, spr_not(b)); }
SPR_I V spr_eqv(V a, V b)  { return spr_not(_mm_xor_si128(a, b)); }
SPR_I V spr_ceq(V a, V b)  { return _mm_cmpeq_epi32(a, b); }
SPR_I V spr_cgt(V a, V b)  { return _mm_cmpgt_epi32(a, b); }
SPR_I V spr_clgt(V a, V b) {
    const V k = _mm_set1_epi32((int)0x80000000u);
    return _mm_cmpgt_epi32(_mm_xor_si128(a, k), _mm_xor_si128(b, k));
}
SPR_I V spr_ai(V a, int i)   { return _mm_add_epi32(a, _mm_set1_epi32(i)); }
SPR_I V spr_sfi(V a, int i)  { return _mm_sub_epi32(_mm_set1_epi32(i), a); }
SPR_I V spr_andi(V a, int i) { return _mm_and_si128(a, _mm_set1_epi32(i)); }
SPR_I V spr_ori(V a, int i)  { return _mm_or_si128(a, _mm_set1_epi32(i)); }
SPR_I V spr_xori(V a, int i) { return _mm_xor_si128(a, _mm_set1_epi32(i)); }
SPR_I V spr_ceqi(V a, int i) { return _mm_cmpeq_epi32(a, _mm_set1_epi32(i)); }
SPR_I V spr_cgti(V a, int i) { return _mm_cmpgt_epi32(a, _mm_set1_epi32(i)); }
SPR_I V spr_clgti(V a, int i) { return spr_clgt(a, _mm_set1_epi32(i)); }
SPR_I V spr_shli(V a, int i) { i &= 0x3F; return i > 31 ? _mm_setzero_si128() : _mm_slli_epi32(a, i); }
SPR_I V spr_rotmi(V a, int i) { i = (0 - i) & 0x3F; return i > 31 ? _mm_setzero_si128() : _mm_srli_epi32(a, i); }
SPR_I V spr_rotmai(V a, int i) { i = (0 - i) & 0x3F; return _mm_srai_epi32(a, i > 31 ? 31 : i); }
SPR_I V spr_roti(V a, int i) { i &= 31; return i ? _mm_or_si128(_mm_slli_epi32(a, i), _mm_srli_epi32(a, 32 - i)) : a; }
SPR_I V spr_selb(V a, V b, V c) { return _mm_or_si128(_mm_andnot_si128(c, a), _mm_and_si128(c, b)); }
/* selb with a mask whose lanes are all ones or all zeros (a compare's result) */
SPR_I V spr_selw(V a, V b, V c) { return spr_i(_mm_blendv_ps(spr_f(a), spr_f(b), spr_f(c))); }
SPR_I V spr_mpy(V a, V b)   { return _mm_madd_epi16(_mm_and_si128(a, _mm_set1_epi32(0xFFFF)), b); }
SPR_I V spr_mpyu(V a, V b)  { const V k = _mm_set1_epi32(0xFFFF); return _mm_mullo_epi32(_mm_and_si128(a, k), _mm_and_si128(b, k)); }
SPR_I V spr_mpyh(V a, V b)  { return _mm_slli_epi32(_mm_mullo_epi16(_mm_srli_epi32(a, 16), b), 16); }
SPR_I V spr_mpyi(V a, int i) { return _mm_madd_epi16(_mm_and_si128(a, _mm_set1_epi32(0xFFFF)), _mm_set1_epi32(i & 0xFFFF)); }
SPR_I V spr_mpyui(V a, int i) { return _mm_mullo_epi32(_mm_and_si128(a, _mm_set1_epi32(0xFFFF)), _mm_set1_epi32(i & 0xFFFF)); }
SPR_I V spr_xsbh(V a) { return _mm_srai_epi16(_mm_slli_epi16(a, 8), 8); }
SPR_I V spr_xshw(V a) { return _mm_srai_epi32(_mm_slli_epi32(a, 16), 16); }
SPR_I V spr_ah(V a, V b)  { return _mm_add_epi16(a, b); }
SPR_I V spr_sfh(V a, V b) { return _mm_sub_epi16(b, a); }
SPR_I V spr_ahi(V a, int i) { return _mm_add_epi16(a, _mm_set1_epi16((short)i)); }
SPR_I V spr_ceqb(V a, V b) { return _mm_cmpeq_epi8(a, b); }
SPR_I V spr_ceqh(V a, V b) { return _mm_cmpeq_epi16(a, b); }
SPR_I V spr_ceqbi(V a, int i) { return _mm_cmpeq_epi8(a, _mm_set1_epi8((char)i)); }
SPR_I V spr_ceqhi(V a, int i) { return _mm_cmpeq_epi16(a, _mm_set1_epi16((short)i)); }
SPR_H2(cgth) SPR_H2(cgtb) SPR_H2(clgth) SPR_H2(clgtb)
SPR_H2(mpyhh) SPR_H2(mpys) SPR_H2(mpyhhu) SPR_H2(absdb) SPR_H2(avgb) SPR_H2(cg) SPR_H2(bg) SPR_H2(sumb) SPR_H2(fi)
SPR_H2(shl) SPR_H2(shlh) SPR_H2(rot) SPR_H2(roth) SPR_H2(shlqbi) SPR_H2(rotqbi) SPR_H2(shlqby)
SPR_H2(shlqbybi) SPR_H2(rotqbybi) SPR_H2(rotm) SPR_H2(rotma) SPR_H2(rothm) SPR_H2(rothma)
SPR_H2(rotqmbi) SPR_H2(rotqmby) SPR_H2(rotqmbybi) SPR_H2(cbx) SPR_H2(chx) SPR_H2(cwx) SPR_H2(cdx)
SPR_H1(clz) SPR_H1(cntb) SPR_H1(gb) SPR_H1(gbh) SPR_H1(gbb) SPR_H1(frsqest) SPR_H1(frest)
SPR_H1(xswd) SPR_H1(orx) SPR_H1(fsm) SPR_H1(fsmh) SPR_H1(fsmb)
SPR_HI(sfhi) SPR_HI(clgtbi) SPR_HI(clgthi) SPR_HI(cgthi) SPR_HI(cgtbi)
SPR_HI(andhi) SPR_HI(andbi) SPR_HI(orhi) SPR_HI(orbi) SPR_HI(xorhi) SPR_HI(xorbi)
SPR_HI(cflts) SPR_HI(cfltu) SPR_HI(csflt) SPR_HI(cuflt)
SPR_HI(shlhi) SPR_HI(rothi) SPR_HI(rotmhi) SPR_HI(rotmahi) SPR_HI(shlqbyi) SPR_HI(rotqbyi) SPR_HI(shlqbii) SPR_HI(rotqbii)
SPR_HI(rothmi) SPR_HI(rotqmbii) SPR_HI(rotqmbyi) SPR_HI(cbd) SPR_HI(chd) SPR_HI(cwd) SPR_HI(cdd)
SPR_H3(shufb) SPR_H1(fesd)
/* double precision rounds to nearest, with denormals: the caller's MXCSR for the one operation */
#define SPR_D1(n) SPR_COLD V spr_##n(uint32_t csr, V a) { spr_csr(csr); const V r = spr_v(spu_##n(spr_u(a))); spr_csr(SPR_CSR_RZ); return r; }
#define SPR_D2(n) SPR_COLD V spr_##n(uint32_t csr, V a, V b) { spr_csr(csr); const V r = spr_v(spu_##n(spr_u(a), spr_u(b))); spr_csr(SPR_CSR_RZ); return r; }
#define SPR_D3(n) SPR_COLD V spr_##n(uint32_t csr, V a, V b, V c) { spr_csr(csr); const V r = spr_v(spu_##n(spr_u(a), spr_u(b), spr_u(c))); spr_csr(SPR_CSR_RZ); return r; }
SPR_D1(frds) SPR_D2(dfa) SPR_D2(dfs) SPR_D2(dfm) SPR_D3(dfma) SPR_D3(dfms) SPR_D3(dfnms) SPR_D3(dfnma)

/* ---- one lane, as an integer ---- */
SPR_I uint32_t spr_b(int c) { return 0u - (uint32_t)c; }
SPR_I uint32_t spr_shl1(uint32_t a, uint32_t n) { n &= 0x3F; return n > 31 ? 0 : a << n; }
SPR_I uint32_t spr_rot1(uint32_t a, uint32_t n) { n &= 31; return n ? a << n | a >> (32 - n) : a; }
SPR_I uint32_t spr_rotm1(uint32_t a, uint32_t n) { n = (0u - n) & 0x3F; return n > 31 ? 0 : a >> n; }
SPR_I uint32_t spr_rotma1(uint32_t a, uint32_t n) { n = (0u - n) & 0x3F; return (uint32_t)((int32_t)a >> (n > 31 ? 31 : n)); }
SPR_I uint32_t spr_clz1(uint32_t a) { return a ? (uint32_t)__builtin_clz(a) : 32u; }
SPR_I uint32_t spr_xsbh1(uint32_t a) { return (uint32_t)(uint16_t)(int16_t)(int8_t)a | (uint32_t)(uint16_t)(int16_t)(int8_t)(a >> 16) << 16; }
SPR_I uint32_t spr_ceqbi1(uint32_t a, uint32_t i) {
    const uint32_t y = a ^ (i & 0xFFu) * 0x01010101u;
    return ((~(((y & 0x7F7F7F7Fu) + 0x7F7F7F7Fu) | y) & 0x80808080u) >> 7) * 0xFFu;
}
SPR_I uint32_t spr_ceqhi1(uint32_t a, uint32_t i) {
    const uint32_t y = a ^ (i & 0xFFFFu) * 0x00010001u;
    return ((~(((y & 0x7FFF7FFFu) + 0x7FFF7FFFu) | y) & 0x80008000u) >> 15) * 0xFFFFu;
}
SPR_I uint32_t spr_ahi1(uint32_t a, uint32_t i) { return ((a + (i & 0xFFFFu)) & 0xFFFFu) | ((a & 0xFFFF0000u) + (i << 16)); }
SPR_I V spr_insw1(uint32_t val, V old, uint32_t a) {
    return _mm_blendv_epi8(old, _mm_set1_epi32((int)val), _mm_load_si128((const __m128i*)spr_wmask[(a >> 2) & 3u]));
}

/* ---- out of line exits ---- */
SPR_COLD void spr_halt(spu_context* ctx, uint32_t csr, uint32_t pc, const char* what) {
    extern void spu_halt(spu_context*);
    spr_csr(csr);
    fprintf(stderr, "[spu] HALT-ASSERT %s pc=0x%05X img=%d\n", what, pc, ctx->image_id);
    ctx->pc = pc;
    ctx->status = SPU_STATUS_STOPPED_BY_HALT;
    spu_halt(ctx);
    abort();                            /* spu_halt does not return */
}
/* a callee that came back with a transfer pending, or to the wrong address */
/* rdch MFC_RdTagStat: what the last WrTagUpdate left in the context. The runtime's
 * function only for a context that is told to stop (it does not come back then).
 * SPR_TAG_STATUS_CALL: always the function, for tests that have their own. */
u128 spu_rdch(spu_context* ctx, uint32_t channel);
#ifndef SPR_TAG_STATUS_CALL
SPR_COLD V spr_tag_status_slow(spu_context* ctx, uint32_t csr) {
    const uint32_t now = _mm_getcsr(); spr_csr(csr);
    const u128 r = spu_rdch(ctx, MFC_RdTagStat); spr_csr(now); return spr_v(r); }
SPR_I V spr_tag_status(spu_context* ctx, uint32_t csr) {
    return SPR_UNLIKELY(ctx->stop_request) ? spr_tag_status_slow(ctx, csr) : spr_s(ctx->mfc_tag_status); }
#else
SPR_I V spr_tag_status(spu_context* ctx, uint32_t csr) {
    const uint32_t now = _mm_getcsr(); spr_csr(csr);
    const u128 r = spu_rdch(ctx, MFC_RdTagStat); spr_csr(now); return spr_v(r); }
#endif
SPR_COLD void spr_drain(spu_context* ctx, uint32_t csr, uint32_t ret) {
    spr_csr(csr);
    spu_drain_call(ctx, ret);
    spr_csr(SPR_CSR_RZ);
}
void spu_indirect_branch(spu_context* ctx);
void spu_wrch(spu_context* ctx, uint32_t channel, u128 value);
uint32_t spu_rchcnt(spu_context* ctx, uint32_t channel);
void spu_stop(spu_context* ctx);
void spu_halt(spu_context* ctx);

/* which blocks ran, for the tests (SPU_REGION_COVER) */
#ifdef SPU_REGION_COVER
extern uint8_t spr_cov[0x10000];
extern uint64_t spr_slow_n;
#define SPR_SLOW spr_slow_n++
#define SPR_BLOCK(a) spr_cov[(a) >> 2] = 1
#else
#define SPR_BLOCK(a) (void)0
#endif

/* a stretch of code computed again by the exact forms (the tests count them) */
#ifndef SPR_SLOW
#define SPR_SLOW (void)0
#endif

#define SPR_TRAMP 0xFFFFFFFFu           /* a region function's result: a transfer is pending */

#endif /* AVX2 and FMA, or AArch64 */

/* PS3_SPU_REGIONS=0 turns every region off (the lifted code runs). One definition for the program, as spu_context.h's
 * gates are. */
SPU_GATE int g_spu_regions = -1;        /* -1 unread */
static inline void spu_regions_init(void) {
    const char* e = getenv("PS3_SPU_REGIONS");
    int on = !(e && e[0] == '0' && !e[1]);
#if SPU_REGIONS_OK && defined(__x86_64__)
    /* a build for newer processors on an older one: AVX2, FMA, and a system that saves the wide registers */
    unsigned a = 0, b = 0, c = 0, d = 0, b7 = 0, lo = 0, hi = 0;
    if (__get_cpuid(1, &a, &b, &c, &d) && (c >> 12 & 1) && (c >> 27 & 1) && __get_cpuid_count(7, 0, &a, &b7, &d, &d) && (b7 >> 5 & 1))
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    if ((lo & 6u) != 6u) on = 0;
#endif
    g_spu_regions = on;
}

#endif /* SPU_REGION_H */

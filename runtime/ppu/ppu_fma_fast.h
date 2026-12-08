/*
 * ps3recomp - an exact fma() for lifted code on a processor without FMA.
 *
 * Lifted code computes every PowerPC fused multiply-add (fmadd, fmsub,
 * fnmadd, fnmsub and their single-precision forms) with the C library's
 * fma(a, c, b) (ppu_fmadd_core / ppu_fmadds_core in each lifted unit). Where
 * the processor has FMA that is one instruction. Where it has none (the
 * PlayStation 4's Jaguar; an x86-64-v2 build) it is a call of a software fma:
 * exact, and about 12 ns (musl's, measured on a Core i9-13900K) where the
 * instruction takes half a nanosecond.
 *
 * Most of those operations are single precision on single-precision values.
 * When a and c are both exactly representable as floats, their product is
 * exact in double (two 24-bit significands make at most 48 bits, and a
 * float's exponent range squared lies far inside a double's: no overflow, no
 * underflow, no subnormal), so a * c + b, computed in double without
 * contraction, is rounded once, which is what fma(a, c, b) is: the same
 * result, bit for bit, in every rounding mode. That costs two conversions and
 * a compare or two. Everything else goes to fma() as before:
 *
 *   - a or c not a float: a round trip through float that does not give back
 *     the same bits (compared as integers, so a denormals-are-zero mode
 *     cannot make a double denormal look like a zero that survived);
 *   - b a double denormal: under a denormals-are-zero mode the hardware would
 *     read it as zero, where a software fma does not;
 *   - a NaN result: whatever its payload and quietness, fma() gives the one it
 *     gives (musl returns a NaN b unchanged, where a * c + b would quiet it).
 *
 * Checked bit for bit against musl's fma (the PlayStation 4 toolchain's own
 * objects) over random singles and doubles and every combination of zeros,
 * infinities, NaNs (quiet and signalling, with payloads), denormals, the
 * largest and smallest values and halfway cases, in the four rounding modes,
 * with and without flush-to-zero and denormals-are-zero
 * (tests/test_ppu_fma_fast: ps3recomp's tools/ps4 run it with musl's objects).
 *
 * Use: force-include this header before a lifted unit (-include
 * ppu_fma_fast.h). It includes <math.h> (and <cmath>) itself first, so the
 * unit's own includes of them are already done, and then makes fma(...)
 * this function. Only a build without FMA gains from it: with the
 * instruction, fma() is already one.
 */
#ifndef PS3RECOMP_PPU_FMA_FAST_H
#define PS3RECOMP_PPU_FMA_FAST_H

#include <math.h>
#include <stdint.h>
#include <string.h>
#ifdef __cplusplus
#include <cmath>
#endif

static inline double ppu_fma_fast(double a, double c, double b)
{
#pragma STDC FP_CONTRACT OFF
    const double fa = (double)(float)a, fc = (double)(float)c;
    uint64_t ua, uc, ub, ra, rc;
    memcpy(&ua, &a, 8); memcpy(&ra, &fa, 8);
    memcpy(&uc, &c, 8); memcpy(&rc, &fc, 8);
    memcpy(&ub, &b, 8);
    if (ua == ra && uc == rc && ((ub & 0x7FF0000000000000ull) != 0 || (ub << 1) == 0)) {
        const double r = a * c + b;   /* the product is exact: one rounding */
        if (r == r) return r;
    }
    return fma(a, c, b);
}

#define fma(a, c, b) ppu_fma_fast((a), (c), (b))

/* Native code written against the lifted code (a port's hand-written bodies
 * for lifted functions) may name the compiler's builtin instead, which the
 * macro above does not reach: PPU_FMA_FAST_BUILTIN sends that through here
 * too. The result is the same either way; only the time differs. */
#ifdef PPU_FMA_FAST_BUILTIN
#define __builtin_fma(a, c, b) ppu_fma_fast((a), (c), (b))
#endif

#endif /* PS3RECOMP_PPU_FMA_FAST_H */

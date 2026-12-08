/*
 * ppu_fma_fast.h against the program's own fma(), bit for bit.
 *
 * Built without FMA and with the fma() to compare with linked in (for the
 * PlayStation 4: musl's, out of the toolchain's libc.a; tools/ps4/test_fma_fast.sh).
 * Every triple is run through ppu_fma_fast (the header's fma(...)) and
 * through (fma)(...) (the function itself), in the four rounding modes, each
 * with no flag, flush-to-zero, denormals-are-zero and both, and the two
 * results' bits compared:
 *
 *   - every combination of a list of edge values: zeros, the float and
 *     double denormal limits, the smallest and largest normals, infinities,
 *     NaNs quiet and signalling with payloads that a float keeps or loses,
 *     values that are not floats;
 *   - random triples: a and c singles over the float range (denormals
 *     included), b a single, a double over its range, a value that cancels
 *     a * c to a few units, or one that puts a * c + b halfway between two
 *     doubles.
 *
 * Exit status 0 when nothing differs. The count of triples the fast path
 * took is printed, so that a test that never reached it would show.
 */
#define _GNU_SOURCE
#include "ppu_fma_fast.h"

#include <fenv.h>
#include <float.h>
#include <stdio.h>
#include <stdlib.h>
#include <xmmintrin.h>

static uint64_t s_rng = 0x2545F4914F6CDD1Dull;
static uint64_t next(void) { s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17; return s_rng; }

static double from_bits(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }
static uint64_t bits(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }

/* a random single over the whole float range, denormals included */
static double rnd_single(void)
{
    uint32_t u = (uint32_t)next();
    if ((u & 0x7F800000u) == 0x7F800000u) u &= ~0x00800000u;   /* no inf/NaN here */
    float f; memcpy(&f, &u, 4);
    return (double)f;
}
/* a random finite double over the whole range */
static double rnd_double(void)
{
    uint64_t u = next();
    if ((u & 0x7FF0000000000000ull) == 0x7FF0000000000000ull) u &= ~0x0010000000000000ull;
    return from_bits(u);
}

static int s_fast_conditions(double a, double c, double b)   /* the header's own test, for the count */
{
    const double fa = (double)(float)a, fc = (double)(float)c;
    return bits(fa) == bits(a) && bits(fc) == bits(c) &&
           ((bits(b) & 0x7FF0000000000000ull) != 0 || (bits(b) << 1) == 0);
}

static unsigned long long s_n, s_fast, s_bad;
static const char* s_mode;

static void one(double a, double c, double b)
{
    volatile double va = a, vc = c, vb = b;   /* (no folding at compile time) */
    const double fast = fma(va, vc, vb);
    const double ref = (fma)(va, vc, vb);
    s_n++;
    if (s_fast_conditions(a, c, b)) s_fast++;
    if (bits(fast) != bits(ref)) {
        if (s_bad++ < 20)
            printf("DIFFER (%s): a %016llx c %016llx b %016llx: fast %016llx, fma %016llx\n", s_mode,
                   (unsigned long long)bits(a), (unsigned long long)bits(c), (unsigned long long)bits(b),
                   (unsigned long long)bits(fast), (unsigned long long)bits(ref));
    }
}

int main(int argc, char** argv)
{
    const long random_per_mode = argc > 1 ? atol(argv[1]) : 2000000;
    static const uint64_t edge_bits[] = {
        0x0000000000000000ull,   /* +0 */
        0x36A0000000000000ull,   /* the smallest float denormal, 2^-149 */
        0x380FFFFFC0000000ull,   /* the largest float denormal */
        0x3810000000000000ull,   /* FLT_MIN */
        0x3FF0000000000000ull,   /* 1 */
        0x3FF0000020000000ull,   /* 1 + 2^-23 */
        0x3FF5555555555555ull,   /* 4/3: not a float */
        0x47EFFFFFE0000000ull,   /* FLT_MAX */
        0x4C80000000000000ull,   /* 2^201: a double beyond the float range */
        0x2D30000000000000ull,   /* 2^-300 */
        0x0000000000000001ull,   /* the smallest double denormal */
        0x000FFFFFFFFFFFFFull,   /* the largest double denormal */
        0x0010000000000000ull,   /* DBL_MIN */
        0x7FEFFFFFFFFFFFFFull,   /* DBL_MAX */
        0x7FF0000000000000ull,   /* inf */
        0x7FF8000000000000ull,   /* the default quiet NaN */
        0x7FF8000020000000ull,   /* a quiet NaN whose payload a float keeps */
        0x7FF8000000000001ull,   /* a quiet NaN whose payload a float loses */
        0x7FF0000020000000ull,   /* a signalling NaN, payload a float keeps */
        0x7FF0000000000001ull,   /* a signalling NaN, payload a float loses */
    };
    enum { NE = sizeof edge_bits / sizeof edge_bits[0] };
    double edge[2 * NE];
    for (int i = 0; i < NE; i++) {
        edge[2 * i] = from_bits(edge_bits[i]);
        edge[2 * i + 1] = from_bits(edge_bits[i] | 0x8000000000000000ull);
    }
    static const int rounding[] = { FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO };
    static const char* rounding_name[] = { "nearest", "up", "down", "toward zero" };
    static const unsigned flags[] = { 0, 0x8000u, 0x0040u, 0x8040u };   /* FTZ, DAZ */
    static const char* flags_name[] = { "", " FTZ", " DAZ", " FTZ DAZ" };
    char mode[64];
    const unsigned csr0 = _mm_getcsr();
    for (int r = 0; r < 4; r++)
        for (int f = 0; f < 4; f++) {
            snprintf(mode, sizeof mode, "%s%s", rounding_name[r], flags_name[f]);
            s_mode = mode;
            fesetround(rounding[r]);
            _mm_setcsr((_mm_getcsr() & ~0x8040u) | flags[f]);
            for (int i = 0; i < 2 * NE; i++)
                for (int j = 0; j < 2 * NE; j++)
                    for (int k = 0; k < 2 * NE; k++) one(edge[i], edge[j], edge[k]);
            for (long n = 0; n < random_per_mode; n++) {
                const double a = rnd_single(), c = rnd_single();
                double b;
                switch (next() % 5) {
                case 0: b = rnd_single(); break;
                case 1: b = rnd_double(); break;
                case 2: {   /* cancels a * c to a few units of its last place */
                    const double p = a * c;   /* exact */
                    b = -p + (double)((int64_t)(next() % 9) - 4) * ldexp(1.0, ilogb(p) - 52);
                    break;
                }
                case 3: {   /* a * c + b halfway between two doubles (or just off it) */
                    const double p = a * c;
                    const int e = ilogb(p);
                    b = ldexp(1.0, e - 53) * ((next() & 1) ? 1.0 : -1.0);
                    if (next() & 1) b = nextafter(b, (next() & 1) ? INFINITY : -INFINITY);
                    if (p == 0) b = rnd_double();
                    break;
                }
                default: b = rnd_single() * ldexp(1.0, (int)(next() % 64) - 32); break;
                }
                one(a, c, b);
            }
            _mm_setcsr(csr0);
            fesetround(FE_TONEAREST);
        }
    printf("ppu_fma_fast: %llu triples (%llu through the fast path), %llu differ from fma()\n", s_n, s_fast, s_bad);
    return s_bad ? 1 : 0;
}

/* spu_region.h's operations against spu_helpers.h's references.
 *
 * The single precision forms run with MXCSR as region code has it (toward zero, flush to zero, denormals are zero);
 * each result is taken as spu_regions.py takes it: the host's, with +0 for -0, unless the group check reports it, and
 * then the exact form's. Operands are random bit patterns, the edges of every binade class, and pairs close to each
 * other. The other operations are compared with the helper of the same name.
 *
 *   clang -O2 -mavx2 -mfma -frounding-math -I.. -I../../../include test_spu_region_ops.c -o t && ./t [millions] */
#include "../spu_region.h"
#if !SPU_REGIONS_OK
int main(void) { puts("SKIP: no AVX2/FMA"); return 0; }
#else
int g_spu_ls_watch_n = 0; void spu_ls_watch_slow(uint32_t l, int w, const uint8_t* p, uint32_t pc, uint32_t lr) { (void)l; (void)w; (void)p; (void)pc; (void)lr; }
void spu_halt(spu_context* c) { (void)c; abort(); }
void spu_drain_call(spu_context* c, uint32_t r) { (void)c; (void)r; abort(); }
static uint64_t s = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
static const uint32_t edge[] = { 0, 0x80000000u, 1, 0x80000001u, 0x7FFFFF, 0x807FFFFFu, 0x800000, 0x80800000u, 0x800001, 0x3F800000, 0xBF800000u, 0x3F7FFFFF,
    0x3F800001, 0x7F7FFFFF, 0xFF7FFFFFu, 0x7F7FFFFE, 0x7F800000, 0xFF800000u, 0x7F800001, 0x7FC00000, 0xFFC00000u, 0x7FFFFFFF, 0xFFFFFFFFu, 0x7F000000, 0xFF000000u,
    0x7EFFFFFF, 0x4B800000, 0x4B7FFFFF, 0x33800000, 0x34000000, 0x00FFFFFF, 0x01000000, 0x20000000, 0x1FFFFFFF, 0x5F800000, 0x5F7FFFFF, 0x40490FDB };
static uint32_t word(int k)
{
    const uint64_t r = rnd();
    switch (k & 7) {
    case 0: return (uint32_t)r;                                                                    /* any bits */
    case 1: return edge[r % (sizeof edge / 4)];
    case 2: case 3: return (uint32_t)(r & 0x807FFFFFu) | (uint32_t)(117 + (r >> 40) % 20) << 23;    /* near 1 */
    case 4: return (uint32_t)(r & 0x80000000u) | (uint32_t)(120 + (r >> 40) % 14) << 23 | ((uint32_t)(r >> 8) & 0x7F0000u);   /* few bits: exact ties and zeros */
    case 5: return (uint32_t)(r & 0x807FFFFFu) | (uint32_t)(1 + (r >> 40) % 254) << 23;             /* any normal */
    case 6: return (uint32_t)(r & 0x807FFFFFu) | (uint32_t)((r >> 40) % 6) << 23;                   /* tiny */
    default: return (uint32_t)(r & 0x807FFFFFu) | (uint32_t)(250 + (r >> 40) % 6) << 23;            /* huge */
    }
}
static u128 vec(int mode) { u128 a; for (int i = 0; i < 4; i++) a._u32[i] = word(mode >= 0 ? mode : (int)(rnd() >> 13)); return a; }
static u128 near_of(u128 a) { u128 r; for (int i = 0; i < 4; i++) { const uint64_t q = rnd(); r._u32[i] = a._u32[i] ^ ((q & 1) ? 0x80000000u : 0); r._u32[i] += (uint32_t)((q >> 8) & 3) << ((q >> 16) % 24); } return r; }
static long bad, n, slow;
static void cmp(const char* name, V got, u128 want, u128 a, u128 b, u128 c)
{
    const u128 g = spr_u(got);
    n++;
    if (memcmp(&g, &want, 16)) {
        if (bad++ < 20) for (int i = 0; i < 4; i++) if (g._u32[i] != want._u32[i])
            printf("%s lane %d: %08X %08X %08X -> %08X, want %08X\n", name, i, a._u32[i], b._u32[i], c._u32[i], g._u32[i], want._u32[i]);
    }
}
#define FP2(op) do { V f = spr_##op(spr_v(a), spr_v(b)); if (spr_bad(spr_mag(f))) { slow++; f = spr_x_##op(spr_v(a), spr_v(b)); } cmp(#op, spr_canon(f), spu_##op##_ref(a, b), a, b, a); cmp("r_" #op, spr_canon(spr_r_##op(spr_v(a), spr_v(b))), spu_##op##_ref(a, b), a, b, a); \
    cmp("x_" #op, spr_canon(spr_x_##op(spr_v(a), spr_v(b))), spu_##op##_ref(a, b), a, b, a); } while (0)
#define FP3(op) do { V f = spr_##op(spr_v(a), spr_v(b), spr_v(c)); if (spr_bad(spr_mag(f))) { slow++; f = spr_x_##op(spr_v(a), spr_v(b), spr_v(c)); } cmp(#op, spr_canon(f), spu_##op##_ref(a, b, c), a, b, c); } while (0)
#define FC2(op) do { V f = spr_##op(spr_v(a), spr_v(b)); if (spr_badc(spr_max(spr_mag(spr_v(a)), spr_mag(spr_v(b))))) f = spr_x_##op(spr_v(a), spr_v(b)); cmp(#op, f, spu_##op##_ref(a, b), a, b, a); } while (0)
#define I2(op) cmp(#op, spr_##op(spr_v(a), spr_v(b)), spu_##op(a, b), a, b, a)
#define II(op, i) cmp(#op, spr_##op(spr_v(a), i), spu_##op(a, i), a, spu_splat_u32((uint32_t)(i)), a)
#define I1(op) cmp(#op, spr_##op(spr_v(a)), spu_##op(a), a, a, a)
/* the tag status: from the context, and from the runtime (with its own rounding) when the context is told to stop */
static spu_context s_tagctx; static long s_tagcalls; static unsigned s_tagcsr;
u128 spu_rdch(spu_context* ctx, uint32_t channel) {
    (void)ctx; s_tagcalls++; s_tagcsr = _mm_getcsr() & SPR_CSR_FIELDS;
    return spu_splat_u32(channel == MFC_RdTagStat ? 0xABCDEF01u : 0u); }
static int test_tag_status(uint32_t csr) {
    int bad = 0; spr_csr(SPR_CSR_RZ);
    for (uint32_t i = 0; i < 64; i++) {
        s_tagctx.mfc_tag_status = i * 0x9E3779B9u; s_tagctx.stop_request = 0;
        if (spr_w0(spr_tag_status(&s_tagctx, csr)) != i * 0x9E3779B9u || s_tagcalls) bad = 1; }
    s_tagctx.stop_request = 1;
    if (spr_w0(spr_tag_status(&s_tagctx, csr)) != 0xABCDEF01u || s_tagcalls != 1) bad = 1;
    if (s_tagcsr != (csr & SPR_CSR_FIELDS)) bad = 1;                                /* the caller's rounding in there */
    if ((_mm_getcsr() & SPR_CSR_FIELDS) != (SPR_CSR_RZ & SPR_CSR_FIELDS)) bad = 1;  /* the region's afterwards */
    spr_csr(csr); return bad; }
int main(int argc, char** argv)
{
    const long m = (argc > 1 ? atol(argv[1]) : 4) * 1000000L;
    const uint32_t csr = _mm_getcsr();
    spr_csr(SPR_CSR_RZ);
    for (long k = 0; k < m; k++) {
        const int mode = (k & 3) ? (int)(k >> 2) & 7 : -1;
        u128 a = vec(mode), b = (k & 16) ? near_of(a) : vec((k & 32) ? mode : -1), c = vec((k & 64) ? mode : -1);
        if ((k & 0x300) == 0x300) { c = spu_fm_ref(a, b); c = near_of(c); }        /* a*b and c close: cancellation */
        FP2(fa); FP2(fs); FP2(fm); FP3(fma); FP3(fms); FP3(fnms); FC2(fcgt); FC2(fceq); FC2(fcmgt); FC2(fcmeq);
        if (k & 7) continue;
        if (k & 8) { for (int i = 0; i < 4; i++) { a._u32[i] = (uint32_t)rnd(); b._u32[i] = (k & 128) ? (uint32_t)rnd() & 0x3F3F3F3Fu : (uint32_t)rnd(); c._u32[i] = (uint32_t)rnd(); } }
        I2(a); I2(sf); I2(and); I2(or); I2(xor); I2(nor); I2(nand); I2(andc); I2(orc); I2(eqv); I2(ceq); I2(cgt); I2(clgt); I2(mpy); I2(mpyu); I2(mpyh); I2(mpyhhu); I2(mpyhh);
        I2(ah); I2(sfh); I2(ceqb); I2(ceqh); I2(rotqby); I2(shl); I2(rot); I2(rotm); I2(rotma); I2(rotqmby); I2(shlqby); I2(fi); I2(cg); I2(bg);
        I1(xsbh); I1(xshw); I1(clz); I1(frest); I1(frsqest); I1(fsm); I1(orx); I1(gb); I1(xswd);
        const int i10 = (int)(rnd() % 1024) - 512, i7 = (int)(rnd() % 128);
        II(ai, i10); II(sfi, i10); II(andi, i10); II(ori, i10); II(xori, i10); II(ceqi, i10); II(cgti, i10); II(clgti, i10); II(mpyi, i10); II(mpyui, i10);
        II(ceqbi, i10); II(ceqhi, i10); II(ahi, i10); II(shli, i7); II(rotmi, i7); II(rotmai, i7); II(roti, i7); II(rotqbyi, i7); II(shlqbyi, i7); II(rotqmbyi, i7);
        II(cflts, 173); II(cfltu, 160); II(csflt, 155); II(cuflt, 150);
        cmp("selb", spr_selb(spr_v(a), spr_v(b), spr_v(c)), spu_selb(a, b, c), a, b, c);
        cmp("shufb", spr_shufb(spr_v(a), spr_v(b), spr_v(c)), spu_shufb_ref(a, b, c), a, b, c);
        const uint32_t ad = (uint32_t)rnd();
        /* one lane, as an integer */
#define S1(name, got, want) do { n++; if ((uint32_t)(got) != (want)._u32[0]) { if (bad++ < 20) printf("%s: %08X %08X -> %08X, want %08X%c", name, a._u32[0], b._u32[0], (uint32_t)(got), (want)._u32[0], 10); } } while (0)
        const uint32_t x = a._u32[0], y = b._u32[0], i = (uint32_t)i10;
        S1("shl1", spr_shl1(x, y), spu_shl(a, b)); S1("rot1", spr_rot1(x, y), spu_rot(a, b)); S1("rotm1", spr_rotm1(x, y), spu_rotm(a, b)); S1("rotma1", spr_rotma1(x, y), spu_rotma(a, b));
        S1("shli1", spr_shl1(x, (uint32_t)i7), spu_shli(a, i7)); S1("roti1", spr_rot1(x, (uint32_t)i7), spu_roti(a, i7));
        S1("rotmi1", spr_rotm1(x, (uint32_t)i7), spu_rotmi(a, i7)); S1("rotmai1", spr_rotma1(x, (uint32_t)i7), spu_rotmai(a, i7));
        S1("clz1", spr_clz1(x), spu_clz(a)); S1("xsbh1", spr_xsbh1(x), spu_xsbh(a)); S1("ceqbi1", spr_ceqbi1(x, i), spu_ceqbi(a, i10)); S1("ceqhi1", spr_ceqhi1(x, i), spu_ceqhi(a, i10)); S1("ahi1", spr_ahi1(x, i), spu_ahi(a, i10));
        { const uint32_t z = (x & 0xFFFFFF00u) | (i & 0xFFu); u128 q = spu_splat_u32(z); S1("ceqbi1 same", spr_ceqbi1(z, i), spu_ceqbi(q, i10)); S1("ceqhi1 same", spr_ceqhi1((x << 16) | (i & 0xFFFFu), i), spu_ceqhi(spu_splat_u32((x << 16) | (i & 0xFFFFu)), i10)); }
        S1("clgt1", spr_b(x > y), spu_clgt(a, b)); S1("cgt1", spr_b((int32_t)x > (int32_t)y), spu_cgt(a, b)); S1("ceq1", spr_b(x == y), spu_ceq(a, b));
        S1("cgti1", spr_b((int32_t)x > (int32_t)i), spu_cgti(a, i10)); S1("clgti1", spr_b(x > i), spu_clgti(a, i10)); S1("sfi1", i - x, spu_sfi(a, i10));
        S1("mpy1", (int32_t)(int16_t)x * (int32_t)(int16_t)y, spu_mpy(a, b)); S1("mpyu1", (uint32_t)(uint16_t)x * (uint32_t)(uint16_t)y, spu_mpyu(a, b));
        S1("mpyh1", ((x >> 16) * (y & 0xFFFFu)) << 16, spu_mpyh(a, b)); S1("mpyi1", (int32_t)(int16_t)x * (int32_t)i10, spu_mpyi(a, i10)); S1("mpyui1", (uint32_t)(uint16_t)x * (i & 0xFFFFu), spu_mpyui(a, i10));
        S1("xshw1", (int32_t)(int16_t)x, spu_xshw(a)); S1("andbi1", x & ((i & 0xFFu) * 0x01010101u), spu_andbi(a, i10)); S1("orbi1", x | ((i & 0xFFu) * 0x01010101u), spu_orbi(a, i10));
        S1("andhi1", x & ((i & 0xFFFFu) * 0x00010001u), spu_andhi(a, i10)); S1("orhi1", x | ((i & 0xFFFFu) * 0x00010001u), spu_orhi(a, i10)); S1("xorhi1", x ^ ((i & 0xFFFFu) * 0x00010001u), spu_xorhi(a, i10)); S1("xorbi1", x ^ ((i & 0xFFu) * 0x01010101u), spu_xorbi(a, i10));
        S1("iohl1", x | (i & 0xFFFFu), spu_iohl(a, (int)(i & 0xFFFFu)));
        S1("rotqby lane 0", spr_w0(spr_rotqby_n(spr_v(a), y)), spu_rotqby(a, b));
        { uint8_t m[16]; for (int k2 = 0; k2 < 4; k2++) { const uint32_t w = __builtin_bswap32(a._u32[k2]); memcpy(m + 4 * k2, &w, 4); }
          S1("ldw", spr_ldw(m - 0, 0, y), spu_rotqby(a, b)); S1("ldk", spr_ldk(m, 0, 0), a); }
        cmp("insw1", spr_insw1(x, spr_v(b), ad), spu_shufb_ref(a, b, spu_cwd(spu_splat_u32(ad), 0)), a, b, a);
        const u128 sel = spu_ceq_ref(a, near_of(a));
        cmp("selw", spr_selw(spr_v(a), spr_v(b), spr_v(sel)), spu_selb(a, b, sel), a, b, sel);
        cmp("insw", spr_insw(spr_v(a), spr_v(b), ad), spu_shufb_ref(a, b, spu_cwd(spu_splat_u32(ad), 0)), a, b, a);
        cmp("insd", spr_insd(spr_v(a), spr_v(b), ad), spu_shufb_ref(a, b, spu_cdd(spu_splat_u32(ad), 0)), a, b, a);
        cmp("mpya", spr_mpya(spr_v(a), spr_v(b), spr_v(c)), spu_mpya(a, b, c), a, b, c);
    }
    spr_csr(csr);
    if (test_tag_status(csr)) { puts("test_spu_region_ops: the tag status is wrong"); bad++; }
    printf("test_spu_region_ops: %ld results compared, %ld different, %ld by the exact path\n", n, bad, slow);
    return bad != 0;
}
#endif

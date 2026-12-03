/*
 * Standalone unit test for the RSX fragment-program decompiler.
 *
 * Build (no D3D12 dependency), from this directory:
 *   cc -std=c11 -Wall -Wextra -I../../../include \
 *       test_fp_decompiler.c ../rsx_fp_decompiler.c -o test_fp
 *
 * Exercises the decode path (word swap, source swizzle/type, opcode -> HLSL,
 * dest mask, inline constants) by hand-assembling tiny programs and checking
 * the generated HLSL contains the expected expressions, then the colour
 * export selection: which register file the fragment colour comes out of, and
 * how many SV_TARGETs a program that writes more than one export gets.
 */

#define _POSIX_C_SOURCE 200809L   /* setenv */
#include "../rsx_fp_decompiler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;

/* Store host word H into guest bytes so that rsx_fp_read_word(p) == H.
 * rsx_fp_read_word does be32-load then 16-bit half-swap, so we invert: the
 * guest stores big-endian of swap16(H). */
static void put_word(u8* p, u32 h)
{
    u32 be = (h << 16) | (h >> 16);
    p[0] = (u8)(be >> 24); p[1] = (u8)(be >> 16);
    p[2] = (u8)(be >> 8);  p[3] = (u8)(be);
}

static void put_float(u8* p, float f)
{
    u32 h; memcpy(&h, &f, 4);
    put_word(p, h);
}

static void check(const char* test, const char* hlsl, const char* needle)
{
    if (strstr(hlsl, needle)) {
        printf("[PASS] %s -- found \"%s\"\n", test, needle);
        g_pass++;
    } else {
        printf("[FAIL] %s -- missing \"%s\"\nHLSL:\n%s\n", test, needle, hlsl);
        g_fail++;
    }
}

static void check_absent(const char* test, const char* hlsl, const char* needle)
{
    if (!strstr(hlsl, needle)) {
        printf("[PASS] %s -- no \"%s\"\n", test, needle);
        g_pass++;
    } else {
        printf("[FAIL] %s -- unexpected \"%s\"\nHLSL:\n%s\n", test, needle, hlsl);
        g_fail++;
    }
}

static void check_true(const char* test, int cond)
{
    if (cond) { printf("[PASS] %s\n", test); g_pass++; }
    else      { printf("[FAIL] %s\n", test); g_fail++; }
}

/* OPDEST/SRC bit helpers (mirror the decoder's macros). */
#define OPC(x)      ((u32)(x) << 24)
#define OUTMASK_ALL (0xFu << 9)
#define END         (1u << 0)
#define OUTREG(i)   ((u32)(i) << 1)
#define OUTHALF     (1u << 7)
#define INSRC(x)    ((u32)(x) << 13)
#define TEXU(x)     ((u32)(x) << 17)
#define SWZ_IDENT   ((0u<<9)|(1u<<11)|(2u<<13)|(3u<<15))
#define T_TEMP      0u
#define T_INPUT     1u
#define T_CONST     2u
#define REG(i)      ((u32)(i) << 2)
/* The execution condition, exec_if lt/eq/gt at [18:20] with its swizzle at
 * [21:28]. All three bits set is unconditional; an all-zero source word is
 * "never", which suppresses the write -- so every instruction below carries
 * this, as a real program's does. */
#define EXEC_ALWAYS ((7u << 18) | (0u << 21) | (1u << 23) | (2u << 25) | (3u << 27))

/* SHADER_CONTROL: 0x40 exports fp32 (colour from r0/r2/r3/r4), clear exports
 * fp16 (colour from h0/h4/h6/h8). */
#define CTRL_32BIT  0x40u
#define CTRL_16BIT  0x00u

/* rsx_fp_program_known against rsx_fp_program_size and rsx_fp_scan over
 * programs that a title rewrites in place: constants patched, an instruction
 * word changed, another program copied over the address, a program ended
 * earlier or run on into what lies behind it. */
static u32 s_rng = 0x2545F491u;
static u32 rnd(void)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 17; s_rng ^= s_rng << 5;
    return s_rng;
}
#define KNOWN_SLOTS 24
#define KNOWN_BYTES 4096u
static _Alignas(64) u8 s_known[KNOWN_SLOTS][KNOWN_BYTES];
static u8 s_known_base[6][KNOWN_BYTES];
static rsx_fp_constant_block s_known_a, s_known_b;

static u32 known_constant_word(void)
{
    static const u32 odd[] = { 0x7FC00000u, 0x7F800000u, 0xFF800000u, 0x7F7FFFFFu, 0x7F61B1E6u, 0x7F61B1E7u, 0x80000000u, 1u };
    const u32 r = rnd();
    return (r & 7u) ? rnd() & 0x7F7FFFFFu : odd[(r >> 8) % 8u];
}
/* `n` instructions of random words; every second one or so takes a constant. */
static void known_make(u8* p, u32 n, u32 seed_words)
{
    u32 off = 0;
    for (u32 i = 0; i < n; i++) {
        u32 w[4];
        for (u32 k = 0; k < 4; k++) w[k] = i < 3 ? seed_words * (i * 4u + k + 1u) : rnd();   /* the same start for some */
        w[0] = (w[0] & ~1u) | (i + 1u == n);
        for (u32 k = 1; k < 4; k++) w[k] = (w[k] & ~3u) | (rnd() & 1u);                       /* no constant */
        const int has = i && (rnd() & 1u);
        if (has) w[1u + rnd() % 3u] = (w[2] & ~3u) | 2u;
        for (u32 k = 0; k < 4; k++) put_word(p + off + k * 4u, w[k]);
        off += 16u;
        if (has) {
            for (u32 k = 0; k < 4; k++) put_word(p + off + k * 4u, known_constant_word());
            off += 16u;
        }
    }
}
static int known_agrees(const u8* p, u64 where)
{
    u64 key = 0; u32 tex = ~0u;
    const u32 size = rsx_fp_program_size(p, KNOWN_BYTES);
    const int count = size ? rsx_fp_scan(p, size, &s_known_a, &key, &tex) : -1;
    const rsx_fp_program* k = rsx_fp_program_known(p, KNOWN_BYTES, where, &s_known_b);
    if (count < 0) return k == NULL;
    return k && k->size == size && k->key == key && k->tex == tex && k->count == (u32)count &&
           s_known_b.count == (u32)count &&
           !memcmp(s_known_a.values, s_known_b.values, (size_t)count * 16u);
}
static void test_known_programs(void)
{
    u32 bad = 0, ended = 0;
    for (u32 b = 0; b < 6; b++) known_make(s_known_base[b], 3u + b * 11u, b < 3 ? 0x01020304u : 0x0F1E2D3Cu * (b + 1u));
    for (u32 s = 0; s < KNOWN_SLOTS; s++) memcpy(s_known[s], s_known_base[s % 6u], KNOWN_BYTES);
    for (u32 i = 0; i < 60000u; i++) {
        const u32 s = rnd() % KNOWN_SLOTS;
        u8* p = s_known[s];
        const u32 size = rsx_fp_program_size(p, KNOWN_BYTES);
        const u32 at = size ? (rnd() % (size / 16u)) * 16u : 0u;
        switch (rnd() % 8u) {
        case 0: case 1:                             /* the program, its constants new */
            memcpy(p, s_known_base[rnd() % 6u], KNOWN_BYTES);
            /* fall through */
        case 2: case 3: {                           /* a constant patched in place */
            u32 off = 0;
            while (off + 16u <= size) {
                const u32 w1 = rsx_fp_read_word(p + off + 4), w2 = rsx_fp_read_word(p + off + 8), w3 = rsx_fp_read_word(p + off + 12);
                off += 16u;
                if ((w1 & 3u) == 2u || (w2 & 3u) == 2u || (w3 & 3u) == 2u) {
                    if (rnd() & 1u) put_word(p + off + (rnd() & 3u) * 4u, known_constant_word());
                    off += 16u;
                }
            }
            break; }
        case 4:                                     /* one bit of it, anywhere */
            p[at + rnd() % 16u] ^= (u8)(1u << (rnd() & 7u));
            break;
        case 5:                                     /* ended here */
            put_word(p + at, rsx_fp_read_word(p + at) | 1u);
            break;
        case 6:                                     /* or not ended, into what is behind it */
            if (!(rnd() & 3u)) put_word(p + at, rsx_fp_read_word(p + at) & ~1u);
            break;
        default:                                    /* the same again */
            break;
        }
        ended += !rsx_fp_program_size(p, KNOWN_BYTES);
        bad += !known_agrees(p, s * KNOWN_BYTES);
        if (!rsx_fp_program_size(p, KNOWN_BYTES)) memcpy(p, s_known_base[s % 6u], KNOWN_BYTES);
        if (i == 30000u) rsx_fp_programs_forget();
    }
    rsx_fp_programs_forget();
    printf("known programs: %u without an end, %u wrong\n", ended, bad);
    check_true("known_programs_agree_with_the_scan", bad == 0);
    check_true("known_programs_unaligned_left_to_the_scan",
               rsx_fp_program_known(s_known[0] + 16, KNOWN_BYTES - 16u, 0, &s_known_b) == NULL);
}

int main(void)
{
    char hlsl[16384];

    /* RSX_FP_DEBUG=<hash>:<n>:<reg>: the named register, captured after the
     * program's n-th instruction, becomes colour target 0 with alpha 1 --
     * in that program only. The variable is read once, on the first
     * decompile, so this runs first. */
    {
        u8 prog[32];
        u32 mask_xy = (1u<<9)|(1u<<10);
        put_word(prog + 0, OPC(0x02) | mask_xy | OUTREG(1));          /* MUL r1.xy, r0, r0 */
        put_word(prog + 4, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, T_TEMP | REG(0) | SWZ_IDENT);
        put_word(prog + 12, 0);
        put_word(prog + 16, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END); /* MOV r0, COL0 */
        put_word(prog + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 24, 0);
        put_word(prog + 28, 0);
        char spec[64];
        snprintf(spec, sizeof spec, "%llx:1:r1.xyyy", (unsigned long long)
                 rsx_fp_structural_hash(prog, sizeof prog, 1469598103934665603ull));
        setenv("RSX_FP_DEBUG", spec, 1);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("fp_debug_capture", hlsl,
              "r[1].xy = _v.xy; }\n"
              "    _rsx_dbg = (float4)((r[1]).xyyy);\n"
              "    { float4 _v = (float4)((input.col0).xyzw);");
        check("fp_debug_export", hlsl, "_d.w = 1.0; r[0] = _d; h[0] = _d; }\n"
                                       "    float4 _o = r[0];");
        u8 other[16];
        memcpy(other, prog + 16, sizeof other);
        rsx_fp_decompile(other, sizeof(other), CTRL_32BIT, hlsl, sizeof(hlsl));
        check_absent("fp_debug_other_program", hlsl, "_rsx_dbg");
        unsetenv("RSX_FP_DEBUG");
    }

    /* Test 1: MOV r0, COL0  (write all, END). */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END); /* MOV, COL0 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);        /* src0 = INPUT */
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        int n = rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        printf("-- test1 MOV: %d instr\n", n);
        check("mov_dest",   hlsl, "r[0].xyzw =");
        check("mov_input",  hlsl, "input.col0");
        check("mov_entry",  hlsl, "float4 main(PSInput input) : SV_TARGET {");
        check("mov_return", hlsl, "    float4 _o = r[0];\n"
                                  "    return (_o == _o) ? _o : (float4)0;\n}\n");
    }

    /* Test 2: MUL r1.xy, r0, r0  (partial write mask). */
    {
        u8 prog[16];
        u32 mask_xy = (1u<<9)|(1u<<10);
        put_word(prog + 0, OPC(0x02) | mask_xy | OUTREG(1) | END); /* MUL, dest r1 */
        put_word(prog + 4, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, T_TEMP | REG(0) | SWZ_IDENT);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("mul_mask", hlsl, "r[1].xy =");
        check("mul_expr", hlsl, "(r[0]).xyzw) * ((r[0]).xyzw)");
    }

    /* Test 3: MAD r0, r0, CONST, r0 with inline constant + saturate. */
    {
        u8 prog[32];
        put_word(prog + 0, OPC(0x04) | OUTMASK_ALL | (1u<<31) | END); /* MAD + SAT */
        put_word(prog + 4, T_TEMP  | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, T_CONST | SWZ_IDENT);                      /* src1 CONST */
        put_word(prog + 12, T_TEMP | REG(0) | SWZ_IDENT);
        put_float(prog + 16, 0.5f);  /* inline constant float4 */
        put_float(prog + 20, 0.25f);
        put_float(prog + 24, 0.0f);
        put_float(prog + 28, 1.0f);
        int n = rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        printf("-- test3 MAD: %d instr\n", n);
        check("mad_sat",   hlsl, "saturate(");
        check("mad_const", hlsl, "float4(0.5,0.25,0,1)");

        /* ...and the buffered variant, which hoists that constant into b1. */
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(prog, sizeof(prog), CTRL_32BIT, 0,
                                     hlsl, sizeof(hlsl), &nk);
        check_true("mad_buffered_count", nk == 1);
        check("mad_buffered", hlsl, "fp_constants[0]");
    }

    /* Test 4: TEX r0, TC0 from texture unit 3. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(3) | END); /* TEX */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("tex_sample", hlsl, "rsx_tex[3].Sample(rsx_samp[3]");
        check("tex_coord",  hlsl, "input.tc0");
    }

    /* Test 5: negate + abs on a source (MOV r0, -|r1|). */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | END);
        put_word(prog + 4, T_TEMP | REG(1) | SWZ_IDENT | (1u<<17) | (1u<<29)
                           | EXEC_ALWAYS); /* neg+abs */
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("neg_abs", hlsl, "-(abs((r[1]).xyzw))");
    }

    /* Test 6: the export register file follows SHADER_CONTROL, not whichever
     * temp was written. A program writing h0 exports h0 with 16-bit exports
     * and r0 with 32-bit ones. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTHALF | END);
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_16BIT, hlsl, sizeof(hlsl));
        check("h0_16bit", hlsl, "float4 _o = h[0];");
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("h0_32bit", hlsl, "float4 _o = r[0];");
    }

    /* Test 7: MRT. The second colour export is r2 with 32-bit exports and h4
     * with 16-bit ones, so the same instruction is a second render target in
     * one mode and an ordinary temp write in the other. A deferred pass
     * writing both planes has to come out as a struct of SV_TARGETs; a
     * material shader accumulating into r2 while its colour goes to h0 must
     * not. */
    {
        u8 prog[32];
        put_word(prog +  0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTREG(0));
        put_word(prog +  4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog +  8, 0);
        put_word(prog + 12, 0);
        put_word(prog + 16, OPC(0x01) | OUTMASK_ALL | INSRC(2) | OUTREG(2) | END);
        put_word(prog + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 24, 0);
        put_word(prog + 28, 0);

        int n = rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        printf("-- test7 MRT: %d instr\n", n);
        check("mrt_struct",  hlsl, "struct PSOutput {\n"
                                   "    float4 t0 : SV_TARGET0;\n"
                                   "    float4 t1 : SV_TARGET1;\n"
                                   "};\n");
        check("mrt_entry",   hlsl, "PSOutput main(PSInput input) {");
        check("mrt_t0",      hlsl, "float4 _o0 = r[0];\n"
                                   "    _out.t0 = (_o0 == _o0) ? _o0 : (float4)0;");
        check("mrt_t1",      hlsl, "float4 _o1 = r[2];\n"
                                   "    _out.t1 = (_o1 == _o1) ? _o1 : (float4)0;");
        check("mrt_return",  hlsl, "    return _out;\n}\n");
        check_absent("mrt_no_target2", hlsl, "SV_TARGET2");

        /* ...and the alpha test still patches it, testing target 0's alpha. */
        check_true("mrt_alpha_patched",
                   rsx_fp_apply_alpha_test(hlsl, sizeof(hlsl), 0x204u, 0.5f) == 1);
        check("mrt_alpha_type", hlsl, "PSOutput _rsx_out = _out;");
        check("mrt_alpha_cmp",  hlsl, "if (!(_rsx_out.t0.a > _rsx_alpha_ref)) discard;");

        /* The same program under 16-bit exports: r2 is a plain temp there, so
         * the colour is h0 alone and nothing about the output changes. */
        rsx_fp_decompile(prog, sizeof(prog), CTRL_16BIT, hlsl, sizeof(hlsl));
        check_absent("mrt_16bit_single", hlsl, "PSOutput");
        check("mrt_16bit_h0", hlsl, "float4 _o = h[0];");
    }

    /* Test 8: all four exports, and the highest written one decides how many
     * targets come out -- r3 alone still declares SV_TARGET0 through 2. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTREG(3) | END);
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("r3_target0", hlsl, "float4 t0 : SV_TARGET0;");
        check("r3_target2", hlsl, "float4 t2 : SV_TARGET2;");
        check("r3_reads",   hlsl, "float4 _o2 = r[3];");
        check_absent("r3_no_target3", hlsl, "SV_TARGET3");
    }

    /* Test 9: the structural hash separates programs that differ only in
     * which export register they write -- so a pipeline cache keyed on it
     * cannot hand an MRT program the single-target program's shader. It is
     * the instruction bytes that are hashed, and the destination register is
     * one of them; nothing had to be added for the MRT case. */
    {
        u8 single[16], mrt[16];
        put_word(single + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTREG(0) | END);
        put_word(single + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(single + 8, 0);
        put_word(single + 12, 0);
        memcpy(mrt, single, sizeof mrt);
        put_word(mrt + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTREG(2) | END);

        const u64 seed = 1469598103934665603ull;
        const u64 hs = rsx_fp_structural_hash(single, sizeof single, seed);
        const u64 hm = rsx_fp_structural_hash(mrt, sizeof mrt, seed);
        check_true("hash_nonzero", hs != 0 && hm != 0);
        check_true("hash_distinguishes_mrt", hs != hm);
        check_true("hash_stable",
                   hs == rsx_fp_structural_hash(single, sizeof single, seed));
    }

    /* Test 10: IFE with an else branch. The IFE's SRC1/SRC2 hold the else and
     * end addresses in words; each side must land in its own HLSL block, not
     * run one after the other (Crazy Taxi's uber shader drew the city black
     * that way). @0 IFE(cc0.x > 0) else=@32 end=@48; @16 MOV r0,COL0;
     * @32 MOV r0,COL1; @48 LIF r1,r0 END. */
    {
        u8 prog[64];
        const u32 exec_gt_x = (1u << 20);   /* exec_if gr, cond swizzle x */
        put_word(prog +  0, OPC(0x02));
        put_word(prog +  4, exec_gt_x);
        put_word(prog +  8, (1u << 31) | (32u >> 2));   /* branch, else */
        put_word(prog + 12, 48u >> 2);                  /* end */
        put_word(prog + 16, OPC(0x01) | OUTMASK_ALL | INSRC(1));
        put_word(prog + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 24, 0);
        put_word(prog + 28, 0);
        put_word(prog + 32, OPC(0x01) | OUTMASK_ALL | INSRC(2));
        put_word(prog + 36, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 40, 0);
        put_word(prog + 44, 0);
        put_word(prog + 48, OPC(0x3C) | OUTMASK_ALL | OUTREG(1) | END);
        put_word(prog + 52, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 56, 0);
        put_word(prog + 60, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        const char* ife  = strstr(hlsl, "    if (cc0.x > 0.0) {\n");
        const char* then = strstr(hlsl, "input.col0");
        const char* els  = strstr(hlsl, "    } else {\n");
        const char* alt  = strstr(hlsl, "input.col1");
        const char* lif  = strstr(hlsl, "float4(1.0, ");
        check_true("ife_order", ife && then && els && alt && lif &&
                                ife < then && then < els && els < alt && alt < lif);
        check_absent("ife_not_skipped", hlsl, "flow-control op skipped");
        check_absent("lif_handled", hlsl, "unhandled FP opcode");
    }

    /* A unit bound to a 3D texture (SET_TEXTURE_FORMAT dimension 3) is
     * declared Texture3D and sampled with three coordinates; TXP divides
     * them by w. inFAMOUS 2's occlusion volumes look up an 8x8x8 cone LUT. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(0) | END); /* TEX TC0 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_set_volume_units(1u);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("vol_decl",   hlsl, "Texture3D   rsx_tex0 : register(t0);");
        check("vol_sample", hlsl, "rsx_tex0.Sample(rsx_samp[0], ((input.tc0).xyzw).xyz)");
        put_word(prog + 0, OPC(0x18) | OUTMASK_ALL | INSRC(4) | TEXU(0) | END); /* TXP TC0 */
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("vol_txp", hlsl, "rsx_tex0.Sample(rsx_samp[0], ((input.tc0).xyzw).xyz / ((input.tc0).xyzw).w)");
        /* No volume units: the array declaration and 2D sample as before. */
        rsx_fp_set_volume_units(0);
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(0) | END);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("vol_none", hlsl, "rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy)");
        check_absent("vol_none_decl", hlsl, "Texture3D");
    }

    /* A predicated write is a select, not a blend: MOV r0, COL0 executed
     * only where CC0 > 0 must keep r0 bit for bit in the other components.
     * lerp(r0, v, mask) is arithmetic, so an Inf/NaN in either operand
     * leaks into the components the condition leaves alone. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END); /* MOV r0, COL0 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | (1u << 20) |          /* exec_if gt */
                           (0u << 21) | (1u << 23) | (2u << 25) | (3u << 27));
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("pred_select", hlsl,
              "r[0].xyzw = (_p.xyzw != 0.0) ? _v.xyzw : r[0].xyzw;");
        check_absent("pred_no_lerp", hlsl, "lerp(");
    }

    /* EXP_TEX (OPDEST bit 21, the _bx2 modifier) returns the fetch as x*2-1
     * on every lane, on any unit, and the unit's own texel conversions step
     * aside for it (RPCS3 _process_texel). inFAMOUS 2 reads its tangent-space
     * normal maps that way; read unexpanded, every normal leaned towards
     * (1,1,1). */
    {
        u8 prog[16];
        u32 ops[16] = {0};
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(0) | (1u << 21) | END); /* TEX TC0, EXP_TEX */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("bx2_expanded", hlsl, "((rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy)) * 2.0 - 1.0)");

        /* Gamma and the biased remap on every lane of the unit: a _bx2 fetch
         * still comes back as x*2-1, not through the unit's conversions. */
        ops[0] = 0xFFu;
        rsx_fp_set_texel_ops(ops);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        rsx_fp_set_texel_ops(NULL);
        check("bx2_over_texop", hlsl, "((rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy)) * 2.0 - 1.0)");
        check_absent("bx2_no_texop_call", hlsl, "rsx_texop0(rsx_tex");

        /* Without the bit the unit's conversions apply, as before. */
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(0) | END);
        rsx_fp_set_texel_ops(ops);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        rsx_fp_set_texel_ops(NULL);
        check("texop_without_bx2", hlsl, "rsx_texop0(rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy))");
        check_absent("texop_without_bx2_math", hlsl, "* 2.0 - 1.0");
    }

    /* SRC2 bit 31 (perspective_corr) on a texcoord read multiplies the input
     * by 1/w (RPCS3 FragmentProgramDecompiler: "Perspective correct flag
     * multiplies the result by 1/w"). inFAMOUS 2's water writes uv*w from the
     * vertex program and samples TC2 with the flag set; read raw, uv*w lands
     * far outside the screen copy and the river samples black. The helper
     * takes the whole input, so the program does not name input.position
     * (which would give it a WPOS-scaled build of its own). */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(6) | TEXU(0) | END); /* TEX TC2 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 1u << 31);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("persp_tc_scaled", hlsl, "(input.tc2 * _rsx_inv_w(input))");
        check("persp_helper",    hlsl, "#define _rsx_inv_w(i)");
        check_absent("persp_no_wpos", hlsl, "input.position");

        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("persp_off_raw",    hlsl, "((input.tc2).xyzw).xy");
        check_absent("persp_off_no_helper", hlsl, "_rsx_inv_w");
    }

    /* FACING (input 0xE) is +1 on a front face and -1 on a back face; the
     * face flag is declared only in a program that reads it. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(0xE) | END); /* MOV r0, FACING */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("facing_decl", hlsl, "    bool _rsx_front : SV_IsFrontFace;\n");
        check("facing_read", hlsl, "(input._rsx_front ? float4(1,1,1,1) : float4(-1,-1,-1,-1))");
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END);   /* MOV r0, COL0 */
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check_absent("facing_not_declared", hlsl, "SV_IsFrontFace");
    }

    /* WPOS on an antialiased target held at its sample grid: every sample
     * reads the centre of its pixel. A perspective-corrected texcoord keeps
     * reading w from the same SV_POSITION, which the rewrite leaves alone. */
    {
        u8 prog[32];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(0));            /* MOV r0, WPOS */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        put_word(prog + 16, OPC(0x17) | OUTMASK_ALL | OUTREG(1) | INSRC(6) | TEXU(0) | END);
        put_word(prog + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);              /* TEX r1, TC2 */
        put_word(prog + 24, 0);
        put_word(prog + 28, 1u << 31);
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(prog, sizeof prog, CTRL_32BIT, 0, hlsl, sizeof hlsl, &nk);
        char before[sizeof hlsl];
        memcpy(before, hlsl, sizeof hlsl);

        check_true("wpos_grid_1x1_noop", rsx_fp_apply_wpos_grid(hlsl, sizeof hlsl, 1, 1) == 0 &&
                                         !strcmp(before, hlsl));
        check_true("wpos_grid_short_buffer",
                   rsx_fp_apply_wpos_grid(hlsl, (u32)strlen(hlsl) + 8, 2, 1) == -1 &&
                   !strcmp(before, hlsl));
        check_true("wpos_grid_2x1", rsx_fp_apply_wpos_grid(hlsl, sizeof hlsl, 2, 1) == 1);
        check("wpos_grid_first_line", hlsl,
              "float4 main(PSInput input) : SV_TARGET {\n"
              "    input.position.xy = floor(input.position.xy / float2(2, 1)) + 0.5;\n");
        check("wpos_grid_inv_w_kept", hlsl, "_rsx_inv_w(input)");
        check_true("wpos_grid_once", rsx_fp_apply_wpos_grid(hlsl, sizeof hlsl, 2, 1) == -1);

        /* Two colour exports: the PSOutput entry point. */
        put_word(prog + 16, OPC(0x01) | OUTMASK_ALL | OUTREG(2) | INSRC(0) | END); /* MOV r2, WPOS */
        put_word(prog + 28, 0);
        rsx_fp_decompile_buffered_ex(prog, sizeof prog, CTRL_32BIT, 0, hlsl, sizeof hlsl, &nk);
        check_true("wpos_grid_mrt_2x2", rsx_fp_apply_wpos_grid(hlsl, sizeof hlsl, 2, 2) == 1);
        check("wpos_grid_mrt_line", hlsl,
              "PSOutput main(PSInput input) {\n"
              "    input.position.xy = floor(input.position.xy / float2(2, 2)) + 0.5;\n");

        /* No WPOS read: byte-identical. */
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END);      /* MOV r0, COL0 */
        rsx_fp_decompile_buffered_ex(prog, 16, CTRL_32BIT, 0, hlsl, sizeof hlsl, &nk);
        memcpy(before, hlsl, sizeof hlsl);
        check_true("wpos_grid_no_wpos_noop", rsx_fp_apply_wpos_grid(hlsl, sizeof hlsl, 2, 2) == 0 &&
                                             !strcmp(before, hlsl));
    }

    /* WPOS follows the SET_SHADER_WINDOW convention through fp_alpha.y/.z in a
     * buffered program; an unbuffered one has no fp_alpha and reads the host
     * position as before. A program that does not read WPOS gets no helper. */
    {
        u8 prog[16];
        u32 nk = 0;
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(0) | END); /* MOV r0, WPOS */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile_buffered_ex(prog, sizeof prog, CTRL_32BIT, 0, hlsl, sizeof hlsl, &nk);
        check("wpos_buffered_read",   hlsl, "_rsx_wpos(input.position)");
        check("wpos_buffered_helper", hlsl,
              "#define _rsx_wpos(p) float4((p).x + fp_alpha.z, "
              "(fp_alpha.y != 0.0 ? fp_alpha.y - (p).y : (p).y) + fp_alpha.z, (p).z, (p).w)");
        rsx_fp_decompile(prog, sizeof prog, CTRL_32BIT, hlsl, sizeof hlsl);
        check("wpos_unbuffered_identity", hlsl, "#define _rsx_wpos(p) (p)\n");

        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END); /* MOV r0, COL0 */
        rsx_fp_decompile_buffered_ex(prog, sizeof prog, CTRL_32BIT, 0, hlsl, sizeof hlsl, &nk);
        check_absent("wpos_no_read_no_helper", hlsl, "_rsx_wpos");

    }

    /* Per-source input precision modifiers: DWORD2 bits 19-21 (SRC0), 22-24
     * (SRC1) and 25-27 (SRC2) clamp the operand after abs and before negate.
     * 1 half, 2 fixed12, 3 fixed9, 4 saturate; 0 and 5-7 leave it alone. */
    {
        static const char* const range[8] = {
            NULL, "-65504.0, 65504.0", "-2.0, 2.0", "-1.0, 1.0", "0.0, 1.0",
            NULL, NULL, NULL };
        static const char* const slot_name[3] = { "src0", "src1", "src2" };
        for (int slot = 0; slot < 3; slot++) {
            for (u32 v = 0; v < 8; v++) {
                u8 prog[16];
                u32 w1 = T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS;
                u32 w2 = T_TEMP | REG(0) | SWZ_IDENT;
                u32 w3 = T_TEMP | REG(0) | SWZ_IDENT;
                w2 |= v << (19 + 3 * slot);
                put_word(prog + 0, OPC(0x04) | OUTMASK_ALL | OUTREG(1) | END); /* MAD r1, r0, r0, r0 */
                put_word(prog + 4, w1);
                put_word(prog + 8, w2);
                put_word(prog + 12, w3);
                rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
                char name[64], want[128];
                snprintf(name, sizeof name, "prec_mod_%s_%u", slot_name[slot], v);
                if (range[v]) {
                    snprintf(want, sizeof want, "clamp((r[0]).xyzw, %s)", range[v]);
                    check(name, hlsl, want);
                } else {
                    check_absent(name, hlsl, "clamp(");
                }
            }
        }

        /* abs is applied first, then the clamp, then the negate:
         * MUL r1, -|r0|, r0 with SRC0 fixed9. */
        u8 prog[16];
        put_word(prog + 0, OPC(0x02) | OUTMASK_ALL | OUTREG(1) | END);
        put_word(prog + 4, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS | (1u << 29) | (1u << 17));
        put_word(prog + 8, T_TEMP | REG(0) | SWZ_IDENT | (3u << 19));
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("prec_mod_abs_clamp_negate", hlsl,
              "-(clamp(abs((r[0]).xyzw), -1.0, 1.0))");
    }

    /* Soft-particle fade through the whole decompile: a synthetic, hand-encoded
     * four-instruction program (not taken from any title) in the shape the
     * clamp matters for, MUL r0, tex, |depth difference| with SRC1 fixed9.
     *   TEX r1, TC0, unit 0          particle colour
     *   TEX r5, TC1, unit 1          scene depth
     *   ADD r5, r5, -{0.25}          minus the fragment's depth (inline const)
     *   MUL r0, r1, |r5| (fixed9)    fade, END
     * Without the clamp the colour is multiplied by the raw difference. */
    {
        u8 prog[80];
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | OUTREG(1) | INSRC(4) | TEXU(0));
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        put_word(prog + 16, OPC(0x17) | OUTMASK_ALL | OUTREG(5) | INSRC(5) | TEXU(1));
        put_word(prog + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 24, 0);
        put_word(prog + 28, 0);
        put_word(prog + 32, OPC(0x03) | OUTMASK_ALL | OUTREG(5));
        put_word(prog + 36, T_TEMP | REG(5) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 40, T_CONST | SWZ_IDENT | (1u << 17));          /* -CONST */
        put_word(prog + 44, 0);
        for (int i = 0; i < 4; i++) put_float(prog + 48 + 4 * i, 0.25f);
        put_word(prog + 64, OPC(0x02) | OUTMASK_ALL | OUTREG(0) | END);
        put_word(prog + 68, T_TEMP | REG(1) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 72, T_TEMP | REG(5) | SWZ_IDENT | (1u << 18) | (3u << 22)); /* |r5|, fixed9 */
        put_word(prog + 76, 0);
        int n = rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check_true("soft_particle_count", n == 4);
        check("soft_particle_body", hlsl,
              "    { float4 _v = (float4)(rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy)); r[1].xyzw = _v.xyzw; }\n"
              "    { float4 _v = (float4)(rsx_tex[1].Sample(rsx_samp[1], ((input.tc1).xyzw).xy)); r[5].xyzw = _v.xyzw; }\n"
              "    { float4 _v = (float4)(((r[5]).xyzw) + (-((float4(0.25,0.25,0.25,0.25)).xyzw))); r[5].xyzw = _v.xyzw; }\n"
              "    { float4 _v = (float4)(((r[1]).xyzw) * (clamp(abs((r[5]).xyzw), -1.0, 1.0))); r[0].xyzw = _v.xyzw; }\n");
        check("soft_particle_export", hlsl, "    float4 _o = r[0];\n");

        /* The same program with the modifier cleared keeps the raw operand. */
        put_word(prog + 72, T_TEMP | REG(5) | SWZ_IDENT | (1u << 18));
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("soft_particle_no_mod", hlsl, "(((r[1]).xyzw) * (abs((r[5]).xyzw)))");
        check_absent("soft_particle_no_mod_clamp", hlsl, "clamp(");
    }

    /* DDX + TXD on a gamma unit: the unit's texels are converted by
     * rsx_texop<u> (rsx_fp_set_texel_ops), and the gradient sample is wrapped
     * in it like any other sample. */
    {
        u8 prog[32];
        u32 ops[16] = {0};
        u32 nk = 0;
        put_word(prog + 0, 0x15400680);   /* DDX h0.xy, h1 (xyzw) */
        put_word(prog + 4, 0x1C9DC904);
        put_word(prog + 8, 0x0001C800);
        put_word(prog + 12, 0x0001C800);
        put_word(prog + 16, 0x19081E9D);  /* TXD h14, unit 4, END */
        put_word(prog + 20, 0x1C9D5D0C);  /* coord h3.zwzz */
        put_word(prog + 24, 0x00015D08);  /* ddx   h2.zwzz */
        put_word(prog + 28, 0x0001C90C);  /* ddy   h3.xyzw */
        ops[4] = 7;                       /* sRGB to linear on R, G and B */
        rsx_fp_set_texel_ops(ops);
        int len = rsx_fp_decompile_buffered_ex(prog, sizeof prog, CTRL_32BIT, 0,
                                               hlsl, sizeof hlsl, &nk);
        rsx_fp_set_texel_ops(NULL);
        check_true("txd_gamma_translates", len > 0);
        check("txd_sample_grad", hlsl,
              "rsx_tex[4].SampleGrad(rsx_samp[4], ((h[3]).zwzz).xy, ((h[2]).zwzz).xy, ((h[3]).xyzw).xy)");
        check("txd_ddx", hlsl, "ddx((h[1]).xyzw)");
        check("txd_gamma_wrap", hlsl, "rsx_texop4(rsx_tex[4].SampleGrad(");
    }

    test_known_programs();

    printf("\n===========================================\n");
    printf("Results: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

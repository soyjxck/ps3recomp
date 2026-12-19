/*
 * ps3recomp - RSX Fragment Program (NV40 ISA) → HLSL decompiler
 *
 * See rsx_fp_decompiler.h and docs/RSX_FRAGMENT_PROGRAM.md.
 *
 * The encoding (4 words / 16 bytes per instruction; CONST sources carry an
 * inline 16-byte constant in the following slot) is taken verbatim from
 * Mesa/nouveau nvfx_shader.h. Bit positions are spelled out as named macros
 * below so this file is self-documenting.
 */

#include <stdlib.h>
#include "rsx_fp_decompiler.h"
#include <stdio.h>
#include <string.h>
#include "ps3emu/log_first.h"
#include "ps3emu/ps3_env_once.h"

/* ---- DWORD 0 (OPDEST) --------------------------------------------------- */
#define FP_END              (1u << 0)
#define FP_OUT_REG_SHIFT    1
#define FP_OUT_REG_MASK     (63u << 1)
#define FP_OUT_HALF         (1u << 7)
#define FP_COND_WRITE       (1u << 8)
#define FP_OUT_MASK_SHIFT   9          /* X@9 Y@10 Z@11 W@12 */
#define FP_INPUT_SRC_SHIFT  13
#define FP_INPUT_SRC_MASK   (15u << 13)
#define FP_TEX_UNIT_SHIFT   17
#define FP_TEX_UNIT_MASK    (15u << 17)
#define FP_OPCODE_SHIFT     24
#define FP_OPCODE_MASK      (0x3Fu << 24)
#define FP_OUT_NONE         (1u << 30)
#define FP_OUT_SAT          (1u << 31)

/* ---- DWORD 1/2/3 (SRC0/1/2) --------------------------------------------- */
#define FP_REG_TYPE_SHIFT   0
#define FP_REG_TYPE_MASK    (3u << 0)
#define   FP_REG_TYPE_TEMP  0
#define   FP_REG_TYPE_INPUT 1
#define   FP_REG_TYPE_CONST 2
#define FP_SRC_REG_SHIFT    2
#define FP_SRC_REG_MASK     (63u << 2)
#define FP_SRC_HALF         (1u << 8)
#define FP_SRC_SWZ_SHIFT    9          /* X@9 Y@11 Z@13 W@15, 2 bits each */
#define FP_SRC_NEGATE       (1u << 17)
#define FP_SRC0_ABS         (1u << 29) /* in DWORD1 */
#define FP_SRC1_ABS         (1u << 18) /* in DWORD2 */
#define FP_BRANCH           (1u << 31) /* DWORD2 bit31: instruction is a branch */

/* ---- Execution-condition / condition-code fields (SRC0 = DWORD1) ---------
 * The NV40 fragment ISA predicates each instruction on a condition register
 * (CC0/CC1). Layout verified against RPCS3's RSXFragmentProgram.h SRC0 union
 * (exec_if_lt@18, exec_if_eq@19, exec_if_gr@20, cond_swizzle@21..28,
 * cond_mod_reg_index@30, cond_reg_index@31) and OPDEST.set_cond@8. All three
 * exec bits set (0b111) == unconditional (the default); none set == never.
 * Dropped entirely until now: MEASURED present in 4 of this capture's 43
 * fragment programs (scratch/a010_reports/fragment/, cond_detail_out.txt) —
 * genuine SET_CC→exec_if producer/consumer pairs (incl. conditional TEX). */
#define FP_EXEC_IF_LT       (1u << 18)
#define FP_EXEC_IF_EQ       (1u << 19)
#define FP_EXEC_IF_GR       (1u << 20)
#define FP_COND_SWZ_SHIFT   21          /* X@21 Y@23 Z@25 W@27, 2 bits each */
#define FP_COND_MOD_REG     (1u << 30)  /* set_cond WRITE target: cc0/cc1     */
#define FP_COND_REG         (1u << 31)  /* exec_if READ source:   cc0/cc1     */

/* ---- Opcodes ------------------------------------------------------------ */
enum {
    OP_NOP=0x00, OP_MOV=0x01, OP_MUL=0x02, OP_ADD=0x03, OP_MAD=0x04,
    OP_DP3=0x05, OP_DP4=0x06, OP_DST=0x07, OP_MIN=0x08, OP_MAX=0x09,
    OP_SLT=0x0A, OP_SGE=0x0B, OP_SLE=0x0C, OP_SGT=0x0D, OP_SNE=0x0E,
    OP_SEQ=0x0F, OP_FRC=0x10, OP_FLR=0x11, OP_KIL=0x12, OP_PK4B=0x13,
    OP_UP4B=0x14, OP_DDX=0x15, OP_DDY=0x16, OP_TEX=0x17, OP_TXP=0x18,
    OP_TXD=0x19, OP_RCP=0x1A, OP_RSQ=0x1B, OP_EX2=0x1C, OP_LG2=0x1D,
    OP_LIT=0x1E, OP_LRP=0x1F, OP_STR=0x20, OP_SFL=0x21, OP_COS=0x22,
    OP_SIN=0x23, OP_PK2H=0x24, OP_UP2H=0x25, OP_POW=0x26, OP_PK4UB=0x27,
    OP_UP4UB=0x28, OP_PK2US=0x29, OP_UP2US=0x2A, OP_PKG=0x2C, OP_UPG=0x2D, OP_DP2A=0x2E, OP_TXL=0x2F,
    OP_TXB=0x31, OP_RFL=0x36, OP_DP2=0x38, OP_NRM=0x39, OP_DIV=0x3A,
    OP_DIVSQ=0x3B, OP_LIF=0x3C, OP_FENCT=0x3D, OP_FENCB=0x3E
};

const char* rsx_fp_opcode_name(u32 op)
{
    switch (op) {
    case OP_NOP: return "NOP"; case OP_MOV: return "MOV"; case OP_MUL: return "MUL";
    case OP_ADD: return "ADD"; case OP_MAD: return "MAD"; case OP_DP3: return "DP3";
    case OP_DP4: return "DP4"; case OP_DST: return "DST"; case OP_MIN: return "MIN";
    case OP_MAX: return "MAX"; case OP_SLT: return "SLT"; case OP_SGE: return "SGE";
    case OP_SLE: return "SLE"; case OP_SGT: return "SGT"; case OP_SNE: return "SNE";
    case OP_SEQ: return "SEQ"; case OP_FRC: return "FRC"; case OP_FLR: return "FLR";
    case OP_KIL: return "KIL"; case OP_DDX: return "DDX"; case OP_DDY: return "DDY";
    case OP_TEX: return "TEX"; case OP_TXP: return "TXP"; case OP_TXD: return "TXD";
    case OP_RCP: return "RCP"; case OP_RSQ: return "RSQ"; case OP_EX2: return "EX2";
    case OP_LG2: return "LG2"; case OP_LIT: return "LIT"; case OP_LRP: return "LRP";
    case OP_STR: return "STR"; case OP_SFL: return "SFL"; case OP_COS: return "COS";
    case OP_SIN: return "SIN"; case OP_POW: return "POW"; case OP_DP2A: return "DP2A";
    case OP_TXL: return "TXL"; case OP_TXB: return "TXB"; case OP_RFL: return "RFL";
    case OP_DIV: return "DIV"; case OP_DP2: return "DP2"; case OP_NRM: return "NRM";
    case OP_DIVSQ: return "DIVSQ"; case OP_LIF: return "LIF";
    case OP_PK4B: return "PK4B"; case OP_UP4B: return "UP4B"; case OP_PK2H: return "PK2H";
    case OP_UP2H: return "UP2H"; case OP_PK4UB: return "PK4UB"; case OP_UP4UB: return "UP4UB";
    case OP_PK2US: return "PK2US"; case OP_UP2US: return "UP2US"; case OP_PKG: return "PKG";
    case OP_UPG: return "UPG";
    case OP_FENCT: return "FENCT"; case OP_FENCB: return "FENCB";
    default:     return "?";
    }
}

/* ------------------------------------------------------------------------- */

u32 rsx_fp_read_word(const u8* p)
{
    u32 be = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
    return (be << 16) | (be >> 16);   /* 16-bit half-word swap */
}

u32 rsx_fp_program_size(const u8* ucode, u32 max_bytes)
{
    if (!ucode) return 0;
    u32 off = 0;
    while (off + 16 <= max_bytes) {
        u32 w0 = rsx_fp_read_word(ucode + off + 0);
        u32 w1 = rsx_fp_read_word(ucode + off + 4);
        u32 w2 = rsx_fp_read_word(ucode + off + 8);
        u32 w3 = rsx_fp_read_word(ucode + off + 12);
        off += 16;
        /* A CONST source pulls an inline 16-byte constant slot. */
        if (((w1 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST ||
            ((w2 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST ||
            ((w3 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST) {
            if (off + 16 <= max_bytes) off += 16;
        }
        if (w0 & FP_END) return off;
    }
    return 0;
}

static int fp_instruction_has_constant(u32 w1, u32 w2, u32 w3)
{
    return
        ((w1 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) ==
            FP_REG_TYPE_CONST ||
        ((w2 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) ==
            FP_REG_TYPE_CONST ||
        ((w3 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) ==
            FP_REG_TYPE_CONST;
}

unsigned long long g_rsx_fp_nonfinite_constants = 0;

/* An inline fragment constant is never legitimately non-finite.  A NaN one
 * poisons every pixel the program touches, which on an FP16 HDR target shows
 * up as a saturated white fill rather than as an obviously broken draw.
 * Substitute zero and count it so the underlying bad read stays visible. */
u32 rsx_fp_sanitize_constant_word(u32 w)
{
    float f;
    memcpy(&f, &w, sizeof f);
    if (f == f && f <= 3.0e38f && f >= -3.0e38f)
        return w;
    g_rsx_fp_nonfinite_constants++;
    return 0;
}

int rsx_fp_collect_constants(
    const u8* ucode, u32 max_bytes, rsx_fp_constant_block* out)
{
    if (!ucode || !out)
        return -1;
    /* Only count: every reader stops there, and clearing the whole 32 KB
     * block twice a draw was a measurable share of the draw engine. */
    out->count = 0;

    u32 off = 0;
    while (off + 16 <= max_bytes) {
        const u32 w0 = rsx_fp_read_word(ucode + off + 0);
        const u32 w1 = rsx_fp_read_word(ucode + off + 4);
        const u32 w2 = rsx_fp_read_word(ucode + off + 8);
        const u32 w3 = rsx_fp_read_word(ucode + off + 12);
        off += 16;
        if (fp_instruction_has_constant(w1, w2, w3)) {
            if (off + 16 > max_bytes ||
                out->count >= RSX_FP_MAX_INLINE_CONSTANTS)
                return -1;
            for (u32 component = 0; component < 4; ++component)
                out->values[out->count][component] =
                    rsx_fp_sanitize_constant_word(
                        rsx_fp_read_word(ucode + off + component * 4));
            out->count++;
            off += 16;
        }
        if (w0 & FP_END)
            return (int)out->count;
    }
    return -1;
}

/* The draw engine's per-draw pass over a program: its inline constants,
 * exactly as rsx_fp_collect_constants collects them (and failing where it
 * fails), and in the same walk a key for the program's structure -- every
 * instruction word with the constant slots left out, and the counts. Not
 * rsx_fp_structural_hash: that one's values name programs in per-title
 * switches (RSX_FP_SAT_ALPHA) and stay as they are, at a dependent multiply
 * per byte. This one only has to tell programs apart in a run's own pipeline
 * cache, and folds a whole instruction per multiply. */
static inline u64 fp_scan_mix(u64 a, u64 b)
{
    const __uint128_t r = (__uint128_t)a * b;
    return (u64)r ^ (u64)(r >> 64);
}

int rsx_fp_scan(const u8* ucode, u32 max_bytes, rsx_fp_constant_block* out, u64* key, u32* tex)
{
    if (!ucode || !out || !key)
        return -1;
    out->count = 0;
    u64 h = 0x31535046u ^ 0xa0761d6478bd642full;   /* "FPS1" */
    u32 off = 0, instructions = 0, units = 0;
    int branch = 0;
    while (off + 16 <= max_bytes) {
        u64 lo, hi;
        memcpy(&lo, ucode + off, 8);
        memcpy(&hi, ucode + off + 8, 8);
        const u32 w0 = rsx_fp_read_word(ucode + off + 0);
        const u32 w1 = rsx_fp_read_word(ucode + off + 4);
        const u32 w2 = rsx_fp_read_word(ucode + off + 8);
        const u32 w3 = rsx_fp_read_word(ucode + off + 12);
        h = fp_scan_mix(lo ^ h ^ 0xe7037ed1a0b428dbull, hi ^ 0x8ebc6af09c88c6e3ull);
        instructions++;
        off += 16;
        /* The units it samples, as rsx_fp_texture_mask counts them. That
         * walk leaves a branch's constant bits alone where this one takes a
         * slot, so a program with a branch is left to it (*tex = ~0u). */
        if (w2 & FP_BRANCH) branch = 1;
        else {
            const u32 op = (w0 & FP_OPCODE_MASK) >> FP_OPCODE_SHIFT;
            if (op == OP_TEX || op == OP_TXP || op == OP_TXD || op == OP_TXL || op == OP_TXB ||
                op == 0x32u || op == 0x33u)
                units |= 1u << ((w0 & FP_TEX_UNIT_MASK) >> FP_TEX_UNIT_SHIFT);
        }
        if (fp_instruction_has_constant(w1, w2, w3)) {
            if (off + 16 > max_bytes ||
                out->count >= RSX_FP_MAX_INLINE_CONSTANTS)
                return -1;
            for (u32 component = 0; component < 4; ++component)
                out->values[out->count][component] =
                    rsx_fp_sanitize_constant_word(
                        rsx_fp_read_word(ucode + off + component * 4));
            out->count++;
            off += 16;
        }
        if (w0 & FP_END) {
            *key = fp_scan_mix(h ^ instructions ^ 0x589965cc75374cc3ull,
                               ((u64)out->count << 32) ^ off ^ 0xa0761d6478bd642full);
            if (tex) *tex = branch ? ~0u : units;
            return (int)out->count;
        }
    }
    return -1;
}

/* ---- programs seen before ------------------------------------------------ */

#define FP_KNOWN_MAX     8192u              /* programs kept                    */
#define FP_KNOWN_KEYS    4096u              /* chains by key, a power of two    */
#define FP_KNOWN_PLACES  4096u              /* by address, a power of two       */
#define FP_KNOWN_STARTS  512u               /* by the first two instructions    */
#define FP_KNOWN_WAYS    4u
static rsx_fp_program* s_fpk_key[FP_KNOWN_KEYS];
static struct { u64 where; const rsx_fp_program* p; } s_fpk_place[FP_KNOWN_PLACES];
static const rsx_fp_program* s_fpk_start[FP_KNOWN_STARTS][FP_KNOWN_WAYS];
static const rsx_fp_program* s_fpk_last;
static u32 s_fpk_n;

/* Whether the instructions at `uc` are p's. It stops at the first 64 bytes
 * that differ, so it never reads a 64-byte line the program does not reach: a
 * line is read only when everything before it was the same, and then the
 * program goes on into it. */
static int fp_known_same(const rsx_fp_program* p, const u8* uc)
{
    const u64* want = p->want;
    const u64* mask = p->mask;
    u32 left = p->size / 8u;
    while (left >= 8u) {
        u64 x[8];
        memcpy(x, uc, sizeof x);
        u64 d = 0;
        for (u32 k = 0; k < 8u; k++) d |= (x[k] & mask[k]) ^ want[k];
        if (d) return 0;
        uc += 64; want += 8; mask += 8; left -= 8u;
    }
    while (left) {
        u64 x[2];
        memcpy(x, uc, sizeof x);
        if (((x[0] & mask[0]) ^ want[0]) | ((x[1] & mask[1]) ^ want[1])) return 0;
        uc += 16; want += 2; mask += 2; left -= 2u;
    }
    return 1;
}

/* p's constants out of `uc`: rsx_fp_read_word's byte order (the bytes of each
 * half word swapped) and rsx_fp_sanitize_constant_word, four words at a time. */
static void fp_known_constants(const rsx_fp_program* p, const u8* uc, rsx_fp_constant_block* out)
{
    static const float kLargest = 3.0e38f;
    u32 largest;
    memcpy(&largest, &kLargest, 4);
    const u32 n = p->count;
    out->count = n;
    for (u32 i = 0; i < n; i++) {
        const u8* s = uc + (size_t)p->const_at[i] * 16u;
        u32 w[4], bad = 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        for (u32 k = 0; k < 4; k++) w[k] = rsx_fp_read_word(s + k * 4u);
#else
        memcpy(w, s, 16);
        for (u32 k = 0; k < 4; k++) w[k] = ((w[k] & 0x00FF00FFu) << 8) | ((w[k] >> 8) & 0x00FF00FFu);
#endif
        for (u32 k = 0; k < 4; k++) bad |= (u32)((w[k] & 0x7FFFFFFFu) > largest);   /* too large, infinite or no number */
        if (bad)
            for (u32 k = 0; k < 4; k++) w[k] = rsx_fp_sanitize_constant_word(w[k]);
        memcpy(out->values[i], w, 16);
    }
}

/* Where a program that begins as this one does is looked for: its first two
 * instructions (the first 48 bytes at most, so never past its first line). */
static u32 fp_known_start(const u8* uc)
{
    u64 lo, hi;
    memcpy(&lo, uc, 8); memcpy(&hi, uc + 8, 8);
    u64 h = fp_scan_mix(lo ^ 0xe7037ed1a0b428dbull, hi ^ 0x8ebc6af09c88c6e3ull);
    const u32 w0 = rsx_fp_read_word(uc);
    if (!(w0 & FP_END)) {
        const u8* at = uc + 16;
        if (fp_instruction_has_constant(rsx_fp_read_word(uc + 4), rsx_fp_read_word(uc + 8),
                                        rsx_fp_read_word(uc + 12)))
            at += 16;
        memcpy(&lo, at, 8); memcpy(&hi, at + 8, 8);
        h = fp_scan_mix(lo ^ h ^ 0xe7037ed1a0b428dbull, hi ^ 0x8ebc6af09c88c6e3ull);
    }
    return (u32)(h ^ (h >> 32)) & (FP_KNOWN_STARTS - 1u);
}

/* A program not seen before, kept. `key`, `size`, `tex` and `count` are the
 * scan's. */
static rsx_fp_program* fp_known_add(const u8* uc, u32 size, u64 key, u32 tex, u32 count)
{
    if (s_fpk_n >= FP_KNOWN_MAX) return NULL;
    const size_t words = size / 8u;
    u8* m = (u8*)calloc(1, sizeof(rsx_fp_program) + words * 16u + (size_t)count * sizeof(u16));
    if (!m) return NULL;
    rsx_fp_program* p = (rsx_fp_program*)m;
    u64* want = (u64*)(void*)(m + sizeof *p);
    u64* mask = want + words;
    u16* at = (u16*)(void*)(mask + words);
    u32 n = 0, ended = 0;
    for (u32 off = 0; off + 16u <= size && !ended;) {
        memcpy(&want[off / 8u], uc + off, 16);
        mask[off / 8u] = mask[off / 8u + 1u] = ~0ull;
        const u32 w0 = rsx_fp_read_word(uc + off);
        const int has = fp_instruction_has_constant(rsx_fp_read_word(uc + off + 4u), rsx_fp_read_word(uc + off + 8u),
                                                    rsx_fp_read_word(uc + off + 12u));
        off += 16u;
        if (has) {
            if (off + 16u > size || n >= count) { free(m); return NULL; }
            at[n++] = (u16)(off / 16u);
            off += 16u;
        }
        if (w0 & FP_END) ended = off == size;
    }
    /* The bytes changed under the scan: not kept. */
    if (!ended || n != count) { free(m); return NULL; }
    p->key = key; p->size = size; p->count = count; p->tex = tex;
    p->rgb = rsx_fp_texture_rgb_mask(uc, size);
    p->want = want; p->mask = mask; p->const_at = at;
    p->id = ++s_fpk_n;
    rsx_fp_program** head = &s_fpk_key[(u32)(key ^ (key >> 32)) & (FP_KNOWN_KEYS - 1u)];
    p->next = *head;
    *head = p;
    return p;
}

const rsx_fp_program* rsx_fp_program_known(const u8* ucode, u32 max_bytes, u64 where,
                                           rsx_fp_constant_block* out)
{
    if (!ucode || !out || ((uintptr_t)ucode & 63u)) return NULL;
    const rsx_fp_program* p = s_fpk_last;
    if (p && p->size <= max_bytes && fp_known_same(p, ucode)) goto found;
    const u64 wh = where * 0x9E3779B97F4A7C15ull;
    const u32 wi = (u32)(wh >> 40) & (FP_KNOWN_PLACES - 1u);
    if (s_fpk_place[wi].where == where && s_fpk_place[wi].p && s_fpk_place[wi].p != p) {
        p = s_fpk_place[wi].p;
        if (p->size <= max_bytes && fp_known_same(p, ucode)) goto found_last;
    }
    const rsx_fp_program** way = s_fpk_start[fp_known_start(ucode)];
    for (u32 i = 0; i < FP_KNOWN_WAYS && way[i]; i++) {
        p = way[i];
        if (p == s_fpk_last || p->size > max_bytes || !fp_known_same(p, ucode)) continue;
        for (; i; i--) way[i] = way[i - 1];
        way[0] = p;
        goto found_place;
    }
    {
        u64 key = 0;
        u32 tex = ~0u;
        const u32 size = rsx_fp_program_size(ucode, max_bytes);
        if (!size) return NULL;
        const int count = rsx_fp_scan(ucode, size, out, &key, &tex);
        if (count < 0) return NULL;
        for (p = s_fpk_key[(u32)(key ^ (key >> 32)) & (FP_KNOWN_KEYS - 1u)]; p; p = p->next)
            if (p->key == key && p->size == size && fp_known_same(p, ucode)) break;
        if (!p) p = fp_known_add(ucode, size, key, tex, (u32)count);
        if (!p) return NULL;
        for (u32 i = FP_KNOWN_WAYS - 1u; i; i--) way[i] = way[i - 1];
        way[0] = p;
        s_fpk_place[wi].where = where;
        s_fpk_place[wi].p = p;
        s_fpk_last = p;
        return p;                /* the scan collected its constants */
    }
found_place:
    s_fpk_place[wi].where = where;
    s_fpk_place[wi].p = p;
found_last:
    s_fpk_last = p;
found:
    fp_known_constants(p, ucode, out);
    return p;
}

void rsx_fp_programs_forget(void)
{
    for (u32 i = 0; i < FP_KNOWN_KEYS; i++)
        while (s_fpk_key[i]) {
            rsx_fp_program* p = s_fpk_key[i];
            s_fpk_key[i] = p->next;
            free(p);
        }
    memset(s_fpk_place, 0, sizeof s_fpk_place);
    memset(s_fpk_start, 0, sizeof s_fpk_start);
    s_fpk_last = NULL;
    s_fpk_n = 0;
}

static u64 fp_hash_bytes(const void* data, u32 size, u64 hash)
{
    const u8* bytes = (const u8*)data;
    for (u32 i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

u64 rsx_fp_structural_hash(const u8* ucode, u32 max_bytes, u64 seed)
{
    if (!ucode)
        return 0;
    static const u32 structural_tag = 0x31535046u; /* "FPS1" */
    u64 hash = fp_hash_bytes(&structural_tag, sizeof(structural_tag), seed);
    u32 off = 0;
    u32 instruction_count = 0;
    u32 constant_count = 0;
    while (off + 16 <= max_bytes) {
        const u32 w0 = rsx_fp_read_word(ucode + off + 0);
        const u32 w1 = rsx_fp_read_word(ucode + off + 4);
        const u32 w2 = rsx_fp_read_word(ucode + off + 8);
        const u32 w3 = rsx_fp_read_word(ucode + off + 12);
        hash = fp_hash_bytes(ucode + off, 16, hash);
        instruction_count++;
        off += 16;
        if (fp_instruction_has_constant(w1, w2, w3)) {
            if (off + 16 > max_bytes ||
                constant_count >= RSX_FP_MAX_INLINE_CONSTANTS)
                return 0;
            constant_count++;
            off += 16;
        }
        if (w0 & FP_END) {
            hash = fp_hash_bytes(
                &instruction_count, sizeof(instruction_count), hash);
            hash = fp_hash_bytes(
                &constant_count, sizeof(constant_count), hash);
            return hash;
        }
    }
    return 0;
}

u64 rsx_fp_literal_source_hash(
    const u8* ucode, u32 max_bytes, u64 seed)
{
    const u64 structural =
        rsx_fp_structural_hash(ucode, max_bytes, seed);
    if (!structural)
        return 0;
    rsx_fp_constant_block constants;
    if (rsx_fp_collect_constants(ucode, max_bytes, &constants) < 0)
        return 0;
    u64 hash = structural;
    for (u32 slot = 0; slot < constants.count; ++slot) {
        float value[4];
        for (u32 component = 0; component < 4; ++component)
            memcpy(
                &value[component],
                &constants.values[slot][component],
                sizeof(value[component]));
        char literal[128];
        const int length = snprintf(
            literal, sizeof(literal), "float4(%g,%g,%g,%g)",
            value[0], value[1], value[2], value[3]);
        if (length < 0 || (u32)length >= sizeof(literal))
            return 0;
        hash = fp_hash_bytes(literal, (u32)length, hash);
    }
    return hash;
}

int rsx_fp_constant_ring_plan(
    u32 used, u32 capacity, u32 data_bytes,
    u32* out_offset, u32* out_allocation_bytes)
{
    if (!out_offset || !out_allocation_bytes || data_bytes == 0)
        return -1;
    if (data_bytes > 0xFFFFFF00u)
        return -1;
    const u32 allocation = (data_bytes + 255u) & ~255u;
    if (allocation > capacity)
        return -1;
    if (used > capacity || allocation > capacity - used)
        return 0;
    *out_offset = used;
    *out_allocation_bytes = allocation;
    return 1;
}

int rsx_vertex_constant_ring_plan(
    u32 used, u32 capacity, u32 block_bytes, u32* out_offset)
{
    if (!out_offset || block_bytes == 0 || (block_bytes & 255u) != 0 ||
        block_bytes > capacity)
        return -1;
    if (used > capacity || block_bytes > capacity - used)
        return 0;
    *out_offset = used;
    return 1;
}

/* Bounded string appender. */
typedef struct { char* p; u32 cap; u32 len; int ok; } Out;

static void out_puts(Out* o, const char* s)
{
    if (!o->ok) return;
    u32 n = (u32)strlen(s);
    if (o->len + n + 1 > o->cap) { o->ok = 0; return; }
    memcpy(o->p + o->len, s, n);
    o->len += n;
    o->p[o->len] = '\0';
}

/* Decoded view of one source word. */
typedef struct {
    u32 type;       /* FP_REG_TYPE_* */
    u32 index;
    int half;
    int negate;
    int abs;
    int prec;       /* input precision modifier, 0 = none (see fp_src_prec_clamp) */
    char swz[5];    /* e.g. "xyzw" */
} Src;

/* Each source operand carries a 3-bit input precision modifier in DWORD2:
 * bits 19-21 for SRC0, 22-24 for SRC1, 25-27 for SRC2. The hardware clamps the
 * operand to that precision's range after abs (saturate: before it) and before
 * negate:
 *   1 half    [-65504, 65504]
 *   2 fixed12 [-2, 2]
 *   3 fixed9  [-1, 1]
 *   4 saturate [0, 1]
 * 0 (and the values above 4) leave the operand as it is. A soft-particle
 * program that fades with MUL r, tex, |depth difference| and marks that source
 * fixed9 relies on it: unclamped, the difference in metres saturates every
 * fade to full opacity. */
#define FP_SRC0_PREC_SHIFT  19
#define FP_SRC1_PREC_SHIFT  22
#define FP_SRC2_PREC_SHIFT  25

static const char* fp_src_prec_clamp(int prec)
{
    switch (prec) {
    case 1: return "-65504.0, 65504.0";
    case 2: return "-2.0, 2.0";
    case 3: return "-1.0, 1.0";
    case 4: return "0.0, 1.0";
    default: return NULL;
    }
}

static void decode_src(u32 w, int abs_bit, Src* s)
{
    static const char comp[4] = {'x','y','z','w'};
    s->type   = (w & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT;
    s->index  = (w & FP_SRC_REG_MASK)  >> FP_SRC_REG_SHIFT;
    s->half   = (w & FP_SRC_HALF) ? 1 : 0;
    s->negate = (w & FP_SRC_NEGATE) ? 1 : 0;
    s->abs    = abs_bit ? 1 : 0;
    s->prec   = 0;
    for (int i = 0; i < 4; i++)
        s->swz[i] = comp[(w >> (FP_SRC_SWZ_SHIFT + 2 * i)) & 3];
    s->swz[4] = '\0';
}

/* HLSL expression for the interpolated input selected by OPDEST.INPUT_SRC.
 * The backend's passthrough VS forwards COL0/COL1/FOG/TEXCOORD0..7; WPOS maps
 * to SV_POSITION (screen-space — an approximation of the RSX window coord). */
static const char* input_expr(u32 input_src)
{
    static const char* tc[8] = {
        "input.tc0", "input.tc1", "input.tc2", "input.tc3",
        "input.tc4", "input.tc5", "input.tc6", "input.tc7" };
    switch (input_src) {
    case 0x0: return "_rsx_wpos(input.position)"; /* WPOS (window origin applied below) */
    case 0x1: return "input.col0";     /* COL0 */
    case 0x2: return "input.col1";     /* COL1 */
    case 0x3: return "input.fog";      /* FOGC */
    case 0xC: return "input.tc8";      /* TC8 (VP o15) */
    case 0xD: return "input.tc9";      /* TC9 (VP o6) */
    /* FACING: +1 on a front face, -1 on a back face (RPCS3's `ssa`). Two-sided
     * materials multiply the interpolated normal by it; read as zero, inFAMOUS
     * 2's foliage and character heads normalised a null vector into the
     * G-buffer and lit black. */
    case 0xE: return "(input._rsx_front ? float4(1,1,1,1) : float4(-1,-1,-1,-1))";
    default:
        if (input_src >= 0x4 && input_src <= 0xB) return tc[input_src - 0x4]; /* TC0..7 */
        return "float4(0,0,0,0)";
    }
}

/* Build the swizzled/negated/abs'd HLSL for one source into `buf`. */
static void emit_src(const Src* s, u32 input_src, int persp, const float* k, int has_k,
                     int buffered, u32 constant_slot, char* buf, u32 bufsz)
{
    char base[96];
    if (s->type == FP_REG_TYPE_TEMP) {
        snprintf(base, sizeof(base), "%s[%u]", s->half ? "h" : "r", s->index);
    } else if (s->type == FP_REG_TYPE_INPUT) {
        /* SRC2.perspective_corr on a texcoord read (TC0..TC9) multiplies it
         * by 1/w (RPCS3 FragmentProgramDecompiler: "Perspective correct flag
         * multiplies the result by 1/w"). A vertex program that writes uv*w
         * relies on it: inFAMOUS 2's water samples its screen copy that way,
         * and read raw it lands far outside the copy and the river is black.
         * The helper takes the whole input, not input.position: the D3D12 and
         * Metal engines give every program that names input.position a
         * second, WPOS-scaled build at a raised internal resolution, and the
         * w this reads is the same in both. */
        if (persp && input_src >= 0x4 && input_src <= 0xD)
            snprintf(base, sizeof(base), "(%s * _rsx_inv_w(input))",
                     input_expr(input_src));
        else
            snprintf(base, sizeof(base), "%s", input_expr(input_src));
    } else { /* CONST */
        if (buffered && has_k)
            snprintf(
                base, sizeof(base), "fp_constants[%u]", constant_slot);
        else if (has_k)
            snprintf(base, sizeof(base), "float4(%g,%g,%g,%g)",
                     k[0], k[1], k[2], k[3]);
        else
            snprintf(base, sizeof(base), "float4(0,0,0,0)");
    }

    char swz[160];
    snprintf(swz, sizeof(swz), "(%s).%s", base, s->swz);

    const char* pre = "";
    const char* post = "";
    if (s->abs)    { pre = "abs("; post = ")"; }
    const char* range = fp_src_prec_clamp(s->prec);
    if (range && s->prec == 4) {
        /* Saturate clamps before abs (RPCS3's order, from hardware tests):
         * a negative operand reads 0, not its magnitude. */
        snprintf(buf, bufsz, s->negate ? "-(clamp(%s, %s))" : "clamp(%s, %s)", swz, range);
        return;
    }
    if (range) {   /* abs, then the precision clamp, then negate */
        snprintf(buf, bufsz, s->negate ? "-(clamp(%s%s%s, %s))" : "clamp(%s%s%s, %s)",
                 pre, swz, post, range);
        return;
    }
    if (s->negate) snprintf(buf, bufsz, "-(%s%s%s)", pre, swz, post);
    else           snprintf(buf, bufsz, "%s%s%s", pre, swz, post);
}

/* Dest write-mask letters from OPDEST bits 9..12 (X..W). */
static void dest_mask(u32 op0, char* m)
{
    int n = 0;
    if (op0 & (1u << (FP_OUT_MASK_SHIFT + 0))) m[n++] = 'x';
    if (op0 & (1u << (FP_OUT_MASK_SHIFT + 1))) m[n++] = 'y';
    if (op0 & (1u << (FP_OUT_MASK_SHIFT + 2))) m[n++] = 'z';
    if (op0 & (1u << (FP_OUT_MASK_SHIFT + 3))) m[n++] = 'w';
    if (n == 0) { m[0] = 'x'; m[1] = 'y'; m[2] = 'z'; m[3] = 'w'; n = 4; }
    m[n] = '\0';
}

/* CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS: when set, fragment output is fp32
 * (color = r0); when clear, output is fp16 (color = h0). Matches RPCS3
 * FragmentProgramDecompiler::BuildCode (gcm_enums.h). */
#define FP_CTRL_32BIT_EXPORTS 0x40u

/* The four colour exports live at fixed register indices, one set per export
 * width: r0/r2/r3/r4 with 32-bit exports and h0/h4/h6/h8 with 16-bit ones
 * (rsx_commands.h, SHADER_CONTROL 0x40; RPCS3 FragmentProgramDecompiler's
 * BuildCode table). Everything else in the file is a plain temp. */
#define FP_MAX_COLOR_TARGETS 4
static const u32 fp_export_reg[2][FP_MAX_COLOR_TARGETS] = {
    { 0, 2, 3, 4 },   /* 32-bit exports: r */
    { 0, 4, 6, 8 },   /* 16-bit exports: h */
};

/* Which colour target a destination register is, or -1 for a plain temp. */
static int fp_export_target(u32 index, int half)
{
    for (int t = 0; t < FP_MAX_COLOR_TARGETS; t++)
        if (fp_export_reg[half][t] == index) return t;
    return -1;
}

int rsx_fp_decompile(const u8* ucode, u32 max_bytes, u32 ctrl, char* out, u32 out_size)
{
    return rsx_fp_decompile_ex(ucode, max_bytes, ctrl, 0u, out, out_size);
}

rsx_fp_decompile_stats g_rsx_fp_stats;

/* Depth-compare (shadow map) units for the next decompile; see
 * rsx_fp_set_shadow_units in the header. */
static u32 s_shadow_mask;
static u8  s_shadow_func[16];

/* Unnormalised (texel-addressed) units for the next decompile; see
 * rsx_fp_set_unnorm_units in the header. */
static u32   s_unnorm_mask;
static float s_unnorm_scale[16][3];   /* 1/width, 1/height, 1/depth (0: no depth given) */

void rsx_fp_set_unnorm_units(u32 mask, const u32 dim[][3])
{
    s_unnorm_mask = 0;
    for (u32 u = 0; u < 16; u++) {
        s_unnorm_scale[u][0] = s_unnorm_scale[u][1] = 1.0f;
        s_unnorm_scale[u][2] = 0.0f;
        if (!((mask >> u) & 1u) || !dim || !dim[u][0] || !dim[u][1]) continue;
        s_unnorm_mask |= 1u << u;
        s_unnorm_scale[u][0] = 1.0f / (float)dim[u][0];
        s_unnorm_scale[u][1] = 1.0f / (float)dim[u][1];
        if (dim[u][2]) s_unnorm_scale[u][2] = 1.0f / (float)dim[u][2];
    }
}

/* The 2D coordinate expression a sample of unit u takes: `xy` as written,
 * or scaled from texels to 0..1 when the unit is unnormalised. */
static void fp_coord2(u32 u, const char* xy, char* out, u32 out_size)
{
    if ((s_unnorm_mask >> u) & 1u)
        snprintf(out, out_size, "((%s) * float2(%.9g, %.9g))", xy,
                 (double)s_unnorm_scale[u][0], (double)s_unnorm_scale[u][1]);
    else
        snprintf(out, out_size, "%s", xy);
}

/* The same for the three coordinates of a volume unit (Texture3D): all in
 * texels on an unnormalised unit, so divided by width, height and depth
 * (RPCS3's texture cache scales a 3D texture's r by 1/depth the same way).
 * Without a depth, or on a unit that is not unnormalised, `xyz` as written,
 * as before. */
static void fp_coord3(u32 u, const char* xyz, char* out, u32 out_size)
{
    if (((s_unnorm_mask >> u) & 1u) && s_unnorm_scale[u][2] != 0.0f)
        snprintf(out, out_size, "((%s) * float3(%.9g, %.9g, %.9g))", xyz,
                 (double)s_unnorm_scale[u][0], (double)s_unnorm_scale[u][1],
                 (double)s_unnorm_scale[u][2]);
    else
        snprintf(out, out_size, "%s", xyz);
}

/* Saturate the first colour export's alpha in the next decompile; see
 * rsx_fp_set_saturate_alpha in the header. */
static int s_sat_alpha;
void rsx_fp_set_saturate_alpha(int on) { s_sat_alpha = on ? 1 : 0; }

/* Per-unit texel conversions for the next decompile; see
 * rsx_fp_set_texel_ops in the header. */
static u32 s_texop_mask;
static u32 s_texop[16];

void rsx_fp_set_texel_ops(const u32* ops)
{
    s_texop_mask = 0;
    for (u32 u = 0; u < 16; u++) {
        s_texop[u] = ops ? ops[u] : 0;
        if (s_texop[u] & 0xFFu) s_texop_mask |= 1u << u;
    }
}

void rsx_fp_set_shadow_units(u32 mask, const u8* funcs)
{
    s_shadow_mask = mask & 0xFFFFu;
    for (u32 u = 0; u < 16; u++) s_shadow_func[u] = funcs ? (u8)(funcs[u] & 7u) : 0;
}

/* Volume (3D texture) units for the next decompile; see
 * rsx_fp_set_volume_units in the header. */
static u32 s_vol_mask;
void rsx_fp_set_volume_units(u32 mask) { s_vol_mask = mask & 0xFFFFu; }

/* A shadow unit's comparison written as "reference OP texel" (GL order); the
 * helper below flips it to the RSX's "texel OP reference" by default. */
static const char* fp_shadow_op(u32 f)
{
    static const char* op[8] = { "<", "<", "==", "<=", ">", "!=", ">=", "<" };
    return op[f & 7u];
}

static int rsx_fp_decompile_internal(
    const u8* ucode, u32 max_bytes, u32 ctrl, u32 tex_cube_mask,
    int buffered, char* out, u32 out_size, u32* out_constant_count)
{
    if (!ucode || !out || out_size == 0) return -1;
    memset(&g_rsx_fp_stats, 0, sizeof g_rsx_fp_stats);
    /* Cube and volume units are declared on their own t-register; with none
     * the 2D array keeps every 2D-only program byte-identical. */
    const u32 tex_sep_mask = tex_cube_mask | s_vol_mask;

    u32 buffered_constant_count = 0;
    if (buffered) {
        rsx_fp_constant_block constants;
        const int result =
            rsx_fp_collect_constants(ucode, max_bytes, &constants);
        if (result < 0)
            return -1;
        buffered_constant_count = constants.count;
    }
    if (out_constant_count)
        *out_constant_count = buffered_constant_count;

    /* The BODY is emitted first and the preamble is inserted in front of it
     * afterwards. main's signature names the return type, and the return type
     * is a struct as soon as the program turns out to write a second colour
     * export -- which is only known once every instruction has been decoded.
     * Emitting the preamble here would mean guessing it. */
    Out o = { out, out_size, 0, 1 };
    out[0] = '\0';
    int uses_pack = 0;   /* a pack or unpack opcode was decoded: the preamble gets its helpers */
    out_puts(&o,
        "    float4 r[48]; float4 h[48];\n"
        /* Fully initialise both register files: RSX programs routinely read a
         * register lane before writing it (the hardware reads undefined), but
         * HLSL rejects use-before-init (error X4000). Zero everything. */
        "    [unroll] for (int _i = 0; _i < 48; _i++) { r[_i] = (float4)0; h[_i] = (float4)0; }\n"
        /* Condition-code registers for exec_if predication / set_cond. Reset
         * to 0 (NV40 CC power-up state). Dead in non-predicated programs. */
        "    float4 cc0 = (float4)0; float4 cc1 = (float4)0;\n");
    /* RSX_FP_DEBUG=<structural hash hex>:<n>:<reg[.swz]>: in the program
     * with that structural hash (rsx_fp_structural_hash with the FNV offset
     * basis as seed, the "fp-struct=" the engine's pipeline log prints),
     * copy register <reg> (r3, h1, h1.wwww ...) right after its <n>-th
     * translated instruction and export it as colour target 0 with alpha 1.
     * An intermediate of a long shader is then seen on screen instead of
     * reasoned out from the listing. */
    static long dbg_n = -2; static char dbg_reg[32]; static u64 dbg_hash;
    if (dbg_n == -2) {
        dbg_n = -1;
        const char* e = getenv("RSX_FP_DEBUG");
        if (e) {
            char* d;
            dbg_hash = strtoull(e, &d, 16);
            if (*d == ':') dbg_n = strtol(d + 1, &d, 10);
            if (*d == ':') snprintf(dbg_reg, sizeof dbg_reg, "%s", d + 1);
            if (!(dbg_reg[0] == 'r' || dbg_reg[0] == 'h')) dbg_n = -1;
        }
    }
    const int dbg_here = dbg_n >= 0 &&
        rsx_fp_structural_hash(ucode, max_bytes, 1469598103934665603ull) == dbg_hash;
    u32 dbg_count = 0;
    int dbg_done = 0;
    if (dbg_here) out_puts(&o, "    float4 _rsx_dbg = (float4)0;\n");

    /* Which colour export each register file received a write to, indexed
     * [half][target]. The whole file is tracked, not just target 0, because
     * the highest one written decides how many SV_TARGETs come out. */
    int wrote[2][FP_MAX_COLOR_TARGETS];
    memset(wrote, 0, sizeof wrote);
    int count = 0;
    u32 off = 0;
    u32 constant_slot = 0;

    /* Open IFE/LOOP/REP blocks: the byte offset each one's else branch starts
     * at (0 = none) and where it ends. See the branch case below. */
    enum { FP_MAX_BLOCKS = 32 };
    u32 blk_else[FP_MAX_BLOCKS], blk_end[FP_MAX_BLOCKS];
    int blk_loop[FP_MAX_BLOCKS];
    int n_blk = 0, n_loop = 0, loops_open = 0;

    while (off + 16 <= max_bytes) {
        /* Close blocks ending here, innermost first, then open an else. Ends
         * before elses, as RPCS3's FragmentProgramDecompiler::Decompile does. */
        while (n_blk > 0 && blk_end[n_blk - 1] == off) {
            out_puts(&o, "    }\n");
            loops_open -= blk_loop[--n_blk];
        }
        if (n_blk > 0 && blk_else[n_blk - 1] == off) {
            out_puts(&o, "    } else {\n");
            blk_else[n_blk - 1] = 0;
        }
        u32 w0 = rsx_fp_read_word(ucode + off + 0);
        u32 w1 = rsx_fp_read_word(ucode + off + 4);
        u32 w2 = rsx_fp_read_word(ucode + off + 8);
        u32 w3 = rsx_fp_read_word(ucode + off + 12);
        off += 16;
        count++;

        u32 opcode    = (w0 & FP_OPCODE_MASK) >> FP_OPCODE_SHIFT;
        u32 input_src = (w0 & FP_INPUT_SRC_MASK) >> FP_INPUT_SRC_SHIFT;
        /* RSX_FP_HEX=1: every instruction's four words as decoded. */
        { static int hx = -1; if (hx < 0) hx = getenv("RSX_FP_HEX") ? 1 : 0;
          if (hx) fprintf(stderr, "[fp-hex] %3u: %08X %08X %08X %08X op=%s sat=%u prec=%u dst=%s%u mask=%c%c%c%c\n", count - 1, w0, w1, w2, w3,
                          rsx_fp_opcode_name(opcode), (w0 >> 31) & 1u, (w0 >> 22) & 3u, (w0 & FP_OUT_HALF) ? "h" : "r",
                          (w0 & FP_OUT_REG_MASK) >> FP_OUT_REG_SHIFT,
                          (w0 >> 9) & 1 ? 'x' : '-', (w0 >> 10) & 1 ? 'y' : '-', (w0 >> 11) & 1 ? 'z' : '-', (w0 >> 12) & 1 ? 'w' : '-'); }
        { const u32 prec = (w0 >> 22) & 3u;
          if (prec) g_rsx_fp_stats.prec[prec]++;
          if (w0 & (1u << 21)) g_rsx_fp_stats.exp_tex++;
          g_rsx_fp_stats.instrs++; }
        u32 tex_unit  = (w0 & FP_TEX_UNIT_MASK) >> FP_TEX_UNIT_SHIFT;
        int is_branch = (w2 & FP_BRANCH) ? 1 : 0;

        /* Execution condition (exec_if) + condition-code write (set_cond).
         * Faithful to RPCS3 FragmentProgramDecompiler {GetRawCond, AddCodeCond,
         * SetDst}: all-set == unconditional, none-set == never, otherwise a
         * per-component select of the result vs the destination, gated by a
         * sign test of the cond-swizzled CC register. */
        int exec_lt   = (w1 & FP_EXEC_IF_LT) ? 1 : 0;
        int exec_eq   = (w1 & FP_EXEC_IF_EQ) ? 1 : 0;
        int exec_gr   = (w1 & FP_EXEC_IF_GR) ? 1 : 0;
        int is_uncond = (exec_lt && exec_eq && exec_gr);
        int is_never  = (!exec_lt && !exec_eq && !exec_gr);
        int set_cond  = (w0 & FP_COND_WRITE) ? 1 : 0;
        u32 cc_read   = (w1 & FP_COND_REG)     ? 1u : 0u;
        u32 cc_write  = (w1 & FP_COND_MOD_REG) ? 1u : 0u;
        static const char comp_c[4] = {'x','y','z','w'};
        char cswz[5];
        for (int ci = 0; ci < 4; ci++)
            cswz[ci] = comp_c[(w1 >> (FP_COND_SWZ_SHIFT + 2 * ci)) & 3];
        cswz[4] = '\0';
        /* HLSL comparison operator for the exec_if sign mask (matches the
         * oracle's SGE/SLE/SNE/SGT/SLT/SEQ selection in GetRawCond). */
        const char* cmp_op = "==";
        if      (exec_gr && exec_eq) cmp_op = ">=";
        else if (exec_lt && exec_eq) cmp_op = "<=";
        else if (exec_gr && exec_lt) cmp_op = "!=";
        else if (exec_gr)            cmp_op = ">";
        else if (exec_lt)            cmp_op = "<";
        else                         cmp_op = "==";  /* exec_eq only */

        Src s0, s1, s2;
        decode_src(w1, w1 & FP_SRC0_ABS, &s0);
        decode_src(w2, w2 & FP_SRC1_ABS, &s1);
        decode_src(w3, 0,                &s2);
        /* RSX_NO_FP_PREC=1 reads the operands unclamped, as it leaves the
         * results (the OPDEST precision, below). */
        static int no_src_prec = -1;
        if (no_src_prec < 0) no_src_prec = getenv("RSX_NO_FP_PREC") ? 1 : 0;
        if (!(w2 & FP_BRANCH) && !no_src_prec) {   /* a branch's DWORD2 holds other fields */
            s0.prec = (int)((w2 >> FP_SRC0_PREC_SHIFT) & 7u);
            s1.prec = (int)((w2 >> FP_SRC1_PREC_SHIFT) & 7u);
            s2.prec = (int)((w2 >> FP_SRC2_PREC_SHIFT) & 7u);
        }

        /* Inline constant: any CONST source pulls the next 16 bytes as a
         * float4 literal and advances past it. */
        float k[4] = {0,0,0,0};
        int has_k = 0;
        if (s0.type == FP_REG_TYPE_CONST || s1.type == FP_REG_TYPE_CONST ||
            s2.type == FP_REG_TYPE_CONST) {
            if (off + 16 <= max_bytes) {
                for (int i = 0; i < 4; i++) {
                    u32 cw = rsx_fp_sanitize_constant_word(
                        rsx_fp_read_word(ucode + off + i * 4));
                    memcpy(&k[i], &cw, 4);
                }
                off += 16;
            }
            has_k = 1;
        }

        /* SRC2 bit 31 is perspective_corr for the instruction's input read
         * (RPCS3 RSXFragmentProgram.h SRC2); on a branch the word is an
         * address instead. */
        const int persp = !is_branch && (w3 >> 31) != 0;
        char a[200], b[200], c[200];
        emit_src(
            &s0, input_src, persp, k, has_k, buffered, constant_slot,
            a, sizeof(a));
        emit_src(
            &s1, input_src, persp, k, has_k, buffered, constant_slot,
            b, sizeof(b));
        emit_src(
            &s2, input_src, persp, k, has_k, buffered, constant_slot,
            c, sizeof(c));
        if (has_k)
            constant_slot++;

        /* Flow control: SRC1.branch set, and OPDEST's opcode field selects
         * BRK/CAL/IFE/LOOP/REP/RET (RPCS3 RSXFragmentProgram.h, 0x40..0x45).
         * IFE carries the else and end addresses in SRC1/SRC2 [0:30] as word
         * offsets; LOOP/REP carry end/init/increment counters in SRC1 [2:9],
         * [10:17], [19:26] and the end address in SRC2. The condition is the
         * exec_if test on the first component of the condition swizzle.
         * Skipping these ran both sides of every if/else: Crazy Taxi's uber
         * material shader then overwrote its lit colour with a COLOR0 the
         * vertex program never writes, and the whole city drew black. */
        if (is_branch) {
            char cond[64], line[160];
            if (is_uncond)
                snprintf(cond, sizeof cond, "true");
            else if (is_never)
                snprintf(cond, sizeof cond, "false");
            else
                snprintf(cond, sizeof cond, "cc%u.%c %s 0.0", cc_read, cswz[0], cmp_op);
            const u32 end_at = (w3 & 0x7FFFFFFFu) << 2;
            switch (opcode) {
            case 0x02: /* IFE */
            case 0x03: /* LOOP */
            case 0x04: /* REP */
                if (n_blk == FP_MAX_BLOCKS || end_at <= off) {
                    out_puts(&o, "    /* TODO: malformed flow-control op skipped */\n");
                    break;
                }
                if (opcode == 0x02) {
                    const u32 else_at = (w2 & 0x7FFFFFFFu) << 2;
                    blk_else[n_blk] = else_at != end_at ? else_at : 0;
                    blk_loop[n_blk] = 0;
                    snprintf(line, sizeof line, "    if (%s) {\n", cond);
                } else {
                    const u32 end_n = (w2 >> 2) & 0xFFu, init = (w2 >> 10) & 0xFFu;
                    const u32 inc = (w2 >> 19) & 0xFFu;
                    blk_else[n_blk] = 0;
                    blk_loop[n_blk] = 1;
                    snprintf(line, sizeof line,
                             "    if (%s) [loop] for (int _l%d = %u; _l%d < %u; _l%d += %u) {\n",
                             cond, n_loop, init, n_loop, end_n, n_loop, inc ? inc : 1u);
                    n_loop++;
                    loops_open++;
                }
                blk_end[n_blk++] = end_at;
                out_puts(&o, line);
                break;
            case 0x00: /* BRK */
                snprintf(line, sizeof line, "    if (%s) break;\n", cond);
                if (loops_open) out_puts(&o, line);
                break;
            default:   /* CAL / RET: no subroutine support yet */
                out_puts(&o, "    /* TODO: CAL/RET flow-control op skipped */\n");
                break;
            }
            if (w0 & FP_END) break;
            continue;
        }

        if (dbg_here && !dbg_done && dbg_count == (u32)dbg_n) {
            /* "h1" -> (h[1]), "h1.wwww" -> (h[1]).wwww */
            const char* dot = strchr(dbg_reg, '.');
            const unsigned idx = (unsigned)strtoul(dbg_reg + 1, NULL, 10);
            char line[96];
            snprintf(line, sizeof line, "    _rsx_dbg = (float4)((%c[%u])%s);\n",
                     dbg_reg[0], idx < 48u ? idx : 0u, dot ? dot : "");
            out_puts(&o, line);
            dbg_done = 1;
        }
        /* Build the RHS expression for this opcode. */
        char rhs[640];
        int handled = 1;
        switch (opcode) {
        case OP_NOP: rhs[0] = '\0'; handled = 0; break;
        case OP_MOV: snprintf(rhs, sizeof(rhs), "%s", a); break;
        case OP_MUL: snprintf(rhs, sizeof(rhs), "(%s) * (%s)", a, b); break;
        case OP_ADD: snprintf(rhs, sizeof(rhs), "(%s) + (%s)", a, b); break;
        case OP_MAD: snprintf(rhs, sizeof(rhs), "(%s) * (%s) + (%s)", a, b, c); break;
        case OP_DP3: snprintf(rhs, sizeof(rhs), "dot((%s).xyz, (%s).xyz)", a, b); break;
        case OP_DP4: snprintf(rhs, sizeof(rhs), "dot((%s), (%s))", a, b); break;
        case OP_MIN: snprintf(rhs, sizeof(rhs), "min((%s), (%s))", a, b); break;
        case OP_MAX: snprintf(rhs, sizeof(rhs), "max((%s), (%s))", a, b); break;
        case OP_FRC: snprintf(rhs, sizeof(rhs), "frac(%s)", a); break;
        case OP_FLR: snprintf(rhs, sizeof(rhs), "floor(%s)", a); break;
        /* Screen-space derivatives. God of War: Ascension's font is a distance
         * field whose edge width is max(|ddx|, |ddy|) of the sampled value; as
         * an unhandled op the destination kept 0 and every glyph bloated. */
        case OP_DDX: snprintf(rhs, sizeof(rhs), "ddx(%s)", a); break;
        case OP_DDY: snprintf(rhs, sizeof(rhs), "ddy(%s)", a); break;
        case OP_RCP:
            /* RSX_FP_SAFE_DIV=1: guard OP_RCP, OP_DIV, and _rsx_inv_w against zero-division NaNs. */
            if (ps3_env_once("RSX_FP_SAFE_DIV"))
                snprintf(rhs, sizeof(rhs), "((%s).x != 0.0 ? 1.0 / (%s).x : 0.0)", a, a);
            else
                snprintf(rhs, sizeof(rhs), "(1.0 / (%s).x)", a);
            break;
        /* Pack/unpack (RPCS3 FragmentProgramDecompiler PK/UP cases and the pkg/upg
         * builtins): the packed word is a scalar that replicates. */
        case OP_PK4UB: uses_pack = 1; snprintf(rhs, sizeof(rhs), "asfloat(_rsx_pk4ub(%s))", a); break;
        case OP_UP4UB: uses_pack = 1; snprintf(rhs, sizeof(rhs), "_rsx_up4ub((%s).x)", a); break;
        case OP_PKG:   uses_pack = 1; snprintf(rhs, sizeof(rhs), "asfloat(_rsx_pk4ub(_rsx_lin2srgb(%s)))", a); break;
        case OP_UPG:   uses_pack = 1; snprintf(rhs, sizeof(rhs), "_rsx_srgb2lin(_rsx_up4ub((%s).x))", a); break;
        case OP_PK4B:  uses_pack = 1; snprintf(rhs, sizeof(rhs), "asfloat(_rsx_pk4b(%s))", a); break;
        case OP_UP4B:  uses_pack = 1; snprintf(rhs, sizeof(rhs), "_rsx_up4b((%s).x)", a); break;
        case OP_PK2US: uses_pack = 1; snprintf(rhs, sizeof(rhs), "asfloat(_rsx_pk2us(%s))", a); break;
        case OP_UP2US: uses_pack = 1; snprintf(rhs, sizeof(rhs), "_rsx_up2us((%s).x)", a); break;
        case OP_PK2H:  uses_pack = 1; snprintf(rhs, sizeof(rhs), "asfloat(_rsx_pk2h(%s))", a); break;
        case OP_UP2H:  uses_pack = 1; snprintf(rhs, sizeof(rhs), "_rsx_up2h((%s).x)", a); break;
        /* Real RSX RSQ ignores the input's sign — 1/sqrt(|x|), not 1/sqrt(x)
         * (oracle: RPCS3 FragmentProgramDecompiler.cpp, "RSQ ignores the sign
         * of the inputs (Metro Last Light, GTA4)"). The strict form NaN'd the
         * normal-map Z-reconstruction (1-x²-y² measurably negative for most
         * pixels, median -0.0078) and poisoned the whole lighting chain — the
         * s25-s27 black/blue character class (scratch/s26_fp_bisect.md s27
         * part 4; two independent shader pairs confirmed). */
        case OP_RSQ: snprintf(rhs, sizeof(rhs), "rsqrt(abs((%s).x))", a); break;
        case OP_EX2: snprintf(rhs, sizeof(rhs), "exp2((%s).x)", a); break;
        case OP_LG2: snprintf(rhs, sizeof(rhs), "log2((%s).x)", a); break;
        case OP_COS: snprintf(rhs, sizeof(rhs), "cos((%s).x)", a); break;
        case OP_SIN: snprintf(rhs, sizeof(rhs), "sin((%s).x)", a); break;
        case OP_POW: snprintf(rhs, sizeof(rhs), "pow((%s).x, (%s).x)", a, b); break;
        case OP_DIV:
            if (ps3_env_once("RSX_FP_SAFE_DIV"))
                snprintf(rhs, sizeof(rhs), "((%s).x != 0.0 ? (%s) / (%s).x : (float4)0.0)", b, a, b);
            else
                snprintf(rhs, sizeof(rhs), "(%s) / (%s).x", a, b);
            break;
        /* Real RSX DIVSQ shares RSQ's sign-ignoring sqrt on the denominator
         * (oracle: RPCS3 FragmentProgramDecompiler.cpp's _builtin_sqrt macro,
         * reused by _builtin_divsq) AND forces the result to exactly 0,
         * component-wise, wherever the NUMERATOR component is 0 -- even if
         * the denominator is also 0 (oracle: same file, "DIVSQ is not
         * compliant. Result is 0 if numerator is 0 regardless of
         * denominator", FragmentProgramDecompiler.cpp:1076). Using a true
         * per-component select (HLSL vector `?:`, not lerp/mix) avoids NaN
         * contamination from the 0/0 branch, matching the oracle's own note
         * on why it can't use a blend here. */
        case OP_DIVSQ:
            snprintf(rhs, sizeof(rhs),
                     "(abs(%s) > 0.0 ? (%s) / sqrt(abs((%s).x)) : (float4)0.0)",
                     a, a, b);
            break;
        case OP_DP2: snprintf(rhs, sizeof(rhs), "dot((%s).xy, (%s).xy)", a, b); break;
        /* A zero vector is left as it is, not normalized to NaN (oracle:
         * RPCS3 FragmentProgramDecompiler.cpp, _builtin_normalize, "some
         * games ... generate NaNs" otherwise). Drakengard 3's cliff material
         * normalizes a blended normal that comes to zero on a few pixels of
         * the chapter 1 beach: the NaN went through its lighting into the
         * HDR scene as large negative colours, black blocks once the bloom
         * and tone map had spread them. */
        case OP_NRM:
            snprintf(rhs, sizeof(rhs), "float4(length((%s).xyz) > 0.0 ? normalize((%s).xyz) : (%s).xyz, 1.0)", a, a, a);
            break;
        case OP_LRP: snprintf(rhs, sizeof(rhs), "lerp((%s), (%s), (%s))", c, b, a); break;
        /* Lighting coefficients: (1, y, y > 0 ? 2^w : 0, 1) (RPCS3
         * FragmentProgramDecompiler, RSX_FP_OPCODE_LIF). */
        case OP_LIF:
            snprintf(rhs, sizeof(rhs),
                     "float4(1.0, (%s).y, (%s).y > 0.0 ? exp2((%s).w) : 0.0, 1.0)", a, a, a);
            break;
        /* Texture/branch fences: ordering hints with no result -- no-op. */
        case OP_FENCT: case OP_FENCB: rhs[0] = '\0'; handled = 0; break;
        case OP_SLT: snprintf(rhs, sizeof(rhs), "(float4)((%s) <  (%s))", a, b); break;
        case OP_SGE: snprintf(rhs, sizeof(rhs), "(float4)((%s) >= (%s))", a, b); break;
        case OP_SLE: snprintf(rhs, sizeof(rhs), "(float4)((%s) <= (%s))", a, b); break;
        case OP_SGT: snprintf(rhs, sizeof(rhs), "(float4)((%s) >  (%s))", a, b); break;
        case OP_SNE: snprintf(rhs, sizeof(rhs), "(float4)((%s) != (%s))", a, b); break;
        case OP_SEQ: snprintf(rhs, sizeof(rhs), "(float4)((%s) == (%s))", a, b); break;
        case OP_TEX: {
            char xy[160], c2[256];
            snprintf(xy, sizeof xy, "(%s).xy", a);
            fp_coord2(tex_unit, xy, c2, sizeof c2);
            if ((s_shadow_mask >> tex_unit) & 1u)
                snprintf(rhs, sizeof(rhs), "rsx_shadow%u(float3(%s, (%s).z))", tex_unit, c2, a);
            else if ((tex_sep_mask >> tex_unit) & 1u) {
                /* Cubemap or volume: sample with all three coordinates. */
                char xyz[224], c3[320];
                snprintf(xyz, sizeof xyz, "(%s).xyz", a);
                if ((s_vol_mask >> tex_unit) & 1u) fp_coord3(tex_unit, xyz, c3, sizeof c3);
                else snprintf(c3, sizeof c3, "%s", xyz);
                snprintf(rhs, sizeof(rhs),
                         "rsx_tex%u.Sample(rsx_samp[%u], %s)", tex_unit, tex_unit, c3);
            } else if (tex_sep_mask)
                snprintf(rhs, sizeof(rhs),
                         "rsx_tex%u.Sample(rsx_samp[%u], %s)", tex_unit, tex_unit, c2);
            else
                snprintf(rhs, sizeof(rhs),
                         "rsx_tex[%u].Sample(rsx_samp[%u], %s)", tex_unit, tex_unit, c2);
            break;
        }
        /* Explicit-derivative fetch: SRC0 is the coordinate, SRC1 and SRC2 its
         * partial derivatives along window x and y -- in texels, all three, on
         * an unnormalised unit. A shadow unit compares without them, as for
         * TXB and TXL. */
        case OP_TXD: {
            if ((s_shadow_mask >> tex_unit) & 1u) {
                char xy[224], c2[320];
                snprintf(xy, sizeof xy, "(%s).xy", a);
                fp_coord2(tex_unit, xy, c2, sizeof c2);
                snprintf(rhs, sizeof(rhs), "rsx_shadow%u(float3(%s, (%s).z))", tex_unit, c2, a);
                break;
            }
            const int three = (tex_sep_mask >> tex_unit) & 1u;   /* cube or volume: xyz */
            const char* const src[3] = { a, b, c };
            char tn[32], v[3][224], s3[3][320];
            snprintf(tn, sizeof(tn), tex_sep_mask ? "rsx_tex%u" : "rsx_tex[%u]", tex_unit);
            for (int i = 0; i < 3; i++) {
                snprintf(v[i], sizeof v[i], "(%s).%s", src[i], three ? "xyz" : "xy");
                if (!three) fp_coord2(tex_unit, v[i], s3[i], sizeof s3[i]);
                else if ((s_vol_mask >> tex_unit) & 1u) fp_coord3(tex_unit, v[i], s3[i], sizeof s3[i]);
                else snprintf(s3[i], sizeof s3[i], "%s", v[i]);
            }
            const int length = snprintf(rhs, sizeof(rhs), "%s.SampleGrad(rsx_samp[%u], %s, %s, %s)",
                                        tn, tex_unit, s3[0], s3[1], s3[2]);
            if (length < 0 || (size_t)length >= sizeof rhs) return -1;
            break;
        }
        case OP_TXP: {
            char xy[200], c2[300];
            snprintf(xy, sizeof xy, "(%s).xy / (%s).w", a, a);
            fp_coord2(tex_unit, xy, c2, sizeof c2);
            if ((s_shadow_mask >> tex_unit) & 1u)
                snprintf(rhs, sizeof(rhs), "rsx_shadow%u(float3(%s, (%s).z / (%s).w))", tex_unit, c2, a, a);
            else if ((tex_cube_mask >> tex_unit) & 1u)
                /* Projective divide is meaningless for a cube lookup; sample
                 * the direction directly. */
                snprintf(rhs, sizeof(rhs),
                         "rsx_tex%u.Sample(rsx_samp[%u], (%s).xyz)", tex_unit, tex_unit, a);
            else if ((s_vol_mask >> tex_unit) & 1u) {
                char xyz[424], c3[512];
                snprintf(xyz, sizeof xyz, "(%s).xyz / (%s).w", a, a);
                fp_coord3(tex_unit, xyz, c3, sizeof c3);
                snprintf(rhs, sizeof(rhs),
                         "rsx_tex%u.Sample(rsx_samp[%u], %s)", tex_unit, tex_unit, c3);
            } else if (tex_sep_mask)
                snprintf(rhs, sizeof(rhs),
                         "rsx_tex%u.Sample(rsx_samp[%u], %s)", tex_unit, tex_unit, c2);
            else
                snprintf(rhs, sizeof(rhs),
                         "rsx_tex[%u].Sample(rsx_samp[%u], %s)", tex_unit, tex_unit, c2);
            break;
        }
        case OP_TXB: case OP_TXL:
            if ((s_shadow_mask >> tex_unit) & 1u) {
                char xy[160], c2[256];
                snprintf(xy, sizeof xy, "(%s).xy", a);
                fp_coord2(tex_unit, xy, c2, sizeof c2);
                snprintf(rhs, sizeof(rhs), "rsx_shadow%u(float3(%s, (%s).z))", tex_unit, c2, a);
                break;
            }
            if (((s_unnorm_mask >> tex_unit) & 1u) && !((tex_sep_mask >> tex_unit) & 1u)) {
                char xy[160], c2[256], tn[32];
                snprintf(xy, sizeof xy, "(%s).xy", a);
                fp_coord2(tex_unit, xy, c2, sizeof c2);
                snprintf(tn, sizeof(tn), tex_sep_mask ? "rsx_tex%u" : "rsx_tex[%u]", tex_unit);
                snprintf(rhs, sizeof(rhs), "%s.%s(rsx_samp[%u], %s, (%s).x)", tn,
                         opcode == OP_TXB ? "SampleBias" : "SampleLevel", tex_unit, c2, b);
                break;
            }
        {
            /* Biased / explicit-LOD sample; bias or LOD is src1.x (RPCS3
             * TEXTURE_SAMPLE2D_BIAS / _LOD). GH3's fret buttons and fret lines
             * are TXB: unhandled, they sampled nothing and output alpha 0. */
            const int cube = (tex_sep_mask >> tex_unit) & 1u;   /* cube or volume: xyz */
            char tn[32], crd[224], c3[320];
            snprintf(tn, sizeof(tn), tex_sep_mask ? "rsx_tex%u" : "rsx_tex[%u]", tex_unit);
            snprintf(crd, sizeof crd, "(%s).%s", a, cube ? "xyz" : "xy");
            if ((s_vol_mask >> tex_unit) & 1u) fp_coord3(tex_unit, crd, c3, sizeof c3);
            else snprintf(c3, sizeof c3, "%s", crd);
            snprintf(rhs, sizeof(rhs), "%s.%s(rsx_samp[%u], %s, (%s).x)", tn,
                     opcode == OP_TXB ? "SampleBias" : "SampleLevel", tex_unit, c3, b);
            break;
        }
        case OP_KIL:
            /* Fragment kill. Predicated by the same exec_if condition as any
             * other instruction (RPCS3 FragmentProgramDecompiler case
             * RSX_FP_OPCODE_KIL: AddFlowOp("discard") under GetCond());
             * unconditional encodings discard outright. Dropping this (the
             * old TODO) rendered every alpha-cutout material as a solid
             * quad. */
            if (is_never) {
                rhs[0] = '\0';
            } else if (is_uncond) {
                out_puts(&o, "    discard;\n");
            } else {
                char kil[128];
                snprintf(kil, sizeof(kil),
                         "    if (any(cc%u.%s %s (float4)0)) discard;\n",
                         cc_read, cswz, cmp_op);
                out_puts(&o, kil);
            }
            handled = 0;   /* no destination write */
            break;
        default:
            out_puts(&o, "    /* TODO: unhandled FP opcode ");
            out_puts(&o, rsx_fp_opcode_name(opcode));
            out_puts(&o, " */\n");
            /* The program goes on without it, so its output is wrong where
             * it matters: name each skipped opcode once. */
            { static volatile unsigned long long s_seen[2];
              const unsigned long long bit = 1ull << (opcode & 63u);
              if (!(s_seen[(opcode >> 6) & 1u] & bit)) {
                  s_seen[(opcode >> 6) & 1u] |= bit;
                  fprintf(stderr, "[fp decompiler] unhandled opcode 0x%02X (%s): skipped\n",
                          opcode, rsx_fp_opcode_name(opcode));
              } }
            handled = 0;
            break;
        }

        /* EXP_TEX (OPDEST bit 21, the _bx2 modifier) belongs to the
         * instruction, not the texture: the fetch comes back as x*2-1 on
         * every lane, whatever unit it reads, and the unit's own texel
         * conversions (gamma, biased remap) step aside for it (RPCS3
         * _enable_texture_expand / _process_texel). inFAMOUS 2 reads its
         * tangent-space normal maps with TEX_bx2; unexpanded, every normal
         * leaned towards (1,1,1). A comparison fetch has nothing to expand.
         * RSX_NO_FP_BX2=1 reads such fetches unexpanded, as before. */
        static int no_bx2 = -1;
        if (no_bx2 < 0) no_bx2 = getenv("RSX_NO_FP_BX2") ? 1 : 0;
        const int bx2 = handled && rhs[0] && (w0 & (1u << 21)) && !no_bx2 &&
                        !((s_shadow_mask >> tex_unit) & 1u) &&
                        (opcode == OP_TEX || opcode == OP_TXP || opcode == OP_TXB || opcode == OP_TXL ||
                         opcode == OP_TXD);
        if (bx2) {
            char wrapped[sizeof rhs];
            if (snprintf(wrapped, sizeof wrapped, "((%s) * 2.0 - 1.0)", rhs) < (int)sizeof wrapped)
                memcpy(rhs, wrapped, sizeof rhs);
        }
        /* A unit with texel conversions returns its sample through
         * rsx_texop<u> (gamma / biased expansion, emitted in the prologue). */
        if (!bx2 && handled && rhs[0] && ((s_texop_mask >> tex_unit) & 1u) && !((s_shadow_mask >> tex_unit) & 1u) &&
            (opcode == OP_TEX || opcode == OP_TXP || opcode == OP_TXB || opcode == OP_TXL ||
             opcode == OP_TXD)) {
            char wrapped[sizeof rhs];
            if (snprintf(wrapped, sizeof wrapped, "rsx_texop%u(%s)", tex_unit, rhs) < (int)sizeof wrapped)
                memcpy(rhs, wrapped, sizeof rhs);
        }

        int has_dest = !(w0 & FP_OUT_NONE);
        if (dbg_here && handled && !dbg_done) dbg_count++;
        if (handled && (has_dest || set_cond)) {
            u32 dst_idx = (w0 & FP_OUT_REG_MASK) >> FP_OUT_REG_SHIFT;
            int dst_half = (w0 & FP_OUT_HALF) ? 1 : 0;
            const char* reg = dst_half ? "h" : "r";
            char m[5];
            dest_mask(w0, m);

            const char* sat = (w0 & FP_OUT_SAT) ? " _v = saturate(_v);" : "";
            /* The OPDEST precision field (bits 22-23) clamps the result the
             * way the RSX's narrower ALU formats do: fixed12 to [-2, 2],
             * fixed9 to [-1, 1], half to the FP16 range when the destination
             * is a half register. Applied when SAT is not, with RPCS3's
             * exemptions (FragmentProgramDecompiler::SetDst): opcodes whose
             * results are already in range, a half-to-half temp MOV, and the
             * half flag on a full-precision register. It was never decoded:
             * Drakengard 3's light-shaft composite computes its blend alpha
             * with fixed12 instructions, and unclamped that alpha went as low
             * as -26 -- ONE_MINUS_SRC_ALPHA then multiplied the scene by 27
             * and the interior washed out to white. RSX_NO_FP_PREC=1 off. */
            static int no_prec = -1;
            if (no_prec < 0) no_prec = getenv("RSX_NO_FP_PREC") ? 1 : 0;
            if (!(w0 & FP_OUT_SAT) && !no_prec) {
                const u32 prec = (w0 >> 22) & 3u;
                int exempt = 0;
                switch (opcode) {
                case OP_NRM: case OP_MAX: case OP_MIN: case OP_COS: case OP_SIN:
                case OP_RFL: case OP_EX2: case OP_FRC: case OP_LIT: case OP_LIF:
                case OP_LG2:
                    exempt = 1; break;
                case OP_MOV:
                    if (dst_half && s0.half && s0.type == FP_REG_TYPE_TEMP) exempt = 1;
                    break;
                default: break;
                }
                if (!exempt) {
                    if (prec == 2) sat = " _v = clamp(_v, -2.0, 2.0);";
                    else if (prec == 3) sat = " _v = clamp(_v, -1.0, 1.0);";
                    else if (prec == 1 && dst_half) sat = " _v = clamp(_v, -65504.0, 65504.0);";
                }
            }
            /* NV40 per-instruction result-scale modifier (SRC1 word bits
             * 28-30): 1/2/3 = *2/*4/*8, 5/6/7 = /2//4//8; applied to the
             * result BEFORE saturate (RPCS3 FragmentProgramDecompiler.cpp
             * SetDst, RSXFragmentProgram.h SRC1.scale:3). Dropped entirely
             * until s32: draw 1625's two-tap box filter (÷2 on the final
             * ADD) summed unaveraged -- the flat 2x composite gain behind
             * the whiteout/overbright class (scratch/s32_gain_hunt.md). */
            u32 res_scale = (w2 >> 28) & 0x7u;
            static const char* scale_txt[8] = { "", " * 2.0", " * 4.0", " * 8.0",
                                                "", " / 2.0", " / 4.0", " / 8.0" };

            /* Broadcast the result to float4 first so the write-mask picks the
             * CORRESPONDING components: `dst.w = rhs` would HLSL-truncate a
             * vector rhs to its .x, but NV40 writes rhs.w to dst.w. Scalar
             * results (DPx/RCP/...) replicate, which is also the hardware
             * behavior. */
            if (has_dest && is_uncond && !set_cond) {
                /* Common unconditional path — kept byte-identical so the 39
                 * non-predicated programs in this capture emit unchanged. */
                char line[800];
                snprintf(line, sizeof(line),
                         "    { float4 _v = (float4)(%s)%s;%s %s[%u].%s = _v.%s; }\n",
                         rhs, scale_txt[res_scale], sat, reg, dst_idx, m, m);
                out_puts(&o, line);
            } else {
                /* Predicated and/or CC-writing instruction. */
                char buf[1200];
                snprintf(buf, sizeof(buf),
                         "    { float4 _v = (float4)(%s)%s;%s\n",
                         rhs, scale_txt[res_scale], sat);
                out_puts(&o, buf);
                if (has_dest) {
                    if (is_uncond) {
                        snprintf(buf, sizeof(buf),
                                 "      %s[%u].%s = _v.%s;\n", reg, dst_idx, m, m);
                    } else if (is_never) {
                        snprintf(buf, sizeof(buf),
                                 "      /* exec_if=none: write suppressed */\n");
                    } else {
                        /* Per-component select gated by the CC sign test.
                         * A real select, not lerp(dst, _v, mask): lerp is
                         * arithmetic (dst + mask * (_v - dst)), so an Inf or
                         * NaN in the unselected operand poisons the result
                         * (0 * Inf = NaN), and a register holding raw bits
                         * (a packed word) loses its denormal and NaN
                         * patterns on the way through the ALU. */
                        snprintf(buf, sizeof(buf),
                                 "      float4 _p = (float4)((cc%u).%s %s (float4)0.0);\n"
                                 "      %s[%u].%s = (_p.%s != 0.0) ? _v.%s : %s[%u].%s;\n",
                                 cc_read, cswz, cmp_op,
                                 reg, dst_idx, m, m, m, reg, dst_idx, m);
                    }
                    out_puts(&o, buf);
                }
                if (set_cond) {
                    /* CC receives the destination value (post-select), masked;
                     * for no-dest set_cond it receives the raw result. */
                    if (has_dest)
                        snprintf(buf, sizeof(buf),
                                 "      cc%u.%s = %s[%u].%s;\n", cc_write, m, reg, dst_idx, m);
                    else
                        snprintf(buf, sizeof(buf),
                                 "      cc%u.%s = _v.%s;\n", cc_write, m, m);
                    out_puts(&o, buf);
                }
                out_puts(&o, "    }\n");
            }

            if (has_dest) {
                const int target = fp_export_target(dst_idx, dst_half);
                if (target >= 0) wrote[dst_half][target] = 1;
            }
        }

        if (w0 & FP_END) break;
    }
    /* A block whose end address is at or past END never saw it: close it. */
    while (n_blk-- > 0)
        out_puts(&o, "    }\n");

    /* Fragment color output register selection. The NV40 hardware picks the
     * output from the SHADER_CONTROL word's 32_BITS_EXPORTS bit, not from
     * whichever temp happened to be written: fp32-export programs output r0,
     * fp16-export programs (the default) output h0 (RPCS3
     * FragmentProgramDecompiler::BuildCode). Many real material/lighting
     * shaders accumulate into fp32 temps (r2/r3/r4) but write their FINAL
     * color to h0 — the old "wrote_r0 => return r0" heuristic returned a stale
     * intermediate, producing flat/constant surfaces. */
    int half_exports;
    if (ctrl == RSX_FP_CTRL_AUTO) {
        /* No control word (standalone tests): legacy heuristic. */
        half_exports = (wrote[0][0] || !wrote[1][0]) ? 0 : 1;
    } else {
        half_exports = (ctrl & FP_CTRL_32BIT_EXPORTS) ? 0 : 1;
    }
    const char* export_file = half_exports ? "h" : "r";

    /* How many colour targets the program feeds: one past the highest export
     * register of the selected file it wrote. A program that writes only the
     * first keeps the single-value return it has always had, byte for byte;
     * only a program that reaches the second, third or fourth grows a struct.
     * Writes to the OTHER file's export registers do not count -- r2/r3/r4 are
     * ordinary temps under 16-bit exports, and accumulating into them while
     * the colour goes to h0 is what most material shaders do. */
    u32 targets = 1;
    for (u32 t = FP_MAX_COLOR_TARGETS; t-- > 1; )
        if (wrote[half_exports][t]) { targets = t + 1; break; }

    if (dbg_here) {
        static u32 reported;
        if (PS3_LOG_FIRST(reported, 8))
            fprintf(stderr, "[RSX fp] RSX_FP_DEBUG %016llx: %s after instruction %ld%s\n",
                    (unsigned long long)dbg_hash, dbg_reg, dbg_n,
                    dbg_done ? "" : " not reached (program is shorter)");
        if (dbg_done)
            out_puts(&o, "    { float4 _d = _rsx_dbg; _d.w = 1.0;"
                         " r[0] = _d; h[0] = _d; }\n");
    }
    if (targets == 1) {
        char tail[160];
        snprintf(tail, sizeof(tail),
                 "    float4 _o = %s[0];\n%s"
                 "    return (_o == _o) ? _o : (float4)0;\n}\n", export_file,
                 s_sat_alpha ? "    _o.w = saturate(_o.w);\n" : "");
        out_puts(&o, tail);
    } else {
        /* Multiple render targets. The NaN guard is per target: a poisoned
         * G-buffer plane is as fatal as a poisoned colour one, and the planes
         * are computed independently. */
        out_puts(&o, "    PSOutput _out;\n");
        for (u32 t = 0; t < targets; t++) {
            char line[240];
            snprintf(line, sizeof(line),
                     "    float4 _o%u = %s[%u];\n%s"
                     "    _out.t%u = (_o%u == _o%u) ? _o%u : (float4)0;\n",
                     t, export_file, fp_export_reg[half_exports][t],
                     (s_sat_alpha && t == 0) ? "    _o0.w = saturate(_o0.w);\n" : "",
                     t, t, t, t);
            out_puts(&o, line);
        }
        out_puts(&o, "    return _out;\n}\n");
    }

    /* Preamble: PSInput matches the backend's placeholder layout; temp/half
     * register files; texture+sampler banks for TEX. Built here, in front of
     * the body, now that the return type is known. */
    /* Static (the decompiler is not reentrant: its per-call unit state is
     * static too) and roomy: per-unit helpers (shadow compare, texel ops) go
     * in here, and a ten-texture terrain material with gamma on every unit
     * overflowed the old 2 KB -- the program failed to translate and its
     * draws were dropped, which drew Drakengard 3's cliffs and water black. */
    static char preamble[64 * 1024];
    Out p = { preamble, sizeof(preamble), 0, 1 };
    preamble[0] = '\0';
    out_puts(&p,
        "struct PSInput {\n"
        "    float4 position : SV_POSITION; float4 col0 : COLOR0; float4 col1 : COLOR1;\n"
        "    float4 fog : FOG;\n"
        "    float4 tc0:TEXCOORD0; float4 tc1:TEXCOORD1; float4 tc2:TEXCOORD2; float4 tc3:TEXCOORD3;\n"
        "    float4 tc4:TEXCOORD4; float4 tc5:TEXCOORD5; float4 tc6:TEXCOORD6; float4 tc7:TEXCOORD7;\n"
        "    float4 tc8:TEXCOORD8; float4 tc9:TEXCOORD9;\n");
    /* The face flag only where the body reads FACING, so every other program
     * stays byte-identical (and keeps its cached pipeline). A system value:
     * the vertex stage does not write it. */
    if (strstr(o.p, "input._rsx_front"))
        out_puts(&p, "    bool _rsx_front : SV_IsFrontFace;\n");
    out_puts(&p, "};\n");
    /* 1/w of the fragment for perspective_corr reads. SV_POSITION.w is the
     * clip w under FXC (D3D12) but already 1/w once glslang lowers it to
     * SPIR-V FragCoord (Vulkan, and Metal's [[position]] is (x, y, z, 1/w));
     * the glslang paths define RSX_FRAGCOORD_W_IS_RCP. Emitted only where the
     * body uses it, so every other program stays byte-identical. */
    if (strstr(o.p, "_rsx_inv_w(")) {
        if (ps3_env_once("RSX_FP_SAFE_DIV")) {
            out_puts(&p,
                "#ifdef RSX_FRAGCOORD_W_IS_RCP\n"
                "#define _rsx_inv_w(i) ((i).position.w)\n"
                "#else\n"
                "#define _rsx_inv_w(i) ((i).position.w != 0.0 ? (1.0 / (i).position.w) : 0.0)\n"
                "#endif\n");
        } else {
            out_puts(&p,
                "#ifdef RSX_FRAGCOORD_W_IS_RCP\n"
                "#define _rsx_inv_w(i) ((i).position.w)\n"
                "#else\n"
                "#define _rsx_inv_w(i) (1.0 / (i).position.w)\n"
                "#endif\n");
        }
    }
    /* WPOS in the RSX window convention. The host position has its origin at the
     * top left; with SET_SHADER_WINDOW origin BOTTOM the RSX counts y up from the
     * bottom edge. A full-screen pass that builds its UV from it, e.g.
     * uv = wpos * (1/W, -1/H) + (0, 1), mirrored its source when it read the host y.
     * The draw engine passes the window height in fp_alpha.y when the origin is
     * BOTTOM (0 otherwise) and a pixel-center bias in fp_alpha.z (-0.5 for INTEGER
     * centers, 0 for HALF). A backend that leaves both 0 gets the host position. */
    if (strstr(o.p, "_rsx_wpos("))
        out_puts(&p, buffered
            ? "#define _rsx_wpos(p) float4((p).x + fp_alpha.z, "
              "(fp_alpha.y != 0.0 ? fp_alpha.y - (p).y : (p).y) + fp_alpha.z, (p).z, (p).w)\n"
            : "#define _rsx_wpos(p) (p)\n");
    /* Texture bank. With no cube units (the default) emit the exact legacy
     * array declaration so 2D-only programs are byte-identical. When any unit
     * is a cubemap, declare each unit individually at its t-register so the
     * cube units can be TextureCube while the rest stay Texture2D. */
    if (tex_sep_mask == 0) {
        out_puts(&p, "Texture2D    rsx_tex[16] : register(t0);\n");
    } else {
        char decl[64];
        for (u32 u = 0; u < 16; u++) {
            snprintf(decl, sizeof(decl), "%s rsx_tex%u : register(t%u);\n",
                     ((tex_cube_mask >> u) & 1u) ? "TextureCube" :
                     ((s_vol_mask >> u) & 1u)    ? "Texture3D  " : "Texture2D  ", u, u);
            out_puts(&p, decl);
        }
    }
    out_puts(&p,
        "SamplerState rsx_samp[16] : register(s0);\n"
    );
    /* Shadow-map units: a depth texture whose unit has a compare function
     * returns, on the RSX, the fraction of the 2x2 footprint whose depth
     * passes "reference OP texel" (percentage-closer filtering), replicated
     * to all four components -- not the depth. The depth arrives here as a
     * float snapshot in .r, so compare the four gathered texels and filter
     * the results bilinearly. Sampled as plain depth, Drakengard 3's shadow
     * projections came out as solid dark rectangles, and whole floors black. */
    for (u32 u = 0; u < 16; u++) {
        if (!((s_shadow_mask >> u) & 1u) || ((tex_sep_mask >> u) & 1u)) continue;
        char tn[24], fn[1400];
        snprintf(tn, sizeof tn, tex_sep_mask ? "rsx_tex%u" : "rsx_tex[%u]", u);
        const char* op = fp_shadow_op(s_shadow_func[u]);
        /* RSX_SHADOW_FORWARD=1: the GL order, "reference OP texel". The
         * default is the RSX's own, "texel OP reference" (RPCS3 builds its
         * compare samplers with the direction reversed for the same reason).
         * Drakengard 3's shadow projection binds its shadow map with GEQUAL
         * and multiplies the light by the result: lit where the stored
         * occluder depth is at or beyond the receiver. In GL order every
         * receiver with no caster in front came out shadowed -- solid dark
         * boxes the size of each shadow volume. */
        { static int fwd = -1; if (fwd < 0) fwd = getenv("RSX_SHADOW_FORWARD") ? 1 : 0;
          if (!fwd) { static const char* flip[8] = { ">", ">", "==", ">=", "<", "!=", "<=", ">" };
                      op = flip[s_shadow_func[u] & 7u]; } }
        if (s_shadow_func[u] == 7u)
            snprintf(fn, sizeof fn, "float4 rsx_shadow%u(float3 c) { return (float4)1.0; }\n", u);
        else
            /* The four texels of the bilinear footprint, fetched by integer
             * coordinate (a gather at the exact texel corner can round into
             * the neighbouring block, which speckled self-shadowed surfaces),
             * clamped to the map, and compared the way the RSX does: both
             * depths as 24-bit integers, so a receiver that IS the stored
             * occluder compares equal instead of flipping on float noise. */
            snprintf(fn, sizeof fn,
                "float4 rsx_shadow%u(float3 c) {\n"
                "    float w, h; %s.GetDimensions(w, h);\n"
                "    float2 st = c.xy * float2(w, h) - 0.5;\n"
                "    float2 f = frac(st);\n"
                "    int2 i0 = (int2)floor(st);\n"
                "    int2 lim = int2((int)w - 1, (int)h - 1);\n"
                "    int2 a = clamp(i0, int2(0, 0), lim), b = clamp(i0 + int2(1, 1), int2(0, 0), lim);\n"
                "    float4 d = float4(%s.Load(int3(a.x, a.y, 0)).x, %s.Load(int3(b.x, a.y, 0)).x,\n"
                "                      %s.Load(int3(a.x, b.y, 0)).x, %s.Load(int3(b.x, b.y, 0)).x);\n"
                "    float4 dq = floor(saturate(d) * 16777215.0 + 0.5);\n"
                "    float rq = floor(saturate(c.z) * 16777215.0 + 0.5);\n"
                "    float4 p = float4(rq %s dq.x ? 1.0 : 0.0, rq %s dq.y ? 1.0 : 0.0,\n"
                "                      rq %s dq.z ? 1.0 : 0.0, rq %s dq.w ? 1.0 : 0.0);\n"
                "    float v = lerp(lerp(p.x, p.y, f.x), lerp(p.z, p.w, f.x), f.y);\n"
                "    return (float4)v;\n"
                "}\n", u, tn, tn, tn, tn, tn, op, op, op, op);
        out_puts(&p, fn);
    }
    /* Texel conversions the RSX applies to a sample after the channel remap
     * (RPCS3 fragment_texture::get_format_ex / _process_texel):
     *   gamma    TEXTURE_ADDRESS bits 20-23 (R, G, B, A): the channel is
     *            sRGB-encoded and is read back linear. Unreal Engine 3 sets it
     *            on its colour textures; sampled raw, every lit surface came
     *            out too bright and the bloom and light shafts washed the
     *            picture out to white (RPCS3 fixed the same in March 2018).
     *   expand   TEXTURE_ADDRESS bits 12-15 == 1 (UNSIGNED_REMAP_BIASED): the
     *            channel is a biased signed value, (x*255 - 128) / 127 --
     *            UE3's compressed normal maps rely on it.
     * s_texop[u]: bits 0-3 gamma (R G B A), 4-7 expand (R G B A), 8 the
     * format has 16-bit channels. */
    for (u32 u = 0; u < 16; u++) {
        if (!((s_texop_mask >> u) & 1u)) continue;
        const u32 o = s_texop[u];
        char fn[900]; int n = 0;
        n += snprintf(fn + n, sizeof fn - n, "float4 rsx_texop%u(float4 v) {\n", u);
        if (o & 0xFu)
            n += snprintf(fn + n, sizeof fn - n,
                "    float4 lin = lerp(v / 12.92, pow(max((v + 0.055) / 1.055, 0.0), 2.4), step(0.04045, v));\n"
                "    v = lerp(v, lin, float4(%u.0, %u.0, %u.0, %u.0));\n",
                o & 1u, (o >> 1) & 1u, (o >> 2) & 1u, (o >> 3) & 1u);
        if (o & 0xF0u)
            n += snprintf(fn + n, sizeof fn - n,
                (o & 0x100u)
                ? "    float4 ex = (floor(v * 65535.0 + 0.5) - 32768.0) / 32767.0;\n"
                : "    float4 ex = (floor(v * 255.0 + 0.5) - 128.0) / 127.0;\n");
        if (o & 0xF0u)
            n += snprintf(fn + n, sizeof fn - n,
                "    v = lerp(v, ex, float4(%u.0, %u.0, %u.0, %u.0));\n",
                (o >> 4) & 1u, (o >> 5) & 1u, (o >> 6) & 1u, (o >> 7) & 1u);
        snprintf(fn + n, sizeof fn - n, "    return v;\n}\n");
        out_puts(&p, fn);
    }
    if (buffered) {
        char constants_decl[192];
        snprintf(
            constants_decl, sizeof(constants_decl),
            "cbuffer PSConstants : register(b1) {\n"
            "    float4 fp_constants[%u];\n"
            "    float4 fp_alpha;\n"
            "};\n",
            buffered_constant_count ? buffered_constant_count : 1u);
        out_puts(&p, constants_decl);
    }
    /* NV40 pack/unpack. A packed word travels on in a float's bits, so the
     * packs bitcast and the unpacks bitcast back; the sRGB forms follow
     * RPCS3's _builtin_pkg/_builtin_upg (linear_to_srgb, srgb_to_linear).
     * These were the opcodes inFAMOUS 2's character materials used and the
     * decompiler skipped, leaving the destination with whatever it held.
     * Only for a program that uses one, so every other program's text is
     * unchanged. */
    if (uses_pack) out_puts(&p,
        "uint   _rsx_pk4ub(float4 v) { uint4 b = (uint4)round(saturate(v) * 255.0); return b.x | (b.y << 8) | (b.z << 16) | (b.w << 24); }\n"
        "float4 _rsx_up4ub(float v) { uint u = asuint(v); return float4(u & 255u, (u >> 8) & 255u, (u >> 16) & 255u, (u >> 24) & 255u) / 255.0; }\n"
        "uint   _rsx_pk4b(float4 v) { uint4 b = (uint4)((int4)round(clamp(v, -1.0, 1.0) * 127.0)) & 255u; return b.x | (b.y << 8) | (b.z << 16) | (b.w << 24); }\n"
        "float4 _rsx_up4b(float v) { uint u = asuint(v); int4 b = int4(u & 255u, (u >> 8) & 255u, (u >> 16) & 255u, (u >> 24) & 255u); b = (b << 24) >> 24; return clamp((float4)b / 127.0, -1.0, 1.0); }\n"
        "uint   _rsx_pk2us(float4 v) { uint2 b = (uint2)round(saturate(v.xy) * 65535.0); return b.x | (b.y << 16); }\n"
        "float4 _rsx_up2us(float v) { uint u = asuint(v); return float4(u & 65535u, u >> 16, u & 65535u, u >> 16) / 65535.0; }\n"
        "uint   _rsx_pk2h(float4 v) { return f32tof16(v.x) | (f32tof16(v.y) << 16); }\n"
        "float4 _rsx_up2h(float v) { uint u = asuint(v); return float4(f16tof32(u & 65535u), f16tof32(u >> 16), f16tof32(u & 65535u), f16tof32(u >> 16)); }\n"
        "float4 _rsx_lin2srgb(float4 cl) { cl = saturate(cl); float4 low = cl * 12.92; float4 high = 1.055 * pow(cl, 1.0 / 2.4) - 0.055; return saturate((cl < 0.0031308) ? low : high); }\n"
        "float4 _rsx_srgb2lin(float4 cs) { float4 a = cs / 12.92; float4 b = pow(max(cs + 0.055, 0.0) / 1.055, 2.4); return (cs > 0.04045) ? b : a; }\n");
    if (targets == 1) {
        out_puts(&p, "float4 main(PSInput input) : SV_TARGET {\n");
    } else {
        out_puts(&p, "struct PSOutput {\n");
        for (u32 t = 0; t < targets; t++) {
            char member[64];
            snprintf(member, sizeof(member),
                     "    float4 t%u : SV_TARGET%u;\n", t, t);
            out_puts(&p, member);
        }
        out_puts(&p, "};\n"
                     "PSOutput main(PSInput input) {\n");
    }

    if (!o.ok || !p.ok) return -1;
    if (o.len + p.len + 1 > out_size) return -1;
    memmove(out + p.len, out, o.len + 1);
    memcpy(out, preamble, p.len);
    return count;
}

int rsx_fp_decompile_ex(const u8* ucode, u32 max_bytes, u32 ctrl,
                        u32 tex_cube_mask, char* out, u32 out_size)
{
    return rsx_fp_decompile_internal(
        ucode, max_bytes, ctrl, tex_cube_mask, 0, out, out_size, NULL);
}

int rsx_fp_decompile_buffered_ex(
    const u8* ucode, u32 max_bytes, u32 ctrl, u32 tex_cube_mask,
    char* out, u32 out_size, u32* out_constant_count)
{
    return rsx_fp_decompile_internal(
        ucode, max_bytes, ctrl, tex_cube_mask, 1, out, out_size,
        out_constant_count);
}

static float fp_half_to_float(u16 h)
{
    const u32 sign = (u32)(h & 0x8000u) << 16;
    u32 exponent = (h >> 10) & 0x1Fu;
    u32 mantissa = h & 0x03FFu;
    u32 bits;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {
            exponent = 127u - 15u + 1u;
            while ((mantissa & 0x0400u) == 0) {
                mantissa <<= 1;
                exponent--;
            }
            mantissa &= 0x03FFu;
            bits = sign | (exponent << 23) | (mantissa << 13);
        }
    } else if (exponent == 0x1Fu) {
        bits = sign | 0x7F800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + (127u - 15u)) << 23) | (mantissa << 13);
    }
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

float rsx_fp_alpha_ref(u32 raw, u32 surface_color_format)
{
    /* CELL_GCM_SURFACE_F_W16Z16Y16X16 = 11, F_W32Z32Y32X32 = 12, F_X32 = 13
     * (the register value SET_SURFACE_FORMAT carries). This used to test
     * 14/15/16 -- X8B8G8R8_Z8B8G8R8, X8B8G8R8_O8B8G8R8 and A8B8G8R8 -- so an
     * FP16 target's half-float reference was read as its low byte (Drakengard
     * 3's HDR pass: 0x3C00, 1.0, came out 0.0) and three 8-bit formats had
     * their byte reinterpreted as a half or a float. */
    if (surface_color_format == 11u)
        return fp_half_to_float((u16)(raw & 0xFFFFu));
    if (surface_color_format == 12u || surface_color_format == 13u) {
        float value;
        memcpy(&value, &raw, sizeof(value));
        return value;
    }
    return (float)(raw & 0xFFu) / 255.0f;
}

/* The comparison the alpha test has to pass. The alpha it tests is colour
 * target 0's, which for a single-target program is the returned value itself
 * and for an MRT one is the returned struct's first member -- the NV40 alpha
 * test has one input however many targets the program feeds. `cmp` is the
 * CELL_GCM function minus 0x200, with NEVER (0) spelled out and ALWAYS (7)
 * already handled by the caller. */
static void fp_alpha_pass_expr(u32 cmp, const char* alpha, char* out, u32 out_size)
{
    static const char* op[8] = { NULL, "<", "==", "<=", ">", "!=", ">=", NULL };
    if (cmp == 0 || cmp >= 7 || !op[cmp])
        snprintf(out, out_size, "false");
    else
        snprintf(out, out_size, "%s.a %s _rsx_alpha_ref", alpha, op[cmp]);
}

/* Where that alpha lives, and what type the value being returned has. */
static int fp_returns_struct(const char* hlsl)
{
    return strstr(hlsl, "struct PSOutput") != NULL;
}

int rsx_fp_apply_alpha_test(char* hlsl, u32 out_size, u32 func, float ref)
{
    if (!hlsl || out_size == 0)
        return -1;

    const u32 cmp = func >= 0x0200u && func <= 0x0207u ? func - 0x0200u : 7u;
    if (cmp == 7u)
        return 0;

    char* marker = NULL;
    for (char* p = strstr(hlsl, "    return "); p;
         p = strstr(p + 1, "    return "))
        marker = p;
    if (!marker)
        return -1;
    char* expression = marker + strlen("    return ");
    char* terminator = strstr(expression, ";\n}\n");
    if (!terminator || terminator == expression ||
        (size_t)(terminator - expression) >= 96)
        return -1;
    char output[96];
    memcpy(output, expression, (size_t)(terminator - expression));
    output[terminator - expression] = '\0';

    const int mrt = fp_returns_struct(hlsl);
    char pass[96];
    fp_alpha_pass_expr(cmp, mrt ? "_rsx_out.t0" : "_rsx_out", pass, sizeof(pass));
    char suffix[512];
    const int n = snprintf(suffix, sizeof(suffix),
        "    %s _rsx_out = %s;\n"
        "    const float _rsx_alpha_ref = %.9g;\n"
        "    if (!(%s)) discard;\n"
        "    return _rsx_out;\n}\n",
        mrt ? "PSOutput" : "float4", output, (double)ref, pass);
    if (n < 0 || (u32)n >= sizeof(suffix))
        return -1;
    const size_t prefix = (size_t)(marker - hlsl);
    if (prefix + (size_t)n + 1 > out_size)
        return -1;
    memcpy(marker, suffix, (size_t)n + 1);
    return 1;
}

int rsx_fp_apply_depth_bounds(char* hlsl, u32 capacity, u32 unit)
{
    if (!hlsl || capacity == 0 || unit >= 16u) return -1;
    const size_t len = strlen(hlsl);
    if (len >= capacity || strstr(hlsl, "fp_dbounds")) return -1;
    /* The units are declared one by one (Texture2D, TextureCube, Texture3D)
     * or, when none is a cube or a volume, as one Texture2D array. */
    char decl[64], name[24];
    snprintf(decl, sizeof decl, "Texture2D   rsx_tex%u : register(t%u);\n", unit, unit);
    if (strstr(hlsl, decl)) snprintf(name, sizeof name, "rsx_tex%u", unit);
    else if (strstr(hlsl, "Texture2D    rsx_tex[16] : register(t0);\n"))
        snprintf(name, sizeof name, "rsx_tex[%u]", unit);
    else return -1;   /* a cube or volume slot */
    static const char cb[] = "    float4 fp_alpha;\n";
    static const char cb_add[] = "    float4 fp_dbounds;\n";
    char* at_cb = strstr(hlsl, cb);
    char* at_main = strstr(hlsl, " main(PSInput input)");
    if (!at_cb || !at_main || at_cb > at_main) return -1;
    char* body = strstr(at_main, "{\n");
    if (!body) return -1;
    body += 2;
    char test[256];
    const int tn = snprintf(test, sizeof test,
        "    { const float _rsx_zs = %s.Load(int3(int2(input.position.xy), 0)).r;\n"
        "      if (_rsx_zs < fp_dbounds.x || _rsx_zs > fp_dbounds.y) discard; }\n", name);
    if (tn < 0 || (size_t)tn >= sizeof test) return -1;
    const size_t add = (sizeof cb_add - 1) + (size_t)tn;
    if (len + add + 1 > capacity) return -1;
    const size_t a = (size_t)(at_cb - hlsl) + (sizeof cb - 1);   /* after fp_alpha's line */
    const size_t b = (size_t)(body - hlsl);                      /* after main's brace    */
    /* Shift the tail, then the middle, then write the two insertions. */
    memmove(hlsl + b + add, hlsl + b, len - b + 1);
    memmove(hlsl + a + (sizeof cb_add - 1), hlsl + a, b - a);
    memcpy(hlsl + a, cb_add, sizeof cb_add - 1);
    memcpy(hlsl + b + (sizeof cb_add - 1), test, (size_t)tn);
    return 1;
}

int rsx_fp_apply_alpha_test_buffered(
    char* hlsl, u32 out_size, u32 func)
{
    if (!hlsl || out_size == 0)
        return -1;

    const u32 cmp =
        func >= 0x0200u && func <= 0x0207u ? func - 0x0200u : 7u;
    if (cmp == 7u)
        return 0;

    char* marker = NULL;
    for (char* p = strstr(hlsl, "    return "); p;
         p = strstr(p + 1, "    return "))
        marker = p;
    if (!marker)
        return -1;
    char* expression = marker + strlen("    return ");
    char* terminator = strstr(expression, ";\n}\n");
    if (!terminator || terminator == expression ||
        (size_t)(terminator - expression) >= 96)
        return -1;
    char output[96];
    memcpy(output, expression, (size_t)(terminator - expression));
    output[terminator - expression] = '\0';

    const int mrt = fp_returns_struct(hlsl);
    char pass[96];
    fp_alpha_pass_expr(cmp, mrt ? "_rsx_out.t0" : "_rsx_out", pass, sizeof(pass));
    char suffix[512];
    const int n = snprintf(
        suffix, sizeof(suffix),
        "    %s _rsx_out = %s;\n"
        "    const float _rsx_alpha_ref = fp_alpha.x;\n"
        "    if (!(%s)) discard;\n"
        "    return _rsx_out;\n}\n",
        mrt ? "PSOutput" : "float4", output, pass);
    if (n < 0 || (u32)n >= sizeof(suffix))
        return -1;
    const size_t prefix = (size_t)(marker - hlsl);
    if (prefix + (size_t)n + 1 > out_size)
        return -1;
    memcpy(marker, suffix, (size_t)n + 1);
    return 1;
}

/* --- kept from this tree when adopting the newer decompiler ---------------
 * rsx_d3d12_backend.c calls both of these: extract_consts feeds the per-draw
 * fp_k[] slots, code_hash keys the PSO cache on the ucode rather than the
 * constants. The live-draw engine does not need them, so they are absent
 * upstream in caner's fork. */

/* Walk a program the same way the decompiler does and copy out its inline
 * constants in the SAME order the decompiler assigns fp_k[] indices. The backend
 * calls this per draw, so re-patched constants take effect without recompiling. */
int rsx_fp_extract_consts(const u8* ucode, u32 max_bytes, float* out, int max_out)
{
    if (!ucode || !out) return 0;
    u32 off = 0; int n = 0;
    while (off + 16 <= max_bytes) {
        u32 w0 = rsx_fp_read_word(ucode + off + 0);
        u32 w1 = rsx_fp_read_word(ucode + off + 4);
        u32 w2 = rsx_fp_read_word(ucode + off + 8);
        u32 w3 = rsx_fp_read_word(ucode + off + 12);
        off += 16;
        int is_branch = (w2 & FP_BRANCH) != 0;
        int has_k = !is_branch &&
            ((((w1 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST) ||
             (((w2 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST) ||
             (((w3 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST));
        if (has_k) {
            if (off + 16 <= max_bytes) {
                for (int i = 0; i < 4; i++) {
                    u32 cw = rsx_fp_sanitize_constant_word(
                        rsx_fp_read_word(ucode + off + i * 4));
                    if (n < max_out) memcpy(&out[n * 4 + i], &cw, 4);
                }
                off += 16;
            }
            if (n < max_out) n++;
        }
        if (w0 & FP_END) break;
    }
    { static int dbg = -1;
      if (dbg < 0) { const char* e = getenv("FP_KDBG"); dbg = e ? atoi(e) : 0; }
      if (dbg) { static int m = 0; if (m < 3 && ++m) {
        fprintf(stderr, "[FPK] %d consts%c", n, 10);
        for (int _q = 0; _q < n; _q++)
            fprintf(stderr, "   k[%2d] = (%g %g %g %g)%c", _q, out[_q*4+0],
                    out[_q*4+1], out[_q*4+2], out[_q*4+3], 10); } }
    }
    return n;
}

u32 rsx_fp_texture_mask(const u8* ucode, u32 max_bytes)
{
    if (!ucode) return 0xFFFFu;
    u32 mask = 0, off = 0;
    while (off + 16 <= max_bytes) {
        const u32 w0 = rsx_fp_read_word(ucode + off + 0);
        const u32 w1 = rsx_fp_read_word(ucode + off + 4);
        const u32 w2 = rsx_fp_read_word(ucode + off + 8);
        const u32 w3 = rsx_fp_read_word(ucode + off + 12);
        off += 16;
        const int is_branch = (w2 & FP_BRANCH) != 0;
        if (!is_branch) {
            const u32 op = (w0 & FP_OPCODE_MASK) >> FP_OPCODE_SHIFT;
            if (op == OP_TEX || op == OP_TXP || op == OP_TXD || op == OP_TXL || op == OP_TXB ||
                op == 0x32u || op == 0x33u)
                mask |= 1u << ((w0 & FP_TEX_UNIT_MASK) >> FP_TEX_UNIT_SHIFT);
            if (fp_instruction_has_constant(w1, w2, w3)) off += 16;
        }
        if (w0 & FP_END) return mask;
    }
    return 0xFFFFu;
}

u32 rsx_fp_texture_rgb_mask(const u8* ucode, u32 max_bytes)
{
    if (!ucode) return 0xFFFFu;
    u32 mask = 0, off = 0;
    while (off + 16 <= max_bytes) {
        const u32 w0 = rsx_fp_read_word(ucode + off + 0);
        const u32 w1 = rsx_fp_read_word(ucode + off + 4);
        const u32 w2 = rsx_fp_read_word(ucode + off + 8);
        const u32 w3 = rsx_fp_read_word(ucode + off + 12);
        off += 16;
        if (w2 & FP_BRANCH) return 0xFFFFu;
        const u32 op = (w0 & FP_OPCODE_MASK) >> FP_OPCODE_SHIFT;
        const u32 unit = 1u << ((w0 & FP_TEX_UNIT_MASK) >> FP_TEX_UNIT_SHIFT);
        if (op == OP_TEX || op == OP_TXP || op == OP_TXD || op == OP_TXL || op == OP_TXB) {
            /* the register's x, y or z; or, writing none, flags perhaps (the same mask) */
            if (w0 & (7u << FP_OUT_MASK_SHIFT)) mask |= unit;
        } else if (op == 0x32u || op == 0x33u) {
            mask |= unit;
        }
        if (fp_instruction_has_constant(w1, w2, w3)) off += 16;
        if (w0 & FP_END) return mask;
    }
    return 0xFFFFu;
}

/* FNV-1a over a program's INSTRUCTION words only, skipping the inline constant
 * slots. With constants hoisted into fp_k[] the compiled shader does not depend
 * on their values, so including them in the pipeline key made it change every
 * time the title re-patched a constant -- which is exactly what thrashed the
 * cache. */
u32 rsx_fp_code_hash(const u8* ucode, u32 max_bytes)
{
    u32 h = 2166136261u;
    if (!ucode) return h;
    u32 off = 0;
    while (off + 16 <= max_bytes) {
        u32 w0 = rsx_fp_read_word(ucode + off + 0);
        u32 w1 = rsx_fp_read_word(ucode + off + 4);
        u32 w2 = rsx_fp_read_word(ucode + off + 8);
        u32 w3 = rsx_fp_read_word(ucode + off + 12);
        for (u32 i = 0; i < 16; i++) { h ^= ucode[off + i]; h *= 16777619u; }
        off += 16;
        int is_branch = (w2 & FP_BRANCH) != 0;
        int has_k = !is_branch &&
            ((((w1 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST) ||
             (((w2 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST) ||
             (((w3 & FP_REG_TYPE_MASK) >> FP_REG_TYPE_SHIFT) == FP_REG_TYPE_CONST));
        if (has_k) off += 16;            /* skip the constant, do not hash it */
        if (w0 & FP_END) break;
    }
    return h;
}

/* Scale texel-space coordinates to the 0..1 range HLSL sampling expects.
 *
 * An RSX texture whose format carries RSX_TEX_FMT_UNNORM (0x40) is addressed in
 * TEXELS, not normalised units. ps1_netemu composites the PS1 framebuffer with
 * exactly that: format 0xE2 (A1R5G5B5 | UNNORM | LINEAR) over a 1024x512
 * texture, and a quad whose texture coordinates run 1..638 by 2..474 --
 *
 *     [uvdbg] unit=0 ps1fb 1024x512 pitch=2048 fmt=0xE2
 *     [uvdbg]   v0 pos(-1.0 -1.0) tc(1.0000 2.0000)
 *     [uvdbg]   v2 pos(0.8 0.8)   tc(638.0000 474.0000)
 *
 * The bit was only ever masked OUT of the base format so the decoder could
 * recognise A1R5G5B5, and never honoured for addressing. So the sampler was
 * handed coordinates hundreds of times out of range, which under clamp lands on
 * one edge texel for the whole quad -- a flat, uniform result. That is the
 * black screen: the PS1 renders, the composite pass runs, and it samples one
 * corner texel.
 *
 * D3D12 has no unnormalised addressing mode, so the division has to happen in
 * the shader. Doing it as a post-pass over the generated HLSL rather than
 * inside the emitter keeps it beside rsx_fp_apply_alpha_test, which already
 * works this way, and leaves every non-UNNORM program byte-identical.
 *
 * Cube units are skipped: their coordinate is a float3 direction, and
 * RSX_TEX_FMT_UNNORM has no meaning for one. A volume unit (Texture3D) is
 * sampled with three coordinates, all in texels, so it is divided by its depth
 * too (RPCS3's texture cache scales a 3D texture's r by 1/depth the same way).
 */
int rsx_fp_apply_unnorm_scale(char* hlsl, u32 hlsl_size, u32 unnorm_mask,
                              const u32 dim[][3], u32 cube_mask, u32 volume_mask)
{
    if (!hlsl || !unnorm_mask) return 0;
    int patched = 0;

    for (u32 u = 0; u < 16; u++) {
        if (!((unnorm_mask >> u) & 1u)) continue;
        if ((cube_mask >> u) & 1u) continue;
        const u32 w = dim[u][0], h = dim[u][1], d = dim[u][2];
        const int volume = (volume_mask >> u) & 1u;
        if (!w || !h || (volume && !d)) continue;

        /* Both spellings the emitter produces for a 2D unit. */
        char needles[2][40];
        snprintf(needles[0], sizeof needles[0], "rsx_tex[%u].Sample(rsx_samp[%u],", u, u);
        snprintf(needles[1], sizeof needles[1], "rsx_tex%u.Sample(rsx_samp[%u],", u, u);

        for (int nidx = 0; nidx < 2; nidx++) {
            const char* needle = needles[nidx];
            const u32 nlen = (u32)strlen(needle);
            for (;;) {
                char* at = strstr(hlsl, needle);
                if (!at) break;
                /* The '(' of Sample(, then its matching ')'. */
                char* open = at + nlen - 1;   /* the ',' ... step back to '(' */
                while (open > at && *open != '(') open--;
                if (*open != '(') break;
                int depth = 0;
                char* p = open;
                for (; *p; p++) {
                    if (*p == '(') depth++;
                    else if (*p == ')') { depth--; if (!depth) break; }
                }
                if (*p != ')') break;

                char scale[80];
                if (volume)
                    snprintf(scale, sizeof scale, " * float3(%.9g, %.9g, %.9g)",
                             1.0 / (double)w, 1.0 / (double)h, 1.0 / (double)d);
                else
                    snprintf(scale, sizeof scale, " * float2(%.9g, %.9g)",
                             1.0 / (double)w, 1.0 / (double)h);
                const u32 slen = (u32)strlen(scale);
                const u32 used = (u32)strlen(hlsl);
                if (used + slen + 1 > hlsl_size) return -1;

                memmove(p + slen, p, used - (u32)(p - hlsl) + 1);
                memcpy(p, scale, slen);
                patched++;

                /* Mark this call site done so the next strstr moves past it:
                 * the inserted text is inside the call, so an unmarked scan
                 * would find the same site forever. */
                memcpy(at, "rsx_TEX", 7);
            }
        }
        /* Restore the marker. */
        for (char* q = hlsl; (q = strstr(q, "rsx_TEX")) != NULL; )
            memcpy(q, "rsx_tex", 7);
    }
    return patched;
}

/*
 * WPOS on an antialiased surface (see the header).
 *
 * A backend that keeps a DIAGONAL_CENTERED_2 or SQUARE_*_4 target at its sample
 * resolution maps the viewport over the sample grid, so a pixel program runs
 * once per sample and SV_POSITION.x of a 960-pixel 2x1 target runs to 1920. A
 * program that addresses a screen-sized texture by WPOS then reads it at twice
 * the position: Resistance 3's material pass fetches its light and SSAO
 * buffers that way and drew its lighting shifted on the left half of the frame
 * and clamped to one edge column, full-width streaks, on the right half.
 *
 * Every sample of a pixel gets that pixel's centre, floor(pos / grid) + 0.5,
 * the half-pixel centre SV_POSITION already gives on a 1x1 grid. The line goes
 * first in main, before any read; z and w (the _rsx_inv_w source) are kept.
 * WPOS reaches the body only as the emitter's "_rsx_wpos(input.position)"
 * source (#589's window convention wraps it; _rsx_inv_w also reads
 * input.position, so match the wrapper), so a program without it stays
 * byte-identical. The grid applies first, then _rsx_wpos flips y in pixels.
 */
int rsx_fp_apply_wpos_grid(char* hlsl, u32 capacity, u32 sx, u32 sy)
{
    static const char wpos_read[] = "_rsx_wpos(input.position)";
    static const char* const entries[] = { "main(PSInput input) : SV_TARGET {\n",
                                           "main(PSInput input) {\n" };
    if (!hlsl || !capacity || !sx || !sy) return -1;
    if (sx == 1 && sy == 1) return 0;
    size_t len = 0;
    while (len < capacity && hlsl[len]) ++len;
    if (len == capacity) return -1;
    if (!strstr(hlsl, wpos_read)) return 0;
    if (strstr(hlsl, "input.position.xy = floor(")) return -1;
    char* body = NULL;
    for (size_t i = 0; i < sizeof entries / sizeof entries[0] && !body; ++i) {
        char* at = strstr(hlsl, entries[i]);
        if (at) body = at + strlen(entries[i]);
    }
    if (!body) return -1;
    char line[128];
    const int n = snprintf(line, sizeof line,
        "    input.position.xy = floor(input.position.xy / float2(%u, %u)) + 0.5;\n", sx, sy);
    if (n < 0 || (size_t)n >= sizeof line || len + (size_t)n + 1 > capacity) return -1;
    memmove(body + n, body, len - (size_t)(body - hlsl) + 1);
    memcpy(body, line, (size_t)n);
    return 1;
}

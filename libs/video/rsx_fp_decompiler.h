/*
 * ps3recomp - RSX Fragment Program (NV40 ISA) → HLSL decompiler
 *
 * Translates an RSX fragment shader (NVIDIA NV40 "nvfx" fragment program
 * encoding) into an HLSL pixel shader source string suitable for D3DCompile.
 *
 * See docs/RSX_FRAGMENT_PROGRAM.md for the instruction encoding reference
 * (sourced from Mesa/nouveau nvfx_shader.h). This module is self-contained:
 * it has no D3D12 dependency and can be built/tested standalone.
 */

#ifndef PS3RECOMP_RSX_FP_DECOMPILER_H
#define PS3RECOMP_RSX_FP_DECOMPILER_H

#include "ps3emu/ps3types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RSX_FP_BUFFERED_CONSTANTS_API 1
#define RSX_FP_MAX_INLINE_CONSTANTS 2048u

/* Runtime payload for a structurally decompiled fragment program. Values are
 * retained as host-order IEEE-754 bit patterns so signed zero, infinities,
 * NaNs, and NaN payloads survive the guest-word conversion exactly. One slot
 * is consumed per instruction that references CONST; multiple CONST operands
 * in that instruction share the slot, matching the RSX encoding. */
typedef struct rsx_fp_constant_block {
    u32 count;
    u32 values[RSX_FP_MAX_INLINE_CONSTANTS][4];
} rsx_fp_constant_block;

/* Read one fragment-program word from guest (PS3) memory: big-endian load
 * followed by a 16-bit half-word swap, yielding a host-order instruction
 * word. The decoder operates on host-order words. */
u32 rsx_fp_read_word(const u8* p);
u32 rsx_fp_sanitize_constant_word(u32 w);
extern unsigned long long g_rsx_fp_nonfinite_constants;

/* Decompile an NV40 fragment program into an HLSL pixel shader.
 *
 *   ucode     : pointer to the fragment-program bytecode in guest memory
 *               (big-endian, half-word-swapped — i.e. exactly as the RSX
 *               reads it; this function applies rsx_fp_read_word internally).
 *   max_bytes : safety bound on how far to read (program stops at PROGRAM_END
 *               or when this many bytes are consumed).
 *   out       : caller buffer for the generated HLSL (NUL-terminated).
 *   out_size  : size of `out` in bytes.
 *
 * Returns the number of instructions decoded (>=0) on success, or -1 on
 * error (null args, output overflow). The emitted entry point is
 * `float4 main(PSInput input) : SV_TARGET`, matching the backend's
 * placeholder PSInput { float4 position : SV_POSITION; float4 col : COLOR; }.
 *
 * Texture sampling and full input plumbing are partial — see the doc's
 * "Integration TODO". Unhandled opcodes emit a comment and a safe default so
 * the shader still compiles.
 *
 *   ctrl : the NV4097_SET_SHADER_CONTROL word (reg 0x1D60) for this program.
 *          Bit 0x40 (CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS) selects the
 *          fragment-output register set: clear => fp16 output (color = h0),
 *          set => fp32 output (color = r0). Pass RSX_FP_CTRL_AUTO when no
 *          control word is available (standalone tests) to fall back to the
 *          legacy "whichever of r0/h0 was written" heuristic. */
#define RSX_FP_CTRL_AUTO 0xFFFFFFFFu
int rsx_fp_decompile(const u8* ucode, u32 max_bytes, u32 ctrl, char* out, u32 out_size);

/* Apply the NV4097 fixed-function alpha test to an already-decompiled pixel
 * shader. D3D12 has no fixed-function alpha test, so the comparison is
 * emitted immediately before the shader's final color return. `func` uses
 * the CELL_GCM comparison values 0x200..0x207 and `ref` is normalized to the
 * render target's component representation. Returns 1 when a test was
 * inserted, 0 for ALWAYS, and -1 if the generated shader could not be
 * patched safely. */
int rsx_fp_apply_alpha_test(char* hlsl, u32 out_size, u32 func, float ref);

/* Decode NV4097_SET_ALPHA_REF for the active surface color format. Ordinary
 * integer render targets use the low 8 bits as UNORM8; W16Z16Y16X16 uses a
 * half float and X32/W32Z32Y32X32 use a 32-bit float. */
float rsx_fp_alpha_ref(u32 raw, u32 surface_color_format);

/* Scale texel-space (RSX_TEX_FMT_UNNORM) coordinates into HLSL's 0..1 range.
 * unnorm_mask selects the units; dim[u] gives that unit's {width, height,
 * depth}; cube units are skipped and volume_mask units (Texture3D) are divided
 * by their depth as well. Returns the number of Sample sites patched, or -1 if
 * the buffer would overflow. A no-op when unnorm_mask is 0. */
int rsx_fp_apply_unnorm_scale(char* hlsl, u32 hlsl_size, u32 unnorm_mask,
                              const u32 dim[][3], u32 cube_mask, u32 volume_mask);

/* WPOS on an antialiased surface held at its sample resolution (sx x sy
 * samples a pixel, as in guest memory). The RSX runs the program once a pixel
 * and WPOS is that pixel's window position; the host shades each sample and
 * SV_POSITION counts samples. Rewrites the program's WPOS to the centre of the
 * pixel its sample belongs to. Returns 1 when patched, 0 when there is nothing
 * to do (a 1x1 grid, or no WPOS read), or -1 without mutation when the entry
 * point is not found, the grid is already applied, or the buffer is short. */
int rsx_fp_apply_wpos_grid(char* hlsl, u32 capacity, u32 sx, u32 sy);

/* Decode NV4097_SET_ALPHA_REF for the active surface color format. Ordinary
 * integer render targets use the low 8 bits as UNORM8; W16Z16Y16X16 uses a
 * half float and X32/W32Z32Y32X32 use a 32-bit float. */
float rsx_fp_alpha_ref(u32 raw, u32 surface_color_format);

/* Same as rsx_fp_decompile, plus per-texture-unit dimensionality.
 *
 *   tex_cube_mask : bit N set => texture unit N is a CUBEMAP. Cube units are
 *                   declared `TextureCube` and sampled with the full
 *                   3-component direction (a.xyz); 2D units keep `Texture2D`
 *                   and a.xy sampling. Pass 0 for the legacy all-2D behavior
 *                   (rsx_fp_decompile forwards 0, so its output is unchanged
 *                   byte-for-byte).
 *
 * The mask must match what the backend actually binds: a cube unit needs a
 * TextureCube SRV at register tN, and a 2D unit a Texture2D SRV. See the
 * fragment lane report (scratch/a010_reports/fragment.md) for replay_main.c
 * call-site guidance. */
/* Shadow-map units for the NEXT decompile call: bit u of mask makes unit u a
 * depth-compare sample with function funcs[u] (CELL_GCM_TEXTURE_ZFUNC_*,
 * 1 LESS .. 7 ALWAYS, from TEXTURE_ADDRESS bits 28-31). The caller sets it
 * from the textures bound at draw time, keys its pipeline on it, and resets
 * it to 0 afterwards. */
/* What the last decompile saw: instructions by OPDEST precision field
 * (bits 22-23: 1 half, 2 fixed12, 3 fixed9) and with the texture-expand
 * bit (21) set. */
typedef struct { u32 instrs, prec[4], exp_tex; } rsx_fp_decompile_stats;
extern rsx_fp_decompile_stats g_rsx_fp_stats;
void rsx_fp_set_shadow_units(u32 mask, const u8* funcs);
/* Unnormalised units for the NEXT decompile call: bit u of mask means unit u's
 * texture carries RSX_TEX_FMT_UNNORM (addressed in texels) and dim[u] is its
 * {width, height, depth}, so every sample of it scales the coordinate by
 * 1/size. The depth counts only for a volume unit (rsx_fp_set_volume_units),
 * whose three coordinates are all in texels; 0 there leaves its coordinates as
 * written. Set from the textures bound at draw time, key the pipeline on it,
 * reset to 0 after. */
void rsx_fp_set_unnorm_units(u32 mask, const u32 dim[][3]);
/* Texel conversions for the NEXT decompile call, one word per unit: bits 0-3
 * convert the R, G, B, A of every sample from sRGB to linear (TEXTURE_ADDRESS
 * gamma), bits 4-7 expand them from biased unsigned to signed (UNSIGNED_REMAP
 * BIASED), bit 8 says the format's channels are 16-bit. NULL clears. Set from
 * the textures bound at draw time, key the pipeline on it, reset after. */
void rsx_fp_set_texel_ops(const u32* ops);
/* For the NEXT decompile call: clamp the first colour export's alpha to
 * [0, 1] (a per-title correction the engine applies by program; see
 * RSX_FP_SAT_ALPHA in rsx_draw_engine.c). Reset to 0 after. */
void rsx_fp_set_saturate_alpha(int on);
/* Volume units for the NEXT decompile call: bit u of mask means unit u is
 * bound to a 3D texture (SET_TEXTURE_FORMAT dimension 3), so it is declared
 * Texture3D on its own t-register and sampled with three coordinates (TXP
 * divides all three by w), as a cube unit is. Only for a backend that binds
 * 3D textures; key the pipeline on it, reset to 0 after. */
void rsx_fp_set_volume_units(u32 mask);
int rsx_fp_decompile_ex(const u8* ucode, u32 max_bytes, u32 ctrl,
                        u32 tex_cube_mask, char* out, u32 out_size);

/* Buffered-constant variant of rsx_fp_decompile_ex. Inline CONST payloads are
 * represented as fp_constants[N] in a b1 PSConstants cbuffer rather than
 * printed as HLSL literals. `out_constant_count` receives the exact slot
 * count and may be NULL. */
int rsx_fp_decompile_buffered_ex(
    const u8* ucode, u32 max_bytes, u32 ctrl, u32 tex_cube_mask,
    char* out, u32 out_size, u32* out_constant_count);

/* Extract the exact runtime inline-CONST payload. Returns the slot count on
 * success or -1 for an unterminated/truncated/oversized program. Only the
 * first `count` slots are written; the rest of `values` is left as it was. */
int rsx_fp_collect_constants(
    const u8* ucode, u32 max_bytes, rsx_fp_constant_block* out);
/* rsx_fp_collect_constants plus, in the same pass, a key for the program's
 * structure (instruction words without the constant slots) for a pipeline
 * cache -- not rsx_fp_structural_hash's values -- and, when `tex` is given,
 * the texture units it samples as rsx_fp_texture_mask counts them (~0u for a
 * program with a branch, which that function walks differently). Returns the
 * constant count or -1 where rsx_fp_collect_constants would. */
int rsx_fp_scan(const u8* ucode, u32 max_bytes, rsx_fp_constant_block* out, u64* key, u32* tex);

/* A program seen before, by its instruction words: what rsx_fp_program_size
 * and rsx_fp_scan say about it, kept. */
typedef struct rsx_fp_program {
    u64 key;              /* rsx_fp_scan's                                    */
    u32 size, count;      /* rsx_fp_program_size's; its inline constants      */
    u32 tex;              /* rsx_fp_scan's mask, ~0u for one with a branch    */
    u32 rgb;              /* rsx_fp_texture_rgb_mask                          */
    u32 id;               /* 1, 2, 3... in the order first seen               */
    struct rsx_fp_program* next;
    const u64* want;      /* size / 8 words: the instructions, 0 in a constant */
    const u64* mask;      /* all ones for an instruction, 0 in a constant      */
    const u16* const_at;  /* each constant's 16-byte slot                      */
} rsx_fp_program;

/* The program at `ucode`, with its inline constants collected into `out` as
 * rsx_fp_scan collects them. A title keeps its programs in memory and patches
 * the constants in place, or copies a program into a ring for every draw, so
 * neither the address nor the bytes as a whole say which program this is: a
 * likely one is guessed (the last draw's, the last one at this address
 * `where`, one that begins the same way) and every instruction word is then
 * compared, so a program rewritten in any way is never taken for the old one.
 * An unknown program is scanned and kept. NULL for one this does not take (no
 * end, not aligned to 64 bytes as the RSX wants, or the table is full): the
 * caller scans it. One thread at a time. */
const rsx_fp_program* rsx_fp_program_known(const u8* ucode, u32 max_bytes, u64 where,
                                           rsx_fp_constant_block* out);
/* Drop every program kept. */
void rsx_fp_programs_forget(void);

/* Canonical structural fragment-program hash. Instruction bytes and their
 * order are hashed; inline CONST payload bytes are skipped. Returns zero for
 * malformed input. */
u64 rsx_fp_structural_hash(const u8* ucode, u32 max_bytes, u64 seed);

/* Hash the exact legacy HLSL literal spellings (%g) for a program while also
 * retaining structural identity. This is intended for aggregate diagnostics;
 * PSO identity should use rsx_fp_structural_hash in buffered mode. */
u64 rsx_fp_literal_source_hash(
    const u8* ucode, u32 max_bytes, u64 seed);

/* Buffered-alpha counterpart to rsx_fp_apply_alpha_test. It emits the compare
 * against fp_alpha.x from PSConstants instead of embedding a numeric value. */
int rsx_fp_apply_alpha_test_buffered(
    char* hlsl, u32 out_size, u32 func);

/* The depth-bounds test (NV4097_SET_DEPTH_BOUNDS_TEST_ENABLE 0x0380, MIN
 * 0x0384, MAX 0x0388) for a host API without one: the program first reads
 * the depth STORED at its pixel from a float copy of the depth buffer bound
 * on texture unit `unit` (one the program does not sample, declared
 * Texture2D), and discards the fragment when it lies outside
 * [fp_dbounds.x, fp_dbounds.y]. Adds `float4 fp_dbounds;` to PSConstants
 * after fp_alpha, so the caller passes one more float4 there. For the
 * buffered decompilers' HLSL, applied after the other wrappers. Returns 1,
 * or -1 without mutation for an unexpected form, a cube or volume unit, a
 * second application or insufficient capacity. */
int rsx_fp_apply_depth_bounds(char* hlsl, u32 capacity, u32 unit);

/* Plan one 256-byte-aligned allocation in a fence-retired PS constant ring.
 * Returns 1 when it fits, 0 when the caller must submit/wait/reset first, and
 * -1 when one allocation can never fit. */
int rsx_fp_constant_ring_plan(
    u32 used, u32 capacity, u32 data_bytes,
    u32* out_offset, u32* out_allocation_bytes);

/* Plan one already-aligned fixed-size vertex-constant block.  The caller must
 * fence and retry from offset zero when this returns 0; silently dropping the
 * draw would leave a multi-buffered display surface on an older generation. */
int rsx_vertex_constant_ring_plan(
    u32 used, u32 capacity, u32 block_bytes, u32* out_offset);

/* Return the mnemonic for an NV40 fragment opcode (or "?" if unknown).
 * Useful for disassembly/logging. */
const char* rsx_fp_opcode_name(u32 opcode);

/* Total byte length of the fragment program at `ucode` (including inline
 * CONST slots), up to and including the PROGRAM_END instruction, bounded by
 * `max_bytes`. Returns 0 if no terminator is found within the bound. Shared
 * walk logic so callers (e.g. a shader cache hashing the bytecode) agree with
 * the decompiler on where a program ends. */
u32 rsx_fp_program_size(const u8* ucode, u32 max_bytes);

#ifdef __cplusplus
}
#endif

/* Kept from this tree (see the .c) -- used by rsx_d3d12_backend.c. */
int rsx_fp_extract_consts(const u8* ucode, u32 max_bytes, float* out, int max_out);
u32 rsx_fp_code_hash(const u8* ucode, u32 max_bytes);
/* The texture units a program samples (TEX, TXP, TXD, TXL, TXB, TEXBEM,
 * TXPBEM), as a bit mask; 0xFFFF if the program does not parse. */
u32 rsx_fp_texture_mask(const u8* ucode, u32 max_bytes);
/* The units of which it may use more than the sample's fourth component: a
 * fetch that writes only a register's w can have taken nothing else from the
 * texture. Every unit for a program with a branch or one that does not parse. */
u32 rsx_fp_texture_rgb_mask(const u8* ucode, u32 max_bytes);
#endif /* PS3RECOMP_RSX_FP_DECOMPILER_H */

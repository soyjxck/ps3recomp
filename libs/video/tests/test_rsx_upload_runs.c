/* The dispatcher's bulk entries against its one method at a time
 * (rsx_dispatch.c).
 *
 * rsx_dispatch_upload_run on random runs inside the two upload windows must
 * leave the register file, the program, the constants and the canvas mark as
 * rsx_dispatch_method on each word does, and move const_gen / vp_gen whenever
 * a word of theirs changed; load pointers past the end (and those that wrap)
 * included. rsx_dispatch_is_store must say yes only for a method whose write
 * is the store and nothing else.
 *
 * gcc -std=gnu17 -I include -I libs/video
 *   libs/video/tests/test_rsx_upload_runs.c libs/video/rsx_dispatch.c
 *   -o /tmp/test_rsx_upload_runs
 */
#include "rsx_dispatch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint32_t g_rsx_engine_frame;

static u32 rnd_s = 2463534242u;
static u32 rnd(void) { rnd_s ^= rnd_s << 13; rnd_s ^= rnd_s >> 17; rnd_s ^= rnd_s << 5; return rnd_s; }
static u32 rn(u32 n) { return rnd() % n; }

static unsigned s_calls;
static void c_mask(void* u, const rsx_dispatch* r, u32 a) { (void)u; (void)r; (void)a; s_calls++; }
static void c_end(void* u, const rsx_dispatch* r) { (void)u; (void)r; s_calls++; }
static void c_two(void* u, const rsx_dispatch* r, u32 a, u32 b) { (void)u; (void)r; (void)a; (void)b; s_calls++; }
static void c_inl(void* u, const rsx_dispatch* r, const u8* d, u32 n) { (void)u; (void)r; (void)d; (void)n; s_calls++; }

int main(void)
{
    static rsx_dispatch a, b;
    rsx_dispatch_sink sink;
    memset(&sink, 0, sizeof sink);
    sink.clear = c_mask; sink.begin = c_mask; sink.flip = c_mask; sink.end = c_end;
    sink.draw_arrays = c_two; sink.draw_index_array = c_two; sink.inline_array = c_inl;
    int fails = 0;

    rsx_dispatch_init(&a, &sink);
    for (u32 i = 0; i < RSX_DSP_NUM_REGS; i++) a.regs[i] = 0xA5A50000u + i;
    u32 stores = 0;
    for (u32 m = 0; m < 0x10000u && !fails; m += 4u) {
        const int store = rsx_dispatch_is_store(m);
        if (!store) continue;
        stores++;
        b = a;
        s_calls = 0;
        rsx_dispatch_method(&b, m, 0x3F812345u);
        b.regs[m >> 2] = a.regs[m >> 2];
        if (s_calls || memcmp(&a, &b, sizeof a)) { printf("FAIL: method 0x%04X is more than a store\n", m); fails++; }
    }
    if (stores < 1500u) { printf("FAIL: only %u methods are plain stores\n", stores); fails++; }

    unsigned same = 0, moved = 0;
    for (u32 mark = 0; mark < 2 && !fails; mark++) {
        g_rsx_canvas_mark = mark ? 0x7F7F0001u : 0u;
        rsx_dispatch_init(&a, &sink);
        rsx_dispatch_init(&b, &sink);
        for (u32 t = 0; t < 400000u && !fails; t++) {
            const int prog = (int)rn(2);
            const u32 word = rn(4) ? rn(8) * 4u : rn(32);
            const u32 count = 1u + rn(32u - word);
            const u32 method = (prog ? 0x0B80u : 0x1F00u) + word * 4u;
            const u32 load = prog ? 0x1E9Cu : 0x1EFCu;
            if (rn(3)) {
                u32 to = rn(40);
                switch (rn(12)) {
                case 0: to = 500u + rn(60); break;
                case 1: to = 0xFFFFFFFFu - rn(10); break;
                case 2: to = 0x3FFFFFFFu + rn(3); break;
                default: break;
                }
                rsx_dispatch_method(&a, load, to);
                rsx_dispatch_method(&b, load, to);
            }
            u8 be[32 * 4];
            for (u32 i = 0; i < count; i++) {
                const u32 v = rn(40) == 0 && mark ? g_rsx_canvas_mark : rn(3);   /* few values, so many are there already */
                be[i * 4] = (u8)(v >> 24); be[i * 4 + 1] = (u8)(v >> 16); be[i * 4 + 2] = (u8)(v >> 8); be[i * 4 + 3] = (u8)v;
            }
            static u32 vp0[RSX_DSP_VP_WORDS], c0[RSX_DSP_NUM_CONSTANTS][4];
            memcpy(vp0, b.vp, sizeof vp0); memcpy(c0, b.constants, sizeof c0);
            const u32 cg = b.const_gen, vg = b.vp_gen;
            for (u32 i = 0; i < count; i++)
                rsx_dispatch_method(&a, method + i * 4u, ((u32)be[i * 4] << 24) | ((u32)be[i * 4 + 1] << 16) |
                                                             ((u32)be[i * 4 + 2] << 8) | be[i * 4 + 3]);
            if (!rsx_dispatch_upload_run(&b, method, count, be)) { printf("FAIL: run 0x%04X x %u not taken\n", method, count); fails++; break; }
            const int cch = memcmp(c0, b.constants, sizeof c0) != 0, vch = memcmp(vp0, b.vp, sizeof vp0) != 0;
            if ((cch && b.const_gen == cg) || (vch && b.vp_gen == vg)) { printf("FAIL: a change the generation does not show\n"); fails++; }
            if (b.const_gen == cg && b.vp_gen == vg) same++; else moved++;
            const u32 acg = a.const_gen, avg = a.vp_gen;
            a.const_gen = b.const_gen; a.vp_gen = b.vp_gen;
            if (memcmp(&a, &b, sizeof a)) { printf("FAIL: run 0x%04X x %u leaves another state\n", method, count); fails++; }
            a.const_gen = acg; a.vp_gen = avg;
        }
    }
    printf("%s: %u plain methods; %u runs changed nothing, %u did\n", fails ? "FAIL" : "PASS", stores, same, moved);
    return fails != 0;
}

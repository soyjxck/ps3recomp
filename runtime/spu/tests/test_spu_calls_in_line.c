/* The runtime calls lifted code makes in line (spu_context.h, SPU_CALLS_IN_LINE)
 * do what the runtime's own do. This file is compiled twice, once with and once
 * without them, and linked with the runtime's functions; both programs print a
 * hash of the context after every round of the same random steps, and
 * tools/test_spu_calls_in_line.py compares the two. */
#include "spu_context.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
u128 spu_rdch(spu_context* ctx, uint32_t channel);          /* as a lifted program's header declares them */
void spu_wrch(spu_context* ctx, uint32_t channel, u128 value);
void spu_register_function(uint32_t addr, void (*fn)(spu_context*));
void spu_begin_image(int image_id);
int  spu_run_with_halt(void (*entry)(spu_context*), spu_context* ctx);

static uint8_t guest[1u << 20];
uint8_t* vm_base = guest;
uint32_t ppu_vm_size;
unsigned long long ps3_ms_now(void) { return 1000; }

static uint32_t rng = 2463534242u;
static uint32_t rnd(uint32_t n) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng % n; }
static u128 word(uint32_t v) { u128 q; memset(&q, 0xA5, sizeof q); q._u32[0] = v; return q; }

static void entered(spu_context* ctx, uint32_t n) { ctx->gpr[20]._u32[n & 3]++; }

static void leaf(spu_context* ctx);
static void tail(spu_context* ctx) { entered(ctx, 1); ctx->pc = ctx->gpr[0]._u32[0]; }               /* comes home by a host return */
static void tail2(spu_context* ctx) { entered(ctx, 2); ctx->pc = 0x3100; SPU_DIRECT(ctx, 0x3100, tail); }
static void by_branch(spu_context* ctx)                       /* returns through a register: a pending indirect branch to the return point */
{
    entered(ctx, 3);
    ctx->pc = ctx->gpr[0]._u32[0];
    g_spu_trampoline_fn = spu_indirect_branch;
}
static void call(spu_context* ctx, uint32_t ret, void (*fn)(spu_context*))
{
    /* the bracket the lifter writes round a call */
    ctx->gpr[0] = word(ret);
    { int32_t _si = (int32_t)ctx->image_id;
      ctx->host_depth++; fn(ctx); spu_drain_call(ctx, ret); ctx->host_depth--; spu_img_restore(ctx, _si); }
}
static void leaf(spu_context* ctx)
{
    const uint32_t link = ctx->gpr[0]._u32[0];
    entered(ctx, 0);
    if (!(ctx->gpr[3]._u32[0] % 5)) ctx->image_id = 8;            /* code adopted inside the call */
    if (!(ctx->gpr[3]._u32[0] % 11)) ctx->module_img_a00 = ctx->module_img_a00 ? 0 : 9;
    ctx->gpr[3]._u32[0] = ctx->gpr[3]._u32[0] * 1103515245u + 12345u;
    if (ctx->host_depth < 6 && (ctx->gpr[3]._u32[0] & 0x30000) == 0x30000) call(ctx, 0x3204, leaf);
    ctx->gpr[0] = word(link);
    switch ((ctx->gpr[3]._u32[0] >> 8) & 7) {
    case 0: ctx->pc = 0x3100; SPU_DIRECT(ctx, 0x3100, tail);      /* tail call, then the return */
    case 1: ctx->pc = 0x3110; g_spu_trampoline_fn = tail2; return;
    case 2: by_branch(ctx); return;
    default: SPU_RET(ctx);
    }
}
static void entry(spu_context* ctx)
{
    for (uint32_t i = 0; i < 40; i++) {
        const uint32_t v = rnd(0x10000), lsa = rnd(0x3000) << 4, ea = 0x10000 + (rnd(0xE000) << 4);
        spu_wrch(ctx, MFC_LSA, word(lsa));
        spu_wrch(ctx, MFC_EAH, word(0));
        spu_wrch(ctx, MFC_EAL, word(ea));
        spu_wrch(ctx, MFC_Size, word(16 * (1 + rnd(16))));
        spu_wrch(ctx, MFC_TagID, word(rnd(64)));
        spu_wrch(ctx, MFC_Cmd, word(v & 1 ? MFC_GET_CMD : MFC_PUT_CMD));
        spu_wrch(ctx, MFC_WrTagMask, word(rnd(0x7FFFFFFF)));
        spu_wrch(ctx, MFC_WrTagUpdate, word(2));
        ctx->gpr[10] = spu_rdch(ctx, MFC_RdTagStat);
        const uint32_t atomic = rnd(3) ? MFC_GETLLAR_CMD : MFC_PUTLLC_CMD;
        spu_wrch(ctx, MFC_LSA, word(0x4000));
        spu_wrch(ctx, MFC_EAL, word(0x20000));
        spu_wrch(ctx, MFC_Cmd, word(atomic));
        ctx->gpr[11] = spu_rdch(ctx, MFC_RdAtomicStat);
        uint32_t ch = MFC_RdTagMask;                                 /* a channel that is no constant */
        if (rnd(2)) ch = MFC_RdTagStat;
        __asm__ volatile("" : "+r"(ch));
        ctx->gpr[12] = spu_rdch(ctx, ch);
        uint32_t wch = rnd(2) ? MFC_TagID : SPU_WrEventMask;
        __asm__ volatile("" : "+r"(wch));
        spu_wrch(ctx, wch, word(v));
        ctx->gpr[3] = word(v);
        call(ctx, 0x3008, leaf);
        call(ctx, 0x300C, (v & 6) == 0 ? by_branch : leaf);
    }
    ctx->stop_code = 0x100;
}
static uint64_t mix(uint64_t h, const void* p, size_t n)
{
    for (const uint8_t* b = p; n; n--, b++) h = (h ^ *b) * 0x100000001B3ull;
    return h;
}
int main(void)
{
    extern uint8_t g_vm_page_bitmap[65536 / 8];
    memset(g_vm_page_bitmap, 0xFF, sizeof g_vm_page_bitmap);
    for (uint32_t i = 0; i < sizeof guest; i++) guest[i] = (uint8_t)rnd(256);
    spu_context* ctx = calloc(1, sizeof *ctx);
    spu_context_init(ctx, 0);
    ctx->image_id = 7;
    for (int round = 0; round < 400; round++) {
        memset(ctx->gpr, 0, sizeof ctx->gpr);
        ctx->image_id = 7;
        ctx->pc = 0x3000;
        const int halted = spu_run_with_halt(entry, ctx);
        uint64_t h = mix(0xCBF29CE484222325ull, ctx->gpr, sizeof ctx->gpr);
        h = mix(h, ctx->ls, SPU_LS_SIZE);
        h = mix(h, guest, sizeof guest);
        const uint32_t s[] = { ctx->pc & SPU_LS_MASK, ctx->host_depth, (uint32_t)ctx->image_id, (uint32_t)ctx->module_img_a00,
                               ctx->mfc_lsa, ctx->mfc_eal, ctx->mfc_size, ctx->mfc_tag, ctx->mfc_tag_mask, ctx->mfc_tag_status,
                               ctx->atomic_stat, ctx->event_mask, ctx->drain_ret_pc, (uint32_t)halted, ctx->stop_code,
                               g_spu_trampoline_fn != 0 };
        printf("%d %016llX %u %u %u\n", round, (unsigned long long)mix(h, s, sizeof s), ctx->gpr[20]._u32[1],
               ctx->gpr[20]._u32[2], ctx->gpr[20]._u32[3]);
    }
    return 0;
}

void ps3_ww_report_inline(uint32_t a, uint64_t v, int w)
{
    (void)a; (void)v; (void)w;
}
uint32_t g_ww_lo = 0xFFFFFFFFu, g_ww_hi = 0;
int      g_resv_store_active = 0;
uint32_t g_barrier_sync_watch = 0;

void (*g_spurs_kernel_hook)(uint32_t) = 0;
uint32_t g_ydkj_spurs_ctx_ea = 0;
uint32_t g_ydkj_real_spurs_ea = 0;
uint32_t g_ydkj_real_taskset_ea = 0;
uint32_t g_ydkj_real_taskid = 0;
void spurs_ef_set_from_spu(uint32_t ea, uint16_t bits) { (void)ea; (void)bits; }
void ydkj_wake_all_event_flags(void)                   { }
void spurs_pm_build_context(spu_context* c, uint32_t a, uint32_t b, uint32_t d)
{
    (void)c; (void)a; (void)b; (void)d;
}

/* Loader diagnostics and worker publication are outside this fixture. */
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
void spu_thread_publish_ctx(uint32_t tid, void* ctx) { (void)tid; (void)ctx; }

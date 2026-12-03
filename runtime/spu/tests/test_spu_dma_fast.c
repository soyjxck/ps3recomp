/* The short path of plain transfers (spu_dma.h, g_spu_mfc_fast) against the
 * full one. A run issues random commands, good and bad ones, through spu_wrch
 * and prints after each a hash of everything they can change: the local store
 * and the memory, the tags, the stalled lists, the reservations and events of
 * two other SPUs, the resident code, the PUT hook's calls. A run on either path
 * has to print the same.
 *
 *   ./fixture trace <0 full | 1 short> <commands>
 *   ./fixture race    PUTs against another thread's GETLLAR/PUTLLC
 *   ./fixture bench   ns a transfer on either path
 *
 * tools/test_spu_dma_fast.py compares the two runs. */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#define MEM (4u << 20)
static uint8_t* guest;
uint8_t* vm_base;
uint32_t ppu_vm_size;
#include "../spu_channels.c"

unsigned long long ps3_ms_now(void) { return 1000; }   /* the watchdog's clock stands still */

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(uint32_t n)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return (uint32_t)((rng >> 11) % n);
}

static spu_context *spu, *peer[2];
static uint32_t hooks, hook_sum;
static void put_hook(uint32_t ea, uint32_t size) { hooks++; hook_sum = hook_sum * 31u + ea + size; }

static void wr(spu_context* c, uint32_t ch, uint32_t v)
{
    u128 q; memset(&q, 0, sizeof q); q._u32[0] = v;
    spu_wrch(c, ch, q);
}
static void command(spu_context* c, uint32_t lsa, uint32_t ea, uint32_t size, uint32_t tag, uint32_t cmd)
{
    wr(c, MFC_LSA, lsa); wr(c, MFC_EAH, 0); wr(c, MFC_EAL, ea); wr(c, MFC_Size, size); wr(c, MFC_TagID, tag);
    wr(c, MFC_Cmd, cmd);
}
static uint32_t status(spu_context* c, uint32_t mask)
{
    wr(c, MFC_WrTagMask, mask); wr(c, MFC_WrTagUpdate, 2);
    return spu_rdch(c, MFC_RdTagStat)._u32[0];
}

static uint64_t mix(uint64_t h, const void* p, size_t n)
{
    const uint8_t* b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t v; memcpy(&v, b, 8); h = (h ^ v) * 0x100000001B3ull; h ^= h >> 29; }
    for (; n; n--, b++) h = (h ^ *b) * 0x100000001B3ull;
    return h;
}
static uint64_t state(int whole, uint32_t st)
{
    uint64_t h = 0xCBF29CE484222325ull;
    if (whole) { h = mix(h, spu->ls, SPU_LS_SIZE); h = mix(h, guest, MEM); }
    h = mix(h, &st, 4);
    h = mix(h, &spu->list_stall_mask, 4);
    h = mix(h, &spu->list_stall_stat, 4);
    h = mix(h, &spu->event_status, 4);
    h = mix(h, &spu->resident_ovl, sizeof spu->resident_ovl);
    h = mix(h, spu->resident_code, sizeof spu->resident_code);
    h = mix(h, &spu->dma_rep_n, 4);
    h = mix(h, &hooks, 4);
    h = mix(h, &hook_sum, 4);
    for (int p = 0; p < 2; p++) {
        h = mix(h, &peer[p]->resv_valid, sizeof peer[p]->resv_valid);
        h = mix(h, &peer[p]->event_status, 4);
        h = mix(h, &peer[p]->atomic_stat, 4);
    }
    return mix(h, &mfc_for(spu)->tag_completed, 4);
}

static uint32_t pick_size(void)
{
    static const uint32_t s[] = { 0, 1, 2, 3, 4, 8, 12, 16, 32, 48, 64, 80, 112, 128, 144, 256, 496, 512, 528, 1024, 2048,
                                  4096, 8192, 16368, 16384, 16400, 20, 100, 0x8000 };
    return rnd(3) ? (rnd(64) + 1) * 16 : s[rnd(sizeof s / sizeof s[0])];
}
static uint32_t pick_ea(uint32_t lsa)
{
    uint32_t ea = 0x10000 + rnd(MEM - 0x10000 - 0x8000);
    if (rnd(40)) ea = (ea & ~15u) | (lsa & 15u);          /* sharing the 16-byte alignment, mostly */
    if (!rnd(60)) ea = rnd(0x10000);                      /* the null page */
    if (!rnd(200)) ea = 0xF0000000u + rnd(0x600000);      /* the SPU threads' window */
    if (!rnd(200)) ea = 0xFFFFFF80u + rnd(128);           /* past the end */
    if (!rnd(200)) ea = 0x40003000u - 64 + rnd(0x2080);   /* the [POISON-DMA] report's range */
    if (!rnd(8)) ea = 0x20000 + rnd(64) * 128 + (lsa & 15u);   /* where the reserved lines are */
    return ea;
}

static const uint8_t sig[16] = { 0xA1, 0xB2, 0xC3, 0xD4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };

static int trace(int fast, long n)
{
    g_spu_mfc_fast = fast;
    for (uint32_t i = 0; i < MEM; i++) guest[i] = (uint8_t)rnd(256);
    for (uint32_t i = 0; i < SPU_LS_SIZE; i++) spu->ls[i] = (uint8_t)rnd(256);
    spu_overlay_register_source(0x30000, 601);
    spu_overlay_register_region(0x34000, 0x400, 602);
    spu_overlay_register_sig(sig, 603);
    g_spu_put_hook = put_hook;

    uint32_t last[5] = { 0 };
    for (long i = 0; i < n; i++) {
        const uint32_t what = rnd(100);
        uint32_t lsa = rnd(SPU_LS_SIZE), size = pick_size(), tag = rnd(32);
        if (rnd(30)) lsa &= ~15u;
        if (!rnd(300)) lsa = SPU_LS_SIZE - 16 * (1 + rnd(4));   /* runs off the end of the store */
        if (!rnd(500)) lsa |= 0x40000u * (1 + rnd(3));          /* bits above the store */
        uint32_t ea = pick_ea(lsa);
        uint32_t cmd = (rnd(2) ? MFC_GET_CMD : MFC_PUT_CMD) + rnd(3);
        if (!rnd(400)) cmd |= 0x01020000u;                      /* class ids */
        if (what == 0) { ea = 0x30000; size = 64; cmd = MFC_GET_CMD; lsa = 0x3000; }
        if (what == 1) { ea = 0x34000; size = 1024; cmd = MFC_GET_CMD; lsa = 0x8000; }
        if (what == 2) {                                        /* content that matches the signature */
            memcpy(guest + 0x38000, sig, 16);
            ea = 0x38000; size = 512 - 16 * rnd(2); cmd = MFC_GET_CMD; lsa = 0xC000;
        }
        if (what == 3) { cmd = MFC_GET_CMD; lsa = 0x8000 + rnd(0x40) * 16; size = 16; ea &= ~15u; }   /* over resident code */
        if (what == 4) {
            cmd = MFC_SDCRZ_CMD; size = 128 * (1 + rnd(4)); ea &= ~127u;
            if (ea >= MEM - 0x1000 || ea < 0x10000) ea = 0x40000;
        }
        if (what == 5) cmd = rnd(2) ? MFC_BARRIER_CMD : MFC_SYNC_CMD;
        if (what == 6) cmd = rnd(0x60);                          /* opcodes nobody uses, and the plain ones */
        if (what >= 7 && what < 20) {                            /* a list, some of it stalling */
            const uint32_t el = 0x1000 + rnd(16) * 8, cnt = 1 + rnd(12);
            for (uint32_t k = 0; k < cnt; k++) {
                uint32_t es = rnd(6) ? (rnd(20) + 1) * 16 : (1u << rnd(4));
                uint32_t eea = 0x10000 + (rnd(MEM - 0x20000) & ~15u);
                if (es < 16) eea += rnd(16 / es) * es;
                if (!rnd(40)) es = 0;
                if (!rnd(30)) es |= 0x80000000u;
                if (!rnd(10)) eea = 0x20000 + rnd(64) * 128;
                spu_ls_write32(spu, el + k * 8, es);
                spu_ls_write32(spu, el + k * 8 + 4, eea);
            }
            ea = el; size = cnt * 8; lsa = 0x10000 + rnd(0x8000);
            cmd = (rnd(2) ? MFC_GETL_CMD : MFC_PUTL_CMD) + rnd(3);
        }
        int many = 1;
        if (what >= 20 && what < 24 && i) {                      /* the same again, now and then past the watchdog's limit */
            lsa = last[0]; ea = last[1]; size = last[2]; tag = last[3]; cmd = last[4];
            if (what == 23 && !rnd(40)) many = 300;
        }
        last[0] = lsa; last[1] = ea; last[2] = size; last[3] = tag; last[4] = cmd;
        spu_context* p = peer[rnd(2)];
        const uint32_t line = 0x20000 + rnd(64) * 128;
        const uint32_t tagmask = rnd(2) ? 1u << tag : rnd(0x7FFFFFFF);
        const int ack = !rnd(3);
        if (what >= 24 && what < 40) command(p, 0x4000, line, 128, 0, MFC_GETLLAR_CMD);
        for (int k = 0; k < many; k++) command(spu, lsa, ea, size, tag, cmd);
        const uint32_t st = status(spu, tagmask);
        if (what == 40) command(p, 0x4000, line, 128, 0, MFC_PUTLLC_CMD);
        if (ack && spu->list_stall_mask) {
            const uint32_t t = (uint32_t)__builtin_ctz(spu->list_stall_mask);
            spu_rdch(spu, MFC_RdListStallStat);
            wr(spu, MFC_WrListStallAck, t);
            wr(spu, SPU_WrEventAck, 2);
        }
        printf("%ld %u %08X %08X %X %u %016llX\n", i, what, lsa, ea, size, cmd,
               (unsigned long long)state((i & 15) == 0 || i + 1 == n, st));
    }
    return 0;
}

/* Two SPUs on one line: one bumps a counter in it with GETLLAR/PUTLLC, the
 * other PUTs other words of the line. Whatever the PUT's path, no counter step
 * may be lost and no PUT undone. */
enum { STEPS = 100000 };
static volatile int race_stop;
static void* race_putter(void* arg)
{
    spu_context* c = arg;
    for (uint32_t k = 1; !race_stop; k++) {
        spu_ls_write32(c, 0x1000 + 64, k);
        spu_ls_write32(c, 0x1000 + 68, k);
        command(c, 0x1000 + 64, 0x20000 + 64, 8, 1, MFC_PUT_CMD);
        uint32_t back;
        memcpy(&back, vm_base + 0x20000 + 64, 4);
        if (__builtin_bswap32(back) != k) { printf("FAIL: a PUT was undone\n"); exit(1); }
    }
    return NULL;
}
static int race(void)
{
    spu_context *a = spu, *b = peer[0];
    g_spu_mfc_fast = 1;
    command(a, 0x2000, 0x20000, 128, 0, MFC_GETLLAR_CMD);
    pthread_t t;
    pthread_create(&t, NULL, race_putter, b);
    long fails = 0;
    for (uint32_t s = 0; s < STEPS; s++) {
        for (;;) {
            command(a, 0x2000, 0x20000, 128, 0, MFC_GETLLAR_CMD);
            const uint32_t v = spu_ls_read32(a, 0x2000);
            if (v != s) { printf("FAIL: step %u read as %u\n", s, v); exit(1); }
            spu_ls_write32(a, 0x2000, s + 1);
            command(a, 0x2000, 0x20000, 128, 0, MFC_PUTLLC_CMD);
            if (spu_rdch(a, MFC_RdAtomicStat)._u32[0] == 0) break;
            fails++;
        }
    }
    race_stop = 1;
    pthread_join(t, NULL);
    printf("PASS: %d steps beside PUTs to the same line, %ld taken away\n", STEPS, fails);
    return 0;
}

static double ns(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}
static int bench(void)
{
    enum { N = 2000000 };
    static const uint32_t sizes[] = { 4, 16, 64, 128, 512, 4096 };
    command(peer[0], 0x4000, 0x200000, 128, 0, MFC_GETLLAR_CMD);   /* arms the bitmap */
    for (unsigned k = 0; k < sizeof sizes / sizeof sizes[0]; k++)
        for (int put = 0; put < 2; put++) {
            double t[2];
            for (int f = 0; f < 2; f++) {
                g_spu_mfc_fast = f;
                const double t0 = ns();
                for (uint32_t i = 0; i < N; i++) {
                    command(spu, 0x8000, 0x40000 + (i & 63) * 0x1000, sizes[k], 3, put ? MFC_PUT_CMD : MFC_GET_CMD);
                    status(spu, 8);
                }
                t[f] = (ns() - t0) / N;
            }
            printf("%s %5u bytes, with its channel writes and tag wait: %6.1f ns full, %6.1f ns short\n",
                   put ? "PUT" : "GET", sizes[k], t[0], t[1]);
        }
    for (int f = 0; f < 2; f++) {
        g_spu_mfc_fast = f;
        for (uint32_t i = 0; i < 16; i++) { spu_ls_write32(spu, 0x1000 + i * 8, 64); spu_ls_write32(spu, 0x1004 + i * 8, 0x50000 + i * 0x400); }
        const double t0 = ns();
        for (uint32_t i = 0; i < N / 8; i++) command(spu, 0x8000 + (i & 1) * 0x1000, 0x1000, 128, 3, MFC_GETL_CMD);
        printf("GETL of 16 x 64 bytes, %s path: %.1f ns\n", f ? "short" : "full", (ns() - t0) / (N / 8));
    }
    double t0 = ns();
    for (uint32_t i = 0; i < N; i++) {
        command(spu, 0x2000, 0x20000 + (i & 1) * 128, 128, 0, MFC_GETLLAR_CMD);
        command(spu, 0x2000, 0x20000 + (i & 1) * 128, 128, 0, MFC_PUTLLC_CMD);
    }
    printf("GETLLAR + PUTLLC alone: %.1f ns\n", (ns() - t0) / N);
    return 0;
}

int main(int argc, char** argv)
{
    guest = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (guest == MAP_FAILED) { puts("SKIP: no address space"); return 0; }
    vm_base = guest;
    extern uint8_t g_vm_page_bitmap[65536 / 8];
    memset(g_vm_page_bitmap, 0xFF, sizeof g_vm_page_bitmap);
    spu = calloc(1, sizeof *spu);
    spu_context_init(spu, 0);
    spu->image_id = 14;
    for (int p = 0; p < 2; p++) {
        peer[p] = calloc(1, sizeof *peer[p]);
        spu_context_init(peer[p], 1 + (uint32_t)p);
        peer[p]->image_id = 15;
    }
    if (argc > 3 && !strcmp(argv[1], "trace")) return trace(atoi(argv[2]), atol(argv[3]));
    if (argc > 1 && !strcmp(argv[1], "race")) return race();
    if (argc > 1 && !strcmp(argv[1], "bench")) return bench();
    return 2;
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

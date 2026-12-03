/* An SPU that polls a line with GETLLAR sleeps after a while, and has to see a
 * write soon after it lands whoever makes it: a PPU-side store (under the
 * lock-line lock, then spu_coh_notify_write), a peer SPU's PUT, its PUTLLC, its
 * PUTLLUC. Every value has to arrive, in order; the answer times are printed.
 *
 * tools/test_spu_llar_wake.py builds and runs it. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static uint8_t guest[1u << 20];
uint8_t* vm_base = guest;
uint32_t ppu_vm_size;
#include "../spu_channels.c"
unsigned long long ps3_ms_now(void) { return 1000; }

enum { LINE = 0x20000 };
static spu_context poller, writer;
static uint32_t seen;
static uint64_t t_seen;

static uint64_t now_ns(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void wr(spu_context* c, uint32_t ch, uint32_t v)
{
    u128 q; memset(&q, 0, sizeof q); q._u32[0] = v;
    spu_wrch(c, ch, q);
}
static void command(spu_context* c, uint32_t lsa, uint32_t ea, uint32_t size, uint32_t cmd)
{
    wr(c, MFC_LSA, lsa); wr(c, MFC_EAH, 0); wr(c, MFC_EAL, ea); wr(c, MFC_Size, size); wr(c, MFC_TagID, 0);
    wr(c, MFC_Cmd, cmd);
}
static void* poll_thread(void* arg)
{
    const uint32_t rounds = (uint32_t)(uintptr_t)arg;
    for (uint32_t k = 1; k <= rounds; k++) {
        uint32_t v;
        do {
            command(&poller, 0x1000, LINE, 128, MFC_GETLLAR_CMD);
            v = spu_ls_read32(&poller, 0x1000);
        } while (v != k && v == k - 1);
        if (v != k) { printf("FAIL: saw %u, expected %u\n", v, k); exit(1); }
        t_seen = now_ns();
        __atomic_store_n(&seen, k, __ATOMIC_RELEASE);
    }
    return NULL;
}
static void write_value(int how, uint32_t k)
{
    const uint32_t be = __builtin_bswap32(k);
    switch (how) {
    case 0:                                   /* a PPU store into a reserved line */
        spu_lockline_lock();
        memcpy(guest + LINE, &be, 4);
        spu_coh_notify_write(LINE);
        spu_lockline_unlock();
        break;
    case 1:
        spu_ls_write32(&writer, 0x2000, k);
        command(&writer, 0x2000, LINE, 4, MFC_PUT_CMD);
        break;
    case 2:
        do {
            command(&writer, 0x3000, LINE, 128, MFC_GETLLAR_CMD);
            spu_ls_write32(&writer, 0x3000, k);
            command(&writer, 0x3000, LINE, 128, MFC_PUTLLC_CMD);
        } while (spu_rdch(&writer, MFC_RdAtomicStat)._u32[0] != 0);
        break;
    default:
        command(&writer, 0x3000, LINE, 128, MFC_GETLLAR_CMD);
        spu_ls_write32(&writer, 0x3000, k);
        command(&writer, 0x3000, LINE, 128, MFC_PUTLLUC_CMD);
    }
}
static int cmp(const void* a, const void* b)
{
    const double x = *(const double*)a, y = *(const double*)b;
    return x < y ? -1 : x > y;
}
int main(void)
{
    enum { ROUNDS = 3000 };
    static const char* const name[] = { "PPU store", "PUT", "PUTLLC", "PUTLLUC" };
    static double us[ROUNDS];
    int failed = 0;
    for (int how = 0; how < 4; how++) {
        memset(guest + LINE, 0, 128);
        spu_context_init(&poller, 0); spu_context_init(&writer, 1);
        poller.image_id = writer.image_id = 14;
        seen = 0;
        pthread_t t;
        pthread_create(&t, NULL, poll_thread, (void*)(uintptr_t)ROUNDS);
        for (uint32_t k = 1; k <= ROUNDS; k++) {
            /* from at once to well asleep, and now and then right at the 1 ms timer */
            const struct timespec d = { 0, (long)((k * 7919u) % 400u) * (k % 10 ? 1000 : 4000) };
            nanosleep(&d, NULL);
            const uint64_t t0 = now_ns();
            write_value(how, k);
            while (__atomic_load_n(&seen, __ATOMIC_ACQUIRE) != k) sched_yield();
            us[k - 1] = (double)(t_seen - t0) / 1e3;
        }
        pthread_join(t, NULL);
        spu_mfc_release(&poller); spu_mfc_release(&writer);
        spu_coh_unregister(&poller); spu_coh_unregister(&writer);
        double sum = 0;
        for (int i = 0; i < ROUNDS; i++) sum += us[i];
        qsort(us, ROUNDS, sizeof us[0], cmp);
        printf("%-9s %d values in order; the poller has one after: mean %.1f us, median %.1f, 99%% %.1f, worst %.1f\n",
               name[how], ROUNDS, sum / ROUNDS, us[ROUNDS / 2], us[ROUNDS * 99 / 100], us[ROUNDS - 1]);
        /* Left to the 1 ms timer half of them would take 500 us and more. */
        if (g_spu_llar_wake && us[ROUNDS / 2] > 400.0) failed = 1;
    }
    puts(failed ? "FAIL: the poller is not woken by the write" : "PASS");
    return failed;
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

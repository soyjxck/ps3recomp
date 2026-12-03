/* SPURS tasks on the host's threads (spu_workload.c): tasks of a taskset start
 * in the order they were created, no more of them run at once than its limit
 * allows, each runs once, a task held back by the limit holds back nobody
 * else's, and tasks that wait on one another never wait for a thread.
 *
 * tools/test_spu_task_queue.py runs it with the pool and with SPU_TASK_POOL=0,
 * with and without the look-out, and under ThreadSanitizer where that works. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static uint8_t* guest;
uint8_t* vm_base;
uint32_t ppu_vm_size;
#include <sys/mman.h>
#include "../spu_context.h"
#include "../spu_workload.h"
unsigned long long ps3_ms_now(void) { return 1000; }
int  spu_workload_dispatch_task(const uint8_t*, uint32_t, uint32_t, uint32_t, uint32_t);
int  spu_taskset_claim_free(uint32_t);
void spu_taskset_set_contention(uint32_t, int);
void spu_halt(spu_context*);
extern int g_spu_task_spin_us;

enum { SETS = 5, ELF = 0x200000, ELF_SIZE = 0x2000 };
#define TASKSET(s) (0x100000u + (s) * 0x2000u)
static const int limit[SETS] = { 1, 3, 0, 2, 3 };

/* Each task's record, by taskset and creation number. */
enum { MAX_TASKS = 60000 };
typedef struct { int set; uint32_t number; int kind; uint32_t us; int ran; } rec;
static rec* tasks[SETS];
static uint32_t created[SETS], entered[SETS];
static int running[SETS], peak[SETS], finished_all;
static volatile int failed;
static void fail(const char* what, int set, uint32_t n) { printf("FAIL: %s (taskset %d, task %u)\n", what, set, n); fflush(stdout); failed = 1; _exit(1); }

static uint32_t slot_number[SETS][128];      /* which task a slot holds */
static uint32_t meet[256];                   /* tasks that wait on one another */

static void nap(uint32_t us)
{
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (us > 60) { const struct timespec d = { 0, us * 1000 }; nanosleep(&d, NULL); return; }
    do clock_gettime(CLOCK_MONOTONIC, &t); while ((t.tv_sec - t0.tv_sec) * 1000000 + (t.tv_nsec - t0.tv_nsec) / 1000 < (long)us);
}
static void task_main(spu_context* ctx)
{
    const int set = (int)ctx->gpr[3]._u32[0];
    const uint32_t n = ctx->gpr[3]._u32[1];
    rec* r = &tasks[set][n];
    /* the local store: the program, and nothing left of an earlier task */
    for (uint32_t a = 0x8000; a < SPU_LS_SIZE; a += 4096) if (ctx->ls[a + (n & 4095)]) fail("local store not clear", set, n);
    if (ctx->ls[0x3000 + 0x100] != 0x5A) fail("program not loaded", set, n);
    /* In order up to the gate in front of the program. Past it, tasks that may
     * run at once can overtake one another before this line, so only a set that
     * runs one at a time shows the order here. */
    const uint32_t at = __atomic_fetch_add(&entered[set], 1, __ATOMIC_SEQ_CST);
    if (limit[set] == 1 && at != n) fail("started out of order", set, n);
    if (__atomic_fetch_add(&r->ran, 1, __ATOMIC_SEQ_CST)) fail("ran twice", set, n);
    const int now = __atomic_add_fetch(&running[set], 1, __ATOMIC_SEQ_CST);
    if (limit[set] && now > limit[set]) fail("more at once than the limit", set, n);
    if (now > __atomic_load_n(&peak[set], __ATOMIC_RELAXED)) __atomic_store_n(&peak[set], now, __ATOMIC_RELAXED);
    memset(ctx->ls + 0x8000, 0xEE, SPU_LS_SIZE - 0x8000);
    if (r->kind == 1) {                      /* four tasks of one set that need one another running */
        uint32_t* m = &meet[(n / 4) & 255];
        __atomic_fetch_add(m, 1, __ATOMIC_SEQ_CST);
        for (long spins = 0; __atomic_load_n(m, __ATOMIC_SEQ_CST) < 4 * (n / 1024 + 1); spins++) {
            sched_yield();
            if (spins > 20000000) fail("the tasks it waits for never started", set, n);
        }
    } else {
        nap(r->us);
    }
    __atomic_sub_fetch(&running[set], 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&finished_all, 1, __ATOMIC_SEQ_CST);
    ctx->status = SPU_STATUS_STOPPED_BY_STOP;
    spu_halt(ctx);
}
uint64_t spurs_pm_build_context(uint8_t* ls, uint32_t ts, uint32_t task, uint32_t a, uint32_t b)
{
    (void)a; (void)b;
    const int set = (int)((ts - 0x100000u) / 0x2000u);
    const uint32_t w[2] = { (uint32_t)set, slot_number[set][task] };
    for (int k = 0; k < 2; k++) {
        ls[0x2780 + 4 * k] = (uint8_t)(w[k] >> 24); ls[0x2781 + 4 * k] = (uint8_t)(w[k] >> 16);
        ls[0x2782 + 4 * k] = (uint8_t)(w[k] >> 8);  ls[0x2783 + 4 * k] = (uint8_t)w[k];
    }
    ls[0x27C6] = 0x0A; ls[0x27C7] = 0x70;
    return ELF;
}

static pthread_mutex_t create_mu[SETS];      /* a taskset's creation order is the test's */
static void create(int set, int kind, uint32_t us)
{
    pthread_mutex_lock(&create_mu[set]);
    const uint32_t n = created[set]++;
    if (n >= MAX_TASKS) { pthread_mutex_unlock(&create_mu[set]); return; }
    rec* r = &tasks[set][n];
    r->set = set; r->number = n; r->kind = kind; r->us = us;
    int slot;
    while ((slot = spu_taskset_claim_free(TASKSET(set))) < 0) sched_yield();   /* all 128 taken */
    slot_number[set][slot] = n;
    if (!spu_workload_dispatch_task(guest + ELF, ELF_SIZE, 0, TASKSET(set), (uint32_t)slot)) fail("not dispatched", set, n);
    pthread_mutex_unlock(&create_mu[set]);
}
static int s_rounds;
static void* creator(void* arg)
{
    const int set = (int)(uintptr_t)arg;
    uint32_t seed = 12345u + (uint32_t)set * 777u;
    for (int i = 0; i < s_rounds; i++) {
        seed = seed * 1103515245u + 12345u;
        const uint32_t burst = 1 + (seed >> 16) % 6;
        if (set == 2) {                      /* no limit: tasks that meet, four at a time */
            for (int k = 0; k < 4; k++) create(set, 1, 0);
        } else {
            for (uint32_t k = 0; k < burst; k++) create(set, 0, (seed >> 8) % 7 ? (seed >> 20) % 40 : 200);
        }
        if (!(i % 5)) nap((seed >> 18) % 300);
        if (!(i % 400)) g_spu_task_spin_us = (i / 400) & 1 ? 0 : 40;   /* as an A/B switch does */
    }
    return NULL;
}
int main(int argc, char** argv)
{
    s_rounds = argc > 1 ? atoi(argv[1]) : 3000;
    guest = mmap(NULL, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (guest == MAP_FAILED) { puts("SKIP: no address space"); return 0; }
    vm_base = guest;
    uint8_t* e = guest + ELF;
    memset(e, 0x5A, ELF_SIZE);
    memset(e, 0, 0x100);
    memcpy(e, "\x7F" "ELF\x01\x02", 6);
    e[0x1F] = 0x34; e[0x2B] = 0x20; e[0x2D] = 1; e[0x1A] = 0x30;
    uint8_t* ph = e + 0x34;                  /* one segment: 0x1F00 bytes from 0x100 to LS 0x3000 */
    ph[3] = 1; ph[6] = 1; ph[0xA] = 0x30; ph[0x12] = 0x1F; ph[0x16] = 0x1F;
    spu_workload_register_img(spu_workload_fingerprint(e, ELF_SIZE), task_main, 14, "task");
    for (int s = 0; s < SETS; s++) {
        tasks[s] = calloc(MAX_TASKS, sizeof(rec));
        pthread_mutex_init(&create_mu[s], NULL);
        if (limit[s]) spu_taskset_set_contention(TASKSET(s), limit[s]);
    }
    pthread_t t[SETS];
    for (int s = 0; s < SETS; s++) pthread_create(&t[s], NULL, creator, (void*)(uintptr_t)s);
    for (int s = 0; s < SETS; s++) pthread_join(t[s], NULL);
    uint32_t all = 0;
    for (int s = 0; s < SETS; s++) all += created[s];
    for (int i = 0; __atomic_load_n(&finished_all, __ATOMIC_SEQ_CST) != (int)all; i++) {
        usleep(1000);
        if (i > 60000) { printf("FAIL: %d of %u tasks ran\n", finished_all, all); return 1; }
    }
    /* and a pool at rest wakes for one task after another */
    for (int i = 0; i < 200; i++) {
        const int before = __atomic_load_n(&finished_all, __ATOMIC_SEQ_CST);
        create(i % 5, 0, 5);
        for (int w = 0; __atomic_load_n(&finished_all, __ATOMIC_SEQ_CST) == before; w++) {
            usleep(100);
            if (w > 50000) { puts("FAIL: a task was never picked up"); return 1; }
        }
        usleep((i % 4) * 400);
    }
    printf("PASS: %u tasks in %d tasksets, each once and in order; most at once:", all + 200, SETS);
    for (int s = 0; s < SETS; s++) printf(" %d of %d", peak[s], limit[s]);
    puts("");
    fflush(stdout);
    _exit(0);
}

uint32_t g_ww_lo = 0xFFFFFFFFu, g_ww_hi = 0;
int      g_resv_store_active = 0;
uint32_t g_barrier_sync_watch = 0;
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
void (*g_spurs_kernel_hook)(uint32_t) = 0;
uint32_t g_ydkj_spurs_ctx_ea = 0, g_ydkj_real_spurs_ea = 0, g_ydkj_real_taskset_ea = 0, g_ydkj_real_taskid = 0;
void spurs_ef_set_from_spu(uint32_t ea, uint16_t bits) { (void)ea; (void)bits; }
void ydkj_wake_all_event_flags(void) { }
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
void spu_thread_publish_ctx(uint32_t tid, void* ctx) { (void)tid; (void)ctx; }

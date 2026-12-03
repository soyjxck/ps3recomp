/* The FIFO walker's whole packets against its word loop (cellGcmSys.c,
 * gcm_fifo_packets).
 *
 * With the draw engine drawing, packets of plain methods are handed over
 * whole, and their plain registers are stored by the walker itself
 * (rsx_draw_engine_store_view). Random command streams -- packets of every
 * kind, the methods the walker answers among them, jumps, calls, NOP runs,
 * semaphores, user commands, flip markers, garbage words, packets across an
 * IO page's end, positioned flips, put moved on in steps -- are walked both
 * ways: the calls the engine and the label writes see, in order and with the
 * register file as it stands at each, the guest memory, get after every pass
 * and the passes it took must be the same.
 *
 * gcc -std=gnu17 -I include -I libs/video
 *   libs/video/tests/test_gcm_fifo_packets.c runtime/platform/env_cache.c
 *   -ffunction-sections -fdata-sections -Wl,--gc-sections -pthread
 *   -o /tmp/test_gcm_fifo_packets   (clang on macOS: -Wl,-dead_strip)
 */
#include "../cellGcmSys.c"
#include "../rsx_tiling.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int spu_taskset_round_busy(uint32_t* ts, uint32_t* tid) { (void)ts; (void)tid; return 0; }
uint8_t* vm_base;
uint64_t ps3_system_time_us(void) { return 0; }
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
ps3_guest_caller_fn g_ps3_guest_caller;
PPU_THREAD_LOCAL ppu_context* g_active_ctx;
u32 g_rsx_last_reference;
void (*g_spu_put_hook)(uint32_t ea, uint32_t size);
void (*g_gcm_trace_hook)(u32 type, u32 a, u32 b);
void ppu_dump_bctrl_ring(uint32_t n, const char* why) { (void)n; (void)why; }
void ppu_dump_guest_stack(ppu_context* c, const char* why) { (void)c; (void)why; }
void rsx_state_init(rsx_state* state) { (void)state; }
int64_t ps3_guest_ticks(int64_t host_ticks) { (void)host_ticks; return 0; }   /* timestamps that compare */
uint32_t g_ww_dyn, g_spu_watchea_dyn;
void ppu_vm_slow_any_update(void) {}
void rsx_draw_engine_sync_queries(void) {}
u32  g_rsx_engine_frame;
int  rsx_process_vp_run(rsx_state* state, u32 method, const u8* src, u32 count)
{ (void)state; (void)method; (void)src; (void)count; return 0; }
rsx_backend* rsx_get_backend(void) { return NULL; }
int  rsx_live_draw_enabled(void) { return 0; }
void rsx_live_draw_method(u32 method, u32 arg) { (void)method; (void)arg; }
int  rsx_live_draw_blit(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 w, u32 h)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)w; (void)h; return 0; }
void rsx_live_draw_note_resolve(u32 a, u32 b, u32 c, u32 d) { (void)a; (void)b; (void)c; (void)d; }
int  rsx_live_draw_resolve_blit(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 g, u32 h,
                                u32 i, u32 j, u32 k, u32 l)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; (void)k; (void)l; return 0; }
void rsx_draw_engine_note_flip(u32 buffer_id) { (void)buffer_id; }
void rsx_draw_engine_guest_read(u32 l, u32 o, u32 p, u32 w, u32 h) { (void)l; (void)o; (void)p; (void)w; (void)h; }
void rsx_draw_engine_guest_wrote(u32 l, u32 o, u32 p, u32 w, u32 h) { (void)l; (void)o; (void)p; (void)w; (void)h; }

/* ---- what the walk did --------------------------------------------------- */
typedef struct { u32 kind, a, b, regs, get; } Event;
static Event* s_ev; static u32 s_nev, s_ev_cap;
static u32 s_regs[0x800], s_regs_sum;
static u8  s_klass[0x800];
static void ev(u32 kind, u32 a, u32 b)
{
    if (s_nev == s_ev_cap) { s_ev_cap = s_ev_cap ? s_ev_cap * 2u : 1u << 16; s_ev = realloc(s_ev, s_ev_cap * sizeof *s_ev); }
    u32 sum = 0;
    for (u32 i = 0; i < 0x800u; i += 1) sum = sum * 31u + s_regs[i];
    Event* e = &s_ev[s_nev++];
    e->kind = kind; e->a = a; e->b = b; e->regs = sum; e->get = vm_read32(GCM_CONTROL_GUEST_ADDR + 4);
}
static int s_view_on;
int  rsx_draw_engine_enabled(void) { return 1; }
void rsx_draw_engine_method(u32 method, u32 arg)
{
    const u32 m = method >= 0xE000u ? (method & 0xFFFCu) : (method & 0x1FFCu);
    if (m < 0x2000u && !s_klass[m >> 2]) s_regs[m >> 2] = arg;
    else ev(1, m, arg);
}
void rsx_draw_engine_method_run(u32 method, u32 step, u32 count, const u8* be)
{
    for (u32 i = 0; i < count; i++) {
        const u8* p = be + i * 4u;
        rsx_draw_engine_method(method + i * step, ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3]);
    }
}
int  rsx_draw_engine_store_view(u32** regs, const u8** klass)
{
    *regs = s_regs; *klass = s_klass;
    return s_view_on;
}
int  rsx_draw_engine_upload_window(u32 method, u32 count)
{
    if (!count) return 0;
    const u32 m = method & 0x1FFCu, end = m + count * 4u;
    return (m >= 0x1F00u && end <= 0x1F80u) || (m >= 0x0B80u && end <= 0x0C00u);
}
void rsx_draw_engine_upload_run(u32 method, u32 count, const u8* be) { rsx_draw_engine_method_run(method, 4, count, be); }
int  rsx_draw_engine_fifo_flip(u32 buffer_id) { ev(2, buffer_id, 0); return 1; }
int  rsx_process_method(rsx_state* state, u32 method, u32 data)
{
    (void)state;
    if (method == 0x50u) g_rsx_last_reference = data;
    ev(3, method, data);
    return 0;
}
void rsx_raise_user_cmd(uint32_t arg) { ev(4, arg, 0); }
static void label_hook(void) { ev(5, 0, 0); }

/* ---- the streams --------------------------------------------------------- */
#define IO_PAGES  12u
#define CMD_SIZE  0x00010000u
#define MEM_BYTES (0x10000u + 0x100000u)
static uint32_t g_heap = 0x00400000u;
static u32 host_alloc(u32 size, u32 align)
{
    if (!align) align = 4;
    g_heap = (g_heap + align - 1u) & ~(align - 1u);
    u32 r = g_heap;
    g_heap += size;
    return r;
}
static void gw32(uint32_t ea, uint32_t v)
{
    uint8_t* p = vm_base + ea;
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static void host_w32(u32 ea, u32 v) { gw32(ea, v); }
static u32 rnd_s;
static u32 rnd(void) { rnd_s ^= rnd_s << 13; rnd_s ^= rnd_s >> 17; rnd_s ^= rnd_s << 5; return rnd_s; }
static u32 rn(u32 n) { return rnd() % n; }

/* The IO pages lie in guest memory back to front, so that reading on past a
 * page's end finds the wrong words. */
static u32 s_page_ea[IO_PAGES];
static void put_io(u32 io, u32 v) { if ((io >> 20) < IO_PAGES) gw32(s_page_ea[io >> 20] + (io & 0xFFFFFu), v); }

static const u16 s_special[] = {
    0x0000, 0x0050, 0x0064, 0x0068, 0x006C, 0x0100, 0x0104, 0x0180, 0x01A4, 0x01A8, 0x0200, 0x0304, 0x0A20, 0x0B80,
    0x17C8, 0x1800, 0x1808, 0x1814, 0x1818, 0x1824, 0x1840, 0x1A00, 0x1D6C, 0x1D70, 0x1D74, 0x1D84, 0x1D94, 0x1E9C,
    0x1EFC, 0x1F00, 0x1FD8, 0x1FFC, 0x1FF0,
};
static u32 pick_method(void)
{
    if (rn(3)) return (rn(0x800)) << 2;
    const u32 m = s_special[rn(sizeof s_special / sizeof s_special[0])];
    return rn(4) ? m : (m - 4u * rn(6)) & 0x1FFCu;
}
/* A data word for `m`: the methods the walker answers get arguments that do
 * something -- a report inside the area, the report object in main memory, a
 * query opened. */
static u32 pick_arg(u32 m)
{
    switch (m & 0x1FFCu) {
    case 0x1800: return (rn(3) ? 1u << 24 : rn(4) << 24) | (rn(5) ? rn(255) * 16u : 0x00380000u + rn(1000) * 16u);
    case 0x01A8: return rn(2) ? 0xFEED0001u : 0xFEED0000u;
    case 0x17C8: return rn(2);
    default:     return rn(3) ? rnd() : rn(3);
    }
}
/* A stream from io `at` to about `limit`; returns where put goes. `puts`
 * takes the packet boundaries it may stop at on the way. */
static u32 s_puts[65536], s_nputs;
static u32 build(u32 at, u32 limit)
{
    s_nputs = 0;
    while (at < limit) {
        if (s_nputs < 65536u) s_puts[s_nputs++] = at;
        switch (rn(24)) {
        case 0: {   /* a NOP run */
            u32 n = rn(8) ? 1u + rn(12) : 200u + rn(4000);
            while (n-- && at < limit) { put_io(at, 0); at += 4; }
            break; }
        case 1: {   /* a jump forward, over garbage */
            const u32 over = rn(6);
            put_io(at, rn(2) ? 0x20000000u | (at + 4u + over * 4u) : (at + 4u + over * 4u) | 1u);
            for (u32 k = 0; k < over; k++) put_io(at + 4u + k * 4u, rnd());
            at += 4u + over * 4u;
            break; }
        case 2: {   /* a call of a block that follows, and back */
            put_io(at, (at + 12u) | 2u);
            put_io(at + 4u, 0x20000000u | (at + 12u + 16u));
            put_io(at + 8u, 0);
            put_io(at + 12u, (1u << 18) | 0x0304u);
            put_io(at + 16u, rnd());
            put_io(at + 20u, 0x00020000u);
            put_io(at + 24u, 0);
            at += 28u;
            break; }
        case 3:     /* a flip marker */
            put_io(at, (rn(2) ? GCM_FLIP_MARKER : GCM_PREPARE_MARKER) | rn(8)); at += 4;
            break;
        case 4: {   /* a semaphore release */
            put_io(at, (1u << 18) | 0x64u); put_io(at + 4u, rn(64) * 16u);
            put_io(at + 8u, (1u << 18) | 0x6Cu); put_io(at + 12u, rnd());
            at += 16u;
            break; }
        case 5: {   /* a method on another subchannel */
            const u32 n = 1u + rn(3);
            put_io(at, (n << 18) | ((rn(2) ? 1u : 7u) << 13) | pick_method()); at += 4;
            for (u32 k = 0; k < n; k++, at += 4) put_io(at, rnd() & 0xFFFFu);
            break; }
        case 6:     /* a word that is no command, or a header with odd bits */
            put_io(at, rn(2) ? 0x80000000u | (rnd() & 0x7FFFFFFCu) : (1u << 18) | 0x0304u | ((1u + rn(3)) << 16)); at += 4;
            put_io(at, 0x0000004u); at += 4;
            break;
        case 7: {   /* constants as libgcm writes them */
            const u32 v = 1u + rn(8);
            put_io(at, ((v * 4u + 1u) << 18) | 0x1EFCu); at += 4;
            for (u32 k = 0; k < v * 4u + 1u; k++, at += 4) put_io(at, rnd());
            break; }
        default: {
            u32 n = rn(10) ? 1u + rn(9) : 1u + rn(300);
            const u32 ni = rn(8) == 0 ? 0x40000000u : 0u;
            const u32 m = pick_method();
            put_io(at, ni | (n << 18) | m); at += 4;
            for (u32 k = 0; k < n; k++, at += 4) put_io(at, pick_arg(ni ? m : m + k * 4u));
            break; }
        }
    }
    return at;
}

/* Walk [from, put) with put moved on as `seed` says; what happened is in
 * s_ev, the passes and the end in *passes. */
static u32 walk(u32 from, u32 put, u32 seed, u32* passes, u8** mem_out)
{
    s_nev = 0;
    memset(s_regs, 0, sizeof s_regs);
    memset(vm_base + ppu_hle_inject_base, 0, 0x10000u);
    s_fifo_getoff = from; s_fifo_calloff = 0; s_sema_offset = 0; s_last_ring_off = 0;
    s_ref_qhead = s_ref_qtail = 0; s_report_dma = 0xFEED0000u; s_zpass_query_open = 0;
    s_flip_pending = 0; s_flip_request_count = 0; s_fifo_flips_reached = s_fifo_flips_queued = 0;
    s_prepared_id = -1; s_fifo_back_jumps = 0; park_off = 0; s_pos_flip_io = GCM_NO_POS_FLIP;
    memset(s_report_data, 0, sizeof s_report_data);
    s_report_clock_ready = 0;   /* its stamps only rise: from the same start each time */
    /* A pass with nothing to do, for the watchdogs: they count passes, and a
     * stream that went in circles leaves them counting. */
    vm_write32(GCM_CONTROL_GUEST_ADDR + 0, from);
    vm_write32(GCM_CONTROL_GUEST_ADDR + 4, from);
    cellGcm_rsx_process_fifo();
    s_nev = 0;
    rnd_s = seed;
    u32 k = 0, n = 0;
    for (;;) {
        u32 to = put;
        if (k < s_nputs && rn(4)) { k += rn(40); if (k < s_nputs) to = s_puts[k]; }
        if (!rn(5) && k < s_nputs) {   /* a positioned flip somewhere ahead */
            const u32 q = k + rn(20);
            s_pos_flip_id = rn(8); s_pos_flip_prepare = (int)rn(2);
            s_pos_flip_io = q < s_nputs ? s_puts[q] : put;
        }
        vm_write32(GCM_CONTROL_GUEST_ADDR + 0, to);
        for (u32 i = 0; i < 4000; i++) {
            cellGcm_rsx_process_fifo();
            n++;
            ev(6, s_fifo_getoff, s_last_ring_off);
            if (s_fifo_getoff == to) break;
        }
        if (to == put || n > 60000u) break;
    }
    ev(7, s_fifo_getoff, (u32)s_flip_request_count + 1000u * s_fifo_back_jumps + 100000u * (u32)(s_ref_qtail - s_ref_qhead));
    *passes = n;
    /* The labels, reports and control words, and the pages the reports in main
     * memory land in. */
    *mem_out = malloc(MEM_BYTES);
    memcpy(*mem_out, vm_base + ppu_hle_inject_base, 0x10000u);
    memcpy(*mem_out + 0x10000u, vm_base + s_page_ea[3], 0x100000u);
    return s_nev;
}

int main(int argc, char** argv)
{
    const u32 rounds = argc > 1 ? (u32)atoi(argv[1]) : 60u;
    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef _WIN32
    _putenv_s("GCM_SUBCH1_2D", argc > 2 ? argv[2] : "1");
#else
    setenv("GCM_SUBCH1_2D", argc > 2 ? argv[2] : "1", 1);
#endif
    /* All of guest memory: a random copy on subchannel 1 may go anywhere. */
    vm_base = (uint8_t*)calloc(1, (size_t)1 << 32);
    u8* stream = malloc(IO_PAGES << 20);
    if (!vm_base) { puts("FAIL: guest VM alloc"); return 1; }
    ppu_vm_size = ppu_hle_inject_base + 0x20000u;
    u32 ctx_out = host_alloc(4, 4);
    (void)cellGcmSetupContext(ctx_out, CMD_SIZE, 0x00100000u, 0x00800000u, host_alloc, host_w32);
    for (u32 p = 0; p < IO_PAGES; p++) {
        s_page_ea[p] = 0x10000000u + ((IO_PAGES - 1u - p) << 20);
        cellGcm_syscall_iomap(s_page_ea[p], p << 20, 0x00100000u);
    }
    for (u32 i = 0; i < 64; i++) s_display_buffer_set[i % CELL_GCM_MAX_DISPLAY_BUFFER_NUM] = 1;
    g_gcm_label_write_hook = label_hook;
    /* Registers that are not just a store, as the draw engine has them, and a
     * few more, for runs that change kind in the middle. */
    static const u16 not_store[] = { 0x1808, 0x1814, 0x1818, 0x1824, 0x1D94, 0x17C8, 0x1800, 0x1D70, 0x1D84, 0x1FD8, 0x0A28 };
    for (u32 i = 0; i < sizeof not_store / sizeof not_store[0]; i++) s_klass[not_store[i] >> 2] = 5;
    for (u32 m = 0x1A00; m < 0x1C00; m += 4) s_klass[m >> 2] = 1;
    for (u32 m = 0x1F00; m < 0x1F80; m += 4) s_klass[m >> 2] = 2;
    for (u32 m = 0x0B80; m < 0x0C00; m += 4) s_klass[m >> 2] = 3;

    int fails = 0;
    unsigned long long events = 0;
    for (u32 r = 0; r < rounds && !fails; r++) {
        rnd_s = 0x9E3779B9u * (r + 1u);
        for (u32 p = 0; p < IO_PAGES; p++) memset(vm_base + s_page_ea[p], 0, 0x100000u);
        /* Past the first 8 KB, where a report in main memory may land. */
        const u32 from = rn(3) ? 0x2000u + rn(64) * 4u : 0x000FF800u + rn(448) * 4u;
        /* Every tenth: nothing but one-word packets, or NOPs with a packet
         * here and there, more of either than a drain's word budget. */
        const int big = r % 10u == 9u;
        const u32 put = build(from, from + (big ? 0x00900000u : 0x4000u + rn(0x20000)));
        if (big) {
            u32 io = from;
            const int nops = (r / 10u) & 1u;
            while (io + 8u <= put) {
                if (nops && rn(50000)) { put_io(io, 0); io += 4; }
                else { put_io(io, (1u << 18) | (rn(60) ? 0x0304u : 0x1FD8u)); put_io(io + 4u, rn(100) ? rn(2) : rnd()); io += 8; }
            }
            for (; io < put; io += 4) put_io(io, 0);
            s_nputs = 0;
        }
        const u32 seed = 12345u + r;
        for (u32 p = 0; p < IO_PAGES; p++) memcpy(stream + (p << 20), vm_base + s_page_ea[p], 0x100000u);
        Event* ref = NULL; u32 nref = 0, pref = 0; u8* mref = NULL;
        for (int mode = 0; mode < 3 && !fails; mode++) {   /* word by word, whole packets, and stored in place */
            for (u32 p = 0; p < IO_PAGES; p++) memcpy(vm_base + s_page_ea[p], stream + (p << 20), 0x100000u);
            g_gcm_fifo_packets = mode > 0;
            s_view_on = mode == 2;
            u32 passes = 0; u8* mem = NULL;
            const u32 n = walk(from, put, seed, &passes, &mem);
            events += n;
            if (mode == 0) {
                ref = malloc(n * sizeof *ref); memcpy(ref, s_ev, n * sizeof *ref);
                nref = n; pref = passes; mref = mem;
                continue;
            }
            u32 i = 0;
            while (i < n && i < nref && !memcmp(&ref[i], &s_ev[i], sizeof *ref)) i++;
            if (n != nref || i < n || passes != pref || memcmp(mem, mref, MEM_BYTES)) {
                fails++;
                printf("FAIL: round %u mode %d: %u events, %u passes against %u, %u; first difference at %u", r, mode, n, passes, nref, pref, i);
                if (i < n && i < nref)
                    printf(": kind %u a %08X b %08X regs %08X get %08X, want %u %08X %08X %08X %08X", s_ev[i].kind, s_ev[i].a,
                           s_ev[i].b, s_ev[i].regs, s_ev[i].get, ref[i].kind, ref[i].a, ref[i].b, ref[i].regs, ref[i].get);
                printf("%s\n", memcmp(mem, mref, MEM_BYTES) ? " (guest memory differs)" : "");
            }
            free(mem);
        }
        free(ref); free(mref);
    }
    printf("%s: %u rounds, %llu events\n", fails ? "FAIL" : "PASS", rounds, events);
    return fails != 0;
}

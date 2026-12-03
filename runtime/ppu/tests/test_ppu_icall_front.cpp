// ps3_indirect_call finds the function that is registered: whatever the front
// table of recent targets holds, and at once when a target is registered anew.
//
//   1. 20,000 targets, far more than the front has room for, in random order.
//   2. Every target registered again with another function: the next call of it
//      runs the new one, though the old one was just called.
//   3. Targets above 32 MB (a PRX module's code), which are not in the flat table.
//   4. Targets that are no function, or not aligned: nothing runs.
//   5. One thread registers a target again and again while others call it. When
//      it has stopped, every thread calls what it registered last.
//
// Built by tools/test_ppu_icall_front.py against the real ppu_loader.cpp.
#include "ppu_recomp.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <thread>
#include <utility>
#include <vector>
#include <sys/mman.h>
#include "win32_compat.h"

extern "C" {
uint8_t* vm_base;
/* the fork's runtime: the inline accessors' page table (every page takes the slow path) */
unsigned char g_ppu_vm_page[65536];
uint32_t ppu_hle_inject_base = 0x20000000;
int spu_coh_is_reserved(uint32_t) { return 0; }
void spu_coh_notify_write(uint32_t) { std::abort(); }
void spu_lockline_lock(void) { std::abort(); }
void spu_lockline_unlock(void) { std::abort(); }
int spu_raw_reg_load(uint32_t, uint32_t*) { std::abort(); }
void spu_raw_reg_store(uint32_t, uint32_t, unsigned) { std::abort(); }
void cellGcm_ref_on_poll(void) { std::abort(); }
void cellGcm_put_on_store(void) { std::abort(); }
HANDLE CreateThread(void*, SIZE_T, PS3_THREAD_FN, LPVOID, DWORD, DWORD*) { std::abort(); }
BOOL CloseHandle(HANDLE) { std::abort(); }
DWORD GetFileAttributesA(const char*) { return INVALID_FILE_ATTRIBUTES; }
uint64_t ppu_thread_register_main(void) { return 1; }
void (*g_ppu_thread_entry_trampoline)(uint32_t, uint64_t, uint32_t, uint64_t);
const func_entry function_table[1] = {{0, nullptr, nullptr}};   // no lifted program: registered by hand below
const uint64_t function_table_count = 0;
uint32_t ps3_hle_count(void) { return 0; }
void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));
void ps3_indirect_call(ppu_context* ctx);
}

enum { FUNCS = 64, TARGETS = 20000 };
typedef void (*fn_t)(ppu_context*);
template <int N> static void body(ppu_context* ctx) { ctx->gpr[3] = 1000 + N; }
template <size_t... I> static std::vector<fn_t> bodies(std::index_sequence<I...>) { return {body<(int)I>...}; }
static const std::vector<fn_t> s_fn = bodies(std::make_index_sequence<FUNCS>());

static int s_fails;
static void check(bool ok, const char* what)
{
    if (!ok && s_fails++ < 10) printf("FAIL: %s\n", what);
}
static uint32_t s_rng = 12345;
static uint32_t rnd() { s_rng = s_rng * 1664525u + 1013904223u; return s_rng >> 8; }
static uint64_t call(ppu_context* ctx, uint32_t target)
{
    ctx->gpr[3] = 7;
    ctx->ctr = target;
    ps3_indirect_call(ctx);
    return ctx->gpr[3];
}

int main()
{
    /* The whole 32-bit space: the report on an unresolved target reads around in it. */
    vm_base = (uint8_t*)mmap(nullptr, 0x100010000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (vm_base == (uint8_t*)MAP_FAILED) { printf("SKIP: no 4 GB of address space\n"); return 0; }
    static ppu_context ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.thread_id = 1;

    std::vector<uint32_t> addr(TARGETS), which(TARGETS);
    for (int i = 0; i < TARGETS; i++) {
        addr[i] = 0x00010000u + (uint32_t)i * 0x40u + (rnd() & 0xFu) * 4u;
        which[i] = rnd() % FUNCS;
        ppu_register_function(addr[i], s_fn[which[i]]);
    }
    for (int n = 0; n < 400000; n++) {
        const int i = (n & 3) ? (int)(rnd() % 700) : (int)(rnd() % TARGETS);   // mostly a small set, as a frame's is
        check(call(&ctx, addr[i]) == 1000u + which[i], "the registered function runs");
    }
    for (int i = 0; i < TARGETS; i++) {
        check(call(&ctx, addr[i]) == 1000u + which[i], "before it is registered anew");
        which[i] = (which[i] + 1 + rnd() % (FUNCS - 1)) % FUNCS;
        ppu_register_function(addr[i], s_fn[which[i]]);
        check(call(&ctx, addr[i]) == 1000u + which[i], "registered anew: the new function runs");
    }
    for (int i = 0; i < 3000; i++) ppu_register_function(0x30010000u + (uint32_t)i * 8u, s_fn[i % FUNCS]);
    for (int n = 0; n < 60000; n++) {
        const int i = (int)(rnd() % 3000);
        check(call(&ctx, 0x30010000u + (uint32_t)i * 8u) == 1000u + (uint32_t)(i % FUNCS), "a target above 32 MB");
        ppu_register_function(0x30010000u + (uint32_t)i * 8u, s_fn[i % FUNCS]);
    }
    for (uint32_t bad : { 0u, 0x00010002u, 0x00010003u, 0x01F00000u, 0x50000000u, 0xFFFFFFFFu, 0x00000001u })
        for (int k = 0; k < 3; k++) {
            const uint64_t r = call(&ctx, bad);
            check(r < 1000 || r >= 1000 + FUNCS, "a target that is no function runs none");
        }

    const uint32_t hot = addr[17];
    for (int round = 0; round < 200; round++) {
        std::atomic<int> go{ 0 }, last{ 0 }, wrong{ 0 };
        std::vector<std::thread> callers;
        for (int t = 0; t < 3; t++)
            callers.emplace_back([&, t] {
                static thread_local ppu_context c;
                memset(&c, 0, sizeof c);
                c.thread_id = (uint64_t)(t + 2);
                while (!last.load(std::memory_order_acquire)) {
                    const uint64_t r = call(&c, hot);
                    if (r < 1000 || r >= 1000 + FUNCS) wrong++;
                    go++;
                }
                if (call(&c, hot) != 999u + (uint64_t)last.load()) wrong++;
            });
        while (go.load() < 100) std::this_thread::yield();
        int f = 0;
        for (int k = 0; k < 300; k++) ppu_register_function(hot, s_fn[f = (k * 7 + round) % FUNCS]);
        last.store(f + 1, std::memory_order_release);
        for (auto& t : callers) t.join();
        check(wrong.load() == 0, "a target registered while other threads call it: the last one registered is called");
    }
    printf(s_fails ? "FAILED: %d\n" : "ok\n", s_fails);
    return s_fails != 0;
}

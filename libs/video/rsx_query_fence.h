/*
 * rsx_query_fence.h -- the query fence without the wait (RSX_QUERY_ASYNC).
 *
 * A fence that follows occlusion queries (NV4097 BACK_END_WRITE_SEMAPHORE_
 * RELEASE after GET_REPORTs) tells the title its counts are written. Waiting
 * there for the GPU makes the RSX walker and the GPU take turns every frame.
 * With a backend's submit_fenced the draw engine hands the work to the GPU
 * without the wait and holds the label write back: the backend lands it once
 * the GPU is past the queries and their counts are in the report area, and
 * the walker writes nothing at the fence. Every later write the title could
 * see first -- another label or semaphore, a reference, a flip -- waits for a
 * held one to land, so the title sees them in the order the FIFO has them.
 *
 * The walker (cellGcmSys.c) and the draw engine (rsx_draw_engine.c) meet
 * here rather than through each other's functions: each file is also
 * compiled into tests without the other, and this keeps both links as they
 * were. Header-only for the same reason as ps3_ftrace.h: one weak/selectany
 * object the linker folds into a single copy. Until both sides have filled
 * their hooks in, every fence waits as before.
 */
#ifndef RSX_QUERY_FENCE_H
#define RSX_QUERY_FENCE_H

#include <stdint.h>

#if defined(_MSC_VER) || defined(__MINGW32__)
#  define RSX_QF_SHARED __declspec(selectany)
#else
#  define RSX_QF_SHARED __attribute__((weak))
#endif

typedef struct {
    volatile int pending;     /* label writes held back, not yet landed */
    int label_skip;           /* the walker's next 0x1D70 is the one held */
    /* The draw engine's: wait until nothing is held. */
    void (*drain)(void);
    /* The walker's (cellGcmSys.c): where a 0x1D70 with `data` lands and what
     * it writes, 0 when it cannot be held (a main-memory semaphore, reports
     * copied into the title's memory by DMA); the copies queued before the
     * fence; and the landing -- those copies, then the label, then the wake
     * of whoever polls labels. */
    int   (*target)(uint32_t data, uint32_t* ea, uint32_t* val);
    void* (*copies_take)(void);
    void  (*land)(uint32_t ea, uint32_t val, void* copies);
} rsx_qfence_state;

RSX_QF_SHARED rsx_qfence_state g_rsx_qfence = { 0 };

/* Before a write the title could see before a held label: let it land. */
static inline void rsx_qfence_drain(void)
{
    if (__atomic_load_n(&g_rsx_qfence.pending, __ATOMIC_ACQUIRE) && g_rsx_qfence.drain) g_rsx_qfence.drain();
}
/* The walker at a 0x1D70: 1 (once) when the draw engine has just held it. */
static inline int rsx_qfence_take_label_skip(void)
{
    if (!g_rsx_qfence.label_skip) return 0;
    g_rsx_qfence.label_skip = 0;
    return 1;
}

#endif

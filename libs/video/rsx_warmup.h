/*
 * The warm-up: what a backend prepares at start-up, in the background,
 * before the title asks for it -- the Direct3D 12 engine's pipeline list (the
 * states its pipelines.bin names, built on low-priority threads) -- and how
 * far it has got, for a port's "preparing shaders" bar. Nothing waits for
 * it: a draw whose state is not ready has it built when it comes, as without
 * a warm-up, and a skipped warm-up leaves the rest to be built that way.
 *
 * A backend that has one registers its two answers when it starts it
 * (rsx_warmup_register) and takes them back when it stops. Without one -- no
 * list, a backend that keeps none, a headless run -- rsx_warmup_progress
 * says there is none. No weak symbols: the default is an empty registration
 * (rsx_warmup.c), so every platform links the same way.
 */
#ifndef PS3RECOMP_RSX_WARMUP_H
#define PS3RECOMP_RSX_WARMUP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct rsx_warmup_state {
    uint32_t total;    /* the entries the warm-up goes through */
    uint32_t built;    /* of those, ready: built by it, or by a draw that came first */
    uint32_t failed;   /* of those, given up: a program it does not have, a build that failed */
    int running;       /* 1 while it goes on; 0 once every entry is through, or it was skipped */
} rsx_warmup_state;

/* 0 when there is no warm-up (a port shows no bar); else 1, with `out`
 * filled. It stays 1 after the warm-up ends, `running` 0. Any thread. */
int rsx_warmup_progress(rsx_warmup_state* out);

/* Stops the warm-up: the entries not begun are built when first drawn.
 * Builds under way finish, so `running` goes to 0 a moment later. Any
 * thread; nothing when there is no warm-up or it has ended. */
void rsx_warmup_skip(void);

/* For a port that holds the title's start until the warm-up is over (it
 * waits while rsx_warmup_progress says `running`): said before the backend
 * starts. A backend then builds on more threads, at the game's own priority
 * -- nothing else runs meanwhile -- and says `running` until what it built
 * is also saved where the next start finds it (the driver's pipeline cache,
 * the pipeline archive), so that start is quick. Default 0: the warm-up
 * runs beside the game, under its threads, as described above. */
void rsx_warmup_set_blocking(int on);
int rsx_warmup_blocking(void);

/* For a backend: its warm-up's answers, or NULL, NULL when it has none any
 * more. `progress` returns 0 for "none", as rsx_warmup_progress does. */
typedef int (*rsx_warmup_progress_fn)(rsx_warmup_state* out);
typedef void (*rsx_warmup_skip_fn)(void);
void rsx_warmup_register(rsx_warmup_progress_fn progress, rsx_warmup_skip_fn skip);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_WARMUP_H */

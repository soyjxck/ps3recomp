/* The warm-up's registration (rsx_warmup.h): the answers of the backend that
 * has one, or none. */
#include "rsx_warmup.h"

#include <stddef.h>
#include <string.h>

/* Set by the backend's thread, read by any: a pointer's store and load are
 * whole on every platform the runtime builds for. */
static rsx_warmup_progress_fn volatile s_progress;
static rsx_warmup_skip_fn volatile s_skip;

/* Set once by the port before the backend starts, read by the backend. */
static volatile int s_blocking;

void rsx_warmup_set_blocking(int on) { s_blocking = on ? 1 : 0; }

int rsx_warmup_blocking(void) { return s_blocking; }

void rsx_warmup_register(rsx_warmup_progress_fn progress, rsx_warmup_skip_fn skip)
{
    s_progress = progress;
    s_skip = skip;
}

int rsx_warmup_progress(rsx_warmup_state* out)
{
    const rsx_warmup_progress_fn fn = s_progress;
    rsx_warmup_state st;
    memset(&st, 0, sizeof st);
    if (!fn || !fn(&st)) return 0;
    if (out) *out = st;
    return 1;
}

void rsx_warmup_skip(void)
{
    const rsx_warmup_skip_fn fn = s_skip;
    if (fn) fn();
}

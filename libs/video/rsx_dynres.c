/*
 * Dynamic resolution: see rsx_dynres.h.
 *
 * The controller has no clock of its own. It is handed the time each
 * presented frame took and counts every deadline of the policy -- the 0.4 s a
 * slow window must last, the 0.8 s the probe waits, the hold -- in the sum of
 * those times. That is the clock the frame rate itself is measured on, it
 * says nothing when no frame is presented (a pause, a load), and it makes the
 * policy testable on a host with a script of frame times.
 *
 * The second input is the backend's (rsx_dynres_gpu): the GPU's own time per
 * submit, added up per presented frame. The presents say whether the rate the
 * user sees is met; the GPU's time says whether a lower resolution could
 * improve it, and which of the two a failed step is to blame on. A backend
 * that never reports leaves the policy as it was: the presents alone.
 */
#include "rsx_dynres.h"

#include <stdio.h>
#include <stdlib.h>

/* rsx_draw_engine.c: set for a backend to apply pending display settings at
 * its next pump (eng_display_reload, which calls eng_read_scale). Written
 * here from the presenting thread, as a port's settings page already does
 * from its own. */
extern volatile int g_rsx_display_reload;

/* The ladder, as a fraction of RSX_SCALE. Five rungs, because a step the eye
 * can see is not worth making; down to half, which is what a scene twice as
 * expensive as the GPU can afford needs to get back to 60 from 30. */
static const float kLadder[] = { 1.00f, 0.85f, 0.75f, 0.625f, 0.50f };
#define LADDER_N ((int)(sizeof kLadder / sizeof kLadder[0]))

/* Peak width of the moving average: 0.1 a frame, some 10 frames to follow a
 * change of scene, and a single 30 ms frame among 16 ms ones moves it by
 * 1.4 ms. */
#define EMA_ALPHA      0.1

/* The decision window, and how long a sign must last before it is acted on. */
#define WINDOW_MS      500.0
#define DOWN_OVER      1.05          /* the target by more than this ... */
#define DOWN_SUSTAIN_S 0.4           /* ... for this long */
#define UP_UNDER       0.93          /* under it by more than this ... */
#define UP_SUSTAIN_S   2.0           /* ... for this long */
#define STEP_GAP_S     0.35          /* between two steps the same way */

/* The probe: a step down is checked 0.8 s later, and undone when the frames
 * are less than 3% shorter than they were. The hold after that starts at 3 s
 * and doubles while probes keep failing, so a title that is CPU-bound is not
 * pumped down and up every few seconds. */
#define PROBE_S        0.8
#define PROBE_GAIN     0.03
#define HOLD_S         3.0
#define HOLD_MAX_S     60.0

/* The GPU's share of the target's time that makes it the limit. A step down
 * needs the GPU busy with three quarters of the target's time (below that it
 * is idle and the resolution is not what the frame waits for); a step up
 * needs it under 0.85, so the rung the ladder climbs to can pay for itself. */
#define GPU_DOWN_SHARE 0.75
#define GPU_UP_SHARE   0.85

/* A frame longer than this is a hitch -- a load, the settings page, a
 * debugger -- and not the scene's cost. It moves the clock (a hold has to end
 * in real time) and nothing else. */
#define HITCH_MS       250.0

/* The state. s_on is 0/1 once the environment has been read, -1 before. */
static int      s_on = -1;
static float    s_max = 1.0f;        /* RSX_SCALE: the ladder's top */
static float    s_min = 0.5f;        /* RSX_DYNRES_MIN: its floor */
static int      s_bot;               /* the lowest rung s_min allows (0 if none) */
static int      s_step;              /* the rung it is on; 0 is the top */
static volatile float s_cur = 1.0f;  /* the absolute scale the engine renders at */
static int      s_target_fps = 60;
static double   s_target_ms = 1000.0 / 60.0;

/* The measurement and the clock it runs on. */
static double   s_now;               /* seconds, from the frame times */
static double   s_ema;               /* the moving average, ms */
static double   s_win_ms;            /* the window: its frames' times ... */
static int      s_win_n;             /* ... and how many */
static unsigned s_win_id;            /* one a window: at most one step in each */

/* The policy's timers. */
static double   s_down_run, s_up_run;   /* seconds the windows have been slow / fast */
static double   s_last_down = -1e9, s_last_up = -1e9;
static unsigned s_step_win;          /* the window the last step was taken in */
static double   s_hold_until;        /* no step before this (the latch) */
static int      s_fails;             /* probes that bought nothing, in a row */

/* The probe in flight. */
static int      s_probe_pending;
static int      s_probe_step;        /* the rung to come back to */
static double   s_probe_from;        /* the mean that argued for the step */
static double   s_probe_t;           /* when the step was taken */
static double   s_probe_ms;          /* the frames since ... */
static int      s_probe_n;           /* ... and how many */
static double   s_probe_gpu_from;    /* the GPU time at the step, ms; 0 no report */
static double   s_probe_gpu_ms;      /* its time over those frames ... */
static int      s_probe_gpu_n;       /* ... and how many reported */

/* The GPU's own time (rsx_vulkan_encode.inc: a submit's two timestamps). The
 * backend adds it on whichever thread learns it; a presented frame takes the
 * sum of the submits that completed since the last one. */
static volatile float    s_gpu_pend;       /* ms since the last presented frame */
static volatile unsigned s_gpu_seq;        /* samples so far: the reader's liveness test */
static unsigned          s_gpu_seen;       /* s_gpu_seq at the last frame */
static double   s_gpu_frame;               /* the last frame's GPU total, ms */
static double   s_gpu_ema;                 /* its moving average, ms */
static double   s_gpu_at = -1e9;           /* when the last report came, s */

/* The log: a step always, and otherwise at most one line in two seconds. */
static double   s_log_next;

/* RSX_DYNRES_TEST_GAP, ms (0 off): a debug hook for the picture a step makes
 * -- every that long, a step to the other end of the ladder, whatever the
 * frames say. Nothing in a release build: the policy never sets it. */
static double   s_test_gap;
static double   s_test_at;

static void apply(void);

/* ---- the environment ------------------------------------------------------- */

/* "on", "true", "1", "yes", in any case. Anything else -- unset, empty, 0,
 * off -- leaves the port exactly as it was. */
static int word_is_on(const char* v)
{
    static const char* const yes[] = { "1", "on", "true", "yes" };
    if (!v || !*v) return 0;
    for (int k = 0; k < (int)(sizeof yes / sizeof yes[0]); k++) {
        const char* a = v;
        const char* b = yes[k];
        for (; *a && *b; a++, b++) {
            char c = *a;
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            if (c != *b) break;
        }
        if (!*a && !*b) return 1;
    }
    return 0;
}

/* A float from an environment variable, the whole string, inside [lo, hi];
 * `def` when it is unset or not that. */
static float env_float(const char* name, float lo, float hi, float def)
{
    const char* e = getenv(name);
    if (e && *e) {
        char* end = 0;
        const double v = strtod(e, &end);
        while (end && (*end == ' ' || *end == '\t')) end++;
        if (end && !*end && v >= (double)lo && v <= (double)hi) return (float)v;
    }
    return def;
}

/* An integer, the whole string, inside [lo, hi]; 0 when it is not one. */
static int env_int(const char* name, int lo, int hi)
{
    const char* e = getenv(name);
    if (!e || !*e) return 0;
    char* end = 0;
    const long v = strtol(e, &end, 10);
    while (end && (*end == ' ' || *end == '\t')) end++;
    if (!end || *end || v < (long)lo || v > (long)hi) return 0;
    return (int)v;
}

/* The rungs s_max and s_min allow: the bottom is the lowest one s_min does
 * not cut into, and the step stays inside them. */
static void ladder_range(void)
{
    s_bot = 0;
    for (int i = 1; i < LADDER_N; i++)
        if (s_max * kLadder[i] >= s_min - 1e-4f) s_bot = i;
    if (s_step > s_bot) s_step = s_bot;
    if (s_step < 0) s_step = 0;
}

static void read_env(void)
{
    s_on = word_is_on(getenv("RSX_DYNRES"));
    if (!s_on) return;
    s_max = env_float("RSX_SCALE", 0.25f, 8.0f, 1.0f);         /* as eng_read_scale */
    s_min = env_float("RSX_DYNRES_MIN", 0.1f, 8.0f, 0.5f);
    s_step = 0;
    ladder_range();
    /* The target: RSX_DYNRES_FPS; else the port's own cap when it is a frame
     * rate (DOD3_FPS=adaptive and uncapped are not one, and 60 is the rate a
     * phone display runs at); else 60. Below 24 a cap is a cutscene's, not a
     * rate to hold. */
    int fps = env_int("RSX_DYNRES_FPS", 1, 1000);
    if (!fps) fps = env_int("DOD3_FPS", 24, 1000);
    if (!fps) fps = 60;
    s_target_fps = fps;
    s_target_ms = 1000.0 / (double)fps;
    s_test_gap = (double)env_float("RSX_DYNRES_TEST_GAP", 0.0f, 60000.0f, 0.0f);
    s_log_next = 0.0;                      /* the first window reports */
    apply();
}

/* The engine re-reads its settings on every display reload, and that is where
 * a new RSX_SCALE arrives when the settings page changes it while the title
 * runs. The ladder's top moves with it, on the rung the controller is on, so
 * a run that has stepped to 0.75 of 1.0 is at 0.75 of 1.5 after the change. */
static void refresh_max(void)
{
    const float m = env_float("RSX_SCALE", 0.25f, 8.0f, 1.0f);
    const float lo = env_float("RSX_DYNRES_MIN", 0.1f, 8.0f, 0.5f);
    if (m == s_max && lo == s_min) return;
    s_max = m;
    s_min = lo;
    ladder_range();
    apply();
    /* A different pixel count is a different measurement: the frames before
     * the change say nothing about the frames after it, and a step taken
     * across it would be probed on a scene it never stepped on. So the
     * window, the average, the runs and the probe start again. */
    s_win_ms = 0.0;
    s_win_n = 0;
    s_ema = 0.0;
    s_gpu_ema = 0.0;
    s_down_run = s_up_run = 0.0;
    s_probe_pending = 0;
}

int rsx_dynres_active(void)
{
    if (s_on < 0) read_env();
    return s_on;
}

/* RSX_DYNRES, RSX_DYNRES_FPS, RSX_DYNRES_MIN or RSX_SCALE changed while the
 * title ran (a port's settings page, the Android drawer): the environment is
 * read again on the next question, from the top rung, and nothing the frames
 * before the change said is carried over -- they were the other setting's.
 * The caller then has the renderer re-read its scale (g_rsx_display_reload). */
void rsx_dynres_reload(void)
{
    s_on = -1;
    s_cur = 1.0f;
    s_step = 0;
    s_bot = 0;
    s_max = 1.0f;
    s_min = 0.5f;
    s_now = 0.0;
    s_ema = 0.0;
    s_win_ms = 0.0;
    s_win_n = 0;
    s_win_id = 0;
    s_step_win = 0;
    s_down_run = s_up_run = 0.0;
    s_last_down = s_last_up = -1e9;
    s_hold_until = 0.0;
    s_fails = 0;
    s_probe_pending = 0;
    s_probe_t = 0.0;
    s_probe_ms = 0.0;
    s_probe_n = 0;
    s_probe_gpu_from = 0.0;
    s_probe_gpu_ms = 0.0;
    s_probe_gpu_n = 0;
    s_gpu_pend = 0.0f;
    s_gpu_seen = s_gpu_seq;
    s_gpu_frame = 0.0;
    s_gpu_ema = 0.0;
    s_gpu_at = -1e9;
    s_test_gap = 0.0;
    s_test_at = 0.0;
    s_log_next = 0.0;
}

float rsx_dynres_scale(void)
{
    if (s_on < 0) read_env();
    if (!s_on) return 0.0f;      /* off: the engine keeps RSX_SCALE */
    refresh_max();
    return s_cur;
}

/* ---- the policy ------------------------------------------------------------ */

/* The rung as an absolute scale, and the engine told to take it. */
static void apply(void)
{
    float v = s_max * kLadder[s_step];
    if (v < s_min) v = s_min;
    if (v > s_max) v = s_max;
    s_cur = v;
}

/* Is a backend reporting the GPU's time, recently enough to decide on? A
 * backend that never calls rsx_dynres_gpu leaves s_gpu_at at its sentinel and
 * the present spacing decides on its own, as it always did. */
static int gpu_fresh(void)
{
    return s_gpu_ema > 0.0 && s_gpu_at > -1e8 && s_now - s_gpu_at <= 0.5;
}

/* A presented frame: the submits the backend reported since the last one are
 * that frame's GPU time. A sample that lands between these two reads may be
 * counted with the next frame -- one submit of a frame's several does not
 * move a decision taken over half a second. */
static void take_gpu(void)
{
    const unsigned seq = s_gpu_seq;
    const double pend = (double)s_gpu_pend;
    s_gpu_pend = 0.0f;
    if (seq == s_gpu_seen) return;         /* nothing reported: the last reading ages */
    s_gpu_seen = seq;
    s_gpu_frame = pend;
    s_gpu_at = s_now;
    s_gpu_ema = s_gpu_ema > 0.0 ? s_gpu_ema + (pend - s_gpu_ema) * EMA_ALPHA : pend;
    if (s_probe_pending) {
        s_probe_gpu_ms += pend;
        s_probe_gpu_n++;
    }
}

/* No step for a while: longer each time the controller decides there is
 * nothing to be won. The latch and the idle GPU share it. */
static double latch_hold(void)
{
    double hold = HOLD_S;
    if (s_fails < 8) s_fails++;
    for (int i = 1; i < s_fails && hold < HOLD_MAX_S; i++) hold *= 2.0;
    if (hold > HOLD_MAX_S) hold = HOLD_MAX_S;
    s_hold_until = s_now + hold;
    s_down_run = s_up_run = 0.0;
    return hold;
}

static void log_scale(double avg)
{
    if (!(avg > 0.0)) avg = s_ema;
    fprintf(stderr, "[dynres] scale %.2f (avg %.1f ms, %.1f fps, target %d)\n",
            (double)s_cur, avg, avg > 0.0 ? 1000.0 / avg : 0.0, s_target_fps);
    s_log_next = s_now + 2.0;
}

/* A step: the new rung, the backend told (it applies the scale at its next
 * pump, on the window thread -- eng_rescale there rebuilds what depends on
 * it), and a line, which every step gets. */
static void note_step(double avg)
{
    apply();
    g_rsx_display_reload = 1;
    s_step_win = s_win_id;
    log_scale(avg);
}

static void step_down(double avg)
{
    s_probe_step = s_step;             /* where to come back to */
    s_step++;                          /* the index grows as the scale falls */
    s_down_run = s_up_run = 0.0;
    s_last_down = s_now;
    s_probe_from = avg;
    s_probe_t = s_now;
    s_probe_ms = 0.0;
    s_probe_n = 0;
    s_probe_gpu_from = gpu_fresh() ? s_gpu_ema : 0.0;
    s_probe_gpu_ms = 0.0;
    s_probe_gpu_n = 0;
    s_probe_pending = 1;
    note_step(avg);
}

static void step_up(double avg)
{
    s_step--;                          /* towards the top */
    s_down_run = s_up_run = 0.0;
    s_last_up = s_now;
    s_fails = 0;                       /* the ladder is being used: nothing to hold back */
    note_step(avg);
}

/* 0.8 s after a step down: did it buy anything? The frame average decides --
 * that is what the user sees -- and the GPU time says what it was that did
 * not improve. */
static void probe_done(void)
{
    const double after = s_probe_n ? s_probe_ms / (double)s_probe_n : s_ema;
    const double gpu_after = s_probe_gpu_n ? s_probe_gpu_ms / (double)s_probe_gpu_n : 0.0;
    const int frame_better = s_probe_from > 0.0 && after > 0.0 &&
                             (s_probe_from - after) >= PROBE_GAIN * s_probe_from;
    const int gpu_better = s_probe_gpu_from > 0.0 && gpu_after > 0.0 &&
                           gpu_after < s_probe_gpu_from * (1.0 - PROBE_GAIN);
    s_probe_pending = 0;
    if (frame_better) {
        s_fails = 0;                   /* the frames are shorter: keep the rung */
        return;
    }
    /* The frames did not shorten. The GPU's time says what to do next: while
     * it is still over the target's time the GPU is still the limit -- the
     * frames cannot fit the next refresh either -- and the ladder goes on
     * down (a rung that lowers the GPU's work but lands on the same refresh
     * is progress the eye cannot see yet). */
    if (gpu_better && gpu_after > s_target_ms) {
        fprintf(stderr, "[dynres] the frame held at %.1f ms but the GPU fell %.0f%%, to %.1f ms, "
                        "still over the %.1f ms target: down again\n",
                after, 100.0 * (s_probe_gpu_from - gpu_after) / s_probe_gpu_from, gpu_after, s_target_ms);
        s_down_run = s_up_run = 0.0;
        s_fails = 0;
        return;
    }
    /* Nothing more to be won at this rung, however the reason reads. Undo the
     * step, and leave the resolution alone for a while -- longer each time,
     * because a title that is limited by something else is limited in the
     * next scene too, and probing every 4 s would pump the picture. */
    {
        const double gain0 = s_probe_from > 0.0 ? 100.0 * (s_probe_from - after) / s_probe_from : 0.0;
        const double gain = gain0 > -0.05 && gain0 < 0.05 ? 0.0 : gain0;   /* -0.0% reads badly */
        const double gpu_gain = s_probe_gpu_from > 0.0
                              ? 100.0 * (s_probe_gpu_from - gpu_after) / s_probe_gpu_from : 0.0;
        s_step = s_probe_step;
        note_step(after);              /* the window it lands in is taken by this */
        s_down_run = s_up_run = 0.0;
        {
            const double hold = latch_hold();
            if (gpu_after <= 0.0) {    /* no report: the frames are all there is to go on */
                fprintf(stderr, "[dynres] the step bought %.1f%%, below the %.0f%% that pays for it: "
                                "CPU-bound, held %.0f s\n", gain, PROBE_GAIN * 100.0, hold);
            } else if (gpu_after <= s_target_ms) {
                /* The GPU has the room now and the frames still take as long:
                 * they are waiting for the display's cadence (a FIFO present
                 * at 60 or 120 Hz shows 1, 2 or 3 refreshes and nothing else)
                 * or for the CPU. */
                fprintf(stderr, "[dynres] the frame did not shorten (%.1f%%) though the GPU fell to %.1f ms "
                                "of a %.1f ms target: the CPU or the display is the limit, held %.0f s\n",
                        gain, gpu_after, s_target_ms, hold);
            } else {
                /* Over the target and not faster either: the pixels are not
                 * what this GPU is spending its time on. */
                fprintf(stderr, "[dynres] the step bought %.1f%% of the frame and %.1f%% of the GPU's time, "
                                "both still short: CPU-bound, held %.0f s\n", gain, gpu_gain, hold);
            }
        }
    }
}

/* Once a window: the mean of its frames against the target, and the step that
 * follows from it -- if the sign has lasted and the rung is there. */
static void decide(void)
{
    const double span = s_win_ms * 1e-3;
    const double avg = s_win_n ? s_win_ms / (double)s_win_n : s_ema;
    s_win_ms = 0.0;
    s_win_n = 0;
    s_win_id++;

    if (avg > s_target_ms * DOWN_OVER) { s_down_run += span; s_up_run = 0.0; }
    else if (avg < s_target_ms * UP_UNDER) { s_up_run += span; s_down_run = 0.0; }
    else { s_down_run = s_up_run = 0.0; }      /* the band: the scale is left alone */

    /* A probe in flight is measuring this very thing, and during the hold the
     * answer is already known: no step, and no credit towards the next one
     * either, so it takes 0.4 s of fresh slow windows after the hold. */
    if (s_probe_pending || s_now < s_hold_until) {
        s_down_run = s_up_run = 0.0;
        if (s_now >= s_log_next) log_scale(avg);
        return;
    }
    /* One step a window at most: the probe's restore is often the step of
     * the window it lands in, and the next window is 0.5 s away. */
    if (s_step_win != s_win_id) {
        const int gpu = gpu_fresh();
        if (s_step < s_bot && s_down_run >= DOWN_SUSTAIN_S && s_now - s_last_down >= STEP_GAP_S) {
            if (gpu && s_gpu_ema <= GPU_DOWN_SHARE * s_target_ms) {
                /* The visible rate misses but the GPU is idle: the CPU, the
                 * FIFO walk or the display's cadence, and no rung of the
                 * ladder shortens any of them. The latch, without a step to
                 * undo. */
                const double hold = latch_hold();
                fprintf(stderr, "[dynres] no step: the GPU did %.1f ms of a %.1f ms target, "
                                "the CPU or the display is the limit, held %.0f s\n",
                        s_gpu_ema, s_target_ms, hold);
            } else {
                step_down(avg);
            }
        } else if (s_step > 0 && s_up_run >= UP_SUSTAIN_S && s_now - s_last_up >= STEP_GAP_S) {
            /* A higher rung only if the GPU has the room for it: a run held
             * by the display or the CPU would climb into a resolution it
             * cannot pay for, and be stepped down again. */
            if (gpu && s_gpu_ema >= GPU_UP_SHARE * s_target_ms)
                s_up_run = 0.0;
            else
                step_up(avg);
        }
    }
    if (s_now >= s_log_next) log_scale(avg);
}

void rsx_dynres_frame(double frame_ms)
{
    if (s_on < 0) read_env();
    if (!s_on) return;                 /* off: one compare a frame, and nothing else */
    if (!(frame_ms > 0.0)) return;

    /* The clock, whoever is measuring: a hitch moves it and is not measured. */
    const int hitch = frame_ms > HITCH_MS;
    s_now += (hitch ? HITCH_MS : frame_ms) * 1e-3;
    /* The submits that completed since the last present: this frame's GPU. */
    take_gpu();
    if (hitch) {
        s_win_ms = 0.0;                /* the window starts again after it ... */
        s_win_n = 0;
        s_down_run = s_up_run = 0.0;   /* ... and it is not the scene being slow ... */
        s_probe_pending = 0;           /* ... nor a probe's answer */
        return;
    }

    /* The debug hook: a step, both ways, as regular as a clock -- so a
     * recording of a scene no one is moving in shows what a step costs the
     * picture. Taken before this frame is measured and not counted in it. */
    if (s_test_gap > 0.0 && s_now >= s_test_at) {
        s_test_at = s_now + s_test_gap * 1e-3;
        s_step = s_step == 0 ? s_bot : 0;
        note_step(s_ema);
        return;
    }

    if (!(s_ema > 0.0)) s_ema = frame_ms;
    else s_ema += (frame_ms - s_ema) * EMA_ALPHA;
    s_win_ms += frame_ms;
    s_win_n++;

    if (s_probe_pending) {
        s_probe_ms += frame_ms;
        s_probe_n++;
        if (s_now - s_probe_t >= PROBE_S) probe_done();
    }
    if (s_win_ms >= WINDOW_MS) decide();
}

/* A submit's GPU time, from the backend. Several may be reported between two
 * presents, and they are added up: a frame's cost is all of its submits. The
 * engine learns a submit's time when its fence signals (or when the next
 * command buffer needs the slot), so a report can arrive a frame or two after
 * the frame it belongs to; over the half-second a decision is taken on, that
 * lag does not matter. Any thread; nothing when the controller is off. */
void rsx_dynres_gpu(double gpu_ms)
{
    if (s_on <= 0) return;             /* off (or no presented frame yet): a return */
    if (!(gpu_ms > 0.0) || gpu_ms > 1000.0) return;   /* not a submit's time */
    s_gpu_pend = (float)((double)s_gpu_pend + gpu_ms);
    s_gpu_seq++;                       /* the reader's liveness test */
}

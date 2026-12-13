/*
 * Dynamic resolution.
 *
 * The internal render scale (RSX_SCALE, rsx_vulkan_engine.c eng_read_scale)
 * is a fixed number a port picks once: it holds 60 fps on the phone it was
 * tuned on and loses it on the scene after, or on the one before, and the
 * user is left to find the setting that is low enough for the worst of them.
 * This is the controller that sets it while the title runs: down a rung when
 * the frames come too slowly, up one when they come with room to spare, and
 * a latch for the case that no rung helps -- the frames are not waiting for
 * the GPU, and the resolution is not what to change.
 *
 *   RSX_DYNRES=1        on (on/true/yes accepted); unset or 0: off, and the
 *                       port behaves exactly as it did (one early return a
 *                       presented frame, and no clock read)
 *   RSX_SCALE=<f>       the ladder's maximum (1.0 unset, as before); the
 *                       steps are 1, 0.85, 0.75, 0.625 and 0.5 of it
 *   RSX_DYNRES_MIN=<f>  the lowest scale the ladder may reach (0.5 unset)
 *   RSX_DYNRES_FPS=<n>  the frame rate to aim for (unset: DOD3_FPS when it is
 *                       a number of at least 24, else 60)
 *
 * What it measures, and why the numbers are what they are:
 *
 *   - The time between presented frames, as the presenting thread sees it.
 *     An exponential moving average (0.1 a frame) follows the scene, and a
 *     0.5 s window's mean is what a decision is taken on, so one long frame
 *     (a shader built, a texture uploaded) never moves the scale.
 *   - Down when the window's mean is more than 5% over the target for 0.4 s;
 *     up when it is more than 7% under it for 2.0 s. The band between the two
 *     is where the scale is left alone: 5% over costs a frame in twenty, 7%
 *     under is a frame in fourteen to spare, and a scene sitting between them
 *     is not worth a step, which is what keeps the ladder still. At most one
 *     step a window, and 0.35 s between two steps the same way.
 *   - A step down is a guess, and it is checked: 0.8 s later, if the frames
 *     are not at least 3% shorter than the average that argued for it, the
 *     step is undone and no step is taken for 3 s (6 s, 12 s ... while it
 *     keeps happening). A lower resolution that buys nothing means the CPU --
 *     the guest threads, the FIFO walk, the present -- is the limit, and
 *     every step down from there only blurs the picture for the same frame
 *     rate. See "the latch", below.
 *
 * V-sync and the present's quantization: with a 60 Hz FIFO present the frames
 * are shown every 1, 2 or 3 refreshes and no other spacing exists, so the
 * measurement can read 16.7 ms or 33.3 ms and nothing between. An average
 * over a window is then a mixture of those two, which is why the thresholds
 * are a band and not a comparison against the target: 16.7 ms against a
 * 16.7 ms target is 0% under the target, never 7%, so a vsynced run cannot
 * step up on it (it does not need to: a frame that makes its refresh is
 * already as good as it gets), and a run that is losing every other refresh
 * reads 25 ms or 33 ms and steps down, which is right. But the spacing alone
 * cannot say whether the refresh it lost was lost to the GPU or to the CPU,
 * and on a 120 Hz panel capped at 60 it can read 25 ms with the GPU idle:
 * stepping the resolution down there changes nothing at all.
 *
 * So the backend also reports the GPU's own time (rsx_dynres_gpu): the
 * Vulkan engine's per-submit timestamps, which the controller adds up per
 * presented frame. While that reading is fresh -- a report under 0.5 s old --
 * it decides whose limit the frame is on:
 *   - a step down needs the frames to miss the target and the GPU to be busy
 *     with at least 0.75 of the target's time. Below that the GPU is idle,
 *     no resolution will make the frames arrive sooner, and the controller
 *     does what the latch does -- holds, without a step to undo;
 *   - a step up needs the frames to be under the target and the GPU under
 *     0.85 of it, so a display-capped or CPU-limited run does not climb into
 *     a resolution it cannot afford;
 *   - a probe that found no gain asks the GPU time which it was: while the
 *     GPU's time is still over the target's the GPU is still the limit and
 *     the ladder goes on down a rung (one that lowers the GPU's work but
 *     lands on the same refresh is progress the eye has not been shown yet);
 *     once the GPU has the room and the frames take as long anyway, they are
 *     waiting for the display's cadence or the CPU, and the step is undone
 *     and held. A GPU that did not get faster either is the CPU's.
 * With no report -- another backend, or one that never calls it -- the
 * present spacing decides alone, exactly as it did before.
 *
 * The latch's recovery: after the hold (3 s at first, doubled each time a
 * probe fails again, to a minute) the ordinary rules resume, and a scene
 * that has become GPU-bound again -- the camera in a corridor rather than
 * over the city -- steps down on the next 0.4 s of slow windows and keeps
 * the step this time, which clears the count. So the scale follows the scene
 * both ways; the doubling only stops a title that is CPU-bound everywhere
 * from being pumped down and back up every few seconds for no gain.
 *
 * rsx_dynres_frame() is called from the thread that presents, once a frame,
 * with the time since the last one. rsx_dynres_gpu() from whichever thread
 * the backend learns a submit's time on. The other two may be called from any
 * thread. Nothing here allocates, sleeps or takes a lock.
 */
#ifndef PS3RECOMP_RSX_DYNRES_H
#define PS3RECOMP_RSX_DYNRES_H

#ifdef __cplusplus
extern "C" {
#endif

/* One presented frame took `frame_ms` milliseconds (the spacing of the
 * presents, from the presenting thread). Cheap, and a return when the
 * controller is off. */
void rsx_dynres_frame(double frame_ms);

/* The GPU's own time for a submit that has completed, milliseconds, from the
 * backend (the Vulkan engine's per-submit timestamps). The controller adds a
 * frame's submits up and, while a reading is fresh, uses it to tell a GPU
 * that is the limit from a display or a CPU that is; the presents still
 * decide whether the visible rate is met. Cheap, any thread, any time
 * between presents; a value that is not a positive number under 1000 ms is
 * ignored. Off, a return. */
void rsx_dynres_gpu(double gpu_ms);

/* The scale to render at -- an absolute value, RSX_SCALE times the rung the
 * controller is on -- or 0 when dynamic resolution is off. Called by a
 * backend when it applies its settings (eng_read_scale), on that thread; a
 * run-time change of RSX_SCALE is taken there too. */
float rsx_dynres_scale(void);

/* On (RSX_DYNRES). Read once, from the environment, on the first call. */
int rsx_dynres_active(void);

/* Its settings (RSX_DYNRES, RSX_DYNRES_FPS, RSX_DYNRES_MIN, RSX_SCALE) set
 * while the title runs: everything is read again, from the top rung, the next
 * time a frame is presented. The caller then has the renderer re-read its
 * scale (g_rsx_display_reload). */
void rsx_dynres_reload(void);

#ifdef __cplusplus
}
#endif

#endif

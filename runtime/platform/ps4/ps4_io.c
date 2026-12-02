/*
 * ps3recomp - the PlayStation 4 as the host: the pad and the sound.
 *
 * The console's own services (ps4_sys.h). A controller belongs to a signed-in
 * user and is opened for that user; its report has the buttons in the PS3's
 * own bit layout, OPTIONS where START was, with no SELECT a title can read
 * (the system keeps SHARE): the touch pad's click takes its place, as on the
 * PlayStation 5. The top bit of the buttons says the shell has the pad. The
 * sound is one output of interleaved 16-bit stereo at 48 kHz that takes 256
 * frames a call and blocks while it plays them, so a thread of its own feeds
 * it from a ring the mixer fills.
 *
 * The PlayStation 5's file (ps5/ps5_io.c) is the same services under the
 * same names. Three things differ here: the pad is read with scePadReadState
 * (its state now, which is all cellPad asks for) where that one drains
 * scePadRead's queue; there is no scePadSetVibrationMode, the DualShock 4
 * having the two motors only; and the pad reports itself as a PS4 one.
 */
#if defined(__ORBIS__) || defined(__OPENORBIS__)

#include "../host_console.h"
#include "ps4_sys.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* ---- the pad ------------------------------------------------------------------ */

/* The report: 120 bytes, of which the head and one flag are read. */
struct ps4_pad_sample {
    uint32_t buttons;
    uint8_t  lx, ly, rx, ry, l2, r2;
    uint8_t  reserved[66];      /* orientation, acceleration, the touch pad */
    uint8_t  connected;
    uint8_t  remaining[43];     /* the time stamp, the extension unit, counts */
};
_Static_assert(sizeof(struct ps4_pad_sample) == 120, "the console's pad reports are 120 bytes");
_Static_assert(__builtin_offsetof(struct ps4_pad_sample, connected) == 76, "the connected flag is byte 76");

#define PS4_PAD_TOUCH_PAD    0x00100000u
#define PS4_PAD_INTERCEPTED  0x80000000u   /* the shell has the pad: not input for the title */
#define PS4_PAD_BUTTONS      0x0000FFFEu   /* the bits laid out as the PS3's */
#define PS4_PAD_TRIGGER      24            /* an analog trigger this far in is its button too */
#define PS4_PAD_HOST_KIND    3             /* CELL_PAD_HOST_PS4 */

static int      s_pad_service;      /* 0 not tried, 1 up, -1 none */
static int32_t  s_pad_user = -1;
static int32_t  s_pad_handle = -1;
static uint64_t s_pad_retry_ms;

static uint64_t io_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* The pad of the user who started the title. A failed open is tried again,
 * at most once a second: the pad may be switched on after the title. */
static int pad_open(void)
{
    if (s_pad_handle >= 0) return 1;
    const uint64_t now = io_now_ms();
    if (s_pad_retry_ms && now - s_pad_retry_ms < 1000) return 0;
    s_pad_retry_ms = now ? now : 1;
    if (s_pad_service == 0) {
        (void)ps4_user_service_initialize(NULL);
        if (ps4_user_service_get_initial_user(&s_pad_user) < 0 || ps4_pad_init() < 0) {
            fprintf(stderr, "[pad] no user or no pad service\n");
            s_pad_service = -1;
            return 0;
        }
        s_pad_service = 1;
    }
    if (s_pad_service < 0) return 0;
    int32_t handle = ps4_pad_open(s_pad_user, 0, 0, NULL);
    if (handle < 0) handle = ps4_pad_get_handle(s_pad_user, 0, 0);   /* one this process already holds */
    if (handle < 0) return 0;
    s_pad_handle = handle;
    fprintf(stderr, "[pad] opened for user %d\n", (int)s_pad_user);
    return 1;
}

int ps3_console_pad_read(int port, ps3_console_pad* pad)
{
    memset(pad, 0, sizeof *pad);
    pad->lx = pad->ly = pad->rx = pad->ry = 128;
    if (port != 0 || !pad_open()) return 0;

    struct ps4_pad_sample s;
    memset(&s, 0, sizeof s);
    if (ps4_pad_read_state(s_pad_handle, &s) < 0 || !s.connected) return 0;
    pad->connected = 1;
    pad->kind = PS4_PAD_HOST_KIND;
    if (s.buttons & PS4_PAD_INTERCEPTED) return 1;   /* the shell's: at rest for the title */

    uint16_t buttons = (uint16_t)(s.buttons & PS4_PAD_BUTTONS);
    if (s.buttons & PS4_PAD_TOUCH_PAD) buttons |= PS3_CONSOLE_PAD_SELECT;
    if (s.l2 > PS4_PAD_TRIGGER) buttons |= PS3_CONSOLE_PAD_L2;
    if (s.r2 > PS4_PAD_TRIGGER) buttons |= PS3_CONSOLE_PAD_R2;
    pad->buttons = buttons;
    pad->lx = s.lx; pad->ly = s.ly; pad->rx = s.rx; pad->ry = s.ry;
    pad->l2 = s.l2; pad->r2 = s.r2;
    return 1;
}

void ps3_console_pad_rumble(int port, int small_on, uint8_t large)
{
    if (port != 0 || s_pad_handle < 0) return;
    const uint8_t motors[2] = { large, (uint8_t)(small_on ? 255 : 0) };   /* the large one, the small one */
    (void)ps4_pad_set_vibration(s_pad_handle, motors);
}

/* ---- the sound ---------------------------------------------------------------- */

#define AUDIO_GRAIN   256u
#define AUDIO_RING    (AUDIO_GRAIN * 32u)     /* frames: 170 ms; a power of two */
#define AUDIO_S16_STEREO 1

static int32_t   s_audio_port = -1;
static pthread_t s_audio_thread;
static volatile int s_audio_running;
static int16_t   s_audio_ring[AUDIO_RING * 2];
static volatile uint32_t s_audio_head, s_audio_tail;   /* frames written, frames played */

static void* audio_main(void* unused)
{
    (void)unused;
    static int16_t grain[AUDIO_GRAIN * 2] __attribute__((aligned(64)));
    unsigned errors = 0;
    while (s_audio_running) {
        /* A whole grain or silence: part of one would play as a click, and
         * silence keeps the output's clock running. */
        const uint32_t tail = s_audio_tail;
        const uint32_t have = __atomic_load_n(&s_audio_head, __ATOMIC_ACQUIRE) - tail;
        if (have >= AUDIO_GRAIN) {
            for (uint32_t i = 0; i < AUDIO_GRAIN; i++) {
                const int16_t* f = &s_audio_ring[((tail + i) & (AUDIO_RING - 1)) * 2];
                grain[i * 2] = f[0]; grain[i * 2 + 1] = f[1];
            }
            __atomic_store_n(&s_audio_tail, tail + AUDIO_GRAIN, __ATOMIC_RELEASE);
        } else {
            memset(grain, 0, sizeof grain);
        }
        /* Blocks for one grain: this is what paces the thread. */
        if (ps4_audio_out_output(s_audio_port, grain) < 0) {
            if (errors++ == 0) fprintf(stderr, "[audio] sceAudioOutOutput failed\n");
            ps4_usleep(5000);
        }
    }
    (void)ps4_audio_out_output(s_audio_port, NULL);   /* the grain still queued */
    return NULL;
}

int ps3_console_audio_open(void)
{
    if (s_audio_port >= 0) return 0;
    /* "Already initialised" is a negative code too; the open below is what
     * says whether there is an output. */
    const int init = ps4_audio_out_init();
    /* the main output for the system's user, 256 frames a call, 48 kHz, 16-bit stereo */
    const int port = ps4_audio_out_open(PS4_USER_ID_SYSTEM, 0, 0, AUDIO_GRAIN, 48000, AUDIO_S16_STEREO);
    if (port < 0) {
        fprintf(stderr, "[audio] sceAudioOutOpen: 0x%08x (sceAudioOutInit: 0x%08x)\n", (unsigned)port, (unsigned)init);
        return -1;
    }
    s_audio_port = port;
    s_audio_head = s_audio_tail = 0;
    s_audio_running = 1;
    if (pthread_create(&s_audio_thread, NULL, audio_main, NULL) != 0) {
        s_audio_running = 0;
        ps4_audio_out_close(port);
        s_audio_port = -1;
        return -1;
    }
    return 0;
}

void ps3_console_audio_close(void)
{
    if (s_audio_port < 0) return;
    s_audio_running = 0;
    pthread_join(s_audio_thread, NULL);
    ps4_audio_out_close(s_audio_port);
    s_audio_port = -1;
}

void ps3_console_audio_submit(const float* samples, uint32_t frames)
{
    if (s_audio_port < 0) return;
    const uint32_t head = s_audio_head;
    const uint32_t room = AUDIO_RING - (head - __atomic_load_n(&s_audio_tail, __ATOMIC_ACQUIRE));
    if (frames > room) frames = room;   /* what does not fit is dropped */
    for (uint32_t i = 0; i < frames; i++) {
        int16_t* f = &s_audio_ring[((head + i) & (AUDIO_RING - 1)) * 2];
        for (int c = 0; c < 2; c++) {
            float v = samples[i * 2 + c] * 32767.0f;
            if (!(v == v)) v = 0.0f;                 /* a NaN from the mixer is silence */
            if (v > 32767.0f) v = 32767.0f;
            if (v < -32768.0f) v = -32768.0f;
            f[c] = (int16_t)v;
        }
    }
    __atomic_store_n(&s_audio_head, head + frames, __ATOMIC_RELEASE);
}

uint32_t ps3_console_audio_queued(void)
{
    return __atomic_load_n(&s_audio_head, __ATOMIC_ACQUIRE) - __atomic_load_n(&s_audio_tail, __ATOMIC_ACQUIRE);
}

#else
typedef int ps3recomp_ps4_io_unused;
#endif /* __ORBIS__ */

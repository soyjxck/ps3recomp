/*
 * ps3recomp - the PlayStation 5 as the host: the pad and the sound.
 *
 * The console's own services, which no SDK header declares. The pad's sample
 * and the calls are as the homebrew titles built on the payload SDK use them:
 * a controller belongs to a signed-in user and is opened for that user; a
 * sample is 120 bytes with the buttons in the PS3's own bit layout (OPTIONS
 * where START was, the touch pad's click taking SELECT's place here); the
 * top bit of the buttons says the shell has the pad. The sound is one output
 * of interleaved 16-bit stereo at 48 kHz that takes 256 frames a call and
 * blocks while it plays them, so a thread of its own feeds it.
 */
#if defined(__PROSPERO__)

#include "../host_console.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

int sceUserServiceInitialize(const void* params);
int sceUserServiceGetInitialUser(int32_t* user_id);
int scePadInit(void);
int scePadOpen(int32_t user_id, int32_t port_type, int32_t index, const void* params);
int scePadGetHandle(int32_t user_id, int32_t port_type, int32_t index);
int scePadRead(int32_t handle, void* samples, int32_t capacity);
int scePadSetVibrationMode(int32_t handle, int32_t mode);
int scePadSetVibration(int32_t handle, const void* vibration);
int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user, int32_t type, int32_t index, uint32_t grain, uint32_t rate, uint32_t format);
int sceAudioOutOutput(int32_t port, const void* samples);
int sceAudioOutClose(int32_t port);
int sceKernelUsleep(uint32_t microseconds);

/* ---- the pad ------------------------------------------------------------------ */

struct ps5_pad_sample {
    uint32_t buttons;
    uint8_t  lx, ly, rx, ry, l2, r2;
    uint8_t  reserved[66];
    int32_t  connected;
    uint64_t timestamp_us;
    uint8_t  extension[16];
    uint8_t  connected_count;
    uint8_t  remaining[15];
};
_Static_assert(sizeof(struct ps5_pad_sample) == 120, "the console's pad samples are 120 bytes");

#define PS5_PAD_TOUCH_PAD    0x00100000u
#define PS5_PAD_INTERCEPTED  0x80000000u   /* the shell has the pad: not input for the title */
#define PS5_PAD_BUTTONS      0x0000FFFEu   /* the bits laid out as the PS3's */
#define PS5_PAD_RUMBLE_MOTORS 2            /* the two-motor mode (the other is the haptics) */
#define PS5_PAD_HOST_KIND    4             /* CELL_PAD_HOST_PS5 */

static int      s_pad_service;      /* 0 not tried, 1 up, -1 none */
static int32_t  s_pad_user = -1;
static int32_t  s_pad_handle = -1;
static uint64_t s_pad_retry_ms;
static struct ps5_pad_sample s_pad_last;

static uint64_t io_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void pad_rest(struct ps5_pad_sample* s)
{
    memset(s, 0, sizeof *s);
    s->lx = s->ly = s->rx = s->ry = 128;
}

/* The pad of the user who started the title. The service can come up after
 * the title does, so a failed open is tried again, at most once a second. */
static int pad_open(void)
{
    if (s_pad_handle >= 0) return 1;
    const uint64_t now = io_now_ms();
    if (s_pad_retry_ms && now - s_pad_retry_ms < 1000) return 0;
    s_pad_retry_ms = now ? now : 1;
    if (s_pad_service == 0) {
        (void)sceUserServiceInitialize(NULL);
        if (sceUserServiceGetInitialUser(&s_pad_user) < 0 || scePadInit() < 0) {
            fprintf(stderr, "[pad] no user or no pad service\n");
            s_pad_service = -1;
            return 0;
        }
        s_pad_service = 1;
        pad_rest(&s_pad_last);
    }
    if (s_pad_service < 0) return 0;
    int32_t handle = scePadOpen(s_pad_user, 0, 0, NULL);
    if (handle < 0) handle = scePadGetHandle(s_pad_user, 0, 0);   /* one this process already holds */
    if (handle < 0) return 0;
    s_pad_handle = handle;
    fprintf(stderr, "[pad] opened for user %d, rumble mode %d\n", (int)s_pad_user,
            scePadSetVibrationMode(handle, PS5_PAD_RUMBLE_MOTORS));
    return 1;
}

int ps3_console_pad_read(int port, ps3_console_pad* pad)
{
    memset(pad, 0, sizeof *pad);
    pad->lx = pad->ly = pad->rx = pad->ry = 128;
    if (port != 0 || !pad_open()) return 0;

    /* Every sample since the last read, oldest first: the newest that is the
     * title's own is the pad's state. */
    static struct ps5_pad_sample samples[64];
    const int count = scePadRead(s_pad_handle, samples, 64);
    if (count < 0) { s_pad_last.connected = 0; return 0; }
    for (int i = 0; i < count && i < 64; i++) {
        if (!samples[i].connected) { pad_rest(&s_pad_last); continue; }
        if (samples[i].buttons & PS5_PAD_INTERCEPTED) {
            /* the shell's: let go of everything rather than hold what was down */
            pad_rest(&s_pad_last); s_pad_last.connected = 1;
            continue;
        }
        s_pad_last = samples[i];
    }
    if (!s_pad_last.connected) return 0;

    const struct ps5_pad_sample* s = &s_pad_last;
    uint16_t buttons = (uint16_t)(s->buttons & PS5_PAD_BUTTONS);
    if (s->buttons & PS5_PAD_TOUCH_PAD) buttons |= PS3_CONSOLE_PAD_SELECT;
    if (s->l2 > 24) buttons |= PS3_CONSOLE_PAD_L2;
    if (s->r2 > 24) buttons |= PS3_CONSOLE_PAD_R2;
    pad->connected = 1;
    pad->kind = PS5_PAD_HOST_KIND;
    pad->buttons = buttons;
    pad->lx = s->lx; pad->ly = s->ly; pad->rx = s->rx; pad->ry = s->ry;
    pad->l2 = s->l2; pad->r2 = s->r2;
    return 1;
}

void ps3_console_pad_rumble(int port, int small_on, uint8_t large)
{
    if (port != 0 || s_pad_handle < 0) return;
    const uint8_t motors[2] = { large, (uint8_t)(small_on ? 255 : 0) };   /* the large one, the small one */
    (void)scePadSetVibration(s_pad_handle, motors);
}

/* ---- the sound ---------------------------------------------------------------- */

#define AUDIO_GRAIN   256u
#define AUDIO_RING    (AUDIO_GRAIN * 32u)     /* frames; a power of two */
#define AUDIO_ALREADY_INITIALISED ((int)0x8026000e)

static int32_t   s_audio_port = -1;
static pthread_t s_audio_thread;
static volatile int s_audio_running;
static float     s_audio_ring[AUDIO_RING * 2];
static volatile uint32_t s_audio_head, s_audio_tail;   /* frames written, frames played */

int ps3_ps5_thread_priority(int level);   /* ps5_host.c */

static void* audio_main(void* unused)
{
    (void)unused;
    /* What keeps the output fed: with the mixer, above the title's threads
     * (as the Switch raises its own feeder). It sleeps in each output call. */
    { const int prio = ps3_ps5_thread_priority(15 /* THREAD_PRIORITY_TIME_CRITICAL */);
      if (prio >= 0) fprintf(stderr, "[audio] the output's thread runs at priority %d\n", prio); }
    static int16_t grain[AUDIO_GRAIN * 2] __attribute__((aligned(64)));
    unsigned errors = 0;
    while (s_audio_running) {
        const uint32_t tail = s_audio_tail;
        const uint32_t have = __atomic_load_n(&s_audio_head, __ATOMIC_ACQUIRE) - tail;
        const uint32_t take = have < AUDIO_GRAIN ? have : AUDIO_GRAIN;
        for (uint32_t i = 0; i < take; i++) {
            const float* f = &s_audio_ring[((tail + i) & (AUDIO_RING - 1)) * 2];
            for (int c = 0; c < 2; c++) {
                float v = f[c] * 32767.0f;
                if (v > 32767.0f) v = 32767.0f;
                if (v < -32768.0f) v = -32768.0f;
                grain[i * 2 + c] = (int16_t)v;
            }
        }
        if (take < AUDIO_GRAIN) memset(&grain[take * 2], 0, (AUDIO_GRAIN - take) * 2 * sizeof grain[0]);
        __atomic_store_n(&s_audio_tail, tail + take, __ATOMIC_RELEASE);
        /* Blocks for one grain: this is what paces the thread. */
        if (sceAudioOutOutput(s_audio_port, grain) < 0) {
            if (errors++ == 0) fprintf(stderr, "[audio] sceAudioOutOutput failed\n");
            sceKernelUsleep(5000);
        }
    }
    (void)sceAudioOutOutput(s_audio_port, NULL);   /* the grain still queued */
    return NULL;
}

int ps3_console_audio_open(void)
{
    if (s_audio_port >= 0) return 0;
    const int init = sceAudioOutInit();
    if (init < 0 && init != AUDIO_ALREADY_INITIALISED) {
        fprintf(stderr, "[audio] sceAudioOutInit: 0x%08x\n", (unsigned)init);
        return -1;
    }
    /* the main output for the system's user, 256 frames a call, 48 kHz, 16-bit stereo */
    const int port = sceAudioOutOpen(0xff, 0, 0, AUDIO_GRAIN, 48000, 1);
    if (port < 0) {
        fprintf(stderr, "[audio] sceAudioOutOpen: 0x%08x\n", (unsigned)port);
        return -1;
    }
    s_audio_port = port;
    s_audio_head = s_audio_tail = 0;
    s_audio_running = 1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, (size_t)1 << 20);
    const int rc = pthread_create(&s_audio_thread, &attr, audio_main, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        s_audio_running = 0;
        sceAudioOutClose(port);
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
    sceAudioOutClose(s_audio_port);
    s_audio_port = -1;
}

void ps3_console_audio_submit(const float* samples, uint32_t frames)
{
    if (s_audio_port < 0) return;
    const uint32_t head = s_audio_head;
    const uint32_t room = AUDIO_RING - (head - __atomic_load_n(&s_audio_tail, __ATOMIC_ACQUIRE));
    if (frames > room) frames = room;   /* what does not fit is dropped */
    for (uint32_t i = 0; i < frames; i++) {
        float* f = &s_audio_ring[((head + i) & (AUDIO_RING - 1)) * 2];
        f[0] = samples[i * 2]; f[1] = samples[i * 2 + 1];
    }
    __atomic_store_n(&s_audio_head, head + frames, __ATOMIC_RELEASE);
}

uint32_t ps3_console_audio_queued(void)
{
    return __atomic_load_n(&s_audio_head, __ATOMIC_ACQUIRE) - __atomic_load_n(&s_audio_tail, __ATOMIC_ACQUIRE);
}

#else
typedef int ps3recomp_ps5_io_unused;
#endif /* __PROSPERO__ */

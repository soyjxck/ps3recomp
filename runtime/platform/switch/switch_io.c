/*
 * ps3recomp - Nintendo Switch homebrew as the host: the pad and the sound
 * (runtime/platform/host_console.h)
 *
 * libnx's own services, no SDL:
 *
 *   - the pad is player 1's or the console's own controls in handheld mode,
 *     whichever is there (padInitializeDefault), read as the standard
 *     layout. Buttons go by position, as SDL's mapping has them: B, the
 *     bottom one, is the PS3's cross, A its circle, Y its square, X its
 *     triangle; ZL and ZR are L2 and R2, which are digital here; Minus and
 *     Plus are SELECT and START;
 *   - the sound is audout: one output of 16-bit stereo at 48 kHz that takes
 *     page-aligned buffers and hands each back when it has played it. A
 *     thread of its own feeds it 256 frames at a time, a block of the
 *     runtime's mixer, and keeps two buffers ahead of the device, with
 *     silence when the mixer is late.
 */
#if defined(__SWITCH__)

#include "../host_console.h"

#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <switch.h>

/* ---- the pad ------------------------------------------------------------------ */

#define SW_PAD_HOST_KIND 5      /* CELL_PAD_HOST_SWITCH of libs/input/cellPad.h */

static PadState s_pad;
static int      s_pad_ready;

static uint8_t pad_axis(int32_t v, int invert)
{
    /* -32767..32767 with y up-positive, to 0..255 with 128 at rest and y down-positive */
    int32_t a = (invert ? -v : v) / 256 + 128;
    return (uint8_t)(a < 0 ? 0 : a > 255 ? 255 : a);
}

/* PS3_CONSOLE_PAD_FILE=<path>: presses for a test with no hand on the pad
 * (an emulator run), as the hosttest host takes them: a line "<mask>
 * [reads]" of PS3_CONSOLE_PAD_* bits presses them for that many reads (4
 * unless given), the file is emptied when its line is taken, and the buttons
 * are let go for two reads before the next line is looked for. They are
 * added to the real pad's, and make port 0 a connected pad. -1: no file. */
static int pad_file_buttons(void)
{
    static int s_on = -1, s_held, s_rest;
    static char s_path[512];
    static unsigned s_mask;
    if (s_on < 0) {
        const char* e = getenv("PS3_CONSOLE_PAD_FILE");
        s_on = e && *e && strlen(e) < sizeof s_path;
        if (s_on) strcpy(s_path, e);
    }
    if (!s_on) return -1;
    if (s_held > 0) {
        if (--s_held == 0) s_rest = 2;
    } else if (s_rest > 0) {
        s_rest--;
        s_mask = 0;
    } else {
        s_mask = 0;
        FILE* f = fopen(s_path, "r");
        if (f) {
            unsigned mask = 0;
            int reads = 4;
            const int n = fscanf(f, "%i %d", (int*)&mask, &reads);
            fclose(f);
            if (n >= 1 && mask) {
                s_mask = mask & 0xFFFFu;
                s_held = reads > 0 ? reads : 4;
                f = fopen(s_path, "w");   /* taken */
                if (f) fclose(f);
            }
        }
    }
    return (int)s_mask;
}

int ps3_console_pad_read(int port, ps3_console_pad* pad)
{
    memset(pad, 0, sizeof *pad);
    pad->lx = pad->ly = pad->rx = pad->ry = 128;
    if (port != 0) return 0;
    if (!s_pad_ready) {
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&s_pad);
        s_pad_ready = 1;
    }
    const int from_file = pad_file_buttons();
    padUpdate(&s_pad);
    if (!padIsConnected(&s_pad)) {
        if (from_file < 0) return 0;
        pad->connected = 1;
        pad->kind = SW_PAD_HOST_KIND;
        pad->buttons = (uint16_t)from_file;
        return 1;
    }

    const u64 k = padGetButtons(&s_pad);
    uint16_t b = from_file > 0 ? (uint16_t)from_file : 0;
    if (k & HidNpadButton_Minus)  b |= PS3_CONSOLE_PAD_SELECT;
    if (k & HidNpadButton_Plus)   b |= PS3_CONSOLE_PAD_START;
    if (k & HidNpadButton_StickL) b |= PS3_CONSOLE_PAD_L3;
    if (k & HidNpadButton_StickR) b |= PS3_CONSOLE_PAD_R3;
    if (k & HidNpadButton_Up)     b |= PS3_CONSOLE_PAD_UP;
    if (k & HidNpadButton_Right)  b |= PS3_CONSOLE_PAD_RIGHT;
    if (k & HidNpadButton_Down)   b |= PS3_CONSOLE_PAD_DOWN;
    if (k & HidNpadButton_Left)   b |= PS3_CONSOLE_PAD_LEFT;
    if (k & HidNpadButton_ZL)     b |= PS3_CONSOLE_PAD_L2;
    if (k & HidNpadButton_ZR)     b |= PS3_CONSOLE_PAD_R2;
    if (k & HidNpadButton_L)      b |= PS3_CONSOLE_PAD_L1;
    if (k & HidNpadButton_R)      b |= PS3_CONSOLE_PAD_R1;
    if (k & HidNpadButton_X)      b |= PS3_CONSOLE_PAD_TRIANGLE;
    if (k & HidNpadButton_A)      b |= PS3_CONSOLE_PAD_CIRCLE;
    if (k & HidNpadButton_B)      b |= PS3_CONSOLE_PAD_CROSS;
    if (k & HidNpadButton_Y)      b |= PS3_CONSOLE_PAD_SQUARE;

    const HidAnalogStickState l = padGetStickPos(&s_pad, 0), r = padGetStickPos(&s_pad, 1);
    pad->connected = 1;
    pad->kind = SW_PAD_HOST_KIND;
    pad->buttons = b;
    pad->lx = pad_axis(l.x, 0); pad->ly = pad_axis(l.y, 1);
    pad->rx = pad_axis(r.x, 0); pad->ry = pad_axis(r.y, 1);
    pad->l2 = (k & HidNpadButton_ZL) ? 255 : 0;
    pad->r2 = (k & HidNpadButton_ZR) ? 255 : 0;
    return 1;
}

/* Not driven yet: the motors here are linear actuators that take a frequency
 * and an amplitude each, not two speeds. */
void ps3_console_pad_rumble(int port, int small_on, uint8_t large)
{
    (void)port; (void)small_on; (void)large;
}

/* ---- the sound ---------------------------------------------------------------- */

#define AUDIO_GRAIN    256u
#define AUDIO_RING     (AUDIO_GRAIN * 32u)     /* frames; a power of two */
#define AUDIO_BUFFERS  4
#define AUDIO_AHEAD    2                       /* buffers kept with the device */

static int              s_audio_open;
static pthread_t        s_audio_thread;
static volatile int     s_audio_running;
static float            s_audio_ring[AUDIO_RING * 2];
static volatile uint32_t s_audio_head, s_audio_tail;   /* frames written, frames handed to the device */
static AudioOutBuffer   s_audio_buf[AUDIO_BUFFERS];

void ps3_switch_thread_boost(const char* who);   /* switch_thread.c */

static void* audio_main(void* unused)
{
    (void)unused;
    pthread_setname_np(pthread_self(), "audout");
    ps3_switch_thread_boost("audout");
    AudioOutBuffer* idle[AUDIO_BUFFERS];
    int idle_n = 0;
    for (int i = 0; i < AUDIO_BUFFERS; i++) idle[idle_n++] = &s_audio_buf[i];

    while (s_audio_running) {
        /* what the device has finished with */
        AudioOutBuffer* released = NULL;
        u32 count = 0;
        if (idle_n == 0) audoutWaitPlayFinish(&released, &count, 100000000ull);
        else audoutGetReleasedAudioOutBuffer(&released, &count);
        if (count && released && idle_n < AUDIO_BUFFERS) idle[idle_n++] = released;
        if (idle_n == 0) continue;

        const uint32_t tail = s_audio_tail;
        const uint32_t have = __atomic_load_n(&s_audio_head, __ATOMIC_ACQUIRE) - tail;
        const int with_device = AUDIO_BUFFERS - idle_n;
        if (have < AUDIO_GRAIN && with_device >= AUDIO_AHEAD) { svcSleepThread(1000000); continue; }

        /* a grain of what the mixer queued, the rest of it silence */
        AudioOutBuffer* b = idle[--idle_n];
        int16_t* out = (int16_t*)b->buffer;
        const uint32_t take = have < AUDIO_GRAIN ? have : AUDIO_GRAIN;
        for (uint32_t i = 0; i < take; i++) {
            const float* f = &s_audio_ring[((tail + i) & (AUDIO_RING - 1)) * 2];
            for (int c = 0; c < 2; c++) {
                float v = f[c] * 32767.0f;
                if (v > 32767.0f) v = 32767.0f;
                if (v < -32768.0f) v = -32768.0f;
                out[i * 2 + c] = (int16_t)v;
            }
        }
        if (take < AUDIO_GRAIN) memset(&out[take * 2], 0, (AUDIO_GRAIN - take) * 2 * sizeof out[0]);
        __atomic_store_n(&s_audio_tail, tail + take, __ATOMIC_RELEASE);
        b->data_size = AUDIO_GRAIN * 2 * sizeof(int16_t);
        b->data_offset = 0;
        b->next = NULL;
        if (R_FAILED(audoutAppendAudioOutBuffer(b))) { idle[idle_n++] = b; svcSleepThread(5000000); }
    }
    return NULL;
}

int ps3_console_audio_open(void)
{
    if (s_audio_open) return 0;
    Result rc = audoutInitialize();
    if (R_FAILED(rc)) { fprintf(stderr, "[audio] audoutInitialize: 0x%x\n", (unsigned)rc); return -1; }
    if (audoutGetSampleRate() != 48000 || audoutGetChannelCount() != 2) {
        fprintf(stderr, "[audio] the output is %u Hz, %u channels: not 48 kHz stereo\n",
                (unsigned)audoutGetSampleRate(), (unsigned)audoutGetChannelCount());
        audoutExit();
        return -1;
    }
    for (int i = 0; i < AUDIO_BUFFERS; i++) {
        memset(&s_audio_buf[i], 0, sizeof s_audio_buf[i]);
        s_audio_buf[i].buffer = memalign(0x1000, 0x1000);
        s_audio_buf[i].buffer_size = 0x1000;
        if (!s_audio_buf[i].buffer) { audoutExit(); return -1; }
        memset(s_audio_buf[i].buffer, 0, 0x1000);
    }
    rc = audoutStartAudioOut();
    if (R_FAILED(rc)) { fprintf(stderr, "[audio] audoutStartAudioOut: 0x%x\n", (unsigned)rc); audoutExit(); return -1; }
    s_audio_head = s_audio_tail = 0;
    s_audio_running = 1;
    if (pthread_create(&s_audio_thread, NULL, audio_main, NULL) != 0) {
        s_audio_running = 0;
        audoutStopAudioOut();
        audoutExit();
        return -1;
    }
    s_audio_open = 1;
    return 0;
}

void ps3_console_audio_close(void)
{
    if (!s_audio_open) return;
    s_audio_running = 0;
    pthread_join(s_audio_thread, NULL);
    audoutStopAudioOut();
    audoutExit();
    for (int i = 0; i < AUDIO_BUFFERS; i++) { free(s_audio_buf[i].buffer); s_audio_buf[i].buffer = NULL; }
    s_audio_open = 0;
}

void ps3_console_audio_submit(const float* samples, uint32_t frames)
{
    if (!s_audio_open) return;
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
typedef int ps3recomp_switch_io_unused;
#endif /* __SWITCH__ */

/*
 * ps3recomp - cellPad HLE implementation
 *
 * Reads real gamepad input from the host and translates to PS3 pad format.
 *
 * Backend selection:
 *   - Windows default: XInput (Xbox-type pads only), loaded at run time from
 *     System32 (XInput1_4.dll, XInput1_3.dll, XInput9_1_0.dll); no XInput DLL
 *     means no pads
 *   - Everywhere else / if PS3RECOMP_PAD_USE_SDL3 is defined: SDL3's gamepads
 *
 * Define PS3RECOMP_PAD_USE_SDL3 (CMake: PS3RECOMP_PAD_SDL3=ON) for SDL3 on
 * Windows as well: DualShock 4, DualSense, Switch Pro and the other pads
 * XInput never sees, wired or over Bluetooth.
 */

#include <time.h>
#include "cellPad.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../../runtime/platform/win32_compat.h"   /* GetTickCount64 on POSIX */
#include "../../runtime/ppu/ppu_memory.h"   /* GUEST_PTR, vm_write*: guest EA -> host */
#include "ps3emu/log_first.h"

/* PAD_CLOCK=flips: PAD_SCRIPT and PAD_STICK times count guest flips instead of
 * wall-clock seconds. A loaded machine runs a title at a third of its usual
 * frame rate, and a wall-clock schedule then presses START on the logos; a
 * flip schedule replays the same screens however slow the run is. */
extern u32 cellGcm_flip_request_count(void);
static double pad_clock(unsigned long long t0_ms)
{
    static int flips = -1;
    if (flips < 0) { const char* e = getenv("PAD_CLOCK"); flips = e && !strcmp(e, "flips"); }
    return flips ? (double)cellGcm_flip_request_count()
                 : (double)(GetTickCount64() - t0_ms) / 1000.0;
}

/* ---------------------------------------------------------------------------
 * Backend selection
 * -----------------------------------------------------------------------*/

#include "../../runtime/platform/host_console.h"

/* A console reads its own pad service (PAD_BACKEND_CONSOLE, the functions of
 * host_console.h) unless its build asks for SDL3. */
#if defined(PS3RECOMP_PAD_USE_SDL3)
  #define PAD_BACKEND_SDL  1
  #define PAD_BACKEND_XINPUT 0
  #define PAD_BACKEND_CONSOLE 0
#elif defined(PS3RECOMP_HOST_CONSOLE)
  #define PAD_BACKEND_SDL  0
  #define PAD_BACKEND_XINPUT 0
  #define PAD_BACKEND_CONSOLE 1
#elif defined(_WIN32)
  #define PAD_BACKEND_SDL  0
  #define PAD_BACKEND_XINPUT 1
  #define PAD_BACKEND_CONSOLE 0
#else
  #define PAD_BACKEND_SDL  1
  #define PAD_BACKEND_XINPUT 0
  #define PAD_BACKEND_CONSOLE 0
#endif

#if PAD_BACKEND_XINPUT
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
  /* Types only. The exe must not import an XInput DLL: MinGW's libxinput is
   * xinput1_3.dll, which only the DirectX June 2010 redistributable installs,
   * so on a stock Windows 10/11 the exe did not start (0xC0000135). The DLL is
   * loaded at run time instead, see pad_xinput_load(). */
  #include <xinput.h>
#endif

#if PAD_BACKEND_SDL
  #include <SDL3/SDL.h>
#endif

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

#define PAD_MAX_HOST_PORTS  4  /* XInput supports max 4; SDL may support more */

/* Re-poll the host at most every PAD_POLL_INTERVAL_MS; serve cached state in
 * between.
 *
 * XInputGetState is a driver call, and on a slot with nothing plugged in it is
 * an expensive one: measured at 97.6 us for a sweep of the 7 host ports on a
 * machine with no controller attached. cellPadGetData ran that sweep on EVERY
 * call, and a guest that polls the pad from a spin loop -- The Simpsons Arcade
 * Game does, in its input stage -- therefore spends its whole main thread
 * inside the input driver.
 *
 * 4 ms is 250 Hz, well above the 60 Hz a title can actually observe (and above
 * a real DualShock 3's own report rate), so no game can tell the difference,
 * including one sampling for button-press edges. */
#define PAD_POLL_INTERVAL_MS 4

typedef struct {
    int  connected;
    u16  buttons;           /* CELL_PAD_CTRL_* bitmask */
    u8   analog_lx;         /* 0-255, center=128 */
    u8   analog_ly;
    u8   analog_rx;
    u8   analog_ry;
    u8   trigger_l2;        /* 0-255 */
    u8   trigger_r2;        /* 0-255 */
    /* Pressure-sensitive face buttons (0-255) */
    u8   press_right;
    u8   press_left;
    u8   press_up;
    u8   press_down;
    u8   press_triangle;
    u8   press_circle;
    u8   press_cross;
    u8   press_square;
    u8   press_l1;
    u8   press_r1;
} PadHostState;

static int           s_pad_initialized = 0;
static u32           s_max_connect = 0;
static u32           s_port_setting[CELL_PAD_MAX_PORT_NUM];
static PadHostState  s_host_state[PAD_MAX_HOST_PORTS];
/* Per-port "a report has arrived since your last read" flag; see cellPadGetData. */
static int s_data_fresh[PAD_MAX_HOST_PORTS];
/* What each host port holds (CELL_PAD_HOST_*): written where the backend
 * finds and loses its pads, read by anyone. */
static volatile int s_host_kind[PAD_MAX_HOST_PORTS];

/* A port's own keyboard and mouse beside port 0's pad (cellPad.h). */
static cellPad_host_input_fn s_host_input_fn;
static void* s_host_input_user;
static volatile int s_host_keyboard_last;   /* of the keyboard and the pad, the one touched last */
static volatile int s_host_pad0;            /* a real pad is on port 0 */

void cellPad_set_host_input(cellPad_host_input_fn fn, void* user)
{
    s_host_input_user = user;
    s_host_input_fn = fn;
}

int cellPad_host_kind(u32 port)
{
    if (port >= PAD_MAX_HOST_PORTS) return CELL_PAD_HOST_NONE;
    if (port == 0 && s_host_input_fn && (s_host_keyboard_last || !s_host_pad0)) return CELL_PAD_HOST_NONE;
    return s_host_kind[port];
}

/* A port with no device behind it: nothing pressed and both sticks CENTRED.
 * Zero is not neutral for a stick -- 0 is full deflection up / left. Port 0 is
 * served even with no device (see cellPadGetData), and with the SDL backend
 * and no controller plugged in its state was the zeroed array: every title
 * read both sticks pushed to the top-left corner. Twisted Metal's car drove
 * itself in circles and its chase camera pitched up at the sky, so the
 * player's own vehicle left the screen within seconds of a match starting.
 * A pad unplugged mid-game kept its last report the same way. */
static void pad_host_release(PadHostState* hs)
{
    memset(hs, 0, sizeof(*hs));
    hs->analog_lx = hs->analog_ly = 128;
    hs->analog_rx = hs->analog_ry = 128;
}

/* One poll at a time: the guest polls from several threads, and a poll that
 * opens or closes a controller must not race another one using it.
 * cellPadSetActDirect takes it too (it talks to the controller). */
#ifdef _WIN32
  #define pad_yield() Sleep(0)
#else
  #include <sched.h>
  #define pad_yield() sched_yield()
#endif
static volatile char s_poll_lock;
static int  pad_lock_try(void) { return !__atomic_test_and_set(&s_poll_lock, __ATOMIC_ACQUIRE); }
static void pad_lock(void)     { while (!pad_lock_try()) pad_yield(); }
static void pad_unlock(void)   { __atomic_clear(&s_poll_lock, __ATOMIC_RELEASE); }

/* CELL_PAD_STATUS_ASSIGN_CHANGES: a port whose reported connection changed
 * since the title last asked (cellPadGetInfo/GetInfo2/PeriphGetInfo), as
 * libpad reports a controller plugged in or taken away. */
static int s_port_reported[PAD_MAX_HOST_PORTS];
static int s_port_changed[PAD_MAX_HOST_PORTS];
static void pad_track_assign(void)
{
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        const int on = s_host_state[i].connected || i == 0;   /* port 0: the virtual pad */
        if (on != s_port_reported[i]) { s_port_reported[i] = on; s_port_changed[i] = 1; }
    }
}
static u32 pad_status_take(u32 port)
{
    if (port >= PAD_MAX_HOST_PORTS) return 0;
    const int ch = __atomic_exchange_n(&s_port_changed[port], 0, __ATOMIC_RELAXED);
    return ch ? CELL_PAD_STATUS_ASSIGN_CHANGES : 0;
}

/* ---------------------------------------------------------------------------
 * Rumble (cellPadSetActDirect)
 *
 * A DualShock 3 has two motors: the small one (motor[0]) is on or off, the
 * large one (motor[1]) takes 0-255. A title sets them and they stay that way
 * until it sets them again; some titles only call when the value changes.
 * SDL's rumble runs for a duration instead, so the last request per port is
 * kept and renewed while it is non-zero: by the pad thread (see the SDL
 * backend), or from the pad poll where that thread is not running. Only while
 * the title polls the pad: if it stops (a hang, a closed window), the motors
 * stop within PAD_RUMBLE_HOLD_MS. Large -> the host's low-frequency motor,
 * small -> the high-frequency one, which is how DualShock 4, DualSense and
 * Xbox pads are laid out too.
 * -------------------------------------------------------------------------*/

#define PAD_RUMBLE_HOLD_MS     1000   /* one SDL request lasts this long ... */
#define PAD_RUMBLE_RENEW_MS     400   /* ... and is renewed this often */

typedef struct {
    u16 lo, hi;                 /* what the host motors were last asked for */
    unsigned long long sent_ms; /* when (pad_now_ms), 0 = nothing to renew */
} PadRumble;
static PadRumble s_rumble[PAD_MAX_HOST_PORTS];

static unsigned long long pad_now_ms(void);

/* The two host motor levels (0-65535) for a PS3 actuator request. */
static void pad_rumble_levels(u8 small_on, u8 large, u16* lo, u16* hi)
{
    *lo = (u16)(large * 257u);
    *hi = small_on ? 0xFFFFu : 0u;
}

/* Keyboard fallback for port 0.
 *
 * On a machine with no controller plugged in a title gets a pad that is reported
 * present and never presses anything -- it can be watched but not played. That is
 * what The Simpsons Arcade Game hit: it reached its attract loop and no input
 * existed to start a game.
 *
 * Only fills in for port 0, only when the backend found no controller there, so a
 * real controller always wins and nothing changes for a port that has one. Keys
 * are read only while a window of THIS process is in the foreground, so typing in
 * another application does not drive the game. Set PAD_NO_KEYBOARD=1 to
 * disable it entirely.
 *
 * Arrows = d-pad, Z/X/A/S = cross/circle/square/triangle, Q/W = L1/R1,
 * 1/2 = L2/R2, Enter = START, Tab = SELECT. The left stick mirrors the d-pad
 * so a title that reads the stick instead is playable too.
 *
 * Where the keys come from: GetAsyncKeyState on Windows, with either pad
 * backend (the window there is not SDL's, so SDL has no keyboard to read); on
 * macOS the Metal backend's key monitor, with a key table of its own (below
 * the backends); elsewhere SDL's keyboard state, which is kept current
 * by whoever pumps SDL's events (in practice the window of the video backend).
 * PS3RECOMP_PAD_KEYBOARD_SDL selects the SDL source on macOS too, which is how
 * the keyboard test is built. */
#if defined(__APPLE__) && !defined(PS3RECOMP_PAD_KEYBOARD_SDL)
  #define PAD_KEYBOARD_METAL 1
#else
  #define PAD_KEYBOARD_METAL 0
#endif

#ifdef _WIN32
static int pad_host_window_focused(void)
{
    HWND fg = GetForegroundWindow();
    if (!fg) return 0;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}
static int pad_key_down(int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; }
#define PADKEY_UP VK_UP
#define PADKEY_DOWN VK_DOWN
#define PADKEY_LEFT VK_LEFT
#define PADKEY_RIGHT VK_RIGHT
#define PADKEY_Z 'Z'
#define PADKEY_X 'X'
#define PADKEY_A 'A'
#define PADKEY_S 'S'
#define PADKEY_Q 'Q'
#define PADKEY_W 'W'
#define PADKEY_1 '1'
#define PADKEY_2 '2'
#define PADKEY_RETURN VK_RETURN
#define PADKEY_TAB VK_TAB
#elif PAD_BACKEND_SDL && !PAD_KEYBOARD_METAL
/* Everywhere else the keyboard is SDL's: scancodes are physical keys. The state is kept
 * current by whoever pumps SDL's events (the window of the RSX backend); without a video subsystem nothing is ever
 * pressed. "Focused" is that some window of this process has the keyboard focus. */
static int pad_host_window_focused(void)
{
    return SDL_GetKeyboardFocus() != NULL;
}
static int pad_key_down(int key)
{
    return SDL_GetKeyboardState(NULL)[key];
}
#define PADKEY_UP SDL_SCANCODE_UP
#define PADKEY_DOWN SDL_SCANCODE_DOWN
#define PADKEY_LEFT SDL_SCANCODE_LEFT
#define PADKEY_RIGHT SDL_SCANCODE_RIGHT
#define PADKEY_Z SDL_SCANCODE_Z
#define PADKEY_X SDL_SCANCODE_X
#define PADKEY_A SDL_SCANCODE_A
#define PADKEY_S SDL_SCANCODE_S
#define PADKEY_Q SDL_SCANCODE_Q
#define PADKEY_W SDL_SCANCODE_W
#define PADKEY_1 SDL_SCANCODE_1
#define PADKEY_2 SDL_SCANCODE_2
#define PADKEY_RETURN SDL_SCANCODE_RETURN
#define PADKEY_TAB SDL_SCANCODE_TAB
#endif

#if PAD_BACKEND_CONSOLE
/* A console has no keyboard to fall back on. */
static void pad_poll_keyboard(void) { }
#elif !PAD_KEYBOARD_METAL
static void pad_poll_keyboard(void)
{
    static int off = -1;
    if (off < 0) off = getenv("PAD_NO_KEYBOARD") ? 1 : 0;
    if (off) return;

    PadHostState* hs = &s_host_state[0];
    if (!pad_host_window_focused()) {
        /* Release everything on focus loss, or a key held while alt-tabbing
         * would stay down forever. */
        hs->buttons = 0;
        hs->analog_lx = hs->analog_ly = 128;
        hs->analog_rx = hs->analog_ry = 128;
        hs->connected = 1;
        return;
    }

    static const struct { int vk; u16 btn; } map[] = {
        { PADKEY_UP,     CELL_PAD_CTRL_UP },      { PADKEY_DOWN,  CELL_PAD_CTRL_DOWN },
        { PADKEY_LEFT,   CELL_PAD_CTRL_LEFT },    { PADKEY_RIGHT, CELL_PAD_CTRL_RIGHT },
        { PADKEY_Z,      CELL_PAD_CTRL_CROSS },   { PADKEY_X,     CELL_PAD_CTRL_CIRCLE },
        { PADKEY_A,      CELL_PAD_CTRL_SQUARE },  { PADKEY_S,     CELL_PAD_CTRL_TRIANGLE },
        { PADKEY_Q,      CELL_PAD_CTRL_L1 },      { PADKEY_W,     CELL_PAD_CTRL_R1 },
        { PADKEY_1,      CELL_PAD_CTRL_L2 },      { PADKEY_2,     CELL_PAD_CTRL_R2 },
        { PADKEY_RETURN, CELL_PAD_CTRL_START },   { PADKEY_TAB,   CELL_PAD_CTRL_SELECT },
    };

    u16 btns = 0;
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++)
        if (pad_key_down(map[i].vk)) btns |= map[i].btn;

    hs->buttons   = btns;
    hs->connected = 1;
    hs->analog_lx = (u8)((btns & CELL_PAD_CTRL_LEFT) ? 0 :
                         (btns & CELL_PAD_CTRL_RIGHT) ? 255 : 128);
    hs->analog_ly = (u8)((btns & CELL_PAD_CTRL_UP) ? 0 :
                         (btns & CELL_PAD_CTRL_DOWN) ? 255 : 128);
    hs->analog_rx = hs->analog_ry = 128;
    hs->trigger_l2 = (u8)((btns & CELL_PAD_CTRL_L2) ? 255 : 0);
    hs->trigger_r2 = (u8)((btns & CELL_PAD_CTRL_R2) ? 255 : 0);

    { static int said = 0;
      if (!said && btns) { said = 1;
          printf("[cellPad] keyboard fallback active on port 0 (no controller)\n");
          fflush(stdout); } }
}
#endif /* !PAD_KEYBOARD_METAL */

/* ---------------------------------------------------------------------------
 * Console backend: the console's own pad service (host_console.h)
 * -----------------------------------------------------------------------*/

#if PAD_BACKEND_CONSOLE

static void pad_poll_console(void)
{
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        PadHostState* hs = &s_host_state[i];
        ps3_console_pad pad;
        memset(&pad, 0, sizeof pad);
        if (!ps3_console_pad_read(i, &pad) || !pad.connected) {
            pad_host_release(hs);
            s_host_kind[i] = CELL_PAD_HOST_NONE;
            continue;
        }
        const u16 btns = pad.buttons;
        hs->connected  = 1;
        hs->buttons    = btns;
        hs->analog_lx  = pad.lx; hs->analog_ly = pad.ly;
        hs->analog_rx  = pad.rx; hs->analog_ry = pad.ry;
        hs->trigger_l2 = pad.l2; hs->trigger_r2 = pad.r2;
        /* Pressure: the console's buttons are digital, so 0 or 255 */
        hs->press_up       = (btns & CELL_PAD_CTRL_UP)       ? 255 : 0;
        hs->press_down     = (btns & CELL_PAD_CTRL_DOWN)     ? 255 : 0;
        hs->press_left     = (btns & CELL_PAD_CTRL_LEFT)     ? 255 : 0;
        hs->press_right    = (btns & CELL_PAD_CTRL_RIGHT)    ? 255 : 0;
        hs->press_triangle = (btns & CELL_PAD_CTRL_TRIANGLE) ? 255 : 0;
        hs->press_circle   = (btns & CELL_PAD_CTRL_CIRCLE)   ? 255 : 0;
        hs->press_cross    = (btns & CELL_PAD_CTRL_CROSS)    ? 255 : 0;
        hs->press_square   = (btns & CELL_PAD_CTRL_SQUARE)   ? 255 : 0;
        hs->press_l1       = (btns & CELL_PAD_CTRL_L1)       ? 255 : 0;
        hs->press_r1       = (btns & CELL_PAD_CTRL_R1)       ? 255 : 0;
        s_host_kind[i] = pad.kind;
    }
}

static void pad_init_backend(void)
{
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) pad_host_release(&s_host_state[i]);
    memset(s_rumble, 0, sizeof s_rumble);
}

static void pad_shutdown_backend(void)
{
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) ps3_console_pad_rumble(i, 0, 0);
    memset(s_rumble, 0, sizeof s_rumble);
}

#endif /* PAD_BACKEND_CONSOLE */

/* ---------------------------------------------------------------------------
 * XInput backend
 * -----------------------------------------------------------------------*/

#if PAD_BACKEND_XINPUT

/* Deadzone for analog sticks (same as XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE) */
#define PAD_STICK_DEADZONE  7849
#define PAD_TRIGGER_THRESHOLD 30

/* XInput is resolved at run time. Only XInputGetState and XInputSetState are
 * called, and XInput9_1_0.dll exports both, so any of the three DLLs serves.
 * Loaded once, from System32 only (not the exe folder, the working directory
 * or PATH), and kept loaded until exit. No DLL, or one without the two entry
 * points, means every slot reads as unplugged. */
typedef DWORD (WINAPI *pad_xi_get_state_fn)(DWORD, XINPUT_STATE*);
typedef DWORD (WINAPI *pad_xi_set_state_fn)(DWORD, XINPUT_VIBRATION*);
static pad_xi_get_state_fn p_xi_get_state;
static pad_xi_set_state_fn p_xi_set_state;
static int s_xi_tried;

static int pad_xinput_load(void)
{
    static const wchar_t* const names[] = { L"XInput1_4.dll", L"XInput1_3.dll", L"XInput9_1_0.dll" };
    if (s_xi_tried) return p_xi_get_state != NULL;
    s_xi_tried = 1;
    for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
        HMODULE m = LoadLibraryExW(names[k], NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        pad_xi_get_state_fn g;
        pad_xi_set_state_fn st;
        if (!m) continue;
        g  = (pad_xi_get_state_fn)(void (*)(void))GetProcAddress(m, "XInputGetState");
        st = (pad_xi_set_state_fn)(void (*)(void))GetProcAddress(m, "XInputSetState");
        if (!g || !st) { FreeLibrary(m); continue; }
        p_xi_get_state = g;
        p_xi_set_state = st;
        printf("[cellPad] XInput from %ls\n", names[k]);
        return 1;
    }
    printf("[cellPad] no XInput DLL (XInput1_4, XInput1_3, XInput9_1_0): no XInput pads\n");
    return 0;
}

static u8 pad_xinput_stick_to_u8(short raw, short deadzone)
{
    float normalized;
    if (raw > deadzone)
        normalized = (float)(raw - deadzone) / (float)(32767 - deadzone);
    else if (raw < -deadzone)
        normalized = (float)(raw + deadzone) / (float)(32767 - deadzone);
    else
        normalized = 0.0f;

    /* Map -1.0..1.0 to 0..255 with center at 128 */
    int val = (int)(normalized * 127.0f) + 128;
    if (val < 0) val = 0;
    if (val > 255) val = 255;
    return (u8)val;
}

/* An empty slot is re-probed once a second, not on every sweep. Asking
 * XInput about a slot with nothing plugged in makes it enumerate devices
 * (DeviceIoControl, DevObjEnumDeviceInfo), about 140 us against 2 us on a
 * connected one: the sweep of empty slots every 4 ms was 4-11% of the wait
 * samples of Drakengard 3's main thread, the thread that polls the pad, and
 * three empty slots beside one pad were 0.6 ms of every frame on God of War
 * HD's main thread. A controller plugged in mid-game appears within a second;
 * the slots are staggered so one poll never pays for all of them. XInput has
 * four user slots, so the rest never exist. */
#define PAD_EMPTY_RECHECK_MS 1000
static unsigned long long s_pad_empty_until[PAD_MAX_HOST_PORTS];

static void pad_poll_xinput(void)
{
    const unsigned long long now = pad_now_ms();
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        if (i >= XUSER_MAX_COUNT || (s_pad_empty_until[i] && now < s_pad_empty_until[i])) {
            s_host_state[i].connected = 0;
            s_host_kind[i] = CELL_PAD_HOST_NONE;
            continue;
        }
        XINPUT_STATE state;
        memset(&state, 0, sizeof(state));

        DWORD result = p_xi_get_state ? p_xi_get_state((DWORD)i, &state)
                                      : ERROR_DEVICE_NOT_CONNECTED;
        if (result != ERROR_SUCCESS) {
            pad_host_release(&s_host_state[i]);
            s_host_kind[i] = CELL_PAD_HOST_NONE;
            s_pad_empty_until[i] = now + PAD_EMPTY_RECHECK_MS
                                 + (unsigned long long)i * (PAD_EMPTY_RECHECK_MS / PAD_MAX_HOST_PORTS);
            continue;
        }
        s_pad_empty_until[i] = 0;

        s_host_state[i].connected = 1;
        s_host_kind[i] = CELL_PAD_HOST_XBOX;   /* XInput sees no other family */
        XINPUT_GAMEPAD* gp = &state.Gamepad;

        /* Map XInput buttons to PS3 CELL_PAD_CTRL_* */
        u16 btns = 0;
        if (gp->wButtons & XINPUT_GAMEPAD_BACK)           btns |= CELL_PAD_CTRL_SELECT;
        if (gp->wButtons & XINPUT_GAMEPAD_LEFT_THUMB)     btns |= CELL_PAD_CTRL_L3;
        if (gp->wButtons & XINPUT_GAMEPAD_RIGHT_THUMB)    btns |= CELL_PAD_CTRL_R3;
        if (gp->wButtons & XINPUT_GAMEPAD_START)          btns |= CELL_PAD_CTRL_START;
        if (gp->wButtons & XINPUT_GAMEPAD_DPAD_UP)        btns |= CELL_PAD_CTRL_UP;
        if (gp->wButtons & XINPUT_GAMEPAD_DPAD_RIGHT)     btns |= CELL_PAD_CTRL_RIGHT;
        if (gp->wButtons & XINPUT_GAMEPAD_DPAD_DOWN)      btns |= CELL_PAD_CTRL_DOWN;
        if (gp->wButtons & XINPUT_GAMEPAD_DPAD_LEFT)      btns |= CELL_PAD_CTRL_LEFT;
        if (gp->bLeftTrigger > PAD_TRIGGER_THRESHOLD)     btns |= CELL_PAD_CTRL_L2;
        if (gp->bRightTrigger > PAD_TRIGGER_THRESHOLD)    btns |= CELL_PAD_CTRL_R2;
        if (gp->wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER)  btns |= CELL_PAD_CTRL_L1;
        if (gp->wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) btns |= CELL_PAD_CTRL_R1;
        if (gp->wButtons & XINPUT_GAMEPAD_Y)              btns |= CELL_PAD_CTRL_TRIANGLE;
        if (gp->wButtons & XINPUT_GAMEPAD_B)              btns |= CELL_PAD_CTRL_CIRCLE;
        if (gp->wButtons & XINPUT_GAMEPAD_A)              btns |= CELL_PAD_CTRL_CROSS;
        if (gp->wButtons & XINPUT_GAMEPAD_X)              btns |= CELL_PAD_CTRL_SQUARE;

        s_host_state[i].buttons = btns;

        /* Analog sticks. PS3 Y axis is inverted vs XInput (up = 0). Reflect about
         * 128 (256 - x), NOT 255 - x: the latter turns a centered stick into 127,
         * whose bits (0x7F) alias SELECT+START and can make the guest self-exit.
         * (via sagemono, PR #42) */
        s_host_state[i].analog_lx = pad_xinput_stick_to_u8(gp->sThumbLX, PAD_STICK_DEADZONE);
        s_host_state[i].analog_ly = (u8)(256 - pad_xinput_stick_to_u8(gp->sThumbLY, PAD_STICK_DEADZONE));
        s_host_state[i].analog_rx = pad_xinput_stick_to_u8(gp->sThumbRX, PAD_STICK_DEADZONE);
        s_host_state[i].analog_ry = (u8)(256 - pad_xinput_stick_to_u8(gp->sThumbRY, PAD_STICK_DEADZONE));

        /* Triggers */
        s_host_state[i].trigger_l2 = gp->bLeftTrigger;
        s_host_state[i].trigger_r2 = gp->bRightTrigger;

        /* Pressure-sensitive buttons: XInput has digital only, so 0 or 255 */
        s_host_state[i].press_up       = (btns & CELL_PAD_CTRL_UP)       ? 255 : 0;
        s_host_state[i].press_down     = (btns & CELL_PAD_CTRL_DOWN)     ? 255 : 0;
        s_host_state[i].press_left     = (btns & CELL_PAD_CTRL_LEFT)     ? 255 : 0;
        s_host_state[i].press_right    = (btns & CELL_PAD_CTRL_RIGHT)    ? 255 : 0;
        s_host_state[i].press_triangle = (btns & CELL_PAD_CTRL_TRIANGLE) ? 255 : 0;
        s_host_state[i].press_circle   = (btns & CELL_PAD_CTRL_CIRCLE)   ? 255 : 0;
        s_host_state[i].press_cross    = (btns & CELL_PAD_CTRL_CROSS)    ? 255 : 0;
        s_host_state[i].press_square   = (btns & CELL_PAD_CTRL_SQUARE)   ? 255 : 0;
        s_host_state[i].press_l1       = (btns & CELL_PAD_CTRL_L1)       ? 255 : 0;
        s_host_state[i].press_r1       = (btns & CELL_PAD_CTRL_R1)       ? 255 : 0;
    }
}

static void pad_init_backend(void)
{
    /* XInput needs no explicit init, only the run-time load of the DLL */
    pad_xinput_load();
}

static void pad_shutdown_backend(void)
{
    /* XInput needs no explicit shutdown */
}

#endif /* PAD_BACKEND_XINPUT */

/* ---------------------------------------------------------------------------
 * SDL backend (SDL3)
 * -----------------------------------------------------------------------*/

#if PAD_BACKEND_SDL

/* SDL is driven from a thread of its own, and the guest never calls it.
 *
 * SDL_UpdateGamepads also runs every driver's device detection, and on
 * Windows a pad plugged in or out makes that enumerate the DirectInput and HID
 * devices on the calling thread, with the joystick lock held: hundreds of
 * milliseconds to seconds. Polled from the game thread, one plug event
 * stalled Drakengard 3 for 3 s (4 fps over the next five seconds). So the pad
 * thread polls every PAD_POLL_INTERVAL_MS, keeps the latest state of every
 * port in s_sdl_state and applies the rumble the guest asked for; the guest's
 * poll copies that snapshot and its actuator call leaves a request, both under
 * s_sdl_lock, which the pad thread holds only for the copy and the rumble.
 *
 * Should the thread fail to start, the guest's poll does the sweep itself, as
 * it did before the thread existed. */
static SDL_Mutex*          s_sdl_lock;
static SDL_Thread*         s_sdl_thread;
static volatile int        s_sdl_quit;
static PadHostState        s_sdl_state[PAD_MAX_HOST_PORTS];      /* under s_sdl_lock */
/* s_rumble (above) is under s_sdl_lock too while the thread runs */
static int                 s_sdl_rumble_new[PAD_MAX_HOST_PORTS]; /* under s_sdl_lock */
static unsigned long long  s_sdl_guest_ms;                       /* the title's last poll; under s_sdl_lock */
/* The pad thread's own. Each port keeps the GUID of the last pad it had, so
 * that pad gets the same port back when it is switched off and on again. */
static SDL_Gamepad*        s_sdl_controllers[PAD_MAX_HOST_PORTS];
static SDL_GUID            s_sdl_last_guid[PAD_MAX_HOST_PORTS];
static int                 s_sdl_had[PAD_MAX_HOST_PORTS];

static u8 pad_sdl_axis_to_u8(int raw)
{
    /* SDL axis: -32768..32767 -> 0..255, a centred stick exactly 128 (the
     * rounding of a 65535-wide scale put it at 127). */
    int val = 128 + raw / 256;
    if (val < 0) val = 0;
    if (val > 255) val = 255;
    return (u8)val;
}

static u8 pad_sdl_trigger_to_u8(int raw)
{
    /* SDL trigger: 0..32767 -> 0..255 */
    int val = (raw * 255) / 32767;
    if (val < 0) val = 0;
    if (val > 255) val = 255;
    return (u8)val;
}

/* Send port i's rumble state to its controller, with a fresh duration. */
static void pad_sdl_rumble_send(int i)
{
    SDL_Gamepad* gc = s_sdl_controllers[i];
    if (!gc) return;
    PadRumble* r = &s_rumble[i];
    const int on = r->lo || r->hi;
    SDL_RumbleGamepad(gc, r->lo, r->hi, on ? PAD_RUMBLE_HOLD_MS : 0);
    r->sent_ms = on ? pad_now_ms() : 0;
}

/* More controllers than SDL knows by itself. SDL opens a device as a game
 * controller only when it has a mapping for it, and a third-party pad in its
 * DirectInput mode -- how many leave the box -- has none built in. The
 * community's list (gamecontrollerdb.txt, github.com/mdqinc/
 * SDL_GameControllerDB) has most of them: it is read from beside the
 * executable when a port ships it there, or from the file PAD_MAPPINGS
 * names. SDL_GAMECONTROLLERCONFIG in the environment adds to it as ever. */
static void pad_sdl_load_mappings(void)
{
    const char* path = getenv("PAD_MAPPINGS");
    char beside[1024];
    if (!path || !*path) {
        const char* base = SDL_GetBasePath();   /* SDL's own string: not ours to free */
        if (!base) return;
        snprintf(beside, sizeof beside, "%sgamecontrollerdb.txt", base);
        path = beside;
    }
    const int n = SDL_AddGamepadMappingsFromFile(path);
    if (n > 0) {
        printf("[cellPad] %d controller mappings from %s\n", n, path);
        fflush(stdout);
    }
}

/* A stick's dead zone, in axis units (32767 is full): 8% unless
 * PAD_DEADZONE=<percent> says otherwise (0: none). A stick at rest does not
 * sit at its centre -- a worn one rests several percent off it -- and a PS3
 * title's own dead zone is cut for the DualShock 3 it expects, not for the
 * pad in the player's hands: a menu that scrolls by itself, a camera that
 * drifts. Radial, and scaled so the edge of the dead zone reads as the centre
 * and a full push as a full push. */
static int s_sdl_deadzone = 32767 * 8 / 100;

static void pad_sdl_stick(SDL_Gamepad* gc, SDL_GamepadAxis ax, SDL_GamepadAxis ay,
                          u8* out_x, u8* out_y)
{
    int x = SDL_GetGamepadAxis(gc, ax), y = SDL_GetGamepadAxis(gc, ay);
    const double dz = (double)s_sdl_deadzone;
    if (dz > 0.0) {
        const double m = sqrt((double)x * x + (double)y * y);
        if (m <= dz) {
            x = y = 0;
        } else {
            const double k = (m - dz) / (32767.0 - dz) * 32767.0 / m;
            x = (int)lround(x * k);
            y = (int)lround(y * k);
        }
    }
    *out_x = pad_sdl_axis_to_u8(x);
    *out_y = pad_sdl_axis_to_u8(y);
}

/* The subsystem, started on the pad thread. */
static int pad_sdl_start(void)
{
    /* Hints are read when the subsystem starts, so they go first. */
    /* The pad is read whether or not a window of ours has the focus, as the
     * XInput backend does; a port decides for itself what to do in the
     * background. (Only matters where the window is SDL's.) */
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    /* Face buttons are read by position, as on a PlayStation pad: SOUTH is
     * the bottom one (Cross), EAST the right one (Circle), on a Nintendo
     * controller too, whose printed labels have A on the right. Everything a
     * PS3 title shows is a PS3 symbol, so the position is what counts. SDL 3
     * names the buttons by position and has no hint to ask for the labels
     * (SDL 2's SDL_GAMECONTROLLER_USE_BUTTON_LABELS is gone), so there is
     * nothing to set for it here. */
    /* A DualShock 4's or DualSense's enhanced reports over Bluetooth, which
     * carry the rumble, from the start and not from the first rumble on. */
    SDL_SetHint(SDL_HINT_JOYSTICK_ENHANCED_REPORTS, "1");
#ifdef _WIN32
    /* No SDL_PumpEvents runs anywhere here: SDL's own joystick thread owns
     * the DirectInput/XInput device-notification window and re-checks the
     * XInput slots by itself. */
    SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
#endif
#if !defined(PS3RECOMP_RSX_VULKAN)
    /* SDL's events subsystem, which the pad brings up with it, takes SIGINT
     * and SIGTERM for itself and turns each into a quit event. Nothing
     * here reads SDL's events -- the window is not SDL's -- so the process
     * then ignored Ctrl-C and `kill` alike, and only SIGKILL ended it. The
     * signals are left as the system has them. (Not under the Linux Vulkan
     * backend: its window is SDL's and its pump acts on that event.) The
     * audio backend says the same, as either may start SDL first. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
#endif
    /* SDL 3 answers true for success, where SDL 2 answered 0. */
    if (SDL_WasInit(SDL_INIT_GAMEPAD) == 0 && !SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        printf("[cellPad] SDL_InitSubSystem(GAMEPAD) failed: %s\n", SDL_GetError());
        fflush(stdout);
        return 0;   /* no pad: the keyboard fallback */
    }
    { const int v = SDL_GetVersion();
      printf("[cellPad] SDL %d.%d.%d\n", SDL_VERSIONNUM_MAJOR(v), SDL_VERSIONNUM_MINOR(v), SDL_VERSIONNUM_MICRO(v));
      fflush(stdout); }
    /* State is read by polling; nobody drains SDL's event queue, so stop it
     * from filling with every stick movement. */
    SDL_SetJoystickEventsEnabled(false);
    SDL_SetGamepadEventsEnabled(false);
    pad_sdl_load_mappings();
    if (getenv("PAD_DEADZONE")) {
        const int pct = atoi(getenv("PAD_DEADZONE"));
        s_sdl_deadzone = (pct < 0 ? 0 : pct > 50 ? 50 : pct) * 32767 / 100;
    }
    return 1;
}

/* The pad's family, as SDL names it. */
static int pad_sdl_kind(SDL_Gamepad* gc)
{
    switch (SDL_GetGamepadType(gc)) {
    case SDL_GAMEPAD_TYPE_XBOX360:
    case SDL_GAMEPAD_TYPE_XBOXONE:             return CELL_PAD_HOST_XBOX;
    case SDL_GAMEPAD_TYPE_PS3:                 return CELL_PAD_HOST_PS3;
    case SDL_GAMEPAD_TYPE_PS4:                 return CELL_PAD_HOST_PS4;
    case SDL_GAMEPAD_TYPE_PS5:                 return CELL_PAD_HOST_PS5;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return CELL_PAD_HOST_SWITCH;
    default:                                   return CELL_PAD_HOST_OTHER;
    }
}

/* Put every pad SDL knows and no slot holds into a free slot: the one its
 * GUID had last (a pad switched off and on again comes back as a new device,
 * and gets its port back), else the lowest free one.
 *
 * By instance id, which is how SDL 3 lists its joysticks (SDL_GetJoysticks):
 * an id names one connection of one device and is never reused, and 0 is no
 * device. SDL_OpenGamepad on a device that is already open hands back the
 * same object, so a pad a port holds is not opened again. */
/* A joystick SDL has no controller mapping for is not opened. Say so, once
 * a device, with what identifies it: a report of "my pad does nothing" can
 * then name the pad, and the mode it is in. */
static void pad_sdl_note_unmapped(SDL_JoystickID id)
{
    static SDL_JoystickID noted[16];
    static int count;
    for (int i = 0; i < count; i++)
        if (noted[i] == id) return;
    if (count == (int)(sizeof noted / sizeof noted[0])) return;
    noted[count++] = id;
    char guid[40];
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), guid, (int)sizeof guid);
    const char* name = SDL_GetJoystickNameForID(id);
    printf("[cellPad] %s [%04x:%04x, %s]: no controller mapping for it, left out "
           "(its XInput mode, or a gamecontrollerdb.txt entry, makes it a pad)\n",
           name ? name : "joystick", SDL_GetJoystickVendorForID(id), SDL_GetJoystickProductForID(id), guid);
    fflush(stdout);
}

static void pad_sdl_open_new(void)
{
    int num = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&num);   /* ours to free */
    if (!ids) return;
    for (int d = 0; d < num; d++) {
        const SDL_JoystickID id = ids[d];
        if (id == 0) continue;
        if (!SDL_IsGamepad(id)) { pad_sdl_note_unmapped(id); continue; }
        int slot = -1, open = 0;
        for (int i = 0; i < PAD_MAX_HOST_PORTS && !open; i++) {
            SDL_Gamepad* gc = s_sdl_controllers[i];
            if (!gc) { if (slot < 0) slot = i; continue; }
            open = SDL_GetGamepadID(gc) == id;
        }
        if (open || slot < 0) continue;
        const SDL_GUID guid = SDL_GetJoystickGUIDForID(id);
        int back = 0;
        for (int i = 0; i < PAD_MAX_HOST_PORTS; i++)
            if (!s_sdl_controllers[i] && s_sdl_had[i] && !memcmp(&s_sdl_last_guid[i], &guid, sizeof guid)) {
                slot = i; back = 1; break;
            }
        SDL_Gamepad* gc = SDL_OpenGamepad(id);
        if (!gc) continue;
        s_sdl_controllers[slot] = gc;
        s_sdl_last_guid[slot] = guid;
        s_sdl_had[slot] = 1;
        s_host_kind[slot] = pad_sdl_kind(gc);
        SDL_RumbleGamepad(gc, 0, 0, 0);   /* a new pad starts with its motors off */
        const char* name = SDL_GetGamepadName(gc);
        printf("[cellPad] port %d: %s [%04x:%04x]%s\n", slot, name ? name : "controller",
               SDL_GetGamepadVendor(gc), SDL_GetGamepadProduct(gc), back ? " (reconnected)" : "");
        fflush(stdout);
    }
    SDL_free(ids);
}

/* One sweep: pads gone, pads new, then every port into st. */
static void pad_sdl_read(PadHostState* st)
{
    /* Also runs every driver's device detection, so a pad plugged in
     * mid-game is seen without anyone pumping SDL's event queue. */
    SDL_UpdateGamepads();

    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        SDL_Gamepad* gc = s_sdl_controllers[i];
        if (gc && !SDL_GamepadConnected(gc)) {
            printf("[cellPad] port %d: disconnected\n", i);
            fflush(stdout);
            SDL_CloseGamepad(gc);
            s_sdl_controllers[i] = NULL;
            s_host_kind[i] = CELL_PAD_HOST_NONE;
            /* its rumble is dropped by pad_sdl_rumble_apply */
        }
    }
    pad_sdl_open_new();

    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        SDL_Gamepad* gc = s_sdl_controllers[i];
        PadHostState* hs = &st[i];
        if (!gc) { pad_host_release(hs); continue; }
        memset(hs, 0, sizeof *hs);

        hs->connected = 1;

        u16 btns = 0;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_BACK))          btns |= CELL_PAD_CTRL_SELECT;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_LEFT_STICK))     btns |= CELL_PAD_CTRL_L3;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_RIGHT_STICK))    btns |= CELL_PAD_CTRL_R3;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_START))         btns |= CELL_PAD_CTRL_START;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_DPAD_UP))       btns |= CELL_PAD_CTRL_UP;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_DPAD_RIGHT))    btns |= CELL_PAD_CTRL_RIGHT;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_DPAD_DOWN))     btns |= CELL_PAD_CTRL_DOWN;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_DPAD_LEFT))     btns |= CELL_PAD_CTRL_LEFT;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))  btns |= CELL_PAD_CTRL_L1;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) btns |= CELL_PAD_CTRL_R1;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_NORTH))             btns |= CELL_PAD_CTRL_TRIANGLE;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_EAST))             btns |= CELL_PAD_CTRL_CIRCLE;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_SOUTH))             btns |= CELL_PAD_CTRL_CROSS;
        if (SDL_GetGamepadButton(gc, SDL_GAMEPAD_BUTTON_WEST))             btns |= CELL_PAD_CTRL_SQUARE;

        /* Triggers via axis */
        int lt = SDL_GetGamepadAxis(gc, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
        int rt = SDL_GetGamepadAxis(gc, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
        if (lt > 3000) btns |= CELL_PAD_CTRL_L2;
        if (rt > 3000) btns |= CELL_PAD_CTRL_R2;

        hs->buttons = btns;

        /* Analog sticks */
        pad_sdl_stick(gc, SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, &hs->analog_lx, &hs->analog_ly);
        pad_sdl_stick(gc, SDL_GAMEPAD_AXIS_RIGHTX, SDL_GAMEPAD_AXIS_RIGHTY, &hs->analog_rx, &hs->analog_ry);

        /* Triggers */
        hs->trigger_l2 = pad_sdl_trigger_to_u8(lt);
        hs->trigger_r2 = pad_sdl_trigger_to_u8(rt);

        /* Pressure: SDL has digital buttons, so 0 or 255 */
        hs->press_up       = (btns & CELL_PAD_CTRL_UP)       ? 255 : 0;
        hs->press_down     = (btns & CELL_PAD_CTRL_DOWN)     ? 255 : 0;
        hs->press_left     = (btns & CELL_PAD_CTRL_LEFT)     ? 255 : 0;
        hs->press_right    = (btns & CELL_PAD_CTRL_RIGHT)    ? 255 : 0;
        hs->press_triangle = (btns & CELL_PAD_CTRL_TRIANGLE) ? 255 : 0;
        hs->press_circle   = (btns & CELL_PAD_CTRL_CIRCLE)   ? 255 : 0;
        hs->press_cross    = (btns & CELL_PAD_CTRL_CROSS)    ? 255 : 0;
        hs->press_square   = (btns & CELL_PAD_CTRL_SQUARE)   ? 255 : 0;
        hs->press_l1       = (btns & CELL_PAD_CTRL_L1)       ? 255 : 0;
        hs->press_r1       = (btns & CELL_PAD_CTRL_R1)       ? 255 : 0;
    }
}

/* With s_sdl_lock held (when the pad thread runs). A request is sent as it
 * arrives, and a non-zero one renewed every PAD_RUMBLE_RENEW_MS while the
 * title keeps polling the pad: SDL's rumble has a duration, the guest's
 * actuator call does not (a DS3 rumbles until told otherwise). A port with no
 * pad drops its request. */
static void pad_sdl_rumble_apply(void)
{
    const unsigned long long now = pad_now_ms();
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        if (!s_sdl_controllers[i]) {
            memset(&s_rumble[i], 0, sizeof s_rumble[i]);
            s_sdl_rumble_new[i] = 0;
            continue;
        }
        const int renew = s_rumble[i].sent_ms && now - s_rumble[i].sent_ms >= PAD_RUMBLE_RENEW_MS &&
                          now - s_sdl_guest_ms < PAD_RUMBLE_HOLD_MS;
        if (!s_sdl_rumble_new[i] && !renew) continue;
        s_sdl_rumble_new[i] = 0;
        pad_sdl_rumble_send(i);
    }
}

/* Stop the motors and close every pad. */
static void pad_sdl_close_all(void)
{
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        if (s_sdl_controllers[i]) {
            SDL_RumbleGamepad(s_sdl_controllers[i], 0, 0, 0);
            SDL_CloseGamepad(s_sdl_controllers[i]);
            s_sdl_controllers[i] = NULL;
        }
    }
}

static int SDLCALL pad_sdl_thread_main(void* arg)
{
    (void)arg;
    const int ok = pad_sdl_start();
    while (!s_sdl_quit) {
        if (ok) {
#ifdef _WIN32
            /* The HID discovery window SDL made when the subsystem started
             * belongs to this thread, and its device-change messages are
             * dispatched by whoever pumps this thread's queue: here. */
            MSG msg;
            while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
#endif
            PadHostState st[PAD_MAX_HOST_PORTS];
            pad_sdl_read(st);
            SDL_LockMutex(s_sdl_lock);
            memcpy(s_sdl_state, st, sizeof st);
            pad_sdl_rumble_apply();
            SDL_UnlockMutex(s_sdl_lock);
        }
        SDL_Delay(PAD_POLL_INTERVAL_MS);
    }
    pad_sdl_close_all();
    return 0;
}

/* The guest's side: the latest snapshot. With no pad thread, the sweep and
 * the rumble from here. */
static void pad_poll_sdl(void)
{
    if (!s_sdl_thread) {
        PadHostState st[PAD_MAX_HOST_PORTS];
        pad_sdl_read(st);
        memcpy(s_host_state, st, sizeof st);
        s_sdl_guest_ms = pad_now_ms();
        pad_sdl_rumble_apply();
        return;
    }
    SDL_LockMutex(s_sdl_lock);
    memcpy(s_host_state, s_sdl_state, sizeof s_sdl_state);
    s_sdl_guest_ms = pad_now_ms();
    SDL_UnlockMutex(s_sdl_lock);
}

static void pad_init_backend(void)
{
    if (!s_sdl_lock) s_sdl_lock = SDL_CreateMutex();
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) pad_host_release(&s_sdl_state[i]);
    memset(s_rumble, 0, sizeof s_rumble);
    memset(s_sdl_rumble_new, 0, sizeof s_sdl_rumble_new);
    if (s_sdl_thread) return;
    s_sdl_quit = 0;
    s_sdl_thread = s_sdl_lock ? SDL_CreateThread(pad_sdl_thread_main, "cellPad", NULL) : NULL;
    if (!s_sdl_thread) {
        printf("[cellPad] SDL_CreateThread failed: %s -- the pad is polled from the title's threads\n",
               SDL_GetError());
        fflush(stdout);
        pad_sdl_start();
    }
}

static void pad_shutdown_backend(void)
{
    if (s_sdl_thread) {
        s_sdl_quit = 1;
        SDL_WaitThread(s_sdl_thread, NULL);   /* it stops the motors and closes the pads */
        s_sdl_thread = NULL;
    } else {
        pad_sdl_close_all();
    }
    memset(s_rumble, 0, sizeof s_rumble);
}

#endif /* PAD_BACKEND_SDL */


/* The keyboard fallback on macOS (the other hosts' is above the backends).
 *
 * The same fallback, fed by the Metal backend's key monitor rather than a
 * poll of the system keyboard, so it needs no Input Monitoring permission,
 * and with a key table of its own: the arrows are the left stick, T F G H
 * the d-pad, I J K L the right stick, Space a second cross. */
#if defined(__APPLE__)
/* Keys come from the Metal backend's NSEvent monitor (rsx_metal_backend.m),
 * which only sees events while the game window is key, so typing elsewhere
 * cannot drive the game. Weak: a host built without that backend still
 * links, and the fallback simply stays off. */
extern int rsx_metal_backend_key_down(unsigned keycode) __attribute__((weak));
extern int rsx_metal_backend_window_focused(void) __attribute__((weak));

#if PAD_KEYBOARD_METAL
static void pad_poll_keyboard(void)
{
    static int off = -1;
    if (off < 0) off = getenv("PAD_NO_KEYBOARD") ? 1 : 0;
    if (off || !rsx_metal_backend_key_down || !rsx_metal_backend_window_focused)
        return;

    PadHostState* hs = &s_host_state[0];
    if (!rsx_metal_backend_window_focused()) {
        hs->buttons = 0;
        hs->analog_lx = hs->analog_ly = 128;
        hs->analog_rx = hs->analog_ry = 128;
        hs->connected = 1;
        return;
    }

    /* macOS virtual keycodes (kVK_* in HIToolbox/Events.h): physical keys,
     * independent of the keyboard layout. */
    /* The arrows are the left stick alone: a title that gives the D-pad its
     * own job (Drakengard 3's item menu is D-pad up) must not see it pressed
     * whenever the player walks. The D-pad is T F G H, the right stick (the
     * camera, usually) I J K L. */
    static const struct { unsigned kc; u16 btn; } map[] = {
        { 0x11, CELL_PAD_CTRL_UP },     { 0x05, CELL_PAD_CTRL_DOWN },     /* T, G     */
        { 0x03, CELL_PAD_CTRL_LEFT },   { 0x04, CELL_PAD_CTRL_RIGHT },    /* F, H     */
        { 0x06, CELL_PAD_CTRL_CROSS },  { 0x31, CELL_PAD_CTRL_CROSS },    /* Z, Space */
        { 0x07, CELL_PAD_CTRL_CIRCLE },                                   /* X        */
        { 0x00, CELL_PAD_CTRL_SQUARE }, { 0x01, CELL_PAD_CTRL_TRIANGLE }, /* A, S     */
        { 0x0C, CELL_PAD_CTRL_L1 },     { 0x0D, CELL_PAD_CTRL_R1 },       /* Q, W     */
        { 0x12, CELL_PAD_CTRL_L2 },     { 0x13, CELL_PAD_CTRL_R2 },       /* 1, 2     */
        { 0x24, CELL_PAD_CTRL_START },  { 0x30, CELL_PAD_CTRL_SELECT },   /* Return, Tab */
    };

    u16 btns = 0;
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++)
        if (rsx_metal_backend_key_down(map[i].kc)) btns |= map[i].btn;

    hs->buttons   = btns;
    hs->connected = 1;
    #define PAD_KEY(kc) (rsx_metal_backend_key_down(kc) != 0)
    hs->analog_lx = (u8)(PAD_KEY(0x7B) ? 0 : PAD_KEY(0x7C) ? 255 : 128);   /* Left, Right */
    hs->analog_ly = (u8)(PAD_KEY(0x7E) ? 0 : PAD_KEY(0x7D) ? 255 : 128);   /* Up, Down    */
    hs->analog_rx = (u8)(PAD_KEY(0x26) ? 0 : PAD_KEY(0x25) ? 255 : 128);   /* J, L        */
    hs->analog_ry = (u8)(PAD_KEY(0x22) ? 0 : PAD_KEY(0x28) ? 255 : 128);   /* I, K        */
    #undef PAD_KEY
    const int sticks = hs->analog_lx != 128 || hs->analog_ly != 128 ||
                       hs->analog_rx != 128 || hs->analog_ry != 128;
    hs->trigger_l2 = (u8)((btns & CELL_PAD_CTRL_L2) ? 255 : 0);
    hs->trigger_r2 = (u8)((btns & CELL_PAD_CTRL_R2) ? 255 : 0);

    { static int said = 0;
      if (!said && (btns || sticks)) { said = 1;
          printf("[cellPad] keyboard fallback active on port 0 (no controller)\n");
          fflush(stdout); } }
}
#endif /* PAD_KEYBOARD_METAL */
#endif /* __APPLE__ */

/* ---------------------------------------------------------------------------
 * Poll dispatcher
 * -----------------------------------------------------------------------*/


static unsigned long long pad_now_ms(void)
{
#ifdef _WIN32
    return (unsigned long long)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull +
           (unsigned long long)ts.tv_nsec / 1000000ull;
#endif
}

/* The port's keyboard and mouse into port 0, beside whatever pad is there. */
static void pad_poll_host_input(void)
{
    PadHostState* hs = &s_host_state[0];
    CellPadHostInput in;
    int focused = 1;
#ifdef _WIN32
    focused = pad_host_window_focused();
#elif defined(__APPLE__)
    if (rsx_metal_backend_window_focused) focused = rsx_metal_backend_window_focused();
#endif
    memset(&in, 0, sizeof in);
    in.lx = in.ly = in.rx = in.ry = 128;
    const int keyboard_used = s_host_input_fn(s_host_input_user, focused, &in);
    const int pad = hs->connected;
    s_host_pad0 = pad;
    if (!pad) {
        memset(hs, 0, sizeof *hs);
        hs->analog_lx = hs->analog_ly = hs->analog_rx = hs->analog_ry = 128;
    }
    /* Which of the two the player is on: a button, a stick well off its
     * centre or a trigger says the pad; the port says the keyboard. */
    const int pad_used = pad && (hs->buttons || hs->trigger_l2 > 48 || hs->trigger_r2 > 48 ||
                                 abs((int)hs->analog_lx - 128) > 56 || abs((int)hs->analog_ly - 128) > 56 ||
                                 abs((int)hs->analog_rx - 128) > 56 || abs((int)hs->analog_ry - 128) > 56);
    if (keyboard_used) s_host_keyboard_last = 1;
    else if (pad_used) s_host_keyboard_last = 0;

    hs->connected = 1;
    hs->buttons |= in.buttons;
    if (in.lx != 128 || in.ly != 128) { hs->analog_lx = in.lx; hs->analog_ly = in.ly; }
    if (in.rx != 128 || in.ry != 128) { hs->analog_rx = in.rx; hs->analog_ry = in.ry; }
    if (in.l2 > hs->trigger_l2) hs->trigger_l2 = in.l2;
    if (in.r2 > hs->trigger_r2) hs->trigger_r2 = in.r2;
}

int cellPad_preview(u16* buttons)
{
#if PAD_BACKEND_SDL
    static int active;
    if (s_pad_initialized) return 0;
    if (!buttons) {
        if (active) {
            pad_sdl_close_all();
            for (int i = 0; i < PAD_MAX_HOST_PORTS; ++i) s_host_kind[i] = CELL_PAD_HOST_NONE;
        }
        active = 0;
        return 0;
    }
    if (!active && !(active = pad_sdl_start())) return 0;
    PadHostState st[PAD_MAX_HOST_PORTS];
    pad_sdl_read(st);
    *buttons = st[0].buttons;
    return st[0].connected ? s_host_kind[0] : 0;
#else
    (void)buttons;
    return 0;
#endif
}

static cellPad_remap_fn s_remap;
void cellPad_set_remap(cellPad_remap_fn fn) { s_remap = fn; }

static void pad_poll_sweep(void);
static void pad_poll_backend(void)
{
    static unsigned long long s_last_ms = 0;
    unsigned long long now = pad_now_ms();
    if (s_last_ms && now - s_last_ms < PAD_POLL_INTERVAL_MS) return;
    if (!pad_lock_try()) return;   /* another thread is polling: its result serves this read */
    s_last_ms = now;
    /* A real pad streams reports at roughly this rate whether or not anything
     * changed, and libpad buffers them; a fresh sweep is a fresh report for
     * every port. cellPadGetData hands each one out exactly once. */
    for (int _i = 0; _i < PAD_MAX_HOST_PORTS; _i++) s_data_fresh[_i] = 1;
    pad_poll_sweep();
    pad_track_assign();
    pad_unlock();
}

/* One sweep of the host's devices into s_host_state, under the poll lock. */
static void pad_poll_sweep(void)
{
    /* PAD_NO_HOST=1: no controller and no key of the host's reaches the
     * title, and port 0 is a pad nobody touches.
     * For a run driven by PAD_FILE or PAD_SCRIPT: the controllers are read
     * whether or not the title's window is in front, so one lying on the
     * desk (a drifting stick, a bump) or in someone's hands for another
     * game steers a run that was meant to be hands-off.
     * PAD_NO_HOST=pads leaves out the controllers alone: a port's own
     * keyboard and mouse (cellPad_set_host_input) still come in, as when no
     * pad is plugged in -- a run that drives them through files of its own. */
    { static int no_host = -1;
      if (no_host < 0) {
          const char* e = getenv("PAD_NO_HOST");
          no_host = !e ? 0 : !strcmp(e, "pads") ? 2 : 1;
      }
      if (no_host) {
          PadHostState* hs = &s_host_state[0];
          hs->buttons = 0;
          hs->analog_lx = hs->analog_ly = 128;
          hs->analog_rx = hs->analog_ry = 128;
          hs->trigger_l2 = hs->trigger_r2 = 0;
          hs->connected = no_host == 1;
          if (no_host == 2 && s_host_input_fn) pad_poll_host_input();
          else hs->connected = 1;
          return;
      } }

#if PAD_BACKEND_XINPUT
    pad_poll_xinput();
#elif PAD_BACKEND_SDL
    pad_poll_sdl();
#elif PAD_BACKEND_CONSOLE
    pad_poll_console();
#endif
    if (s_remap) {
        for (int i = 0; i < PAD_MAX_HOST_PORTS; ++i) {
            PadHostState* hs = &s_host_state[i];
            if (!hs->connected || !s_remap(i, s_host_kind[i], &hs->buttons,
                                            &hs->trigger_l2, &hs->trigger_r2)) continue;
            hs->press_right = (hs->buttons & CELL_PAD_CTRL_RIGHT) ? 255 : 0;
            hs->press_left = (hs->buttons & CELL_PAD_CTRL_LEFT) ? 255 : 0;
            hs->press_up = (hs->buttons & CELL_PAD_CTRL_UP) ? 255 : 0;
            hs->press_down = (hs->buttons & CELL_PAD_CTRL_DOWN) ? 255 : 0;
            hs->press_triangle = (hs->buttons & CELL_PAD_CTRL_TRIANGLE) ? 255 : 0;
            hs->press_circle = (hs->buttons & CELL_PAD_CTRL_CIRCLE) ? 255 : 0;
            hs->press_cross = (hs->buttons & CELL_PAD_CTRL_CROSS) ? 255 : 0;
            hs->press_square = (hs->buttons & CELL_PAD_CTRL_SQUARE) ? 255 : 0;
            hs->press_l1 = (hs->buttons & CELL_PAD_CTRL_L1) ? 255 : 0;
            hs->press_r1 = (hs->buttons & CELL_PAD_CTRL_R1) ? 255 : 0;
        }
    }
    if (s_host_input_fn) {
        pad_poll_host_input();
        return;
    }
    if (!s_host_state[0].connected) pad_poll_keyboard();
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

s32 cellPadInit(u32 max_connect)
{
    printf("[cellPad] Init(max_connect=%u)\n", max_connect);

    if (s_pad_initialized)
        return CELL_PAD_ERROR_ALREADY_OPENED;

    /* The bound is the 127-slot pad table, not the 7 ports: larger requests
     * are accepted and clamped. Resistance: Fall of Man asks for 8; rejected,
     * the library stayed closed, every GetInfo failed and the title never
     * polled the pad -- stuck on "Press the START button". */
    if (max_connect == 0 || max_connect > 127)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    s_pad_initialized = 1;
    s_max_connect = max_connect > CELL_PAD_MAX_PORT_NUM ? CELL_PAD_MAX_PORT_NUM : max_connect;
    memset(s_port_setting, 0, sizeof(s_port_setting));
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++)
        pad_host_release(&s_host_state[i]);

    pad_lock();
    pad_init_backend();
    pad_unlock();

    /* Do an initial poll to detect connected controllers */
    pad_poll_backend();
    /* What is there at start is the baseline; only later changes are
     * flagged CELL_PAD_STATUS_ASSIGN_CHANGES. */
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        s_port_reported[i] = s_host_state[i].connected || i == 0;
        s_port_changed[i] = 0;
    }

    return CELL_OK;
}

s32 cellPadEnd(void)
{
    printf("[cellPad] End()\n");

    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    pad_lock();
    pad_shutdown_backend();
    pad_unlock();

    s_pad_initialized = 0;
    s_max_connect = 0;
    return CELL_OK;
}

void cellPad_poll(void)
{
    if (s_pad_initialized) {
        pad_poll_backend();
    }
}

/* HLE args are GUEST effective addresses; guest structs are BIG-ENDIAN. The
 * vm_write helpers from ppu_memory.h translate + byte-swap. (cellPad was
 * written for host pointers and was never actually invoked until its NIDs
 * were fixed.) These used to be redeclared here with a 64-bit address
 * parameter, which conflicts with the header now that it is included. */

s32 cellPadGetData(u32 port_no, CellPadData* data_guest)
{
    { static int _once = 0;
      if (!_once++) printf("[cellPad] GetData polling begins (port %u)\n", port_no); }
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    /* libio (FW 4.93) cellPadGetData: port_no > 126 (unsigned) or data == NULL
     * is INVALID_PARAMETER; a port whose connection byte is not set is
     * NO_DEVICE. libio has no comparison with max_connect, the byte is simply
     * never set for a port the connect handler refused, and a port at or past
     * max_connect is such a port. RPCS3 cellPad.cpp agrees. */
    if (port_no >= CELL_MAX_PADS || !data_guest)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    if (port_no >= s_max_connect)
        return CELL_PAD_ERROR_NO_DEVICE;

    /* Build in a local host struct, then copy to guest memory big-endian. */
    CellPadData _d; CellPadData* data = &_d;
    memset(data, 0, sizeof(CellPadData));

    /* Poll fresh state */
    pad_poll_backend();

    /* YDKJ_INJECT_PAD: the game's wait loop polls the pad (cellPadSetActDirect /
     * GetData) -- if it's parked on a "press button" prompt after loading, no
     * host input means it waits forever. Inject a real button PULSE (CROSS+START+
     * CIRCLE) so it advances. Legit input simulation, not forged pixels. */
    /* NOTE: cache getenv() -- this runs on every poll from multiple threads, and the
     * uncached version crashed deterministically (varying fault address = race). Every
     * other probe in this tree uses the cached `static int x=-1` pattern; match it. */
    static int  s_inj   = -1;
    static u16  s_btn   = 0x0008u;   /* default START */
    static long s_delay = 3000;
    if (s_inj < 0) {
        s_inj = getenv("YDKJ_INJECT_PAD") ? 1 : 0;
        const char* be = getenv("YDKJ_PAD_BTN");   if (be) s_btn   = (u16)strtoul(be,0,0);
        const char* de = getenv("YDKJ_PAD_DELAY"); if (de) s_delay = strtol(de,0,0);
    }
    /* Gate on WALL-CLOCK, not poll count: the game polls the pad hundreds of thousands
     * of times inside an early wait loop, so any count-based delay fires during init
     * (crash: guest ctr=0x0005F8A0 r3=0 -- button handler on an unconstructed object).
     * YDKJ_PAD_DELAY is now SECONDS to wait before the first injected press. */
    if (s_inj && port_no < PAD_MAX_HOST_PORTS) {
        static long _pc = 0; _pc++;
        /* Cheap counter gate FIRST: clock() is a slow call and this poll loop is hammered
         * by the guest from multiple threads; sampling it every poll perturbs timing. Only
         * consult the clock once every 256 polls, and never after arming. */
        static int     s_armed = 0;
        static clock_t s_t0    = 0;
        if (!s_armed) {
            if ((_pc & 0xFF) == 0) {
                if (!s_t0) s_t0 = clock();
                else if ((double)(clock() - s_t0) / (double)CLOCKS_PER_SEC >= (double)s_delay) s_armed = 1;
            }
            goto skip_inject;
        }
        u16 btn = s_btn; long delay = 0;
        /* Delay past init, then a single clean pulse every ~180 calls (press 15, release 165). */
        if (_pc > delay) {
            long ph = (_pc - delay) % 180;
            if (ph < 15) s_host_state[port_no].buttons |= btn;
            else         s_host_state[port_no].buttons &= ~btn;
            s_host_state[port_no].connected = 1;
        }
    }
skip_inject: ;

    if (port_no >= PAD_MAX_HOST_PORTS || (!s_host_state[port_no].connected && port_no != 0)) {
        goto emit;   /* data stays zeroed -> len=0 */
    }
    /* port 0 is always a valid (virtual) pad; s_host_state[0] is neutral if no
     * physical device, which yields no-buttons-pressed data below. */

    {
    PadHostState* hs = &s_host_state[port_no];
    u32 setting = s_port_setting[port_no];

    /* Determine data length based on port settings */
    s32 len = CELL_PAD_LEN_CHANGE_DEFAULT;
    if (setting & CELL_PAD_SETTING_SENSOR_ON)
        len = CELL_PAD_LEN_CHANGE_SENSOR_ON;
    else if (setting & CELL_PAD_SETTING_PRESS_ON)
        len = CELL_PAD_LEN_CHANGE_PRESS_ON;

    data->len = len;
    /* Finalize this call's packet freshness before any injected hold budget
     * advances. len=0 drain reads still build the ordinary payload, but do
     * not consume a PAD_FILE report. See the emission contract below. */
    {
        static int always = -1;
        if (always < 0) always = getenv("PAD_ALWAYS_CHANGE") ? 1 : 0;
        if (!always && port_no < PAD_MAX_HOST_PORTS && data->len) {
            if (!s_data_fresh[port_no]) data->len = 0;   /* nothing new: end the drain */
            else                        s_data_fresh[port_no] = 0;
        }
    }
    /* button[0] is reserved and 0 on hardware; button[1] carries the pad mode
     * in its high nibble (0x7) and len/2 in its low one. GH3 drops any packet
     * whose button[0] is non-zero -- with len (8) there, every press was
     * received and thrown away, and "Press any button" never advanced. */
    data->button[0] = 0;
    data->button[1] = (u16)(0x70 | ((len / 2) & 0xF));

    /* Digital buttons. hs->buttons packs both halves into one 16-bit mask
     * (SELECT=bit0..LEFT=bit7 = DIGITAL1; L2=bit8..SQUARE=bit15 = DIGITAL2).
     * Split correctly — writing the whole value into DIGITAL1 with DIGITAL2=0
     * left every face button (cross/circle/triangle/square, L1/L2/R1/R2) dead.
     * (via sagemono, PR #42) */
    data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] = (u16)(hs->buttons & 0xFF);
    data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] = (u16)((hs->buttons >> 8) & 0xFF);

    /* PAD_AUTOPRESS: headless bring-up input -- pulse CROSS then START every few
     * seconds of polling so boot screens that wait for input advance without a
     * human at the pad. Env-gated test scaffolding, off by default. */
    { static int s_ap = -1; static unsigned s_apn = 0;
      if (s_ap < 0) s_ap = getenv("PAD_AUTOPRESS") ? 1 : 0;
      if (s_ap && port_no == 0) {
          unsigned ph = s_apn++ % 240;
          if (ph < 12)
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] |= 0x40;   /* CROSS */
          else if (ph >= 120 && ph < 132)
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |= 0x08;   /* START */
      } }

    /* PAD_SCRIPT="<sec>:<mask>,<sec>:<mask>,..." -- press a NAMED button at a
     * given wall-clock second (or flip, under PAD_CLOCK=flips), each held ~250 ms. PAD_AUTOPRESS only pulses
     * CROSS and START, which is enough to clear a "press start" screen but not
     * to navigate a menu: You Don't Know Jack needs DOWN to move off its name
     * field before CROSS means anything. Masks are CELL_PAD_CTRL_* packed as
     * (DIGITAL2 << 8) | DIGITAL1: START 0x0008, UP 0x0010, DOWN 0x0040,
     * LEFT 0x0080, RIGHT 0x0020, CROSS 0x4000, CIRCLE 0x2000, TRIANGLE 0x1000.
     * Legit input simulation on the same footing as PAD_AUTOPRESS/PAD_STICK. */
    { static int s_sc = -1;
      static struct { double t; unsigned mask; } ev[256]; static int n_ev = 0;
      static unsigned long long t0 = 0;   /* not ULONGLONG: this builds on POSIX too */
      if (s_sc < 0) {
          s_sc = 0;
          const char* e = getenv("PAD_SCRIPT");
          if (e && *e) {
              s_sc = 1; t0 = GetTickCount64();
              const char* p = e;
              while (*p && n_ev < 256) {
                  double t = strtod(p, (char**)&p);
                  if (*p == ':') p++;
                  unsigned m = (unsigned)strtoul(p, (char**)&p, 0);
                  ev[n_ev].t = t; ev[n_ev].mask = m; n_ev++;
                  while (*p == ',' || *p == ' ') p++;
              }
              printf("[cellPad] PAD_SCRIPT: %d event(s)%s\n", n_ev,
                     *p ? " -- TRUNCATED at 256, the rest are ignored" : "");
          }
      }
      if (s_sc && port_no == 0) {
          double now = pad_clock(t0);
          /* Latch, do not window. A fixed time window is missed whenever the
           * title stops polling the pad for longer than the window (it does
           * exactly that on a loading screen), so the press silently never
           * happens. Fire on the first poll at or after the event time and
           * hold it for a fixed number of polls, which is what a real press
           * looks like regardless of poll rate. */
          static int fired[256], held[256];
          for (int i = 0; i < n_ev; i++) {
              if (!fired[i] && now >= ev[i].t) { fired[i] = 1; held[i] = 40; }
              if (held[i] > 0) {
                  held[i]--;
                  data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |= (u16)(ev[i].mask & 0xFF);
                  data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] |= (u16)((ev[i].mask >> 8) & 0xFF);
                  static int said[256];
                  if (!said[i]) { said[i] = 1;
                      printf("[cellPad] PAD_SCRIPT t=%.1fs press 0x%04X\n", ev[i].t, ev[i].mask); }
              }
          }
      } }

    /* PAD_FILE=<path> -- closed-loop input. Each poll, if the file holds a
     * button mask (same encoding as PAD_SCRIPT), press it for a fixed number
     * of positive guest reports and empty the file on admission. A driver
     * outside the process can look at the log or a frame dump, decide which
     * screen the title is on, and
     * write the next button -- which a fixed time schedule cannot do, because
     * a menu system with several screens wanders when driven blind.
     *
     *   echo 0x0008 > pad.txt    # START
     *   echo 0x4000 > pad.txt    # CROSS
     *   echo 0x0040 4 > pad.txt  # DOWN for 4 reports (menus auto-repeat a
     *                            # long hold; the default is 40)
     */
    { static int s_pf = -1; static char pf_path[512];
      static unsigned held_mask = 0; static int held_n = 0;
      if (s_pf < 0) { const char* e = getenv("PAD_FILE");
                      s_pf = (e && *e) ? 1 : 0;
                      if (s_pf) { strncpy(pf_path, e, sizeof pf_path - 1); pf_path[sizeof pf_path - 1] = 0; } }
      /* The file is polled at most every 30 ms: opening it on every pad read
       * (twice a frame) was 2-3% of the game thread in benchmark runs. */
      static unsigned long long s_pf_chk = 0;
      const unsigned long long pf_now = GetTickCount64();
      if (s_pf && port_no == 0) {
          if (held_n <= 0 && pf_now - s_pf_chk >= 30) {
              s_pf_chk = pf_now;
              FILE* f = fopen(pf_path, "rb");
              if (f) {
                  char buf[64]; buf[0] = 0;
                  if (fgets(buf, sizeof buf, f)) {
                      char* rest;
                      unsigned m = (unsigned)strtoul(buf, &rest, 0);
                      int n = (int)strtol(rest, 0, 0);
                      if (m) { held_mask = m; held_n = n > 0 ? n : 40;
                               printf("[cellPad] PAD_FILE press 0x%04X\n", m); fflush(stdout); }
                  }
                  fclose(f);
                  if (held_n > 0) { FILE* w = fopen(pf_path, "wb"); if (w) fclose(w); }
              }
          }
          if (held_n > 0) {
              if (data->len > 0) held_n--;
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |= (u16)(held_mask & 0xFF);
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] |= (u16)((held_mask >> 8) & 0xFF); }
      } }

    /* Analog sticks */
    /* PAD_STICK="lx,ly,rx,ry" (0-255, 128 = centred): hold the analog sticks at
     * fixed positions. Rubber Ducky drives its camera from the sticks and never
     * moves on its own, so with no host pad the view is frozen wherever it
     * started -- which can leave the subject of the demo off-screen or too far
     * away to make out. Legit input simulation, same footing as YDKJ_INJECT_PAD. */
    { static int s_st = -1;
      static unsigned char s_v[4] = {128,128,128,128};
      /* Optional 5th/6th fields: the seconds the hold starts and ends, so the menus
       * before gameplay are not driven by it (PAD_STICK="128,0,128,128,300,320"). */
      static double s_from = 0, s_until = 1e30; static unsigned long long s_t0 = 0;
      if (!s_t0) s_t0 = GetTickCount64();
      if (s_st < 0) { const char* e = getenv("PAD_STICK");
        s_st = e ? 1 : 0;
        if (e) { int a=128,b=128,c=128,d=128;
                 sscanf(e, "%d,%d,%d,%d,%lf,%lf", &a,&b,&c,&d,&s_from,&s_until);
                 s_v[0]=(unsigned char)a; s_v[1]=(unsigned char)b;
                 s_v[2]=(unsigned char)c; s_v[3]=(unsigned char)d; } }
      if (s_st && pad_clock(s_t0) >= s_from && pad_clock(s_t0) < s_until) { hs->analog_lx = s_v[0]; hs->analog_ly = s_v[1];
                  hs->analog_rx = s_v[2]; hs->analog_ry = s_v[3];
                  hs->connected = 1; }
      /* PAD_STICK_FILE=<path>: hold the sticks while that file exists (at the
       * PAD_STICK position, or the left stick forward), so a script can start
       * and stop the hold at the moments it cares about -- tools/autoplay_win.sh
       * holds forward while the battle HUD is up (AUTOPLAY_FORWARD=1), which
       * is how the first chapter reaches the scene where scenery breaks up. */
      { static int s_sf = -1; static char sf_path[512];
        static unsigned long long s_chk = 0; static int s_on = 0;
        if (s_sf < 0) { const char* e = getenv("PAD_STICK_FILE");
          s_sf = (e && *e) ? 1 : 0;
          if (s_sf) { strncpy(sf_path, e, sizeof sf_path - 1); sf_path[sizeof sf_path - 1] = 0;
                      if (!s_st) { s_v[0] = 128; s_v[1] = 0; s_v[2] = 128; s_v[3] = 128; } } }
        /* The file may name the position: "lx ly rx ry" (0-255, 128 centred),
         * so a script can steer and turn the camera; empty, the default. */
        static unsigned char f_v[4]; static int f_has = 0;
        if (s_sf && port_no == 0) {
          const unsigned long long now = GetTickCount64();
          if (now - s_chk >= 200) { s_chk = now;
            FILE* f = fopen(sf_path, "rb");
            const int on = f != NULL;
            if (f) {
              char buf[64]; int a, b, c, d;
              f_has = fgets(buf, sizeof buf, f) && sscanf(buf, "%d %d %d %d", &a, &b, &c, &d) == 4;
              if (f_has) { f_v[0] = (unsigned char)a; f_v[1] = (unsigned char)b; f_v[2] = (unsigned char)c; f_v[3] = (unsigned char)d; }
              fclose(f);
            }
            if (on != s_on) { s_on = on; printf("[cellPad] PAD_STICK_FILE hold %s\n", on ? "on" : "off"); fflush(stdout); } }
          if (s_on) { const unsigned char* v = f_has ? f_v : s_v;
                      hs->analog_lx = v[0]; hs->analog_ly = v[1];
                      hs->analog_rx = v[2]; hs->analog_ry = v[3]; hs->connected = 1; } } }
      /* PAD_SWEEP=<seconds per step>: walk the sticks through a fixed set of
       * deflections instead of holding one. Guessing a single stick position and
       * re-running costs ~5 minutes a try; a sweep answers "can input move the
       * camera anywhere useful" in one run, and the frame dumps say which step
       * paid off. Steps: centre, each left-stick direction, then each right. */
      { static int sw = -1; static clock_t t0 = 0;
        if (sw < 0) { const char* e = getenv("PAD_SWEEP");
                      sw = e ? atoi(e) : 0; if (sw < 0) sw = 0; }
        if (sw) {
            static const unsigned char steps[9][4] = {
                {128,128,128,128},
                {128,  0,128,128}, {128,255,128,128},
                {  0,128,128,128}, {255,128,128,128},
                {128,128,128,  0}, {128,128,128,255},
                {128,128,  0,128}, {128,128,255,128},
            };
            if (!t0) t0 = clock();
            long el = (long)((double)(clock() - t0) / (double)CLOCKS_PER_SEC);
            int k = (int)((el / (sw > 0 ? sw : 1)) % 9);
            hs->analog_lx = steps[k][0]; hs->analog_ly = steps[k][1];
            hs->analog_rx = steps[k][2]; hs->analog_ry = steps[k][3];
            hs->connected = 1;
            { static int lastk = -1;
              if (k != lastk) { lastk = k;
                fprintf(stderr, "[PADSWEEP] step %d: l=(%u,%u) r=(%u,%u)%c", k,
                        steps[k][0], steps[k][1], steps[k][2], steps[k][3], 10); } }
        } } }
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X] = hs->analog_rx;
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y] = hs->analog_ry;
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X]  = hs->analog_lx;
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y]  = hs->analog_ly;

    /* Pressure-sensitive buttons (only meaningful if PRESS_ON) */
    if (setting & CELL_PAD_SETTING_PRESS_ON) {
        data->button[CELL_PAD_BTN_OFFSET_PRESS_RIGHT]    = hs->press_right;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_LEFT]     = hs->press_left;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_UP]       = hs->press_up;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_DOWN]     = hs->press_down;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_TRIANGLE] = hs->press_triangle;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_CIRCLE]   = hs->press_circle;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_CROSS]    = hs->press_cross;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_SQUARE]   = hs->press_square;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_L1]       = hs->press_l1;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_R1]       = hs->press_r1;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_L2]       = hs->trigger_l2;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_R2]       = hs->trigger_r2;
        /* A button whose digital bit is set reads full pressure. Injected
         * input (PAD_FILE/PAD_SCRIPT/PAD_AUTOPRESS, keyboard) only sets the
         * digital bits, and the host values above zeroed any pressure it had
         * written -- so a title keying its menus off the pressure words (GH3,
         * Tornado Outbreak's title screen) never saw the press. */
        static const struct { u8 word; u8 bit; u8 off; } pm[] = {
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x20, CELL_PAD_BTN_OFFSET_PRESS_RIGHT },
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x80, CELL_PAD_BTN_OFFSET_PRESS_LEFT },
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x10, CELL_PAD_BTN_OFFSET_PRESS_UP },
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x40, CELL_PAD_BTN_OFFSET_PRESS_DOWN },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x10, CELL_PAD_BTN_OFFSET_PRESS_TRIANGLE },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x20, CELL_PAD_BTN_OFFSET_PRESS_CIRCLE },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x40, CELL_PAD_BTN_OFFSET_PRESS_CROSS },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x80, CELL_PAD_BTN_OFFSET_PRESS_SQUARE },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x04, CELL_PAD_BTN_OFFSET_PRESS_L1 },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x08, CELL_PAD_BTN_OFFSET_PRESS_R1 },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x01, CELL_PAD_BTN_OFFSET_PRESS_L2 },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x02, CELL_PAD_BTN_OFFSET_PRESS_R2 } };
        for (unsigned k = 0; k < sizeof pm / sizeof pm[0]; k++)
            if ((data->button[pm[k].word] & pm[k].bit) && data->button[pm[k].off] < 255)
                data->button[pm[k].off] = 255;
    }

    /* Sensor data (only meaningful if SENSOR_ON) */
    if (setting & CELL_PAD_SETTING_SENSOR_ON) {
        /* Default sensor values: accelerometer at rest (512 = 1g center) */
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_X] = 512;
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_Y] = 399; /* gravity */
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_Z] = 512;
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_G] = 512;
    }
    }  /* end connected block */

emit:
    /* A non-zero len means "here is a CHANGE packet" -- the constant is literally
     * named CELL_PAD_LEN_CHANGE_DEFAULT. Hardware reports len = 0 once the port
     * has nothing new, and titles DRAIN on that: The Simpsons Arcade Game's
     * input stage is
     *
     *     while (cellPadGetData(port, &d) == CELL_OK && d.len > 0) { ... }
     *
     * (func_0013CFA8, loop 0x13D648 -> 0x13D040). Reporting a change on every
     * call made that loop infinite: the main thread pegged one core inside
     * libpad and the title never got past its first rendered screen.
     *
     * Freshness was finalized before input injection above. Hand out one
     * packet per host report and report len = 0 for any read
     * after that until the next one arrives (pad_poll_backend sets the flag when
     * it actually re-polls, every PAD_POLL_INTERVAL_MS). That is what the
     * hardware does: a pad streams reports at a fixed rate whether or not
     * anything changed, and libpad buffers them.
     *
     * Reporting only on CHANGE instead is wrong and was tried: a HELD button
     * produces exactly one packet, so a title that reads button[] only when
     * len > 0 sees the press for a single frame and then sees nothing. In this
     * game that came out as jump being the only control that seemed to work and
     * attack firing once.
     *
     * PAD_ALWAYS_CHANGE=1 restores the old always-a-packet behaviour. */
    {
        unsigned int ea = (unsigned int)(uintptr_t)data_guest;
        vm_write32((unsigned long long)ea + 0, (unsigned int)data->len);   /* len (s32) */
        for (int _i = 0; _i < CELL_PAD_MAX_CODES; _i++)                    /* button[] u16 */
            vm_write16((unsigned long long)ea + 4 + (unsigned int)_i * 2, data->button[_i]);
    }
    return CELL_OK;
}

/* cellPadGetInfo (v1 API, NID 0x3AAAD464) — used by PSL1GHT's ioPadGetInfo.
 * Layout (RPCS3 cellPad.h CellPadInfo, all big-endian):
 *   +0x00 u32 max_connect        +0x04 u32 now_connect   +0x08 u32 system_info
 *   +0x0C u16 vendor_id[127]     +0x10A u16 product_id[127] +0x208 u8 status[127]
 *   (CELL_MAX_PADS / PSL1GHT MAX_PADS = 127 -- NOT 7; see below)
 * Leaving this unimplemented let the guest read stack garbage as pad state and
 * run off into the weeds before ever reaching gcm init. */
s32 cellPadGetInfo(CellPadInfo2* info)
{
    uint32_t gaddr = (uint32_t)(uintptr_t)info;
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (!gaddr)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    pad_poll_backend();

    /* Present a virtual pad on port 0 when nothing physical is attached, the
     * same as cellPadGetInfo2 does.
     *
     * The two entry points disagreed: GetInfo2 carried the fallback and GetInfo
     * did not, so which one a title imports decided whether it believed a
     * controller existed. The Orange Box's chooser imports GetInfo (v1) and
     * never GetInfo2, so it saw zero pads, opened "SIXAXIS wireless controller
     * not detected", took the auto-OK, and opened it again -- forever, before
     * it ever finished booting. Both entry points describe the same hardware
     * and have to answer the same way. */
    u32 connected = 0;
    for (u32 i = 0; i < s_max_connect && i < PAD_MAX_HOST_PORTS; i++)
        if (s_host_state[i].connected || i == 0) connected++;

    vm_write32(gaddr + 0x00, s_max_connect);
    vm_write32(gaddr + 0x04, connected);
    vm_write32(gaddr + 0x08, 0);                       /* system_info */
    /* CellPadInfo (v1) sizes its arrays by CELL_MAX_PADS = 127, not by the 7
     * ports: vendor_id[127] @0x0C, product_id[127] @0x10A, status[127] @0x208.
     * Packed for 7 ports, status landed at 0x28 and GH3 -- which reads
     * info+0x208+port -- saw port 0 disconnected and never polled the pad. */
    for (u32 i = 0; i < CELL_PAD_MAX_PORT_NUM; i++) {
        int on = (i < s_max_connect && i < PAD_MAX_HOST_PORTS &&
                  (s_host_state[i].connected || i == 0));
        vm_write16(gaddr + 0x00C + i * 2, on ? 0x054C : 0);   /* vendor: Sony  */
        vm_write16(gaddr + 0x10A + i * 2, on ? 0x0268 : 0);   /* product: DS3  */
        vm_write8(gaddr + 0x208 + i, (u8)((on ? CELL_PAD_STATUS_CONNECTED : 0) | pad_status_take(i)));
    }
    return CELL_OK;
}

s32 cellPadGetInfo2(CellPadInfo2* info_guest)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (!info_guest)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    /* Poll to get latest connection state */
    pad_poll_backend();

    /* Build in a local host struct, then copy to guest memory big-endian. */
    CellPadInfo2 _in; CellPadInfo2* info = &_in;
    memset(info, 0, sizeof(CellPadInfo2));
    info->max_connect = s_max_connect;

    u32 connected = 0;
    for (u32 i = 0; i < s_max_connect && i < PAD_MAX_HOST_PORTS; i++) {
        /* Always present a virtual pad on port 0 (standard emulator behavior) so
         * boot flows that block until a controller is connected can proceed even
         * with no physical device attached. */
        if (s_host_state[i].connected || i == 0) {
            info->port_status[i]       = CELL_PAD_STATUS_CONNECTED | pad_status_take(i);
            info->port_setting[i]      = s_port_setting[i];
            info->device_capability[i] = CELL_PAD_CAPABILITY_PS3_CONFORMITY
                                       | CELL_PAD_CAPABILITY_PRESS_MODE
                                       | CELL_PAD_CAPABILITY_SENSOR_MODE
                                       | CELL_PAD_CAPABILITY_HP_ANALOG_STICK
                                       | CELL_PAD_CAPABILITY_ACTUATOR;
            info->device_type[i]       = CELL_PAD_DEV_TYPE_STANDARD;
            connected++;
        } else {
            info->port_status[i] = CELL_PAD_STATUS_DISCONNECTED | pad_status_take(i);
        }
    }
    info->now_connect = connected;

    /* copy to guest big-endian (CellPadInfo2 is all u32 fields) */
    {
        unsigned int ea = (unsigned int)(uintptr_t)info_guest;
        for (unsigned int _o = 0; _o < sizeof(CellPadInfo2); _o += 4)
            vm_write32((unsigned long long)ea + _o, *(u32*)((char*)info + _o));
    }
    return CELL_OK;
}

/* cellPadPeriphGetInfo -- the peripheral-class view of the pad ports (NID
 * 0x4CC9B68D). LBP polls this during boot; leaving it unresolved returned
 * CELL_OK with the caller's CellPadPeriphInfo left as uninitialised stack
 * garbage, so the game read junk port_status/pclass_type for all 7 ports.
 *
 * Layout (SDK cell/pad/pad_codes.h) -- all u32, so the whole struct marshals
 * big-endian in one sweep like cellPadGetInfo2:
 *   max_connect, now_connect, system_info,
 *   port_status[7], port_setting[7], device_capability[7],
 *   device_type[7], pclass_type[7], pclass_profile[7]
 * We report a standard DUALSHOCK-class pad (pclass_type STANDARD = 0, no
 * profile bits) mirroring the ports cellPadGetInfo2 already reports. */
s32 cellPadPeriphGetInfo(CellPadPeriphInfo* info_guest)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (!info_guest)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    pad_poll_backend();

    CellPadPeriphInfo _in; CellPadPeriphInfo* info = &_in;
    memset(info, 0, sizeof(CellPadPeriphInfo));
    info->max_connect = s_max_connect;
    info->system_info = 0;

    u32 connected = 0;
    for (u32 i = 0; i < s_max_connect && i < CELL_PAD_MAX_PORT_NUM; i++) {
        /* Same virtual-pad-on-port-0 rule as cellPadGetInfo2, so both views of
         * the ports agree (a game that cross-checks them must see one truth). */
        if ((i < PAD_MAX_HOST_PORTS && s_host_state[i].connected) || i == 0) {
            info->port_status[i]       = CELL_PAD_STATUS_CONNECTED | pad_status_take(i);
            info->port_setting[i]      = s_port_setting[i];
            info->device_capability[i] = CELL_PAD_CAPABILITY_PS3_CONFORMITY
                                       | CELL_PAD_CAPABILITY_PRESS_MODE
                                       | CELL_PAD_CAPABILITY_SENSOR_MODE
                                       | CELL_PAD_CAPABILITY_HP_ANALOG_STICK
                                       | CELL_PAD_CAPABILITY_ACTUATOR;
            info->device_type[i]       = CELL_PAD_DEV_TYPE_STANDARD;
            info->pclass_type[i]       = CELL_PAD_PCLASS_TYPE_STANDARD;
            info->pclass_profile[i]    = 0;
            connected++;
        } else {
            info->port_status[i] = CELL_PAD_STATUS_DISCONNECTED | pad_status_take(i);
        }
    }
    info->now_connect = connected;

    { unsigned int ea = (unsigned int)(uintptr_t)info_guest;
      for (unsigned int _o = 0; _o < sizeof(CellPadPeriphInfo); _o += 4)
          vm_write32((unsigned long long)ea + _o, *(u32*)((char*)info + _o)); }

    { static int _n = 0;
      if (PS3_LOG_FIRST(_n, 2))
          printf("[cellPad] PeriphGetInfo(max=%u now=%u) -> STANDARD class\n",
                 info->max_connect, connected); }
    return CELL_OK;
}

s32 cellPadSetPortSetting(u32 port_no, u32 port_setting)
{
    printf("[cellPad] SetPortSetting(port=%u, setting=0x%X)\n",
           port_no, port_setting);

    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    s_port_setting[port_no] = port_setting;
    return CELL_OK;
}

/* cellPadInfoPressMode (NID 0x0E2DFAAD) / cellPadSetPressMode (NID 0xF83F8182)
 *
 * Press mode makes the digital buttons report an analog 0..255 pressure in the
 * extended part of CellPadData. A DS3 supports it, and the virtual pad reported
 * by cellPadGetInfo/GetInfo2 already advertises CELL_PAD_CAPABILITY_PRESS_MODE,
 * so these have to agree with that claim rather than fall through to the
 * unresolved-NID path.
 *
 * Info returns 1 when the port supports press mode; Set toggles it, recorded in
 * the same s_port_setting word cellPadSetPortSetting uses so a title that reads
 * the setting back sees what it asked for. */
s32 cellPadInfoPressMode(u32 port_no)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    return 1;                                  /* supported */
}

s32 cellPadSetPressMode(u32 port_no, u32 mode)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    if (mode)
        s_port_setting[port_no] |= CELL_PAD_SETTING_PRESS_ON;
    else
        s_port_setting[port_no] &= ~(u32)CELL_PAD_SETTING_PRESS_ON;
    return CELL_OK;
}

/* cellPadInfoSensorMode (NID 0x78200559) / cellPadSetSensorMode (NID 0xBE5BE3BA)
 *
 * The same pair for the SIXAXIS sensors, which the virtual pad also advertises
 * (CELL_PAD_CAPABILITY_SENSOR_MODE). Unresolved, Info answered 0 -- "no
 * sensors" from a pad whose capability word says otherwise -- and Set never
 * turned the sensor block of CellPadData on. With SENSOR_ON the packet grows to
 * CELL_PAD_LEN_CHANGE_SENSOR_ON and carries the at-rest readings (see
 * cellPadGetData), which is what a DS3 lying still reports. */
s32 cellPadInfoSensorMode(u32 port_no)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    return 1;                                  /* supported */
}

s32 cellPadSetSensorMode(u32 port_no, u32 mode)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    const u32 was = s_port_setting[port_no] & CELL_PAD_SETTING_SENSOR_ON;
    if (mode)
        s_port_setting[port_no] |= CELL_PAD_SETTING_SENSOR_ON;
    else
        s_port_setting[port_no] &= ~(u32)CELL_PAD_SETTING_SENSOR_ON;
    if (was != (s_port_setting[port_no] & CELL_PAD_SETTING_SENSOR_ON))
        printf("[cellPad] SetSensorMode(port %u) -> %s\n", port_no, mode ? "on" : "off");
    return CELL_OK;
}

s32 cellPadGetCapabilityInfo(u32 port_no, CellPadCapabilityInfo* info)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM || !info)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    u32 info_ea = (u32)(uintptr_t)info;
    for (u32 i = 0; i < CELL_PAD_MAX_CODES; i++)
        vm_write32(info_ea + i * 4, 0);

    /* Report standard DualShock 3 capabilities */
    vm_write32(info_ea, CELL_PAD_CAPABILITY_PS3_CONFORMITY
                        | CELL_PAD_CAPABILITY_PRESS_MODE
                        | CELL_PAD_CAPABILITY_SENSOR_MODE
                        | CELL_PAD_CAPABILITY_HP_ANALOG_STICK
                        | CELL_PAD_CAPABILITY_ACTUATOR);

    return CELL_OK;
}

s32 cellPadSetActDirect(u32 port_no, CellPadActParam* param)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM || !param)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    param = GUEST_PTR(param, CellPadActParam*);

    if (port_no >= PAD_MAX_HOST_PORTS)
        return CELL_OK;

    u16 lo, hi;
    pad_rumble_levels(param->motor[CELL_PAD_ACTUATOR_PARAM_SMALL],
                      param->motor[CELL_PAD_ACTUATOR_PARAM_LARGE], &lo, &hi);

#if PAD_BACKEND_XINPUT
    s_rumble[port_no].lo = lo;
    s_rumble[port_no].hi = hi;
    /* XInput keeps the motors at what they were last set to: no renewal. */
    if (s_host_state[port_no].connected) {
        XINPUT_VIBRATION vib;
        vib.wLeftMotorSpeed  = (WORD)lo;
        vib.wRightMotorSpeed = (WORD)hi;
        if (p_xi_set_state) p_xi_set_state((DWORD)port_no, &vib);
    }
#endif

#if PAD_BACKEND_CONSOLE
    /* The console keeps the motors at what they were last set to, as XInput does. */
    s_rumble[port_no].lo = lo;
    s_rumble[port_no].hi = hi;
    if (s_host_state[port_no].connected)
        ps3_console_pad_rumble((int)port_no, hi != 0, (u8)(lo >> 8));
#endif

#if PAD_BACKEND_SDL
    if (s_sdl_thread) {
        /* The pad thread sends it (pad_sdl_rumble_apply). */
        SDL_LockMutex(s_sdl_lock);
        s_rumble[port_no].lo = lo;
        s_rumble[port_no].hi = hi;
        s_sdl_rumble_new[port_no] = 1;
        SDL_UnlockMutex(s_sdl_lock);
    } else {
        /* No pad thread: the guest's polls talk to SDL, so this waits for one. */
        pad_lock();
        s_rumble[port_no].lo = lo;
        s_rumble[port_no].hi = hi;
        pad_sdl_rumble_send((int)port_no);
        pad_unlock();
    }
#endif

    return CELL_OK;
}

s32 cellPadClearBuf(u32 port_no)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    /* libio (FW 4.93) cellPadClearBuf: port_no > 126 -> INVALID_PARAMETER, a
     * port that is not connected -> NO_DEVICE, as for cellPadGetData. */
    if (port_no >= CELL_MAX_PADS)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    if (port_no >= s_max_connect)
        return CELL_PAD_ERROR_NO_DEVICE;

    /* Nothing to clear in our implementation -- state is polled fresh */
    return CELL_OK;
}

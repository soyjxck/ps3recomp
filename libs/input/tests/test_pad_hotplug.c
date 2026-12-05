/* cellPad's SDL controller hot-plug: a controller switched off and on again
 * (a DualSense over Bluetooth comes back with a new instance id) is opened
 * again without a restart, into the port it had; a new one goes into a free
 * port at the next sweep; the ports report the change once
 * (CELL_PAD_STATUS_ASSIGN_CHANGES), and no rumble is left over.
 *
 * The fork's backend has no device events: SDL's event queue is off, and each
 * sweep (pad_sdl_read) closes the pads SDL says are detached and opens, by
 * instance id (SDL_GetJoysticks), every listed pad no port holds. A pad thread sweeps every
 * PAD_POLL_INTERVAL_MS; here SDL_CreateThread fails, so each guest poll does
 * the sweep itself (the backend's own fallback) and every step is in order.
 *
 *   clang -std=gnu17 -I include $(pkg-config --cflags sdl3) \
 *         libs/input/tests/test_pad_hotplug.c $(pkg-config --libs sdl3) -lm -o /tmp/test_pad_hotplug && /tmp/test_pad_hotplug
 *
 * No controller is opened: the test defines every SDL call the backend makes
 * on a pad (they take precedence over libSDL3's, which has to be the shared
 * library), over a fake device list as SDL 3 gives it: instance ids, never 0
 * and never used twice, in a list the caller frees. A joystick with no
 * controller mapping is listed too and must be left alone.
 */
#include "../cellPad.c"
#include <assert.h>
#include <unistd.h>
#include <sys/mman.h>
uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
u32 cellGcm_flip_request_count(void) { return 0; }   /* PAD_CLOCK=flips */
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}

/* ---- the fake SDL ----------------------------------------------------------- */
typedef struct {
    SDL_JoystickID id;     /* SDL instance id; a reconnect gets a new one */
    int      guid;         /* which physical pad */
    int      present;      /* in the system's device list */
    int      mapped;       /* SDL has a controller mapping for it */
    uint32_t buttons;      /* SDL_GamepadButton bits */
    int      opens;        /* times SDL_OpenGamepad returned it */
    int      closed;       /* its handle was closed */
    unsigned rumble_lo, rumble_hi, rumble_calls;
} FakePad;
static FakePad s_fp[12];
static int s_nfp;
static int s_lists;        /* lists handed out: the backend frees each */

static FakePad* fake_new(SDL_JoystickID id, int guid)
{
    assert(id != 0);       /* 0 is "no joystick" in SDL 3 */
    FakePad* p = &s_fp[s_nfp++];
    memset(p, 0, sizeof *p);
    p->id = id; p->guid = guid; p->present = 1; p->mapped = 1;
    return p;
}
static FakePad* fake_by_id(SDL_JoystickID id)
{
    for (int i = 0; i < s_nfp; i++) if (s_fp[i].id == id) return &s_fp[i];
    return NULL;
}

/* SDL_malloc'ed and 0-terminated, as SDL's own: the backend SDL_free()s it. */
SDL_JoystickID* SDL_GetJoysticks(int* count)
{
    SDL_JoystickID* ids = (SDL_JoystickID*)SDL_malloc((size_t)(s_nfp + 1) * sizeof *ids);
    assert(ids);
    int n = 0;
    for (int i = 0; i < s_nfp; i++) if (s_fp[i].present) ids[n++] = s_fp[i].id;
    ids[n] = 0;
    if (count) *count = n;
    s_lists++;
    return ids;
}
bool SDL_IsGamepad(SDL_JoystickID id) { FakePad* p = fake_by_id(id); return p && p->present && p->mapped; }
SDL_GUID SDL_GetJoystickGUIDForID(SDL_JoystickID id)
{
    SDL_GUID g; memset(&g, 0, sizeof g);
    FakePad* p = fake_by_id(id);
    if (p) g.data[0] = (Uint8)p->guid;
    return g;
}
const char* SDL_GetJoystickNameForID(SDL_JoystickID id) { (void)id; return "Fake joystick"; }
Uint16 SDL_GetJoystickVendorForID(SDL_JoystickID id) { (void)id; return 0x1234; }
Uint16 SDL_GetJoystickProductForID(SDL_JoystickID id) { (void)id; return 0x5678; }
SDL_Gamepad* SDL_OpenGamepad(SDL_JoystickID id)
{
    FakePad* p = fake_by_id(id);
    if (!p || !p->present || !p->mapped) return NULL;
    p->opens++; p->closed = 0;
    return (SDL_Gamepad*)p;
}
void SDL_CloseGamepad(SDL_Gamepad* gc) { ((FakePad*)gc)->closed = 1; }
bool SDL_GamepadConnected(SDL_Gamepad* gc) { return ((FakePad*)gc)->present != 0; }
SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad* gc) { return gc ? ((FakePad*)gc)->id : 0; }
SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad* gc) { (void)gc; return SDL_GAMEPAD_TYPE_PS5; }
const char* SDL_GetGamepadName(SDL_Gamepad* gc) { (void)gc; return "Fake DualSense"; }
Uint16 SDL_GetGamepadVendor(SDL_Gamepad* gc) { (void)gc; return 0x054c; }
Uint16 SDL_GetGamepadProduct(SDL_Gamepad* gc) { (void)gc; return 0x0ce6; }
/* true is success in SDL 3 */
bool SDL_RumbleGamepad(SDL_Gamepad* gc, Uint16 lo, Uint16 hi, Uint32 ms)
{
    (void)ms;
    FakePad* p = (FakePad*)gc;
    assert(!p->closed);
    p->rumble_lo = lo; p->rumble_hi = hi; p->rumble_calls++;
    return true;
}
bool SDL_GetGamepadButton(SDL_Gamepad* gc, SDL_GamepadButton b)
{
    return ((((FakePad*)gc)->buttons >> b) & 1u) != 0;
}
Sint16 SDL_GetGamepadAxis(SDL_Gamepad* gc, SDL_GamepadAxis a) { (void)gc; (void)a; return 0; }
void SDL_UpdateGamepads(void) {}
SDL_InitFlags SDL_WasInit(SDL_InitFlags flags) { return flags; }
bool SDL_InitSubSystem(SDL_InitFlags flags) { (void)flags; return true; }
const char* SDL_GetError(void) { return "fake"; }
void SDL_SetJoystickEventsEnabled(bool enabled) { (void)enabled; }
void SDL_SetGamepadEventsEnabled(bool enabled) { (void)enabled; }
/* No pad thread: the guest's polls sweep (pad_poll_sdl's fallback).
 * SDL_CreateThread is a macro over this one in SDL 3. */
SDL_Thread* SDL_CreateThreadRuntime(SDL_ThreadFunction fn, const char* name, void* data,
                                    SDL_FunctionPointer begin, SDL_FunctionPointer end)
{ (void)fn; (void)name; (void)data; (void)begin; (void)end; return NULL; }

/* ---- helpers ---------------------------------------------------------------- */
static void poll_once(void)
{
    usleep((PAD_POLL_INTERVAL_MS + 2) * 1000);
    cellPad_poll();
}
/* port_status[port] from cellPadGetInfo2 (guest big-endian). */
static u32 info_status(u32 port)
{
    const uint32_t ea = 0x1000;
    assert(cellPadGetInfo2((CellPadInfo2*)(uintptr_t)ea) == CELL_OK);
    const uint8_t* b = vm_base + ea + 12 + port * 4;
    return (u32)b[0] << 24 | (u32)b[1] << 16 | (u32)b[2] << 8 | b[3];
}
/* DIGITAL2 of cellPadGetData(port) (0 if it reported nothing new). */
static unsigned data_digital2(u32 port)
{
    const uint32_t ea = 0x2000;
    usleep((PAD_POLL_INTERVAL_MS + 2) * 1000);
    assert(cellPadGetData(port, (CellPadData*)(uintptr_t)ea) == CELL_OK);
    const uint8_t* b = vm_base + ea + 4 + CELL_PAD_BTN_OFFSET_DIGITAL2 * 2;
    return (unsigned)b[0] << 8 | b[1];
}
#define CROSS_BIT  0x40u   /* in DIGITAL2 */
#define CIRCLE_BIT 0x20u

/* ---- the tests -------------------------------------------------------------- */
int main(void)
{
    vm_base = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(vm_base != MAP_FAILED);

    /* A DualSense is on at start: port 0. */
    FakePad* a = fake_new(1, 0xA5);
    assert(cellPadInit(4) == CELL_OK);
    assert(!s_sdl_thread);
    assert(a->opens == 1 && s_sdl_controllers[0] == (SDL_Gamepad*)a);
    assert(a->rumble_calls == 1 && a->rumble_lo == 0 && a->rumble_hi == 0);   /* motors off at open */
    assert(info_status(0) == CELL_PAD_STATUS_CONNECTED);   /* what is there at start: no change flag */
    a->buttons = 1u << SDL_GAMEPAD_BUTTON_SOUTH;
    assert(data_digital2(0) & CROSS_BIT);
    a->buttons = 0;

    /* The title asks for rumble: it reaches the controller. */
    CellPadActParam* act = (CellPadActParam*)(vm_base + 0x3000);
    act->motor[CELL_PAD_ACTUATOR_PARAM_SMALL] = 1;
    act->motor[CELL_PAD_ACTUATOR_PARAM_LARGE] = 255;
    assert(cellPadSetActDirect(0, (CellPadActParam*)(uintptr_t)0x3000) == CELL_OK);
    assert(a->rumble_lo == 65535 && a->rumble_hi == 65535);

    /* Switched off: SDL says it is detached. */
    a->present = 0;
    poll_once();
    assert(a->closed && s_sdl_controllers[0] == NULL);
    assert(s_rumble[0].lo == 0 && s_rumble[0].hi == 0 && s_rumble[0].sent_ms == 0);
    assert(info_status(0) == CELL_PAD_STATUS_CONNECTED);   /* port 0 is the virtual pad: still there */

    /* Switched on again: the same pad, a new instance id. Port 0 again, motors
     * off, nothing of the old rumble renewed. */
    FakePad* a2 = fake_new(7, 0xA5);
    poll_once();
    assert(a2->opens == 1 && s_sdl_controllers[0] == (SDL_Gamepad*)a2);
    assert(a2->rumble_calls == 1 && a2->rumble_lo == 0 && a2->rumble_hi == 0);
    a2->buttons = 1u << SDL_GAMEPAD_BUTTON_SOUTH;
    assert(data_digital2(0) & CROSS_BIT);                   /* it plays again */
    a2->buttons = 0;
    usleep((PAD_RUMBLE_RENEW_MS + 50) * 1000);
    poll_once();
    assert(a2->rumble_calls == 1);                          /* no old rumble came back */

    /* A second controller: found by the next sweep, on port 1, flagged once. */
    FakePad* b = fake_new(9, 0xB6);
    poll_once();
    assert(b->opens == 1 && s_sdl_controllers[1] == (SDL_Gamepad*)b);
    assert(a2->opens == 1);                                 /* the open one is not opened twice */
    assert(info_status(1) == (CELL_PAD_STATUS_CONNECTED | CELL_PAD_STATUS_ASSIGN_CHANGES));
    assert(info_status(1) == CELL_PAD_STATUS_CONNECTED);
    b->buttons = 1u << SDL_GAMEPAD_BUTTON_EAST;
    assert(data_digital2(1) & CIRCLE_BIT);
    b->buttons = 0;

    /* Both go off; the second one comes back first: it gets port 1 back, the
     * port its GUID had, not the lowest free one. */
    a2->present = 0; b->present = 0;
    poll_once();
    assert(!s_sdl_controllers[0] && !s_sdl_controllers[1]);
    assert(info_status(1) == (CELL_PAD_STATUS_DISCONNECTED | CELL_PAD_STATUS_ASSIGN_CHANGES));
    assert(info_status(1) == CELL_PAD_STATUS_DISCONNECTED);
    FakePad* b2 = fake_new(11, 0xB6);
    poll_once();
    assert(s_sdl_controllers[1] == (SDL_Gamepad*)b2 && !s_sdl_controllers[0]);
    FakePad* a3 = fake_new(12, 0xA5);
    poll_once();
    assert(s_sdl_controllers[0] == (SDL_Gamepad*)a3);

    /* A new pad with no history takes the lowest free port. */
    FakePad* c = fake_new(13, 0xC7);
    poll_once();
    assert(s_sdl_controllers[2] == (SDL_Gamepad*)c);

    /* A joystick with no controller mapping is listed, and left alone: it
     * takes no port, at this sweep or a later one. Instance ids are unsigned
     * in SDL 3: one past INT32_MAX is a pad like any other. */
    FakePad* j = fake_new(14, 0xD8);
    j->mapped = 0;
    poll_once();
    poll_once();
    assert(j->opens == 0 && s_sdl_controllers[3] == NULL);
    FakePad* d = fake_new(0x90000001u, 0xE9);
    poll_once();
    assert(d->opens == 1 && s_sdl_controllers[3] == (SDL_Gamepad*)d);
    assert(s_host_kind[3] == CELL_PAD_HOST_PS5);
    assert(s_lists > 8);   /* every sweep asked for the list */

    assert(cellPadEnd() == CELL_OK);
    assert(a3->closed && b2->closed && c->closed && d->closed);
    printf("test_pad_hotplug: ok\n");
    return 0;
}

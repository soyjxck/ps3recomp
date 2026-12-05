/* cellPad's SDL backend reads face buttons by position, on a Nintendo-layout
 * pad too, and sets its hints before the gamepad subsystem starts.
 *
 * A PS3 title shows PS3 symbols, so what counts is where a button is: the
 * bottom one is Cross, the right one Circle, the left one Square, the top one
 * Triangle. SDL 3 names a gamepad's face buttons by position (SOUTH, EAST,
 * WEST, NORTH) whatever is printed on them, and has no hint to ask for the
 * printed labels: SDL 2's SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, which the
 * backend used to set to "0" for this, is gone. The test checks that
 *
 *   - a Switch Pro controller's bottom button (printed B) is Cross and its
 *     right one (printed A) Circle, left (Y) Square, top (X) Triangle, and
 *     the port says it holds a Nintendo pad (for a port's button prompts);
 *   - the backend sets no hint about button labels, and the hints it does
 *     set (a DualShock 4's and DualSense's enhanced reports, which carry the
 *     rumble over Bluetooth, among them) are set before the subsystem starts;
 *   - the subsystem is not started twice.
 *
 * The backend starts SDL on its pad thread (pad_sdl_start). Here the thread
 * cannot be made, so cellPadInit starts SDL itself (the backend's own
 * fallback) and everything has happened when it returns.
 *
 *   clang -std=gnu17 -I include $(pkg-config --cflags sdl3) \
 *         libs/input/tests/test_pad_face_button_hint.c $(pkg-config --libs sdl3) -lm \
 *         -o /tmp/test_pad_face_button_hint && /tmp/test_pad_face_button_hint
 *
 * No controller is opened: the test defines the SDL calls the backend makes
 * (they take precedence over libSDL3's, which has to be the shared library).
 * test_pad_sdl3_virtual.c asks the real SDL the same of a virtual pad.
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
u32 cellGcm_flip_request_count(void) { return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}

/* ---- a fake SDL that keeps the order things were done in ------------------- */
static int s_inited;                       /* the gamepad subsystem is up */
static int s_init_calls;
static int s_hints, s_hints_after_init;    /* hints set, and those set too late */
static int s_label_hints;                  /* hints about button labels */
static int s_enhanced_seen, s_enhanced_before_init;
static char s_enhanced[16];

bool SDL_SetHint(const char* name, const char* value)
{
    s_hints++;
    if (s_inited) s_hints_after_init++;
    if (strstr(name, "BUTTON_LABELS")) s_label_hints++;
    if (strcmp(name, SDL_HINT_JOYSTICK_ENHANCED_REPORTS) == 0) {
        s_enhanced_seen++;
        s_enhanced_before_init = !s_inited;
        snprintf(s_enhanced, sizeof s_enhanced, "%s", value);
    }
    return true;
}
SDL_InitFlags SDL_WasInit(SDL_InitFlags flags) { return s_inited ? flags : 0; }
/* true is success in SDL 3 */
bool SDL_InitSubSystem(SDL_InitFlags flags)
{
    assert(flags == SDL_INIT_GAMEPAD);
    s_init_calls++;
    s_inited = 1;
    return true;
}
const char* SDL_GetError(void) { return "fake"; }
void SDL_SetJoystickEventsEnabled(bool enabled) { assert(!enabled); }
void SDL_SetGamepadEventsEnabled(bool enabled) { assert(!enabled); }
/* No pad thread: cellPadInit starts the subsystem itself. SDL_CreateThread is
 * a macro over this one in SDL 3. */
SDL_Thread* SDL_CreateThreadRuntime(SDL_ThreadFunction fn, const char* name, void* data,
                                    SDL_FunctionPointer begin, SDL_FunctionPointer end)
{ (void)fn; (void)name; (void)data; (void)begin; (void)end; return NULL; }

/* One pad, when s_pad_on: a Switch Pro controller, its buttons by position. */
static int s_pad_on;
static uint32_t s_buttons;                 /* SDL_GamepadButton bits */
static int s_pad;                          /* its handle is this one's address */
SDL_JoystickID* SDL_GetJoysticks(int* count)
{
    SDL_JoystickID* ids = (SDL_JoystickID*)SDL_malloc(2 * sizeof *ids);
    assert(ids);
    ids[0] = s_pad_on ? 5 : 0; ids[1] = 0;
    if (count) *count = s_pad_on ? 1 : 0;
    return ids;
}
bool SDL_IsGamepad(SDL_JoystickID id) { return s_pad_on && id == 5; }
SDL_GUID SDL_GetJoystickGUIDForID(SDL_JoystickID id) { SDL_GUID g; memset(&g, 0, sizeof g); g.data[0] = (Uint8)id; return g; }
SDL_Gamepad* SDL_OpenGamepad(SDL_JoystickID id) { return s_pad_on && id == 5 ? (SDL_Gamepad*)&s_pad : NULL; }
void SDL_CloseGamepad(SDL_Gamepad* gc) { (void)gc; }
bool SDL_GamepadConnected(SDL_Gamepad* gc) { (void)gc; return s_pad_on != 0; }
SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad* gc) { (void)gc; return 5; }
SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad* gc) { (void)gc; return SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO; }
const char* SDL_GetGamepadName(SDL_Gamepad* gc) { (void)gc; return "Fake Switch Pro Controller"; }
Uint16 SDL_GetGamepadVendor(SDL_Gamepad* gc) { (void)gc; return 0x057e; }
Uint16 SDL_GetGamepadProduct(SDL_Gamepad* gc) { (void)gc; return 0x2009; }
bool SDL_RumbleGamepad(SDL_Gamepad* gc, Uint16 lo, Uint16 hi, Uint32 ms) { (void)gc; (void)lo; (void)hi; (void)ms; return true; }
bool SDL_GetGamepadButton(SDL_Gamepad* gc, SDL_GamepadButton b) { (void)gc; return ((s_buttons >> b) & 1u) != 0; }
Sint16 SDL_GetGamepadAxis(SDL_Gamepad* gc, SDL_GamepadAxis a) { (void)gc; (void)a; return 0; }
void SDL_UpdateGamepads(void) {}

/* DIGITAL2 of cellPadGetData(0) (0 if it reported nothing new). */
static unsigned data_digital2(void)
{
    const uint32_t ea = 0x2000;
    usleep((PAD_POLL_INTERVAL_MS + 2) * 1000);
    assert(cellPadGetData(0, (CellPadData*)(uintptr_t)ea) == CELL_OK);
    const uint8_t* b = vm_base + ea + 4 + CELL_PAD_BTN_OFFSET_DIGITAL2 * 2;
    return (unsigned)b[0] << 8 | b[1];
}
#define TRIANGLE_BIT 0x10u   /* in DIGITAL2 */
#define CIRCLE_BIT   0x20u
#define CROSS_BIT    0x40u
#define SQUARE_BIT   0x80u
#define FACE_BITS    (TRIANGLE_BIT | CIRCLE_BIT | CROSS_BIT | SQUARE_BIT)

int main(void)
{
    vm_base = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(vm_base != MAP_FAILED);

    /* Something else already started the gamepad subsystem: the backend does
     * not start it again, and asks nothing about button labels. */
    s_inited = 1;
    assert(cellPadInit(4) == CELL_OK);
    assert(!s_sdl_thread);
    assert(s_init_calls == 0);
    assert(s_label_hints == 0);
    assert(s_enhanced_seen == 1 && strcmp(s_enhanced, "1") == 0);
    assert(cellPadEnd() == CELL_OK);

    /* Nobody did: every hint was set before the subsystem started. */
    s_inited = 0;
    s_hints = s_hints_after_init = s_enhanced_seen = 0;
    assert(cellPadInit(4) == CELL_OK);
    assert(s_init_calls == 1);
    assert(s_hints > 0 && s_hints_after_init == 0);
    assert(s_label_hints == 0);
    assert(s_enhanced_seen == 1 && strcmp(s_enhanced, "1") == 0 && s_enhanced_before_init);

    /* A Switch Pro controller: its buttons by where they are. The bottom one
     * (printed B) is Cross, the right one (printed A) Circle, the left one
     * (printed Y) Square, the top one (printed X) Triangle. */
    s_pad_on = 1;
    (void)data_digital2();
    assert(s_sdl_controllers[0] == (SDL_Gamepad*)&s_pad);
    assert(cellPad_host_kind(0) == CELL_PAD_HOST_SWITCH);
    static const struct { SDL_GamepadButton sdl; unsigned bit; } face[] = {
        { SDL_GAMEPAD_BUTTON_SOUTH, CROSS_BIT },  { SDL_GAMEPAD_BUTTON_EAST, CIRCLE_BIT },
        { SDL_GAMEPAD_BUTTON_WEST, SQUARE_BIT },  { SDL_GAMEPAD_BUTTON_NORTH, TRIANGLE_BIT },
    };
    for (unsigned i = 0; i < sizeof face / sizeof face[0]; i++) {
        s_buttons = 1u << face[i].sdl;
        const unsigned d2 = data_digital2();
        assert((d2 & FACE_BITS) == face[i].bit);
        s_buttons = 0;
        assert((data_digital2() & FACE_BITS) == 0);
    }
    assert(cellPadEnd() == CELL_OK);

    printf("test_pad_face_button_hint: ok\n");
    return 0;
}

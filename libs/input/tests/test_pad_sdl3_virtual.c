/* cellPad's SDL backend against the real SDL 3, with SDL's own virtual
 * joysticks for controllers: nothing here is faked, so it also runs where the
 * other pad tests cannot (Windows, where SDL is a DLL whose calls a test
 * cannot stand in for), and it needs no hardware.
 *
 *   - the backend starts SDL itself, on its pad thread, and says so
 *     (SDL 3's calls answer true for success; SDL 2's answered 0);
 *   - a mappings file named by PAD_MAPPINGS is loaded;
 *   - a pad that appears after the start takes port 0, one that appears
 *     later port 1; a pad taken away frees its port and gets it back when it
 *     returns (a new instance id, the same GUID), whatever came in between;
 *   - buttons, sticks and triggers arrive, the face buttons by position: on
 *     a pad SDL takes for a Switch Pro controller the bottom button, which
 *     SDL says is printed B, is Cross, and the right one (printed A) Circle;
 *   - the port's kind follows the pad (Xbox, PlayStation 4/5, Nintendo);
 *   - cellPadSetActDirect reaches the pad's two motors, and stops them;
 *   - cellPadEnd and a second cellPadInit give the same ports again.
 *
 *   POSIX:   cc -std=gnu17 -I include $(pkg-config --cflags sdl3) \
 *               libs/input/tests/test_pad_sdl3_virtual.c $(pkg-config --libs sdl3) -lm \
 *               -o /tmp/test_pad_sdl3_virtual && /tmp/test_pad_sdl3_virtual
 *   Windows: clang -std=gnu17 -DPS3RECOMP_PAD_USE_SDL3 -I include -I <SDL3>/include \
 *               libs/input/tests/test_pad_sdl3_virtual.c <SDL3>/lib/x64/SDL3.lib -luser32 \
 *               -o test_pad_sdl3_virtual.exe      (SDL3.dll beside it)
 *
 * With an argument, a controller mappings file (a port's gamecontrollerdb.txt):
 * it is loaded instead of the test's own, and the backend's
 * "[cellPad] N controller mappings" line says how many SDL took from it.
 */
#include "../cellPad.c"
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

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "test_pad_sdl3_virtual: FAILED line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
/* The pad thread sweeps every PAD_POLL_INTERVAL_MS: give it up to 3 s. */
#define WAIT_FOR(expr) do { int ok_ = 0; \
    for (int t_ = 0; t_ < 3000 && !(ok_ = (expr)); t_ += 5) SDL_Delay(5); \
    if (!ok_) { fprintf(stderr, "test_pad_sdl3_virtual: FAILED line %d, waited for: %s\n", __LINE__, #expr); return 1; } \
    } while (0)

/* ---- the virtual pads -------------------------------------------------------- */
typedef struct { volatile unsigned lo, hi, calls; } Motors;
static Motors s_motors[8];

static bool SDLCALL on_rumble(void* userdata, Uint16 lo, Uint16 hi)
{
    Motors* m = (Motors*)userdata;
    m->lo = lo; m->hi = hi; m->calls++;
    return true;
}

/* A gamepad with every button and axis, and two motors. 0 if SDL refuses. */
static SDL_JoystickID attach(Uint16 vendor, Uint16 product, const char* name, Motors* motors)
{
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.vendor_id = vendor;
    d.product_id = product;
    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
    d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    d.name = name;
    d.userdata = motors;
    d.Rumble = on_rumble;
    return SDL_AttachVirtualJoystick(&d);
}

/* ---- what the title reads ---------------------------------------------------- */
/* One 16-bit word of cellPadGetData(port) (PAD_ALWAYS_CHANGE: a report every read). */
static unsigned data_word(u32 port, int offset)
{
    const uint32_t ea = 0x2000;
    memset(vm_base + ea, 0, sizeof(CellPadData));
    if (cellPadGetData(port, (CellPadData*)(uintptr_t)ea) != CELL_OK) return 0xFFFFu;
    const uint8_t* b = vm_base + ea + 4 + offset * 2;
    return (unsigned)b[0] << 8 | b[1];
}
#define D1(port) data_word(port, CELL_PAD_BTN_OFFSET_DIGITAL1)
#define D2(port) data_word(port, CELL_PAD_BTN_OFFSET_DIGITAL2)
/* DIGITAL1 / DIGITAL2 bits */
#define SELECT 0x01u
#define L3     0x02u
#define R3     0x04u
#define START  0x08u
#define UP     0x10u
#define RIGHT  0x20u
#define DOWN   0x40u
#define LEFT   0x80u
#define L2     0x01u
#define R2     0x02u
#define L1     0x04u
#define R1     0x08u
#define TRI    0x10u
#define CIRCLE 0x20u
#define CROSS  0x40u
#define SQUARE 0x80u

static s32 set_motors(u32 port, u8 small_on, u8 large)
{
    CellPadActParam* p = (CellPadActParam*)(vm_base + 0x3000);
    memset(p, 0, sizeof *p);
    p->motor[CELL_PAD_ACTUATOR_PARAM_SMALL] = small_on;
    p->motor[CELL_PAD_ACTUATOR_PARAM_LARGE] = large;
    return cellPadSetActDirect(port, (CellPadActParam*)(uintptr_t)0x3000);
}

static void set_env(const char* name, const char* value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

int main(int argc, char** argv)
{
    vm_base = (uint8_t*)calloc(1, 0x10000);
    CHECK(vm_base);
    set_env("PAD_NO_KEYBOARD", "1");       /* port 0 with no pad is at rest, whatever is typed meanwhile */
    set_env("PAD_ALWAYS_CHANGE", "1");
    /* The machine's own controllers, if any are plugged in, keep the ports
     * they get: the test's pads take the free ones after them (below). */

    /* A mappings file of the test's own: one made-up device SDL cannot know. */
    static const char kGuid[] = "0300000079da00000101000000000000";
    char own[512] = "";
    if (argc > 1) {
        set_env("PAD_MAPPINGS", argv[1]);
    } else {
        const char* tmp = getenv("TEMP");
        if (!tmp || !*tmp) tmp = getenv("TMPDIR");
        if (!tmp || !*tmp) tmp = "/tmp";
        snprintf(own, sizeof own, "%s/test_pad_sdl3_virtual_mappings.txt", tmp);
        FILE* f = fopen(own, "w");
        CHECK(f);
        /* (a line is taken only if it names this platform, as SDL names it) */
        fprintf(f, "# test_pad_sdl3_virtual\n%s,Test Mapped Pad,a:b0,b:b1,x:b2,y:b3,start:b9,leftx:a0,lefty:a1,platform:%s,\n",
                kGuid, SDL_GetPlatform());
        fclose(f);
        set_env("PAD_MAPPINGS", own);
    }

    /* Nothing started SDL: the backend does, on its pad thread. */
    CHECK(SDL_WasInit(SDL_INIT_GAMEPAD) == 0);
    CHECK(cellPadInit(4) == CELL_OK);
    CHECK(s_sdl_thread != NULL);
    WAIT_FOR(SDL_WasInit(SDL_INIT_GAMEPAD) != 0);
    if (own[0]) {
        char* m = NULL;
        WAIT_FOR((m = SDL_GetGamepadMappingForGUID(SDL_StringToGUID(kGuid))) != NULL);
        CHECK(strstr(m, "Test Mapped Pad") != NULL);
        SDL_free(m);
        remove(own);
    }

    /* The ports the machine's own controllers hold, if it has any: the test's
     * pads take the free ones in order. */
    SDL_Delay(300);
    cellPad_poll();
    int base = 0;
    while (base < PAD_MAX_HOST_PORTS && s_host_state[base].connected) base++;
    if (base + 2 > PAD_MAX_HOST_PORTS) {
        printf("test_pad_sdl3_virtual: SKIP, %d real controllers leave no two free ports\n", base);
        cellPadEnd();
        return 0;
    }
    const u32 p0 = (u32)base, p1 = (u32)base + 1;

    /* ---- a pad plugged in after the start: the first free port ---------------- */
    Motors* ma = &s_motors[0];
    const SDL_JoystickID a = attach(0x045e, 0x02ea, "Virtual Xbox One Pad", ma);
    CHECK(a != 0);
    WAIT_FOR((cellPad_poll(), s_host_state[p0].connected));
    CHECK(SDL_GetGamepadFromID(a) != NULL);                /* the backend opened it */
    CHECK(s_host_kind[p0] == CELL_PAD_HOST_XBOX);
    CHECK(ma->lo == 0 && ma->hi == 0);                     /* motors off at open (SDL passes on changes only) */

    /* At rest: nothing pressed, sticks centred, triggers out. */
    SDL_Joystick* ja = SDL_OpenJoystick(a);
    CHECK(ja != NULL);
    CHECK(SDL_SetJoystickVirtualAxis(ja, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MIN));
    CHECK(SDL_SetJoystickVirtualAxis(ja, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MIN));
    WAIT_FOR(D1(p0) == 0 && D2(p0) == 0);
    CHECK(data_word(p0, CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X) == 128);
    CHECK(data_word(p0, CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y) == 128);
    CHECK(data_word(p0, CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X) == 128);
    CHECK(data_word(p0, CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y) == 128);

    /* Every button, by position. */
    static const struct { SDL_GamepadButton sdl; int word; unsigned bit; } btn[] = {
        { SDL_GAMEPAD_BUTTON_SOUTH, 2, CROSS },          { SDL_GAMEPAD_BUTTON_EAST, 2, CIRCLE },
        { SDL_GAMEPAD_BUTTON_WEST, 2, SQUARE },          { SDL_GAMEPAD_BUTTON_NORTH, 2, TRI },
        { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, 2, L1 },     { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, 2, R1 },
        { SDL_GAMEPAD_BUTTON_BACK, 1, SELECT },          { SDL_GAMEPAD_BUTTON_START, 1, START },
        { SDL_GAMEPAD_BUTTON_LEFT_STICK, 1, L3 },        { SDL_GAMEPAD_BUTTON_RIGHT_STICK, 1, R3 },
        { SDL_GAMEPAD_BUTTON_DPAD_UP, 1, UP },           { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, 1, RIGHT },
        { SDL_GAMEPAD_BUTTON_DPAD_DOWN, 1, DOWN },       { SDL_GAMEPAD_BUTTON_DPAD_LEFT, 1, LEFT },
    };
    for (unsigned i = 0; i < sizeof btn / sizeof btn[0]; i++) {
        CHECK(SDL_SetJoystickVirtualButton(ja, btn[i].sdl, true));
        if (btn[i].word == 1) WAIT_FOR(D1(p0) == btn[i].bit && D2(p0) == 0);
        else                  WAIT_FOR(D2(p0) == btn[i].bit && D1(p0) == 0);
        CHECK(SDL_SetJoystickVirtualButton(ja, btn[i].sdl, false));
        WAIT_FOR(D1(p0) == 0 && D2(p0) == 0);
    }
    /* Triggers (L2/R2 with their pressure) and sticks. */
    s_port_setting[p0] |= CELL_PAD_SETTING_PRESS_ON;
    CHECK(SDL_SetJoystickVirtualAxis(ja, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MAX));
    WAIT_FOR(D2(p0) == L2);
    CHECK(data_word(p0, CELL_PAD_BTN_OFFSET_PRESS_L2) == 255);
    s_port_setting[p0] &= ~(u32)CELL_PAD_SETTING_PRESS_ON;
    CHECK(SDL_SetJoystickVirtualAxis(ja, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MIN));
    CHECK(SDL_SetJoystickVirtualAxis(ja, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MAX));
    WAIT_FOR(D2(p0) == R2);
    CHECK(SDL_SetJoystickVirtualAxis(ja, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MIN));
    WAIT_FOR(D2(p0) == 0);
    CHECK(SDL_SetJoystickVirtualAxis(ja, SDL_GAMEPAD_AXIS_LEFTX, SDL_JOYSTICK_AXIS_MAX));
    CHECK(SDL_SetJoystickVirtualAxis(ja, SDL_GAMEPAD_AXIS_RIGHTY, SDL_JOYSTICK_AXIS_MIN));
    WAIT_FOR(data_word(p0, CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X) == 255 &&
             data_word(p0, CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y) == 0);
    CHECK(data_word(p0, CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y) == 128);
    CHECK(SDL_SetJoystickVirtualAxis(ja, SDL_GAMEPAD_AXIS_LEFTX, 0));
    CHECK(SDL_SetJoystickVirtualAxis(ja, SDL_GAMEPAD_AXIS_RIGHTY, 0));
    WAIT_FOR(data_word(p0, CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X) == 128 &&
             data_word(p0, CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y) == 128);

    /* ---- rumble: both motors, then off ---------------------------------------- */
    CHECK(set_motors(p0, 1, 128) == CELL_OK);
    WAIT_FOR((cellPad_poll(), ma->lo == 128u * 257u && ma->hi == 65535u));
    CHECK(set_motors(p0, 0, 255) == CELL_OK);              /* the large one alone */
    WAIT_FOR((cellPad_poll(), ma->lo == 65535u && ma->hi == 0u));
    CHECK(set_motors(p0, 0, 0) == CELL_OK);
    WAIT_FOR((cellPad_poll(), ma->lo == 0u && ma->hi == 0u));

    /* ---- a second pad mid-game: a Nintendo layout ----------------------------- */
    Motors* mb = &s_motors[1];
    const SDL_JoystickID b = attach(0x057e, 0x2009, "Virtual Switch Pro Controller", mb);
    CHECK(b != 0 && b != a);
    WAIT_FOR((cellPad_poll(), s_host_state[p1].connected));
    SDL_Gamepad* gb = SDL_GetGamepadFromID(b);
    CHECK(gb != NULL);
    CHECK(s_host_kind[p1] == CELL_PAD_HOST_SWITCH);
    CHECK(s_host_kind[p0] == CELL_PAD_HOST_XBOX);          /* the first pad kept its port */
    /* SDL says the bottom button is printed B and the right one A ... */
    CHECK(SDL_GetGamepadButtonLabel(gb, SDL_GAMEPAD_BUTTON_SOUTH) == SDL_GAMEPAD_BUTTON_LABEL_B);
    CHECK(SDL_GetGamepadButtonLabel(gb, SDL_GAMEPAD_BUTTON_EAST) == SDL_GAMEPAD_BUTTON_LABEL_A);
    /* ... and the title reads them by where they are. */
    SDL_Joystick* jb = SDL_OpenJoystick(b);
    CHECK(jb != NULL);
    CHECK(SDL_SetJoystickVirtualAxis(jb, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MIN));
    CHECK(SDL_SetJoystickVirtualAxis(jb, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MIN));
    WAIT_FOR(D2(p1) == 0);
    CHECK(SDL_SetJoystickVirtualButton(jb, SDL_GAMEPAD_BUTTON_SOUTH, true));
    WAIT_FOR(D2(p1) == CROSS);
    CHECK(D2(p0) == 0);                                    /* not the other port's */
    CHECK(SDL_SetJoystickVirtualButton(jb, SDL_GAMEPAD_BUTTON_SOUTH, false));
    CHECK(SDL_SetJoystickVirtualButton(jb, SDL_GAMEPAD_BUTTON_EAST, true));
    WAIT_FOR(D2(p1) == CIRCLE);
    CHECK(SDL_SetJoystickVirtualButton(jb, SDL_GAMEPAD_BUTTON_EAST, false));
    CHECK(SDL_SetJoystickVirtualButton(jb, SDL_GAMEPAD_BUTTON_WEST, true));
    WAIT_FOR(D2(p1) == SQUARE);
    CHECK(SDL_SetJoystickVirtualButton(jb, SDL_GAMEPAD_BUTTON_WEST, false));
    CHECK(SDL_SetJoystickVirtualButton(jb, SDL_GAMEPAD_BUTTON_NORTH, true));
    WAIT_FOR(D2(p1) == TRI);
    CHECK(SDL_SetJoystickVirtualButton(jb, SDL_GAMEPAD_BUTTON_NORTH, false));
    WAIT_FOR(D2(p1) == 0);
    CHECK(set_motors(p1, 1, 0) == CELL_OK);                /* the second port's motors are its own */
    WAIT_FOR((cellPad_poll(), mb->hi == 65535u && mb->lo == 0u));
    CHECK(ma->lo == 0 && ma->hi == 0);
    CHECK(set_motors(p1, 0, 0) == CELL_OK);
    WAIT_FOR((cellPad_poll(), mb->hi == 0u));

    /* ---- the first pad goes away, and comes back ------------------------------ */
    SDL_CloseJoystick(ja);
    CHECK(SDL_DetachVirtualJoystick(a));
    WAIT_FOR((cellPad_poll(), !s_host_state[p0].connected));
    CHECK(s_host_kind[p0] == CELL_PAD_HOST_NONE);
    CHECK(s_host_state[p1].connected);
    CHECK(data_word(p0, CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X) == 128 || p0 != 0);   /* port 0 with no pad: at rest */
    /* a third pad meanwhile takes the free port below ... */
    Motors* mc = &s_motors[2];
    const SDL_JoystickID c = attach(0x054c, 0x0ce6, "Virtual DualSense", mc);
    CHECK(c != 0);
    WAIT_FOR((cellPad_poll(), s_host_state[p0].connected));
    CHECK(s_host_kind[p0] == CELL_PAD_HOST_PS5);
    CHECK(SDL_DetachVirtualJoystick(c));
    WAIT_FOR((cellPad_poll(), !s_host_state[p0].connected));
    /* ... and with two ports free (p0 and, if there is one, p1 + 1) the pad
     * that had p1 + 1 last gets that one back, not the lowest. */
    if (p1 + 1 < PAD_MAX_HOST_PORTS) {
        const u32 p2 = p1 + 1;
        Motors* md = &s_motors[3];
        SDL_JoystickID d = attach(0x054c, 0x09cc, "Virtual DualShock 4", md);
        CHECK(d != 0);
        WAIT_FOR((cellPad_poll(), s_host_state[p0].connected));   /* no history: the lowest free */
        CHECK(s_host_kind[p0] == CELL_PAD_HOST_PS4);
        const SDL_JoystickID c2 = attach(0x054c, 0x0ce6, "Virtual DualSense", mc);
        CHECK(c2 != 0 && c2 != c);
        WAIT_FOR((cellPad_poll(), s_host_state[p2].connected));
        CHECK(s_host_kind[p2] == CELL_PAD_HOST_PS5);
        CHECK(SDL_DetachVirtualJoystick(d));
        CHECK(SDL_DetachVirtualJoystick(c2));
        WAIT_FOR((cellPad_poll(), !s_host_state[p0].connected && !s_host_state[p2].connected));
        /* both free; the DualSense had p0 before the DualShock 4 did, and p2 last: p2 */
        const SDL_JoystickID c3 = attach(0x054c, 0x0ce6, "Virtual DualSense", mc);
        CHECK(c3 != 0);
        WAIT_FOR((cellPad_poll(), s_host_state[p2].connected));
        CHECK(!s_host_state[p0].connected);
        CHECK(SDL_DetachVirtualJoystick(c3));
        WAIT_FOR((cellPad_poll(), !s_host_state[p2].connected));
    }
    /* the first pad again: a new instance id, the same pad. Port p0 was its
     * own before the others borrowed it; the last pad p0 held is what it
     * remembers, so the returning pad takes the lowest free port: p0. */
    const SDL_JoystickID a2 = attach(0x045e, 0x02ea, "Virtual Xbox One Pad", ma);
    CHECK(a2 != 0 && a2 != a);
    WAIT_FOR((cellPad_poll(), s_host_state[p0].connected));
    CHECK(s_host_kind[p0] == CELL_PAD_HOST_XBOX);
    SDL_Delay(PAD_RUMBLE_RENEW_MS + 100);
    cellPad_poll();
    CHECK(ma->lo == 0 && ma->hi == 0);                     /* motors off, and no old rumble renewed */
    SDL_Joystick* ja2 = SDL_OpenJoystick(a2);
    CHECK(ja2 != NULL);
    CHECK(SDL_SetJoystickVirtualAxis(ja2, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MIN));
    CHECK(SDL_SetJoystickVirtualAxis(ja2, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MIN));
    CHECK(SDL_SetJoystickVirtualButton(ja2, SDL_GAMEPAD_BUTTON_SOUTH, true));
    WAIT_FOR(D2(p0) == CROSS);                             /* it plays again */
    CHECK(SDL_SetJoystickVirtualButton(ja2, SDL_GAMEPAD_BUTTON_SOUTH, false));
    WAIT_FOR(D2(p0) == 0);

    /* ---- end and start again: the same ports ---------------------------------- */
    CHECK(set_motors(p0, 1, 255) == CELL_OK);
    WAIT_FOR((cellPad_poll(), ma->hi == 65535u));
    CHECK(cellPadEnd() == CELL_OK);
    CHECK(ma->lo == 0 && ma->hi == 0);                     /* the motors were stopped */
    CHECK(SDL_GetGamepadFromID(b) == NULL);                /* and the pads closed */
    CHECK(cellPadInit(4) == CELL_OK);
    WAIT_FOR((cellPad_poll(), s_host_state[p0].connected && s_host_state[p1].connected));
    CHECK(s_host_kind[p0] == CELL_PAD_HOST_XBOX && s_host_kind[p1] == CELL_PAD_HOST_SWITCH);
    SDL_CloseJoystick(ja2);
    SDL_CloseJoystick(jb);
    CHECK(cellPadEnd() == CELL_OK);

    printf("test_pad_sdl3_virtual: ok (ports %u and %u)\n", p0, p1);
    return 0;
}

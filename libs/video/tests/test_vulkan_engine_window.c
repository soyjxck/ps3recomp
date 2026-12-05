/* The Vulkan engine's window on Linux (rsx_vulkan_engine.c: an SDL3 window),
 * with no window on anybody's desktop: SDL's offscreen video driver gives the
 * window and a Vulkan surface (VK_EXT_headless_surface, which lavapipe has),
 * and the events a desktop would send are pushed into SDL's queue.
 *
 *   - the window, the surface and the swap chain come up, and go away;
 *   - what the window is sent reaches a port's keyboard and mouse
 *     (rsx_vulkan_engine_key_down / mouse_button_down, rsx_host_mouse.h):
 *     keys by scancode, the buttons in the engine's order, relative motion
 *     and the wheel in whole counts though SDL 3 reports them as floats, and
 *     only while the mouse is captured;
 *   - losing the focus lets go of every key and button and of the mouse;
 *   - Escape closes the window unless the port keeps the key, and the
 *     window's close button always does;
 *   - a change of the display mode at run time (RSX_DISPLAY, RSX_WINDOW:
 *     the settings page) goes through and leaves a swap chain.
 *
 *   SDL_VIDEO_DRIVER=offscreen VK_ICD_FILENAMES=<lavapipe's> test_vulkan_engine_window [close]
 *
 * ("close": the window's close button ends the run instead of Escape.)
 * Exit 0 when everything held, 77 when there is no Vulkan 1.3 device or no
 * offscreen surface to try it on.
 */
#include "rsx_vulkan_engine.h"
#include "rsx_host_mouse.h"
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern volatile int g_rsx_display_reload;

/* The runtime's guest memory, which nothing here touches (a host program
 * has it: runtime/host/host_posix.c). */
u8* vm_base;

static int failures, checks;
#define CHECK(v) do { checks++; if (!(v)) { failures++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #v); } } while (0)

static void key(SDL_Scancode sc, bool down)
{
    SDL_Event e;
    SDL_zero(e);
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.scancode = sc;
    e.key.down = down;
    SDL_PushEvent(&e);
}
static void button(Uint8 b, bool down)
{
    SDL_Event e;
    SDL_zero(e);
    e.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    e.button.button = b;
    e.button.down = down;
    SDL_PushEvent(&e);
}
static void motion(float dx, float dy)
{
    SDL_Event e;
    SDL_zero(e);
    e.type = SDL_EVENT_MOUSE_MOTION;
    e.motion.xrel = dx;
    e.motion.yrel = dy;
    SDL_PushEvent(&e);
}
static void wheel(float y, SDL_MouseWheelDirection dir)
{
    SDL_Event e;
    SDL_zero(e);
    e.type = SDL_EVENT_MOUSE_WHEEL;
    e.wheel.y = y;
    e.wheel.direction = dir;
    SDL_PushEvent(&e);
}
static void simple(Uint32 type)
{
    SDL_Event e;
    SDL_zero(e);
    e.type = type;
    SDL_PushEvent(&e);
}

int main(int argc, char** argv)
{
    /* "close": the window is closed by its close button instead of Escape */
    const int close_button = argc > 1 && strcmp(argv[1], "close") == 0;
    if (!getenv("SDL_VIDEO_DRIVER") && !getenv("SDL_VIDEODRIVER")) SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
    if (rsx_vulkan_engine_init(1280, 720, "test_vulkan_engine_window") != 0) {
        printf("test_vulkan_engine_window: SKIP, the engine did not start (no Vulkan 1.3 device, or no surface on this video driver)\n");
        return 77;
    }
    CHECK(rsx_vulkan_engine_active());
    printf("video driver %s\n", SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "?");
    CHECK(!SDL_ScreenSaverEnabled());   /* a game on screen keeps the screen saver away */
    CHECK(rsx_vulkan_engine_pump_messages() == 0);

    /* the focus, then keys by scancode */
    simple(SDL_EVENT_WINDOW_FOCUS_GAINED);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    CHECK(rsx_vulkan_engine_window_focused());
    CHECK(!rsx_vulkan_engine_key_down(SDL_SCANCODE_W));
    key(SDL_SCANCODE_W, true);
    key(SDL_SCANCODE_SPACE, true);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    CHECK(rsx_vulkan_engine_key_down(SDL_SCANCODE_W) && rsx_vulkan_engine_key_down(SDL_SCANCODE_SPACE));
    CHECK(!rsx_vulkan_engine_key_down(SDL_SCANCODE_A));
    CHECK(!rsx_vulkan_engine_key_down(SDL_SCANCODE_COUNT) && !rsx_vulkan_engine_key_down(100000u));
    key(SDL_SCANCODE_W, false);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    CHECK(!rsx_vulkan_engine_key_down(SDL_SCANCODE_W) && rsx_vulkan_engine_key_down(SDL_SCANCODE_SPACE));

    /* the mouse's buttons: SDL's 1 left, 2 middle, 3 right, 4, 5 -> 0 left, 1 right, 2 middle, 3, 4 */
    static const struct { Uint8 sdl; unsigned ours; } map[] = { { 1, 0 }, { 3, 1 }, { 2, 2 }, { 4, 3 }, { 5, 4 } };
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++) {
        button(map[i].sdl, true);
        CHECK(rsx_vulkan_engine_pump_messages() == 0);
        for (unsigned b = 0; b < 5; b++) CHECK(rsx_vulkan_engine_mouse_button_down(b) == (b == map[i].ours));
        button(map[i].sdl, false);
        CHECK(rsx_vulkan_engine_pump_messages() == 0);
        CHECK(!rsx_vulkan_engine_mouse_button_down(map[i].ours));
    }

    /* motion and the wheel count only while the mouse is captured ... */
    int dx = 7, dy = 7;
    motion(40.0f, 40.0f);
    wheel(3.0f, SDL_MOUSEWHEEL_NORMAL);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    CHECK(!rsx_host_mouse_captured());
    rsx_host_mouse_take_motion(&dx, &dy);
    CHECK(dx == 0 && dy == 0 && rsx_host_mouse_take_wheel() == 0);
    /* ... the capture is taken at the next pump ... */
    rsx_host_mouse_capture(1);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    CHECK(rsx_host_mouse_captured());
    /* ... and SDL 3's float amounts add up to whole counts with nothing lost:
     * four moves of 1.25 right and 0.5 up are 5 and -2. */
    for (int i = 0; i < 4; i++) motion(1.25f, -0.5f);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    rsx_host_mouse_take_motion(&dx, &dy);
    CHECK(dx == 5 && dy == -2);
    rsx_host_mouse_take_motion(&dx, &dy);
    CHECK(dx == 0 && dy == 0);
    motion(-300.0f, 12.0f);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    rsx_host_mouse_take_motion(&dx, &dy);
    CHECK(dx == -300 && dy == 12);
    wheel(1.0f, SDL_MOUSEWHEEL_NORMAL);
    wheel(0.5f, SDL_MOUSEWHEEL_NORMAL);
    wheel(0.5f, SDL_MOUSEWHEEL_NORMAL);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    CHECK(rsx_host_mouse_take_wheel() == 2);
    wheel(1.0f, SDL_MOUSEWHEEL_FLIPPED);   /* "natural" scrolling: the other way */
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    CHECK(rsx_host_mouse_take_wheel() == -1);

    /* the focus goes: every key and button is let go, and the mouse */
    button(1, true);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    CHECK(rsx_vulkan_engine_mouse_button_down(0) && rsx_vulkan_engine_key_down(SDL_SCANCODE_SPACE));
    simple(SDL_EVENT_WINDOW_FOCUS_LOST);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    CHECK(!rsx_vulkan_engine_window_focused());
    CHECK(!rsx_vulkan_engine_mouse_button_down(0) && !rsx_vulkan_engine_key_down(SDL_SCANCODE_SPACE));
    CHECK(!rsx_host_mouse_captured());
    motion(9.0f, 9.0f);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    rsx_host_mouse_take_motion(&dx, &dy);
    CHECK(dx == 0 && dy == 0);
    simple(SDL_EVENT_WINDOW_FOCUS_GAINED);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    CHECK(rsx_host_mouse_captured());   /* still asked for: taken again with the focus */
    rsx_host_mouse_capture(0);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    CHECK(!rsx_host_mouse_captured());

    /* the display mode changed at run time: borderless, then a window of another size */
    SDL_setenv_unsafe("RSX_DISPLAY", "borderless", 1);
    g_rsx_display_reload = 1;
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    CHECK(g_rsx_display_reload == 0);
    SDL_setenv_unsafe("RSX_DISPLAY", "windowed", 1);
    SDL_setenv_unsafe("RSX_WINDOW", "960x540", 1);
    g_rsx_display_reload = 1;
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    CHECK(g_rsx_display_reload == 0);
    CHECK(rsx_vulkan_engine_active());

    /* Escape: the port's key when it says so, else it closes the window */
    rsx_host_window_escape_closes(0);
    key(SDL_SCANCODE_ESCAPE, true);
    key(SDL_SCANCODE_ESCAPE, false);
    CHECK(rsx_vulkan_engine_pump_messages() == 0);
    rsx_host_window_escape_closes(1);
    if (close_button) {
        simple(SDL_EVENT_WINDOW_CLOSE_REQUESTED);
    } else {
        key(SDL_SCANCODE_ESCAPE, true);
    }
    CHECK(rsx_vulkan_engine_pump_messages() == -1);
    CHECK(rsx_vulkan_engine_pump_messages() == -1);   /* closed stays closed */
    rsx_vulkan_engine_shutdown();
    CHECK(!rsx_vulkan_engine_active());

    printf("test_vulkan_engine_window%s: %d checks, %d failed\n", close_button ? " (close button)" : "", checks, failures);
    return failures ? 1 : 0;
}

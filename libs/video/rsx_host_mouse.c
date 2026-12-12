/*
 * The presenting window's mouse: raw motion, the wheel, and the cursor's
 * capture. See rsx_host_mouse.h.
 */
#include "rsx_host_mouse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* rsx_host_mouse_cursor's images, copied into one block: the table, then the pixels. */
static RsxCursorImage* cursor_copy(const RsxCursorImage* images, int n)
{
    size_t bytes = sizeof(RsxCursorImage) * (size_t)n;
    for (int i = 0; i < n; i++) {
        if (!images[i].rgba || images[i].w <= 0 || images[i].h <= 0 || images[i].w > 256 || images[i].h > 256) return NULL;
        bytes += (size_t)images[i].w * (size_t)images[i].h * 4;
    }
    RsxCursorImage* t = (RsxCursorImage*)malloc(bytes);
    if (!t) return NULL;
    uint8_t* px = (uint8_t*)(t + n);
    for (int i = 0; i < n; i++) {
        const size_t sz = (size_t)images[i].w * (size_t)images[i].h * 4;
        t[i] = images[i];
        memcpy(px, images[i].rgba, sz);
        t[i].rgba = px;
        px += sz;
    }
    return t;
}

/* The size for a window `height` pixels tall: the one nearest height * 32 / 1080. */
static int cursor_pick(const RsxCursorImage* t, int n, int height)
{
    const int want = (height * 32 + 540) / 1080;
    int best = 0;
    for (int i = 1; i < n; i++)
        if (abs(t[i].h - want) < abs(t[best].h - want)) best = i;
    return best;
}

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#define MSG_APPLY (WM_APP + 0x2D3)   /* the capture request changed: apply it on the window's thread */

static HWND s_hwnd;
static volatile LONG s_want;       /* the port asked for the cursor */
static volatile LONG s_held;       /* and has it: the window is in front */
static volatile LONG s_dx, s_dy, s_wheel;
static volatile LONG s_escape_closes = 1;
static volatile LONG s_frame_click;   /* the window's frame (its title bar) is held */
static volatile LONG s_modal;         /* Windows' own loop: the window moved or sized, its menu open */
static volatile LONG s_free = RSX_MOUSE_FREE_DEFAULT;   /* the cursor while not held */

/* The port's cursor: its sizes (rsx_host_mouse_cursor, any thread, under the
 * lock), and on the window's thread the one made for the window's height. */
static SRWLOCK s_cur_lock = SRWLOCK_INIT;
static RsxCursorImage* s_cur_img;
static int s_cur_n;
static LONG s_cur_gen;
static HCURSOR s_cur;
static LONG s_cur_made_gen = -1;
static int s_cur_made = -1;

static HCURSOR cursor_make(const RsxCursorImage* im)
{
    BITMAPV5HEADER bi;
    void* bits = NULL;
    memset(&bi, 0, sizeof bi);
    bi.bV5Size = sizeof bi;
    bi.bV5Width = im->w;
    bi.bV5Height = -im->h;   /* top down */
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    HDC dc = GetDC(NULL);
    HBITMAP color = CreateDIBSection(dc, (BITMAPINFO*)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(NULL, dc);
    if (!color || !bits) return NULL;
    uint8_t* d = (uint8_t*)bits;
    const uint8_t* s = im->rgba;
    for (int i = 0; i < im->w * im->h; i++, d += 4, s += 4) {   /* RGBA -> BGRA, alpha straight */
        d[0] = s[2];
        d[1] = s[1];
        d[2] = s[0];
        d[3] = s[3];
    }
    HBITMAP mask = CreateBitmap(im->w, im->h, 1, 1, NULL);   /* (unused: the colour's alpha is the shape) */
    ICONINFO ii;
    ii.fIcon = FALSE;
    ii.xHotspot = (DWORD)im->hot_x;
    ii.yHotspot = (DWORD)im->hot_y;
    ii.hbmMask = mask;
    ii.hbmColor = color;
    HCURSOR c = mask ? (HCURSOR)CreateIconIndirect(&ii) : NULL;
    DeleteObject(color);
    if (mask) DeleteObject(mask);
    return c;
}

/* On the window's thread: the arrow to show while free and shown -- the
 * port's, made again when its images or the window's height call for
 * another size, or the system's. */
static HCURSOR shown_cursor(HWND hwnd)
{
    RECT rc;
    HCURSOR old = NULL;
    GetClientRect(hwnd, &rc);
    AcquireSRWLockShared(&s_cur_lock);
    if (s_cur_n > 0) {
        const int k = cursor_pick(s_cur_img, s_cur_n, (int)(rc.bottom - rc.top));
        if (s_cur_made_gen != s_cur_gen || s_cur_made != k) {
            HCURSOR c = cursor_make(&s_cur_img[k]);
            fprintf(stderr, "[host mouse] the port's cursor, %d pixels (the window %ld tall)%s\n", s_cur_img[k].h,
                    (long)(rc.bottom - rc.top), c ? "" : ": not made, the system's arrow");
            old = s_cur;
            s_cur = c;
            s_cur_made_gen = s_cur_gen;
            s_cur_made = k;
        }
    } else if (s_cur) {
        old = s_cur;
        s_cur = NULL;
        s_cur_made = -1;
    }
    ReleaseSRWLockShared(&s_cur_lock);
    HCURSOR c = s_cur ? s_cur : LoadCursor(NULL, IDC_ARROW);
    if (old) {   /* never destroyed while it is the one up */
        if (GetCursor() == old) SetCursor(c);
        DestroyCursor(old);
    }
    return c;
}

/* A mouse button down (the buttons as they are, swapped or not). */
static int button_down(void)
{
    return ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) & 0x8000) != 0;
}

/* On the window's thread: take the cursor or give it back. Not while the
 * player has the window's frame in hand -- held inside the window, the
 * pointer would pull the window after it as it is dragged, down without end
 * -- nor while the click that brought the window in front is still down: it
 * is taken when that button is let go. (SDL waits the same way: its
 * in_title_click, in_modal_loop and focus_click_pending.) */
static void mouse_apply(HWND hwnd)
{
    const int may = s_want && GetForegroundWindow() == hwnd && !IsIconic(hwnd) && !s_frame_click && !s_modal;
    const int hold = may && (s_held || !button_down());
    if (hold) {
        RECT rc;
        POINT tl, br;
        GetClientRect(hwnd, &rc);
        tl.x = rc.left; tl.y = rc.top; br.x = rc.right; br.y = rc.bottom;
        ClientToScreen(hwnd, &tl);
        ClientToScreen(hwnd, &br);
        rc.left = tl.x; rc.top = tl.y; rc.right = br.x; rc.bottom = br.y;
        ClipCursor(&rc);
        SetCursor(NULL);
        if (!s_held) {   /* what the mouse did while it was someone else's is not ours */
            InterlockedExchange(&s_dx, 0);
            InterlockedExchange(&s_dy, 0);
            InterlockedExchange(&s_wheel, 0);
        }
        InterlockedExchange(&s_held, 1);
    } else {
        if (s_held) ClipCursor(NULL);
        InterlockedExchange(&s_held, 0);
        /* free: the shape the port asked for, now rather than at the next move (made
         * ready behind other windows too, for when the pointer comes over it) */
        if (s_free != RSX_MOUSE_FREE_DEFAULT) {
            HCURSOR shape = s_free == RSX_MOUSE_FREE_HIDDEN ? NULL : shown_cursor(hwnd);
            if (GetForegroundWindow() == hwnd) {
                POINT pt;
                RECT rc;
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                GetClientRect(hwnd, &rc);
                if (PtInRect(&rc, pt)) SetCursor(shape);
            }
        }
    }
}

void rsx_host_mouse_attach(void* hwnd)
{
    RAWINPUTDEVICE rid;
    s_hwnd = (HWND)hwnd;
    rid.usUsagePage = 0x01;   /* generic desktop */
    rid.usUsage = 0x02;       /* mouse */
    rid.dwFlags = 0;
    rid.hwndTarget = s_hwnd;
    RegisterRawInputDevices(&rid, 1, sizeof rid);
    mouse_apply(s_hwnd);
}

int rsx_host_mouse_message(void* hwnd_, unsigned msg, uintptr_t wp, intptr_t lp, intptr_t* result)
{
    HWND hwnd = (HWND)hwnd_;
    switch (msg) {
    case WM_INPUT: {
        RAWINPUT ri;
        UINT size = sizeof ri;
        if ((s_held || s_want || s_free != RSX_MOUSE_FREE_DEFAULT) &&
            GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
            ri.header.dwType == RIM_TYPEMOUSE) {
            if (!s_held) {   /* the click that brought the window in front let go, wherever the pointer is */
                if (s_want && (ri.data.mouse.usButtonFlags &
                               (RI_MOUSE_LEFT_BUTTON_UP | RI_MOUSE_RIGHT_BUTTON_UP | RI_MOUSE_MIDDLE_BUTTON_UP)))
                    mouse_apply(hwnd);
                if (!s_held) {   /* free: a port's menus may count the wheel */
                    if (s_free != RSX_MOUSE_FREE_DEFAULT && (ri.data.mouse.usButtonFlags & RI_MOUSE_WHEEL) &&
                        GetForegroundWindow() == hwnd)
                        InterlockedExchangeAdd(&s_wheel, (SHORT)ri.data.mouse.usButtonData);
                    return 0;
                }
            }
            if (!(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                InterlockedExchangeAdd(&s_dx, ri.data.mouse.lLastX);
                InterlockedExchangeAdd(&s_dy, ri.data.mouse.lLastY);
            }
            if (ri.data.mouse.usButtonFlags & RI_MOUSE_WHEEL)
                InterlockedExchangeAdd(&s_wheel, (SHORT)ri.data.mouse.usButtonData);
        }
        return 0;   /* DefWindowProc still has its cleanup to do */
    }
    case WM_SETCURSOR:
        /* (a window behind another is sent this too as the pointer crosses it: hidden only in front) */
        if (LOWORD(lp) == HTCLIENT && (s_held || (s_free == RSX_MOUSE_FREE_HIDDEN && GetForegroundWindow() == hwnd))) {
            SetCursor(NULL);
            *result = TRUE;
            return 1;
        }
        if (LOWORD(lp) == HTCLIENT && s_free == RSX_MOUSE_FREE_SHOWN) {
            SetCursor(shown_cursor(hwnd));
            *result = TRUE;
            return 1;
        }
        return 0;
    case WM_NCLBUTTONDOWN:   /* the frame: Windows takes the mouse until it is let go */
        InterlockedExchange(&s_frame_click, 1);
        mouse_apply(hwnd);
        return 0;
    case WM_CAPTURECHANGED:
        InterlockedExchange(&s_frame_click, 0);
        mouse_apply(hwnd);
        return 0;
    case WM_ENTERSIZEMOVE:
    case WM_ENTERMENULOOP:
        InterlockedExchange(&s_modal, 1);
        mouse_apply(hwnd);
        return 0;
    case WM_EXITSIZEMOVE:
    case WM_EXITMENULOOP:
        InterlockedExchange(&s_modal, 0);
        InterlockedExchange(&s_frame_click, 0);
        mouse_apply(hwnd);
        return 0;
    case WM_LBUTTONUP:
    case WM_ACTIVATE:
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_MOVE:
    case WM_SIZE:
        mouse_apply(hwnd);
        return 0;
    case MSG_APPLY:
        mouse_apply(hwnd);
        *result = 0;
        return 1;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE && !s_escape_closes) {
            *result = 0;
            return 1;
        }
        return 0;
    default:
        return 0;
    }
}

void rsx_host_mouse_capture(int on)
{
    if (InterlockedExchange(&s_want, on ? 1 : 0) == (on ? 1 : 0)) return;
    if (s_hwnd) PostMessageA(s_hwnd, MSG_APPLY, 0, 0);
}

int rsx_host_mouse_captured(void) { return (int)s_held; }

void rsx_host_mouse_take_motion(int* dx, int* dy)
{
    *dx = (int)InterlockedExchange(&s_dx, 0);
    *dy = (int)InterlockedExchange(&s_dy, 0);
}

int rsx_host_mouse_take_wheel(void)
{
    /* In WHEEL_DELTAs of a notch: a wheel that reports finer steps adds up to one. */
    const LONG units = InterlockedExchange(&s_wheel, 0);
    const LONG notches = units / WHEEL_DELTA;
    if (units - notches * WHEEL_DELTA) InterlockedExchangeAdd(&s_wheel, units - notches * WHEEL_DELTA);
    return (int)notches;
}

void rsx_host_window_escape_closes(int on) { InterlockedExchange(&s_escape_closes, on ? 1 : 0); }

void rsx_host_mouse_free(int mode)
{
    if (mode < RSX_MOUSE_FREE_DEFAULT || mode > RSX_MOUSE_FREE_HIDDEN) mode = RSX_MOUSE_FREE_DEFAULT;
    if (InterlockedExchange(&s_free, mode) == mode) return;
    if (s_hwnd) PostMessageA(s_hwnd, MSG_APPLY, 0, 0);
}

void rsx_host_mouse_cursor(const RsxCursorImage* images, int n)
{
    RsxCursorImage* t = n > 0 && images ? cursor_copy(images, n) : NULL;
    if (!t) n = 0;
    AcquireSRWLockExclusive(&s_cur_lock);
    RsxCursorImage* old = s_cur_img;
    s_cur_img = t;
    s_cur_n = n;
    s_cur_gen++;
    ReleaseSRWLockExclusive(&s_cur_lock);
    free(old);
    if (s_hwnd) PostMessageA(s_hwnd, MSG_APPLY, 0, 0);
}

int rsx_host_mouse_pointer(float* x, float* y, unsigned* buttons)
{
    HWND hwnd = s_hwnd;
    POINT pt;
    RECT rc;
    if (!hwnd || s_held || GetForegroundWindow() != hwnd || IsIconic(hwnd)) return 0;
    if (!GetCursorPos(&pt) || !ScreenToClient(hwnd, &pt) || !GetClientRect(hwnd, &rc)) return 0;
    if (rc.right <= 0 || rc.bottom <= 0 || !PtInRect(&rc, pt)) return 0;
    *x = ((float)pt.x + 0.5f) / (float)rc.right;
    *y = ((float)pt.y + 0.5f) / (float)rc.bottom;
    *buttons = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) ? 1u : 0u) | ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) ? 2u : 0u) |
               ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) ? 4u : 0u);
    return 1;
}

#elif defined(__APPLE__)

/* The Metal backend's window: rsx_metal_backend.m has these. The cursor
 * there stays the system's while free. */
void rsx_host_mouse_cursor(const RsxCursorImage* images, int n)
{
    (void)images;
    (void)n;
    (void)cursor_copy;
    (void)cursor_pick;
}

#elif defined(__linux__) && defined(PS3RECOMP_VULKAN_ENGINE_SDL)

/* The Vulkan engine's SDL window: rsx_vulkan_engine.c has these, with the
 * cursor's images through rsx_host_mouse_cursor_images below. */
static RsxCursorImage* s_cur_img;
static int s_cur_n, s_cur_gen;
static volatile int s_cur_lock;

void rsx_host_mouse_cursor(const RsxCursorImage* images, int n)
{
    RsxCursorImage* t = n > 0 && images ? cursor_copy(images, n) : NULL;
    if (!t) n = 0;
    while (__atomic_exchange_n(&s_cur_lock, 1, __ATOMIC_ACQUIRE)) {}
    RsxCursorImage* old = s_cur_img;
    s_cur_img = t;
    s_cur_n = n;
    s_cur_gen++;
    __atomic_store_n(&s_cur_lock, 0, __ATOMIC_RELEASE);
    (void)old;   /* kept: the window's thread may be reading it (a call or two in a run) */
}

int rsx_host_mouse_cursor_images(int height, RsxCursorImage* out, int* gen)
{
    int k = -1;
    while (__atomic_exchange_n(&s_cur_lock, 1, __ATOMIC_ACQUIRE)) {}
    *gen = s_cur_gen;
    if (s_cur_n > 0) {
        k = cursor_pick(s_cur_img, s_cur_n, height);
        *out = s_cur_img[k];
    }
    __atomic_store_n(&s_cur_lock, 0, __ATOMIC_RELEASE);
    return k;
}

#else

void rsx_host_mouse_capture(int on) { (void)on; }
int rsx_host_mouse_captured(void) { return 0; }
void rsx_host_mouse_take_motion(int* dx, int* dy) { *dx = 0; *dy = 0; }
int rsx_host_mouse_take_wheel(void) { return 0; }
void rsx_host_window_escape_closes(int on) { (void)on; }
void rsx_host_mouse_free(int mode) { (void)mode; }
int rsx_host_mouse_pointer(float* x, float* y, unsigned* buttons)
{
    (void)x; (void)y; (void)buttons;
    return 0;
}
void rsx_host_mouse_cursor(const RsxCursorImage* images, int n)
{
    (void)images;
    (void)n;
    (void)cursor_copy;
    (void)cursor_pick;
}
void rsx_host_mouse_attach(void* hwnd) { (void)hwnd; }
int rsx_host_mouse_message(void* hwnd, unsigned msg, uintptr_t wp, intptr_t lp, intptr_t* result)
{
    (void)hwnd; (void)msg; (void)wp; (void)lp; (void)result;
    return 0;
}

#endif

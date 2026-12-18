// The Linux host for win32 guests (SDL3): the main thread runs SDL's event loop, the guest's WinMain runs on a game
// thread. Windows the guest creates become SDL windows (Vulkan-capable: DXVK presents to them through the d3d9 bridge's
// host WSI). Keyboard and mouse events become WM_* messages, DirectInput key state and GetAsyncKeyState; controllers
// are SDL gamepads (XInput layout: the bottom face button is A, so Cross on PlayStation pads).
// Same entry points as cocoa32.m + framework/runtime/gamepad.m, so the rest of the runtime is shared.
#include "rt32.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

void rt_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
void rt_dinput_key(uint8_t dik, int down);   // dinput8.c
uint8_t rt_keys[256];
int rt_mouse_x, rt_mouse_y;
int rt_mouse_dx, rt_mouse_dy, rt_mouse_dz;
extern uint64_t rt_last_surface_hwnd;
extern char rt_data_dir[1024];

// ---------------- windows ----------------
#define MAXWIN 16
static struct { uint32_t hwnd; SDL_Window *win; int w, h; } wins[MAXWIN];
static SDL_Mutex *wmu;
static SDL_Window *win_of(uint32_t hwnd) {
    for (int i = 0; i < MAXWIN; i++) if (wins[i].win && wins[i].hwnd == hwnd) return wins[i].win;
    return NULL;
}
static uint32_t hwnd_of(SDL_WindowID id) {
    SDL_Window *w = SDL_GetWindowFromID(id);
    for (int i = 0; i < MAXWIN; i++) if (wins[i].win && wins[i].win == w) return wins[i].hwnd;
    return 0;
}
static uint32_t main_hwnd(void) {
    if (rt_last_surface_hwnd && win_of((uint32_t)rt_last_surface_hwnd)) return (uint32_t)rt_last_surface_hwnd;
    for (int i = 0; i < MAXWIN; i++) if (wins[i].win) return wins[i].hwnd;
    return 0;
}

// fullscreen by default (handhelds, TVs); RT_WINDOWED=1 for a window
static int want_fullscreen(void) { const char *v = getenv("RT_WINDOWED"); return !(v && strcmp(v, "0")); }

typedef struct { uint32_t hwnd; const char *title; int w, h; SDL_Window *out; } CreateReq;
static void SDLCALL create_on_main(void *p) {
    CreateReq *r = p;
    SDL_WindowFlags f = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (want_fullscreen()) f |= SDL_WINDOW_FULLSCREEN;
    r->out = SDL_CreateWindow(r->title, r->w, r->h, f);
    if (!r->out) { rt_log("[sdl] SDL_CreateWindow: %s", SDL_GetError()); return; }
    SDL_SetWindowFullscreenMode(r->out, NULL);   // borderless desktop fullscreen: the game is scaled to the screen
    SDL_LockMutex(wmu);
    for (int i = 0; i < MAXWIN; i++) if (!wins[i].win) { wins[i].hwnd = r->hwnd; wins[i].win = r->out; wins[i].w = r->w; wins[i].h = r->h; break; }
    SDL_UnlockMutex(wmu);
    SDL_ShowWindow(r->out); SDL_RaiseWindow(r->out);
}
// called from the game thread; returns the SDL_Window* (the d3d9 bridge's "layer" for this HWND)
void *rt_cocoa_create_window(uint32_t hwnd, const char *title, int w, int h) {
    CreateReq r = { hwnd, title ? title : "", w, h, NULL };
    SDL_RunOnMainThread(create_on_main, &r, true);
    rt_log("[sdl] window 0x%x %dx%d -> %p%s", hwnd, w, h, (void *)r.out, want_fullscreen() ? " (fullscreen)" : "");
    return r.out;
}
typedef struct { uint32_t hwnd; int w, h, on; } SizeReq;
static void SDLCALL size_on_main(void *p) {
    SizeReq *r = p; SDL_Window *w = win_of(r->hwnd); if (!w) { free(r); return; }
    if (!want_fullscreen() && !(SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN)) { SDL_SetWindowSize(w, r->w, r->h); SDL_SetWindowPosition(w, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED); }
    free(r);
}
void rt_cocoa_set_size(uint32_t hwnd, int w, int h) {
    SizeReq *r = malloc(sizeof *r); *r = (SizeReq){ hwnd, w, h, 0 };
    SDL_LockMutex(wmu);
    for (int i = 0; i < MAXWIN; i++) if (wins[i].win && wins[i].hwnd == hwnd) { wins[i].w = w; wins[i].h = h; }
    SDL_UnlockMutex(wmu);
    SDL_RunOnMainThread(size_on_main, r, false);
}
static void SDLCALL fs_on_main(void *p) {
    SizeReq *r = p; SDL_Window *w = win_of(r->hwnd); if (w) SDL_SetWindowFullscreen(w, r->on != 0); free(r);
}
int rt_cocoa_set_fullscreen(uint32_t hwnd, int on) {
    if (!on && want_fullscreen()) return 1;   // the game asks for windowed; on Linux we stay fullscreen unless RT_WINDOWED
    SizeReq *r = malloc(sizeof *r); *r = (SizeReq){ hwnd, 0, 0, on };
    SDL_RunOnMainThread(fs_on_main, r, false);
    return 1;
}
int rt_cocoa_is_fullscreen(uint32_t hwnd) { SDL_Window *w = win_of(hwnd); return w && (SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN); }
static void SDLCALL title_on_main(void *p) { char *t = p; SDL_Window *w = win_of(*(uint32_t *)t); if (w) SDL_SetWindowTitle(w, t + 4); free(t); }
void rt_cocoa_set_title(uint32_t hwnd, const char *title) {
    size_t n = strlen(title); char *t = malloc(n + 5); memcpy(t, &hwnd, 4); memcpy(t + 4, title, n + 1);
    SDL_RunOnMainThread(title_on_main, t, false);
}
// the window's drawable size in pixels (what the swap chain presents to)
void rt_sdl_window_pixels(void *win, uint32_t *w, uint32_t *h) {
    int a = 0, b = 0; if (win) SDL_GetWindowSizeInPixels((SDL_Window *)win, &a, &b); *w = (uint32_t)a; *h = (uint32_t)b;
}

static const SDL_DisplayMode *desktop_mode(void) {
    SDL_DisplayID d = SDL_GetPrimaryDisplay();
    return d ? SDL_GetDesktopDisplayMode(d) : NULL;
}
int rt_cocoa_refresh_hz(void) { const SDL_DisplayMode *m = desktop_mode(); return m && m->refresh_rate > 1 ? (int)(m->refresh_rate + 0.5f) : 60; }
void rt_cocoa_screen_size(int *w, int *h) {
    const SDL_DisplayMode *m = desktop_mode();
    *w = m ? m->w : 1920; *h = m ? m->h : 1080;
}
void rt_cocoa_screen_pixels(int *w, int *h) {
    const SDL_DisplayMode *m = desktop_mode();
    float d = m && m->pixel_density > 0 ? m->pixel_density : 1.0f;
    *w = m ? (int)(m->w * d) : 1920; *h = m ? (int)(m->h * d) : 1080;
}
int rt_cocoa_display_modes(int *w, int *h, int max) {
    int n = 0, sw, sh; rt_cocoa_screen_pixels(&sw, &sh);
    static const int std[][2] = {{640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 800}, {1366, 768}, {1600, 900},
        {1920, 1080}, {1920, 1200}, {2560, 1440}, {3840, 2160}};
    for (unsigned i = 0; i < sizeof std / sizeof *std && n < max; i++)
        if (std[i][0] <= sw && std[i][1] <= sh) { w[n] = std[i][0]; h[n] = std[i][1]; n++; }
    int have = 0; for (int i = 0; i < n; i++) if (w[i] == sw && h[i] == sh) have = 1;
    if (!have && n < max) { w[n] = sw; h[n] = sh; n++; }
    return n;
}

// ---------------- cursor ----------------
static int cursor_count, cursor_null, cursor_fs;
static void SDLCALL cursor_on_main(void *p) {
    (void)p;
    if (cursor_count < 0 || cursor_null || cursor_fs || want_fullscreen()) SDL_HideCursor(); else SDL_ShowCursor();
}
int rt_cocoa_show_cursor(int show) {
    int n = __atomic_add_fetch(&cursor_count, show ? 1 : -1, __ATOMIC_SEQ_CST);
    SDL_RunOnMainThread(cursor_on_main, NULL, false);
    return n;
}
void rt_cocoa_set_cursor_fullscreen(int on) { __atomic_store_n(&cursor_fs, on, __ATOMIC_SEQ_CST); SDL_RunOnMainThread(cursor_on_main, NULL, false); }
void rt_cocoa_set_cursor_null(int null) {
    if (__atomic_exchange_n(&cursor_null, null, __ATOMIC_SEQ_CST) == null) return;
    SDL_RunOnMainThread(cursor_on_main, NULL, false);
}

// ---------------- keyboard ----------------
// SDL scancode (USB HID usage) -> Windows VK
static uint8_t vk_of(SDL_Scancode s) {
    if (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_Z) return (uint8_t)('A' + (s - SDL_SCANCODE_A));
    if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_9) return (uint8_t)('1' + (s - SDL_SCANCODE_1));
    if (s >= SDL_SCANCODE_F1 && s <= SDL_SCANCODE_F12) return (uint8_t)(0x70 + (s - SDL_SCANCODE_F1));
    switch (s) {
    case SDL_SCANCODE_0: return '0';
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return 0x0D;
    case SDL_SCANCODE_ESCAPE: return 0x1B; case SDL_SCANCODE_SPACE: return 0x20; case SDL_SCANCODE_TAB: return 0x09;
    case SDL_SCANCODE_BACKSPACE: return 0x08; case SDL_SCANCODE_DELETE: return 0x2E;
    case SDL_SCANCODE_LEFT: return 0x25; case SDL_SCANCODE_UP: return 0x26; case SDL_SCANCODE_RIGHT: return 0x27; case SDL_SCANCODE_DOWN: return 0x28;
    case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return 0x10;
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return 0x11;
    case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT: return 0x12;
    case SDL_SCANCODE_PAGEUP: return 0x21; case SDL_SCANCODE_PAGEDOWN: return 0x22; case SDL_SCANCODE_END: return 0x23; case SDL_SCANCODE_HOME: return 0x24;
    default: return 0;
    }
}
// SDL scancode -> DirectInput scan code (DIK_*, the PC set-1 codes)
static uint8_t dik_of(SDL_Scancode s) {
    static const uint8_t letters[26] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                        0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C};
    if (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_Z) return letters[s - SDL_SCANCODE_A];
    if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_0) return (uint8_t)(0x02 + (s - SDL_SCANCODE_1));
    if (s >= SDL_SCANCODE_F1 && s <= SDL_SCANCODE_F10) return (uint8_t)(0x3B + (s - SDL_SCANCODE_F1));
    switch (s) {
    case SDL_SCANCODE_F11: return 0x57; case SDL_SCANCODE_F12: return 0x58;
    case SDL_SCANCODE_ESCAPE: return 0x01; case SDL_SCANCODE_MINUS: return 0x0C; case SDL_SCANCODE_EQUALS: return 0x0D;
    case SDL_SCANCODE_BACKSPACE: return 0x0E; case SDL_SCANCODE_TAB: return 0x0F; case SDL_SCANCODE_LEFTBRACKET: return 0x1A;
    case SDL_SCANCODE_RIGHTBRACKET: return 0x1B; case SDL_SCANCODE_RETURN: return 0x1C; case SDL_SCANCODE_LCTRL: return 0x1D;
    case SDL_SCANCODE_SEMICOLON: return 0x27; case SDL_SCANCODE_APOSTROPHE: return 0x28; case SDL_SCANCODE_GRAVE: return 0x29;
    case SDL_SCANCODE_LSHIFT: return 0x2A; case SDL_SCANCODE_BACKSLASH: return 0x2B; case SDL_SCANCODE_COMMA: return 0x33;
    case SDL_SCANCODE_PERIOD: return 0x34; case SDL_SCANCODE_SLASH: return 0x35; case SDL_SCANCODE_RSHIFT: return 0x36;
    case SDL_SCANCODE_KP_MULTIPLY: return 0x37; case SDL_SCANCODE_LALT: return 0x38; case SDL_SCANCODE_SPACE: return 0x39;
    case SDL_SCANCODE_CAPSLOCK: return 0x3A; case SDL_SCANCODE_KP_ENTER: return 0x9C; case SDL_SCANCODE_RCTRL: return 0x9D;
    case SDL_SCANCODE_RALT: return 0xB8; case SDL_SCANCODE_HOME: return 0xC7; case SDL_SCANCODE_UP: return 0xC8;
    case SDL_SCANCODE_PAGEUP: return 0xC9; case SDL_SCANCODE_LEFT: return 0xCB; case SDL_SCANCODE_RIGHT: return 0xCD;
    case SDL_SCANCODE_END: return 0xCF; case SDL_SCANCODE_DOWN: return 0xD0; case SDL_SCANCODE_PAGEDOWN: return 0xD1;
    case SDL_SCANCODE_INSERT: return 0xD2; case SDL_SCANCODE_DELETE: return 0xD3;
    default: return 0;
    }
}
static void key_event(const SDL_KeyboardEvent *e) {
    SDL_Scancode s = e->scancode; int down = e->down;
    static int shift_rctrl = -1;
    if (shift_rctrl < 0) { const char *v = getenv("RT_SHIFT_AS_RCTRL"); shift_rctrl = v && strcmp(v, "0") != 0; }
    if (shift_rctrl && (s == SDL_SCANCODE_LSHIFT || s == SDL_SCANCODE_RSHIFT)) s = SDL_SCANCODE_RCTRL;
    int ext = s == SDL_SCANCODE_RCTRL || s == SDL_SCANCODE_RALT;
    uint8_t dik = dik_of(s);
    if (dik) rt_dinput_key(dik, down);
    uint8_t vk = vk_of(s);
    if (!vk) return;
    int repeat = down && rt_keys[vk];
    rt_keys[vk] = (uint8_t)down;
    if (s == SDL_SCANCODE_RCTRL) rt_keys[0xA3] = (uint8_t)down;
    uint32_t lp = 1u | ((uint32_t)dik << 16) | (ext ? 1u << 24 : 0) | (repeat ? 1u << 30 : 0) | (down ? 0 : 3u << 30);
    uint32_t h = hwnd_of(e->windowID); if (!h) h = main_hwnd();
    if (h) rt_post_message(h, down ? 0x0100 : 0x0101, vk, lp);
}

// ---------------- controllers (XInput layout) ----------------
enum { XB_UP = 0x1, XB_DOWN = 0x2, XB_LEFT = 0x4, XB_RIGHT = 0x8, XB_START = 0x10, XB_BACK = 0x20, XB_LTHUMB = 0x40,
       XB_RTHUMB = 0x80, XB_LSHOULDER = 0x100, XB_RSHOULDER = 0x200, XB_GUIDE = 0x400, XB_A = 0x1000, XB_B = 0x2000,
       XB_X = 0x4000, XB_Y = 0x8000 };
static struct { SDL_Gamepad *g; SDL_JoystickID id; uint32_t packet; uint8_t last[12]; } pads[4];
static SDL_Mutex *pmu;
static void pad_added(SDL_JoystickID id) {
    SDL_LockMutex(pmu);
    for (int i = 0; i < 4; i++) if (pads[i].g && pads[i].id == id) { SDL_UnlockMutex(pmu); return; }
    for (int i = 0; i < 4; i++) if (!pads[i].g) {
        pads[i].g = SDL_OpenGamepad(id); pads[i].id = id;
        if (pads[i].g) rt_log("[pad] slot %d: %s", i, SDL_GetGamepadName(pads[i].g));
        break;
    }
    SDL_UnlockMutex(pmu);
}
static void pad_removed(SDL_JoystickID id) {
    SDL_LockMutex(pmu);
    for (int i = 0; i < 4; i++) if (pads[i].g && pads[i].id == id) { SDL_CloseGamepad(pads[i].g); pads[i].g = NULL; rt_log("[pad] slot %d removed", i); }
    SDL_UnlockMutex(pmu);
}
void gamepad_start(void) {}
static int16_t ax(int v) { return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); }
int gamepad_state(int user, uint8_t out[16], int guide) {
    if (user < 0 || user > 3 || !pmu) return 0;
    SDL_LockMutex(pmu);
    SDL_Gamepad *g = pads[user].g;
    if (!g) { SDL_UnlockMutex(pmu); return 0; }
    uint16_t b = 0;
    static const struct { SDL_GamepadButton s; uint16_t x; } map[] = {
        {SDL_GAMEPAD_BUTTON_DPAD_UP, XB_UP}, {SDL_GAMEPAD_BUTTON_DPAD_DOWN, XB_DOWN}, {SDL_GAMEPAD_BUTTON_DPAD_LEFT, XB_LEFT},
        {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, XB_RIGHT}, {SDL_GAMEPAD_BUTTON_START, XB_START}, {SDL_GAMEPAD_BUTTON_BACK, XB_BACK},
        {SDL_GAMEPAD_BUTTON_LEFT_STICK, XB_LTHUMB}, {SDL_GAMEPAD_BUTTON_RIGHT_STICK, XB_RTHUMB},
        {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, XB_LSHOULDER}, {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, XB_RSHOULDER},
        {SDL_GAMEPAD_BUTTON_SOUTH, XB_A}, {SDL_GAMEPAD_BUTTON_EAST, XB_B}, {SDL_GAMEPAD_BUTTON_WEST, XB_X}, {SDL_GAMEPAD_BUTTON_NORTH, XB_Y},
    };
    for (unsigned i = 0; i < sizeof map / sizeof *map; i++) if (SDL_GetGamepadButton(g, map[i].s)) b |= map[i].x;
    if (guide && SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_GUIDE)) b |= XB_GUIDE;
    uint8_t s[12];
    memcpy(s, &b, 2);
    s[2] = (uint8_t)(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) * 255 / 32767);
    s[3] = (uint8_t)(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) * 255 / 32767);
    int16_t a[4] = { ax(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX)), ax(-1 - SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY)),
                     ax(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTX)), ax(-1 - SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTY)) };
    memcpy(s + 4, a, 8);   // XInput's Y axes point up, SDL's down
    if (memcmp(s, pads[user].last, sizeof s)) { memcpy(pads[user].last, s, sizeof s); pads[user].packet++; }
    memcpy(out, &pads[user].packet, 4);
    memcpy(out + 4, s, 12);
    SDL_UnlockMutex(pmu);
    return 1;
}
int gamepad_connected(int user) {
    if (user < 0 || user > 3 || !pmu) return 0;
    SDL_LockMutex(pmu); int r = pads[user].g != NULL; SDL_UnlockMutex(pmu);
    return r;
}
int gamepad_rumble(int user, uint16_t left, uint16_t right) {
    if (user < 0 || user > 3 || !pmu) return 0;
    SDL_LockMutex(pmu);
    int ok = pads[user].g != NULL;
    if (ok) SDL_RumbleGamepad(pads[user].g, left, right, (left || right) ? 5000 : 0);
    SDL_UnlockMutex(pmu);
    return ok;
}
void gamepad_battery(int user, uint8_t *type, uint8_t *level) {
    *type = 1; *level = 3;   // BATTERY_TYPE_WIRED, BATTERY_LEVEL_FULL
    if (user < 0 || user > 3 || !pmu) return;
    SDL_LockMutex(pmu);
    if (pads[user].g) {
        int pct = -1; SDL_PowerState ps = SDL_GetGamepadPowerInfo(pads[user].g, &pct);
        if (ps == SDL_POWERSTATE_ON_BATTERY && pct >= 0) { *type = 2; *level = pct < 10 ? 0 : pct < 40 ? 1 : pct < 75 ? 2 : 3; }
    }
    SDL_UnlockMutex(pmu);
}

// ---------------- Vulkan surfaces for DXVK (the d3d9 bridge's host WSI) ----------------
const char *const *rt_sdl_vulkan_extensions(void) {
    Uint32 n = 0; const char *const *e = SDL_WasInit(SDL_INIT_VIDEO) ? SDL_Vulkan_GetInstanceExtensions(&n) : NULL;   // (crashes before SDL_Init)
    static const char *list[16];
    for (Uint32 i = 0; i < n && i < 15; i++) list[i] = e[i];
    list[n < 15 ? n : 15] = NULL;
    return list;
}
int rt_sdl_vulkan_surface(void *win, void *instance, uint64_t *surface) {
    VkSurfaceKHR s = 0;
    if (!win || !SDL_Vulkan_CreateSurface((SDL_Window *)win, (VkInstance)instance, NULL, &s)) { rt_log("[sdl] Vulkan surface: %s", SDL_GetError()); return 0; }
    *surface = (uint64_t)s;
    return 1;
}

// ---------------- Vulkan for the native renderer (vk_render.c) ----------------
void *rt_sdl_window_of(uint32_t hwnd) {
    SDL_LockMutex(wmu); SDL_Window *w = win_of(hwnd); SDL_UnlockMutex(wmu);
    return w;
}
void *rt_sdl_vk_loader(void) { return (void *)SDL_Vulkan_GetVkGetInstanceProcAddr(); }

// ---------------- scripted input, for test runs ----------------
// RT_AUTOKEYS="<seconds>:<key>[/<ms>],..." from launch, and RT_KEYS_FILE=<path> (whenever the file appears, its
// contents in the same format, timed from when it is read; then it is renamed <path>.done). Keys: ret esc space up
// down left right; controller buttons (a virtual pad in slot 0, misc.c): a b x y start back pup pdown pleft pright.
volatile int rt_auto_loaded;
void rt_auto_event(const char *what) { (void)what; }
typedef struct { Uint64 at; int down; uint16_t pad; SDL_Scancode sc; } AutoEv;
static AutoEv autoq[512]; static int nauto;
static SDL_Mutex *amu;
static void auto_schedule(const char *e) {
    Uint64 now = SDL_GetTicks();
    char *list = SDL_strdup(e), *save = NULL;
    SDL_LockMutex(amu);
    for (char *t = SDL_strtok_r(list, ",", &save); t; t = SDL_strtok_r(NULL, ",", &save)) {
        double at = SDL_atof(t); char *k = SDL_strchr(t, ':'); if (!k) continue; k++;
        double hold = 0.15; char *hs = SDL_strchr(k, '/'); if (hs) { *hs = 0; hold = SDL_atof(hs + 1) / 1000.0; }
        static const struct { const char *n; uint16_t b; } pad[] = {{"a", 0x1000}, {"b", 0x2000}, {"x", 0x4000}, {"y", 0x8000},
            {"start", 0x10}, {"back", 0x20}, {"pup", 0x1}, {"pdown", 0x2}, {"pleft", 0x4}, {"pright", 0x8}};
        static const struct { const char *n; SDL_Scancode s; } keys[] = {{"ret", SDL_SCANCODE_RETURN}, {"esc", SDL_SCANCODE_ESCAPE},
            {"space", SDL_SCANCODE_SPACE}, {"up", SDL_SCANCODE_UP}, {"down", SDL_SCANCODE_DOWN}, {"left", SDL_SCANCODE_LEFT},
            {"right", SDL_SCANCODE_RIGHT}, {"shift", SDL_SCANCODE_LSHIFT}};
        uint16_t pb = 0; SDL_Scancode sc = SDL_SCANCODE_UNKNOWN;
        for (unsigned i = 0; i < SDL_arraysize(pad); i++) if (!SDL_strcmp(k, pad[i].n)) pb = pad[i].b;
        for (unsigned i = 0; i < SDL_arraysize(keys); i++) if (!SDL_strcmp(k, keys[i].n)) sc = keys[i].s;
        if (!pb && sc == SDL_SCANCODE_UNKNOWN) continue;
        if (pb) { extern int rt_auto_pad_on; rt_auto_pad_on = 1; }
        if (nauto + 2 > (int)SDL_arraysize(autoq)) break;
        autoq[nauto++] = (AutoEv){ now + (Uint64)(at * 1000), 1, pb, sc };
        autoq[nauto++] = (AutoEv){ now + (Uint64)((at + hold) * 1000), 0, pb, sc };
    }
    SDL_UnlockMutex(amu);
    SDL_free(list);
}
static void auto_tick(void) {   // main thread, from the event loop
    static Uint64 last_file; Uint64 now = SDL_GetTicks();
    const char *kf = getenv("RT_KEYS_FILE");
    if (kf && now - last_file >= 100) {
        last_file = now;
        FILE *f = fopen(kf, "r");
        if (f) {
            char buf[4096]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
            char done[1100]; snprintf(done, sizeof done, "%s.done", kf); rename(kf, done);
            buf[strcspn(buf, "\r\n")] = 0; rt_log("[keys] %s", buf);
            if (buf[0]) auto_schedule(buf);
        }
    }
    SDL_LockMutex(amu);
    for (int i = 0; i < nauto; ) {
        if (autoq[i].at > now) { i++; continue; }
        AutoEv e = autoq[i]; autoq[i] = autoq[--nauto];
        if (e.pad) { extern volatile uint16_t rt_auto_pad; if (e.down) rt_auto_pad |= e.pad; else rt_auto_pad &= (uint16_t)~e.pad; }
        else { SDL_KeyboardEvent k = {0}; k.scancode = e.sc; k.down = e.down != 0; k.windowID = 0; key_event(&k); }
    }
    SDL_UnlockMutex(amu);
}

// ---------------- app ----------------
static void (*game_main)(void);
static int game_thread(void *p) { (void)p; game_main(); return 0; }

void rt_cocoa_run(void (*fn)(void)) {
    SDL_SetHint(SDL_HINT_APP_NAME, rt_game.name ? rt_game.name : "Game");
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
#ifdef __ANDROID__
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
#endif
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_EVENTS)) rt_fatal("SDL_Init: %s", SDL_GetError());
    if (!SDL_Vulkan_LoadLibrary(NULL)) rt_log("[sdl] SDL_Vulkan_LoadLibrary: %s", SDL_GetError());
    wmu = SDL_CreateMutex(); pmu = SDL_CreateMutex(); amu = SDL_CreateMutex();
    if (getenv("RT_AUTOKEYS")) auto_schedule(getenv("RT_AUTOKEYS"));
    { int n = 0; SDL_JoystickID *ids = SDL_GetGamepads(&n); for (int i = 0; i < n; i++) pad_added(ids[i]); SDL_free(ids); }
    game_main = fn;
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, (void *)game_thread);
    SDL_SetStringProperty(props, SDL_PROP_THREAD_CREATE_NAME_STRING, "game");
    SDL_SetNumberProperty(props, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, 256ll << 20);   // translated frames are large
    if (!SDL_CreateThreadWithProperties(props)) rt_fatal("game thread: %s", SDL_GetError());
    int quit_asked = 0;
    for (;;) {
        SDL_Event e;
        int got = SDL_WaitEventTimeout(&e, 10);   // SDL_RunOnMainThread work runs inside the wait
        auto_tick();
        if (!got) continue;
        switch (e.type) {
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED: {
            uint32_t h = main_hwnd();
            if (quit_asked++ || !h) exit(0);
            rt_post_message(h, 0x0010, 0, 0);   // WM_CLOSE: the game shuts down and saves its own way
            break;
        }
        case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: key_event(&e.key); break;
        case SDL_EVENT_MOUSE_MOTION: {
            __atomic_add_fetch(&rt_mouse_dx, (int)e.motion.xrel, __ATOMIC_RELAXED);
            __atomic_add_fetch(&rt_mouse_dy, (int)e.motion.yrel, __ATOMIC_RELAXED);
            rt_mouse_x = (int)e.motion.x; rt_mouse_y = (int)e.motion.y;
            uint32_t h = hwnd_of(e.motion.windowID); if (h) rt_post_message(h, 0x0200, 0, (uint32_t)(rt_mouse_x & 0xFFFF) | ((uint32_t)rt_mouse_y << 16));
            break;
        }
        case SDL_EVENT_MOUSE_WHEEL: __atomic_add_fetch(&rt_mouse_dz, (int)(e.wheel.y * 120), __ATOMIC_RELAXED); break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: {
            int down = e.button.down, left = e.button.button == SDL_BUTTON_LEFT;
            if (e.button.button != SDL_BUTTON_LEFT && e.button.button != SDL_BUTTON_RIGHT) break;
            rt_keys[left ? 1 : 2] = (uint8_t)down;
            uint32_t h = hwnd_of(e.button.windowID);
            if (h) rt_post_message(h, left ? (down ? 0x0201 : 0x0202) : (down ? 0x0204 : 0x0205), 0, (uint32_t)((int)e.button.x & 0xFFFF) | ((uint32_t)(int)e.button.y << 16));
            break;
        }
        case SDL_EVENT_WINDOW_FOCUS_GAINED: { uint32_t h = hwnd_of(e.window.windowID); if (h) rt_post_message(h, 0x0006, 1, 0); break; }
        case SDL_EVENT_WINDOW_FOCUS_LOST: memset(rt_keys, 0, sizeof rt_keys); break;
        case SDL_EVENT_GAMEPAD_ADDED: pad_added(e.gdevice.which); break;
        case SDL_EVENT_GAMEPAD_REMOVED: pad_removed(e.gdevice.which); break;
        default: break;
        }
    }
}

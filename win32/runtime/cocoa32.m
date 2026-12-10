// The macOS host for win32 guests: AppKit owns the main thread, the guest's WinMain runs on a game thread.
// Windows the guest creates become NSWindows whose content view is backed by a CAMetalLayer (presented by the
// D3D9 layer). Keyboard and mouse events become WM_* messages and the key state GetAsyncKeyState reads.
#import <Cocoa/Cocoa.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include "rt32.h"

void rt_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
uint8_t rt_keys[256];                 // VK -> down
int rt_mouse_x, rt_mouse_y;
static id<MTLDevice> device;

id<MTLDevice> rt_metal_device(void) {
    if (!device) device = MTLCreateSystemDefaultDevice();
    return device;
}

// macOS virtual key code -> Windows VK
static uint8_t vk_of(unsigned short k) {
    static const uint8_t map[128] = {
        [0x00] = 'A', [0x0B] = 'B', [0x08] = 'C', [0x02] = 'D', [0x0E] = 'E', [0x03] = 'F', [0x05] = 'G', [0x04] = 'H',
        [0x22] = 'I', [0x26] = 'J', [0x28] = 'K', [0x25] = 'L', [0x2E] = 'M', [0x2D] = 'N', [0x1F] = 'O', [0x23] = 'P',
        [0x0C] = 'Q', [0x0F] = 'R', [0x01] = 'S', [0x11] = 'T', [0x20] = 'U', [0x09] = 'V', [0x0D] = 'W', [0x07] = 'X',
        [0x10] = 'Y', [0x06] = 'Z',
        [0x1D] = '0', [0x12] = '1', [0x13] = '2', [0x14] = '3', [0x15] = '4', [0x17] = '5', [0x16] = '6', [0x1A] = '7',
        [0x1C] = '8', [0x19] = '9',
        [0x24] = 0x0D, [0x35] = 0x1B, [0x31] = 0x20, [0x30] = 0x09, [0x33] = 0x08, [0x75] = 0x2E,
        [0x7B] = 0x25, [0x7E] = 0x26, [0x7C] = 0x27, [0x7D] = 0x28,
        [0x38] = 0x10, [0x3C] = 0x10, [0x3B] = 0x11, [0x3E] = 0x11, [0x3A] = 0x12, [0x3D] = 0x12,
        [0x7A] = 0x70, [0x78] = 0x71, [0x63] = 0x72, [0x76] = 0x73, [0x60] = 0x74, [0x61] = 0x75, [0x62] = 0x76,
        [0x64] = 0x77, [0x65] = 0x78, [0x6D] = 0x79, [0x67] = 0x7A, [0x6F] = 0x7B,
        [0x74] = 0x21, [0x79] = 0x22, [0x73] = 0x24, [0x77] = 0x23,
    };
    return k < 128 ? map[k] : 0;
}

// macOS virtual key code -> DirectInput scan code (DIK_*)
static uint8_t dik_of(unsigned short k) {
    static const uint8_t map[128] = {
        [0x35] = 0x01, [0x12] = 0x02, [0x13] = 0x03, [0x14] = 0x04, [0x15] = 0x05, [0x17] = 0x06, [0x16] = 0x07, [0x1A] = 0x08,
        [0x1C] = 0x09, [0x19] = 0x0A, [0x1D] = 0x0B, [0x1B] = 0x0C, [0x18] = 0x0D, [0x33] = 0x0E, [0x30] = 0x0F,
        [0x0C] = 0x10, [0x0D] = 0x11, [0x0E] = 0x12, [0x0F] = 0x13, [0x11] = 0x14, [0x10] = 0x15, [0x20] = 0x16, [0x22] = 0x17,
        [0x1F] = 0x18, [0x23] = 0x19, [0x21] = 0x1A, [0x1E] = 0x1B, [0x24] = 0x1C, [0x3B] = 0x1D,
        [0x00] = 0x1E, [0x01] = 0x1F, [0x02] = 0x20, [0x03] = 0x21, [0x05] = 0x22, [0x04] = 0x23, [0x26] = 0x24, [0x28] = 0x25,
        [0x25] = 0x26, [0x29] = 0x27, [0x27] = 0x28, [0x32] = 0x29, [0x38] = 0x2A, [0x2A] = 0x2B,
        [0x06] = 0x2C, [0x07] = 0x2D, [0x08] = 0x2E, [0x09] = 0x2F, [0x0B] = 0x30, [0x2D] = 0x31, [0x2E] = 0x32,
        [0x2B] = 0x33, [0x2F] = 0x34, [0x2C] = 0x35, [0x3C] = 0x36, [0x43] = 0x37, [0x3A] = 0x38, [0x31] = 0x39, [0x39] = 0x3A,
        [0x7A] = 0x3B, [0x78] = 0x3C, [0x63] = 0x3D, [0x76] = 0x3E, [0x60] = 0x3F, [0x61] = 0x40, [0x62] = 0x41, [0x64] = 0x42,
        [0x65] = 0x43, [0x6D] = 0x44, [0x67] = 0x57, [0x6F] = 0x58,
        [0x3E] = 0x9D, [0x3D] = 0xB8, [0x73] = 0xC7, [0x7E] = 0xC8, [0x74] = 0xC9, [0x7B] = 0xCB, [0x7C] = 0xCD, [0x77] = 0xCF,
        [0x7D] = 0xD0, [0x79] = 0xD1, [0x72] = 0xD2, [0x75] = 0xD3,
        [0x52] = 0x52, [0x53] = 0x4F, [0x54] = 0x50, [0x55] = 0x51, [0x56] = 0x4B, [0x57] = 0x4C, [0x58] = 0x4D, [0x59] = 0x47,
        [0x5B] = 0x48, [0x5C] = 0x49, [0x4C] = 0x9C, [0x45] = 0x4E, [0x4E] = 0x4A,
    };
    return k < 128 ? map[k] : 0;
}
void rt_dinput_key(uint8_t dik, int down);   // dinput8.c
int rt_mouse_dx, rt_mouse_dy, rt_mouse_dz;

@interface RtView : NSView
@property uint32_t hwnd;
@end
@implementation RtView
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (CALayer *)makeBackingLayer {
    CAMetalLayer *l = [CAMetalLayer layer];
    l.device = rt_metal_device();
    l.pixelFormat = MTLPixelFormatBGRA8Unorm;
    l.framebufferOnly = NO;
    l.maximumDrawableCount = 3;
    l.contentsGravity = kCAGravityResizeAspect;   // fullscreen / resized: scale the game's frame, keep its aspect
    l.backgroundColor = CGColorGetConstantColor(kCGColorBlack);   // the bars around it are black, like the screen's
    l.needsDisplayOnBoundsChange = NO;
    return l;
}
- (void)key:(NSEvent *)e down:(int)down {
    unsigned short kc = e.keyCode;
    // RT_SHIFT_AS_RCTRL=1 (a game can make it its default): Mac keyboards have no right Control key, so either Shift
    // reports as Right Ctrl (DIK_RCONTROL / VK_CONTROL extended), for games that bind an action there
    static int shift_rctrl = -1;
    if (shift_rctrl < 0) { const char *v = getenv("RT_SHIFT_AS_RCTRL"); shift_rctrl = v && strcmp(v, "0") != 0; }
    int ext = kc == 0x3E;
    if (shift_rctrl && (kc == 0x38 || kc == 0x3C)) { kc = 0x3E; ext = 1; static int n; if (n++ < 2) rt_log("[keys] Shift %s as Right Ctrl (RT_SHIFT_AS_RCTRL)", down ? "down" : "up"); }
    uint8_t dik = dik_of(kc);
    if (dik) rt_dinput_key(dik, down);
    uint8_t vk = vk_of(kc);
    if (!vk) return;
    int repeat = down && rt_keys[vk];
    rt_keys[vk] = (uint8_t)down;
    if (ext && vk == 0x11) rt_keys[0xA3] = (uint8_t)down;   // VK_RCONTROL for GetKeyState / GetAsyncKeyState
    uint32_t lp = 1u | ((uint32_t)kc << 16) | (ext ? 1u << 24 : 0) | (repeat ? 1u << 30 : 0) | (down ? 0 : 3u << 30);
    rt_post_message(self.hwnd, down ? 0x0100 : 0x0101, vk, lp);   // WM_KEYDOWN / WM_KEYUP
}
- (void)keyDown:(NSEvent *)e { [self key:e down:1]; }
- (void)keyUp:(NSEvent *)e { [self key:e down:0]; }
- (void)flagsChanged:(NSEvent *)e {
    uint8_t vk = vk_of(e.keyCode); if (!vk) return;
    NSEventModifierFlags f = e.modifierFlags;
    int down = vk == 0x10 ? !!(f & NSEventModifierFlagShift) : vk == 0x11 ? !!(f & NSEventModifierFlagControl) : !!(f & NSEventModifierFlagOption);
    [self key:e down:down];
}
- (void)mouse:(NSEvent *)e msg:(uint32_t)msg {
    NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    NSSize s = self.bounds.size;
    CAMetalLayer *l = (CAMetalLayer *)self.layer;
    // client coordinates in the game's back-buffer pixels
    rt_mouse_x = (int)(p.x / s.width * l.drawableSize.width);
    rt_mouse_y = (int)((s.height - p.y) / s.height * l.drawableSize.height);
    // Windows sends WM_SETCURSOR (HTCLIENT, the mouse message) first: games hide the cursor there with SetCursor(NULL)
    rt_post_message(self.hwnd, 0x0020, self.hwnd, 1u | (msg << 16));
    rt_post_message(self.hwnd, msg, 0, (uint32_t)(rt_mouse_x & 0xFFFF) | ((uint32_t)rt_mouse_y << 16));
}
- (void)mouseMoved:(NSEvent *)e { __atomic_add_fetch(&rt_mouse_dx, (int)e.deltaX, __ATOMIC_RELAXED); __atomic_add_fetch(&rt_mouse_dy, (int)e.deltaY, __ATOMIC_RELAXED); [self mouse:e msg:0x0200]; }
- (void)mouseDragged:(NSEvent *)e { [self mouseMoved:e]; }
- (void)scrollWheel:(NSEvent *)e { __atomic_add_fetch(&rt_mouse_dz, (int)(e.scrollingDeltaY * 40), __ATOMIC_RELAXED); }
- (void)mouseDown:(NSEvent *)e { rt_keys[1] = 1; [self mouse:e msg:0x0201]; }
- (void)mouseUp:(NSEvent *)e { rt_keys[1] = 0; [self mouse:e msg:0x0202]; }
- (void)rightMouseDown:(NSEvent *)e { rt_keys[2] = 1; [self mouse:e msg:0x0204]; }
- (void)rightMouseUp:(NSEvent *)e { rt_keys[2] = 0; [self mouse:e msg:0x0205]; }
@end

static int cursor_count, cursor_hidden, cursor_null, cursor_fs;   // ShowCursor counter, NSCursor hidden, SetCursor(NULL), D3D fullscreen
static void cursor_apply(void) {   // main thread: hidden while the game hides it (ShowCursor < 0 or SetCursor(NULL))
    int hide = (cursor_count < 0 || cursor_null || cursor_fs) && NSApp.isActive;
    if (hide && !cursor_hidden) { [NSCursor hide]; cursor_hidden = 1; }
    else if (!hide && cursor_hidden) { [NSCursor unhide]; cursor_hidden = 0; }
}
@interface RtWindowDelegate : NSObject <NSWindowDelegate>
@property uint32_t hwnd;
@end
@implementation RtWindowDelegate
- (BOOL)windowShouldClose:(NSWindow *)w { rt_post_message(self.hwnd, 0x0010, 0, 0); return NO; }   // WM_CLOSE
- (void)windowDidBecomeKey:(NSNotification *)n {
    cursor_apply();
    rt_post_message(self.hwnd, 0x0006, 1, 0);   // WM_ACTIVATE
}
- (void)windowDidResignKey:(NSNotification *)n {
    if (cursor_hidden) { [NSCursor unhide]; cursor_hidden = 0; }   // the cursor comes back over other apps
    memset(rt_keys, 0, sizeof rt_keys);   // keys held when focus left would otherwise stay down
    // Games pause (or stop drawing) on WM_ACTIVATE(WA_INACTIVE). On a Mac the window is often visible beside another
    // app, so keep the game running and only tell it focus left when RT_PAUSE_IN_BACKGROUND=1 asks for the Windows way.
    static int pause_bg = -1; if (pause_bg < 0) pause_bg = getenv("RT_PAUSE_IN_BACKGROUND") != NULL;
    if (pause_bg) rt_post_message(self.hwnd, 0x0006, 0, 0);
}
@end

static NSMutableDictionary<NSNumber *, NSWindow *> *windows;

// called from the game thread; returns the window's CAMetalLayer (retained)
void *rt_cocoa_create_window(uint32_t hwnd, const char *title, int w, int h) {
    __block CAMetalLayer *layer = nil;
    NSString *t = [NSString stringWithUTF8String:title ? title : ""] ?: @"";
    dispatch_sync(dispatch_get_main_queue(), ^{
        if (!windows) windows = [NSMutableDictionary new];
        NSRect r = NSMakeRect(0, 0, w, h);
        NSWindow *win = [[NSWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                              NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                      backing:NSBackingStoreBuffered defer:NO];
        win.title = t;
        win.releasedWhenClosed = NO;
        win.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
        RtView *v = [[RtView alloc] initWithFrame:r];
        v.hwnd = hwnd; v.wantsLayer = YES;
        // AppKit sets a layer-backed view's contentsGravity from layerContentsPlacement (default: stretch both axes);
        // keep the game's aspect when the window or the fullscreen screen has another shape (black bars, as Windows
        // scaling does)
        v.layerContentsPlacement = NSViewLayerContentsPlacementScaleProportionallyToFit;
        win.contentView = v;
        win.backgroundColor = NSColor.blackColor;   // what shows around the game's aspect in fullscreen
        RtWindowDelegate *d = [RtWindowDelegate new]; d.hwnd = hwnd;
        win.delegate = d;
        objc_setAssociatedObject(win, "rtdelegate", d, OBJC_ASSOCIATION_RETAIN);
        win.acceptsMouseMovedEvents = YES;
        [win center];
        [win makeKeyAndOrderFront:nil];
        [win makeFirstResponder:v];
        [NSApp activateIgnoringOtherApps:YES];
        windows[@(hwnd)] = win;
        layer = (CAMetalLayer *)v.layer;
        layer.drawableSize = CGSizeMake(w, h);
    });
    return (__bridge_retained void *)layer;
}

void rt_cocoa_set_size(uint32_t hwnd, int w, int h) {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSWindow *win = windows[@(hwnd)];
        if (!win) return;
        // the window shows the game's w x h frame; bigger than the screen's usable area, it is scaled down to fit
        // (same shape: the drawable keeps the full resolution)
        NSRect vis = (win.screen ?: NSScreen.mainScreen).visibleFrame;
        CGFloat title = win.frame.size.height - [win contentRectForFrameRect:win.frame].size.height;
        CGFloat sc = MIN(1.0, MIN(vis.size.width / w, (vis.size.height - title) / h));
        [win setContentSize:NSMakeSize(floor(w * sc), floor(h * sc))];
        win.contentAspectRatio = NSMakeSize(w, h);
        [win center];
        ((CAMetalLayer *)win.contentView.layer).drawableSize = CGSizeMake(w, h);
    });
}

// fullscreen on/off (macOS fullscreen space; the layer scales the game's back buffer to the screen)
int rt_cocoa_set_fullscreen(uint32_t hwnd, int on) {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSWindow *win = windows[@(hwnd)];
        if (!win) return;
        int is = (win.styleMask & NSWindowStyleMaskFullScreen) != 0;
        if (is != (on != 0)) [win toggleFullScreen:nil];
    });
    return 1;
}
int rt_cocoa_is_fullscreen(uint32_t hwnd) {
    __block int r = 0;
    dispatch_sync(dispatch_get_main_queue(), ^{ NSWindow *w = windows[@(hwnd)]; r = w && (w.styleMask & NSWindowStyleMaskFullScreen); });
    return r;
}

void rt_cocoa_set_title(uint32_t hwnd, const char *title) {
    NSString *t = [NSString stringWithUTF8String:title] ?: @"";
    dispatch_async(dispatch_get_main_queue(), ^{ windows[@(hwnd)].title = t; });
}

// the display's refresh rate (Hz): ProMotion Macs run at 120
int rt_cocoa_refresh_hz(void) {
    __block NSInteger hz = 60;
    void (^q)(void) = ^{ hz = NSScreen.mainScreen.maximumFramesPerSecond; };
    if ([NSThread isMainThread]) q(); else dispatch_sync(dispatch_get_main_queue(), q);
    return hz > 0 ? (int)hz : 60;
}
// ShowCursor's display counter: the cursor is hidden while it is below zero (Windows semantics)
int rt_cocoa_show_cursor(int show) {
    int n = __atomic_add_fetch(&cursor_count, show ? 1 : -1, __ATOMIC_SEQ_CST);
    dispatch_async(dispatch_get_main_queue(), ^{
        cursor_apply();
    });
    return n;
}
// exclusive fullscreen (D3D9 Windowed = FALSE): Windows draws no system cursor over the game there
void rt_cocoa_set_cursor_fullscreen(int on) {
    __atomic_store_n(&cursor_fs, on, __ATOMIC_SEQ_CST);
    dispatch_async(dispatch_get_main_queue(), ^{ cursor_apply(); });
}
// SetCursor: NULL hides the cursor over the game (the usual way games hide it); any cursor shows it
void rt_cocoa_set_cursor_null(int null) {
    if (__atomic_exchange_n(&cursor_null, null, __ATOMIC_SEQ_CST) == null) return;
    dispatch_async(dispatch_get_main_queue(), ^{ cursor_apply(); });
}

void rt_cocoa_screen_size(int *w, int *h) {
    __block NSSize s;
    if ([NSThread isMainThread]) s = NSScreen.mainScreen.frame.size;
    else dispatch_sync(dispatch_get_main_queue(), ^{ s = NSScreen.mainScreen.frame.size; });
    *w = (int)s.width; *h = (int)s.height;
}
// the largest screen in pixels (Retina backing size): the desktop mode D3D-era games cap their mode lists at
void rt_cocoa_screen_pixels(int *w, int *h) {
    __block int bw = 0, bh = 0;
    void (^get)(void) = ^{
        for (NSScreen *sc in NSScreen.screens) {
            int x = (int)(sc.frame.size.width * sc.backingScaleFactor), y = (int)(sc.frame.size.height * sc.backingScaleFactor);
            if ((long)x * y > (long)bw * bh) { bw = x; bh = y; }
        }
    };
    if ([NSThread isMainThread]) get(); else dispatch_sync(dispatch_get_main_queue(), get);
    if (!bw) rt_cocoa_screen_size(&bw, &bh);
    *w = bw; *h = bh;
}

// ---- automation, for scripted runs (benchmarks): RT_AUTOKEYS="<seconds>:<key>[,...]" presses keys at those times
// after launch, with the game window brought to the front. Keys: ret esc space up down left right, or a macOS key
// code number; key/ms holds it that long (default 150). Controller buttons (slot 0): a b x y start back pup pdown
// pleft pright. Some game dialogs only take keys that come from outside the process (System Events); a script can
// wait for the "[auto] saved data read" log line and send those itself.
static void autokey_internal(unsigned short code, int down);
// real key events, posted to this process (they take the normal keyboard path: AppKit -> the view -> DirectInput state
// and window messages); RT_AUTOKEYS_INTERNAL=1 injects into that path directly instead
static void autokey(unsigned short code, int down) {
    static int internal = -1; if (internal < 0) internal = getenv("RT_AUTOKEYS_INTERNAL") != NULL;
    if (down && windows.count) {
        extern uint64_t rt_last_surface_hwnd;
        NSWindow *w = rt_last_surface_hwnd && windows[@((uint32_t)rt_last_surface_hwnd)] ? windows[@((uint32_t)rt_last_surface_hwnd)] : windows[[windows.allKeys firstObject]];
        if (!NSApp.isActive) [NSApp activateIgnoringOtherApps:YES];
        if (!w.isKeyWindow) [w makeKeyAndOrderFront:nil];
    }
    if (internal) { autokey_internal(code, down); return; }
    CGEventRef ev = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)code, down ? true : false);
    if (!ev) { autokey_internal(code, down); return; }
    CGEventPostToPid(getpid(), ev);
    CFRelease(ev);
}
static void autokey_internal(unsigned short code, int down) {
    uint8_t dik = dik_of(code), vk = vk_of(code);
    if (down && windows.count) {   // games ignore keys while inactive: scripted runs take the focus
        extern uint64_t rt_last_surface_hwnd;
        NSWindow *w = rt_last_surface_hwnd && windows[@((uint32_t)rt_last_surface_hwnd)] ? windows[@((uint32_t)rt_last_surface_hwnd)] : windows[[windows.allKeys firstObject]];
        if (!NSApp.isActive) [NSApp activateIgnoringOtherApps:YES];
        if (!w.isKeyWindow) [w makeKeyAndOrderFront:nil];
    }
    if (dik) rt_dinput_key(dik, down);
    if (!vk || !windows.count) return;
    extern uint64_t rt_last_surface_hwnd;   // the window the game renders to (the one it reads messages for)
    uint32_t hwnd = rt_last_surface_hwnd && windows[@((uint32_t)rt_last_surface_hwnd)] ? (uint32_t)rt_last_surface_hwnd : (uint32_t)[[windows.allKeys firstObject] unsignedIntValue];
    rt_keys[vk] = (uint8_t)down;
    rt_post_message(hwnd, down ? 0x0100 : 0x0101, vk, 1u | ((uint32_t)code << 16) | (down ? 0 : 3u << 30));
}
static void autokeys_schedule(const char *e);
// RT_AUTO_UNTIL_LOAD=<key>[/<seconds>]: press it every few seconds (default 2) until the game first reads its saved
// data (rt_auto_event("load"), steam32.c), then RT_AUTOKEYS_AFTER_LOAD runs with times relative to that moment:
// menus timed from an event in the game, not from launch.
static volatile int auto_loaded;
void rt_auto_event(const char *what) {
    if (strcmp(what, "load") || auto_loaded) return;
    auto_loaded = 1;
    const char *e = getenv("RT_AUTOKEYS_AFTER_LOAD");
    if (e || getenv("RT_AUTO_UNTIL_LOAD")) rt_log("[auto] saved data read");   // scripts can wait for this line
    if (e) dispatch_async(dispatch_get_main_queue(), ^{ autokeys_schedule(e); });
}
static void auto_until_load(unsigned short code, double every) {
    if (auto_loaded) return;
    autokey(code, 1);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.15 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ autokey(code, 0); });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(every * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ auto_until_load(code, every); });
}
static void autokeys_start(void) {
    const char *u = getenv("RT_AUTO_UNTIL_LOAD");
    if (u) {
        double every = 2; const char *sl = strchr(u, '/'); if (sl) every = atof(sl + 1);
        unsigned short code = !strncmp(u, "ret", 3) ? 36 : !strncmp(u, "space", 5) ? 49 : (unsigned short)atoi(u);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ auto_until_load(code, every); });
    }
    const char *e = getenv("RT_AUTOKEYS");
    if (e) autokeys_schedule(e);
    // RT_KEYS_FILE=<path>: live scripted input. Whenever the file appears, its contents (the RT_AUTOKEYS format, times
    // counted from when it is read) are scheduled and the file is renamed to <path>.done.
    const char *kf = getenv("RT_KEYS_FILE");
    if (kf) {
        char *path = strdup(kf);
        dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 0), 100 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(t, ^{
            FILE *f = fopen(path, "r"); if (!f) return;
            char buf[4096]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
            char done[1100]; snprintf(done, sizeof done, "%s.done", path); rename(path, done);
            buf[strcspn(buf, "\r\n")] = 0;
            rt_log("[keys] %s", buf);
            if (buf[0]) autokeys_schedule(buf);
        });
        dispatch_resume(t);
        static dispatch_source_t keep; keep = t;
    }
}
static void autokeys_schedule(const char *e) {
    char *list = strdup(e), *save = NULL;
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        double at = atof(t); char *k = strchr(t, ':'); if (!k) continue; k++;
        double hold = 0.15; char *hs = strchr(k, '/'); if (hs) { *hs = 0; hold = atof(hs + 1) / 1000.0; }   // key/ms: hold time
        static const struct { const char *n; uint16_t b; } pad[] = {{"a", 0x1000}, {"b", 0x2000}, {"x", 0x4000}, {"y", 0x8000},
            {"start", 0x10}, {"back", 0x20}, {"pup", 0x1}, {"pdown", 0x2}, {"pleft", 0x4}, {"pright", 0x8}};
        uint16_t pb = 0; for (unsigned i = 0; i < sizeof pad / sizeof *pad; i++) if (!strcmp(k, pad[i].n)) pb = pad[i].b;
        if (pb) {   // controller buttons (misc.c: a virtual controller in slot 0)
            extern volatile uint16_t rt_auto_pad; extern int rt_auto_pad_on;
            rt_auto_pad_on = 1;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(at * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ rt_auto_pad |= pb; });
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((at + hold) * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ rt_auto_pad &= (uint16_t)~pb; });
            continue;
        }
        unsigned short code = !strcmp(k, "ret") ? 36 : !strcmp(k, "esc") ? 53 : !strcmp(k, "space") ? 49 : !strcmp(k, "up") ? 126 :
                              !strcmp(k, "down") ? 125 : !strcmp(k, "left") ? 123 : !strcmp(k, "right") ? 124 : (unsigned short)atoi(k);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(at * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ autokey(code, 1); });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((at + hold) * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ autokey(code, 0); });
    }
    free(list);
}

// ---- app ----
// Quit (Cmd-Q) asks the game to close, as its window's close button does (WM_CLOSE), so it shuts down and saves the
// way it does on Windows; a second Quit while it hasn't exited ends the process.
@interface RtAppDelegate : NSObject <NSApplicationDelegate>
@end
@implementation RtAppDelegate
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app {
    static int asked;
    if (asked++ || !windows.count) return NSTerminateNow;
    for (NSNumber *h in windows) rt_post_message(h.unsignedIntValue, 0x0010, 0, 0);   // WM_CLOSE
    return NSTerminateCancel;
}
// Display menu: resolution / aspect ratio, saved to <data dir>/display.cfg and used from the next launch
static void display_cfg_set(const char *key, const char *val) {   // replace one key in <data>/display.cfg, keep the rest
    extern char rt_data_dir[1024];
    char p[1200]; snprintf(p, sizeof p, "%s/display.cfg", rt_data_dir);
    char keep[4096] = ""; size_t kl = strlen(key);
    FILE *f = fopen(p, "r");
    if (f) { char line[256]; while (fgets(line, sizeof line, f)) if (strncmp(line, key, kl) || line[kl] != '=') strncat(keep, line, sizeof keep - strlen(keep) - 1); fclose(f); }
    f = fopen(p, "w");
    if (f) { fputs(keep, f); fprintf(f, "%s=%s\n", key, val); fclose(f); }
}
static char *display_cfg_get(const char *key, char *out, size_t n) {   // one value, "" when unset
    extern char rt_data_dir[1024];
    out[0] = 0;
    char p[1200]; snprintf(p, sizeof p, "%s/display.cfg", rt_data_dir);
    size_t kl = strlen(key);
    FILE *f = fopen(p, "r");
    if (f) { char line[256]; while (fgets(line, sizeof line, f)) if (!strncmp(line, key, kl) && line[kl] == '=') { snprintf(out, n, "%s", line + kl + 1); out[strcspn(out, "\r\n")] = 0; } fclose(f); }
    return out;
}
- (void)pickRenderScale:(NSMenuItem *)it {
    display_cfg_set("render_scale", [it.representedObject UTF8String]);
    for (NSMenuItem *x in it.menu.itemArray) x.state = (x == it) ? NSControlStateValueOn : NSControlStateValueOff;
    // the 3D scene's render target is sized when the game creates it, so this takes effect at the next launch
    rt_log("[display] render scale %s (applies at next launch)", [it.representedObject UTF8String]);
    NSAlert *a = [NSAlert new]; a.messageText = @"Render Scale saved";
    a.informativeText = @"The 3D scene renders at this fraction of the window from the next launch. The UI and text stay at native resolution.";
    [a runModal];
}
- (void)pickFPS:(NSMenuItem *)it {
    extern void mtlr_set_pace(double hz);
    double hz = [it.representedObject doubleValue];
    mtlr_set_pace(hz);
    char v[32]; snprintf(v, sizeof v, "%g", hz); display_cfg_set("fps", v);
    for (NSMenuItem *x in it.menu.itemArray) x.state = (x == it) ? NSControlStateValueOn : NSControlStateValueOff;
    rt_log("[display] frame cap %g Hz%s", hz, hz == 0 ? " (uncapped)" : "");
}
- (void)toggleFXAA:(NSMenuItem *)it {
    extern char rt_data_dir[1024];
    extern void mtlr_set_fxaa(int on);
    extern int mtlr_fxaa_on(void);
    int on = !mtlr_fxaa_on();
    mtlr_set_fxaa(on);
    it.state = on ? NSControlStateValueOn : NSControlStateValueOff;
    char p[1200]; snprintf(p, sizeof p, "%s/display.cfg", rt_data_dir);
    char keep[4096] = ""; FILE *f = fopen(p, "r");
    if (f) { char line[256]; while (fgets(line, sizeof line, f)) if (strncmp(line, "fxaa=", 5)) strncat(keep, line, sizeof keep - strlen(keep) - 1); fclose(f); }
    f = fopen(p, "w");
    if (f) { fputs(keep, f); fprintf(f, "fxaa=%d\n", on); fclose(f); }
    rt_log("[display] FXAA %s", on ? "on" : "off");
}
- (void)pickAA:(NSMenuItem *)it {   // Anti-aliasing: off / fxaa / metalfx (MetalFX temporal: jittered scene + MetalFX)
    extern void mtlr_set_fxaa(int on); extern void mtlr_set_mfx(int on); extern void mtlr_set_msaa(int n);
    const char *v = [it.representedObject UTF8String];
    mtlr_set_fxaa(!strcmp(v, "fxaa")); mtlr_set_mfx(!strcmp(v, "metalfx"));
    mtlr_set_msaa(!strncmp(v, "msaa", 4) ? atoi(v + 4) : 1);
    display_cfg_set("aa", v);
    display_cfg_set("fxaa", !strcmp(v, "fxaa") ? "1" : "0");   // older builds read this one
    for (NSMenuItem *x in it.menu.itemArray) x.state = (x == it) ? NSControlStateValueOn : NSControlStateValueOff;
    rt_log("[display] anti-aliasing %s", v);
}
- (void)pickResolution:(NSMenuItem *)it {
    extern char rt_data_dir[1024];
    NSString *val = it.representedObject;
    char p[1200]; snprintf(p, sizeof p, "%s/display.cfg", rt_data_dir);
    FILE *f = fopen(p, "w");
    if (f) { if (val.length) fprintf(f, "resolution=%s\n", val.UTF8String); fclose(f); }
    for (NSMenuItem *x in it.menu.supermenu.itemArray) for (NSMenuItem *y in x.submenu.itemArray) y.state = NSControlStateValueOff;
    for (NSMenuItem *x in it.menu.supermenu.itemArray) x.state = NSControlStateValueOff;
    it.state = NSControlStateValueOn;
    // applied now: the window takes the new size and the game re-applies its screen settings at its next frame
    extern void rt_resolution_set(int w, int h); extern void rt_cocoa_screen_pixels(int *w, int *h);
    int w = 1280, h = 720;
    if ([val isEqualToString:@"native"]) rt_cocoa_screen_pixels(&w, &h);
    else if (val.length) sscanf(val.UTF8String, "%dx%d", &w, &h);
    if (getenv("RT_RESOLUTION")) {
        NSAlert *a = [NSAlert new]; a.messageText = @"RT_RESOLUTION is set";
        a.informativeText = @"The environment's RT_RESOLUTION overrides the Display menu until it is removed."; [a runModal];
        return;
    }
    rt_resolution_set(w, h);
}
@end
static RtAppDelegate *app_delegate;
static NSMenu *display_menu(id target) {
    extern char rt_data_dir[1024];
    char cur[64] = ""; { char p[1200]; snprintf(p, sizeof p, "%s/display.cfg", rt_data_dir); FILE *f = fopen(p, "r");
        if (f) { char line[128]; while (fgets(line, sizeof line, f)) if (!strncmp(line, "resolution=", 11)) { snprintf(cur, sizeof cur, "%s", line + 11); cur[strcspn(cur, "\r\n")] = 0; } fclose(f); } }
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"Display"];
    NSString *curs = @(cur);
    NSMenuItem *(^add)(NSMenu *, NSString *, NSString *) = ^NSMenuItem *(NSMenu *in, NSString *title, NSString *val) {
        NSMenuItem *it = [in addItemWithTitle:title action:@selector(pickResolution:) keyEquivalent:@""];
        it.target = target; it.representedObject = val;
        if ([curs isEqualToString:val]) it.state = NSControlStateValueOn;
        return it;
    };
    [m addItemWithTitle:@"Resolution" action:nil keyEquivalent:@""].enabled = NO;
    add(m, @"Game Default (1280×720)", @"");
    add(m, @"Native (this screen's size and shape)", @"native");
    [m addItem:NSMenuItem.separatorItem];
    static const struct { const char *name; int r[6][2]; } groups[] = {
        {"16:9",   {{1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3840, 2160}}},
        {"16:10",  {{1280, 800}, {1440, 900}, {1680, 1050}, {1920, 1200}, {2560, 1600}}},
        {"3:2",    {{1440, 960}, {1920, 1280}, {2160, 1440}, {3000, 2000}}},
        {"4:3",    {{1024, 768}, {1440, 1080}, {1600, 1200}, {2048, 1536}}},
        {"18:9",   {{1440, 720}, {2160, 1080}, {2880, 1440}}},
        {"19.5:9", {{1560, 720}, {2340, 1080}, {3120, 1440}}},
        {"21:9",   {{2560, 1080}, {3440, 1440}, {5120, 2160}}},
        {"32:9",   {{3840, 1080}, {5120, 1440}}},
    };
    for (unsigned g = 0; g < sizeof groups / sizeof *groups; g++) {
        NSMenuItem *gi = [m addItemWithTitle:@(groups[g].name) action:nil keyEquivalent:@""];
        NSMenu *sub = [[NSMenu alloc] initWithTitle:@(groups[g].name)]; gi.submenu = sub;
        for (int i = 0; i < 6 && groups[g].r[i][0]; i++) {
            NSString *v = [NSString stringWithFormat:@"%dx%d", groups[g].r[i][0], groups[g].r[i][1]];
            NSMenuItem *it = add(sub, [NSString stringWithFormat:@"%d × %d", groups[g].r[i][0], groups[g].r[i][1]], v);
            if (it.state == NSControlStateValueOn) gi.state = NSControlStateValueOn;
        }
    }
    [m addItem:NSMenuItem.separatorItem];
    {   // Frame Cap: the Metal present pacing (the game itself keeps running at its own rate)
        char cur[32]; display_cfg_get("fps", cur, sizeof cur);
        NSMenuItem *fi = [m addItemWithTitle:@"Frame Cap" action:nil keyEquivalent:@""];
        NSMenu *fs = [[NSMenu alloc] initWithTitle:@"Frame Cap"]; fi.submenu = fs;
        static const struct { const char *n, *v; } fps[] = {{"30 Hz", "30"}, {"60 Hz", "60"}, {"120 Hz", "120"}, {"Unlimited", "0"}};
        for (int i = 0; i < 4; i++) {
            NSMenuItem *it = [fs addItemWithTitle:@(fps[i].n) action:@selector(pickFPS:) keyEquivalent:@""];
            it.target = target; it.representedObject = @(atof(fps[i].v));
            if (!strcmp(cur, fps[i].v)) it.state = NSControlStateValueOn;
        }
    }
    {   // Render Scale (3D only): the HDR scene target shrinks, the post upscales, the UI stays native
        char cur[32]; display_cfg_get("render_scale", cur, sizeof cur);
        NSMenuItem *ri = [m addItemWithTitle:@"Render Scale (3D only)" action:nil keyEquivalent:@""];
        NSMenu *rs = [[NSMenu alloc] initWithTitle:@"Render Scale"]; ri.submenu = rs;
        static const struct { const char *n, *v; } sc[] = {{"50% (fastest)", "0.5"}, {"67%", "0.67"}, {"75%", "0.75"}, {"100% (native)", "1.0"}, {"150% (SSAA)", "1.5"}, {"200% (SSAA)", "2.0"}};
        for (int i = 0; i < 6; i++) {
            NSMenuItem *it = [rs addItemWithTitle:@(sc[i].n) action:@selector(pickRenderScale:) keyEquivalent:@""];
            it.target = target; it.representedObject = @(sc[i].v);
            if (!strcmp(cur, sc[i].v) || (!cur[0] && !strcmp(sc[i].v, "1.0"))) it.state = NSControlStateValueOn;
        }
    }
    {
        extern void mtlr_set_fxaa(int on);
        // read the saved choice once, so the first frame already matches it
        char fx[16] = ""; { char p[1200]; snprintf(p, sizeof p, "%s/display.cfg", rt_data_dir); FILE *f = fopen(p, "r");
            if (f) { char line[128]; while (fgets(line, sizeof line, f)) if (!strncmp(line, "fxaa=", 5)) { snprintf(fx, sizeof fx, "%s", line + 5); fx[strcspn(fx, "\r\n")] = 0; } fclose(f); } }
        int on = fx[0] && (atoi(fx) > 0 || !strcmp(fx, "on"));
        char aa[16]; display_cfg_get("aa", aa, sizeof aa);
        if (!aa[0]) snprintf(aa, sizeof aa, "%s", on ? "fxaa" : "off");   // from the older FXAA toggle
        extern void mtlr_set_mfx(int on); extern int mtlr_mfx_supported(void);
        int mfx_ok = mtlr_mfx_supported();
        if (!strcmp(aa, "metalfx") && !mfx_ok) snprintf(aa, sizeof aa, "off");
        extern void mtlr_set_msaa(int n); extern int mtlr_msaa_supported(int n);
        if (!strncmp(aa, "msaa", 4) && !mtlr_msaa_supported(atoi(aa + 4))) snprintf(aa, sizeof aa, "off");
        mtlr_set_fxaa(!strcmp(aa, "fxaa"));
        if (!strcmp(aa, "metalfx")) mtlr_set_mfx(1);
        if (!strncmp(aa, "msaa", 4)) mtlr_set_msaa(atoi(aa + 4));
        {   // the saved frame cap, so the first frames already honour it
            extern void mtlr_set_pace(double hz);
            char fv[32]; display_cfg_get("fps", fv, sizeof fv);
            if (fv[0]) mtlr_set_pace(atof(fv));
        }
        NSMenuItem *ai = [m addItemWithTitle:@"Anti-aliasing" action:nil keyEquivalent:@""];
        NSMenu *as = [[NSMenu alloc] initWithTitle:@"Anti-aliasing"]; ai.submenu = as;
        static const struct { const char *n, *v; int ms; } aas[] = {{"Off", "off", 0}, {"FXAA", "fxaa", 0},
            {"MSAA 2x", "msaa2", 2}, {"MSAA 4x", "msaa4", 4}, {"MSAA 8x", "msaa8", 8},
            {"MetalFX Temporal (sharpest; upscales when Render Scale is below 100%)", "metalfx", 0}};
        for (int i = 0; i < 6; i++) {
            NSMenuItem *it = [as addItemWithTitle:@(aas[i].n) action:@selector(pickAA:) keyEquivalent:@""];
            it.target = target; it.representedObject = @(aas[i].v);
            if (!strcmp(aa, aas[i].v)) it.state = NSControlStateValueOn;
            if (aas[i].ms && !mtlr_msaa_supported(aas[i].ms)) { it.action = nil; it.title = [NSString stringWithFormat:@"MSAA %dx (not supported on this GPU)", aas[i].ms]; }
            if (!strcmp(aas[i].v, "metalfx") && !mfx_ok) { it.action = nil; it.title = @"MetalFX Temporal (not supported on this Mac)"; }
        }
    }
    return m;
}
static void (*game_main)(void);
static void *game_thread(void *p) { (void)p; game_main(); return NULL; }

void rt_cocoa_run(void (*fn)(void)) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        // no App Nap: macOS would otherwise throttle the game's timers and frame pacing once its window is in the background
        static id no_nap; no_nap = [[NSProcessInfo processInfo] beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical
                                                                                   reason:@"game running"];
        NSMenu *bar = [NSMenu new], *app = [NSMenu new];
        NSMenuItem *item = [NSMenuItem new]; item.submenu = app; [bar addItem:item];
        NSMenuItem *fs = [app addItemWithTitle:@"Toggle Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"];
        fs.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagControl;
        [app addItemWithTitle:@"Quit" action:@selector(terminate:) keyEquivalent:@"q"];
        app_delegate = [RtAppDelegate new];
        { NSMenuItem *d = [NSMenuItem new]; d.submenu = display_menu(app_delegate); [bar addItem:d]; }
        NSApp.mainMenu = bar;
        NSApp.delegate = app_delegate;
        [NSApp finishLaunching];
        { extern void gamepad_start(void); gamepad_start(); }   // controllers are known before the game first asks
        autokeys_start();
        game_main = fn;
        pthread_t t; pthread_attr_t a; pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, 256u << 20);   // translated frames are large; the guest recurses deeply at load
        pthread_create(&t, &a, game_thread, NULL);
        [NSApp run];
    }
}

// display modes for a game's resolution list: every connected display's modes, in points and in pixels (Retina),
// as unique width x height pairs, smallest first; returns the count (at most max)
int rt_cocoa_display_modes(int *w, int *h, int max) {
    __block int n = 0;
    void (^add)(int, int) = ^(int x, int y) {
        if (x < 640 || y < 480 || n >= max) return;
        for (int i = 0; i < n; i++) if (w[i] == x && h[i] == y) return;
        w[n] = x; h[n] = y; n++;
    };
    uint32_t ids[16], nd = 0;
    CGGetActiveDisplayList(16, ids, &nd);
    NSDictionary *opt = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES};
    int maxw = 0, maxh = 0;
    for (uint32_t d = 0; d < nd; d++) {
        CFArrayRef modes = CGDisplayCopyAllDisplayModes(ids[d], (__bridge CFDictionaryRef)opt);
        for (CFIndex i = 0; modes && i < CFArrayGetCount(modes); i++) {
            CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
            int pw = (int)CGDisplayModeGetPixelWidth(m), ph = (int)CGDisplayModeGetPixelHeight(m);
            add((int)CGDisplayModeGetWidth(m), (int)CGDisplayModeGetHeight(m));
            add(pw, ph);
            if (pw * ph > maxw * maxh) { maxw = pw; maxh = ph; }
        }
        if (modes) CFRelease(modes);
    }
    static const int std16x9[][2] = {{1280, 720}, {1366, 768}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3200, 1800}, {3840, 2160},
        {1280, 800}, {1440, 900}, {1680, 1050}, {1920, 1200}, {2560, 1600}};   // and the common 16:10 sizes
    for (unsigned i = 0; i < sizeof std16x9 / sizeof *std16x9; i++)
        if (std16x9[i][0] <= maxw && std16x9[i][1] <= maxh) add(std16x9[i][0], std16x9[i][1]);
    for (int i = 1; i < n; i++)   // by area, then width
        for (int j = i; j > 0 && ((long)w[j] * h[j] < (long)w[j - 1] * h[j - 1] || ((long)w[j] * h[j] == (long)w[j - 1] * h[j - 1] && w[j] < w[j - 1])); j--) {
            int t = w[j]; w[j] = w[j - 1]; w[j - 1] = t; t = h[j]; h[j] = h[j - 1]; h[j - 1] = t;
        }
    return n;
}

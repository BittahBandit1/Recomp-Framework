// The iOS / iPadOS host for win32 guests (the UIKit counterpart of cocoa32.m): UIKit owns the main thread, the
// guest's WinMain runs on a game thread. The game's window is one full-screen view backed by a CAMetalLayer
// (presented by the D3D9 layer), its frame scaled to the screen keeping its aspect. Input is game controllers
// (gamepad.m): a Bluetooth pad, or Apple's on-screen controller (GCVirtualController) while none is connected.
// A gear button opens the Display settings (display.cfg, as the macOS Display menu).
#import <UIKit/UIKit.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Metal/Metal.h>
#import <GameController/GameController.h>
#import <AVFoundation/AVFoundation.h>
#include <pthread.h>
#include "rt32.h"

void rt_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
uint8_t rt_keys[256];                 // VK -> down (no keyboard on iPad yet: stays clear)
int rt_mouse_x, rt_mouse_y;
int rt_mouse_dx, rt_mouse_dy, rt_mouse_dz;
static id<MTLDevice> device;

id<MTLDevice> rt_metal_device(void) {
    if (!device) device = MTLCreateSystemDefaultDevice();
    return device;
}

// ---- display.cfg (shared format with the macOS Display menu) ----
static void display_cfg_set(const char *key, const char *val) {
    extern char rt_data_dir[1024];
    char p[1200]; snprintf(p, sizeof p, "%s/display.cfg", rt_data_dir);
    size_t kl = strlen(key);
    char keep[4096] = ""; FILE *f = fopen(p, "r");
    if (f) { char line[256]; while (fgets(line, sizeof line, f)) if (strncmp(line, key, kl) || line[kl] != '=') strncat(keep, line, sizeof keep - strlen(keep) - 1); fclose(f); }
    f = fopen(p, "w");
    if (f) { fputs(keep, f); fprintf(f, "%s=%s\n", key, val); fclose(f); }
}
static char *display_cfg_get(const char *key, char *out, size_t n) {
    extern char rt_data_dir[1024];
    out[0] = 0;
    char p[1200]; snprintf(p, sizeof p, "%s/display.cfg", rt_data_dir);
    size_t kl = strlen(key);
    FILE *f = fopen(p, "r");
    if (f) { char line[256]; while (fgets(line, sizeof line, f)) if (!strncmp(line, key, kl) && line[kl] == '=') { snprintf(out, n, "%s", line + kl + 1); out[strcspn(out, "\r\n")] = 0; } fclose(f); }
    return out;
}

// ---- the game view ----
@interface RtView : UIView
@property uint32_t hwnd;
@end
@implementation RtView
+ (Class)layerClass { return CAMetalLayer.class; }
@end

@interface RtViewController : UIViewController
@end
@implementation RtViewController
- (BOOL)prefersStatusBarHidden { return YES; }
- (BOOL)prefersHomeIndicatorAutoHidden { return YES; }
- (UIRectEdge)preferredScreenEdgesDeferringSystemGestures { return UIRectEdgeAll; }   // swipes near the edges are the game's first
- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return UIInterfaceOrientationMaskLandscape; }
- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    for (UIView *v in self.view.subviews) if ([v isKindOfClass:RtView.class]) v.frame = self.view.bounds;
}
@end

static UIWindow *window;
static RtViewController *root;
static NSMutableDictionary<NSNumber *, RtView *> *views;
static UIButton *gear;

// called from the game thread; returns the window's CAMetalLayer (retained)
void *rt_cocoa_create_window(uint32_t hwnd, const char *title, int w, int h) {
    (void)title;
    __block CAMetalLayer *layer = nil;
    dispatch_sync(dispatch_get_main_queue(), ^{
        if (!views) views = [NSMutableDictionary new];
        RtView *v = [[RtView alloc] initWithFrame:root.view.bounds];
        v.hwnd = hwnd;
        v.backgroundColor = UIColor.blackColor;
        v.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        v.contentScaleFactor = UIScreen.mainScreen.nativeScale;
        CAMetalLayer *l = (CAMetalLayer *)v.layer;
        l.device = rt_metal_device();
        l.pixelFormat = MTLPixelFormatBGRA8Unorm;
        l.framebufferOnly = NO;
        l.maximumDrawableCount = 3;
        l.contentsGravity = kCAGravityResizeAspect;   // the game's frame keeps its aspect; black bars around it
        l.drawableSize = CGSizeMake(w, h);
        [root.view insertSubview:v atIndex:0];
        views[@(hwnd)] = v;
        layer = l;
        rt_post_message(hwnd, 0x0006, 1, 0);   // WM_ACTIVATE
    });
    return (__bridge_retained void *)layer;
}
void rt_cocoa_set_size(uint32_t hwnd, int w, int h) {
    dispatch_async(dispatch_get_main_queue(), ^{ ((CAMetalLayer *)views[@(hwnd)].layer).drawableSize = CGSizeMake(w, h); });
}
int rt_cocoa_set_fullscreen(uint32_t hwnd, int on) { (void)hwnd; (void)on; return 1; }   // always full screen
int rt_cocoa_is_fullscreen(uint32_t hwnd) { (void)hwnd; return 1; }
void rt_cocoa_set_title(uint32_t hwnd, const char *title) { (void)hwnd; (void)title; }
int rt_cocoa_refresh_hz(void) { NSInteger hz = UIScreen.mainScreen.maximumFramesPerSecond; return hz > 0 ? (int)hz : 60; }
static int cursor_count;
int rt_cocoa_show_cursor(int show) { return __atomic_add_fetch(&cursor_count, show ? 1 : -1, __ATOMIC_SEQ_CST); }
void rt_cocoa_set_cursor_fullscreen(int on) { (void)on; }
void rt_cocoa_set_cursor_null(int null) { (void)null; }
// the screen, landscape, in pixels (games see it as the desktop); in points for screen_size
static void screen_landscape(CGSize s, int *w, int *h) { *w = (int)MAX(s.width, s.height); *h = (int)MIN(s.width, s.height); }
void rt_cocoa_screen_pixels(int *w, int *h) { screen_landscape(UIScreen.mainScreen.nativeBounds.size, w, h); }
void rt_cocoa_screen_size(int *w, int *h) { rt_cocoa_screen_pixels(w, h); }
int rt_cocoa_display_modes(int *w, int *h, int max) {
    int sw, sh; rt_cocoa_screen_pixels(&sw, &sh);
    static const int std[][2] = {{1280, 720}, {1280, 800}, {1440, 900}, {1600, 900}, {1680, 1050}, {1920, 1080}, {1920, 1200}, {2560, 1440}, {2560, 1600}};
    int n = 0;
    for (unsigned i = 0; i < sizeof std / sizeof *std && n < max; i++) if (std[i][0] <= sw && std[i][1] <= sh) { w[n] = std[i][0]; h[n] = std[i][1]; n++; }
    if (n < max) { w[n] = sw; h[n] = sh; n++; }
    return n;
}
void rt_auto_event(const char *what) { (void)what; }

// ---- background: no GPU work while the app isn't active (iOS ends an app that submits it) ----
static pthread_mutex_t fg_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fg_cv = PTHREAD_COND_INITIALIZER;
static int app_active = 1;
void rt_app_wait_active(void) {   // mtl_render.m, before a frame's GPU work is committed
    pthread_mutex_lock(&fg_mu);
    while (!app_active) pthread_cond_wait(&fg_cv, &fg_mu);
    pthread_mutex_unlock(&fg_mu);
}
static void set_active(int on) {
    pthread_mutex_lock(&fg_mu); app_active = on; pthread_cond_broadcast(&fg_cv); pthread_mutex_unlock(&fg_mu);
}

// ---- touch controls: Apple's on-screen controller, shown while no real controller is connected ----
static GCVirtualController *vpad;
static int touch_on = 1;
static int real_pad_connected(void) {
    for (GCController *c in GCController.controllers) if (c.extendedGamepad && !(vpad && c == vpad.controller)) return 1;
    return 0;
}
static void vpad_update(void) {
    if (@available(iOS 15.0, *)) {
        int want = touch_on && !real_pad_connected();
        if (want && !vpad) {
            GCVirtualControllerConfiguration *cfg = [GCVirtualControllerConfiguration new];
            cfg.elements = [NSSet setWithArray:@[GCInputLeftThumbstick, GCInputRightThumbstick, GCInputButtonA, GCInputButtonB,
                                                 GCInputButtonX, GCInputButtonY, GCInputLeftShoulder, GCInputRightShoulder,
                                                 GCInputLeftTrigger, GCInputRightTrigger, GCInputButtonMenu]];
            vpad = [[GCVirtualController alloc] initWithConfiguration:cfg];
            [vpad connectWithReplyHandler:^(NSError *e) { if (e) rt_log("[ios] on-screen controller: %s", e.localizedDescription.UTF8String); }];
            rt_log("[ios] on-screen controller shown");
        } else if (!want && vpad) {
            [vpad disconnect]; vpad = nil;
            rt_log("[ios] on-screen controller hidden");
        }
    }
}

// ---- settings (the gear button) ----
static void pick(UIViewController *from, NSString *title, NSString *msg, NSArray<NSString *> *names, NSArray<NSString *> *vals,
                 NSString *cur, void (^done)(NSString *)) {
    UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:msg preferredStyle:UIAlertControllerStyleActionSheet];
    for (NSUInteger i = 0; i < names.count; i++) {
        NSString *v = vals[i];
        NSString *n = [v isEqualToString:cur] ? [@"✓ " stringByAppendingString:names[i]] : names[i];
        [a addAction:[UIAlertAction actionWithTitle:n style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) { done(v); }]];
    }
    [a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    a.popoverPresentationController.sourceView = gear; a.popoverPresentationController.sourceRect = gear.bounds;
    [from presentViewController:a animated:YES completion:nil];
}
static NSString *cfg(const char *key, const char *def) { char v[64]; display_cfg_get(key, v, sizeof v); return @(v[0] ? v : def); }
@interface RtSettings : NSObject
+ (void)open;
@end
@implementation RtSettings
+ (void)open {
    UIAlertController *a = [UIAlertController alertControllerWithTitle:@"OpenHex" message:@"Display settings" preferredStyle:UIAlertControllerStyleActionSheet];
    [a addAction:[UIAlertAction actionWithTitle:[NSString stringWithFormat:@"Anti-aliasing: %@", cfg("aa", "off")] style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) {
        extern int mtlr_mfx_supported(void); extern int mtlr_msaa_supported(int n);
        NSMutableArray *n = [NSMutableArray arrayWithArray:@[@"Off", @"FXAA"]], *v = [NSMutableArray arrayWithArray:@[@"off", @"fxaa"]];
        for (int s = 2; s <= 8; s *= 2) if (mtlr_msaa_supported(s)) { [n addObject:[NSString stringWithFormat:@"MSAA %dx", s]]; [v addObject:[NSString stringWithFormat:@"msaa%d", s]]; }
        if (mtlr_mfx_supported()) { [n addObject:@"MetalFX Temporal"]; [v addObject:@"metalfx"]; }
        pick(root, @"Anti-aliasing", @"Applies now. MetalFX also upscales when Render Scale is below 100%.", n, v, cfg("aa", "off"), ^(NSString *s) {
            extern void mtlr_set_fxaa(int on); extern void mtlr_set_mfx(int on); extern void mtlr_set_msaa(int n);
            const char *c = s.UTF8String;
            mtlr_set_fxaa(!strcmp(c, "fxaa")); mtlr_set_mfx(!strcmp(c, "metalfx")); mtlr_set_msaa(!strncmp(c, "msaa", 4) ? atoi(c + 4) : 1);
            display_cfg_set("aa", c); display_cfg_set("fxaa", !strcmp(c, "fxaa") ? "1" : "0");
        });
    }]];
    [a addAction:[UIAlertAction actionWithTitle:[NSString stringWithFormat:@"Render Scale: %@ (next launch)", cfg("render_scale", "1.0")] style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) {
        pick(root, @"Render Scale (3D only)", @"Applies the next time OpenHex starts.", @[@"50%", @"67%", @"75%", @"100%"], @[@"0.5", @"0.67", @"0.75", @"1.0"],
             cfg("render_scale", "1.0"), ^(NSString *s) { display_cfg_set("render_scale", s.UTF8String); });
    }]];
    [a addAction:[UIAlertAction actionWithTitle:[NSString stringWithFormat:@"Resolution: %@ (next launch)", cfg("resolution", "native")] style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) {
        int sw, sh; rt_cocoa_screen_pixels(&sw, &sh);
        pick(root, @"Resolution", @"Applies the next time OpenHex starts.",
             @[[NSString stringWithFormat:@"Native (%d × %d)", sw, sh], @"1280 × 720", @"1920 × 1080", @"1920 × 1200"], @[@"native", @"1280x720", @"1920x1080", @"1920x1200"],
             cfg("resolution", "native"), ^(NSString *s) { display_cfg_set("resolution", s.UTF8String); });
    }]];
    [a addAction:[UIAlertAction actionWithTitle:[NSString stringWithFormat:@"Frame Cap: %@", cfg("fps", "60")] style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) {
        pick(root, @"Frame Cap", nil, @[@"30 Hz", @"60 Hz", @"120 Hz"], @[@"30", @"60", @"120"], cfg("fps", "60"), ^(NSString *s) {
            extern void mtlr_set_pace(double hz); mtlr_set_pace(s.doubleValue); display_cfg_set("fps", s.UTF8String);
        });
    }]];
    [a addAction:[UIAlertAction actionWithTitle:touch_on ? @"Hide touch controls" : @"Show touch controls" style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) {
        touch_on = !touch_on; display_cfg_set("touch", touch_on ? "1" : "0"); vpad_update();
    }]];
    [a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    a.popoverPresentationController.sourceView = gear; a.popoverPresentationController.sourceRect = gear.bounds;
    [root presentViewController:a animated:YES completion:nil];
}
@end

// a message on screen for a problem the player must fix (missing game files): shown, and the game thread stops here
void rt_ios_message(const char *title, const char *text) {
    NSString *t = @(title), *m = @(text);
    dispatch_async(dispatch_get_main_queue(), ^{
        UIAlertController *a = [UIAlertController alertControllerWithTitle:t message:m preferredStyle:UIAlertControllerStyleAlert];
        [root presentViewController:a animated:YES completion:nil];
    });
    for (;;) pause();
}

// ---- scripted input (testing, as cocoa32.m): RT_KEYS_FILE=<path> -- whenever the file appears, its
// "<seconds>:<button>[/<ms>],..." list is scheduled (controller buttons: a b x y start back pup pdown pleft pright)
// and the file is renamed to <path>.done
static void keys_schedule(const char *e) {
    char *list = strdup(e), *save = NULL;
    for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        double at = atof(t); char *k = strchr(t, ':'); if (!k) continue; k++;
        double hold = 0.15; char *hs = strchr(k, '/'); if (hs) { *hs = 0; hold = atof(hs + 1) / 1000.0; }
        static const struct { const char *n; uint16_t b; } pad[] = {{"a", 0x1000}, {"b", 0x2000}, {"x", 0x4000}, {"y", 0x8000},
            {"start", 0x10}, {"back", 0x20}, {"pup", 0x1}, {"pdown", 0x2}, {"pleft", 0x4}, {"pright", 0x8},
            {"up", 0x1}, {"down", 0x2}, {"left", 0x4}, {"right", 0x8}, {"ret", 0x1000}, {"esc", 0x20}};
        uint16_t pb = 0; for (unsigned i = 0; i < sizeof pad / sizeof *pad; i++) if (!strcmp(k, pad[i].n)) pb = pad[i].b;
        if (!pb) continue;
        extern volatile uint16_t rt_auto_pad; extern int rt_auto_pad_on;
        rt_auto_pad_on = 1;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(at * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ rt_auto_pad |= pb; });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((at + hold) * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ rt_auto_pad &= (uint16_t)~pb; });
    }
    free(list);
}
static void keys_file_start(void) {
    const char *kf = getenv("RT_KEYS_FILE"); if (!kf) return;
    char *path = strdup(kf);
    dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 0), 100 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler(t, ^{
        FILE *f = fopen(path, "r"); if (!f) return;
        char buf[4096]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
        char done[1100]; snprintf(done, sizeof done, "%s.done", path); rename(path, done);
        buf[strcspn(buf, "\r\n")] = 0;
        rt_log("[keys] %s", buf);
        if (buf[0]) keys_schedule(buf);
    });
    dispatch_resume(t);
    static dispatch_source_t keep; keep = t;
}

// ---- app ----
static void (*game_main)(void);
static void *game_thread(void *p) { (void)p; game_main(); exit(0); return NULL; }

@interface RtAppDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation RtAppDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)opts {
    window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    root = [RtViewController new];
    root.view.backgroundColor = UIColor.blackColor;
    window.rootViewController = root;
    [window makeKeyAndVisible];
    UIApplication.sharedApplication.idleTimerDisabled = YES;   // a controller doesn't count as touching the screen

    gear = [UIButton buttonWithType:UIButtonTypeSystem];
    [gear setImage:[UIImage systemImageNamed:@"gearshape.fill"] forState:UIControlStateNormal];
    gear.tintColor = [UIColor colorWithWhite:1 alpha:0.45];
    gear.frame = CGRectMake(0, 0, 44, 44);
    gear.autoresizingMask = UIViewAutoresizingFlexibleLeftMargin | UIViewAutoresizingFlexibleBottomMargin;
    gear.center = CGPointMake(root.view.bounds.size.width - 34, 30);
    [gear addTarget:RtSettings.class action:@selector(open) forControlEvents:UIControlEventTouchUpInside];
    [root.view addSubview:gear];

    AVAudioSession *as = AVAudioSession.sharedInstance;   // game audio: plays with the silent switch on, mixes with nothing
    [as setCategory:AVAudioSessionCategoryPlayback error:nil];
    [as setActive:YES error:nil];

    {   // the saved display settings, before the first frame (as the macOS Display menu does)
        extern void mtlr_set_fxaa(int on); extern void mtlr_set_mfx(int on); extern void mtlr_set_msaa(int n); extern void mtlr_set_pace(double hz);
        extern int mtlr_mfx_supported(void); extern int mtlr_msaa_supported(int n);
        char v[64]; display_cfg_get("aa", v, sizeof v);
        if (!strcmp(v, "fxaa")) mtlr_set_fxaa(1);
        if (!strcmp(v, "metalfx") && mtlr_mfx_supported()) mtlr_set_mfx(1);
        if (!strncmp(v, "msaa", 4)) mtlr_set_msaa(atoi(v + 4));
        display_cfg_get("fps", v, sizeof v); if (v[0]) mtlr_set_pace(atof(v));
        display_cfg_get("touch", v, sizeof v); touch_on = strcmp(v, "0") != 0;
    }
    { extern void gamepad_start(void); gamepad_start(); }
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    [nc addObserverForName:GCControllerDidConnectNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) { vpad_update(); }];
    [nc addObserverForName:GCControllerDidDisconnectNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) { vpad_update(); }];
    vpad_update();
    keys_file_start();

    pthread_t t; pthread_attr_t a; pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 256u << 20);   // translated frames are large; the guest recurses deeply at load
    pthread_create(&t, &a, game_thread, NULL);
    return YES;
}
- (void)applicationWillResignActive:(UIApplication *)app { set_active(0); memset(rt_keys, 0, sizeof rt_keys); }
- (void)applicationDidBecomeActive:(UIApplication *)app { set_active(1); }
- (UIInterfaceOrientationMask)application:(UIApplication *)app supportedInterfaceOrientationsForWindow:(UIWindow *)w { return UIInterfaceOrientationMaskLandscape; }
@end

void rt_cocoa_run(void (*fn)(void)) {
    game_main = fn;
    @autoreleasepool {
        char *argv[] = {(char *)"OpenHex", NULL};
        UIApplicationMain(1, argv, nil, NSStringFromClass(RtAppDelegate.class));
    }
}

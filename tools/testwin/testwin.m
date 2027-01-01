// hmtestwin: opens plain windows for live tests and logs what the OS does to them.
//
// Usage: hmtestwin N [--first K] [--slow MS] [--min-size WxH]
//   --first K   number the windows from K (default 1), so two instances do not share titles
//   --min-size WxH   refuse to get smaller than this, like apps with a fixed minimum
//   --slow MS   block the main thread for MS on every resize, like a slow app
// SIGINFO takes the newest window into native fullscreen, or back.
// SIGUSR1 opens one more window. SIGUSR2 closes the newest one. SIGHUP hides the app, or shows it
// again. SIGTERM quits.
// Stdout, one line per event: "open WID TITLE", "close WID", "key WID", "unkey WID",
// "keydown CODE REPEAT T", "mousedown BUTTON X Y".
#import <AppKit/AppKit.h>

static int next_number = 1;
static useconds_t slow_us = 0;
static NSSize min_size = {80, 60};
static NSMutableArray<NSWindow *> *windows;

@interface View : NSView
@property(strong) NSColor *color;
@end

@implementation View
- (void)drawRect:(NSRect)dirty {
    [self.color setFill];
    NSRectFill(self.bounds);
    NSDictionary *style = @{NSFontAttributeName : [NSFont boldSystemFontOfSize:48], NSForegroundColorAttributeName : NSColor.whiteColor};
    [self.window.title drawAtPoint:NSMakePoint(24, 24) withAttributes:style];
}
@end

@interface Delegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end

@implementation Delegate
- (void)windowDidResize:(NSNotification *)n {
    if (slow_us) usleep(slow_us);
}
- (void)windowDidBecomeKey:(NSNotification *)n {
    printf("key %ld\n", (long)[(NSWindow *)n.object windowNumber]);
}
- (void)windowDidResignKey:(NSNotification *)n {
    printf("unkey %ld\n", (long)[(NSWindow *)n.object windowNumber]);
}
- (void)windowWillClose:(NSNotification *)n {
    printf("close %ld\n", (long)[(NSWindow *)n.object windowNumber]);
    [windows removeObject:n.object];
}
@end

static Delegate *delegate;

static void open_window(void) {
    int i = next_number++;
    NSRect visible = NSScreen.mainScreen.visibleFrame;
    NSRect r = NSMakeRect(NSMinX(visible) + 60 + 40 * (i % 8), NSMinY(visible) + 60 + 40 * (i % 8), 520, 360);
    NSWindowStyleMask mask = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    NSWindow *w = [[NSWindow alloc] initWithContentRect:r styleMask:mask backing:NSBackingStoreBuffered defer:NO];
    w.releasedWhenClosed = NO;
    w.restorable = NO;
    // The system open and close zoom would show up as motion that landfall did not cause.
    w.animationBehavior = NSWindowAnimationBehaviorNone;
    w.tabbingMode = NSWindowTabbingModeDisallowed;
    w.minSize = min_size;
    w.title = [NSString stringWithFormat:@"hm-test-%d", i];
    View *v = [View new];
    v.color = [NSColor colorWithHue:fmod(i * 0.381966, 1.0) saturation:0.75 brightness:0.7 alpha:1];
    w.contentView = v;
    w.delegate = delegate;
    [windows addObject:w];
    // macOS shows a hidden app again as soon as it orders a window front, so hide it once more.
    BOOL hidden = NSApp.hidden;
    [w makeKeyAndOrderFront:nil];
    if (hidden) dispatch_async(dispatch_get_main_queue(), ^{ [NSApp hide:nil]; });
    printf("open %ld %s\n", (long)w.windowNumber, w.title.UTF8String);
}

static void on_signal(int sig, dispatch_block_t block) {
    static NSMutableArray *sources;
    if (!sources) sources = [NSMutableArray new];
    signal(sig, SIG_IGN);
    dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, sig, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(s, block);
    dispatch_resume(s);
    [sources addObject:s];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        int count = 1;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--first") && i + 1 < argc) next_number = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--slow") && i + 1 < argc) slow_us = (useconds_t)atoi(argv[++i]) * 1000;
            else if (!strcmp(argv[i], "--min-size") && i + 1 < argc) sscanf(argv[++i], "%lfx%lf", &min_size.width, &min_size.height);
            else count = atoi(argv[i]);
        }
        windows = [NSMutableArray new];
        delegate = [Delegate new];
        NSApplication *app = NSApplication.sharedApplication;
        app.delegate = delegate;
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        on_signal(SIGUSR1, ^{ open_window(); });
        on_signal(SIGUSR2, ^{ [windows.lastObject close]; });
        on_signal(SIGINFO, ^{ [windows.lastObject toggleFullScreen:nil]; });
        on_signal(SIGHUP, ^{ app.hidden ? [app unhideWithoutActivation] : [app hide:nil]; });
        // exit() instead of terminate: a test process must never be held open.
        on_signal(SIGTERM, ^{ exit(0); });
        on_signal(SIGINT, ^{ exit(0); });
        [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown | NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown handler:^NSEvent *(NSEvent *e) {
            if (e.type != NSEventTypeKeyDown) {
                printf("mousedown %ld %g %g\n", (long)e.buttonNumber, e.locationInWindow.x, e.locationInWindow.y);
                return e;
            }
            printf("keydown %d %d %llu\n", e.keyCode, e.isARepeat, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
            // Swallowed here, or AppKit beeps about a key that nobody handles.
            return nil;
        }];
        dispatch_async(dispatch_get_main_queue(), ^{
            [app activateIgnoringOtherApps:YES];
            for (int i = 0; i < count; i++) open_window();
        });
        [app run];
    }
    return 0;
}

// Needs: a display session and Accessibility permission.
// clang -O2 -Wall -Wextra -Werror -DHM_RING_TEST -DHM_BORDER_TEST -Ishim shim/tests/rings.m shim/hm_border.m shim/hm_{core,window,stubs,input}.c -framework Cocoa -framework QuartzCore -framework Carbon -framework CoreVideo -framework ApplicationServices -o build/rings
#include "hm_internal.h"
#include "needs.h"
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern NSWindow *hm_test_panel(uint32_t wid);
extern uint64_t hm_test_time, hm_test_stack, hm_test_draws;
extern AXError _AXUIElementGetWindow(AXUIElementRef, CGWindowID *);
enum { N = 12 };
static unsigned redraws;
static pid_t child;
static NSHashTable *panels;
static AXUIElementRef windows[N];
static uint32_t ids[N];

void hm_test_redraw(void) { redraws++; }

static void require(bool ok, const char *message) {
    if (!ok) {
        fprintf(stderr, "Failed: %s\n", message);
        exit(1);
    }
}

static void fixture(void) {
    dispatch_source_t watch = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, getppid(),
        DISPATCH_PROC_EXIT, dispatch_get_main_queue());
    dispatch_source_set_event_handler(watch, ^{ _exit(0); });
    dispatch_resume(watch);
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    for (int i = 0; i < N; i++) {
        NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(120 + i * 22, 150 + i * 14, 260, 160)
            styleMask:15 backing:NSBackingStoreBuffered defer:NO];
        w.title = [NSString stringWithFormat:@"hm-ring-%d", i];
        w.animationBehavior = NSWindowAnimationBehaviorNone;
        w.tabbingMode = NSWindowTabbingModeDisallowed;
        [w orderFrontRegardless];
    }
    signal(SIGUSR1, SIG_IGN);
    signal(SIGUSR2, SIG_IGN);
    dispatch_source_t hide = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR1, 0,
                                                   dispatch_get_main_queue());
    dispatch_source_t show = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR2, 0,
                                                   dispatch_get_main_queue());
    dispatch_source_set_event_handler(hide, ^{ [NSApp hide:nil]; });
    dispatch_source_set_event_handler(show, ^{ [NSApp unhideWithoutActivation]; });
    dispatch_resume(hide);
    dispatch_resume(show);
    [NSApp run];
}

static void cleanup(void) {
    if (child) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
    }
    for (int i = 0; i < N; i++) if (windows[i]) CFRelease(windows[i]);
}

static void pump(double seconds) {
    if (seconds > 0) CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false);
}

static void launch(char *program) {
    extern char **environ;
    char *args[] = {program, "fixture", NULL};
    require(!posix_spawn(&child, program, NULL, NULL, args, environ), "spawn");
    atexit(cleanup);
    AXUIElementRef app = AXUIElementCreateApplication(child);
    for (int i = 0; i < 100; i++) {
        CFArrayRef list = NULL;
        AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, (CFTypeRef *)&list);
        if (list && CFArrayGetCount(list) == N) {
            for (int j = 0; j < N; j++) {
                windows[j] = CFRetain(CFArrayGetValueAtIndex(list, j));
                require(!_AXUIElementGetWindow(windows[j], &ids[j]), "AX window ID");
            }
            CFRelease(list);
            break;
        }
        if (list) CFRelease(list);
        usleep(30000);
    }
    CFRelease(app);
    require(ids[N-1], "fixture windows");
    require(!hm_window_start() && !hm_border_start(), "start");
    hm_window_info info;
    for (int i = 0; i < 100 && !hm_window_info_get(ids[N-1], &info); i++) pump(.02);
    for (int j = 0; j < N; j++)
        require(hm_window_info_get(ids[j], &info) && info.pid == child, "window cache");
}

static void attach(int j) {
    hm_border_attach(ids[j], 3, 8, 0x3366ffff, 0x3366ffff, 45);
    [panels addObject:hm_test_panel(ids[j])];
}

static uint32_t verify_order(void) {
    CFArrayRef list = CGWindowListCreate(kCGWindowListOptionOnScreenOnly, 0);
    CFRange range = CFRangeMake(0, CFArrayGetCount(list));
    int pairs = 0;
    CFIndex first = range.length;
    uint32_t front = 0;
    for (int i = 0; i < N; i++) {
        NSWindow *w = hm_test_panel(ids[i]);
        require(w && w.visible && w.ignoresMouseEvents && !w.canBecomeKeyWindow, "visible panel");
        CFIndex target = CFArrayGetFirstIndexOfValue(list, range, (void *)(uintptr_t)ids[i]);
        CFIndex panel = CFArrayGetFirstIndexOfValue(list, range, (void *)(uintptr_t)w.windowNumber);
        if (target >= 0 && target < first) {
            first = target;
            front = ids[i];
        }
        if (target != panel + 1 || panel < 0)
            printf("order mismatch %u at %ld, panel %ld at %ld\n", ids[i], target, w.windowNumber, panel);
        else pairs++;
    }
    CFRelease(list);
    printf("order %d/%d, redraws %u\n", pairs, N, redraws);
    require(pairs == N, "stack");
    return front;
}

static void verify_frame(int i) {
    hm_window_info info;
    require(hm_window_info_get(ids[i], &info), "frame");
    NSWindow *w = hm_test_panel(ids[i]);
    CGRect rect = w.contentView.layer.sublayers.firstObject.presentationLayer.frame;
    require(CGPointEqualToPoint(rect.origin, CGPointZero), "ring stays fixed in its panel");
    double x = w.frame.origin.x + rect.origin.x + 3;
    double y = NSMaxY(NSScreen.screens.firstObject.frame) - w.frame.origin.y - CGRectGetMaxY(rect) + 3;
    if (x != info.x || y != info.y || rect.size.width != info.w + 6 || rect.size.height != info.h + 6) {
        printf("got %.1f %.1f %.1f %.1f expected %.1f %.1f %.1f %.1f\n",
            x, y, rect.size.width-6, rect.size.height-6, info.x, info.y, info.w, info.h);
        require(false, "ring position");
    }
}

static void animate(int hz, bool resize, bool direct) {
    hm_window_info info[N];
    for (int j = 0; j < N; j++) require(hm_window_info_get(ids[j], &info[j]), "animation seed");
    unsigned before = redraws;
    hm_border_animating(true);
    hm_test_time = hm_test_stack = hm_test_draws = 0;
    uint64_t start = hm_now_ns();
    for (int step = 0; step < hz; step++) {
        hm_frame frames[N];
        for (int i = 0; i < N; i++)
            frames[i] = (hm_frame){ids[i], 0, 110 + 18*i + step, 120 + 10*i + step,
                                   info[i].w + (resize ? step + 1 : 0), info[i].h + (resize ? step + 1 : 0)};
        if (direct) {
            uint64_t sent = hm_now_ns();
            for (int i = 0; i < N; i++) {
                hm_frame f = frames[i];
                hm_border_frame_applied(f.wid, f.x, f.y, f.w, f.h);
            }
            hm_test_time += hm_now_ns() - sent;
        } else {
            hm_set_frames(frames, N);
        }
        pump(fmax(.0001, (step + 1.) / hz - (hm_now_ns()-start) / 1e9));
    }
    require(!hm_test_stack, "no stacking scan during animation");
    hm_border_animating(false);
    printf("%s %d Hz, %llu updates, draw %.2f us/frame, stack %.2f us/frame, redraws %u\n",
        direct ? "callback" : "AX", hz, hm_test_draws, hm_test_time / (hz*1000.),
        hm_test_stack / (hz*1000.), redraws - before);
    if (direct && !resize) require(redraws == before, "no redraws on move");
    if (direct) {
        require(hm_test_draws == (uint64_t)hz * N, "all callbacks drained");
        for (int i = 0; i < N; i++)
            hm_border_frame_applied(ids[i], info[i].x, info[i].y, info[i].w, info[i].h);
    }
    pump(.25);
    require(hm_test_stack, "stacking checked after motion");
    for (int i = 0; i < N; i++) verify_frame(i);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 2) { fixture(); return 0; }
        needs_display();
        needs_permission();
        setbuf(stdout, NULL);
        panels = [[NSHashTable weakObjectsHashTable] retain];
        launch(argv[0]);
        for (int j = 0; j < N; j++) attach(j);
        pump(.20);
        // AX enumerates windows in a different order than WindowServer.
        uint32_t foremost = verify_order();
        for (int i = 0; i < N; i++) verify_frame(i);
        hm_window_info front;
        require(hm_window_info_get(foremost, &front), "front");
        require(hm_window_at(front.x + 60, front.y + 60) == foremost, "ignore border in hit test");
        hm_input_stop();
        unsigned before = redraws;
        hm_border_attach(ids[3], 3, 8, 0x00ff88ff, 0xff00ffff, 60);
        pump(.25);
        require(redraws == before+1, "one restyle");
        uint64_t settled = hm_test_stack;
        pump(.20);
        require(settled && hm_test_stack == settled, "no idle stack checks");
        int back = ids[N-1] == foremost ? N-2 : N-1;
        require(!AXUIElementPerformAction(windows[back], kAXRaiseAction), "raise");
        pump(.15);
        verify_order();
        CGPoint p = {260, 270};
        AXValueRef value = AXValueCreate(kAXValueCGPointType, &p);
        require(!AXUIElementSetAttributeValue(windows[0], kAXPositionAttribute, value), "manual drag");
        CFRelease(value);
        pump(.15);
        verify_frame(0);
        hm_window_info seed;
        require(hm_window_info_get(ids[0], &seed), "scroll seed");
        hm_border_frame_applied(ids[0], 40 - seed.w, seed.y, seed.w, seed.h);
        pump(.05);
        require(hm_test_panel(ids[0]).frame.origin.x == 40 - seed.w - 3, "partially visible column");
        hm_border_frame_applied(ids[0], 40 - seed.w, NSScreen.screens.firstObject.frame.size.height - 32, seed.w, seed.h);
        pump(.05);
        require(!hm_test_panel(ids[0]).visible, "no ring on parked corner");
        hm_border_frame_applied(ids[0], seed.x, seed.y, seed.w, seed.h);
        pump(.05);
        verify_frame(0);
        animate(60, false, true);
        animate(120, true, true);
        animate(60, false, false);
        animate(120, true, false);
        NSWindow *reused = hm_test_panel(ids[0]);
        for (int i = 0; i < 30; i++) {
            hm_border_detach(ids[0]);
            require(!hm_test_panel(ids[0]), "detach");
            require(!reused.visible, "detached panel is not visible");
            attach(0);
            require(hm_test_panel(ids[0]) == reused, "reuse the hidden panel");
            pump(.005);
        }
        verify_order();
        hm_minimize_window(ids[0], 1);
        for (int i = 0; i < 100 && hm_test_panel(ids[0]).visible; i++) pump(.02);
        require(!hm_test_panel(ids[0]).visible, "minimize");
        hm_minimize_window(ids[0], 0);
        for (int i = 0; i < 100 && !hm_test_panel(ids[0]).visible; i++) pump(.02);
        require(hm_test_panel(ids[0]).visible, "restore");
        require(!kill(child, SIGUSR1), "hide");
        pump(.45);
        for (int i = 0; i < N; i++) require(!hm_test_panel(ids[i]).visible, "hidden");
        require(!kill(child, SIGUSR2), "unhide");
        pump(.45);
        verify_order();
        hm_close_window(ids[0]);
        pump(.25);
        require(!hm_test_panel(ids[0]), "automatic destroy");
        hm_border_clear();
        for (int j = 0; j < N; j++) require(!hm_test_panel(ids[j]), "clear");
        attach(1);
        hm_border_stop();
        require(!hm_test_panel(ids[1]), "stop");
        hm_window_stop();
    }
    @autoreleasepool {
        pump(.10);
        printf("live panels after stop %lu\n", (unsigned long)panels.allObjects.count);
        require(!panels.allObjects.count, "all panels released");
        [panels release];
        printf("OK\n");
    }
    return 0;
}

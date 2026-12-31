// Needs: a display session.
// clang -O2 -Wall -Wextra -Werror -DHM_RING_TEST -Ishim shim/tests/ring_raise.m shim/hm_{border.m,stubs.c} -framework Cocoa -framework QuartzCore -o build/ring_raise
// The ring stays on top of a window that is raised, and follows one that is dragged.
// The window belongs to a child process that raises it on SIGUSR1 and moves it on SIGUSR2, as an app does.
#include "hm_internal.h"
#include "needs.h"
#import <Cocoa/Cocoa.h>
#include <dlfcn.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern NSWindow *hm_test_panel(uint32_t wid);
extern uint64_t hm_test_stack, hm_test_reorders;
extern bool hm_test_ignore_reports;
static pid_t child;
static uint32_t window;
static CGRect frame;

uint64_t hm_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
double hm_window_radius(uint32_t wid) { (void)wid; return 10; }
int32_t hm_window_info_get(uint32_t wid, hm_window_info *out) {
    if (wid != window) return 0;
    *out = (hm_window_info){.wid = wid, .x = frame.origin.x, .y = frame.origin.y,
                            .w = frame.size.width, .h = frame.size.height};
    return 1;
}

static void fixture(void) {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(80, 80, 160, 100)
        styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
    w.animationBehavior = NSWindowAnimationBehaviorNone;
    [w orderFrontRegardless];
    dispatch_source_t parent = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, getppid(),
        DISPATCH_PROC_EXIT, dispatch_get_main_queue());
    dispatch_source_set_event_handler(parent, ^{ _exit(0); });
    dispatch_resume(parent);
    signal(SIGUSR1, SIG_IGN);
    dispatch_source_t raise = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR1, 0,
                                                    dispatch_get_main_queue());
    dispatch_source_set_event_handler(raise, ^{ [w orderFrontRegardless]; });
    dispatch_resume(raise);
    signal(SIGUSR2, SIG_IGN);
    dispatch_source_t move = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR2, 0,
                                                   dispatch_get_main_queue());
    dispatch_source_set_event_handler(move, ^{ [w setFrameOrigin:NSMakePoint(w.frame.origin.x + 7, w.frame.origin.y)]; });
    dispatch_resume(move);
    [NSApp run];
}

static void cleanup(void) {
    if (child) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
    }
}

static void pump(double seconds) {
    uint64_t end = hm_now_ns() + (uint64_t)(seconds * NSEC_PER_SEC);
    while (hm_now_ns() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, .001, true);
}

static void require(bool ok, const char *message) {
    if (ok) return;
    fprintf(stderr, "Failed: %s\n", message);
    exit(1);
}

static bool find_window(void) {
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    for (NSDictionary *d in (NSArray *)list) {
        if ([d[(id)kCGWindowOwnerPID] intValue] != child) continue;
        window = [d[(id)kCGWindowNumber] unsignedIntValue];
        CGRectMakeWithDictionaryRepresentation((CFDictionaryRef)d[(id)kCGWindowBounds], &frame);
    }
    CFRelease(list);
    return window;
}

static bool ring_on_top(void) {
    CFArrayRef list = CGWindowListCreate(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    CFRange all = CFRangeMake(0, CFArrayGetCount(list));
    CFIndex w = CFArrayGetFirstIndexOfValue(list, all, (void *)(uintptr_t)window);
    CFIndex r = CFArrayGetFirstIndexOfValue(list, all, (void *)(uintptr_t)hm_test_panel(window).windowNumber);
    CFRelease(list);
    return w >= 0 && r >= 0 && r < w;
}

static bool wait_for_ring(bool on_top, double seconds) {
    uint64_t end = hm_now_ns() + (uint64_t)(seconds * NSEC_PER_SEC);
    while (ring_on_top() != on_top) {
        if (hm_now_ns() > end) return false;
        pump(.001);
    }
    return true;
}

static bool wait_for_x(double x) {
    uint64_t end = hm_now_ns() + NSEC_PER_SEC;
    while (hm_test_panel(window).frame.origin.x != x) {
        if (hm_now_ns() > end) return false;
        pump(.001);
    }
    return true;
}

// A display change makes the window server move windows without telling AppKit.
static void displace_ring(void) {
    int (*connection)(void) = dlsym(RTLD_DEFAULT, "SLSMainConnectionID");
    CGError (*move)(int, uint32_t, CGPoint *) = dlsym(RTLD_DEFAULT, "SLSMoveWindow");
    CGPoint corner = {400, 300};
    require(connection && move && !move(connection(), (uint32_t)hm_test_panel(window).windowNumber, &corner), "displace");
}

static bool ring_around_window(double seconds) {
    uint64_t end = hm_now_ns() + (uint64_t)(seconds * NSEC_PER_SEC);
    for (;;) {
        CGRect ring = {0}, target = {0};
        CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
        for (NSDictionary *d in (NSArray *)list) {
            uint32_t wid = [d[(id)kCGWindowNumber] unsignedIntValue];
            CFDictionaryRef bounds = (CFDictionaryRef)d[(id)kCGWindowBounds];
            if (wid == window) CGRectMakeWithDictionaryRepresentation(bounds, &target);
            if (wid == hm_test_panel(window).windowNumber) CGRectMakeWithDictionaryRepresentation(bounds, &ring);
        }
        CFRelease(list);
        if (CGRectEqualToRect(ring, CGRectInset(target, -2, -2))) return true;
        if (hm_now_ns() > end) return false;
        pump(.005);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 2) { fixture(); return 0; }
        needs_display();
        extern char **environ;
        char *args[] = {argv[0], "fixture", NULL};
        require(!posix_spawn(&child, argv[0], NULL, NULL, args, environ), "spawn");
        atexit(cleanup);
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        for (int i = 0; i < 200 && !find_window(); i++) pump(.02);
        require(window, "fixture window");
        require(!hm_border_start(), "start");
        hm_border_attach(window, 2, -1, 0x33ccffff, 0x33ccffff, 0);
        pump(.2);
        require(wait_for_ring(true, 1), "ring starts above its window");

        // An animation stops the stack scan, so only the raise handling can help here.
        hm_border_animating(true);
        hm_test_stack = hm_test_reorders = 0;
        enum { RAISES = 20 };
        double worst = 0;
        for (uint64_t i = 1; i <= RAISES; i++) {
            uint64_t start = hm_now_ns();
            kill(child, SIGUSR1);
            while (hm_test_reorders < i && hm_now_ns() - start < NSEC_PER_SEC) pump(.001);
            require(hm_test_reorders >= i, "the window server reports the raise");
            require(wait_for_ring(true, 1), "ring returns after a raise by the app");
            worst = fmax(worst, (hm_now_ns() - start) / 1e6);
            pump(.03);
        }
        require(hm_test_reorders == RAISES, "moving the ring back reports nothing");
        printf("%d raises, slowest recovery %.1f ms\n", RAISES, worst);

        // A drag by the user. Accessibility says nothing here.
        worst = 0;
        double x = frame.origin.x;
        for (int i = 0; i < RAISES; i++) {
            uint64_t start = hm_now_ns();
            kill(child, SIGUSR2);
            require(wait_for_x((x += 7) - 2), "ring follows a drag");
            worst = fmax(worst, (hm_now_ns() - start) / 1e6);
        }
        printf("%d drag steps, slowest %.1f ms\n", RAISES, worst);

        // landfall writes ahead of the window. The report of the old place must not win.
        hm_border_frame_applied(window, x + 50, frame.origin.y, frame.size.width, frame.size.height);
        kill(child, SIGUSR2);
        x += 7;
        pump(.05);
        require(hm_test_panel(window).frame.origin.x == x - 7 + 50 - 2, "a write leads the reports");
        require(wait_for_x(x - 2), "the ring ends where the window is");

        // Without the report, a raise that landfall asked for still brings the ring along.
        hm_test_ignore_reports = true;
        kill(child, SIGUSR1);
        require(wait_for_ring(false, 1), "a raise covers the ring");
        hm_border_raised(window);
        require(wait_for_ring(true, 1), "ring returns after a raise by landfall");
        require(!hm_test_stack, "no stack scan during the animation");
        hm_test_ignore_reports = false;
        hm_border_animating(false);
        pump(.3);
        require(ring_around_window(1), "ring settles");
        displace_ring();
        require(!ring_around_window(0), "the ring is displaced");
        hm_border_displays_changed();
        require(ring_around_window(1), "a display change puts the ring back");
        displace_ring();
        hm_border_stack_dirty();
        require(ring_around_window(1), "the idle check puts the ring back");
        hm_border_stop();
        puts("OK");
    }
    return 0;
}

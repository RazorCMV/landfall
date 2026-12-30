// clang -O2 -Wall -Wextra -Werror -DHM_RING_TEST -Ishim shim/tests/ring_raise.m shim/hm_border.m -framework Cocoa -framework QuartzCore -o build/ring_raise
// A raise during an animation must not leave the ring below its window until motion stops.
// Uses only windows of this process.
#include "hm_internal.h"
#import <Cocoa/Cocoa.h>

extern NSWindow *hm_test_panel(uint32_t wid);
extern uint64_t hm_test_stack;
static NSWindow *window;

uint64_t hm_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
double hm_window_radius(uint32_t wid) { (void)wid; return 10; }
int32_t hm_window_info_get(uint32_t wid, hm_window_info *out) {
    if (wid != window.windowNumber) return 0;
    NSRect r = window.frame;
    *out = (hm_window_info){.wid = wid, .x = r.origin.x, .w = r.size.width, .h = r.size.height,
                            .y = NSMaxY(NSScreen.screens[0].frame) - NSMaxY(r)};
    return 1;
}

static void pump(double seconds) {
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:seconds];
    while (end.timeIntervalSinceNow > 0) CFRunLoopRunInMode(kCFRunLoopDefaultMode, .002, false);
}

static bool ring_on_top(uint32_t wid) {
    CFArrayRef list = CGWindowListCreate(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    CFRange all = CFRangeMake(0, CFArrayGetCount(list));
    CFIndex w = CFArrayGetFirstIndexOfValue(list, all, (void *)(uintptr_t)wid);
    CFIndex r = CFArrayGetFirstIndexOfValue(list, all, (void *)(uintptr_t)hm_test_panel(wid).windowNumber);
    CFRelease(list);
    return w >= 0 && r >= 0 && r < w;
}

static void require(bool ok, const char *message) {
    if (ok) return;
    fprintf(stderr, "Failed: %s\n", message);
    exit(1);
}

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        window = [[NSWindow alloc] initWithContentRect:NSMakeRect(80, 80, 160, 100)
            styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
        window.animationBehavior = NSWindowAnimationBehaviorNone;
        [window orderFrontRegardless];
        uint32_t wid = (uint32_t)window.windowNumber;
        require(!hm_border_start(), "start");
        hm_border_attach(wid, 2, -1, 0x33ccffff, 0x33ccffff, 0);
        pump(.2);
        require(ring_on_top(wid), "ring starts above its window");

        hm_border_animating(true);
        hm_test_stack = 0;
        for (int i = 0; i < 20; i++) {
            [window orderFrontRegardless];
            pump(.005);
            require(!ring_on_top(wid), "a raise covers the ring");
            hm_border_raised(wid);
            // Usually one or two display frames. Leave room for a busy machine.
            for (int n = 0; n < 100 && !ring_on_top(wid); n++) pump(.002);
            require(ring_on_top(wid), "ring returns during the animation");
        }
        require(!hm_test_stack, "no stack scan during the animation");
        hm_border_stop();
        puts("OK");
    }
    return 0;
}

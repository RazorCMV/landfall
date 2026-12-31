// Needs: a display session and Accessibility permission.
// clang -O2 -Wall -Wextra -Werror -DHM_MOUSE_TEST shim/tests/mouse.m shim/hm_input.c shim/hm_border.m shim/hm_stubs.c -framework QuartzCore -framework Cocoa -framework CoreGraphics -o build/mouse
#include "../hm_internal.h"
#include "needs.h"
#import <Cocoa/Cocoa.h>
#include <assert.h>
#include <time.h>

enum { MARK = 0x484d4d53 };
extern void hm_test_tap_timeout(void);
extern void hm_test_move(CGEventRef event);
static unsigned moves, leaked, events[2][3], passed, native_ups;
static CGPoint release_point;
static uint32_t target[2];

void hm_post(const hm_event *ev) {
    uint64_t at = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    assert(ev->t_ns <= at && at - ev->t_ns < 500000000);
    if (ev->kind == HM_EV_MOUSE_MOVED) {
        moves++;
        return;
    }
    assert(ev->a <= 1 && ev->kind >= HM_EV_MOUSE_DOWN && ev->kind <= HM_EV_MOUSE_UP);
    if (ev->kind == HM_EV_MOUSE_UP) {
        assert(ev->b <= 1);
        if (!ev->b) {
            assert(!ev->a);
            release_point = CGPointMake(ev->x, ev->y);
            native_ups++;
            return;
        }
    }
    events[ev->a][ev->kind - HM_EV_MOUSE_DOWN]++;
    if (ev->kind == HM_EV_MOUSE_DOWN) {
        assert(ev->b == 15);
        target[ev->a] = ev->wid;
    }
}

void hm_post_coalesced(const hm_event *ev) {
    assert(ev->kind == HM_EV_MOUSE_MOVED || ev->kind == HM_EV_MOUSE_DRAG);
    hm_post(ev);
}

static void pump(double seconds) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false);
}

static CGEventRef guard(CGEventTapProxy proxy, CGEventType type, CGEventRef e, void *info) {
    (void)proxy;
    (void)info;
    if (!e || CGEventGetIntegerValueField(e, kCGEventSourceUserData) != MARK) return e;
    if (type != kCGEventMouseMoved) {
        if (CGEventGetFlags(e) & kCGEventFlagMaskCommand) leaked++;
        else passed++;
    }
    return NULL;
}

static void send_mouse(CGEventType type, CGPoint p, CGMouseButton button, CGEventFlags flags) {
    CGEventRef e = CGEventCreateMouseEvent(NULL, type, p, button);
    CGEventSetFlags(e, flags);
    CGEventSetIntegerValueField(e, kCGEventSourceUserData, MARK);
    CGEventPost(kCGSessionEventTap, e);
    CFRelease(e);
}

static void mouse(CGEventType type, CGPoint p, CGMouseButton button) {
    send_mouse(type, p, button, kCGEventFlagMaskShift | kCGEventFlagMaskCommand |
                                kCGEventFlagMaskAlternate | kCGEventFlagMaskControl);
}

static CGPoint cursor(void) {
    CGEventRef e = CGEventCreate(NULL);
    CGPoint p = CGEventGetLocation(e);
    CFRelease(e);
    return p;
}

static void warp_and_move(CGPoint point) {
    CGPoint original = cursor();
    CGPoint next = CGPointMake(point.x + 5, point.y);
    CGEventRef old = CGEventCreateMouseEvent(NULL, kCGEventMouseMoved, next, kCGMouseButtonLeft);
    CGEventSetTimestamp(old, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    // Deliver the burst synchronously so the second move waits on the timer.
    unsigned before = moves;
    hm_test_move(old);
    hm_test_move(old);
    unsigned burst = moves;
    hm_warp_cursor(point.x, point.y);
    pump(.04);
    unsigned after_timer = moves;
    hm_test_move(old); // A pre-warp event still queued at the tap.
    CFRelease(old);
    pump(.04);
    unsigned after_late = moves;
    hm_warp_cursor(point.x, point.y);
    // The warp itself runs on a queue of its own.
    pump(.02);
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    CGEventRef e = CGEventCreateMouseEvent(NULL, kCGEventMouseMoved, next, kCGMouseButtonLeft);
    CGEventSetFlags(e, 0);
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
    CGPoint last;
    do {
        pump(.001);
        last = cursor();
    } while ((!CGPointEqualToPoint(last, next) || moves == after_late) &&
             clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-start < 100000000);
    double ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e6;
    if (CGPointEqualToPoint(last, next) || CGPointEqualToPoint(last, point))
        hm_warp_cursor(original.x, original.y);
    fprintf(stderr, "Warp to synthetic movement %.2f ms\n", ms);
    fprintf(stderr, "Moves before burst %u, burst %u, timer %u, late %u\n",
            before, burst, after_timer, after_late);
    assert(burst == before + 1 && after_timer == burst && after_late == burst);
    assert(moves > after_late && CGPointEqualToPoint(last, next) && ms < 100);
}

int main(void) {
    needs_display();
    needs_permission();
    @autoreleasepool {
        [NSApplication sharedApplication];
        NSPanel *panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(100, 100, 160, 120)
            styleMask:NSWindowStyleMaskNonactivatingPanel backing:NSBackingStoreBuffered defer:NO];
        panel.releasedWhenClosed = NO;
        panel.level = NSNormalWindowLevel;
        panel.hidesOnDeactivate = NO;
        [panel orderFrontRegardless];
        assert(!hm_border_start());
        hm_border_set(100, CGDisplayBounds(CGMainDisplayID()).size.height - 220,
                      160, 120, 3, 8, 0x00ff44ff, 0x3399ffff, 45);
        pump(.05);
        uint32_t wid = (uint32_t)panel.windowNumber;
        CGPoint point = CGPointMake(180, CGDisplayBounds(CGMainDisplayID()).size.height - 160);
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        assert(hm_window_at(point.x, point.y) == wid);
        printf("Cold hit test %.2f us\n", (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1000.);
        start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (int i = 0; i < 1000; i++) assert(hm_window_at(point.x, point.y) == wid);
        printf("Cached hit test mean %.2f ns\n", (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1000.);
        assert(!hm_input_start());
        hm_mouse_follow(1);
        pump(.06);
        start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        assert(hm_window_at(point.x, point.y) == wid);
        printf("Refresh hit test %.2f us\n", (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1000.);
        CGEventMask mask = CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventRightMouseDown) |
            CGEventMaskBit(kCGEventLeftMouseDragged) | CGEventMaskBit(kCGEventRightMouseDragged) |
            CGEventMaskBit(kCGEventLeftMouseUp) | CGEventMaskBit(kCGEventRightMouseUp) |
            CGEventMaskBit(kCGEventMouseMoved);
        CFMachPortRef tap = CGEventTapCreate(kCGAnnotatedSessionEventTap, kCGTailAppendEventTap,
            kCGEventTapOptionDefault, mask, guard, NULL);
        assert(tap);
        CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(NULL, tap, 0);
        CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
        warp_and_move(point);
        hm_mouse_binds(1u << 15, 1u << 15);
        for (int i = 0; i < 8; i++) mouse(kCGEventMouseMoved, point, kCGMouseButtonLeft);
        mouse(kCGEventLeftMouseDown, point, kCGMouseButtonLeft);
        mouse(kCGEventLeftMouseDragged, point, kCGMouseButtonLeft);
        mouse(kCGEventLeftMouseUp, point, kCGMouseButtonLeft);
        mouse(kCGEventRightMouseDown, point, kCGMouseButtonRight);
        mouse(kCGEventRightMouseDragged, point, kCGMouseButtonRight);
        mouse(kCGEventRightMouseUp, point, kCGMouseButtonRight);
        send_mouse(kCGEventLeftMouseDown, point, kCGMouseButtonLeft, 0);
        send_mouse(kCGEventLeftMouseDragged, point, kCGMouseButtonLeft, 0);
        send_mouse(kCGEventLeftMouseUp, point, kCGMouseButtonLeft, 0);
        send_mouse(kCGEventRightMouseDown, point, kCGMouseButtonRight, 0);
        send_mouse(kCGEventRightMouseDragged, point, kCGMouseButtonRight, 0);
        send_mouse(kCGEventRightMouseUp, point, kCGMouseButtonRight, 0);
        pump(.08);
        assert(passed == 6 && native_ups == 1 && CGPointEqualToPoint(release_point, point));
        mouse(kCGEventLeftMouseDown, point, kCGMouseButtonLeft);
        mouse(kCGEventRightMouseDown, point, kCGMouseButtonRight);
        pump(.03);
        hm_test_tap_timeout();
        hm_test_tap_timeout();
        assert(events[0][2] == 2 && events[1][2] == 2);
        send_mouse(kCGEventLeftMouseUp, point, kCGMouseButtonLeft, 0);
        send_mouse(kCGEventRightMouseUp, point, kCGMouseButtonRight, 0);
        pump(.03);
        [panel setFrameOrigin:NSMakePoint(320, 100)];
        pump(.03);
        hm_window_at(point.x + 220, point.y);
        pump(.08);
        assert(hm_window_at(point.x + 220, point.y) == wid);
        assert(hm_window_at(point.x, point.y) != wid);
        hm_mouse_follow(0);
        unsigned before = moves;
        mouse(kCGEventMouseMoved, point, kCGMouseButtonLeft);
        pump(.04);
        CFMachPortInvalidate(tap);
        CFRelease(source);
        CFRelease(tap);
        hm_input_stop();
        hm_border_stop();
        [panel close];
        [panel release];
        fprintf(stderr, "Mouse moves %u, leaked %u, window %u, left %u, right %u\n",
            moves, leaked, wid, target[0], target[1]);
        assert(moves && moves == before && !leaked);
        assert(passed == 8 && native_ups == 2);
        for (int button = 0; button < 2; button++) {
            assert(target[button] == wid);
            assert(events[button][0] == 2 && events[button][1] == 1 && events[button][2] == 2);
        }
    }
    return 0;
}

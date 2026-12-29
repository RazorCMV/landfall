// clang -O2 -Wall -Wextra -Werror shim/tests/mouse.m shim/hm_input.c shim/hm_border.m shim/hm_stubs.c -framework QuartzCore -framework Cocoa -framework CoreGraphics -o build/mouse
#include "../hm_internal.h"
#import <Cocoa/Cocoa.h>
#include <assert.h>
#include <time.h>

enum { MARK = 0x484d4d53 };
static unsigned moves, leaked, events[2][3], passed, native_ups;
static CGPoint release_point;
static uint32_t target[2];

void hm_post(const hm_event *ev) {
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

int main(void) {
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
        hm_mouse_mod(15);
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
        assert(passed == 6 && native_ups == 1 && CGPointEqualToPoint(release_point, point));
        for (int button = 0; button < 2; button++) {
            assert(target[button] == wid);
            for (int i = 0; i < 3; i++) assert(events[button][i] == 1);
        }
    }
    return 0;
}

// Needs: a display session.
// clang -O2 -Wall -Wextra -Werror -DHM_BORDER_TEST shim/tests/overlay.m shim/hm_border.m shim/hm_stubs.c -framework Cocoa -framework QuartzCore -o build/overlay
#include "../hm_internal.h"
#include "needs.h"
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <assert.h>
#include <time.h>

static unsigned redraws;
void hm_test_redraw(void) { redraws++; }

static uint64_t ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void pump(double seconds) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false);
}

static CGRect on_screen(NSWindow *window) {
    NSArray *list = (NSArray *)CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly,
                                                           kCGNullWindowID);
    CGRect rect = CGRectZero;
    for (NSDictionary *info in list) {
        NSNumber *number = info[(id)kCGWindowNumber];
        if (number.integerValue != window.windowNumber) continue;
        assert([info[(id)kCGWindowLayer] intValue] > 0);
        assert(CGRectMakeWithDictionaryRepresentation((CFDictionaryRef)info[(id)kCGWindowBounds], &rect));
    }
    [list release];
    return rect;
}

static CGRect ring_frame(NSWindow *panel) {
    CGRect bounds = on_screen(panel);
    CALayer *layer = panel.contentView.layer.sublayers.firstObject;
    CGRect frame = layer.presentationLayer.frame;
    return CGRectMake(bounds.origin.x + frame.origin.x, CGRectGetMaxY(bounds) - CGRectGetMaxY(frame),
                      frame.size.width, frame.size.height);
}

static void pixels(CALayer *layer) {
    uint8_t bytes[208 * 108 * 4] = {0};
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef c = CGBitmapContextCreate(bytes, 208, 108, 8, 208 * 4, space, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    [layer renderInContext:c];
    CGContextRelease(c);
    CGColorSpaceRelease(space);
    uint8_t *row = bytes + 54 * 208 * 4;
    assert(row[4] > 220 && row[7] == 255 && row[4 * 205 + 2] > 220);
    assert(!row[4 * 104 + 3] && !bytes[3]);
}

int main(void) {
    needs_display();
    @autoreleasepool {
        assert(!hm_border_start());
        hm_border_set(100, 100, 200, 100, 4, 12, 0xff0000ff, 0x0000ffff, 0);
        pump(.08);
        NSWindow *panel = nil;
        for (NSWindow *w in NSApp.windows)
            if ([w isKindOfClass:NSClassFromString(@"HMBorderPanel")]) panel = w;
        assert(panel && panel.visible && panel.ignoresMouseEvents && !panel.canBecomeKeyWindow);
        assert(CGRectEqualToRect(ring_frame(panel), CGRectMake(96, 96, 208, 108)));
        pixels(panel.contentView.layer.sublayers.firstObject);
        uint64_t start = ns(), elapsed = 0;
        for (int i = 1; i <= 60; i++) {
            uint64_t now = ns();
            hm_border_set(100 + i, 100 + i, 200, 100, 4, 12, 0xff0000ff, 0x0000ffff, 0);
            elapsed += ns() - now;
            double wait = i / 60. - (ns() - start) / 1e9;
            if (wait > 0) pump(wait);
        }
        assert(redraws == 1);
        assert(CGRectEqualToRect(ring_frame(panel), CGRectMake(156, 156, 208, 108)));
        printf("60 moves / %.3f s, mean %.2f us, redraws during moves %d\n",
            (ns() - start) / 1e9, elapsed / 60000., redraws - 1);
        hm_border_set(160, 160, 220, 130, 4, 12, 0xff0000ff, 0x0000ffff, 45);
        pump(.04);
        assert(redraws == 2 && CGRectEqualToRect(ring_frame(panel), CGRectMake(156, 156, 228, 138)));
        start = ns();
        elapsed = 0;
        for (int i = 1; i <= 120; i++) {
            uint64_t now = ns();
            hm_border_set(160, 160, 220 + i, 130 + i, 4, 12, 0xff0000ff, 0x0000ffff, 45);
            elapsed += ns() - now;
            double wait = i / 120. - (ns() - start) / 1e9;
            if (wait > 0) pump(wait);
        }
        printf("120 resizes / %.3f s, mean %.2f us\n", (ns() - start) / 1e9, elapsed / 120000.);
        assert(redraws == 122 && CGRectEqualToRect(ring_frame(panel), CGRectMake(156, 156, 348, 258)));
        hm_border_set(0, 0, 0, 0, 0, 0, 0, 0, 0);
        pump(.04);
        assert(!panel.visible && CGRectIsEmpty(on_screen(panel)));
        hm_border_stop();
    }
    return 0;
}

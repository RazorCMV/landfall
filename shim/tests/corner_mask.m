// Needs: nothing.
// clang -O2 shim/tests/corner_mask.m shim/hm_stubs.c -framework Cocoa -framework QuartzCore -o build/corner_mask
// Render offscreen so this check never orders a panel on the desktop.
#import "../hm_border.m"
#include <assert.h>

static void check(CALayer *mask, double native, double setting, double want) {
    border_style style = {.width = 2, .radius = ring_radius(native, setting, CGSizeMake(96, 96))};
    shape_mask(mask, CGRectMake(0, 0, 100, 100), style, 2);
    assert(mask.cornerRadius == want);
    uint8_t alpha[200 * 200] = {0};
    CGContextRef ctx = CGBitmapContextCreate(alpha, 200, 200, 8, 200, NULL, (CGBitmapInfo)kCGImageAlphaOnly);
    assert(ctx);
    CGContextScaleCTM(ctx, 2, 2);
    [mask renderInContext:ctx];
    CGContextRelease(ctx);
    assert(alpha[0] == (want ? 0 : 255));
    assert(alpha[100] == 255 && alpha[4 * 200 + 100] == 0);
}

int main(void) {
    @autoreleasepool {
        ring moving = {.wid = 1, .style.radius = -1, .native_radius = 12};
        rings = &moving;
        scheduled = true; // Keep this test independent of the desktop run loop.
        hm_border_frame_applied(1, 55, 10, 400, 300);
        hm_border_radius_changed(1, 0);
        assert(moving.native_radius == 0 && moving.pending.origin.x == 55);
        moving.dirty = false;
        moving.frame = moving.pending;
        hm_border_radius_changed(1, 16);
        assert(moving.dirty && moving.native_radius == 16 && moving.pending.origin.x == 55);
        rings = NULL;
        CALayer *mask = [CALayer layer];
        mask.borderColor = NSColor.whiteColor.CGColor;
        check(mask, 16, -1, 18);
        check(mask, 0, -1, 0);
        check(mask, -1, -1, 12);
        check(mask, 1, 0, 0);
        check(mask, 2, 14.5, 16.5);
        assert(ring_radius(16, -1, CGSizeMake(20, 200)) == 10);
    }
}

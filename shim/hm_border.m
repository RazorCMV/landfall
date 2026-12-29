#include "hm_internal.h"
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>

@interface HMBorderPanel : NSPanel
@end

@implementation HMBorderPanel
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

typedef struct {
    double width, radius, angle, scale;
    uint32_t a, b;
} border_style;

static HMBorderPanel *panel;
static CAGradientLayer *gradient;
static CALayer *ring_mask;
static NSRect previous;
static border_style style;
static BOOL visible;

int32_t hm_border_start(void) {
    if (panel) return 0;
    @autoreleasepool {
        [NSApplication sharedApplication];
        panel = [[HMBorderPanel alloc] initWithContentRect:NSMakeRect(0, 0, 1, 1)
            styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
            backing:NSBackingStoreBuffered defer:NO];
        if (!panel) return -1;
        panel.releasedWhenClosed = NO;
        panel.opaque = NO;
        panel.backgroundColor = NSColor.clearColor;
        panel.hasShadow = NO;
        panel.ignoresMouseEvents = YES;
        panel.hidesOnDeactivate = NO;
        panel.excludedFromWindowsMenu = YES;
        panel.animationBehavior = NSWindowAnimationBehaviorNone;
        panel.level = NSFloatingWindowLevel;
        panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
            NSWindowCollectionBehaviorTransient | NSWindowCollectionBehaviorIgnoresCycle |
            NSWindowCollectionBehaviorFullScreenAuxiliary;

        // A transparent center and a solid layer border form the GPU mask.
        // Resizing changes layer geometry without creating a new path or bitmap.
        gradient = [CAGradientLayer layer];
        ring_mask = [CALayer layer];
        ring_mask.borderColor = NSColor.whiteColor.CGColor;
        gradient.mask = ring_mask;
        panel.contentView.layer = gradient;
        panel.contentView.wantsLayer = YES;
    }
    return 0;
}

static id color(uint32_t rgba) {
    return (id)[NSColor colorWithSRGBRed:(rgba >> 24) / 255.0
        green:((rgba >> 16) & 255) / 255.0 blue:((rgba >> 8) & 255) / 255.0
        alpha:(rgba & 255) / 255.0].CGColor;
}

static void update_ring(NSSize size, border_style next) {
#ifdef HM_BORDER_TEST
    extern void hm_test_redraw(void);
    hm_test_redraw();
#endif
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    gradient.frame = (CGRect){CGPointZero, size};
    ring_mask.frame = gradient.bounds;
    ring_mask.borderWidth = next.width;
    ring_mask.cornerRadius = next.radius + next.width;
    ring_mask.contentsScale = gradient.contentsScale = next.scale;
    if (!style.width || style.a != next.a || style.b != next.b)
        gradient.colors = @[color(next.a), color(next.b)];

    // Project all four corners onto the gradient axis in display points.
    double rad = next.angle * M_PI / 180;
    double x = cos(rad), y = sin(rad);
    double extent = (fabs(x) * size.width + fabs(y) * size.height) / 2;
    double dx = x * extent / size.width, dy = y * extent / size.height;
    gradient.startPoint = CGPointMake(.5 - dx, .5 - dy);
    gradient.endPoint = CGPointMake(.5 + dx, .5 + dy);
    [CATransaction commit];
    style = next;
}

void hm_border_set(double x, double y, double w, double h, double width, double radius,
                   uint32_t a, uint32_t b, double angle) {
    if (!panel) return;
    @autoreleasepool {
        if (w <= 0 || h <= 0 || width <= 0) {
            if (visible) [panel orderOut:nil];
            visible = NO;
            return;
        }
        double top = CGDisplayBounds(CGMainDisplayID()).size.height;
        NSRect rect = NSMakeRect(x - width, top - y - h - width, w + width * 2, h + width * 2);
        BOOL resized = !NSEqualSizes(rect.size, previous.size);
        if (resized) [panel setFrame:rect display:NO];
        else if (!NSEqualPoints(rect.origin, previous.origin)) [panel setFrameOrigin:rect.origin];
        previous = rect;

        double scale = panel.backingScaleFactor;
        radius = fmax(0, fmin(radius, fmin(w, h) / 2));
        if (resized || width != style.width || radius != style.radius || a != style.a ||
            b != style.b || angle != style.angle || scale != style.scale)
            update_ring(rect.size, (border_style){width, radius, angle, scale, a, b});
        if (!visible) {
            [panel orderFrontRegardless];
            visible = YES;
        }
    }
}

void hm_border_stop(void) {
    @autoreleasepool {
        [panel close];
        [panel release];
        panel = nil;
        gradient = nil;
        ring_mask = nil;
        previous = NSZeroRect;
        style = (border_style){0};
        visible = NO;
    }
}

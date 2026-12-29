#include "hm_internal.h"
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <os/lock.h>
#include <dlfcn.h>

typedef struct {
    double width, radius, angle;
    uint32_t a, b;
} border_style;

@interface HMBorderPanel : NSPanel {
@public
    CAGradientLayer *gradient;
    CGRect canvas;
    border_style style;
    CGFloat scale;
    uint32_t target;
}
@end

@implementation HMBorderPanel
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

typedef struct ring {
    struct ring *next;
    uint32_t wid;
    CGRect pending, frame;
    bool dirty, hidden;
    border_style style;
    HMBorderPanel *panel;
} ring;

// Only the main thread edits the list. AX queues write a single pending
// rectangle under this lock, never calling AppKit or waiting for a draw.
static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static ring *rings;
static CFRunLoopSourceRef updates;
static CFRunLoopTimerRef stack_timer;
static bool scheduled;
static HMBorderPanel *legacy;
static NSArray<NSScreen *> *screens;
static id screen_observer;

static ring *find_ring(uint32_t wid) {
    for (ring *r = rings; r; r = r->next)
        if (r->wid == wid) return r;
    return NULL;
}

#ifdef HM_RING_TEST
NSWindow *hm_test_panel(uint32_t wid) {
    ring *r = find_ring(wid);
    return r ? r->panel : nil;
}
uint64_t hm_test_time, hm_test_stack;
#endif

static HMBorderPanel *new_panel(uint32_t wid) {
    HMBorderPanel *panel = [[HMBorderPanel alloc] initWithContentRect:NSMakeRect(0, 0, 1, 1)
        styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
        backing:NSBackingStoreBuffered defer:NO];
    if (!panel) return nil;
    panel->target = wid;
    panel.releasedWhenClosed = NO;
    panel.opaque = NO;
    panel.backgroundColor = NSColor.clearColor;
    panel.hasShadow = NO;
    panel.ignoresMouseEvents = YES;
    panel.hidesOnDeactivate = NO;
    panel.excludedFromWindowsMenu = YES;
    panel.animationBehavior = NSWindowAnimationBehaviorNone;
    panel.sharingType = NSWindowSharingNone;
    panel.accessibilityElement = NO;
    panel.level = wid ? NSNormalWindowLevel : NSFloatingWindowLevel;
    panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
        NSWindowCollectionBehaviorTransient | NSWindowCollectionBehaviorIgnoresCycle |
        NSWindowCollectionBehaviorFullScreenAuxiliary;

    // The transparent center and solid layer border form the GPU mask.
    // Resizing changes layer geometry without creating a new path or bitmap.
    panel->gradient = [CAGradientLayer layer];
    CALayer *mask = [CALayer layer];
    mask.borderColor = NSColor.whiteColor.CGColor;
    panel->gradient.mask = mask;
    panel.contentView.layer = [CALayer layer];
    [panel.contentView.layer addSublayer:panel->gradient];
    panel.contentView.wantsLayer = YES;
    return panel;
}

static id color(uint32_t rgba) {
    return (id)[NSColor colorWithSRGBRed:(rgba >> 24) / 255.0
        green:((rgba >> 16) & 255) / 255.0 blue:((rgba >> 8) & 255) / 255.0
        alpha:(rgba & 255) / 255.0].CGColor;
}

static void update_ring(HMBorderPanel *panel, NSSize size, border_style next, CGFloat scale) {
#ifdef HM_BORDER_TEST
    extern void hm_test_redraw(void);
    hm_test_redraw();
#endif
    CAGradientLayer *gradient = panel->gradient;
    CALayer *mask = gradient.mask;
    mask.frame = gradient.bounds;
    mask.borderWidth = next.width;
    mask.cornerRadius = next.radius + next.width;
    mask.contentsScale = gradient.contentsScale = scale;
    border_style old = panel->style;
    if (!old.width || old.a != next.a || old.b != next.b)
        gradient.colors = @[color(next.a), color(next.b)];

    // Project all four corners onto the gradient axis in display points.
    double rad = next.angle * M_PI / 180;
    double x = cos(rad), y = sin(rad);
    double extent = (fabs(x) * size.width + fabs(y) * size.height) / 2;
    double dx = x * extent / size.width, dy = y * extent / size.height;
    gradient.startPoint = CGPointMake(.5 - dx, .5 - dy);
    gradient.endPoint = CGPointMake(.5 + dx, .5 + dy);
    panel->style = next;
    panel->scale = scale;
}

static bool same_style(border_style a, border_style b) {
    return a.width == b.width && a.radius == b.radius && a.angle == b.angle && a.a == b.a && a.b == b.b;
}

static void draw(HMBorderPanel *panel, CGRect frame, border_style style) {
    // Keep the host stationary and move only the ring in the compositor.
    double top = NSMaxY(screens.firstObject.frame);
    NSRect rect = NSInsetRect(frame, -style.width, -style.width);
    rect.origin.y = top - NSMaxY(rect);
    NSRect bounds = NSZeroRect;
    if (!NSIsEmptyRect(frame) && style.width > 0) {
        for (NSScreen *screen in screens)
            if (NSIntersectsRect(screen.frame, rect)) bounds = NSUnionRect(bounds, screen.frame);
    }
    if (NSIsEmptyRect(bounds)) {
        if (panel.visible) [panel orderOut:nil];
        return;
    }
    if (!NSEqualRects(panel->canvas, bounds)) {
        panel->canvas = bounds;
        [panel setFrame:bounds display:NO];
    }
    rect.origin.x -= bounds.origin.x;
    rect.origin.y -= bounds.origin.y;
    double scale = panel.backingScaleFactor;
    style.radius = fmax(0, fmin(style.radius, fmin(frame.size.width, frame.size.height) / 2));
    BOOL resize = !CGSizeEqualToSize(rect.size, panel->gradient.bounds.size);
    panel->gradient.frame = rect;
    if (resize || !same_style(style, panel->style) || scale != panel->scale)
        update_ring(panel, rect.size, style, scale);
    if (!panel.visible) {
        if (panel->target) [panel orderWindow:NSWindowAbove relativeTo:panel->target];
        else [panel orderFrontRegardless];
    }
}

static void apply_pending(void *unused) {
    (void)unused;
#ifdef HM_RING_TEST
    uint64_t start = hm_now_ns();
#endif
    @autoreleasepool {
        os_unfair_lock_lock(&lock);
        scheduled = false;
        os_unfair_lock_unlock(&lock);
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        for (ring *r = rings; r; r = r->next) {
            os_unfair_lock_lock(&lock);
            bool dirty = r->dirty;
            if (dirty) {
                r->dirty = false;
                r->frame = r->pending;
            }
            os_unfair_lock_unlock(&lock);
            if (dirty && !r->hidden) draw(r->panel, r->frame, r->style);
        }
        [CATransaction commit];
    }
#ifdef HM_RING_TEST
    hm_test_time += hm_now_ns() - start;
#endif
}

static void schedule(ring *r, CGRect frame) {
    r->pending = frame;
    r->dirty = true;
    if (!scheduled) {
        scheduled = true;
        CFRunLoopSourceSignal(updates);
        CFRunLoopWakeUp(CFRunLoopGetMain());
    }
}

void hm_border_frame_applied(uint32_t wid, double x, double y, double w, double h) {
    os_unfair_lock_lock(&lock);
    ring *r = find_ring(wid);
    if (r) schedule(r, CGRectMake(x, y, w, h));
    os_unfair_lock_unlock(&lock);
}

// The public list API builds a CFArray on every call. SkyLight can fill a
// reusable buffer directly. Fall back if the ABI is absent or the list is full.
static int (*get_order)(int, int, int, CGWindowID *, int *);
static int connection;
static CGWindowID order[2048];

static void refresh_stack(CFRunLoopTimerRef timer, void *unused) {
    (void)timer;
    (void)unused;
#ifdef HM_RING_TEST
    uint64_t start = hm_now_ns();
#endif
    @autoreleasepool {
        if (!rings) return;
        // The ID-only list reflects app hiding, Space switches and raises
        // which need not change the focused window or send an AX notification.
        int n = 0, capacity = sizeof(order) / sizeof(*order);
        CFArrayRef list = NULL;
        if (!get_order || get_order(connection, 0, capacity, order, &n) || n >= capacity) {
            list = CGWindowListCreate(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
            if (!list) return;
            n = (int)CFArrayGetCount(list);
        }
        for (ring *r = rings, *next; r; r = next) {
            next = r->next;
            hm_window_info info;
            if (!hm_window_info_get(r->wid, &info)) {
                hm_border_detach(r->wid);
                continue;
            }
            uint32_t above = 0;
            int i = 0;
            for (; i < n; i++) {
                uint32_t id = list ? (uint32_t)(uintptr_t)CFArrayGetValueAtIndex(list, i) : order[i];
                if (id == r->wid) break;
                above = id;
            }
            bool hidden = i == n || (info.flags & (HM_WIN_MINIMIZED | HM_WIN_FULLSCREEN));
            if (hidden) {
                if (r->panel.visible) [r->panel orderOut:nil];
            } else if (r->hidden) {
                os_unfair_lock_lock(&lock);
                if (!r->dirty) schedule(r, r->frame);
                os_unfair_lock_unlock(&lock);
            } else if (r->panel.visible && above != r->panel.windowNumber) {
                [r->panel orderWindow:NSWindowAbove relativeTo:r->wid];
            }
            r->hidden = hidden;
        }
        if (list) CFRelease(list);
    }
#ifdef HM_RING_TEST
    hm_test_stack += hm_now_ns() - start;
#endif
}

void hm_border_attach(uint32_t wid, double width, double radius, uint32_t a, uint32_t b, double angle) {
    if (!updates || !wid) return;
    if (width <= 0) {
        hm_border_detach(wid);
        return;
    }
    @autoreleasepool {
        border_style style = {width, radius, angle, a, b};
        ring *r = find_ring(wid);
        if (r) {
            if (same_style(r->style, style)) return;
            r->style = style;
            os_unfair_lock_lock(&lock);
            if (!r->dirty) schedule(r, r->frame);
            os_unfair_lock_unlock(&lock);
            if (r->panel.visible) [r->panel orderWindow:NSWindowAbove relativeTo:wid];
            return;
        }
        r = calloc(1, sizeof(*r));
        if (!r) return;
        r->wid = wid;
        r->style = style;
        r->panel = new_panel(wid);
        if (!r->panel) {
            free(r);
            return;
        }
        os_unfair_lock_lock(&lock);
        r->next = rings;
        rings = r;
        os_unfair_lock_unlock(&lock);
        // Seed once from AX's real snapshot. A concurrent callback wins.
        hm_window_info info;
        if (!hm_window_info_get(wid, &info)) {
            hm_border_detach(wid);
            return;
        }
        r->hidden = (info.flags & (HM_WIN_MINIMIZED | HM_WIN_FULLSCREEN)) != 0;
        os_unfair_lock_lock(&lock);
        if (!r->dirty) schedule(r, CGRectMake(info.x, info.y, info.w, info.h));
        os_unfair_lock_unlock(&lock);
        if (!stack_timer) {
            stack_timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent(), 1.0 / 30, 0, 0, refresh_stack, NULL);
            CFRunLoopAddTimer(CFRunLoopGetMain(), stack_timer, kCFRunLoopCommonModes);
        }
    }
}

void hm_border_detach(uint32_t wid) {
    os_unfair_lock_lock(&lock);
    ring **link = &rings;
    while (*link && (*link)->wid != wid) link = &(*link)->next;
    ring *r = *link;
    if (r) *link = r->next;
    os_unfair_lock_unlock(&lock);
    if (!r) return;
    @autoreleasepool {
        [r->panel close];
        [r->panel release];
        free(r);
    }
    if (!rings && stack_timer) {
        CFRunLoopTimerInvalidate(stack_timer);
        CFRelease(stack_timer);
        stack_timer = NULL;
    }
}

void hm_border_clear(void) {
    while (rings) hm_border_detach(rings->wid);
}

static void screens_changed(void) {
    [screens release];
    screens = [NSScreen.screens copy];
    os_unfair_lock_lock(&lock);
    for (ring *r = rings; r; r = r->next)
        if (!r->dirty) schedule(r, r->frame);
    os_unfair_lock_unlock(&lock);
}

int32_t hm_border_start(void) {
    if (updates) return 0;
    @autoreleasepool {
        [NSApplication sharedApplication];
        int (*main_connection)(void) = dlsym(RTLD_DEFAULT, "SLSMainConnectionID");
        get_order = main_connection ? dlsym(RTLD_DEFAULT, "SLSGetOnScreenWindowList") : NULL;
        if (get_order) connection = main_connection();
        CFRunLoopSourceContext context = {.perform = apply_pending};
        updates = CFRunLoopSourceCreate(NULL, 0, &context);
        if (!updates) return -1;
        CFRunLoopAddSource(CFRunLoopGetMain(), updates, kCFRunLoopCommonModes);
        screens_changed();
        screen_observer = [NSNotificationCenter.defaultCenter
            addObserverForName:NSApplicationDidChangeScreenParametersNotification object:nil
            queue:nil usingBlock:^(NSNotification *note) { (void)note; screens_changed(); }];
    }
    return 0;
}

void hm_border_set(double x, double y, double w, double h, double width, double radius,
                   uint32_t a, uint32_t b, double angle) {
    if (!updates) return;
    @autoreleasepool {
        if (!legacy && w > 0 && h > 0 && width > 0) legacy = new_panel(0);
        if (!legacy) return;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        draw(legacy, CGRectMake(x, y, w, h), (border_style){width, radius, angle, a, b});
        [CATransaction commit];
    }
}

void hm_border_stop(void) {
    if (!updates) return;
    hm_border_clear();
    CFRunLoopSourceInvalidate(updates);
    CFRelease(updates);
    updates = NULL;
    scheduled = false;
    @autoreleasepool {
        [NSNotificationCenter.defaultCenter removeObserver:screen_observer];
        screen_observer = nil;
        [legacy close];
        [legacy release];
        legacy = nil;
        [screens release];
        screens = nil;
    }
}

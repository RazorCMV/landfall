#include "hm_internal.h"
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <os/lock.h>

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
    bool shown;
}
@end

@implementation HMBorderPanel
// The panel must be allowed to follow a partially visible column past the screen edge.
- (NSRect)constrainFrameRect:(NSRect)rect toScreen:(NSScreen *)screen {
    (void)screen;
    return rect;
}
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

typedef struct ring {
    struct ring *next;
    uint32_t wid;
    CGRect pending, frame;
    double native_radius;
    bool dirty, hidden, reorder, follow_later;
    uint64_t written_until;
    unsigned repairs;
    border_style style;
    HMBorderPanel *panel;
} ring;

// Only the main thread edits the list. AX queues write a single pending
// rectangle under this lock, never calling AppKit or waiting for a draw.
static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static ring *rings;
// One spare covers consecutive single-column scrolls without retaining an entire workspace.
static HMBorderPanel *spare_panel;
static CFRunLoopSourceRef updates;
static dispatch_source_t stack_timer;
static bool check_pending;
static bool scanning, discard_scan, animating;
static bool scheduled;
static HMBorderPanel *legacy;
static NSRect *screens;
static NSUInteger screen_count;
// Optional SkyLight calls. Without them the ring depends on Accessibility reports and the stack scan.
// AppKit consumes the events of the main connection, so the reports get a connection of their own.
static int reports;
static CFRunLoopSourceRef report_source;
static bool watch_changed;
static CGError (*notify_windows)(int, const uint32_t *, int);
static CGError (*window_bounds)(int, uint32_t, CGRect *);
static CGEventRef (*next_report)(int);
enum { WINDOW_MOVED = 806, WINDOW_RESIZED = 807, WINDOW_REORDERED = 808 };
// An accepted Accessibility write is ahead of the window for a moment. Older reports must not pull the ring back.
#define WRITE_LEAD_NS (100 * NSEC_PER_MSEC)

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
uint64_t hm_test_time, hm_test_stack, hm_test_draws, hm_test_reorders;
bool hm_test_ignore_reports;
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

static void shape_mask(CALayer *mask, CGRect bounds, border_style style, CGFloat scale) {
    mask.frame = bounds;
    mask.borderWidth = style.width;
    mask.cornerRadius = style.radius > 0 ? style.radius + style.width : 0;
    mask.contentsScale = scale;
}

static void update_ring(HMBorderPanel *panel, NSSize size, border_style next, CGFloat scale) {
#ifdef HM_BORDER_TEST
    extern void hm_test_redraw(void);
    hm_test_redraw();
#endif
    CAGradientLayer *gradient = panel->gradient;
    shape_mask(gradient.mask, gradient.bounds, next, scale);
    gradient.contentsScale = scale;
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

static double ring_radius(double native, double requested, CGSize size) {
    double radius = requested < 0 ? native : requested;
    if (radius < 0) radius = 10;
    return fmin(radius, fmin(size.width, size.height) / 2);
}

static void draw(HMBorderPanel *panel, CGRect frame, border_style style, double native_radius) {
    // Move the panel itself. A layer translation waits for a separate compositor commit.
#ifdef HM_RING_TEST
    hm_test_draws++;
#endif
    double top = screen_count ? NSMaxY(screens[0]) : 0;
    NSRect rect = NSInsetRect(frame, -style.width, -style.width);
    rect.origin.y = top - NSMaxY(rect);
    bool visible = false;
    if (!NSIsEmptyRect(frame) && style.width > 0) {
        NSRect window = NSInsetRect(rect, style.width, style.width);
        for (NSUInteger i = 0; i < screen_count; ++i) {
            NSRect part = NSIntersectionRect(screens[i], window);
            if (NSIsEmptyRect(part)) continue;
            // AX may clamp a parked window to a 40 by 32 pt corner.
            if (panel->target && part.size.width <= 40 && part.size.height <= 32 &&
                part.size.width < window.size.width && part.size.height < window.size.height) continue;
            visible = true;
            break;
        }
    }
    if (!visible) {
        if (panel->shown) [panel orderOut:nil];
        panel->shown = false;
        return;
    }
    if (NSIsEmptyRect(panel->canvas)) {
        // The window server may have moved the panel without AppKit knowing. AppKit then
        // skips a frame that it takes for the current one, so go through another first.
        [panel setFrame:NSOffsetRect(rect, 1, 0) display:NO];
        [panel setFrame:rect display:NO];
    } else if (!NSEqualSizes(panel->canvas.size, rect.size)) {
        [panel setFrame:rect display:NO];
    } else if (!NSEqualPoints(panel->canvas.origin, rect.origin)) {
        [panel setFrameOrigin:rect.origin];
    }
    panel->canvas = rect;
    double scale = panel.backingScaleFactor;
    rect.origin = NSZeroPoint;
    style.radius = ring_radius(native_radius, style.radius, frame.size);
    BOOL resize = !CGSizeEqualToSize(rect.size, panel->gradient.bounds.size);
    if (resize) panel->gradient.frame = rect;
    if (resize || !same_style(style, panel->style) || scale != panel->scale)
        update_ring(panel, rect.size, style, scale);
    if (!panel->shown) {
        if (panel->target) [panel orderWindow:NSWindowAbove relativeTo:panel->target];
        else [panel orderFrontRegardless];
        panel->shown = true;
    }
}

// CGWindowListCreate can hold the SkyLight connection lock while waiting for
// a transaction that the main thread is still committing. Keep it out of motion.
static void arm_check(void) {
    if (!check_pending || scanning || animating) return;
    int64_t delay = 90 * NSEC_PER_MSEC;
    dispatch_source_set_timer(stack_timer, dispatch_time(DISPATCH_TIME_NOW, delay),
                              DISPATCH_TIME_FOREVER, NSEC_PER_MSEC);
}

void hm_border_animating(bool active) {
    animating = active;
    if (!stack_timer) return;
    if (active) {
        discard_scan = true;
        dispatch_source_set_timer(stack_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    } else if (rings) {
        check_pending = true;
        arm_check();
    }
}

static void schedule(ring *r, CGRect frame);
static void follow_again(void *context);

static void follow(void *context) {
    uint32_t wid = (uint32_t)(uintptr_t)context;
    CGRect frame;
    if (!reports || window_bounds(reports, wid, &frame)) return;
    os_unfair_lock_lock(&lock);
    ring *r = find_ring(wid);
    uint64_t now = hm_now_ns();
    if (r && now >= r->written_until) {
        if (!CGRectEqualToRect(r->dirty ? r->pending : r->frame, frame)) schedule(r, frame);
    } else if (r && !r->follow_later) {
        // The last report may be the final one, so look again once the write has landed.
        r->follow_later = true;
        dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(r->written_until - now)),
                         dispatch_get_main_queue(), context, follow_again);
    }
    os_unfair_lock_unlock(&lock);
}

static void follow_again(void *context) {
    os_unfair_lock_lock(&lock);
    ring *r = find_ring((uint32_t)(uintptr_t)context);
    if (r) r->follow_later = false;
    os_unfair_lock_unlock(&lock);
    if (r) follow(context);
}

// The window server reports what Accessibility tells late or not at all: a title bar
// drag as it happens, and a click that raises the focused window above its ring.
static void window_report(uint32_t event, const uint32_t *wid, size_t size, void *context) {
    (void)context;
    if (!wid || size < sizeof *wid) return;
#ifdef HM_RING_TEST
    if (event == WINDOW_REORDERED) hm_test_reorders++;
    if (hm_test_ignore_reports) return;
#endif
    if (event == WINDOW_REORDERED) hm_border_raised(*wid);
    else follow((void *)(uintptr_t)*wid);
}

// Taking an event off the queue runs `window_report`.
static void drain_reports(CFMachPortRef port, void *message, CFIndex size, void *context) {
    (void)port; (void)message; (void)size; (void)context;
    for (CGEventRef event; (event = next_report(reports));) CFRelease(event);
}

static void stop_reports(void) {
    CGError (*off)(void *, uint32_t, void *) = dlsym(RTLD_DEFAULT, "SLSRemoveNotifyProc");
    CGError (*release)(int) = dlsym(RTLD_DEFAULT, "SLSReleaseConnection");
    for (uint32_t e = WINDOW_MOVED; off && e <= WINDOW_REORDERED; e++) off(window_report, e, NULL);
    if (report_source) {
        CFRunLoopSourceInvalidate(report_source);
        CFRelease(report_source);
        report_source = NULL;
    }
    if (reports && release) release(reports);
    reports = 0;
}

static void start_reports(void) {
    CGError (*connect)(int, int *) = dlsym(RTLD_DEFAULT, "SLSNewConnection");
    CGError (*event_port)(int, mach_port_t *) = dlsym(RTLD_DEFAULT, "SLSGetEventPort");
    CGError (*on)(void *, uint32_t, void *) = dlsym(RTLD_DEFAULT, "SLSRegisterNotifyProc");
    notify_windows = dlsym(RTLD_DEFAULT, "SLSRequestNotificationsForWindows");
    window_bounds = dlsym(RTLD_DEFAULT, "SLSGetWindowBounds");
    next_report = dlsym(RTLD_DEFAULT, "SLEventCreateNextEvent");
    if (!connect || !event_port || !on || !notify_windows || !window_bounds || !next_report) return;
    if (connect(0, &reports)) {
        reports = 0;
        return;
    }
    mach_port_t port = MACH_PORT_NULL;
    CFMachPortRef queue = event_port(reports, &port) ? NULL
        : CFMachPortCreateWithPort(NULL, port, drain_reports, NULL, NULL);
    bool ok = queue && (report_source = CFMachPortCreateRunLoopSource(NULL, queue, 0));
    if (queue) CFRelease(queue);
    for (uint32_t e = WINDOW_MOVED; ok && e <= WINDOW_REORDERED; e++) ok = !on(window_report, e, NULL);
    if (ok) CFRunLoopAddSource(CFRunLoopGetMain(), report_source, kCFRunLoopCommonModes);
    else stop_reports();
}

// Each request replaces the previous list. Windows without a ring are ignored on arrival.
static void watch_windows(void) {
    watch_changed = false;
    if (!reports) return;
    int count = 0;
    for (ring *r = rings; r; r = r->next) count++;
    uint32_t *ids = malloc((count + 1) * sizeof *ids);
    if (!ids) return;
    count = 0;
    for (ring *r = rings; r; r = r->next) ids[count++] = r->wid;
    notify_windows(reports, ids, count);
    free(ids);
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
        if (watch_changed) watch_windows();
        if (rings && !animating) {
            check_pending = true;
            arm_check();
        }
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        for (ring *r = rings; r; r = r->next) {
            os_unfair_lock_lock(&lock);
            bool dirty = r->dirty, reorder = r->reorder;
            double native_radius = r->native_radius;
            if (dirty) {
                r->dirty = r->reorder = false;
                r->frame = r->pending;
            }
            os_unfair_lock_unlock(&lock);
            if (dirty && !r->hidden) {
                reorder = reorder && r->panel->shown;
                draw(r->panel, r->frame, r->style, native_radius);
                if (reorder && r->panel->shown)
                    [r->panel orderWindow:NSWindowAbove relativeTo:r->wid];
            }
        }
        [CATransaction commit];
    }
#ifdef HM_RING_TEST
    hm_test_time += hm_now_ns() - start;
#endif
}

static void signal_updates(void) {
    if (!scheduled) {
        scheduled = true;
        CFRunLoopSourceSignal(updates);
        CFRunLoopWakeUp(CFRunLoopGetMain());
    }
}

static void schedule(ring *r, CGRect frame) {
    r->pending = frame;
    r->dirty = true;
    signal_updates();
}

void hm_border_radius_changed(uint32_t wid, double radius) {
    os_unfair_lock_lock(&lock);
    ring *r = find_ring(wid);
    if (r && r->native_radius != radius) {
        // During attachment the initial frame has not been seeded yet.
        bool seeded = !isnan(r->native_radius);
        r->native_radius = radius;
        if (seeded && r->style.radius < 0 && !r->dirty) schedule(r, r->frame);
    }
    os_unfair_lock_unlock(&lock);
}

void hm_border_stack_dirty(void) {
    os_unfair_lock_lock(&lock);
    if (rings) signal_updates();
    os_unfair_lock_unlock(&lock);
}

void hm_border_raised(uint32_t wid) {
    os_unfair_lock_lock(&lock);
    ring *r = find_ring(wid);
    if (r) {
        r->reorder = true;
        if (!r->dirty) schedule(r, r->frame);
    }
    os_unfair_lock_unlock(&lock);
}

void hm_border_frame_applied(uint32_t wid, double x, double y, double w, double h) {
    os_unfair_lock_lock(&lock);
    ring *r = find_ring(wid);
    if (r) {
        r->written_until = hm_now_ns() + WRITE_LEAD_NS;
        schedule(r, CGRectMake(x, y, w, h));
    }
    os_unfair_lock_unlock(&lock);
}

void hm_border_frame_observed(uint32_t wid, double x, double y, double w, double h) {
    os_unfair_lock_lock(&lock);
    ring *r = reports ? NULL : find_ring(wid);
    if (r) schedule(r, CGRectMake(x, y, w, h));
    os_unfair_lock_unlock(&lock);
}

// A display change can move a ring at any time, even after the last window has settled.
static void repair_place(ring *r) {
    CGRect real;
    if (!reports || !r->panel->shown || window_bounds(reports, (uint32_t)r->panel.windowNumber, &real)) return;
    CGRect want = CGRectInset(r->frame, -r->style.width, -r->style.width);
    if (fabs(real.origin.x - want.origin.x) <= 1 && fabs(real.origin.y - want.origin.y) <= 1) {
        r->repairs = 0;
        return;
    }
    // A place that the window server refuses must not be asked for forever.
    if (r->repairs >= 3) return;
    r->repairs++;
    r->panel->canvas = NSZeroRect;
    os_unfair_lock_lock(&lock);
    if (!r->dirty) schedule(r, r->frame);
    os_unfair_lock_unlock(&lock);
}

// A raise can change stacking without changing focus. Query only window IDs
// off the main loop, with at most one WindowServer request outstanding.
static void stack_ready(void *context) {
    CFArrayRef list = context;
    scanning = false;
    arm_check();
    if (!list) return;
    if (discard_scan) {
        CFRelease(list);
        return;
    }
#ifdef HM_RING_TEST
    uint64_t start = hm_now_ns();
#endif
    @autoreleasepool {
        CFRange range = CFRangeMake(0, CFArrayGetCount(list));
        for (ring *r = rings, *next; r; r = next) {
            next = r->next;
            hm_window_info info;
            if (!hm_window_info_get(r->wid, &info)) {
                hm_border_detach(r->wid);
                continue;
            }
            CFIndex i = CFArrayGetFirstIndexOfValue(list, range, (void *)(uintptr_t)r->wid);
            uint32_t above = i > 0 ? (uint32_t)(uintptr_t)CFArrayGetValueAtIndex(list, i - 1) : 0;
            bool hidden = i < 0 || (info.flags & (HM_WIN_MINIMIZED | HM_WIN_FULLSCREEN));
            if (hidden) {
                if (r->panel->shown) [r->panel orderOut:nil];
                r->panel->shown = false;
            } else if (r->hidden) {
                os_unfair_lock_lock(&lock);
                if (!r->dirty) schedule(r, r->frame);
                os_unfair_lock_unlock(&lock);
            } else if (r->panel->shown && above != r->panel.windowNumber) {
                [r->panel orderWindow:NSWindowAbove relativeTo:r->wid];
            }
            if (!hidden) repair_place(r);
            r->hidden = hidden;
        }
        CFRelease(list);
    }
#ifdef HM_RING_TEST
    hm_test_stack += hm_now_ns() - start;
#endif
}

static void query_stack(void *unused) {
    (void)unused;
    CFArrayRef list = CGWindowListCreate(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    dispatch_async_f(dispatch_get_main_queue(), (void *)list, stack_ready);
}

static void refresh_stack(void *unused) {
    (void)unused;
    if (!check_pending || scanning || animating) return;
    os_unfair_lock_lock(&lock);
    bool pending = scheduled;
    os_unfair_lock_unlock(&lock);
    if (pending) return; // apply_pending will rearm the timer.
    check_pending = false;
    scanning = true;
    discard_scan = false;
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), NULL, query_stack);
}

static void attach(uint32_t wid, border_style style) {
    double width = style.width;
    if (!updates || !wid) return;
    if (width <= 0) {
        hm_border_detach(wid);
        return;
    }
    @autoreleasepool {
        ring *r = find_ring(wid);
        if (r) {
            if (same_style(r->style, style)) return;
            os_unfair_lock_lock(&lock);
            r->style = style;
            r->reorder = true;
            if (!r->dirty) schedule(r, r->frame);
            os_unfair_lock_unlock(&lock);
            return;
        }
        discard_scan = true;
        r = calloc(1, sizeof(*r));
        if (!r) return;
        r->wid = wid;
        r->native_radius = NAN;
        r->style = style;
        if (spare_panel) {
            r->panel = spare_panel;
            spare_panel = nil;
            r->panel->target = wid;
        } else {
            r->panel = new_panel(wid);
        }
        if (!r->panel) {
            free(r);
            return;
        }
        os_unfair_lock_lock(&lock);
        r->next = rings;
        rings = r;
        watch_changed = true;
        os_unfair_lock_unlock(&lock);
        // Seed once from AX's real snapshot. A concurrent callback wins.
        hm_window_info info;
        if (!hm_window_info_get(wid, &info)) {
            hm_border_detach(wid);
            return;
        }
        double native_radius = hm_window_radius(wid);
        r->hidden = (info.flags & (HM_WIN_MINIMIZED | HM_WIN_FULLSCREEN)) != 0;
        os_unfair_lock_lock(&lock);
        if (isnan(r->native_radius)) r->native_radius = native_radius;
        if (!r->dirty) schedule(r, CGRectMake(info.x, info.y, info.w, info.h));
        os_unfair_lock_unlock(&lock);
    }
}

typedef struct {
    uint32_t wid;
    border_style style;
} order;

static void run_order(void *ctx) {
    order *o = ctx;
    attach(o->wid, o->style);
    free(o);
}

void hm_border_attach(uint32_t wid, double width, double radius, uint32_t a, uint32_t b, double angle) {
    order *o = malloc(sizeof *o);
    if (!o) return;
    *o = (order){wid, {width, radius, angle, a, b}};
    hm_to_main(run_order, o);
}

static void detach(void *ctx) {
    uint32_t wid = (uint32_t)(uintptr_t)ctx;
    if (!updates) return;
    os_unfair_lock_lock(&lock);
    ring **link = &rings;
    while (*link && (*link)->wid != wid) link = &(*link)->next;
    ring *r = *link;
    if (r) *link = r->next;
    os_unfair_lock_unlock(&lock);
    if (!r) return;
    @autoreleasepool {
        if (!spare_panel && rings) {
            spare_panel = r->panel;
            if (spare_panel->shown) [spare_panel orderOut:nil];
            spare_panel->shown = false;
            spare_panel->target = 0;
        } else {
            [r->panel close];
            [r->panel release];
        }
        free(r);
    }
    if (!rings) {
        [spare_panel close];
        [spare_panel release];
        spare_panel = nil;
        discard_scan = true;
        check_pending = false;
        dispatch_source_set_timer(stack_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    }
}

void hm_border_detach(uint32_t wid) { hm_to_main(detach, (void *)(uintptr_t)wid); }

static void clear(void *unused) {
    (void)unused;
    while (rings) hm_border_detach(rings->wid);
}

void hm_border_clear(void) { hm_to_main(clear, NULL); }

void hm_border_displays_changed(void) {
    NSArray<NSScreen *> *current = NSScreen.screens;
    NSRect *frames = calloc(current.count, sizeof(*frames));
    if (!frames) return;
    free(screens);
    screens = frames;
    screen_count = current.count;
    for (NSUInteger i = 0; i < screen_count; i++) screens[i] = current[i].frame;
    if (legacy) legacy->canvas = NSZeroRect;
    if (spare_panel) spare_panel->canvas = NSZeroRect;
    os_unfair_lock_lock(&lock);
    for (ring *r = rings; r; r = r->next) {
        r->panel->canvas = NSZeroRect;
        if (!r->dirty) schedule(r, r->frame);
    }
    os_unfair_lock_unlock(&lock);
}

int32_t hm_border_start(void) {
    if (updates) return 0;
    @autoreleasepool {
        [NSApplication sharedApplication];
        CFRunLoopSourceContext context = {.perform = apply_pending};
        updates = CFRunLoopSourceCreate(NULL, 0, &context);
        if (!updates) return -1;
        stack_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        dispatch_source_set_event_handler_f(stack_timer, refresh_stack);
        dispatch_resume(stack_timer);
        CFRunLoopAddSource(CFRunLoopGetMain(), updates, kCFRunLoopCommonModes);
        start_reports();
        hm_border_displays_changed();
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
        draw(legacy, CGRectMake(x, y, w, h), (border_style){width, radius, angle, a, b}, -1);
        [CATransaction commit];
    }
}

void hm_border_stop(void) {
    if (!updates) return;
    hm_border_clear();
    stop_reports();
    animating = false;
    dispatch_source_cancel(stack_timer);
    dispatch_release(stack_timer);
    stack_timer = NULL;
    CFRunLoopSourceInvalidate(updates);
    CFRelease(updates);
    updates = NULL;
    scheduled = false;
    @autoreleasepool {
        [legacy close];
        [legacy release];
        legacy = nil;
        free(screens);
        screens = NULL;
        screen_count = 0;
    }
}

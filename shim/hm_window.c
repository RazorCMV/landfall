#include "hm_internal.h"
#include <ApplicationServices/ApplicationServices.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <math.h>
#include <objc/message.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern AXError _AXUIElementGetWindow(AXUIElementRef, CGWindowID *);
extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *);

#define get(type, obj, name) ((type (*)(id, SEL))objc_msgSend)((id)(obj), sel_registerName(name))
#define call(type, obj, name, argtype, arg) \
    ((type (*)(id, SEL, argtype))objc_msgSend)((id)(obj), sel_registerName(name), arg)

typedef struct app App;
typedef struct window Window;

enum { SCAN = 1, WORK = 2, SETTLE = 4 };
enum { GEOMETRY = 1, TITLE = 2, FRAME = 8, MAKE_KEY = 16, CLOSE = 32,
       MINIMIZE = 64, RESTORE = 128, RAISE = 256, MOTION = 512, RECHECK = 1024, BELOW = 2048, CONFIRM = 4096 };

#define SETTLE_NS (70 * NSEC_PER_MSEC)
// Listing the windows of an app takes 5 to 130 ms, and its frames would wait behind that. macOS
// asks for it at every change of focus, which is when windows slide. So it waits for the end of
// the motion: no frame for MOVING_NS. SCAN_LIMIT_NS bounds that.
#define MOVING_NS (40 * NSEC_PER_MSEC)
#define SCAN_LIMIT_NS (1000 * NSEC_PER_MSEC)

struct window {
    Window *next;
    App *app;
    AXUIElementRef ax;
    CFStringRef title;
    hm_window_info info;
    unsigned pending;
    hm_frame frame;
    hm_frame applied;
    // A size that the app did not take although there was room, and the size it has instead.
    CGSize refused, kept;
    bool ask_again;
    // For one round of drain: the frame to write, how its move went, and what comes after the frames.
    hm_frame goal;
    bool due;
    AXError moved;
    unsigned todo;
    uint64_t suppress_until, settle_at, radius_at, confirm_at;
    double radius;
    bool quick_look, below;
    unsigned retries;
    bool stuck;
    bool away; // On a Space that no display shows.
    uint64_t fullscreen_at; // When it last entered or left native fullscreen. 0: never.
};

struct app {
    App *next;
    pid_t pid;
    CFStringRef name, bundle;
    Window *windows;
    // queue carries the frames and owns the window list. side is for the keyboard and for raising:
    // the app can take 30 ms to answer there, and its windows would stop in the middle of a slide.
    dispatch_queue_t queue, side;
    dispatch_source_t work, retry, settle;
    AXUIElementRef ax;
    AXObserverRef observer;
    CFArrayRef attributes;
    unsigned retries;
    bool stopped, hidden, subscribed, asking;
    bool enhanced, settling;
    // The last frame written, and since when a scan waits for the motion to end. 0: none waits.
    uint64_t enhanced_until, written_at, scan_since;
};

// Only the main thread changes the app list, and only an app's serial queue its window list.
// Both do it under lock, because the event loop reads them. Never hold it during IPC.
static App *apps;
static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static pid_t active;
static uint32_t focused, wanted_focus;
// macOS now and then drops a request to give another window of the same app the keyboard. What
// had it when the last request was made, what was asked for before, and how often it was repeated.
static pid_t before_app;
static uint32_t before_window, before_wanted;
static unsigned focus_tries;
#define CONFIRM_NS (100 * NSEC_PER_MSEC)
#define FOCUS_TRIES 3
static uint32_t pressed;
static bool deferred, dragged;
static id listener;

static Window *lookup(uint32_t wid) {
    for (App *a = apps; a; a = a->next)
        for (Window *w = a->windows; w; w = w->next)
            if (w->info.wid == wid) return w;
    return NULL;
}

// Resolve the optional SkyLight query once. The iterator returns a retained array
// of corner radii in points. Zero is a valid result for a square window.
// On the connection that AppKit uses, the query and a border that is being drawn can wait for
// each other until macOS gives up after 500 ms. So it has a connection of its own.
static int corners;
static CFTypeRef (*window_query)(int, CFArrayRef, uint32_t);
static CFTypeRef (*query_windows)(CFTypeRef);
static int (*iterator_count)(CFTypeRef);
static uint32_t (*iterator_id)(CFTypeRef, long);
static CFArrayRef (*iterator_radii)(CFTypeRef, long);

static void resolve_corners(void *unused) {
    (void)unused;
    CGError (*connect)(int, int *) = dlsym(RTLD_DEFAULT, "SLSNewConnection");
    if (!connect || connect(0, &corners)) corners = 0;
    window_query = dlsym(RTLD_DEFAULT, "SLSWindowQueryWindows");
    query_windows = dlsym(RTLD_DEFAULT, "SLSWindowQueryResultCopyWindows");
    iterator_count = dlsym(RTLD_DEFAULT, "SLSWindowIteratorGetCount");
    iterator_id = dlsym(RTLD_DEFAULT, "SLSWindowIteratorGetWindowID");
    iterator_radii = dlsym(RTLD_DEFAULT, "SLSWindowIteratorGetCornerRadii");
}

static double read_radius(uint32_t wid) {
    static dispatch_once_t once;
    dispatch_once_f(&once, NULL, resolve_corners);
    if (!corners || !window_query || !query_windows || !iterator_count || !iterator_id || !iterator_radii) return -1;
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &wid);
    CFArrayRef ids = CFArrayCreate(NULL, (const void **)&number, 1, &kCFTypeArrayCallBacks);
    CFTypeRef query = window_query(corners, ids, 0);
    CFTypeRef it = query ? query_windows(query) : NULL;
    // A window may close between AX discovery and the query. Indexing an empty iterator aborts.
    bool found = it && iterator_count(it) == 1 && iterator_id(it, 0) == wid;
    CFArrayRef radii = found ? iterator_radii(it, 0) : NULL;
    double radius = -1;
    if (radii && CFGetTypeID(radii) == CFArrayGetTypeID() && CFArrayGetCount(radii) == 4) {
        CFNumberRef value = CFArrayGetValueAtIndex(radii, 0);
        if (CFGetTypeID(value) != CFNumberGetTypeID() ||
            !CFNumberGetValue(value, kCFNumberDoubleType, &radius) || !isfinite(radius) || radius < 0)
            radius = -1;
    }
    if (radii) CFRelease(radii);
    if (it) CFRelease(it);
    if (query) CFRelease(query);
    CFRelease(ids);
    CFRelease(number);
    return radius;
}

// The macOS Space that each display shows. Like the corner query, this stays off the connection
// that AppKit uses. The queues of all apps share it, so they take turns.
enum { SHOWN_MAX = 16 };
typedef struct {
    uint64_t ids[SHOWN_MAX];
    size_t count;
} Shown;

static os_unfair_lock spaces_lock = OS_UNFAIR_LOCK_INIT;
static int spaces;
static CFArrayRef (*space_displays)(int);
static uint64_t (*current_space)(int, CFStringRef);
static bool (*space_animating)(int, CFStringRef);
static CFArrayRef (*window_spaces)(int, int, CFArrayRef);

static void resolve_spaces(void *unused) {
    (void)unused;
    CGError (*connect)(int, int *) = dlsym(RTLD_DEFAULT, "SLSNewConnection");
    space_displays = dlsym(RTLD_DEFAULT, "SLSCopyManagedDisplays");
    current_space = dlsym(RTLD_DEFAULT, "SLSManagedDisplayGetCurrentSpace");
    space_animating = dlsym(RTLD_DEFAULT, "SLSManagedDisplayIsAnimating");
    window_spaces = dlsym(RTLD_DEFAULT, "SLSCopySpacesForWindows");
    if (!connect || !space_displays || !current_space || !space_animating || !window_spaces ||
        connect(0, &spaces)) spaces = 0;
}

// False while a display slides from one Space to another. Without the calls, out stays empty.
static bool read_shown(Shown *out) {
    static dispatch_once_t once;
    dispatch_once_f(&once, NULL, resolve_spaces);
    *out = (Shown){0};
    if (!spaces) return true;
    bool still = true;
    os_unfair_lock_lock(&spaces_lock);
    CFArrayRef displays = space_displays(spaces);
    for (CFIndex i = 0; displays && i < CFArrayGetCount(displays) && out->count < SHOWN_MAX; i++) {
        CFStringRef display = CFArrayGetValueAtIndex(displays, i);
        if (space_animating(spaces, display)) still = false;
        out->ids[out->count++] = current_space(spaces, display);
    }
    os_unfair_lock_unlock(&spaces_lock);
    if (displays) CFRelease(displays);
    return still;
}

static bool same_shown(const Shown *a, const Shown *b) {
    return a->count == b->count && !memcmp(a->ids, b->ids, a->count * sizeof *a->ids);
}

// The window has Spaces, and no display shows one of them. An inactive tab is on the Space that
// shows, or on none.
static bool none_shown(CFArrayRef on, const Shown *shown) {
    if (!on || !shown->count || !CFArrayGetCount(on)) return false;
    for (CFIndex i = 0; i < CFArrayGetCount(on); i++) {
        int64_t id = 0;
        CFNumberGetValue(CFArrayGetValueAtIndex(on, i), kCFNumberSInt64Type, &id);
        for (size_t k = 0; k < shown->count; k++)
            if (shown->ids[k] == (uint64_t)id) return false;
    }
    return true;
}

static bool on_other_space(uint32_t wid, const Shown *shown) {
    if (!spaces) return false;
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &wid);
    CFArrayRef ids = CFArrayCreate(NULL, (const void **)&number, 1, &kCFTypeArrayCallBacks);
    os_unfair_lock_lock(&spaces_lock);
    CFArrayRef on = window_spaces(spaces, 7, ids); // 7: of every kind
    os_unfair_lock_unlock(&spaces_lock);
    bool other = none_shown(on, shown);
    if (on) CFRelease(on);
    CFRelease(ids);
    CFRelease(number);
    return other;
}

// Quick Look rounds its own content in a transparent window, so the window server
// reports square corners. This is the radius measured from the drawn panel.
#define QUICK_LOOK_RADIUS 21

static void make_corner_queue(void *queue) {
    *(dispatch_queue_t *)queue = dispatch_queue_create("landfall.corners", DISPATCH_QUEUE_SERIAL);
}

static double drawn_radius(double reported, bool quick_look) {
    return quick_look && reported == 0 ? QUICK_LOOK_RADIUS : reported;
}

double hm_window_radius(uint32_t wid) {
    os_unfair_lock_lock(&lock);
    Window *w = lookup(wid);
    double radius = w ? w->radius : -1;
    os_unfair_lock_unlock(&lock);
    return radius;
}

static void read_corners(void *ctx) {
    uint32_t wid = (uint32_t)(uintptr_t)ctx;
    double reported = read_radius(wid);
    os_unfair_lock_lock(&lock);
    Window *w = lookup(wid);
    double radius = w ? drawn_radius(reported, w->quick_look) : -1;
    bool changed = radius >= 0 && radius != w->radius;
    if (changed) w->radius = radius;
    os_unfair_lock_unlock(&lock);
    if (changed) hm_border_radius_changed(wid, radius);
}

// Never on the queue of an app: its frames would wait for the window server.
static void refresh_corners(uint32_t wid) {
    static dispatch_once_t once;
    static dispatch_queue_t queue;
    dispatch_once_f(&once, &queue, make_corner_queue);
    dispatch_async_f(queue, (void *)(uintptr_t)wid, read_corners);
}

int32_t hm_window_info_get(uint32_t wid, hm_window_info *out) {
    os_unfair_lock_lock(&lock);
    Window *w = lookup(wid);
    if (w) {
        *out = w->info;
        // The app can hide between queuing CREATED and the core reading it.
        if (w->app->hidden) out->flags |= HM_WIN_HIDDEN;
    }
    os_unfair_lock_unlock(&lock);
    return w != NULL;
}

static uint64_t string_get(uint32_t wid, uint8_t *buf, size_t cap, int field) {
    if (!cap || !buf) return 0;
    CFIndex used = 0;
    os_unfair_lock_lock(&lock);
    Window *w = lookup(wid);
    CFStringRef s = !w ? NULL : field == 0 ? w->title : field == 1 ? w->app->bundle : w->app->name;
    if (s) CFRetain(s);
    os_unfair_lock_unlock(&lock);
    if (s) {
        CFStringGetBytes(s, CFRangeMake(0, CFStringGetLength(s)), kCFStringEncodingUTF8,
                         0, false, buf, cap, &used);
        CFRelease(s);
    }
    return used;
}

uint64_t hm_window_title(uint32_t wid, uint8_t *buf, size_t cap) {
    return string_get(wid, buf, cap, 0);
}

uint64_t hm_window_app_id(uint32_t wid, uint8_t *buf, size_t cap) {
    return string_get(wid, buf, cap, 1);
}

uint64_t hm_window_app_name(uint32_t wid, uint8_t *buf, size_t cap) {
    return string_get(wid, buf, cap, 2);
}

// False when the app is gone. Under lock, so nothing comes to the side queue after finish_side.
static bool on_side(App *a, void *ctx, dispatch_function_t work) {
    os_unfair_lock_lock(&lock);
    bool there = !a->stopped;
    if (there) dispatch_async_f(a->side, ctx, work);
    os_unfair_lock_unlock(&lock);
    return there;
}

static void request(Window *w, unsigned flags) {
    w->pending |= flags;
    dispatch_source_merge_data(w->app->work, WORK);
}

void hm_window_press(uint32_t wid) {
    os_unfair_lock_lock(&lock);
    // A click can outlast the animation. Resume its last target unless a
    // native move or resize already handed control back to the core.
    if (pressed && deferred && !dragged) {
        Window *w = lookup(pressed);
        if (w) request(w, FRAME);
    }
    pressed = wid;
    deferred = dragged = false;
    os_unfair_lock_unlock(&lock);
}

// Caller holds lock. Check again on the writer after any slow AX reads.
static bool defer_frame(Window *w) {
    if (pressed != w->info.wid) return false;
    deferred = true;
    return true;
}

// On macOS 27.3, AX clamps AppKit windows to leave 40 pt visible left/right or 32 pt at the bottom.
void hm_set_frames(const hm_frame *frames, size_t n) {
    os_unfair_lock_lock(&lock);
    for (size_t i = 0; i < n; ++i) {
        Window *w = lookup(frames[i].wid);
        if (!w) continue;
        w->frame = frames[i];
        if (!defer_frame(w)) request(w, FRAME);
    }
    os_unfair_lock_unlock(&lock);
}

static void command(uint32_t wid, unsigned action) {
    os_unfair_lock_lock(&lock);
    Window *w = lookup(wid);
    if (action & MAKE_KEY) {
        if (w) w->pending &= ~BELOW;
        before_wanted = wanted_focus;
        wanted_focus = wid;
        before_app = active;
        before_window = focused;
        focus_tries = 0;
    }
    if (w) {
        if (action & (MINIMIZE | RESTORE)) w->pending &= ~(MINIMIZE | RESTORE);
        request(w, action);
    }
    os_unfair_lock_unlock(&lock);
}

static void release_keyboard(void *unused) {
    (void)unused;
    os_unfair_lock_lock(&lock);
    bool wanted = !wanted_focus;
    os_unfair_lock_unlock(&lock);
    // The main thread can be late. By now another window may have been given the keyboard.
    if (!wanted) return;
    // An accessory process can own the keyboard without a Dock icon or key window.
    void *pool = objc_autoreleasePoolPush();
    id app = get(id, objc_getClass("NSApplication"), "sharedApplication");
    if (get(long, app, "activationPolicy") != 1)
        call(BOOL, app, "setActivationPolicy:", long, 1);
    call(void, app, "activateIgnoringOtherApps:", BOOL, YES);
    objc_autoreleasePoolPop(pool);
}

void hm_focus_window(uint32_t wid, int32_t raise) {
    command(wid, raise ? MAKE_KEY : MAKE_KEY | BELOW);
    if (!wid) hm_to_main(release_keyboard, NULL);
}

// The check after the request can come before a late report, and then it takes the old window for
// the answer. What has the keyboard now is what the next check compares with.
void hm_confirm_window(uint32_t wid) {
    os_unfair_lock_lock(&lock);
    Window *w = wanted_focus == wid ? lookup(wid) : NULL;
    if (w) {
        before_app = active;
        before_window = before_wanted = focused;
        focus_tries = 0;
        request(w, CONFIRM);
    }
    os_unfair_lock_unlock(&lock);
}

void hm_raise_window(uint32_t wid) { command(wid, RAISE); }
void hm_close_window(uint32_t wid) { command(wid, CLOSE); }
void hm_minimize_window(uint32_t wid, int32_t on) { command(wid, on ? MINIMIZE : RESTORE); }

static CFTypeRef copy_attr(AXUIElementRef ax, CFStringRef name) {
    CFTypeRef value = NULL;
    AXUIElementCopyAttributeValue(ax, name, &value);
    return value;
}

static bool unavailable(AXError err) {
    return err && err != kAXErrorAttributeUnsupported && err != kAXErrorNoValue;
}

static bool capability(Window *w, CFStringRef name, uint32_t flag) {
    Boolean yes = false;
    AXError err = AXUIElementIsAttributeSettable(w->ax, name, &yes);
    if (unavailable(err)) return false;
    if (yes) w->info.flags |= flag;
    return true;
}

static bool classify(Window *w, CFStringRef subrole, bool sheet) {
    if (sheet) {
        w->info.flags |= HM_WIN_DIALOG;
        return true;
    }
    if (subrole && CFEqual(subrole, kAXStandardWindowSubrole)) {
        // AppKit file panels also report AXStandardWindow. A single button
        // confirms a normal window, but a timeout proves nothing.
        CFStringRef buttons[] = {kAXCloseButtonAttribute, kAXMinimizeButtonAttribute,
                                 kAXZoomButtonAttribute, kAXFullScreenButtonAttribute};
        for (size_t i = 0; i < sizeof buttons / sizeof *buttons; i++) {
            CFTypeRef button = NULL;
            if (unavailable(AXUIElementCopyAttributeValue(w->ax, buttons[i], &button))) return false;
            if (button) {
                CFRelease(button);
                w->info.flags |= HM_WIN_STANDARD;
                return true;
            }
        }
        w->info.flags |= HM_WIN_DIALOG;
    } else if (subrole && (CFEqual(subrole, kAXDialogSubrole) || CFEqual(subrole, kAXSystemDialogSubrole) ||
                           CFEqual(subrole, kAXFloatingWindowSubrole) || CFEqual(subrole, kAXSystemFloatingWindowSubrole))) {
        w->info.flags |= HM_WIN_DIALOG;
    } else {
        CFTypeRef identifier = NULL;
        if (unavailable(AXUIElementCopyAttributeValue(w->ax, kAXIdentifierAttribute, &identifier))) return false;
        if (identifier && (CFEqual(identifier, CFSTR("open-panel")) || CFEqual(identifier, CFSTR("save-panel"))))
            w->info.flags |= HM_WIN_DIALOG;
        if (identifier) CFRelease(identifier);
    }
    return true;
}

static void emit(Window *w, int kind, unsigned arg) {
    hm_window_info i = w->info;
    hm_event event = {.kind = kind, .wid = i.wid, .pid = i.pid, .a = arg, .t_ns = hm_now_ns(),
                      .x = i.x, .y = i.y, .w = i.w, .h = i.h};
    if (kind == HM_EV_WINDOW_MOVED || kind == HM_EV_WINDOW_RESIZED) hm_post_coalesced(&event);
    else {
        if (kind != HM_EV_TITLE_CHANGED) hm_border_stack_dirty();
        hm_post(&event);
    }
}

static void focus_changed(uint32_t wid) {
    if (focused == wid) return;
    focused = wid;
    hm_border_raised(wid);
    hm_border_stack_dirty();
    hm_post(&(hm_event){.kind = HM_EV_WINDOW_FOCUSED, .wid = wid, .t_ns = hm_now_ns()});
}

static bool read_info(Window *w, hm_window_info *info) {
    CFArrayRef values = NULL;
    if (AXUIElementCopyMultipleAttributeValues(w->ax, w->app->attributes, 0, &values)) return false;
    CGPoint p;
    CGSize s;
    bool ok = CFArrayGetCount(values) == 4 &&
              CFGetTypeID(CFArrayGetValueAtIndex(values, 0)) == AXValueGetTypeID() &&
              CFGetTypeID(CFArrayGetValueAtIndex(values, 1)) == AXValueGetTypeID() &&
              AXValueGetValue(CFArrayGetValueAtIndex(values, 0), kAXValueCGPointType, &p) &&
              AXValueGetValue(CFArrayGetValueAtIndex(values, 1), kAXValueCGSizeType, &s);
    if (ok) {
        info->x = p.x; info->y = p.y;
        info->w = s.width; info->h = s.height;
        for (int i = 2; i < 4; i++) {
            CFTypeRef value = CFArrayGetValueAtIndex(values, i);
            unsigned flag = i == 2 ? HM_WIN_MINIMIZED : HM_WIN_FULLSCREEN;
            if (value == kCFBooleanTrue) info->flags |= flag;
            if (value == kCFBooleanFalse) info->flags &= ~flag;
        }
    }
    CFRelease(values);
    return ok;
}

static bool matches_frame(hm_window_info i, hm_frame f) {
    return i.x == f.x && i.y == f.y && i.w == f.w && i.h == f.h;
}

static void arm_settle(App *a, int64_t delay);

// For some hundred milliseconds around native fullscreen, a window is neither in AXWindows nor on
// screen. Its app shows a picture of it meanwhile.
#define TRANSITION_NS (2 * NSEC_PER_SEC)
static bool in_transition(const Window *w, uint64_t now) {
    return w->fullscreen_at && now - w->fullscreen_at < TRANSITION_NS;
}

static void publish_info(Window *w, hm_window_info now, bool written, bool dragging) {
    hm_window_info old = w->info;
    bool moved = now.x != old.x || now.y != old.y;
    bool resized = now.w != old.w || now.h != old.h;
    if (resized || ((now.flags ^ old.flags) & HM_WIN_FULLSCREEN)) {
        w->radius_at = hm_now_ns() + SETTLE_NS;
        if (!w->app->settling) arm_settle(w->app, SETTLE_NS);
    }
    if ((now.flags ^ old.flags) & HM_WIN_FULLSCREEN) w->fullscreen_at = hm_now_ns();
    bool self = written || (!dragging && hm_now_ns() < w->suppress_until);
    if (!self || matches_frame(now, w->applied)) w->suppress_until = 0;
    if (!self && (moved || resized)) {
        w->applied.wid = 0;
        w->settle_at = 0;
    }
    os_unfair_lock_lock(&lock);
    w->info = now;
    if (!w->app->stopped && (written || moved || resized)) {
        os_unfair_lock_unlock(&lock);
        (written ? hm_border_frame_applied : hm_border_frame_observed)(now.wid, now.x, now.y, now.w, now.h);
        os_unfair_lock_lock(&lock);
    }
    if (!w->app->stopped) {
        dragging = dragging && pressed == now.wid;
        if (!self && dragging && (moved || resized)) dragged = true;
        if ((now.flags ^ old.flags) & HM_WIN_MINIMIZED)
            emit(w, now.flags & HM_WIN_MINIMIZED ? HM_EV_WINDOW_MINIMIZED : HM_EV_WINDOW_DEMINIMIZED, 0);
        if ((now.flags ^ old.flags) & HM_WIN_FULLSCREEN)
            emit(w, HM_EV_NATIVE_FULLSCREEN, !!(now.flags & HM_WIN_FULLSCREEN));
        if (!self && moved) emit(w, HM_EV_WINDOW_MOVED, dragging);
        if (!self && resized) emit(w, HM_EV_WINDOW_RESIZED, dragging);
    }
    os_unfair_lock_unlock(&lock);
}

static AXError set_value(Window *w, CFStringRef attr, AXValueType type, const void *value) {
    AXValueRef v = AXValueCreate(type, value);
    AXError result = AXUIElementSetAttributeValue(w->ax, attr, v);
    CFRelease(v);
    return result;
}

static bool same_frame(hm_frame a, hm_frame b) {
    return a.wid == b.wid && a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

static bool changed(Window *w, hm_frame f) {
    // Repeating a clamped request cannot improve its result.
    return !same_frame(w->applied, f) && !matches_frame(w->info, f);
}

static bool still_current(Window *w, hm_frame f) {
    os_unfair_lock_lock(&lock);
    bool current = !w->app->stopped && same_frame(w->frame, f) && pressed != f.wid;
    os_unfair_lock_unlock(&lock);
    return current;
}

static bool on_display(double x, double y) {
    CGDirectDisplayID display;
    uint32_t count = 0;
    return !CGGetDisplaysWithPoint(CGPointMake(x, y), 1, &display, &count) && count;
}

static bool center_visible(double x, double y, CGSize size) {
    return on_display(x + size.width / 2, y + size.height / 2);
}

// Where another display continues below, macOS holds on to the bottom edge of a window: it
// ignores a smaller height that ends less than 24 points above the edge of the display. It
// accepts one that ends higher up, and from there also the height that it ignored.
#define STICKY 24

// The height to pass through on the way to f, or 0 when f does not end in that strip.
static double sticky_detour(hm_frame f, CGRect display) {
    double above = CGRectGetMaxY(display) - f.y - f.h;
    if (above < 0 || above >= STICKY || f.h <= 2 * STICKY) return 0;
    return f.h + above - STICKY - 1;
}

// The display with the bottom edge of f, when another one continues below it. A terminal that
// rounds its height up looks the same, and the way round would make it flash after every motion.
static bool display_under(hm_frame f, CGRect *bounds) {
    CGDirectDisplayID display, below;
    uint32_t count = 0;
    CGPoint bottom = {f.x + f.w / 2, f.y + f.h - 1};
    if (CGGetDisplaysWithPoint(bottom, 1, &display, &count) || !count) return false;
    *bounds = CGDisplayBounds(display);
    bottom.y = CGRectGetMaxY(*bounds) + 1;
    return !CGGetDisplaysWithPoint(bottom, 1, &below, &count) && count;
}

static void arm_settle(App *a, int64_t delay) {
    a->settling = true;
    dispatch_source_set_timer(a->settle, dispatch_time(DISPATCH_TIME_NOW, delay),
                              DISPATCH_TIME_FOREVER, NSEC_PER_MSEC);
}

// Asks again when a request for the keyboard changed nothing at all. If anything else has it
// by now, that was the choice of the user or of the app.
static void confirm_focus(Window *w) {
    App *a = w->app;
    os_unfair_lock_lock(&lock);
    bool wanted = !a->stopped && wanted_focus == w->info.wid && focus_tries < FOCUS_TRIES;
    bool front = active == a->pid, unmoved = active == before_app;
    // The app has said so already.
    if (front && focused == w->info.wid) wanted = false;
    uint32_t before = before_window, asked = before_wanted;
    os_unfair_lock_unlock(&lock);
    if (!wanted || (!unmoved && !front)) return;
    if (front) {
        uint32_t key = 0;
        AXUIElementRef ax = copy_attr(a->ax, kAXFocusedWindowAttribute);
        if (!ax) return;
        _AXUIElementGetWindow(ax, &key);
        CFRelease(ax);
        if (key == w->info.wid || (key != before && key != asked)) return;
    }
    os_unfair_lock_lock(&lock);
    if (!a->stopped && wanted_focus == w->info.wid) {
        focus_tries++;
        request(w, w->below ? MAKE_KEY | BELOW : MAKE_KEY);
    }
    os_unfair_lock_unlock(&lock);
}

static void refuse(Window *w, CGSize asked, hm_window_info now) {
    w->refused = asked;
    w->kept = CGSizeMake(now.w, now.h);
}

// What the window made of a write in settle_positions.
static void read_back(Window *w, hm_window_info *now) {
    w->suppress_until = hm_now_ns() + SETTLE_NS;
    if (read_info(w, now)) return;
    os_unfair_lock_lock(&lock);
    if (!w->app->stopped) request(w, GEOMETRY);
    os_unfair_lock_unlock(&lock);
}

// The app queue owns the deadlines. One timer covers all its windows, and
// disappearing windows need no cancellation or retained callback context.
static void settle_positions(App *a, bool flush) {
    uint64_t next = UINT64_MAX;
    for (Window *w = a->windows; w; w = w->next) {
        if (!flush && w->radius_at) {
            if (w->radius_at > hm_now_ns()) {
                if (w->radius_at < next) next = w->radius_at;
            } else {
                w->radius_at = 0;
                refresh_corners(w->info.wid);
            }
        }
        if (!flush && w->confirm_at) {
            if (w->confirm_at > hm_now_ns()) {
                if (w->confirm_at < next) next = w->confirm_at;
            } else {
                w->confirm_at = 0;
                confirm_focus(w);
            }
        }
        if (!w->settle_at) continue;
        if (!flush && w->settle_at > hm_now_ns()) {
            if (w->settle_at < next) next = w->settle_at;
            continue;
        }
        w->settle_at = 0;
        hm_frame f = w->applied;
        os_unfair_lock_lock(&lock);
        bool held = pressed == w->info.wid;
        bool current = !a->stopped && (held || same_frame(w->frame, f));
        os_unfair_lock_unlock(&lock);
        if (!current) continue;
        hm_window_info now = w->info;
        if (!read_info(w, &now)) {
            if (!flush && w->retries++ < 2) {
                w->settle_at = hm_now_ns() + SETTLE_NS;
                if (w->settle_at < next) next = w->settle_at;
            } else w->applied.wid = 0;
            continue;
        }
        w->retries = 0;
        bool dragging = held && !matches_frame(now, f);
        CGRect display;
        if (w->stuck && !held && now.h > f.h && display_under(f, &display) && still_current(w, f)) {
            CGSize s = {f.w, sticky_detour(f, display)};
            if (s.height) {
                set_value(w, kAXSizeAttribute, kAXValueCGSizeType, &s);
                s.height = f.h;
                set_value(w, kAXSizeAttribute, kAXValueCGSizeType, &s);
                read_back(w, &now);
                if (now.h > f.h) refuse(w, s, now); // It was not the edge.
            }
        } else if (w->ask_again && !held && w->refused.width == f.w && w->refused.height == f.h &&
                   still_current(w, f)) {
            // The motion did not repeat the size, and the app may only have been busy.
            set_value(w, kAXSizeAttribute, kAXValueCGSizeType, &w->refused);
            read_back(w, &now);
            w->kept = CGSizeMake(now.w, now.h);
        }
        w->stuck = w->ask_again = false;
        if (!dragging && (now.x != f.x || now.y != f.y) &&
            center_visible(f.x, f.y, CGSizeMake(f.w, f.h)) && still_current(w, f)) {
            CGPoint p = {f.x, f.y};
            set_value(w, kAXPositionAttribute, kAXValueCGPointType, &p);
            read_back(w, &now);
        }
        publish_info(w, now, !dragging, dragging);
    }
    if (next != UINT64_MAX) {
        uint64_t now = hm_now_ns();
        arm_settle(a, next > now ? next - now : 0);
    }
}

static void settle_timer(void *ctx) {
    App *a = ctx;
    // Drain all queued frames before reading any of this app's windows.
    dispatch_source_merge_data(a->work, SETTLE);
}

// A press may have arrived while the first half of a move + resize was in AX.
static bool interrupted(Window *w) {
    os_unfair_lock_lock(&lock);
    bool held = defer_frame(w);
    os_unfair_lock_unlock(&lock);
    return held;
}

// A terminal keeps to whole characters. Asking it again on every frame costs three more calls.
static bool resizes(const Window *w, hm_frame f) {
    hm_window_info i = w->info;
    if (i.w == f.w && i.h == f.h) return false;
    return w->refused.width != f.w || w->refused.height != f.h || w->kept.width != i.w || w->kept.height != i.h;
}

// An accepted move. Chromium can block the next AX read for a full display refresh, so this
// follows the accepted position until the last frame has settled.
static void follow_move(Window *w, hm_frame f) {
    hm_window_info now = w->info;
    w->applied = f;
    w->retries = 0;
    w->settle_at = hm_now_ns() + SETTLE_NS;
    if (!w->app->settling) arm_settle(w->app, SETTLE_NS);
    now.x = f.x;
    now.y = f.y;
    publish_info(w, now, true, false);
}

// moved: slide_together has sent the position already.
static void apply(Window *w, hm_frame f, bool moved) {
    hm_window_info i = w->info;
    bool move = i.x != f.x || i.y != f.y;
    bool size = resizes(w, f);
    CGPoint p = {f.x, f.y};
    CGSize s = {f.w, f.h};
    // AppKit can silently refuse to shrink a parked window. Only shrink
    // before moving if the smaller frame would still be on a display.
    AXError resize = 0, position = moved ? w->moved : 0;
    bool size_last = size, paused = false;
    if (size && move && (f.w < i.w || f.h < i.h)) {
        CGSize smaller = {fmin(i.w, f.w), fmin(i.h, f.h)};
        if (center_visible(i.x, i.y, smaller)) {
            resize = set_value(w, kAXSizeAttribute, kAXValueCGSizeType, &smaller);
            size_last = !CGSizeEqualToSize(smaller, s);
            paused = interrupted(w);
        }
    }
    if (move && !paused && !moved) {
        position = set_value(w, kAXPositionAttribute, kAXValueCGPointType, &p);
        if (size_last) paused = interrupted(w);
    }
    if (size_last && !paused) resize = set_value(w, kAXSizeAttribute, kAXValueCGSizeType, &s);

    hm_window_info now = i;
    if (!size && !position) {
        follow_move(w, f);
        return;
    }
    w->settle_at = 0;
    bool valid = read_info(w, &now);
    if (valid && size && !paused && !matches_frame(now, f) && center_visible(now.x, now.y, s)) {
        // Retry a refused size once at the new position. Resizing can also
        // shift the origin. Publish only the final, possibly clamped frame.
        if ((now.w != f.w || now.h != f.h) && still_current(w, f)) {
            resize = set_value(w, kAXSizeAttribute, kAXValueCGSizeType, &s);
            valid = read_info(w, &now);
            size_last = true;
        }
        if (valid && size_last && (now.x != f.x || now.y != f.y) && still_current(w, f)) {
            position = set_value(w, kAXPositionAttribute, kAXValueCGPointType, &p);
            valid = read_info(w, &now);
        }
    }
    // AX notifications are asynchronous and carry no origin. Record the actual
    // result, including app size constraints, before processing notifications.
    w->applied = f;
    if (paused || !valid || position || resize) w->applied.wid = 0;
    CGRect display;
    w->stuck = w->applied.wid && size && now.h > f.h && now.h == i.h &&
               display_under(f, &display) && sticky_detour(f, display) > 0;
    // AppKit cuts a window off at the edge of the screen, and a parked one refuses most sizes. Only
    // where the whole window has room does the answer hold for other places too.
    w->ask_again = w->applied.wid && size && !w->stuck && (now.w != f.w || now.h != f.h) &&
                   on_display(now.x, now.y) && on_display(now.x + f.w - 1, now.y + f.h - 1);
    refuse(w, w->ask_again ? s : CGSizeZero, now);
    if (w->stuck || w->ask_again) {
        // The detour shows for a moment, so it waits for the last frame of an animation.
        w->settle_at = hm_now_ns() + SETTLE_NS;
        if (!w->app->settling) arm_settle(w->app, SETTLE_NS);
    }
    // Some clients acknowledge AX before moving, or resize in several steps.
    // Stop filtering at the requested frame or after two AX timeout intervals.
    w->suppress_until = hm_now_ns() + 80 * NSEC_PER_MSEC;
    if (valid) publish_info(w, now, true, false);
    // AX can time out after accepting a write. Recheck before retrying, and
    // always use the newest target if the caller replaced it in the meantime.
    if ((position == kAXErrorCannotComplete || resize == kAXErrorCannotComplete) && w->retries < 4) {
        w->retries++;
        os_unfair_lock_lock(&lock);
        if (!w->app->stopped) request(w, GEOMETRY | FRAME);
        os_unfair_lock_unlock(&lock);
    } else {
        w->retries = 0;
    }
}

static void release_window(Window *w) {
    CFRelease(w->ax);
    if (w->title) CFRelease(w->title);
    free(w);
}

static void remove_window(Window *w) {
    App *a = w->app;
    os_unfair_lock_lock(&lock);
    Window **link = &a->windows;
    while (*link != w) link = &(*link)->next;
    *link = w->next;
    if (!a->stopped) {
        emit(w, HM_EV_WINDOW_DESTROYED, 0);
        if (focused == w->info.wid) focus_changed(0);
    }
    os_unfair_lock_unlock(&lock);
    release_window(w);
}

static void update_title(Window *w) {
    CFStringRef title = copy_attr(w->ax, kAXTitleAttribute);
    if (!title) return;
    os_unfair_lock_lock(&lock);
    CFStringRef old = w->title;
    w->title = title;
    if (!w->app->stopped && (!old || !CFEqual(old, title))) emit(w, HM_EV_TITLE_CHANGED, 0);
    os_unfair_lock_unlock(&lock);
    if (old) CFRelease(old);
}

static bool discover(App *a, AXUIElementRef ax, uint32_t *found);

// Hidden apps can expose incomplete window attributes. Unhide schedules a scan.
static bool can_discover(App *a) {
    os_unfair_lock_lock(&lock);
    bool ready = !a->hidden && !a->stopped;
    os_unfair_lock_unlock(&lock);
    return ready;
}

typedef struct {
    App *app;
    AXUIElementRef ax;
    bool destroyed;
} WindowNotice;

static void window_notice(void *ctx) {
    WindowNotice *event = ctx;
    App *a = event->app;
    if (event->destroyed) {
        for (Window *w = a->windows; w; w = w->next) {
            if (CFEqual(w->ax, event->ax)) {
                remove_window(w);
                break;
            }
        }
    } else if (can_discover(a)) {
        discover(a, event->ax, NULL);
        dispatch_source_merge_data(a->work, SCAN);
    }
    CFRelease(event->ax);
    free(event);
}

static void observe(AXObserverRef observer, AXUIElementRef ax, CFStringRef name, void *context) {
    App *a = context;
    (void)observer;
    bool destroyed = CFEqual(name, kAXUIElementDestroyedNotification);
    if (destroyed || CFEqual(name, kAXWindowCreatedNotification) || CFEqual(name, kAXSheetCreatedNotification)) {
        // Serialize destruction behind discovery, even if it arrives between
        // subscribing to the element and publishing it in the window list.
        WindowNotice *event = malloc(sizeof *event);
        *event = (WindowNotice){a, CFRetain(ax), destroyed};
        dispatch_async_f(a->queue, event, window_notice);
    } else if (CFEqual(name, kAXFocusedWindowChangedNotification) ||
               CFEqual(name, kAXMainWindowChangedNotification)) {
        hm_border_stack_dirty();
        dispatch_source_merge_data(a->work, SCAN);
    } else {
        os_unfair_lock_lock(&lock);
        for (Window *w = a->windows; w; w = w->next) {
            if (!CFEqual(w->ax, ax)) continue;
            if (CFEqual(name, kAXTitleChangedNotification)) request(w, TITLE);
            else if (CFEqual(name, kAXWindowMovedNotification) || CFEqual(name, kAXWindowResizedNotification))
                request(w, MOTION);
            else request(w, GEOMETRY);
            break;
        }
        os_unfair_lock_unlock(&lock);
    }
}

static bool watch(App *a, AXUIElementRef ax, CFStringRef name) {
    AXError err = AXObserverAddNotification(a->observer, ax, name, a);
    return !err || err == kAXErrorNotificationAlreadyRegistered ||
           err == kAXErrorNotificationUnsupported;
}

static bool window_role(CFStringRef role) {
    return role && (CFEqual(role, kAXWindowRole) || CFEqual(role, kAXSheetRole));
}

static bool browser_bundle(CFStringRef bundle) {
    if (!bundle) return false;
    return CFStringHasPrefix(bundle, CFSTR("com.brave.Browser")) ||
           CFStringHasPrefix(bundle, CFSTR("com.google.Chrome")) ||
           CFStringHasPrefix(bundle, CFSTR("com.microsoft.edgemac")) ||
           CFEqual(bundle, CFSTR("org.chromium.Chromium")) ||
           CFEqual(bundle, CFSTR("org.mozilla.firefox")) ||
           CFEqual(bundle, CFSTR("com.apple.Safari")) ||
           CFEqual(bundle, CFSTR("company.thebrowser.Browser")) ||
           CFEqual(bundle, CFSTR("com.vivaldi.Vivaldi"));
}

static bool browser_panel(bool sheet, CFStringRef subrole, uint32_t flags) {
    if (sheet || (flags & HM_WIN_STANDARD)) return false;
    if (subrole && CFEqual(subrole, kAXDialogSubrole)) return false;
    // Link previews and suggestion lists can have their own window ID without window controls.
    return !(flags & HM_WIN_RESIZABLE) || !(flags & HM_WIN_DIALOG);
}

static bool discover(App *a, AXUIElementRef ax, uint32_t *found) {
    uint32_t wid = 0;
    if (_AXUIElementGetWindow(ax, &wid) || !wid) return false;
    for (Window *w = a->windows; w; w = w->next)
        if (w->info.wid == wid) {
            if (found) *found = wid;
            return true;
        }
    CFTypeRef kind = NULL;
    AXError kind_error = AXUIElementCopyAttributeValue(ax, kAXRoleAttribute, &kind);
    if (!kind) return kind_error == kAXErrorAttributeUnsupported;
    bool sheet = CFEqual(kind, kAXSheetRole);
    bool window = window_role(kind);
    CFRelease(kind);
    if (!window) return true;
    Window *w = calloc(1, sizeof *w);
    w->app = a;
    w->ax = CFRetain(ax);
    w->info = (hm_window_info){.pid = a->pid, .wid = wid};
    if (!read_info(w, &w->info)) {
        release_window(w);
        return false;
    }
    CFStringRef role = NULL;
    if (unavailable(AXUIElementCopyAttributeValue(ax, kAXSubroleAttribute, (CFTypeRef *)&role)) ||
        !classify(w, role, sheet) || !capability(w, kAXSizeAttribute, HM_WIN_RESIZABLE) ||
        !capability(w, kAXPositionAttribute, HM_WIN_MOVABLE)) {
        if (role) CFRelease(role);
        release_window(w);
        return false;
    }
    if (browser_bundle(a->bundle) && browser_panel(sheet, role, w->info.flags)) {
        CFTypeRef modal = NULL, identifier = NULL;
        AXError m = AXUIElementCopyAttributeValue(ax, kAXModalAttribute, &modal);
        AXError id_error = AXUIElementCopyAttributeValue(ax, kAXIdentifierAttribute, &identifier);
        bool file = identifier && (CFEqual(identifier, CFSTR("open-panel")) || CFEqual(identifier, CFSTR("save-panel")));
        bool skip = modal != kCFBooleanTrue && !file;
        if (identifier) CFRelease(identifier);
        if (modal) CFRelease(modal);
        bool retry = unavailable(m) || unavailable(id_error);
        if (skip || retry) {
            if (role) CFRelease(role);
            release_window(w);
            return !retry;
        }
    }
    w->quick_look = role && CFEqual(role, CFSTR("Quick Look"));
    AXError title = AXUIElementCopyAttributeValue(ax, kAXTitleAttribute, (CFTypeRef *)&w->title);
    bool candidate = role && CFEqual(role, kAXSystemDialogSubrole) &&
                     a->bundle && CFEqual(a->bundle, CFSTR("com.superlogical.rex"));
    if (role) CFRelease(role);
    // Rex owns an empty companion panel. Moving it separately leaves a stray ring.
    if (candidate) {
        if (unavailable(title)) {
            release_window(w);
            return false;
        }
        if (w->title && !CFStringGetLength(w->title)) {
            CFTypeRef modal = NULL;
            CFIndex children = -1;
            AXError m = AXUIElementCopyAttributeValue(ax, kAXModalAttribute, &modal);
            AXError c = AXUIElementGetAttributeValueCount(ax, kAXChildrenAttribute, &children);
            bool skip = !m && !c && modal == kCFBooleanFalse && children == 0;
            if (modal) CFRelease(modal);
            if (skip || unavailable(m) || unavailable(c)) {
                release_window(w);
                return skip;
            }
        }
    }
    if (!watch(a, ax, kAXUIElementDestroyedNotification)) {
        release_window(w);
        return false;
    }
    w->radius = -1;
    watch(a, ax, kAXTitleChangedNotification);
    os_unfair_lock_lock(&lock);
    if (a->hidden || a->stopped) {
        os_unfair_lock_unlock(&lock);
        release_window(w);
        return false;
    }
    w->next = a->windows;
    a->windows = w;
    emit(w, HM_EV_WINDOW_CREATED, 0);
    os_unfair_lock_unlock(&lock);
    refresh_corners(wid);
    if (found) *found = wid;
    return true;
}

enum { RETRIES = 7 };

static void retry_later(App *a) {
    if (a->retries < RETRIES) a->retries++;
    dispatch_source_set_timer(a->retry, dispatch_time(DISPATCH_TIME_NOW, (25LL << a->retries) * NSEC_PER_MSEC),
                              DISPATCH_TIME_FOREVER, 10 * NSEC_PER_MSEC);
}

static void set_away(Window *w, bool away) {
    if (w->away == away) return;
    os_unfair_lock_lock(&lock);
    w->away = away;
    if (!w->app->stopped) emit(w, HM_EV_WINDOW_AWAY, away);
    os_unfair_lock_unlock(&lock);
}

// AppKit removes inactive native tabs from AXWindows without destroying the
// element. Keep visible sheets and newly created windows omitted from that list.
// AXWindows also leaves out every window on a Space that does not show. Those still exist, and
// taking them for closed would lose their workspace and their tile. before: the Spaces when the
// list was made, NULL while they were changing.
static bool reconcile(App *a, CFArrayRef list, const Shown *before) {
    Shown shown;
    bool settled = true;
    CFArrayRef visible = NULL;
    bool complete = true;
    CFRange range = CFRangeMake(0, CFArrayGetCount(list));
    for (Window *w = a->windows, *next; w; w = next) {
        next = w->next;
        if (CFArrayContainsValue(list, range, w->ax)) {
            set_away(w, false);
            continue;
        }
        if (!visible) {
            os_unfair_lock_lock(&lock);
            bool hidden = a->hidden || a->stopped;
            os_unfair_lock_unlock(&lock);
            if (hidden) return true;
            CFTypeRef value = NULL;
            AXError err = AXUIElementCopyAttributeValue(a->ax, kAXHiddenAttribute, &value);
            hidden = value == kCFBooleanTrue;
            if (value) CFRelease(value);
            if (unavailable(err)) return false;
            if (hidden) return true;
            // In the middle of a change, the list and the window server can mean different Spaces.
            // Nothing is taken for closed then, and another scan follows.
            settled = read_shown(&shown) && before && same_shown(before, &shown);
            if (a->retries >= RETRIES) settled = true;
            if (!settled) complete = false;
            visible = CGWindowListCreate(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
            if (!visible) return false;
        }
        if (CFArrayContainsValue(visible, CFRangeMake(0, CFArrayGetCount(visible)),
                                 (const void *)(uintptr_t)w->info.wid)) {
            set_away(w, false);
            continue;
        }
        if (on_other_space(w->info.wid, &shown)) {
            set_away(w, true);
            continue;
        }
        if (!settled) continue;
        if (in_transition(w, hm_now_ns())) {
            complete = false;
            continue;
        }
        CFTypeRef minimized = NULL;
        AXError err = AXUIElementCopyAttributeValue(w->ax, kAXMinimizedAttribute, &minimized);
        bool keep = minimized == kCFBooleanTrue;
        if (minimized) CFRelease(minimized);
        if (err == kAXErrorCannotComplete) complete = false;
        else if (!keep) remove_window(w);
    }
    if (visible) CFRelease(visible);
    return complete;
}

static bool scan(App *a) {
    if (!a->observer) {
        AXObserverRef observer;
        if (AXObserverCreate(a->pid, observe, &observer)) return false;
        os_unfair_lock_lock(&lock);
        a->observer = observer;
        if (!a->stopped)
            CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), kCFRunLoopDefaultMode);
        os_unfair_lock_unlock(&lock);
    }
    CFStringRef notifications[] = {
        kAXWindowCreatedNotification, kAXFocusedWindowChangedNotification, kAXSheetCreatedNotification,
        kAXMainWindowChangedNotification,
        kAXWindowMovedNotification, kAXWindowResizedNotification, kAXWindowMiniaturizedNotification,
        kAXWindowDeminiaturizedNotification
    };
    bool complete = true;
    if (!a->subscribed) {
        for (size_t i = 0; i < sizeof notifications / sizeof *notifications; ++i)
            if (!watch(a, a->ax, notifications[i])) complete = false;
        a->subscribed = complete;
    }
    Shown before;
    bool still = read_shown(&before);
    CFArrayRef list = copy_attr(a->ax, kAXWindowsAttribute);
    if (!list) return false;
    if (!CFArrayGetCount(list) && a->retries < 2) complete = false;
    for (CFIndex i = 0; i < CFArrayGetCount(list); i++)
        if (!discover(a, CFArrayGetValueAtIndex(list, i), NULL)) complete = false;
    if (!reconcile(a, list, still ? &before : NULL)) complete = false;
    CFRelease(list);
    return complete;
}

static bool in_front(App *a) {
    os_unfair_lock_lock(&lock);
    bool front = !a->stopped && active == a->pid;
    os_unfair_lock_unlock(&lock);
    return front;
}

// Takes over ax, the answer of the app to which window has the keyboard.
static bool take_focus(App *a, AXUIElementRef ax, AXError err) {
    if (err == kAXErrorCannotComplete) return false;
    uint32_t wid = 0;
    bool complete = !ax || discover(a, ax, &wid);
    if (ax) CFRelease(ax);
    if (!complete || (!err && !ax)) return false;
    if (ax && !wid) return true;
    os_unfair_lock_lock(&lock);
    if (!a->stopped && active == a->pid) focus_changed(wid);
    os_unfair_lock_unlock(&lock);
    return true;
}

static bool update_focus(App *a) {
    if (!in_front(a) || !a->observer) return true;
    AXUIElementRef ax = NULL;
    AXError err = AXUIElementCopyAttributeValue(a->ax, kAXFocusedWindowAttribute, (CFTypeRef *)&ax);
    return take_focus(a, ax, err);
}

// The same without holding up the frames: the question waits on the side queue.
typedef struct {
    App *app;
    AXUIElementRef ax;
    AXError err;
} Answer;

static void focus_answered(void *ctx) {
    Answer *answer = ctx;
    answer->app->asking = false;
    take_focus(answer->app, answer->ax, answer->err);
    free(answer);
}

static void ask_focus(void *ctx) {
    App *a = ctx;
    Answer *answer = calloc(1, sizeof *answer);
    answer->app = a;
    answer->err = kAXErrorCannotComplete;
    if (in_front(a))
        answer->err = AXUIElementCopyAttributeValue(a->ax, kAXFocusedWindowAttribute, (CFTypeRef *)&answer->ax);
    dispatch_async_f(a->queue, answer, focus_answered);
}

static void retry_scan(void *ctx) {
    App *a = ctx;
    dispatch_source_merge_data(a->work, SCAN);
}

static OSStatus (*front_process)(ProcessSerialNumber *, uint32_t, uint32_t);
static OSStatus (*post_record)(ProcessSerialNumber *, const void *);

static bool process_number(pid_t pid, ProcessSerialNumber *psn) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return GetProcessForPID(pid, psn) == noErr;
#pragma clang diagnostic pop
}

// Target the key window without raising its siblings. Keep the synthetic
// pointer outside all displays so event taps can distinguish these records.
static bool make_key(ProcessSerialNumber *psn, uint32_t wid) {
    uint8_t record[248] = {[4] = 248, [58] = 16};
    double outside = -1000000;
    for (int i = 0; i < 4; i++) memcpy(record + 16 + 8*i, &outside, sizeof outside);
    memcpy(record + 60, &wid, sizeof wid);
    record[8] = 1;
    OSStatus down = post_record(psn, record);
    record[8] = 2;
    return !post_record(psn, record) && !down;
}

// Tells an app that one of its windows is active now, or no longer.
static bool set_active(ProcessSerialNumber *psn, uint32_t wid, bool on) {
    uint8_t record[248] = {[4] = 248, [8] = 13, [138] = on ? 1 : 2};
    memcpy(record + 60, &wid, sizeof wid);
    return !post_record(psn, record);
}

// What to do with a window. It is carried out on the side queue and can outlive the window.
typedef struct {
    App *app;
    AXUIElementRef ax;
    uint32_t wid;
    unsigned flags;
} Order;

static bool still_wanted(const Order *o) {
    os_unfair_lock_lock(&lock);
    bool wanted = !o->app->stopped && wanted_focus == o->wid;
    os_unfair_lock_unlock(&lock);
    return wanted;
}

static void focus_window(const Order *o, bool below) {
    ProcessSerialNumber psn;
    uint32_t wid = o->wid;
    if (!still_wanted(o)) return;
    bool known = front_process && post_record && process_number(o->app->pid, &psn);
    if (known && below) {
        // Inside one app only a raise moves the keyboard, unless its windows are told in turn.
        os_unfair_lock_lock(&lock);
        uint32_t key = active == o->app->pid && focused != wid ? focused : 0;
        os_unfair_lock_unlock(&lock);
        if (key && set_active(&psn, key, false)) {
            // Some apps mix up the two when they come at once.
            usleep(2000);
            set_active(&psn, wid, true);
        }
    }
    bool single = known && !front_process(&psn, wid, 0x200) && make_key(&psn, wid);
    if (!single && still_wanted(o))
        AXUIElementSetAttributeValue(o->app->ax, kAXFrontmostAttribute, kCFBooleanTrue);
    // The two calls below bring the window to the front.
    if (single && below) return;
    if (still_wanted(o)) AXUIElementSetAttributeValue(o->ax, kAXMainAttribute, kCFBooleanTrue);
    if (still_wanted(o)) AXUIElementPerformAction(o->ax, kAXRaiseAction);
}

static void raise_only(const Order *o) {
    os_unfair_lock_lock(&lock);
    uint32_t key = active == o->app->pid ? focused : 0;
    os_unfair_lock_unlock(&lock);
    ProcessSerialNumber psn;
    if (!key || key == o->wid) {
        AXUIElementPerformAction(o->ax, kAXRaiseAction);
        return;
    }
    // In the active app AXRaise also transfers the keyboard. Bracket it with
    // window-local activation records, leaving the front process unchanged.
    if (!post_record || !process_number(o->app->pid, &psn)) return;
    if (!set_active(&psn, key, false)) return;
    AXUIElementPerformAction(o->ax, kAXRaiseAction);
    set_active(&psn, key, true);
    make_key(&psn, key);
}

static void drop(Order *o) {
    CFRelease(o->ax);
    free(o);
}

static void carry_out(void *ctx) {
    Order *o = ctx;
    if (o->flags & CLOSE) {
        AXUIElementRef button = copy_attr(o->ax, kAXCloseButtonAttribute);
        if (button) {
            AXUIElementPerformAction(button, kAXPressAction);
            CFRelease(button);
        }
    } else {
        if (o->flags & (MINIMIZE | RESTORE))
            AXUIElementSetAttributeValue(o->ax, kAXMinimizedAttribute,
                                         o->flags & MINIMIZE ? kCFBooleanTrue : kCFBooleanFalse);
        if (o->flags & MAKE_KEY) focus_window(o, o->flags & BELOW);
        else if (o->flags & RAISE) raise_only(o);
        if (o->flags & (MAKE_KEY | RAISE)) {
            hm_border_raised(o->wid);
            hm_border_stack_dirty();
        }
    }
    drop(o);
}

static void confirm_later(Window *w) {
    w->confirm_at = hm_now_ns() + CONFIRM_NS;
    if (!w->app->settling) arm_settle(w->app, CONFIRM_NS);
}

static void act(Window *w, unsigned flags) {
    if (flags & (MINIMIZE | RESTORE) && !!(flags & MINIMIZE) == !!(w->info.flags & HM_WIN_MINIMIZED))
        flags &= ~(MINIMIZE | RESTORE);
    if (flags & MAKE_KEY) {
        w->below = flags & BELOW;
        confirm_later(w);
    }
    Order *o = malloc(sizeof *o);
    *o = (Order){w->app, (AXUIElementRef)CFRetain(w->ax), w->info.wid, flags};
    if (!on_side(w->app, o, carry_out)) drop(o);
}

// Takes the frame that is due now. False when there is none, or the mouse holds the window.
static bool take_frame(Window *w) {
    os_unfair_lock_lock(&lock);
    w->goal = w->frame;
    w->pending &= ~FRAME;
    bool ready = !w->app->stopped && !defer_frame(w);
    os_unfair_lock_unlock(&lock);
    return ready && changed(w, w->goal);
}

static void slide(void *windows, size_t i) {
    Window *w = ((Window **)windows)[i];
    CGPoint p = {w->goal.x, w->goal.y};
    w->moved = set_value(w, kAXPositionAttribute, kAXValueCGPointType, &p);
}

// Chromium answers a move at once, but then waits up to a display refresh for the window server
// before it takes the next one. Moves that are there by then share that wait. One by one, two
// windows of a browser would get every second refresh each, and never the same one.
static unsigned slide_together(App *a) {
    enum { MOST = 32 };
    Window *windows[MOST];
    unsigned n = 0;
    for (Window *w = a->windows; w && n < MOST; w = w->next)
        if (w->due && !resizes(w, w->goal)) windows[n++] = w;
    if (n < 2) return 0;
    dispatch_apply_f(n, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), windows, slide);
    for (unsigned i = 0; i < n; i++) {
        Window *w = windows[i];
        w->due = false;
        if (w->moved) apply(w, w->goal, true);
        else follow_move(w, w->goal);
    }
    return n;
}

// With this attribute on, AppKit animates every move by itself. True when it has to go back on.
static bool pause_enhanced(App *a) {
    uint64_t now = hm_now_ns();
    if (now >= a->enhanced_until) {
        CFTypeRef value = copy_attr(a->ax, CFSTR("AXEnhancedUserInterface"));
        a->enhanced = value == kCFBooleanTrue;
        if (value) CFRelease(value);
    }
    a->enhanced_until = now + SETTLE_NS;
    return a->enhanced && !AXUIElementSetAttributeValue(a->ax, CFSTR("AXEnhancedUserInterface"), kCFBooleanFalse);
}

static unsigned write_frames(App *a) {
    bool enhanced = pause_enhanced(a);
    // That read can be slow, and it must not commit us to a superseded frame.
    for (Window *w = a->windows; w; w = w->next) w->due = w->due && take_frame(w);
    a->written_at = hm_now_ns();
    unsigned writes = slide_together(a);
    for (Window *w = a->windows; w; w = w->next) {
        bool due = w->due && take_frame(w);
        w->due = false;
        if (!due) continue;
        a->written_at = hm_now_ns();
        apply(w, w->goal, false);
        writes++;
    }
    if (enhanced) AXUIElementSetAttributeValue(a->ax, CFSTR("AXEnhancedUserInterface"), kCFBooleanTrue);
    return writes;
}

static void drain(void *ctx) {
    App *a = ctx;
#ifdef HM_WINDOW_TEST
    uint64_t start = hm_now_ns();
#endif
    unsigned writes = 0;
    bool frames = false;
    for (Window *w = a->windows; w; w = w->next) {
        os_unfair_lock_lock(&lock);
        unsigned flags = w->pending;
        w->pending = 0;
        if ((flags & FRAME) && defer_frame(w)) flags &= ~FRAME;
        hm_frame f = w->frame;
        bool stop = a->stopped;
        bool dragging = (flags & MOTION) && pressed == w->info.wid;
        os_unfair_lock_unlock(&lock);
        if (stop) return;
        if (flags & RECHECK) {
            // macOS moved windows for its own reasons. Nothing known about this one holds.
            w->applied.wid = 0;
            w->refused = CGSizeZero;
            w->suppress_until = w->settle_at = 0;
        }
        if ((flags & GEOMETRY) || ((flags & MOTION) && (!w->settle_at || dragging))) {
            hm_window_info now = w->info;
            if (read_info(w, &now)) publish_info(w, now, false, dragging);
            else w->applied.wid = 0;
        }
        if (flags & TITLE) update_title(w);
        if (flags & CONFIRM) confirm_later(w);
        w->due = (flags & FRAME) && changed(w, f);
        frames |= w->due;
        w->todo = flags & (CLOSE | MAKE_KEY | BELOW | RAISE | MINIMIZE | RESTORE);
    }
    if (frames) writes = write_frames(a);
    // After the frames, or the app would be busy with the new keyboard focus when it should move.
    for (Window *w = a->windows; w; w = w->next) {
        unsigned todo = w->todo;
        w->todo = 0;
        if (todo & ~BELOW) act(w, todo);
    }
#ifdef HM_WINDOW_TEST
    extern void hm_test_drain(pid_t, unsigned, uint64_t);
    hm_test_drain(a->pid, writes, hm_now_ns() - start);
#else
    (void)writes;
#endif
}

// Which window has the keyboard cannot wait that long. New windows announce themselves.
static bool scan_waits(App *a) {
    uint64_t now = hm_now_ns();
    bool first = !a->scan_since;
    if (!a->subscribed || now - a->written_at >= MOVING_NS || (!first && now - a->scan_since >= SCAN_LIMIT_NS)) {
        a->scan_since = 0;
        return false;
    }
    if (first) a->scan_since = now;
    if (!a->asking && a->observer) a->asking = on_side(a, a, ask_focus);
    dispatch_source_set_timer(a->retry, dispatch_time(DISPATCH_TIME_NOW, MOVING_NS), DISPATCH_TIME_FOREVER, NSEC_PER_MSEC);
    return true;
}

static void work(void *ctx) {
    App *a = ctx;
    unsigned tasks = dispatch_source_get_data(a->work);
    drain(a);
    if (tasks & SETTLE) {
        a->settling = false;
        settle_positions(a, false);
    }
    if ((tasks & SCAN) && can_discover(a)) {
        if (scan_waits(a)) return;
        bool complete = scan(a);
        if (!update_focus(a) || !complete) retry_later(a);
        else {
            a->retries = 0;
            dispatch_source_set_timer(a->retry, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
        }
    }
}

static void flush_frames(void *ctx) {
    App *a = ctx;
    for (;;) {
        drain(a);
        os_unfair_lock_lock(&lock);
        bool pending = false;
        for (Window *w = a->windows; w; w = w->next)
            if (w->pending & FRAME) pending = true;
        bool done = a->stopped || !pending;
        os_unfair_lock_unlock(&lock);
        if (done) {
            settle_positions(a, true);
            return;
        }
    }
}

static void dispose(void *ctx) {
    App *a = ctx;
    while (a->windows) {
        Window *w = a->windows;
        a->windows = w->next;
        release_window(w);
    }
    if (a->observer) CFRelease(a->observer);
    CFRelease(a->ax);
    CFRelease(a->attributes);
    if (a->name) CFRelease(a->name);
    if (a->bundle) CFRelease(a->bundle);
    dispatch_release(a->retry);
    dispatch_release(a->settle);
    dispatch_release(a->work);
    dispatch_release(a->side);
    dispatch_release(a->queue);
    free(a);
}

// The side queue sends its answers to the other one, so it has to run dry first.
static void finish_side(void *ctx) {
    App *a = ctx;
    dispatch_async_f(a->queue, a, dispose);
}

static void untrack(App *a, bool terminated) {
    os_unfair_lock_lock(&lock);
    a->stopped = true;
    App **link = &apps;
    while (*link != a) link = &(*link)->next;
    *link = a->next;
    if (terminated) {
        for (Window *w = a->windows; w; w = w->next) emit(w, HM_EV_WINDOW_DESTROYED, 0);
        if (active == a->pid) {
            active = 0;
            focus_changed(0);
        }
    }
    AXObserverRef observer = a->observer;
    os_unfair_lock_unlock(&lock);
    if (observer)
        CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), kCFRunLoopDefaultMode);
    dispatch_source_cancel(a->retry);
    dispatch_source_cancel(a->settle);
    dispatch_source_cancel(a->work);
    dispatch_async_f(a->side, a, finish_side);
}

static App *find_app(pid_t pid) {
    for (App *a = apps; a; a = a->next)
        if (a->pid == pid) return a;
    return NULL;
}

static App *track(id running) {
    pid_t pid = get(pid_t, running, "processIdentifier");
    if (pid <= 0 || pid == getpid() || get(long, running, "activationPolicy") != 0) return NULL;
    App *a = find_app(pid);
    if (a) return a;
    a = calloc(1, sizeof *a);
    a->pid = pid;
    a->hidden = get(BOOL, running, "isHidden");
    a->name = get(CFStringRef, running, "localizedName");
    a->bundle = get(CFStringRef, running, "bundleIdentifier");
    if (a->name) CFRetain(a->name);
    if (a->bundle) CFRetain(a->bundle);
    a->ax = AXUIElementCreateApplication(pid);
    const void *attrs[] = {kAXPositionAttribute, kAXSizeAttribute, kAXMinimizedAttribute, CFSTR("AXFullScreen")};
    a->attributes = CFArrayCreate(NULL, attrs, 4, &kCFTypeArrayCallBacks);
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                                        QOS_CLASS_USER_INTERACTIVE, 0);
    a->queue = dispatch_queue_create("landfall.ax", attr);
    a->side = dispatch_queue_create("landfall.ax.side", attr);
    a->work = dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_OR, 0, 0, a->queue);
    a->retry = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, a->queue);
    a->settle = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, a->queue);
    dispatch_set_context(a->settle, a);
    dispatch_source_set_event_handler_f(a->settle, settle_timer);
    dispatch_resume(a->settle);
    dispatch_set_context(a->work, a);
    dispatch_set_context(a->retry, a);
    dispatch_source_set_event_handler_f(a->work, work);
    dispatch_source_set_event_handler_f(a->retry, retry_scan);
    os_unfair_lock_lock(&lock);
    a->next = apps;
    apps = a;
    os_unfair_lock_unlock(&lock);
    dispatch_resume(a->work);
    dispatch_resume(a->retry);
    dispatch_source_merge_data(a->work, SCAN);
    return a;
}

static void activate(id running) {
    App *a = track(running);
    os_unfair_lock_lock(&lock);
    active = a ? a->pid : 0;
    if (a) dispatch_source_merge_data(a->work, SCAN);
    else focus_changed(0);
    os_unfair_lock_unlock(&lock);
}

extern id NSWorkspaceApplicationKey;
extern id NSWorkspaceDidLaunchApplicationNotification;
extern id NSWorkspaceDidTerminateApplicationNotification;
extern id NSWorkspaceDidActivateApplicationNotification;
extern id NSWorkspaceDidHideApplicationNotification;
extern id NSWorkspaceDidUnhideApplicationNotification;
extern id NSWorkspaceActiveSpaceDidChangeNotification;
extern id NSWorkspaceDidWakeNotification;
extern id NSApplicationDidChangeScreenParametersNotification;

// One plug or unplug arrives as a burst with half-done states in between. macOS then moves
// windows by itself for a few seconds. Wait for the burst to end, and check again later.
static const uint32_t display_checks_ms[] = {150, 850, 2000};
static dispatch_source_t display_timer;
static size_t display_check;

static void displays_changed(void) {
    display_check = 0;
    dispatch_source_set_timer(display_timer, dispatch_time(DISPATCH_TIME_NOW, display_checks_ms[0] * NSEC_PER_MSEC),
                              DISPATCH_TIME_FOREVER, NSEC_PER_MSEC);
}

static void read_displays(void);

static void check_displays(void *unused) {
    (void)unused;
    void *pool = objc_autoreleasePoolPush();
    bool first = display_check == 0;
    size_t next = ++display_check;
    hm_drain_appkit();
    if (first) hm_clock_displays_changed();
    hm_border_displays_changed();
    read_displays();
    os_unfair_lock_lock(&lock);
    for (App *a = apps; a; a = a->next)
        for (Window *w = a->windows; w; w = w->next) request(w, GEOMETRY | RECHECK);
    os_unfair_lock_unlock(&lock);
    hm_post_coalesced(&(hm_event){.kind = HM_EV_MONITORS_CHANGED, .t_ns = hm_now_ns()});
    // Reading the events above can report another change, which starts over.
    if (display_check == next && next < sizeof display_checks_ms / sizeof *display_checks_ms)
        dispatch_source_set_timer(display_timer, dispatch_time(DISPATCH_TIME_NOW, display_checks_ms[next] * NSEC_PER_MSEC),
                                  DISPATCH_TIME_FOREVER, NSEC_PER_MSEC);
    objc_autoreleasePoolPop(pool);
}

static void notification(id self, SEL cmd, id note) {
    (void)self; (void)cmd;
    id name = get(id, note, "name");
    hm_border_stack_dirty();
    if (CFEqual(name, NSWorkspaceActiveSpaceDidChangeNotification)) {
        for (App *a = apps; a; a = a->next) dispatch_source_merge_data(a->work, SCAN);
        return;
    }
    if (CFEqual(name, NSWorkspaceDidWakeNotification)) {
        hm_swipe_renew();
        return;
    }
    if (CFEqual(name, NSApplicationDidChangeScreenParametersNotification)) {
        displays_changed();
        return;
    }
    id running = call(id, get(id, note, "userInfo"), "objectForKey:", id, NSWorkspaceApplicationKey);
    pid_t pid = get(pid_t, running, "processIdentifier");
    if (CFEqual(name, NSWorkspaceDidTerminateApplicationNotification)) {
        App *a = find_app(pid);
        if (a) untrack(a, true);
    } else if (CFEqual(name, NSWorkspaceDidActivateApplicationNotification)) {
        activate(running);
    } else {
        App *a = track(running);
        if (!a || CFEqual(name, NSWorkspaceDidLaunchApplicationNotification)) return;
        bool hidden = CFEqual(name, NSWorkspaceDidHideApplicationNotification);
        os_unfair_lock_lock(&lock);
        a->hidden = hidden;
        if (!hidden) dispatch_source_merge_data(a->work, SCAN);
        int kind = hidden ? HM_EV_APP_HIDDEN : HM_EV_APP_SHOWN;
        hm_post(&(hm_event){.kind = kind, .pid = pid, .t_ns = hm_now_ns()});
        os_unfair_lock_unlock(&lock);
    }
}

static id workspace(void) {
    return get(id, objc_getClass("NSWorkspace"), "sharedWorkspace");
}

static id default_center(void) {
    return get(id, objc_getClass("NSNotificationCenter"), "defaultCenter");
}

static void subscribe(id center, id name) {
    ((void (*)(id, SEL, id, SEL, id, id))objc_msgSend)(
        center, sel_registerName("addObserver:selector:name:object:"), listener,
        sel_registerName("receive:"), name, nil);
}

static void reconfigured(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void *ctx) {
    (void)display; (void)ctx;
    if (!(flags & kCGDisplayBeginConfigurationFlag)) displays_changed();
}

int32_t hm_window_start(void) {
    front_process = dlsym(RTLD_DEFAULT, "_SLPSSetFrontProcessWithOptions");
    post_record = dlsym(RTLD_DEFAULT, "SLPSPostEventRecordTo");
    AXUIElementRef system = AXUIElementCreateSystemWide();
    AXUIElementSetMessagingTimeout(system, .04f);
    CFRelease(system);
    Class cls = objc_getClass("HMWorkspaceListener");
    if (!cls) {
        cls = objc_allocateClassPair(objc_getClass("NSObject"), "HMWorkspaceListener", 0);
        class_addMethod(cls, sel_registerName("receive:"), (IMP)notification, "v@:@");
        objc_registerClassPair(cls);
    }
    listener = get(id, cls, "new");
    id ws = workspace();
    id center = get(id, ws, "notificationCenter");
    subscribe(center, NSWorkspaceDidLaunchApplicationNotification);
    subscribe(center, NSWorkspaceDidTerminateApplicationNotification);
    subscribe(center, NSWorkspaceDidActivateApplicationNotification);
    subscribe(center, NSWorkspaceDidHideApplicationNotification);
    subscribe(center, NSWorkspaceDidUnhideApplicationNotification);
    subscribe(center, NSWorkspaceActiveSpaceDidChangeNotification);
    subscribe(center, NSWorkspaceDidWakeNotification);
    subscribe(default_center(), NSApplicationDidChangeScreenParametersNotification);
    display_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler_f(display_timer, check_displays);
    dispatch_resume(display_timer);
    CGDisplayRegisterReconfigurationCallback(reconfigured, NULL);
    read_displays();
    activate(get(id, ws, "frontmostApplication"));
    CFArrayRef running = get(CFArrayRef, ws, "runningApplications");
    for (CFIndex i = 0; i < CFArrayGetCount(running); ++i) {
        App *a = track((id)CFArrayGetValueAtIndex(running, i));
        if (a && a->hidden)
            hm_post(&(hm_event){.kind = HM_EV_APP_HIDDEN, .pid = a->pid, .t_ns = hm_now_ns()});
    }
    return 0;
}

void hm_window_stop(void) {
    if (!listener) return;
    void *pool = objc_autoreleasePoolPush();
    CGDisplayRemoveReconfigurationCallback(reconfigured, NULL);
    dispatch_source_cancel(display_timer);
    dispatch_release(display_timer);
    display_timer = NULL;
    call(void, get(id, workspace(), "notificationCenter"), "removeObserver:", id, listener);
    call(void, default_center(), "removeObserver:", id, listener);
    get(void, listener, "release");
    listener = nil;
    // Exit may have submitted a final batch to restore parked windows.
    dispatch_group_t flush = dispatch_group_create();
    for (App *a = apps; a; a = a->next)
        dispatch_group_async_f(flush, a->queue, a, flush_frames);
    dispatch_group_wait(flush, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC));
    dispatch_release(flush);
    while (apps) untrack(apps, false);
    wanted_focus = focused = active = 0;
    objc_autoreleasePoolPop(pool);
}

static CGRect screen_rect(id screen, const char *name) {
#ifdef __x86_64__
    CGRect r;
    ((void (*)(CGRect *, id, SEL))objc_msgSend_stret)(&r, screen, sel_registerName(name));
    return r;
#else
    return get(CGRect, screen, name);
#endif
}

static uint64_t display_key(CGDirectDisplayID display) {
    CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(display);
    if (!uuid) return 0;
    CFUUIDBytes bytes = CFUUIDGetUUIDBytes(uuid);
    CFRelease(uuid);
    uint64_t half[2];
    memcpy(half, &bytes, sizeof half);
    return half[0] ^ half[1] * 0x9e3779b97f4a7c15ull;
}

// The NSScreen of a display, or nil while AppKit still has the old layout.
static id screen_of(CFArrayRef screens, CGDirectDisplayID display, CGRect bounds) {
    for (CFIndex i = 0; i < CFArrayGetCount(screens); ++i) {
        id screen = (id)CFArrayGetValueAtIndex(screens, i);
        id number = call(id, get(id, screen, "deviceDescription"), "objectForKey:", CFStringRef, CFSTR("NSScreenNumber"));
        if (get(uint32_t, number, "unsignedIntValue") != display) continue;
        return CGSizeEqualToSize(screen_rect(screen, "frame").size, bounds.size) ? screen : nil;
    }
    return nil;
}

enum { DISPLAYS = 16 };
static hm_monitor known[DISPLAYS];
static size_t known_count;

// Only the main thread may ask AppKit. The event loop gets what was found last.
static void read_displays(void) {
    hm_monitor out[DISPLAYS];
    void *pool = objc_autoreleasePoolPush();
    CFArrayRef screens = get(CFArrayRef, objc_getClass("NSScreen"), "screens");
    CGDirectDisplayID displays[DISPLAYS], main = CGMainDisplayID();
    uint32_t found = 0;
    if (CGGetActiveDisplayList(DISPLAYS, displays, &found)) found = 0;
    size_t n = 0;
    for (uint32_t i = 0; i < found; ++i) {
        CGDirectDisplayID display = displays[i];
        if (CGDisplayMirrorsDisplay(display) != kCGNullDirectDisplay) continue;
        CGRect bounds = CGDisplayBounds(display);
        id screen = screen_of(screens, display, bounds);
        // Without a screen, leave room for the menu bar. The next check corrects it.
        double top = 24, left = 0, w = bounds.size.width, h = bounds.size.height - top, scale = 1, hz = 0;
        if (screen) {
            CGRect full = screen_rect(screen, "frame"), visible = screen_rect(screen, "visibleFrame");
            left = CGRectGetMinX(visible) - CGRectGetMinX(full);
            top = CGRectGetMaxY(full) - CGRectGetMaxY(visible);
            w = visible.size.width;
            h = visible.size.height;
            scale = get(double, screen, "backingScaleFactor");
            hz = get(long, screen, "maximumFramesPerSecond");
        }
        out[n++] = (hm_monitor){
            .id = display, .is_main = display == main,
            .x = bounds.origin.x, .y = bounds.origin.y, .w = bounds.size.width, .h = bounds.size.height,
            .vx = bounds.origin.x + left, .vy = bounds.origin.y + top, .vw = w, .vh = h,
            .scale = scale, .hz = hz > 0 ? hz : 60, .key = display_key(display)
        };
    }
    objc_autoreleasePoolPop(pool);
    os_unfair_lock_lock(&lock);
    memcpy(known, out, n * sizeof *out);
    known_count = n;
    os_unfair_lock_unlock(&lock);
}

uint64_t hm_monitors(hm_monitor *out, size_t cap) {
    os_unfair_lock_lock(&lock);
    size_t n = known_count < cap ? known_count : cap;
    memcpy(out, known, n * sizeof *out);
    os_unfair_lock_unlock(&lock);
    return n;
}

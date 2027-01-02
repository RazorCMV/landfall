// Needs: nothing.
// clang -O2 -Wall -Wextra -Werror shim/tests/frames.c shim/hm_stubs.c -framework Cocoa -o build/frames
// How frames reach an app, with a pretended app behind Accessibility. Touches no real window.
#include <ApplicationServices/ApplicationServices.h>

static AXError set_attr(AXUIElementRef ax, CFStringRef name, CFTypeRef value);
static AXError read_attrs(AXUIElementRef ax, CFArrayRef names, AXCopyMultipleAttributeOptions how, CFArrayRef *out);
static AXError act_on(AXUIElementRef ax, CFStringRef action);
static AXError read_attr(AXUIElementRef ax, CFStringRef name, CFTypeRef *out);
AXError window_id(AXUIElementRef ax, uint32_t *wid);
static CGError displays_at(CGPoint p, uint32_t most, CGDirectDisplayID *ids, uint32_t *count);
static CGRect display_bounds(CGDirectDisplayID id);
#define AXUIElementSetAttributeValue set_attr
#define AXUIElementCopyMultipleAttributeValues read_attrs
#define AXUIElementPerformAction act_on
#define AXUIElementCopyAttributeValue read_attr
#define _AXUIElementGetWindow window_id
#define CGGetDisplaysWithPoint displays_at
#define CGDisplayBounds display_bounds
#include "../hm_window.c"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>

enum { MOVE = 'm', SIZE = 's', KEY = 'k' };
typedef struct {
    AXUIElementRef ax;
    CGPoint at;
    CGSize size;
} Real;

static Real real[2];
static double cell = 1; // Sizes are rounded up to whole cells, as in a terminal.
static bool stacked;    // A second display lies below the first.
static bool cut;        // Sizes end at the right edge of the screen, as in AppKit.
static atomic_int moves, sizes, in_flight, most_in_flight;
static atomic_bool holding;
static atomic_int key, asks, dropped; // Window with the keyboard, requests for it, and how many more are lost.
static useconds_t slow_move, slow_key;
static os_unfair_lock log_lock = OS_UNFAIR_LOCK_INIT;
static char calls[256];

uint64_t hm_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static void note(char what) {
    os_unfair_lock_lock(&log_lock);
    size_t n = strlen(calls);
    if (n + 1 < sizeof calls) calls[n] = what;
    os_unfair_lock_unlock(&log_lock);
}

static Real *real_of(AXUIElementRef ax) { return ax == real[0].ax ? &real[0] : &real[1]; }

static AXError set_attr(AXUIElementRef ax, CFStringRef name, CFTypeRef value) {
    if (CFEqual(name, kAXPositionAttribute)) {
        note(MOVE);
        moves++;
        int now = ++in_flight;
        if (now > most_in_flight) most_in_flight = now;
        usleep(slow_move);
        AXValueGetValue(value, kAXValueCGPointType, &real_of(ax)->at);
        in_flight--;
    } else if (CFEqual(name, kAXSizeAttribute)) {
        note(SIZE);
        sizes++;
        CGSize s;
        AXValueGetValue(value, kAXValueCGSizeType, &s);
        if (cut) s.width = fmin(s.width, 1000 - real_of(ax)->at.x);
        real_of(ax)->size = CGSizeMake(ceil(s.width / cell) * cell, ceil(s.height / cell) * cell);
    } else if (CFEqual(name, kAXFrontmostAttribute)) {
        note(KEY);
        holding = true;
        usleep(slow_key);
        holding = false;
    } else if (CFEqual(name, kAXMainAttribute)) {
        asks++;
        if (dropped > 0) dropped--;
        else window_id(ax, (uint32_t *)&key);
    }
    return kAXErrorSuccess;
}

AXError window_id(AXUIElementRef ax, uint32_t *wid) {
    *wid = ax == real[0].ax ? 10 : 11;
    return kAXErrorSuccess;
}

static AXError read_attr(AXUIElementRef ax, CFStringRef name, CFTypeRef *out) {
    (void)ax;
    if (!key || !CFEqual(name, kAXFocusedWindowAttribute)) return kAXErrorNoValue;
    *out = CFRetain(real[key - 10].ax);
    return kAXErrorSuccess;
}

static AXError act_on(AXUIElementRef ax, CFStringRef action) {
    (void)ax; (void)action;
    return kAXErrorSuccess;
}

static AXError read_attrs(AXUIElementRef ax, CFArrayRef names, AXCopyMultipleAttributeOptions how, CFArrayRef *out) {
    (void)names; (void)how;
    Real *r = real_of(ax);
    AXValueRef at = AXValueCreate(kAXValueCGPointType, &r->at), size = AXValueCreate(kAXValueCGSizeType, &r->size);
    const void *values[] = {at, size, kCFBooleanFalse, kCFBooleanFalse};
    *out = CFArrayCreate(NULL, values, 4, &kCFTypeArrayCallBacks);
    CFRelease(at);
    CFRelease(size);
    return kAXErrorSuccess;
}

static const CGRect top = {{0, 0}, {1000, 800}}, bottom = {{0, 800}, {1000, 800}};
static CGRect display_bounds(CGDirectDisplayID id) { return id == 1 ? top : bottom; }
static CGError displays_at(CGPoint p, uint32_t most, CGDirectDisplayID *ids, uint32_t *count) {
    (void)most;
    *ids = CGRectContainsPoint(top, p) ? 1 : 2;
    *count = *ids == 1 || (stacked && CGRectContainsPoint(bottom, p));
    return kCGErrorSuccess;
}

static App *start(int count) {
    App *a = calloc(1, sizeof *a);
    a->pid = getpid();
    a->ax = AXUIElementCreateApplication(a->pid);
    a->attributes = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
    a->queue = dispatch_queue_create("test.frames", DISPATCH_QUEUE_SERIAL);
    a->side = dispatch_queue_create("test.side", DISPATCH_QUEUE_SERIAL);
    dispatch_source_t *all[] = {&a->work, &a->retry, &a->settle};
    for (int i = 0; i < 3; i++) {
        *all[i] = dispatch_source_create(i ? DISPATCH_SOURCE_TYPE_TIMER : DISPATCH_SOURCE_TYPE_DATA_OR, 0, 0, a->queue);
        dispatch_set_context(*all[i], a);
        dispatch_source_set_event_handler_f(*all[i], i == 0 ? work : i == 1 ? retry_scan : settle_timer);
        dispatch_resume(*all[i]);
    }
    for (int i = 0; i < count; i++) {
        real[i] = (Real){AXUIElementCreateApplication(1000 + i), {0, 50}, {400, 600}};
        Window *w = calloc(1, sizeof *w);
        w->app = a;
        w->ax = (AXUIElementRef)CFRetain(real[i].ax);
        w->info = (hm_window_info){.wid = 10 + i, .pid = a->pid, .flags = HM_WIN_STANDARD, .y = 50, .w = 400, .h = 600};
        w->next = a->windows;
        a->windows = w;
    }
    a->next = apps;
    apps = a;
    memset(calls, 0, sizeof calls);
    moves = sizes = most_in_flight = 0;
    return a;
}

static void nothing(void *unused) { (void)unused; }

static void wait_for(App *a) {
    dispatch_sync_f(a->queue, NULL, nothing);
    dispatch_sync_f(a->queue, NULL, nothing);
}

static void end(App *a) {
    dispatch_sync_f(a->side, NULL, nothing);
    untrack(a, false);
    usleep(20000);
    wanted_focus = focused = active = 0;
    slow_move = slow_key = 0;
    key = asks = dropped = 0;
    cell = 1;
    stacked = cut = false;
}

static void show(App *a, int count, double x, double w, double h) {
    hm_frame f[2];
    for (int i = 0; i < count; i++) f[i] = (hm_frame){.wid = 10 + i, .x = x + 100 * i, .y = 50, .w = w, .h = h};
    hm_set_frames(f, count);
    wait_for(a);
}

// A terminal that cannot have exactly the size of its tile.
static void refused_size(void) {
    App *a = start(1);
    cell = 7;
    show(a, 1, 1, 500, 700);
    assert(real[0].size.width == 504 && real[0].size.height == 700);
    int first = sizes;
    for (int i = 2; i <= 20; i++) show(a, 1, i, 500, 700);
    assert(moves == 20 && sizes == first && real[0].at.x == 20);
    // Once more when it stands still, in case the app was only busy. Then never again.
    usleep(120000);
    wait_for(a);
    assert(sizes == first + 1);
    for (int i = 21; i <= 40; i++) show(a, 1, i, 500, 700);
    usleep(120000);
    wait_for(a);
    assert(sizes == first + 1 && moves == 40);
    // Another size is another question.
    show(a, 1, 40, 350, 700);
    assert(sizes > first + 1 && real[0].size.width == 350);
    end(a);
}

// A column that gets wider while it sticks out of the screen is cut off there, and only there.
static void cut_at_the_edge(void) {
    App *a = start(1);
    cut = true;
    show(a, 1, 700, 400, 600);
    usleep(120000);
    wait_for(a);
    show(a, 1, 700, 500, 600);
    assert(real[0].size.width == 300);
    usleep(120000);
    wait_for(a);
    for (int x = 690; x >= 400; x -= 10) show(a, 1, x, 500, 600);
    assert(real[0].at.x == 400 && real[0].size.width == 500);
    end(a);
}

// Only where a display lies below does macOS hold on to the bottom edge.
static void no_way_round(void) {
    for (int below = 0; below < 2; below++) {
        App *a = start(1);
        cell = 4;
        stacked = below;
        show(a, 1, 1, 400, 742); // Ends 8 points above the edge and becomes 744 high.
        usleep(120000);
        wait_for(a);
        CGRect display;
        assert(display_under((hm_frame){.x = 1, .y = 50, .w = 400, .h = 742}, &display) == below);
        int after = sizes;
        for (int i = 2; i <= 10; i++) show(a, 1, i, 400, 742);
        usleep(120000);
        wait_for(a);
        assert(sizes == after && real[0].size.height == 744);
        end(a);
    }
}

// Two windows of one app reach it together, and both are over before the next refresh.
static void together(void) {
    App *a = start(2);
    slow_move = 12000;
    uint64_t start_ns = hm_now_ns();
    for (int i = 1; i <= 5; i++) show(a, 2, i * 10, 400, 600);
    double each = (hm_now_ns() - start_ns) / 5e6;
    assert(most_in_flight == 2 && moves == 10 && !sizes);
    assert(real[0].at.x == 50 && real[1].at.x == 150);
    printf("two windows that take 12 ms each: %.1f ms for both\n", each);
    end(a);
}

// The keyboard follows the first frame, and the frames after it do not wait for the keyboard.
static void keyboard_last(void) {
    App *a = start(2);
    slow_key = 60000;
    dispatch_suspend(a->queue);
    hm_focus_window(11, 1);
    hm_set_frames((hm_frame[]){{.wid = 10, .x = 10, .y = 50, .w = 400, .h = 600},
                               {.wid = 11, .x = 110, .y = 50, .w = 400, .h = 600}}, 2);
    dispatch_resume(a->queue);
    wait_for(a);
    while (!holding) usleep(100);
    for (int i = 2; i <= 4; i++) show(a, 2, i * 10, 400, 600);
    assert(holding && moves == 8 && real[1].at.x == 140);
    assert(!strncmp(calls, "mmkmmmmmm", 9));
    end(a);
}

static void report(uint32_t wid) {
    os_unfair_lock_lock(&lock);
    focus_changed(wid);
    os_unfair_lock_unlock(&lock);
}

// There and back, faster than the app reports. macOS drops the way back, and the report of the
// way there comes after the first check.
static void lost_way_back(void) {
    App *a = start(2);
    active = a->pid;
    key = focused = 10;
    hm_focus_window(11, 1);
    while (key != 11) usleep(100);
    dropped = 2;
    hm_focus_window(10, 1);
    usleep(150000);
    assert(key == 11 && asks == 2);
    report(11);
    hm_confirm_window(10);
    usleep(350000);
    assert(key == 10 && asks == 4);
    // The app reports it, and nothing is asked for again.
    report(10);
    hm_confirm_window(10);
    usleep(150000);
    assert(asks == 4);
    // A check for a window that is no longer wanted does nothing.
    hm_focus_window(11, 1);
    hm_confirm_window(10);
    while (key != 11) usleep(100);
    report(11);
    usleep(150000);
    assert(key == 11 && asks == 5);
    end(a);
}

// The app quits while an order for one of its windows is on its way.
static void quits(void) {
    for (int i = 0; i < 300; i++) {
        App *a = start(2);
        slow_move = 200;
        hm_focus_window(10, 1);
        hm_set_frames((hm_frame[]){{.wid = 10, .x = i + 1, .y = 50, .w = 400, .h = 600},
                                   {.wid = 11, .x = i + 1, .y = 50, .w = 400, .h = 600}}, 2);
        usleep(arc4random_uniform(600));
        untrack(a, false);
        wanted_focus = 0;
    }
    usleep(50000);
    slow_move = 0;
}

int main(void) {
    refused_size();
    cut_at_the_edge();
    no_way_round();
    together();
    keyboard_last();
    lost_way_back();
    quits();
}

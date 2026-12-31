// Needs: a display session and Accessibility permission.
// Uses the real input tap to verify global hotkeys.
// clang -O2 -DHM_WINDOW_TEST -Ishim -framework Cocoa -framework ApplicationServices -framework CoreVideo -framework Carbon -lobjc shim/tests/window.c shim/hm_{core,window,input,stubs}.c -o build/window
#include "hm_internal.h"
#include "needs.h"
#include <ApplicationServices/ApplicationServices.h>
#include <Carbon/Carbon.h>
#include <objc/message.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#define send0(type, obj, name) ((type (*)(id, SEL))objc_msgSend)((id)(obj), sel_registerName(name))
#define send1(type, obj, name, argtype, arg) ((type (*)(id, SEL, argtype))objc_msgSend)((id)(obj), sel_registerName(name), arg)

extern AXError _AXUIElementGetWindow(AXUIElementRef, CGWindowID *);
static uint32_t ids[4];
static int events[HM_EV_NATIVE_FULLSCREEN + 1];

static pid_t child, stalled;
static uint32_t stalled_id, focused_id, extra_id;
static AXUIElementRef app, windows[4];
static pthread_mutex_t border_lock = PTHREAD_MUTEX_INITIALIZER;
static hm_frame border;
// The last frame came from outside: an app or the user moved the window.
static bool border_observed;
#ifdef HM_WINDOW_TEST
static CGEventSourceRef mouse_source;
static CGPoint original, cursor;
static unsigned native_moves;

static void post_mouse(CGEventType type) {
    CGEventRef event = CGEventCreateMouseEvent(mouse_source, type, cursor, kCGMouseButtonLeft);
    CGEventSetIntegerValueField(event, kCGMouseEventClickState, 1);
    CGEventSetFlags(event, 0);
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
}

static void release_mouse(void) {
    if (!mouse_source) return;
    post_mouse(kCGEventLeftMouseUp);
    CFRelease(mouse_source);
    mouse_source = NULL;
    usleep(30000);
    CGWarpMouseCursorPosition(original);
}
#endif

// Stands in for hm_border.m. The two calls differ there: a frame that landfall wrote leads the
// reports of the window server, and one from outside must not.
static void set_border(uint32_t wid, double x, double y, double w, double h, bool observed) {
    pthread_mutex_lock(&border_lock);
    if (wid == border.wid) {
        border = (hm_frame){.wid = wid, .x = x, .y = y, .w = w, .h = h};
        border_observed = observed;
    }
    pthread_mutex_unlock(&border_lock);
}

void hm_border_frame_applied(uint32_t wid, double x, double y, double w, double h) {
    set_border(wid, x, y, w, h, false);
}

void hm_border_frame_observed(uint32_t wid, double x, double y, double w, double h) {
    set_border(wid, x, y, w, h, true);
}

static hm_frame border_frame(void) {
    pthread_mutex_lock(&border_lock);
    hm_frame frame = border;
    pthread_mutex_unlock(&border_lock);
    return frame;
}

static bool border_from_outside(void) {
    pthread_mutex_lock(&border_lock);
    bool observed = border_observed;
    pthread_mutex_unlock(&border_lock);
    return observed;
}

static void cleanup(void) {
#ifdef HM_WINDOW_TEST
    release_mouse();
#endif
    if (stalled > 0) {
        kill(stalled, SIGKILL);
        waitpid(stalled, NULL, 0);
        stalled = 0;
    }
    if (child > 0) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        child = 0;
        for (int i = 0; i < 4; i++) {
            if (windows[i]) CFRelease(windows[i]);
            windows[i] = NULL;
        }
        if (app) CFRelease(app);
        app = NULL;
    }
}

static void require(int ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "FAILED: %s\n", what);
        exit(1);
    }
}

static void rename_window(void *window) {
    send1(void, window, "setTitle:", CFStringRef, CFSTR("landfall updated"));
}

static void parent_gone(void *unused) {
    (void)unused;
    _exit(0);
}

static id first, second;

static void switch_tab(void *unused) {
    (void)unused;
    static bool joined;
    if (!joined) {
        ((void (*)(id, SEL, id, long))objc_msgSend)(first, sel_registerName("addTabbedWindow:ordered:"), second, 1);
        send1(void, second, "makeKeyAndOrderFront:", id, nil);
        joined = true;
    } else {
        send1(void, first, "makeKeyAndOrderFront:", id, nil);
    }
}

static id fixture_window(int i) {
    id w = send0(id, objc_getClass("NSWindow"), "alloc");
    w = ((id (*)(id, SEL, CGRect, unsigned long, unsigned long, BOOL))objc_msgSend)(
        w, sel_registerName("initWithContentRect:styleMask:backing:defer:"),
        CGRectMake(60 + i * 170, 110, 160, 100), 15, 2, NO);
    send1(void, w, "setTitle:", CFStringRef, CFSTR("landfall test"));
    send1(void, w, "orderFront:", id, nil);
    return w;
}

static void open_extra(void *unused) {
    (void)unused;
    fixture_window(4);
}

static void ordered_windows(void *app) {
    send0(id, app, "orderedWindows");
}

static void moved(id self, SEL cmd, id note) {
    (void)self; (void)cmd; (void)note;
    // Chromium checks occlusion on its main queue after each move.
    dispatch_async_f(dispatch_get_main_queue(), send0(id, objc_getClass("NSApplication"), "sharedApplication"),
                     ordered_windows);
}

static void fixture(bool ordered) {
    dispatch_source_t parent = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, getppid(),
                                                       DISPATCH_PROC_EXIT, dispatch_get_main_queue());
    dispatch_source_set_event_handler_f(parent, parent_gone);
    dispatch_resume(parent);
    signal(SIGURG, SIG_IGN);
    dispatch_source_t extra = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGURG, 0,
                                                     dispatch_get_main_queue());
    dispatch_source_set_event_handler_f(extra, open_extra);
    dispatch_resume(extra);
    signal(SIGUSR2, SIG_IGN);
    dispatch_source_t tabs = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR2, 0,
                                                    dispatch_get_main_queue());
    dispatch_source_set_event_handler_f(tabs, switch_tab);
    dispatch_resume(tabs);
    signal(SIGUSR1, SIG_IGN);
    dispatch_source_t rename = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR1, 0,
                                                      dispatch_get_main_queue());
    send0(id, objc_getClass("NSAutoreleasePool"), "new");
    id nsapp = send0(id, objc_getClass("NSApplication"), "sharedApplication");
    send1(BOOL, nsapp, "setActivationPolicy:", long, 0);
    for (int i = 0; i < 4; i++) {
        id w = fixture_window(i);
        if (i == 1) second = w;
        if (i == 0) {
            first = w;
            dispatch_set_context(rename, w);
            dispatch_source_set_event_handler_f(rename, rename_window);
            dispatch_resume(rename);
        }
    }
    if (ordered) {
        Class cls = objc_allocateClassPair(objc_getClass("NSObject"), "MotionObserver", 0);
        SEL selector = sel_registerName("moved:");
        class_addMethod(cls, selector, (IMP)moved, "v@:@");
        objc_registerClassPair(cls);
        id center = send0(id, objc_getClass("NSNotificationCenter"), "defaultCenter");
        ((void (*)(id, SEL, id, SEL, CFStringRef, id))objc_msgSend)(
            center, sel_registerName("addObserver:selector:name:object:"), send0(id, cls, "new"),
            selector, CFSTR("NSWindowDidMoveNotification"), nil);
    }
    send0(void, nsapp, "run");
}

static void launch(char *path, bool ordered) {
    char *args[] = {path, ordered ? "ordered" : "fixture", NULL};
    extern char **environ;
    require(posix_spawn(&child, path, NULL, NULL, args, environ) == 0, "spawn");

    app = AXUIElementCreateApplication(child);
    AXUIElementSetMessagingTimeout(app, .1);
    for (int i = 0; i < 100; i++) {
        CFArrayRef list = NULL;
        AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, (CFTypeRef *)&list);
        if (list && CFArrayGetCount(list) == 4) {
            for (int j = 0; j < 4; j++)
                windows[j] = CFRetain(CFArrayGetValueAtIndex(list, j));
            CFRelease(list);
            for (int j = 0; j < 4; j++) require(!_AXUIElementGetWindow(windows[j], &ids[j]), "window id");
            return;
        }
        if (list) CFRelease(list);
        usleep(50000);
    }
    require(0, "fixture windows");
}

static CGPoint position(AXUIElementRef w) {
    AXValueRef value = NULL;
    CGPoint p = {};
    require(!AXUIElementCopyAttributeValue(w, kAXPositionAttribute, (CFTypeRef *)&value), "AXPosition");
    require(AXValueGetValue(value, kAXValueCGPointType, &p), "CGPoint");
    CFRelease(value);
    return p;
}

static void offscreen(void) {
    CGRect all = CGDisplayBounds(CGMainDisplayID());
    CGDirectDisplayID displays[32];
    uint32_t n = 0;
    CGGetActiveDisplayList(32, displays, &n);
    for (uint32_t i = 0; i < n; i++) all = CGRectUnion(all, CGDisplayBounds(displays[i]));
    printf("display bounds %.0f %.0f %.0f %.0f\n", all.origin.x, all.origin.y, all.size.width, all.size.height);
    CGPoint start = position(windows[0]);
    CGPoint tests[] = {{CGRectGetMinX(all)-400, start.y}, {CGRectGetMaxX(all)+200, start.y},
                       {start.x, CGRectGetMaxY(all)+200}, start};
    for (int i = 0; i < 4; i++) {
        AXValueRef v = AXValueCreate(kAXValueCGPointType, &tests[i]);
        AXError err = AXUIElementSetAttributeValue(windows[0], kAXPositionAttribute, v);
        CFRelease(v);
        usleep(100000);
        CGPoint p = position(windows[0]);
        printf("AX %d wanted %.0f %.0f, got %.0f %.0f\n", err, tests[i].x, tests[i].y, p.x, p.y);
    }
}

static void record(hm_event e) {
#ifdef HM_WINDOW_TEST
    if (e.wid == ids[0] && e.kind == HM_EV_WINDOW_MOVED && e.a == 1) native_moves++;
#endif
    if (e.kind == HM_EV_FRAME || e.kind == HM_EV_QUIT) events[e.kind]++;
    if (e.kind == HM_EV_WINDOW_FOCUSED) focused_id = e.wid;
    if (e.kind == HM_EV_HOTKEY && e.a == 1337) events[e.kind]++;
    if (e.pid == stalled && stalled && e.kind == HM_EV_WINDOW_CREATED) stalled_id = e.wid;
    if (e.pid == child && (e.kind == HM_EV_APP_HIDDEN || e.kind == HM_EV_APP_SHOWN))
        events[e.kind]++;
    for (int i = 0; i < 4; i++) {
        if (e.wid != ids[i]) continue;
        events[e.kind]++;
        return;
    }
    if (e.pid == child && e.kind == HM_EV_WINDOW_CREATED) {
        require(events[HM_EV_APP_SHOWN] == 1, "extra window follows unhide");
        extra_id = e.wid;
        events[e.kind]++;
    }
}

static void pump(int ms) {
    uint64_t until = hm_now_ns() + ms * 1000000ull;
    hm_event e;
    do {
        hm_main_pump(ms ? .001 : 0);
        while (hm_next_event(&e, 0)) record(e);
    } while (hm_now_ns() < until);
}

static void await_count(int kind, int count, const char *what) {
    uint64_t until = hm_now_ns() + 2500000000ull;
    while (events[kind] < count && hm_now_ns() < until) pump(5);
    require(events[kind] == count, what);
}

static int compare(const void *x, const void *y) {
    uint64_t a = *(const uint64_t *)x, b = *(const uint64_t *)y;
    return (a > b) - (a < b);
}

enum { SAMPLES = 100 };
static void stats(const char *name, uint64_t *samples) {
    qsort(samples, SAMPLES, sizeof *samples, compare);
    printf("%s p50 %.1f us p95 %.1f us max %.1f us\n", name,
           samples[50] / 1e3, samples[95] / 1e3, samples[99] / 1e3);
}

static void *producer(void *unused) {
    (void)unused;
    for (int i = 0; i < SAMPLES; i++) {
        usleep(3000);
        hm_post(&(hm_event){.kind = HM_EV_HOTKEY, .a = i, .t_ns = hm_now_ns()});
    }
    return NULL;
}

static void queue_test(void) {
    hm_event e;
    for (unsigned i = 0; i < 1024; i++) {
        hm_post_coalesced(&(hm_event){.kind = HM_EV_MOUSE_DRAG, .wid = i % 2, .a = i});
        hm_post(&(hm_event){.kind = HM_EV_HOTKEY, .a = i});
    }
    for (unsigned i = 0; i < 1024; i++) {
        if (i < 2) require(hm_next_event(&e, 0) && e.wid == i && e.a == i + 1022, "coalescing");
        require(hm_next_event(&e, 0) && e.kind == HM_EV_HOTKEY && e.a == i, "FIFO");
    }
    require(!hm_next_event(&e, 1), "queue empty");
    for (unsigned i = 0; i < 2; i++) {
        hm_post(&(hm_event){.kind = HM_EV_MOUSE_DOWN});
        hm_post_coalesced(&(hm_event){.kind = HM_EV_MOUSE_DRAG, .x = i});
        hm_post(&(hm_event){.kind = HM_EV_MOUSE_UP});
    }
    for (unsigned i = 0; i < 2; i++) {
        require(hm_next_event(&e, 0) && e.kind == HM_EV_MOUSE_DOWN, "down");
        require(hm_next_event(&e, 0) && e.kind == HM_EV_MOUSE_DRAG && e.x == i, "separate drags");
        require(hm_next_event(&e, 0) && e.kind == HM_EV_MOUSE_UP, "up");
    }
    pthread_t thread;
    uint64_t latency[SAMPLES];
    require(!pthread_create(&thread, NULL, producer, NULL), "producer");
    for (int i = 0; i < SAMPLES; i++) {
        int ok = hm_next_event(&e, 500);
        latency[i] = hm_now_ns() - e.t_ns;
        require(ok && e.kind == HM_EV_HOTKEY && e.a == (unsigned)i, "wake");
    }
    pthread_join(thread, NULL);
    stats("post -> next_event", latency);
}

static void latency_test(hm_frame f) {
    uint64_t latency[SAMPLES];
    for (int i = 0; i < SAMPLES; i++) {
        f.x = 110 + i;
        uint64_t start = hm_now_ns();
        hm_set_frames(&f, 1);
        while (position(windows[0]).x != f.x)
            require(hm_now_ns() - start < 500000000, "AX move timeout");
        latency[i] = hm_now_ns() - start;
        pump(1);
    }
    stats("set_frames -> AXPosition", latency);
}

// Count only full four-window batches read back through AX, including size.
static bool matches(int i, hm_frame f) {
    static CFArrayRef attrs;
    if (!attrs) {
        const void *names[] = {kAXPositionAttribute, kAXSizeAttribute};
        attrs = CFArrayCreate(NULL, names, 2, &kCFTypeArrayCallBacks);
    }
    CFArrayRef values = NULL;
    require(!AXUIElementCopyMultipleAttributeValues(windows[i], attrs, 0, &values), "AX frame");
    CGPoint p;
    CGSize s;
    require(AXValueGetValue(CFArrayGetValueAtIndex(values, 0), kAXValueCGPointType, &p), "CGPoint");
    require(AXValueGetValue(CFArrayGetValueAtIndex(values, 1), kAXValueCGSizeType, &s), "CGSize");
    CFRelease(values);
    return p.x == f.x && p.y == f.y && s.width == f.w && s.height == f.h;
}

static void parked_resize_test(hm_monitor m) {
    hm_frame home = {.wid = ids[0], .x = m.vx + 15, .y = m.vy + 14, .h = m.vh - 28};
    double wide = floor((m.vw - 44) / 2), narrow = floor((m.vw - 62) / 3);
    for (int right = 0; right <= 1; right++) {
        for (int grow = 0; grow <= 1; grow++) {
            home.w = grow ? narrow : wide;
            hm_set_frames(&home, 1);
            pump(100);
            require(matches(0, home), "initial column");
            hm_frame parked = home;
            parked.x = right ? m.x + m.w - 1 : m.x - home.w + 1;
            parked.y = m.y + m.h - 1;
            hm_set_frames(&parked, 1);
            pump(100);
            hm_frame actual = border_frame();
            hm_window_info cached;
            require(hm_window_info_get(home.wid, &cached) && cached.x == actual.x && cached.y == actual.y,
                    "parked cache and border agree");
            require(matches(0, actual) && actual.w == home.w && actual.y >= m.y + m.h - 60 &&
                    (right ? actual.x >= m.x + m.w - 60 : actual.x + actual.w <= m.x + 60),
                    "park in bottom corner");
            home.w = grow ? wide : narrow;
            hm_set_frames(&home, 1);
            pump(100);
            printf("bottom %s (%.0f, %.0f) width %.0f -> %.0f, got %.0f\n",
                   right ? "right" : "left", actual.x, actual.y, actual.w, home.w, border_frame().w);
            require(matches(0, home) && matches(0, border_frame()), "resize on return from corner");
        }
    }
}

#ifdef HM_WINDOW_TEST
static atomic_int measured_pid;
static atomic_uint writes;
static atomic_ullong queue_ns;

void hm_test_drain(pid_t pid, unsigned frames, uint64_t elapsed) {
    if (pid != measured_pid) return;
    writes += frames;
    queue_ns += elapsed;
}

static void motion_test(int n, bool ordered) {
    hm_frame frames[4];
    for (int i = 0; i < n; i++)
        frames[i] = (hm_frame){.wid = ids[i], .x = 80 + 240*i, .y = 220, .w = 205, .h = 155};
    hm_set_frames(frames, n);
    pump(300);
    writes = queue_ns = 0;
    measured_pid = child;
    uint64_t start = hm_now_ns();
    for (int tick = 1; tick <= 120; tick++) {
        for (int i = 0; i < n; i++) frames[i].x += 2;
        hm_set_frames(frames, n);
        uint64_t end = start + tick * 1000000000ull / 60;
        while (hm_now_ns() < end) pump(1);
    }
    pump(250);
    measured_pid = 0;
    printf("%d window%s, orderedWindows %s: %u/%d writes, %.2f fps/window, %.1f us/batch on app queue\n",
           n, n == 1 ? "" : "s", ordered ? "on" : "off", (unsigned)writes, n*120, writes / (2.0*n), queue_ns / 120000.);
    for (int i = 0; i < n; i++) require(matches(i, frames[i]), "motion reached final frame");
    require(!events[HM_EV_WINDOW_MOVED] && !events[HM_EV_WINDOW_RESIZED], "motion echo");
}
#endif

static void animation_test(void) {
    hm_frame frames[4];
    int applied = 0;
    uint64_t start = hm_now_ns(), last = start, worst = 0;
    for (int frame = 0; frame < 180; frame++) {
        uint64_t deadline = start + (frame + 1) * 1000000000ull / 60;
        int d = frame % 60;
        if (d > 30) d = 60 - d;
        for (int i = 0; i < 4; i++) {
            frames[i] = (hm_frame){.wid = ids[i], .x = 80 + i*230 + d, .y = 180 + d,
                                   .w = 180 + d, .h = 150 + d};
        }
        hm_set_frames(frames, 4);
        int verified = 0;
        while (hm_now_ns() < deadline) {
            pump(0);
            if (verified < 4 && matches(verified, frames[verified]) && ++verified == 4) {
                uint64_t now = hm_now_ns();
                if (now - last > worst) worst = now - last;
                last = now;
                applied++;
            }
            if (verified == 4) {
                uint64_t now = hm_now_ns();
                if (deadline > now + 1000000) usleep((deadline - now - 500000) / 1000);
            }
        }
    }
    printf("4 windows @ 60 Hz: %d/180 batches, %.2f fps, worst gap %.3f ms\n",
           applied, applied * 1e9 / (hm_now_ns() - start), worst / 1e6);
    require(applied >= 170, "animation");
}

static void isolation_test(char *path) {
    char *args[] = {path, "fixture", NULL};
    extern char **environ;
    require(!posix_spawn(&stalled, path, NULL, NULL, args, environ), "second fixture");
    uint64_t until = hm_now_ns() + 2500000000ull;
    while (!stalled_id && hm_now_ns() < until) pump(5);
    require(stalled_id != 0, "second app discovery");
    pump(100);
    require(!kill(stalled, SIGSTOP), "pause fixture");
    hm_frame frames[] = {
        {.wid = stalled_id, .x = 125, .y = 300, .w = 165, .h = 160},
        {.wid = ids[0], .x = 130, .y = 200, .w = 210, .h = 150}
    };
    uint64_t start = hm_now_ns();
    for (int i = 0; i < 500; ++i) {
        frames[0].x = 125 + i;
        frames[1].x = 130 + i;
        hm_set_frames(frames, 2);
    }
    while (!matches(0, frames[1])) require(hm_now_ns() - start < 40000000, "stalled app blocked peer");
    printf("500 submissions, healthy peer reached last frame in %.2f ms\n", (hm_now_ns() - start) / 1e6);
    pump(100);
    require(!kill(stalled, SIGCONT), "resume fixture");
    hm_window_info info;
    until = hm_now_ns() + 1000000000ull;
    do {
        pump(10);
        require(hm_window_info_get(stalled_id, &info), "stalled window cache");
    } while (info.x != frames[0].x && hm_now_ns() < until);
    require(info.x == frames[0].x && info.w == frames[0].w, "stalled app recovered latest frame");
}

static pid_t front_pid(void) {
    id pool = send0(id, objc_getClass("NSAutoreleasePool"), "new");
    id ws = send0(id, objc_getClass("NSWorkspace"), "sharedWorkspace");
    id front = send0(id, ws, "frontmostApplication");
    pid_t pid = send0(pid_t, front, "processIdentifier");
    send0(void, pool, "drain");
    return pid;
}

static uint32_t top_window(void) {
    CFArrayRef list = CGWindowListCreate(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    require(list != NULL, "window order");
    uint32_t top = 0;
    for (CFIndex i = 0; !top && i < CFArrayGetCount(list); i++) {
        uint32_t wid = (uintptr_t)CFArrayGetValueAtIndex(list, i);
        for (int j = 0; j < 4; j++) if (wid == ids[j]) top = wid;
    }
    CFRelease(list);
    return top;
}

static void check_focus(int index) {
    pump(150);
    if (index < 0) {
        require(front_pid() == getpid() && !focused_id, "empty workspace owns keyboard");
        id nsapp = send0(id, objc_getClass("NSApplication"), "sharedApplication");
        require(!send0(id, nsapp, "keyWindow"), "no key window");
        return;
    }
    require(front_pid() == child, "fixture is active");
    AXUIElementRef focused = NULL;
    require(!AXUIElementCopyAttributeValue(app, kAXFocusedWindowAttribute, (CFTypeRef *)&focused), "focus");
    require(CFEqual(focused, windows[index]) && focused_id == ids[index], "key window unchanged");
    CFRelease(focused);
}

#ifdef HM_WINDOW_TEST
static void grab_test(bool drag) {
    hm_frame f = {.wid = ids[0], .x = 450, .y = 160, .w = 360, .h = 250};
    hm_set_frames(&f, 1);
    hm_focus_window(f.wid, 1);
    check_focus(0);
    for (int i = 0; i < 12; i++) {
        f.x -= 5;
        hm_set_frames(&f, 1);
        pump(16);
    }
    double start = f.x;
    cursor = CGPointMake(start + 180, f.y + 14);
    require(matches(0, f) && top_window() == f.wid && hm_window_at(cursor.x, cursor.y) == f.wid,
            "fixture title bar under cursor");
    require(!CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft),
            "mouse available");
    CGEventRef event = CGEventCreate(NULL);
    original = CGEventGetLocation(event);
    CFRelease(event);
    mouse_source = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    post_mouse(kCGEventLeftMouseDown);
    pump(35);
    native_moves = writes = 0;
    measured_pid = child;
    bool monotone = true;
    double last = start;
    for (int tick = 1; tick <= 30; ++tick) {
        // Keep sending frames even after a real core would cancel the animation.
        f.x -= 5;
        hm_set_frames(&f, 1);
        if (drag) {
            cursor.x = start + 180 + round(tick * 250.0 / 30);
            post_mouse(kCGEventLeftMouseDragged);
        }
        pump(16);
        double x = position(windows[0]).x;
        if (x < last) monotone = false;
        last = x;
    }
    pump(60);
    measured_pid = 0;
    release_mouse();
    pump(300);
    double end = position(windows[0]).x;
    printf("%s: %u writes while held, %u native moves, x %.0f -> %.0f\n",
           drag ? "drag" : "click", (unsigned)writes, native_moves, start, end);
    require(!writes && monotone, "no animation writes during native press");
    if (drag) require(native_moves && fabs(end - start - 250) < 5, "native drag wins");
    else require(!native_moves && matches(0, f), "click resumes last frame");
    require(matches(0, border_frame()), "border follows grab");
}
#endif

static void check_hotkey(void) {
    require(!hm_hotkey_register(1337, HM_MOD_SHIFT | HM_MOD_CTRL | HM_MOD_ALT | HM_MOD_SUPER, kVK_F19),
            "register test hotkey");
    for (int down = 1; down >= 0; down--) {
        CGEventRef e = CGEventCreateKeyboardEvent(NULL, kVK_F19, down);
        CGEventSetFlags(e, kCGEventFlagMaskShift | kCGEventFlagMaskControl |
                           kCGEventFlagMaskAlternate | kCGEventFlagMaskCommand);
        CGEventPost(kCGSessionEventTap, e);
        CFRelease(e);
    }
    pump(150);
    hm_hotkey_clear();
    require(events[HM_EV_HOTKEY] == 1, "global hotkey");
    events[HM_EV_HOTKEY] = 0;
}

static void focus_test(void) {
    hm_focus_window(ids[1], 1);
    check_focus(1);
    hm_raise_window(ids[2]);
    check_focus(1);
    require(top_window() == ids[2], "raise within active app");
    hm_focus_window(0, 1);
    check_focus(-1);
    require(top_window() == ids[2], "empty workspace preserves order");
    check_hotkey();
    hm_raise_window(ids[3]);
    check_focus(-1);
    require(top_window() == ids[3], "raise inactive app window");
    hm_focus_window(ids[1], 1);
    check_focus(1);
    check_hotkey();
}

static void tab_test(void) {
    hm_focus_window(ids[3], 1);
    check_focus(3);
    uint32_t hidden = 0;
    for (int i = 0; i < 2; i++) {
        require(!kill(child, SIGUSR2), "select tab");
        await_count(HM_EV_WINDOW_DESTROYED, i + 1, "inactive tab removed");
        await_count(HM_EV_WINDOW_CREATED, 4 + i, "active tab discovered");
        uint32_t missing = 0;
        hm_window_info info;
        for (int j = 0; j < 4; j++) {
            if (hm_window_info_get(ids[j], &info)) continue;
            require(!missing, "only one hidden tab");
            missing = ids[j];
        }
        require(missing && missing != hidden, "tab switch updates membership");
        hidden = missing;
    }
}

int main(int argc, char **argv) {
    if (argc > 1) { fixture(!strcmp(argv[1], "ordered")); return 0; }
    setbuf(stdout, NULL);
    needs_display();
    needs_permission();
    queue_test();
    atexit(cleanup);
    launch(argv[0], false);
    offscreen();
    border.wid = ids[0];
    require(!hm_init(), "init");
    await_count(HM_EV_WINDOW_CREATED, 4, "initial discovery");
    hm_monitor displays[16];
    require(hm_monitors(displays, 16) > 0, "monitors");
    hm_monitor m = displays[0];
    printf("visible %.0f %.0f %.0f %.0f scale %.1f %.0f Hz\n", m.vx, m.vy, m.vw, m.vh, m.scale, m.hz);
    hm_frame_clock(1);
    pump(500);
    hm_frame_clock(0);
    int ticks = events[HM_EV_FRAME];
    printf("display ticks in 500 ms: %d\n", ticks);
    pump(50);
    require(ticks && ticks == events[HM_EV_FRAME], "display clock on/off");
    hm_window_info info;
    require(hm_window_info_get(ids[0], &info), "cache");
    uint8_t title[64];
    require(hm_window_title(ids[0], title, sizeof title) == strlen("landfall test") &&
            !memcmp(title, "landfall test", strlen("landfall test")), "title");
    hm_frame f = {.wid = ids[0], .x = 100, .y = 150, .w = info.w + 40, .h = info.h + 30};
    hm_frame outside = f;
    outside.x = -100000;
    hm_set_frames(&outside, 1);
    pump(100);
    require(matches(0, border_frame()), "border follows actual clamped frame");
    hm_set_frames(&f, 1);
    pump(100);
    require(matches(0, f), "move and resize");
    require(!border_from_outside(), "a write is not taken for an external move");
    latency_test(f);
    // Emulate an app finishing one point behind its acknowledged move.
    f.x = 250;
    hm_set_frames(&f, 1);
    pump(20);
    require(matches(0, f), "last move applied");
    CGPoint late = {f.x - 1, f.y};
    AXValueRef correction = AXValueCreate(kAXValueCGPointType, &late);
    require(!AXUIElementSetAttributeValue(windows[0], kAXPositionAttribute, correction), "late move");
    CFRelease(correction);
    pump(150);
    require(matches(0, f) && matches(0, border_frame()), "final position corrected");
    parked_resize_test(m);
#ifdef HM_WINDOW_TEST
    motion_test(4, false);
#endif
    animation_test();
    pump(150);
    printf("echoes: %d moved, %d resized\n", events[HM_EV_WINDOW_MOVED], events[HM_EV_WINDOW_RESIZED]);
    require(!events[HM_EV_WINDOW_MOVED] && !events[HM_EV_WINDOW_RESIZED], "move or resize echoed");
    CGPoint p = {140, 150};
    AXValueRef v = AXValueCreate(kAXValueCGPointType, &p);
    require(!AXUIElementSetAttributeValue(windows[0], kAXPositionAttribute, v), "external move");
    CFRelease(v);
    pump(150);
    require(events[HM_EV_WINDOW_MOVED] == 1, "external move event");
    require(matches(0, border_frame()), "border follows external move");
    require(border_from_outside(), "external move is not taken for a write");
    CGSize size = {260, 170};
    v = AXValueCreate(kAXValueCGSizeType, &size);
    require(!AXUIElementSetAttributeValue(windows[0], kAXSizeAttribute, v), "external resize");
    CFRelease(v);
    await_count(HM_EV_WINDOW_RESIZED, 1, "external resize event");
    require(matches(0, border_frame()), "border follows external resize");
    require(border_from_outside(), "external resize is not taken for a write");
    kill(child, SIGUSR1);
    await_count(HM_EV_TITLE_CHANGED, 1, "title changed");
    focus_test();
#ifdef HM_WINDOW_TEST
    grab_test(true);
    grab_test(false);
#endif
    hm_minimize_window(ids[1], 1);
    await_count(HM_EV_WINDOW_MINIMIZED, 1, "minimize");
    hm_minimize_window(ids[1], 0);
    await_count(HM_EV_WINDOW_DEMINIMIZED, 1, "restore");
    hm_close_window(ids[1]);
    await_count(HM_EV_WINDOW_DESTROYED, 1, "close");
    require(!AXUIElementSetAttributeValue(app, kAXHiddenAttribute, kCFBooleanTrue), "hide");
    await_count(HM_EV_APP_HIDDEN, 1, "hide event");
    require(hm_window_info_get(ids[0], &info) && (info.flags & HM_WIN_HIDDEN), "cached window hidden");
    require(!kill(child, SIGURG), "open while hidden");
    pump(300);
    // AppKit may unhide the app automatically when ordering the new window.
    if (!events[HM_EV_APP_SHOWN])
        require(!AXUIElementSetAttributeValue(app, kAXHiddenAttribute, kCFBooleanFalse), "unhide");
    await_count(HM_EV_APP_SHOWN, 1, "unhide event");
    require(hm_window_info_get(ids[0], &info) && !(info.flags & HM_WIN_HIDDEN), "cached window shown");
    await_count(HM_EV_WINDOW_CREATED, 5, "discover after unhide");
    pump(150);
    require(events[HM_EV_WINDOW_CREATED] == 5 && hm_window_info_get(extra_id, &info) &&
            info.flags == (HM_WIN_STANDARD | HM_WIN_RESIZABLE | HM_WIN_MOVABLE), "new window tileable once");
    kill(getpid(), SIGTERM);
    await_count(HM_EV_QUIT, 1, "terminate");
    kill(getpid(), SIGHUP);
    await_count(HM_EV_QUIT, 2, "hangup");
    require(hm_window_info_get(ids[0], &info), "final cache");
    f = (hm_frame){.wid = ids[0], .x = info.x + 50, .y = info.y, .w = info.w, .h = info.h};
    hm_set_frames(&f, 1);
    hm_shutdown();
    require(matches(0, f), "shutdown flush");
    require(matches(0, border_frame()), "border receives final frame");
    require(!AXUIElementSetAttributeValue(app, kAXHiddenAttribute, kCFBooleanTrue), "hide before startup");
    pump(150);
    memset(events, 0, sizeof events);
    require(!hm_init(), "start with hidden app");
    await_count(HM_EV_APP_HIDDEN, 1, "initial hidden state");
    pump(150);
    require(!events[HM_EV_WINDOW_CREATED] && !hm_window_info_get(ids[0], &info),
            "hidden app waits for unhide before discovery");
    hm_shutdown();
    cleanup();
    memset(events, 0, sizeof events);
    require(!hm_init(), "reinit");
    pump(100);
    launch(argv[0], false);
    await_count(HM_EV_WINDOW_CREATED, 4, "launch discovery");
    isolation_test(argv[0]);
    tab_test();
    cleanup();
    await_count(HM_EV_WINDOW_DESTROYED, 5, "termination");
#ifdef HM_WINDOW_TEST
    memset(events, 0, sizeof events);
    launch(argv[0], true);
    await_count(HM_EV_WINDOW_CREATED, 4, "occlusion fixture");
    motion_test(1, true);
    motion_test(4, true);
    cleanup();
#endif
    hm_shutdown();
    puts("PASS");
    return 0;
}

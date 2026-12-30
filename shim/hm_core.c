#include "hm_internal.h"
#include <ApplicationServices/ApplicationServices.h>
#include <CoreVideo/CoreVideo.h>
#include <dispatch/dispatch.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <objc/message.h>
#include <os/lock.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *);

static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static hm_event initial[256], *events = initial;
static size_t head, count, capacity = sizeof initial / sizeof *initial;
static CFRunLoopSourceRef wake;
static bool waiting, ticking;
static CVDisplayLinkRef display;
static const int numbers[] = {SIGINT, SIGTERM, SIGHUP};
enum { SIGNAL_COUNT = sizeof numbers / sizeof *numbers };
static dispatch_source_t signals[SIGNAL_COUNT];
static struct sigaction previous[SIGNAL_COUNT];

uint64_t hm_now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static hm_event *at(size_t i) {
    return &events[(head + i) % capacity];
}

static void enqueue(const hm_event *event, bool coalesce) {
    if (coalesce) {
        for (size_t i = count; i; --i) {
            hm_event *e = at(i - 1);
            if (event->kind == HM_EV_MOUSE_DRAG &&
                (e->kind == HM_EV_MOUSE_DOWN || e->kind == HM_EV_MOUSE_UP)) break;
            if (e->kind == event->kind && e->wid == event->wid) {
                *e = *event;
                return;
            }
        }
    }
    if (count == capacity) {
        hm_event *more = calloc(capacity * 2, sizeof *more);
        if (!more) abort();
        for (size_t i = 0; i < count; ++i) more[i] = *at(i);
        if (events != initial) free(events);
        events = more;
        capacity *= 2;
        head = 0;
    }
    *at(count++) = *event;
    if (waiting) {
        waiting = false;
        CFRunLoopSourceSignal(wake);
        CFRunLoopWakeUp(CFRunLoopGetMain());
    }
}

void hm_post(const hm_event *event) {
    os_unfair_lock_lock(&lock);
    enqueue(event, false);
    os_unfair_lock_unlock(&lock);
}

void hm_post_coalesced(const hm_event *event) {
    os_unfair_lock_lock(&lock);
    enqueue(event, true);
    os_unfair_lock_unlock(&lock);
}

// macOS announces display changes on a connection that AppKit owns. The notice wakes this run
// loop, but takes effect only when AppKit is asked for events. Until then even CoreGraphics
// reports the old displays, and no callback runs.
void hm_drain_appkit(void) {
    static id app;
    if (!app) app = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
    if (!app) return;
    static SEL next, type, send;
    if (!next) {
        next = sel_registerName("nextEventMatchingMask:untilDate:inMode:dequeue:");
        type = sel_registerName("type");
        send = sel_registerName("sendEvent:");
    }
    id event;
    while ((event = ((id (*)(id, SEL, unsigned long long, id, CFStringRef, BOOL))objc_msgSend)(
                app, next, ~0ull, nil, kCFRunLoopDefaultMode, YES))) {
        // Only AppKit's own events (13) matter. A key press would make an app without a window beep.
        if (((unsigned long (*)(id, SEL))objc_msgSend)(event, type) == 13)
            ((void (*)(id, SEL, id))objc_msgSend)(app, send, event);
    }
}

#define DRAIN_NS (20 * NSEC_PER_MSEC)

// A signalled source survives a post between the empty check and entering the loop.
static void perform(void *unused) { (void)unused; }

int32_t hm_next_event(hm_event *out, int32_t timeout_ms) {
    // Border updates and AX notifications share the main run loop. A sustained
    // backlog must still let them run between input events.
    static uint64_t service_at, drain_at;
    static bool drain_due;
    uint64_t deadline = timeout_ms < 0 ? UINT64_MAX : hm_now_ns() + timeout_ms * 1000000ull;
    bool ran = false;
    for (;;) {
        os_unfair_lock_lock(&lock);
        waiting = false;
        uint64_t now = hm_now_ns();
        if (count && (ran || now < service_at)) {
            *out = events[head];
            head = (head + 1) % capacity;
            count--;
            os_unfair_lock_unlock(&lock);
            return 1;
        }
        if (ran && now >= deadline) {
            os_unfair_lock_unlock(&lock);
            return 0;
        }
        if (!wake) {
            CFRunLoopSourceContext ctx = {.perform = perform};
            wake = CFRunLoopSourceCreate(NULL, 0, &ctx);
            CFRunLoopAddSource(CFRunLoopGetMain(), wake, kCFRunLoopDefaultMode);
        }
        waiting = !count;
        double wait = waiting && now < deadline ? (deadline - now) * 1e-9 : 0;
        os_unfair_lock_unlock(&lock);
        // The drain is too dear for every event. One that was skipped follows a little later.
        if (drain_due) wait = fmin(wait, now < drain_at ? (drain_at - now) * 1e-9 : 0);
        void *pool = objc_autoreleasePoolPush();
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, wait, true);
        uint64_t woke = hm_now_ns();
        drain_due = woke < drain_at;
        if (!drain_due) {
            hm_drain_appkit();
            drain_at = woke + DRAIN_NS;
        }
        objc_autoreleasePoolPop(pool);
        service_at = hm_now_ns() + 2 * NSEC_PER_MSEC;
        ran = true;
    }
}

static CVReturn tick(CVDisplayLinkRef link, const CVTimeStamp *now, const CVTimeStamp *output,
                     CVOptionFlags in, CVOptionFlags *out, void *ctx) {
    (void)link; (void)now; (void)output; (void)in; (void)out; (void)ctx;
    os_unfair_lock_lock(&lock);
    if (ticking) enqueue(&(hm_event){.kind = HM_EV_FRAME, .t_ns = hm_now_ns()}, true);
    os_unfair_lock_unlock(&lock);
    return kCVReturnSuccess;
}

// CVDisplayLink provides a refresh callback without an NSView or a visible window.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
// Creating the display link can take several refresh periods. Prepare it
// before accepting input, but keep it stopped until the first animation.
static bool prepare_clock(void) {
    if (display) return true;
    if (CVDisplayLinkCreateWithActiveCGDisplays(&display) != kCVReturnSuccess) return false;
    if (CVDisplayLinkSetOutputCallback(display, tick, NULL) == kCVReturnSuccess) return true;
    CVDisplayLinkRelease(display);
    display = NULL;
    return false;
}

void hm_frame_clock(int32_t on) {
    if (!!on == ticking) return;
    if (on && !prepare_clock()) return;
    os_unfair_lock_lock(&lock);
    ticking = !!on;
    if (!on) {
        size_t keep = 0;
        for (size_t i = 0; i < count; ++i)
            if (at(i)->kind != HM_EV_FRAME) *at(keep++) = *at(i);
        count = keep;
    }
    os_unfair_lock_unlock(&lock);
    hm_border_animating(on != 0);
    if (!on) {
        if (display) CVDisplayLinkStop(display);
    }
    else if (CVDisplayLinkStart(display) != kCVReturnSuccess) hm_frame_clock(0);
}

// The link is tied to the displays it was made for. It can go silent when one is unplugged,
// and an animation would then stop half way.
void hm_clock_displays_changed(void) {
    if (!display) return;
    CVDisplayLinkStop(display);
    CVDisplayLinkRelease(display);
    display = NULL;
    if (!prepare_clock() || (ticking && CVDisplayLinkStart(display) != kCVReturnSuccess)) hm_frame_clock(0);
}

static void quit(void *unused) {
    (void)unused;
    hm_post(&(hm_event){.kind = HM_EV_QUIT, .t_ns = hm_now_ns()});
}

int32_t hm_trusted(int32_t ask) {
    if (AXIsProcessTrusted()) return 1;
    if (!ask) return 0;
    // The prompt makes macOS list the app that started us, so the user only flips its switch.
    const void *key = kAXTrustedCheckOptionPrompt, *yes = kCFBooleanTrue;
    CFDictionaryRef options = CFDictionaryCreate(NULL, &key, &yes, 1, &kCFTypeDictionaryKeyCallBacks,
                                                 &kCFTypeDictionaryValueCallBacks);
    AXIsProcessTrustedWithOptions(options);
    CFRelease(options);
    return 0;
}

uint64_t hm_exe_path(uint8_t *buf, size_t cap) {
    char raw[PATH_MAX], real[PATH_MAX];
    uint32_t size = sizeof raw;
    if (_NSGetExecutablePath(raw, &size) || !realpath(raw, real)) return 0;
    size_t len = strlen(real);
    if (len > cap) return 0;
    memcpy(buf, real, len);
    return len;
}

uint32_t hm_uid(void) { return getuid(); }

int32_t hm_init(void) {
    if (!hm_trusted(0)) return -1;
    for (int i = 0; i < SIGNAL_COUNT; i++) {
        struct sigaction ignore = {.sa_handler = SIG_IGN};
        sigaction(numbers[i], &ignore, &previous[i]);
        signals[i] = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, numbers[i], 0,
                                             dispatch_get_main_queue());
        dispatch_source_set_event_handler_f(signals[i], quit);
        dispatch_resume(signals[i]);
    }
    void *pool = objc_autoreleasePoolPush();
    int failed = hm_window_start() || hm_input_start() || hm_border_start();
    objc_autoreleasePoolPop(pool);
    if (!failed) prepare_clock();
    if (failed) hm_shutdown();
    return failed ? -2 : 0;
}

void hm_shutdown(void) {
    hm_frame_clock(0);
    if (display) CVDisplayLinkRelease(display);
    display = NULL;
    hm_ipc_stop();
    hm_input_stop();
    hm_window_stop();
    hm_border_stop();
    for (int i = 0; i < SIGNAL_COUNT; i++) {
        if (!signals[i]) continue;
        dispatch_source_cancel(signals[i]);
        dispatch_release(signals[i]);
        signals[i] = NULL;
        sigaction(numbers[i], &previous[i], NULL);
    }
    if (wake) {
        CFRunLoopSourceInvalidate(wake);
        CFRelease(wake);
        wake = NULL;
    }
    os_unfair_lock_lock(&lock);
    if (events != initial) free(events);
    events = initial;
    capacity = sizeof initial / sizeof *initial;
    head = count = 0;
    os_unfair_lock_unlock(&lock);
}
#pragma clang diagnostic pop

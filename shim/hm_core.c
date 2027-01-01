#include "hm_internal.h"
#include <ApplicationServices/ApplicationServices.h>
#include <CoreVideo/CoreVideo.h>
#include <dispatch/dispatch.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <math.h>
#include <objc/message.h>
#include <os/lock.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *);

// The event loop has a thread of its own. The main thread belongs to AppKit and the window
// server, which can hold it for hundreds of milliseconds. A key press must not wait for that.
void hm_to_main(dispatch_function_t work, void *ctx) {
    if (pthread_main_np()) work(ctx);
    else dispatch_async_f(dispatch_get_main_queue(), ctx, work);
}

void hm_on_main(dispatch_function_t work, void *ctx) {
    if (pthread_main_np()) work(ctx);
    else dispatch_sync_f(dispatch_get_main_queue(), ctx, work);
}

static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static hm_event initial[256], *events = initial;
static size_t head, count, capacity = sizeof initial / sizeof *initial;
static dispatch_semaphore_t arrived;
static bool waiting, ticking;
// Guards the display link. Never held while one is made, which can take several refresh periods.
static os_unfair_lock clock_lock = OS_UNFAIR_LOCK_INIT;
static CVDisplayLinkRef display;
static atomic_bool running;
// The first tick of a display link comes one or two refreshes after its start, and an animation
// would stand still that long after its first frame. So it runs on for a while after a motion.
#define WARM_NS (3 * NSEC_PER_SEC)
// The last tick: when it came, when its frame is on the display, and the time to the next one.
// Ticks come up to 1 ms early or late. The time on the display is exact. Guarded by lock.
#define TICK_SLACK_NS (NSEC_PER_MSEC)
// How far ahead a tick is of its frame at 60 Hz. For the time before the first one.
#define TICK_LEAD_NS (24 * NSEC_PER_MSEC)
static struct { uint64_t at, shown, period; } last_tick;
static uint64_t warm_until;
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
            if (event->kind == HM_EV_SWIPE && e->kind == HM_EV_SWIPE_END) break;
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
        dispatch_semaphore_signal(arrived);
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

int32_t hm_next_event(hm_event *out, int32_t timeout_ms) {
    if (!arrived) {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        arrived = dispatch_semaphore_create(0);
    }
    dispatch_time_t deadline = timeout_ms < 0 ? DISPATCH_TIME_FOREVER
        : dispatch_time(DISPATCH_TIME_NOW, timeout_ms * (int64_t)NSEC_PER_MSEC);
    for (;;) {
        os_unfair_lock_lock(&lock);
        if (count) {
            *out = events[head];
            head = (head + 1) % capacity;
            count--;
            os_unfair_lock_unlock(&lock);
            return 1;
        }
        waiting = true;
        os_unfair_lock_unlock(&lock);
        if (!dispatch_semaphore_wait(arrived, deadline)) continue;
        os_unfair_lock_lock(&lock);
        bool late = !waiting;
        waiting = false;
        os_unfair_lock_unlock(&lock);
        if (!late) return 0;
        // An event came at the last moment. Its signal must not wake a later wait.
        dispatch_semaphore_wait(arrived, DISPATCH_TIME_FOREVER);
    }
}

static bool started, finished;

static void pump(double wait, bool drain) {
    static uint64_t drain_at;
    static bool drain_due;
    uint64_t now = hm_now_ns();
    // The drain is too dear for every source. One that was skipped follows a little later.
    if (drain && drain_due) wait = fmin(wait, now < drain_at ? (drain_at - now) * 1e-9 : 0);
    void *pool = objc_autoreleasePoolPush();
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, wait, true);
    uint64_t woke = hm_now_ns();
    drain_due = woke < drain_at;
    if (drain && !drain_due) {
        hm_drain_appkit();
        drain_at = woke + DRAIN_NS;
    }
    objc_autoreleasePoolPop(pool);
}

void hm_main_pump(double seconds) { pump(seconds, true); }

void hm_main_run(void) {
    // AppKit stays asleep until hm_init: a landfall that only says it already runs needs none.
    while (!finished) pump(3600, started);
    finished = false;
}

static void finish(void *unused) {
    (void)unused;
    finished = true;
    CFRunLoopStop(CFRunLoopGetMain());
}

void hm_main_stop(void) { hm_to_main(finish, NULL); }

uint64_t hm_frame_time(void) {
    uint64_t now = hm_now_ns();
    os_unfair_lock_lock(&lock);
    uint64_t at = last_tick.at + TICK_SLACK_NS, shown = last_tick.shown, period = last_tick.period;
    os_unfair_lock_unlock(&lock);
    if (!period) return now + TICK_LEAD_NS;
    // The display goes on at its pace while the link rests.
    return now > at ? shown + (now - at) / period * period : shown;
}

static void cool_down(void *unused);

static CVReturn tick(CVDisplayLinkRef link, const CVTimeStamp *now, const CVTimeStamp *output,
                     CVOptionFlags in, CVOptionFlags *out, void *ctx) {
    (void)link; (void)now; (void)in; (void)out; (void)ctx;
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    uint64_t at = hm_now_ns(), shown = output->hostTime * base.numer / base.denom;
    uint64_t period = output->videoTimeScale
        ? (uint64_t)output->videoRefreshPeriod * NSEC_PER_SEC / (uint64_t)output->videoTimeScale : 0;
    os_unfair_lock_lock(&lock);
    last_tick.at = at;
    last_tick.shown = shown;
    last_tick.period = period;
    if (ticking) enqueue(&(hm_event){.kind = HM_EV_FRAME, .t_ns = shown}, true);
    bool cold = !ticking && at >= warm_until;
    if (cold) warm_until = UINT64_MAX; // Asked once.
    os_unfair_lock_unlock(&lock);
    // A link cannot be stopped from its own callback.
    if (cold) dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), NULL, cool_down);
    return kCVReturnSuccess;
}

// CVDisplayLink provides a refresh callback without an NSView or a visible window.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static CVDisplayLinkRef make_clock(void) {
    CVDisplayLinkRef link = NULL;
    if (CVDisplayLinkCreateWithActiveCGDisplays(&link) != kCVReturnSuccess) return NULL;
    if (CVDisplayLinkSetOutputCallback(link, tick, NULL) == kCVReturnSuccess) return link;
    CVDisplayLinkRelease(link);
    return NULL;
}

static void discard_clock(CVDisplayLinkRef link) {
    if (!link) return;
    CVDisplayLinkStop(link);
    CVDisplayLinkRelease(link);
}

// Caller holds clock_lock.
static bool run_clock(void) {
    if (!running && display) running = CVDisplayLinkStart(display) == kCVReturnSuccess;
    return running;
}

static void cool_down(void *unused) {
    (void)unused;
    os_unfair_lock_lock(&clock_lock);
    os_unfair_lock_lock(&lock);
    // A motion or a key may have come in between. The next tick then asks again.
    bool cold = !ticking && warm_until == UINT64_MAX;
    os_unfair_lock_unlock(&lock);
    if (cold && running) {
        CVDisplayLinkStop(display);
        running = false;
    }
    os_unfair_lock_unlock(&clock_lock);
}

static void warm_up(void *unused) {
    (void)unused;
    os_unfair_lock_lock(&clock_lock);
    run_clock();
    os_unfair_lock_unlock(&clock_lock);
}

void hm_clock_warm(void) {
    os_unfair_lock_lock(&lock);
    warm_until = hm_now_ns() + WARM_NS;
    os_unfair_lock_unlock(&lock);
    if (!running) dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), NULL, warm_up);
}

// Caller holds clock_lock.
static void set_ticking(bool on) {
    os_unfair_lock_lock(&lock);
    ticking = on;
    warm_until = hm_now_ns() + WARM_NS;
    if (!on) {
        size_t keep = 0;
        for (size_t i = 0; i < count; ++i)
            if (at(i)->kind != HM_EV_FRAME) *at(keep++) = *at(i);
        count = keep;
    }
    os_unfair_lock_unlock(&lock);
}

static void animating(void *on) { hm_border_animating(on != NULL); }

void hm_frame_clock(int32_t on) {
    os_unfair_lock_lock(&clock_lock);
    if (!!on == ticking || (on && !display)) {
        os_unfair_lock_unlock(&clock_lock);
        return;
    }
    set_ticking(on);
    if (on && !run_clock()) set_ticking(on = false);
    os_unfair_lock_unlock(&clock_lock);
    hm_to_main(animating, on ? &ticking : NULL);
}

// The link is tied to the displays it was made for. It can go silent when one is unplugged,
// and an animation would then stop half way.
void hm_clock_displays_changed(void) {
    CVDisplayLinkRef next = make_clock();
    os_unfair_lock_lock(&clock_lock);
    CVDisplayLinkRef old = display;
    display = next;
    running = false;
    os_unfair_lock_lock(&lock);
    last_tick.period = 0;
    os_unfair_lock_unlock(&lock);
    bool stopped = ticking && !run_clock();
    if (stopped) set_ticking(false);
    os_unfair_lock_unlock(&clock_lock);
    discard_clock(old);
    if (stopped) hm_border_animating(false);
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

static void start_modules(void *result) {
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
    // Made before the first animation, but not running yet.
    if (!failed) hm_clock_displays_changed();
    started = true;
    *(int *)result = failed;
}

int32_t hm_init(void) {
    if (!hm_trusted(0)) return -1;
    int failed;
    hm_on_main(start_modules, &failed);
    if (failed) hm_shutdown();
    return failed ? -2 : 0;
}

static void stop_modules(void *unused) {
    (void)unused;
    hm_frame_clock(0);
    os_unfair_lock_lock(&clock_lock);
    CVDisplayLinkRef old = display;
    display = NULL;
    running = false;
    os_unfair_lock_unlock(&clock_lock);
    discard_clock(old);
    hm_ipc_stop();
    hm_swipe_stop();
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
    started = false;
    os_unfair_lock_lock(&lock);
    if (events != initial) free(events);
    events = initial;
    capacity = sizeof initial / sizeof *initial;
    head = count = 0;
    os_unfair_lock_unlock(&lock);
}

void hm_shutdown(void) { hm_on_main(stop_modules, NULL); }
#pragma clang diagnostic pop

// Swipes with three to five fingers. While macOS has a use of its own for such a swipe, it hides
// the fingers from event taps and sends the Dock a finished gesture that does not say how many
// there are. So the fingers come from MultitouchSupport, the private framework below AppKit, and
// the taps here only keep a swipe that landfall takes away from the Dock and the apps.
#include "hm_internal.h"
#include <ApplicationServices/ApplicationServices.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <math.h>
#include <os/lock.h>
#include <string.h>

enum { LEAST_FINGERS = 3, MOST_FINGERS = 5, MAX_FINGERS = 16, MAX_PADS = 4 };

// The fingers of one swipe do not start together: one can be 4 mm ahead of another, and the first
// steps go anywhere. From here on their direction counts. macOS decides at about the same distance.
#define START_MM 3.0
// A swipe that is not ours by now will not become ours.
#define GIVE_UP_MM 10.0
// A palm or a thumb that has moved less than REST_MM while the fingers went PALM_MM only rests.
#define PALM_MM 8.0
#define REST_MM 1.0
// Another finger that lands before the swipe has come this far belongs to it: four fingers do
// not touch down at the same moment.
#define LATE_MM 5.0
// A pad that has just appeared, or a Mac that has just woken up, needs a moment.
#define PAD_DELAY_NS (2 * (int64_t)NSEC_PER_SEC)

// One finger in a frame of MultitouchSupport.
typedef struct {
    int32_t frame;
    double time;
    int32_t id, state, finger, hand;
    float x, y; // 0 to 1, from the bottom left
    float speed_x, speed_y;
    float size;
    int32_t unknown;
    float angle, major, minor;
    float mm[4];
    int32_t unknowns[2];
    float density;
} mt_finger;
_Static_assert(sizeof(mt_finger) == 96, "the layout of a finger in MultitouchSupport");
enum { MT_LANDS = 3, MT_TOUCHES = 4 };

typedef int (*mt_callback)(void *device, const mt_finger *fingers, int count, double time, int frame);
static struct {
    CFArrayRef (*list)(void);
    void (*listen)(void *, mt_callback);
    void (*unlisten)(void *, mt_callback);
    int (*start)(void *, int);
    int (*stop)(void *);
    int (*size)(void *, int *, int *); // in 1/100 mm
} mt;

// Event types and fields of CGEvent that have no public name.
enum { GESTURE = 29, DOCK_CONTROL = 30 };
enum { FIELD_HID_TYPE = 110, FIELD_MOTION = 123, FIELD_PHASE = 132 };
enum { DOCK_SWIPE = 23, SIDEWAYS = 1, BEGAN = 1, ENDED = 4, CANCELLED = 8 };

typedef struct {
    int32_t id;
    double x0, y0, x, y; // mm
    bool swipes;         // false for a palm or a thumb that only rests
} finger;

typedef struct {
    void *device;
    double width, height; // mm
    finger fingers[MAX_FINGERS];
    int count;
    // OPEN: the fingers have not moved far enough. CLOSED: not ours, until another one lands.
    enum { CLOSED, OPEN, TAKEN } state;
    bool lingers; // fingers of a swipe that was ours are still down
    uint32_t swiping, mods;
} pad;

static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
// All guarded by lock.
static pad pads[MAX_PADS];
static uint32_t combos[MOST_FINGERS - LEAST_FINGERS + 1];
static bool dock_held;          // the Dock did not see the start of its swipe, so it gets no more of it
static bool hushed;             // hush_tap is on
static double content_sign = 1; // -1 when the content moves against the fingers
// The Dock's tap is always on. The other one sees every scroll, so it is on only from a swipe to
// the next touch.
static CFMachPortRef dock_tap, hush_tap;

// Main thread.
static CFArrayRef devices;
static IONotificationPortRef pad_port;
static io_iterator_t pad_arrivals, pad_departures;
static bool started;

static bool is_bound(void) {
    for (size_t i = 0; i < sizeof combos / sizeof *combos; i++) if (combos[i]) return true;
    return false;
}

static double travel(const finger *f) { return hypot(f->x - f->x0, f->y - f->y0); }

// Caller holds lock. Takes the swipe if it is one of ours. sideways: macOS has named the direction.
static void decide(pad *p, bool sideways) {
    double far = 0, x = 0, y = 0;
    for (int i = 0; i < p->count; i++) far = fmax(far, travel(&p->fingers[i]));
    if (far < START_MM && !sideways) return;
    uint32_t swiping = 0;
    for (int i = 0; i < p->count; i++) {
        finger *f = &p->fingers[i];
        f->swipes = far < PALM_MM || travel(f) >= REST_MM;
        if (!f->swipes) continue;
        swiping++;
        x += f->x - f->x0;
        y += f->y - f->y0;
    }
    // The fingers of a pinch move against each other.
    if (!sideways) sideways = fabs(x) > fabs(y) && fabs(x) >= swiping * far / 2;
    uint32_t mods = hm_input_mods();
    if (!sideways || swiping < LEAST_FINGERS || swiping > MOST_FINGERS ||
        !(combos[swiping - LEAST_FINGERS] >> mods & 1)) {
        if (far >= GIVE_UP_MM) p->state = CLOSED;
        return;
    }
    p->state = TAKEN;
    p->lingers = true;
    p->swiping = swiping;
    p->mods = mods;
    // The strip starts to move from here, without a jump.
    for (int i = 0; i < p->count; i++) {
        p->fingers[i].x0 = p->fingers[i].x;
        p->fingers[i].y0 = p->fingers[i].y;
    }
}

// Caller holds lock. Takes in one frame and gives the event to report, if any. landed: a finger
// touched down.
static hm_event track(pad *p, const mt_finger *in, int n, double time, bool *landed) {
    finger now[MAX_FINGERS];
    int count = 0;
    uint32_t stay = 0;
    double x = 0;
    for (int i = 0; i < n && count < MAX_FINGERS; i++) {
        if (in[i].state != MT_LANDS && in[i].state != MT_TOUCHES) continue;
        finger f = {.id = in[i].id, .x = in[i].x * p->width, .y = in[i].y * p->height};
        f.x0 = f.x;
        f.y0 = f.y;
        bool known = false;
        for (int k = 0; k < p->count && !known; k++) {
            const finger *old = &p->fingers[k];
            if (old->id != f.id) continue;
            known = true;
            f.x0 = old->x0;
            f.y0 = old->y0;
            f.swipes = old->swipes;
        }
        if (!known) *landed = true;
        if (f.swipes) {
            stay++;
            x += f.x - f.x0;
        }
        now[count++] = f;
    }
    bool lifted = count < p->count;
    memcpy(p->fingers, now, count * sizeof *now);
    p->count = count;
    if (!count) p->lingers = false;

    if (p->state == TAKEN) {
        bool late = *landed && fabs(x) < LATE_MM * p->swiping;
        if (stay == p->swiping && !late)
            return (hm_event){.kind = HM_EV_SWIPE, .a = p->swiping, .b = p->mods, .x = content_sign * x / stay, .t_ns = time * 1e9};
        p->state = CLOSED;
        return (hm_event){.kind = HM_EV_SWIPE_END, .a = late, .t_ns = time * 1e9};
    }
    if (*landed) {
        p->state = OPEN;
        for (int i = 0; i < count; i++) {
            finger *f = &p->fingers[i];
            f->x0 = f->x;
            f->y0 = f->y;
            f->swipes = false;
        }
    } else if (p->state == OPEN) {
        // Three fingers that are left of four are no swipe with three.
        if (lifted) p->state = CLOSED;
        else decide(p, false);
    }
    return (hm_event){0};
}

// Without natural scrolling macOS turns its own swipes around too.
static double read_sign(void) {
    CFPreferencesAppSynchronize(kCFPreferencesAnyApplication);
    Boolean there = false;
    Boolean natural = CFPreferencesGetAppBooleanValue(CFSTR("com.apple.swipescrolldirection"),
                                                      kCFPreferencesAnyApplication, &there);
    return !there || natural ? 1 : -1;
}

// On a thread of MultitouchSupport, about 120 times a second while something touches the pad.
static int on_frame(void *device, const mt_finger *fingers, int count, double time, int frame) {
    (void)frame;
    bool landed = false, ready = false, hush = false;
    CFMachPortRef tap = NULL;
    os_unfair_lock_lock(&lock);
    for (pad *p = pads; p < pads + MAX_PADS; p++) {
        if (p->device != device) continue;
        hm_event event = track(p, fingers, count, time, &landed);
        if (event.kind == HM_EV_SWIPE) hm_post_coalesced(&event);
        else if (event.kind) hm_post(&event);
        ready = landed && p->count >= LEAST_FINGERS && is_bound();
        // A new touch ends the momentum of the last swipe.
        hush = p->state == TAKEN || (hushed && !landed);
        if (hush != hushed && hush_tap) {
            hushed = hush;
            tap = (CFMachPortRef)CFRetain(hush_tap);
        }
        break;
    }
    os_unfair_lock_unlock(&lock);
    // The window server answers this one, and it may wait for a tap that waits for the lock.
    if (tap) {
        CGEventTapEnable(tap, hush);
        CFRelease(tap);
    }
    if (!ready) return 0;
    hm_clock_warm();
    double sign = read_sign();
    os_unfair_lock_lock(&lock);
    content_sign = sign;
    os_unfair_lock_unlock(&lock);
    return 0;
}

// Caller holds lock. The Dock is about to get a swipe of its own: is it one of ours?
static bool takes_dock_swipe(int64_t motion) {
    for (pad *p = pads; p < pads + MAX_PADS; p++) {
        // It cannot wait: the Dock sees all of its swipe or nothing.
        if (p->state == OPEN && motion == SIDEWAYS) decide(p, true);
        if (p->state == OPEN) p->state = CLOSED;
        if (p->state == TAKEN || p->lingers) return true;
    }
    return false;
}

static CGEventRef on_gesture(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *info) {
    (void)proxy;
    bool keep = false;
    os_unfair_lock_lock(&lock);
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        bool on = info == &dock_tap || hushed;
        CFMachPortRef tap = *(CFMachPortRef *)info;
        os_unfair_lock_unlock(&lock);
        if (on && tap) CGEventTapEnable(tap, true);
        return event;
    }
    if (type == DOCK_CONTROL) {
        if (CGEventGetIntegerValueField(event, FIELD_HID_TYPE) == DOCK_SWIPE) {
            int64_t phase = CGEventGetIntegerValueField(event, FIELD_PHASE);
            if (phase == BEGAN) dock_held = takes_dock_swipe(CGEventGetIntegerValueField(event, FIELD_MOTION));
            keep = dock_held;
            if (phase == ENDED || phase == CANCELLED) dock_held = false;
        }
    } else {
        // macOS turns a swipe that it has no use for into a scroll, with momentum after it.
        for (pad *p = pads; p < pads + MAX_PADS; p++) keep |= p->lingers;
        if (type == kCGEventScrollWheel) {
            keep |= CGEventGetIntegerValueField(event, kCGScrollWheelEventMomentumPhase) != 0;
            // An app that saw the scroll begin, with the first two fingers, has to see it end.
            if (CGEventGetIntegerValueField(event, kCGScrollWheelEventScrollPhase) == kCGScrollPhaseEnded) keep = false;
        }
    }
    os_unfair_lock_unlock(&lock);
    return keep ? NULL : event;
}

// ---- trackpads, all on the main thread ----

static void stop_pads(void) {
    if (!devices) return;
    for (CFIndex i = 0; i < CFArrayGetCount(devices); i++) {
        void *device = (void *)CFArrayGetValueAtIndex(devices, i);
        mt.unlisten(device, on_frame);
        mt.stop(device);
    }
    bool taken = false;
    os_unfair_lock_lock(&lock);
    for (pad *p = pads; p < pads + MAX_PADS; p++) taken |= p->state == TAKEN;
    memset(pads, 0, sizeof pads);
    os_unfair_lock_unlock(&lock);
    CFRelease(devices);
    devices = NULL;
    // Its fingers will never be seen to lift.
    if (taken) hm_post(&(hm_event){.kind = HM_EV_SWIPE_END, .a = 1});
}

static void start_pads(void *unused) {
    (void)unused;
    if (!started) return;
    stop_pads();
    devices = mt.list();
    if (!devices) return;
    CFIndex n = CFArrayGetCount(devices);
    for (CFIndex i = 0; i < n && i < MAX_PADS; i++) {
        void *device = (void *)CFArrayGetValueAtIndex(devices, i);
        int w = 0, h = 0;
        if (mt.size(device, &w, &h) || w <= 0 || h <= 0) w = 12000, h = 7500;
        os_unfair_lock_lock(&lock);
        pads[i] = (pad){.device = device, .width = w / 100.0, .height = h / 100.0};
        os_unfair_lock_unlock(&lock);
        mt.listen(device, on_frame);
        mt.start(device, 0);
    }
}

// After sleep a pad can stay silent, and one that connects is not in the list yet.
void hm_swipe_renew(void) {
    if (started) dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, PAD_DELAY_NS), dispatch_get_main_queue(), NULL, start_pads);
}

static void drain(io_iterator_t pads_found) {
    for (io_object_t one; (one = IOIteratorNext(pads_found));) IOObjectRelease(one);
}

static void on_pads_changed(void *unused, io_iterator_t pads_found) {
    (void)unused;
    drain(pads_found);
    hm_swipe_renew();
}

static bool load_framework(void) {
    void *lib = dlopen("/System/Library/PrivateFrameworks/MultitouchSupport.framework/MultitouchSupport", RTLD_LAZY);
    if (!lib) return false;
    mt.list = dlsym(lib, "MTDeviceCreateList");
    mt.listen = dlsym(lib, "MTRegisterContactFrameCallback");
    mt.unlisten = dlsym(lib, "MTUnregisterContactFrameCallback");
    mt.start = dlsym(lib, "MTDeviceStart");
    mt.stop = dlsym(lib, "MTDeviceStop");
    mt.size = dlsym(lib, "MTDeviceGetSensorSurfaceDimensions");
    return mt.list && mt.listen && mt.unlisten && mt.start && mt.stop && mt.size;
}

static void start(void *unused) {
    (void)unused;
    if (started || !load_framework()) return;
    CFMachPortRef dock = hm_input_tap(CGEventMaskBit(DOCK_CONTROL), on_gesture, &dock_tap);
    CFMachPortRef hush = hm_input_tap(CGEventMaskBit(GESTURE) | CGEventMaskBit(kCGEventScrollWheel), on_gesture, &hush_tap);
    if (hush) CGEventTapEnable(hush, false);
    os_unfair_lock_lock(&lock);
    dock_tap = dock;
    hush_tap = hush;
    hushed = false;
    os_unfair_lock_unlock(&lock);
    started = true;
    pad_port = IONotificationPortCreate(kIOMainPortDefault);
    if (pad_port) {
        IONotificationPortSetDispatchQueue(pad_port, dispatch_get_main_queue());
        IOServiceAddMatchingNotification(pad_port, kIOFirstMatchNotification, IOServiceMatching("AppleMultitouchDevice"),
                                         on_pads_changed, NULL, &pad_arrivals);
        IOServiceAddMatchingNotification(pad_port, kIOTerminatedNotification, IOServiceMatching("AppleMultitouchDevice"),
                                         on_pads_changed, NULL, &pad_departures);
        // A notification is armed once its list has been read.
        drain(pad_arrivals);
        drain(pad_departures);
    }
    start_pads(NULL);
}

void hm_swipe_binds(uint32_t three, uint32_t four, uint32_t five) {
    static bool asked;
    os_unfair_lock_lock(&lock);
    combos[0] = three;
    combos[1] = four;
    combos[2] = five;
    bool bound = is_bound();
    os_unfair_lock_unlock(&lock);
    // Without a gesture in the config nothing of this runs.
    if (!bound || asked) return;
    asked = true;
    hm_to_main(start, NULL);
}

static void drop_tap(CFMachPortRef *tap) {
    os_unfair_lock_lock(&lock);
    CFMachPortRef old = *tap;
    *tap = NULL;
    os_unfair_lock_unlock(&lock);
    if (!old) return;
    CFMachPortInvalidate(old);
    CFRelease(old);
}

void hm_swipe_stop(void) {
    if (!started) return;
    started = false;
    if (pad_arrivals) IOObjectRelease(pad_arrivals);
    if (pad_departures) IOObjectRelease(pad_departures);
    if (pad_port) IONotificationPortDestroy(pad_port);
    pad_arrivals = pad_departures = 0;
    pad_port = NULL;
    stop_pads();
    drop_tap(&dock_tap);
    drop_tap(&hush_tap);
}

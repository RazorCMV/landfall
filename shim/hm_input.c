#include "hm_internal.h"
#include <CoreGraphics/CoreGraphics.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { KEY_COUNT = 256, MOD_COUNT = 16 };

typedef struct {
    uint32_t id;
    bool bound;
} binding;

static os_unfair_lock keys_lock = OS_UNFAIR_LOCK_INIT;
static binding keys[MOD_COUNT][KEY_COUNT];
// Bit N: some key is bound with the modifiers N.
static _Atomic uint32_t key_combos;
static bool captured[KEY_COUNT];
static CFMachPortRef input_tap, follow_tap;
static _Atomic uint32_t mouse_combos[2];
static _Atomic uint32_t held_mods;
static pthread_t input_thread;
static CFRunLoopRef input_loop;
static CFRunLoopSourceRef stop_source;
static bool dragging[2], following;
static CGPoint drag_point[2];
// The input thread follows the mouse, and the event loop warps it.
static os_unfair_lock move_lock = OS_UNFAIR_LOCK_INIT;
static CFRunLoopTimerRef follow_timer;
static hm_event last_move;
static uint64_t move_interval, next_move, last_warp;
static unsigned warping;

typedef struct {
    uint32_t id;
    CGRect rect;
} hit_window;

typedef struct {
    hit_window *windows;
    size_t capacity, count;
} snapshot;

static snapshot *front, *spare, *pending;
static uint32_t pointer_window;
static uint64_t refresh_at;

static uint64_t now(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void warp(void *ctx) {
    CGPoint *to = ctx;
    if (CGWarpMouseCursorPosition(*to) == kCGErrorSuccess) CGAssociateMouseAndMouseCursorPosition(true);
    free(to);
    os_unfair_lock_lock(&move_lock);
    last_warp = now();
    warping--;
    os_unfair_lock_unlock(&move_lock);
}

// The window server can take its time, so the event loop does not wait for it.
void hm_warp_cursor(double x, double y) {
    static dispatch_queue_t queue;
    if (!queue) queue = dispatch_queue_create("landfall.warp", DISPATCH_QUEUE_SERIAL);
    CGPoint *to = malloc(sizeof *to);
    if (!to) return;
    *to = CGPointMake(x, y);
    // Neither the throttle timer nor queued tap events may undo keyboard focus.
    os_unfair_lock_lock(&move_lock);
    warping++;
    last_move.kind = 0;
    pointer_window = 0;
    next_move = 0;
    os_unfair_lock_unlock(&move_lock);
    dispatch_async_f(queue, to, warp);
}

static void refresh_windows(snapshot *map) {
    map->count = 0;
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly |
                                                 kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (!list) return;
    size_t n = CFArrayGetCount(list);
    if (n > map->capacity) {
        hit_window *buffer = realloc(map->windows, n * sizeof(*buffer));
        if (!buffer) {
            CFRelease(list);
            return;
        }
        map->windows = buffer;
        map->capacity = n;
    }
    int pid = getpid();
    for (size_t i = 0; i < n; i++) {
        CFDictionaryRef info = CFArrayGetValueAtIndex(list, i);
        // Per-window border panels share the normal layer with their targets.
        int owner, sharing;
        if (CFNumberGetValue(CFDictionaryGetValue(info, kCGWindowOwnerPID), kCFNumberIntType, &owner) &&
            owner == pid &&
            CFNumberGetValue(CFDictionaryGetValue(info, kCGWindowSharingState), kCFNumberIntType, &sharing) &&
            sharing == kCGWindowSharingNone) continue;
        int layer;
        double alpha;
        hit_window *w = &map->windows[map->count];
        if (CFNumberGetValue(CFDictionaryGetValue(info, kCGWindowLayer), kCFNumberIntType, &layer) &&
            layer == 0 &&
            CFNumberGetValue(CFDictionaryGetValue(info, kCGWindowAlpha), kCFNumberDoubleType, &alpha) &&
            alpha > 0 &&
            CFNumberGetValue(CFDictionaryGetValue(info, kCGWindowNumber), kCFNumberSInt32Type, &w->id) &&
            CGRectMakeWithDictionaryRepresentation(CFDictionaryGetValue(info, kCGWindowBounds), &w->rect))
            map->count++;
    }
    CFRelease(list);
}

static void destroy_snapshot(snapshot *map) {
    if (!map) return;
    free(map->windows);
    free(map);
}

static void publish_snapshot(void *context) {
    snapshot *map = context;
    if (pending != map) {
        // Input stopped while WindowServer was preparing the list.
        destroy_snapshot(map);
        return;
    }
    spare = front;
    front = map;
    pending = NULL;
    refresh_at = now() + 50000000;
}

static void load_snapshot(void *context) {
    refresh_windows(context);
    dispatch_async_f(dispatch_get_main_queue(), context, publish_snapshot);
}

static void warm_cache(void) {
    if (front) return;
    front = calloc(1, sizeof(*front));
    if (!front) return;
    refresh_windows(front);
    refresh_at = now() + 50000000;
}

uint32_t hm_window_at(double x, double y) {
    warm_cache();
    if (!front) return 0;
    uint64_t t = now();
    if (t >= refresh_at && !pending) {
        if (!following) {
            refresh_windows(front);
            refresh_at = now() + 50000000;
        } else {
            pending = spare ? spare : calloc(1, sizeof(*pending));
            spare = NULL;
            if (pending)
                dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), pending, load_snapshot);
        }
    }
    // The annotation accounts for raises and moves since the last snapshot.
    os_unfair_lock_lock(&move_lock);
    uint32_t pointed = t < next_move && x == last_move.x && y == last_move.y ? pointer_window : 0;
    os_unfair_lock_unlock(&move_lock);
    for (size_t i = 0; pointed && i < front->count; i++)
        if (front->windows[i].id == pointed) return pointed;
    for (size_t i = 0; i < front->count; i++) {
        hit_window w = front->windows[i];
        if (CGRectContainsPoint(w.rect, CGPointMake(x, y))) return w.id;
    }
    return 0;
}

void hm_mouse_binds(uint32_t left, uint32_t right) {
    mouse_combos[0] = left;
    mouse_combos[1] = right;
}

int32_t hm_hotkey_register(uint32_t id, uint32_t mods, uint32_t keycode) {
    if (mods >= MOD_COUNT || keycode >= KEY_COUNT) return -1;
    os_unfair_lock_lock(&keys_lock);
    keys[mods][keycode] = (binding){id, true};
    os_unfair_lock_unlock(&keys_lock);
    key_combos |= 1u << mods;
    return 0;
}

void hm_hotkey_clear(void) {
    // A key held across a config reload still needs its key-up swallowed.
    os_unfair_lock_lock(&keys_lock);
    memset(keys, 0, sizeof(keys));
    os_unfair_lock_unlock(&keys_lock);
    key_combos = 0;
}

static uint32_t modifiers(CGEventFlags flags) {
    return ((flags & kCGEventFlagMaskShift) ? HM_MOD_SHIFT : 0) |
           ((flags & kCGEventFlagMaskControl) ? HM_MOD_CTRL : 0) |
           ((flags & kCGEventFlagMaskAlternate) ? HM_MOD_ALT : 0) |
           ((flags & kCGEventFlagMaskCommand) ? HM_MOD_SUPER : 0);
}

static CGEventRef button_event(CGEventType type, CGEventRef event) {
    bool right = type == kCGEventRightMouseDown || type == kCGEventRightMouseDragged ||
                 type == kCGEventRightMouseUp;
    bool down = type == kCGEventLeftMouseDown || type == kCGEventRightMouseDown;
    bool up = type == kCGEventLeftMouseUp || type == kCGEventRightMouseUp;
    uint32_t mods = modifiers(CGEventGetFlags(event));
    // Own the whole gesture, including its up if a modifier was released first.
    if (down) dragging[right] = mouse_combos[right] >> mods & 1;
    bool swallowed = dragging[right];
    // Keep the target from mouse-down even when the cursor crosses another tile.
    uint32_t wid = 0;
    if (down) {
        wid = CGEventGetIntegerValueField(event, kCGMouseEventWindowUnderMousePointerThatCanHandleThisEvent);
        if (!wid) wid = CGEventGetIntegerValueField(event, kCGMouseEventWindowUnderMousePointer);
    }
    if (!right && !swallowed && (down || up)) hm_window_press(wid);
    if (!swallowed && type != kCGEventLeftMouseUp) return event;
    CGPoint p = CGEventGetLocation(event);
    if (swallowed) drag_point[right] = p;
    hm_event e = {.a = right, .b = mods, .x = p.x, .y = p.y, .t_ns = CGEventGetTimestamp(event)};
    if (down) {
        e.kind = HM_EV_MOUSE_DOWN;
        e.wid = wid;
        hm_post(&e);
    } else if (up) {
        dragging[right] = false;
        e.kind = HM_EV_MOUSE_UP;
        e.b = swallowed;
        hm_post(&e);
    } else {
        e.kind = HM_EV_MOUSE_DRAG;
        hm_post_coalesced(&e);
    }
    return swallowed ? NULL : event;
}

// Caller holds move_lock.
static hm_event take_move(void) {
    hm_event move = last_move;
    if (move.kind) next_move = now() + move_interval;
    last_move.kind = 0;
    return move;
}

static void post_move(CFRunLoopTimerRef timer, void *info) {
    (void)timer;
    (void)info;
    os_unfair_lock_lock(&move_lock);
    hm_event move = take_move();
    os_unfair_lock_unlock(&move_lock);
    if (move.kind) hm_post_coalesced(&move);
}

static void moved(CGEventRef event) {
    uint64_t timestamp = CGEventGetTimestamp(event);
    CGPoint p = CGEventGetLocation(event);
    uint32_t under = CGEventGetIntegerValueField(event, kCGMouseEventWindowUnderMousePointerThatCanHandleThisEvent);
    hm_event due = {0};
    os_unfair_lock_lock(&move_lock);
    if (follow_timer && !warping && timestamp >= last_warp) {
        pointer_window = under;
        bool scheduled = last_move.kind != 0;
        last_move = (hm_event){.kind = HM_EV_MOUSE_MOVED, .x = p.x, .y = p.y, .t_ns = timestamp};
        uint64_t t = now();
        if (t >= next_move) due = take_move();
        else if (!scheduled)
            CFRunLoopTimerSetNextFireDate(follow_timer, CFAbsoluteTimeGetCurrent() + (next_move - t) * 1e-9);
    }
    os_unfair_lock_unlock(&move_lock);
    if (due.kind) hm_post_coalesced(&due);
}

static CGEventRef on_input(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *info) {
#ifdef HM_INPUT_TEST
    extern void hm_test_tap_enter(void);
    hm_test_tap_enter();
#endif
    (void)proxy;
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (info == &input_tap) {
            // A release can pass through unseen while the tap is disabled.
            hm_window_press(0);
            for (unsigned i = 0; i < 2; i++) {
                if (!dragging[i]) continue;
                dragging[i] = false;
                hm_post(&(hm_event){.kind = HM_EV_MOUSE_UP, .a = i, .b = 1, .t_ns = now(),
                                    .x = drag_point[i].x, .y = drag_point[i].y});
            }
        }
        CGEventTapEnable(*(CFMachPortRef *)info, true);
        return event;
    }

    if (type == kCGEventMouseMoved) {
        moved(event);
        return event;
    }
    if (type == kCGEventFlagsChanged) {
        // The modifiers of a bind go down some time before its key, and its key may start a motion.
        uint32_t mods = held_mods = modifiers(CGEventGetFlags(event));
        if (mods && (key_combos | mouse_combos[0] | mouse_combos[1]) >> mods & 1) hm_clock_warm();
        return event;
    }
    if (type != kCGEventKeyDown && type != kCGEventKeyUp) return button_event(type, event);

    uint64_t code = CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
    if (code >= KEY_COUNT) return event;
    if (type == kCGEventKeyUp) {
        if (!captured[code]) return event;
        captured[code] = false;
        return NULL;
    }

    uint32_t mods = modifiers(CGEventGetFlags(event));
    os_unfair_lock_lock(&keys_lock);
    binding key = keys[mods][code];
    os_unfair_lock_unlock(&keys_lock);
    bool repeat = CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat) != 0;
    // The app that received the down must also receive its repeats and up.
    if (repeat && !captured[code]) return event;
    if (!key.bound) {
        if (!repeat) captured[code] = false;
        return captured[code] ? NULL : event;
    }
    captured[code] = true;
    // CGEvent timestamps and hm_now_ns both use uptime in nanoseconds.
    hm_post(&(hm_event){.kind = HM_EV_HOTKEY, .a = key.id, .b = repeat,
                        .t_ns = CGEventGetTimestamp(event)});
    return NULL;
}

#ifdef HM_MOUSE_TEST
void hm_test_move(CGEventRef event) {
    on_input(NULL, kCGEventMouseMoved, event, &follow_tap);
}

void hm_test_tap_timeout(void) {
    CGEventTapEnable(input_tap, false);
    on_input(NULL, kCGEventTapDisabledByTimeout, NULL, &input_tap);
}
#endif

// Gives the tap to the input thread. NULL when macOS refused it.
static CFMachPortRef serve(CFMachPortRef tap) {
    CFRunLoopSourceRef source = tap ? CFMachPortCreateRunLoopSource(NULL, tap, 0) : NULL;
    if (source) {
        CFRunLoopAddSource(input_loop, source, kCFRunLoopCommonModes);
        CFRelease(source);
        return tap;
    }
    if (tap) CFRelease(tap);
    return NULL;
}

static bool attach(CFMachPortRef *tap, CGEventMask mask, CGEventTapOptions options) {
    *tap = serve(CGEventTapCreate(kCGAnnotatedSessionEventTap, kCGHeadInsertEventTap, options,
                                  mask, on_input, tap));
    return *tap != NULL;
}

// Gestures for the Dock are still on their way here. At the place of the other taps they have
// reached it.
CFMachPortRef hm_input_tap(CGEventMask mask, CGEventTapCallBack callback, void *info) {
    if (!input_loop) return NULL;
    return serve(CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                                  mask, callback, info));
}

uint32_t hm_input_mods(void) { return held_mods; }

static void detach(CFMachPortRef *tap) {
    if (!*tap) return;
    CFMachPortInvalidate(*tap);
    CFRelease(*tap);
    *tap = NULL;
}

static void stop_following(void) {
    detach(&follow_tap);
    os_unfair_lock_lock(&move_lock);
    CFRunLoopTimerRef timer = follow_timer;
    follow_timer = NULL;
    last_move.kind = 0;
    next_move = 0;
    pointer_window = 0;
    os_unfair_lock_unlock(&move_lock);
    if (!timer) return;
    CFRunLoopTimerInvalidate(timer);
    CFRelease(timer);
}

static void start_following(void) {
    if (!input_tap || follow_tap) return;
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(CGMainDisplayID());
    double hz = mode ? CGDisplayModeGetRefreshRate(mode) : 0;
    if (mode) CGDisplayModeRelease(mode);
    move_interval = 1e9 / (hz > 0 ? hz : 60);
    // A reusable timer delivers the final point even when the mouse stops mid-frame.
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1e9, 1e9, 0, 0, post_move, NULL);
    if (!timer) return;
    CFRunLoopAddTimer(input_loop, timer, kCFRunLoopCommonModes);
    os_unfair_lock_lock(&move_lock);
    follow_timer = timer;
    os_unfair_lock_unlock(&move_lock);
    if (!attach(&follow_tap, CGEventMaskBit(kCGEventMouseMoved), kCGEventTapOptionListenOnly)) stop_following();
}

static void follow(void *on) {
    following = on != NULL;
    if (following) start_following();
    else stop_following();
}

void hm_mouse_follow(int32_t on) { hm_to_main(follow, on ? &following : NULL); }

// A filtering tap must return before WindowServer can deliver the event.
// AppKit commits on the main run loop can themselves be waiting for WindowServer.
static void stop_input_loop(void *unused) {
    (void)unused;
    CFRunLoopStop(CFRunLoopGetCurrent());
}

static void *run_input(void *context) {
    pthread_setname_np("landfall.input");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    input_loop = (CFRunLoopRef)CFRetain(CFRunLoopGetCurrent());
    CFRunLoopAddSource(input_loop, stop_source, kCFRunLoopDefaultMode);
    dispatch_semaphore_signal(context);
    CFRunLoopRun();
    return NULL;
}

static bool start_input_loop(void) {
    CFRunLoopSourceContext ctx = {.perform = stop_input_loop};
    stop_source = CFRunLoopSourceCreate(NULL, -1, &ctx);
    if (!stop_source) return false;
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    if (pthread_create(&input_thread, NULL, run_input, ready)) {
        dispatch_release(ready);
        CFRelease(stop_source);
        stop_source = NULL;
        return false;
    }
    dispatch_semaphore_wait(ready, DISPATCH_TIME_FOREVER);
    dispatch_release(ready);
    return true;
}

static void join_input_loop(void) {
    if (!input_loop) return;
    CFRunLoopSourceSignal(stop_source);
    CFRunLoopWakeUp(input_loop);
    pthread_join(input_thread, NULL);
    CFRunLoopSourceInvalidate(stop_source);
    CFRelease(stop_source);
    CFRelease(input_loop);
    input_loop = NULL;
    stop_source = NULL;
}

int32_t hm_input_start(void) {
    if (input_tap) return 0;
    CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp) |
        CGEventMaskBit(kCGEventFlagsChanged) |
        CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventRightMouseDown) |
        CGEventMaskBit(kCGEventLeftMouseDragged) | CGEventMaskBit(kCGEventRightMouseDragged) |
        CGEventMaskBit(kCGEventLeftMouseUp) | CGEventMaskBit(kCGEventRightMouseUp);
    if (!start_input_loop()) return -1;
    if (!attach(&input_tap, mask, kCGEventTapOptionDefault)) {
        join_input_loop();
        return -1;
    }
    if (following) hm_mouse_follow(1);
    return 0;
}

void hm_input_stop(void) {
    hm_mouse_follow(0);
    join_input_loop();
    detach(&input_tap);
    hm_window_press(0);
    hm_hotkey_clear();
    memset(captured, 0, sizeof(captured));
    hm_mouse_binds(0, 0);
    memset(dragging, 0, sizeof(dragging));
    destroy_snapshot(front);
    destroy_snapshot(spare);
    front = spare = pending = NULL;
    refresh_at = 0;
}

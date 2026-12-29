#include "hm_internal.h"
#include <CoreGraphics/CoreGraphics.h>
#include <dispatch/dispatch.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { KEY_COUNT = 256, MOD_COUNT = 16 };

typedef struct {
    uint32_t id;
    bool bound;
} binding;

static binding keys[MOD_COUNT][KEY_COUNT];
static bool captured[KEY_COUNT];
static CFMachPortRef input_tap, follow_tap;
static uint32_t mouse_mods;
static bool dragging[2], following;
static CGPoint drag_point[2];
static CFRunLoopTimerRef follow_timer;
static hm_event last_move;
static uint64_t move_interval, next_move, last_warp;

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

void hm_warp_cursor(double x, double y) {
    if (CGWarpMouseCursorPosition(CGPointMake(x, y)) != kCGErrorSuccess) return;
    // Neither the throttle timer nor queued tap events may undo keyboard focus.
    last_warp = now();
    last_move.kind = 0;
    pointer_window = 0;
    next_move = 0;
    CGAssociateMouseAndMouseCursorPosition(true);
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
    if (pointer_window && t < next_move && x == last_move.x && y == last_move.y) {
        for (size_t i = 0; i < front->count; i++)
            if (front->windows[i].id == pointer_window) return pointer_window;
    }
    for (size_t i = 0; i < front->count; i++) {
        hit_window w = front->windows[i];
        if (CGRectContainsPoint(w.rect, CGPointMake(x, y))) return w.id;
    }
    return 0;
}

void hm_mouse_mod(uint32_t mods) {
    mouse_mods = mods;
}

int32_t hm_hotkey_register(uint32_t id, uint32_t mods, uint32_t keycode) {
    if (mods >= MOD_COUNT || keycode >= KEY_COUNT) return -1;
    keys[mods][keycode] = (binding){id, true};
    return 0;
}

void hm_hotkey_clear(void) {
    // A key held across a config reload still needs its key-up swallowed.
    memset(keys, 0, sizeof(keys));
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
    if (down) dragging[right] = mouse_mods && mods == mouse_mods;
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

static void post_move(CFRunLoopTimerRef timer, void *info) {
    (void)timer;
    (void)info;
    if (!last_move.kind) return;
    next_move = now() + move_interval;
    hm_post_coalesced(&last_move);
    last_move.kind = 0;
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
        uint64_t timestamp = CGEventGetTimestamp(event);
        if (timestamp < last_warp) return event;
        CGPoint p = CGEventGetLocation(event);
        pointer_window = CGEventGetIntegerValueField(event, kCGMouseEventWindowUnderMousePointerThatCanHandleThisEvent);
        bool scheduled = last_move.kind != 0;
        last_move = (hm_event){.kind = HM_EV_MOUSE_MOVED, .x = p.x, .y = p.y, .t_ns = timestamp};
        uint64_t t = now();
        if (t >= next_move) post_move(NULL, NULL);
        else if (!scheduled)
            CFRunLoopTimerSetNextFireDate(follow_timer, CFAbsoluteTimeGetCurrent() + (next_move - t) * 1e-9);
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

    binding key = keys[modifiers(CGEventGetFlags(event))][code];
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

static bool attach(CFMachPortRef *tap, CGEventMask mask, CGEventTapOptions options) {
    *tap = CGEventTapCreate(kCGAnnotatedSessionEventTap, kCGHeadInsertEventTap, options,
                            mask, on_input, tap);
    if (!*tap) return false;
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(NULL, *tap, 0);
    if (!source) {
        CFRelease(*tap);
        *tap = NULL;
        return false;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
    CFRelease(source);
    return true;
}

static void detach(CFMachPortRef *tap) {
    if (!*tap) return;
    CFMachPortInvalidate(*tap);
    CFRelease(*tap);
    *tap = NULL;
}

void hm_mouse_follow(int32_t on) {
    following = on != 0;
    if (!following) {
        detach(&follow_tap);
        if (follow_timer) {
            CFRunLoopTimerInvalidate(follow_timer);
            CFRelease(follow_timer);
            follow_timer = NULL;
        }
        last_move.kind = 0;
        next_move = 0;
        pointer_window = 0;
        return;
    }
    if (!input_tap || follow_tap) return;
    warm_cache();
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(CGMainDisplayID());
    double hz = mode ? CGDisplayModeGetRefreshRate(mode) : 0;
    if (mode) CGDisplayModeRelease(mode);
    move_interval = 1e9 / (hz > 0 ? hz : 60);
    // A reusable timer delivers the final point even when the mouse stops mid-frame.
    follow_timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1e9, 1e9, 0, 0, post_move, NULL);
    if (!follow_timer || !attach(&follow_tap, CGEventMaskBit(kCGEventMouseMoved), kCGEventTapOptionListenOnly)) {
        hm_mouse_follow(0);
        return;
    }
    CFRunLoopAddTimer(CFRunLoopGetMain(), follow_timer, kCFRunLoopCommonModes);
}

int32_t hm_input_start(void) {
    if (input_tap) return 0;
    CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp) |
        CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventRightMouseDown) |
        CGEventMaskBit(kCGEventLeftMouseDragged) | CGEventMaskBit(kCGEventRightMouseDragged) |
        CGEventMaskBit(kCGEventLeftMouseUp) | CGEventMaskBit(kCGEventRightMouseUp);
    if (!attach(&input_tap, mask, kCGEventTapOptionDefault)) return -1;
    if (following) hm_mouse_follow(1);
    return 0;
}

void hm_input_stop(void) {
    hm_mouse_follow(0);
    detach(&input_tap);
    hm_window_press(0);
    hm_hotkey_clear();
    memset(captured, 0, sizeof(captured));
    mouse_mods = 0;
    memset(dragging, 0, sizeof(dragging));
    destroy_snapshot(front);
    destroy_snapshot(spare);
    front = spare = pending = NULL;
    refresh_at = 0;
}

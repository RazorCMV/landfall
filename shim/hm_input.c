#include "hm_internal.h"
#include <CoreGraphics/CoreGraphics.h>
#include <string.h>

enum { KEY_COUNT = 256, MOD_COUNT = 16 };

typedef struct {
    uint32_t id;
    bool bound;
} binding;

static binding keys[MOD_COUNT][KEY_COUNT];
static bool captured[KEY_COUNT];
static CFMachPortRef input_tap;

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

static CGEventRef on_input(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *info) {
#ifdef HM_INPUT_TEST
    extern void hm_test_tap_enter(void);
    hm_test_tap_enter();
#endif
    (void)proxy;
    (void)info;
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        CGEventTapEnable(input_tap, true);
        return event;
    }

    uint64_t code = CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
    if (code >= KEY_COUNT) return event;
    if (type == kCGEventKeyUp) {
        if (!captured[code]) return event;
        captured[code] = false;
        return NULL;
    }

    binding key = keys[modifiers(CGEventGetFlags(event))][code];
    bool repeat = CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat) != 0;
    if (!key.bound) {
        if (!repeat) captured[code] = false;
        return captured[code] ? NULL : event;
    }
    captured[code] = true;
    hm_post(&(hm_event){.kind = HM_EV_HOTKEY, .a = key.id, .b = repeat});
    return NULL;
}

int32_t hm_input_start(void) {
    if (input_tap) return 0;
    CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp);
    input_tap = CGEventTapCreate(kCGAnnotatedSessionEventTap, kCGHeadInsertEventTap,
                                 kCGEventTapOptionDefault, mask, on_input, NULL);
    if (!input_tap) return -1;
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(NULL, input_tap, 0);
    if (!source) {
        hm_input_stop();
        return -1;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
    CFRelease(source);
    return 0;
}

void hm_input_stop(void) {
    if (input_tap) {
        CFMachPortInvalidate(input_tap);
        CFRelease(input_tap);
        input_tap = NULL;
    }
    hm_hotkey_clear();
    memset(captured, 0, sizeof(captured));
}

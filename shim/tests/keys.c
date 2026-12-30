// Needs: a display session and Accessibility permission.
// clang -O2 -Wall -Wextra -Werror -DHM_INPUT_TEST shim/{tests/keys,hm_input,hm_stubs}.c -framework ApplicationServices -framework CoreFoundation -o build/keys
#include "../hm_internal.h"
#include "needs.h"
#include <Carbon/Carbon.h>
#include <assert.h>
#include <stdatomic.h>
#include <time.h>

static uint64_t ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void pump(double seconds) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false);
}

static _Thread_local uint64_t entered;
static _Atomic uint64_t created;
static uint64_t latency;
static atomic_uint hotkeys, repeats;
static unsigned passed, leaked;

void hm_test_tap_enter(void) { entered = ns(); }

void hm_post(const hm_event *ev) {
    assert(ev->kind == HM_EV_HOTKEY && ev->a == 41);
    latency += ns() - entered;
    assert(ev->t_ns >= created && ev->t_ns <= entered);
    hotkeys++;
    repeats += ev->b;
}

void hm_post_coalesced(const hm_event *ev) { hm_post(ev); }

enum { MARK = 0x48595453, ALL = 15 };
static const CGEventFlags flags = kCGEventFlagMaskShift | kCGEventFlagMaskControl |
    kCGEventFlagMaskAlternate | kCGEventFlagMaskCommand;

static CGEventRef observe(CGEventTapProxy proxy, CGEventType type, CGEventRef e, void *info) {
    (void)proxy;
    (void)type;
    (void)info;
    if (!e || CGEventGetIntegerValueField(e, kCGEventSourceUserData) != MARK) return e;
    if (CGEventGetIntegerValueField(e, kCGKeyboardEventKeycode) == kVK_F13) leaked++;
    else passed++;
    return NULL; // Test events stop here, before reaching the user's apps.
}

static void key(CGKeyCode code, bool down, bool repeat) {
    CGEventRef e = CGEventCreateKeyboardEvent(NULL, code, down);
    assert(e);
    CGEventSetFlags(e, flags | kCGEventFlagMaskSecondaryFn | kCGEventFlagMaskAlphaShift);
    CGEventSetIntegerValueField(e, kCGKeyboardEventAutorepeat, repeat);
    CGEventSetIntegerValueField(e, kCGEventSourceUserData, MARK);
    CGEventPost(kCGSessionEventTap, e);
    CFRelease(e);
}

static void test_keys(void) {
    assert(!hm_input_start());
    CFMachPortRef tap = CGEventTapCreate(kCGAnnotatedSessionEventTap, kCGTailAppendEventTap,
        kCGEventTapOptionDefault, CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp),
        observe, NULL);
    assert(tap);
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(NULL, tap, 0);
    CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
    assert(!hm_hotkey_register(41, ALL, kVK_F13));
    assert(hm_hotkey_register(42, ALL + 1, kVK_F13) == -1);
    created = ns();
    key(kVK_F13, true, false);
    for (int i = 0; i < 19; i++) key(kVK_F13, true, true);
    key(kVK_F13, false, false);
    key(kVK_F16, true, false);
    key(kVK_F16, false, false);
    pump(.15);
    assert(hotkeys == 20 && repeats == 19 && !leaked && passed == 2);
    // Install a binding after this key's original down reached the app.
    key(kVK_F16, true, false);
    pump(.03);
    assert(!hm_hotkey_register(42, ALL, kVK_F16));
    key(kVK_F16, true, true);
    key(kVK_F16, false, false);
    pump(.03);
    CFMachPortInvalidate(tap);
    CFRelease(source);
    CFRelease(tap);
    hm_input_stop();
    printf("F13 posted %u (repeat %u), leaked %u, F16 passed %u, tap to post mean %llu ns\n",
        hotkeys, repeats, leaked, passed, latency / (hotkeys ? hotkeys : 1));
    assert(hotkeys == 20 && repeats == 19 && !leaked && passed == 5);
}

int main(void) {
    needs_display();
    needs_permission();
    test_keys();
    return 0;
}

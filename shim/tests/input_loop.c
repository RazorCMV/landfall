// Needs: nothing.
// clang -O2 -Wall -Wextra -Werror shim/tests/input_loop.c shim/hm_stubs.c -framework CoreGraphics -framework CoreFoundation -o build/input_loop
// Exercise the input loop without installing a tap or posting events to the desktop.
#include "../hm_input.c"
#include <assert.h>
#include <stdio.h>

static unsigned received, presses;

void hm_post(const hm_event *ev) {
    if (ev->kind == HM_EV_MOUSE_DOWN) {
        presses++;
        return;
    }
    if (ev->kind == HM_EV_MOUSE_UP) return;
    assert(!pthread_main_np());
    assert(ev->kind == HM_EV_HOTKEY && ev->a == 42);
    received++;
}

static void burst(void *ctx) {
    CGEventRef event = CGEventCreateKeyboardEvent(NULL, 13, true);
    assert(event);
    CGEventSetFlags(event, kCGEventFlagMaskAlternate);
    for (int i = 0; i < 100; i++) {
        assert(!on_input(NULL, kCGEventKeyDown, event, &input_tap));
        assert(!on_input(NULL, kCGEventKeyUp, event, &input_tap));
    }
    CFRelease(event);
    dispatch_semaphore_signal(ctx);
}

static bool swallows(bool right, CGEventFlags flags) {
    CGEventType down = right ? kCGEventRightMouseDown : kCGEventLeftMouseDown;
    CGEventType up = right ? kCGEventRightMouseUp : kCGEventLeftMouseUp;
    CGEventRef event = CGEventCreateMouseEvent(NULL, down, CGPointZero, right);
    CGEventSetFlags(event, flags);
    unsigned before = presses;
    bool taken = !button_event(down, event);
    assert(taken == (presses == before + 1));
    // The modifier may go up first. The release belongs to the press.
    CGEventSetFlags(event, 0);
    assert(!button_event(up, event) == taken);
    CFRelease(event);
    return taken;
}

static void buttons(void) {
    enum { ALT = kCGEventFlagMaskAlternate, SHIFT = kCGEventFlagMaskShift };
    hm_mouse_binds(1u << HM_MOD_ALT | 1u << (HM_MOD_ALT | HM_MOD_SHIFT), 1u << HM_MOD_SHIFT);
    assert(swallows(false, ALT) && swallows(false, ALT | SHIFT) && swallows(true, SHIFT));
    // A combination that only the other button has reaches the app.
    assert(!swallows(true, ALT) && !swallows(false, SHIFT) && !swallows(false, 0) && !swallows(true, 0));
    hm_mouse_binds(0, 0);
    assert(!swallows(false, ALT) && !swallows(true, SHIFT));
}

static unsigned warmed;
void hm_clock_warm(void) { warmed++; }

static bool warms(CGEventFlags flags) {
    CGEventRef event = CGEventCreateKeyboardEvent(NULL, 58, true);
    CGEventSetFlags(event, flags);
    unsigned before = warmed;
    // The app needs its modifier keys, whatever landfall does with them.
    assert(on_input(NULL, kCGEventFlagsChanged, event, &input_tap) == event);
    CFRelease(event);
    return warmed > before;
}

// Only modifiers that some bind has announce a motion. Typing a capital letter does not.
static void modifiers_first(void) {
    enum { ALT = kCGEventFlagMaskAlternate, SHIFT = kCGEventFlagMaskShift };
    assert(!hm_hotkey_register(1, HM_MOD_ALT, 4) && !hm_hotkey_register(2, 0, 105));
    hm_mouse_binds(1u << (HM_MOD_ALT | HM_MOD_SHIFT), 0);
    assert(warms(ALT) && warms(ALT | SHIFT) && !warms(SHIFT) && !warms(0));
    hm_hotkey_clear();
    hm_mouse_binds(0, 0);
    assert(!warms(ALT) && !warms(ALT | SHIFT));
}

int main(void) {
    buttons();
    modifiers_first();
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    for (unsigned round = 1; round <= 20; round++) {
        assert(start_input_loop());
        assert(!hm_hotkey_register(42, HM_MOD_ALT, 13));
        CFRunLoopSourceContext ctx = {.info = done, .perform = burst};
        CFRunLoopSourceRef source = CFRunLoopSourceCreate(NULL, 0, &ctx);
        CFRunLoopAddSource(input_loop, source, kCFRunLoopDefaultMode);
        CFRunLoopSourceSignal(source);
        CFRunLoopWakeUp(input_loop);
        // The main run loop stays blocked until the worker has received every key.
        assert(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)));
        CFRunLoopSourceInvalidate(source);
        CFRelease(source);
        hm_input_stop();
        assert(received == round * 100);
    }
    dispatch_release(done);
    printf("%u hotkeys delivered with the main loop blocked\n", received);
}

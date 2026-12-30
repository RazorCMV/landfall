// Needs: nothing.
// clang -O2 -Wall -Wextra -Werror -Ishim shim/tests/event_burst.c shim/hm_{core,stubs}.c -framework Cocoa -framework ApplicationServices -framework CoreVideo -o build/event_burst
// Only synthetic queue entries and a local run loop source. No event taps.
#include "hm_internal.h"
#include <CoreFoundation/CoreFoundation.h>
#include <assert.h>
#include <stdio.h>
#include <unistd.h>

static unsigned serviced;

static void draw(void *unused) {
    (void)unused;
    serviced++;
}

int main(void) {
    CFRunLoopSourceContext ctx = {.perform = draw};
    CFRunLoopSourceRef source = CFRunLoopSourceCreate(NULL, 0, &ctx);
    CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopDefaultMode);
    hm_event e;
    assert(!hm_next_event(&e, 0));
    for (unsigned i = 0; i < 1024; i++)
        hm_post(&(hm_event){.kind = HM_EV_HOTKEY, .a = i});
    for (unsigned i = 0; i < 1024; i++) {
        if (i % 128 == 0) {
            CFRunLoopSourceSignal(source);
            usleep(4000);
        }
        assert(hm_next_event(&e, 0) && e.kind == HM_EV_HOTKEY && e.a == i);
        if (i % 128 == 127) assert(serviced == i / 128 + 1);
    }
    assert(!hm_next_event(&e, 0));
    CFRunLoopSourceInvalidate(source);
    CFRelease(source);
    printf("%u redraw callbacks during 1024 queued hotkeys, FIFO preserved\n", serviced);
}

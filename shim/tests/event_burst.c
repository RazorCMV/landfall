// Needs: nothing.
// clang -O2 -Wall -Wextra -Werror -Ishim shim/tests/event_burst.c shim/hm_{core,stubs}.c -framework Cocoa -framework ApplicationServices -framework CoreVideo -o build/event_burst
// Only synthetic queue entries and a local run loop source. No event taps.
#include "hm_internal.h"
#include <CoreFoundation/CoreFoundation.h>
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

static CFRunLoopSourceRef source;
static atomic_bool held;

// The window server can hold AppKit for this long.
static void draw(void *unused) {
    (void)unused;
    held = true;
    usleep(400000);
    held = false;
}

static void *keys(void *unused) {
    (void)unused;
    for (unsigned i = 0; i < 100; i++) {
        usleep(2000);
        hm_post(&(hm_event){.kind = HM_EV_HOTKEY, .a = i, .t_ns = hm_now_ns()});
    }
    return NULL;
}

static void on_main(void *seen) { *(bool *)seen = pthread_main_np(); }

static void *event_loop(void *unused) {
    (void)unused;
    assert(!pthread_main_np());
    hm_event e;
    assert(!hm_next_event(&e, 0));
    for (unsigned i = 0; i < 1024; i++) hm_post(&(hm_event){.kind = HM_EV_HOTKEY, .a = i});
    for (unsigned i = 0; i < 1024; i++)
        assert(hm_next_event(&e, 0) && e.kind == HM_EV_HOTKEY && e.a == i);
    uint64_t start = hm_now_ns();
    assert(!hm_next_event(&e, 30));
    double waited = (hm_now_ns() - start) / 1e6;
    assert(waited >= 29 && waited < 200);

    CFRunLoopSourceSignal(source);
    CFRunLoopWakeUp(CFRunLoopGetMain());
    while (!held) usleep(100);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, keys, NULL));
    uint64_t worst = 0;
    for (unsigned i = 0; i < 100; i++) {
        assert(hm_next_event(&e, 1000) && e.a == i);
        uint64_t late = hm_now_ns() - e.t_ns;
        if (late > worst) worst = late;
    }
    pthread_join(thread, NULL);
    assert(held);
    printf("100 keys while the main thread was held: %.2f ms at most\n", worst / 1e6);
    assert(worst < 50000000);

    bool main_thread = false;
    hm_on_main(on_main, &main_thread);
    assert(main_thread);
    hm_main_stop();
    return NULL;
}

int main(void) {
    CFRunLoopSourceContext ctx = {.perform = draw};
    source = CFRunLoopSourceCreate(NULL, 0, &ctx);
    CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopDefaultMode);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, event_loop, NULL));
    hm_main_run();
    pthread_join(thread, NULL);
    CFRunLoopSourceInvalidate(source);
    CFRelease(source);
}

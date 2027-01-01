// Needs: nothing.
// clang -O2 -Wall -Wextra -Werror -Ishim shim/tests/event_burst.c shim/hm_{core,stubs}.c -framework Cocoa -framework ApplicationServices -framework CoreVideo -o build/event_burst
// Only synthetic queue entries and a local run loop source. No event taps.
#include "hm_internal.h"
#include <CoreFoundation/CoreFoundation.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

static CFRunLoopSourceRef source;
static dispatch_semaphore_t held, release;

// The window server can hold AppKit for as long as it likes. Here it is until all keys arrived.
static void draw(void *unused) {
    (void)unused;
    dispatch_semaphore_signal(held);
    dispatch_semaphore_wait(release, DISPATCH_TIME_FOREVER);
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
    // Only the newest place of a swipe counts, but the next swipe is another one.
    for (int i = 1; i < 3; i++) hm_post_coalesced(&(hm_event){.kind = HM_EV_SWIPE, .x = i});
    hm_post(&(hm_event){.kind = HM_EV_SWIPE_END});
    hm_post_coalesced(&(hm_event){.kind = HM_EV_SWIPE, .x = 3});
    assert(hm_next_event(&e, 0) && e.kind == HM_EV_SWIPE && e.x == 2);
    assert(hm_next_event(&e, 0) && e.kind == HM_EV_SWIPE_END);
    assert(hm_next_event(&e, 0) && e.kind == HM_EV_SWIPE && e.x == 3);
    uint64_t start = hm_now_ns();
    assert(!hm_next_event(&e, 30));
    assert(hm_now_ns() - start >= 29000000);

    CFRunLoopSourceSignal(source);
    CFRunLoopWakeUp(CFRunLoopGetMain());
    dispatch_semaphore_wait(held, DISPATCH_TIME_FOREVER);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, keys, NULL));
    uint64_t worst = 0;
    for (unsigned i = 0; i < 100; i++) {
        // An event loop that needs the main thread gets nothing and runs into the timeout.
        assert(hm_next_event(&e, 10000) && e.a == i);
        uint64_t late = hm_now_ns() - e.t_ns;
        if (late > worst) worst = late;
    }
    pthread_join(thread, NULL);
    dispatch_semaphore_signal(release);
    printf("100 keys while the main thread was held: %.2f ms at most\n", worst / 1e6);

    bool main_thread = false;
    hm_on_main(on_main, &main_thread);
    assert(main_thread);
    hm_main_stop();
    return NULL;
}

int main(void) {
    // An event loop that waits for the main thread would hang here.
    alarm(60);
    held = dispatch_semaphore_create(0);
    release = dispatch_semaphore_create(0);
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

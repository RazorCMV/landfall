// clang -O2 -Wall -Wextra -Werror -Ishim shim/tests/displays.c shim/hm_{core,window,stubs}.c -framework Cocoa -framework ApplicationServices -framework CoreVideo -o build/displays
// A display change is announced, not made: the desktop stays as it is.
#include "hm_internal.h"
#include <ApplicationServices/ApplicationServices.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern CFStringRef NSApplicationDidChangeScreenParametersNotification;

static void require(bool ok, const char *message) {
    if (ok) return;
    fprintf(stderr, "Failed: %s\n", message);
    exit(1);
}

int main(void) {
    require(!hm_window_start(), "start");
    hm_monitor m[16];
    uint64_t n = hm_monitors(m, 16);
    require(n > 0 && m[0].is_main, "the main display comes first");
    for (uint64_t i = 0; i < n; i++) {
        CGRect r = CGDisplayBounds(m[i].id);
        require(m[i].x == r.origin.x && m[i].y == r.origin.y && m[i].w == r.size.width && m[i].h == r.size.height, "bounds");
        require(m[i].vw > 0 && m[i].vh > 0 && m[i].vw <= m[i].w && m[i].vh <= m[i].h && m[i].scale > 0, "usable area");
        require(m[i].key, "key");
        for (uint64_t j = 0; j < i; j++) require(m[i].key != m[j].key, "keys differ");
    }

    // A burst counts as one change. Two more checks follow, and the frame clock keeps running.
    hm_frame_clock(1);
    uint64_t start = hm_now_ns(), at[8] = {0};
    int checks = 0, frames = 0, late = 0;
    for (int i = 0; i < 5; i++)
        CFNotificationCenterPostNotification(CFNotificationCenterGetLocalCenter(),
            NSApplicationDidChangeScreenParametersNotification, NULL, NULL, true);
    hm_event e;
    while (hm_now_ns() - start < 3500000000ull) {
        if (!hm_next_event(&e, 50)) continue;
        if (e.kind == HM_EV_FRAME) {
            frames++;
            late += checks > 0;
        }
        if (e.kind == HM_EV_MONITORS_CHANGED && checks < 8) at[checks++] = (hm_now_ns() - start) / 1000000;
    }
    hm_frame_clock(0);
    printf("checks at %llu, %llu, %llu ms, %d frames, %d after the change\n", at[0], at[1], at[2], frames, late);
    require(checks == 3, "three checks");
    require(late > 100, "the frame clock survives");
    hm_window_stop();
    puts("OK");
    return 0;
}

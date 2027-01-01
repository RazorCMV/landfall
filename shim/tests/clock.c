// Needs: a display session.
// clang -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations shim/tests/clock.c shim/hm_stubs.c -framework Cocoa -framework ApplicationServices -framework CoreVideo -o build/clock
// The frame clock: even steps on the display, and a first tick without a pause. Moves nothing.
#include "../hm_core.c"
#include "needs.h"
#include <assert.h>

static double ms(uint64_t ns) { return ns / 1e6; }
static uint64_t apart(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

static hm_event frame(void) {
    hm_event e;
    assert(hm_next_event(&e, 1000) && e.kind == HM_EV_FRAME);
    return e;
}

// How long the first tick of a motion takes, at any moment between two refreshes.
static uint64_t slowest_start(unsigned pause_ms) {
    uint64_t worst = 0;
    for (int i = 0; i < 20; i++) {
        usleep(pause_ms * 1000 + arc4random_uniform(17000));
        uint64_t start = hm_now_ns();
        hm_frame_clock(1);
        frame();
        uint64_t took = hm_now_ns() - start;
        hm_frame_clock(0);
        if (took > worst) worst = took;
    }
    return worst;
}

int main(void) {
    needs_display();
    assert(hm_frame_time() > hm_now_ns());
    hm_clock_displays_changed();
    assert(display && !running);

    hm_frame_clock(1);
    uint64_t last = frame().t_ns, came = hm_now_ns(), uneven = 0, early = UINT64_MAX, late = 0;
    unsigned between = 0;
    uint64_t period = last_tick.period;
    assert(period > NSEC_PER_SEC / 250 && period < NSEC_PER_SEC / 20);
    for (int i = 0; i < 120; i++) {
        // Whatever comes between two ticks is for the display time of the last one.
        usleep(arc4random_uniform((unsigned)(period / 1000 - 4000)));
        uint64_t shown = hm_frame_time();
        if (hm_now_ns() - came < period - 2 * NSEC_PER_MSEC) {
            assert(shown == last);
            between++;
        }
        hm_event e = frame();
        came = hm_now_ns();
        uint64_t step = apart(e.t_ns - last, period);
        // A busy Mac can skip a refresh. The time on the display is then a whole number of them.
        step %= period;
        if (period - step < step) step = period - step;
        if (step > uneven) uneven = step;
        if (e.t_ns - came < early) early = e.t_ns - came;
        if (e.t_ns - came > late) late = e.t_ns - came;
        last = e.t_ns;
    }
    printf("steps on the display differ by %.3f ms, ticks arrive %.2f to %.2f ms ahead\n",
           ms(uneven), ms(early), ms(late));
    assert(uneven < 50000 && between > 60);

    // Off: no frames, but the link runs on, so the next motion does not wait for it.
    hm_frame_clock(0);
    hm_event none;
    assert(!hm_next_event(&none, 50) && running);
    uint64_t warm = slowest_start(30);
    printf("first tick after %.1f ms at most, a refresh takes %.1f ms\n", ms(warm), ms(period));
    assert(warm < period + 3 * NSEC_PER_MSEC);

    // At rest nothing runs. A key with the modifiers of a bind wakes the link again.
    usleep(WARM_NS / 1000 + 200000);
    assert(!running);
    hm_clock_warm();
    usleep(100000);
    assert(running && !hm_next_event(&none, 0));
    discard_clock(display);
}

// Needs: nothing.
// clang -O2 -Wall -Wextra -Werror shim/tests/swipe.c shim/hm_stubs.c -framework ApplicationServices -framework IOKit -o build/swipe
// Feeds frames of fingers to the swipe code. No trackpad and no event tap.
#include "../hm_swipe.c"
#include <assert.h>
#include <stdio.h>

static hm_event last;
static unsigned moves, ends;
static uint32_t mods;

void hm_post(const hm_event *ev) {
    assert(ev->kind == HM_EV_SWIPE_END);
    ends++;
    last = *ev;
}

void hm_post_coalesced(const hm_event *ev) {
    assert(ev->kind == HM_EV_SWIPE);
    moves++;
    last = *ev;
}

uint32_t hm_input_mods(void) { return mods; }

enum { PAD = 1, WIDTH = 120, HEIGHT = 75 };
static mt_finger down[MAX_FINGERS];
static int count;
static double clock_s;

static void frame(void) {
    clock_s += .008;
    on_frame((void *)PAD, down, count, clock_s, 0);
}

static void land(int id, double x, double y) {
    down[count++] = (mt_finger){.id = id, .state = MT_TOUCHES, .x = x / WIDTH, .y = y / HEIGHT};
}

static void move(int from, int to, double x, double y) {
    for (int i = from; i < to; i++) {
        down[i].x += x / WIDTH;
        down[i].y += y / HEIGHT;
    }
    frame();
}

static void lift(int n) {
    count -= n;
    memmove(down, down + n, count * sizeof *down);
    frame();
}

static void fingers(int n) {
    lift(count);
    moves = ends = 0;
    for (int i = 0; i < n; i++) land(i + 1, 20 + 15 * i, 30);
    frame();
}

static bool passes(CGEventType type, int motion, int phase) {
    CGEventRef e = CGEventCreate(NULL);
    assert(e);
    // An event keeps only the fields of its type.
    CGEventSetType(e, type);
    if (type == DOCK_CONTROL) {
        CGEventSetIntegerValueField(e, FIELD_HID_TYPE, DOCK_SWIPE);
        CGEventSetIntegerValueField(e, FIELD_MOTION, motion);
        CGEventSetIntegerValueField(e, FIELD_PHASE, phase);
    } else if (type == kCGEventScrollWheel) {
        CGEventSetIntegerValueField(e, kCGScrollWheelEventScrollPhase, phase);
    }
    bool passed = on_gesture(NULL, type, e, &dock_tap) != NULL;
    CFRelease(e);
    return passed;
}

static bool dock(int motion, int phase) { return passes(DOCK_CONTROL, motion, phase); }

static bool near(double a, double b) { return fabs(a - b) < .01; }

static void three_fingers_move_the_strip(void) {
    fingers(3);
    move(0, 3, 2, .2);
    assert(!moves);
    move(0, 3, 2, .2);
    move(0, 3, 0, 0);
    assert(moves == 1 && last.a == 3 && near(last.x, 0));
    move(0, 3, 10, 1);
    assert(near(last.x, 10 * content_sign) && last.t_ns > 0);
    move(0, 3, -25, 0);
    assert(near(last.x, -15 * content_sign) && !ends);
    lift(1);
    assert(ends == 1 && !last.a);
    move(0, 2, 20, 0);
    assert(moves == 3 && ends == 1);
}

static void other_touches_stay_with_macos(void) {
    for (int n = 1; n <= 5; n++) {
        if (n == 3) continue;
        fingers(n);
        for (int i = 0; i < 9; i++) move(0, n, 3, 0);
        assert(!moves && !ends);
    }
    fingers(3);
    for (int i = 0; i < 9; i++) move(0, 3, 1, 3);
    // It went up first, so it stays Mission Control.
    for (int i = 0; i < 9; i++) move(0, 3, 9, 0);
    assert(!moves);
    // A pinch.
    fingers(3);
    for (int i = 0; i < 9; i++) {
        move(0, 1, 2, 0);
        move(1, 3, -2, 0);
    }
    assert(!moves);
    mods = HM_MOD_ALT;
    fingers(3);
    for (int i = 0; i < 9; i++) move(0, 3, 3, 0);
    assert(!moves);
    mods = 0;
}

// Recorded from a hand: where three fingers were every 8 ms. One is far ahead of the others, or
// the first steps go up.
static void fingers_do_not_start_together(void) {
    static const double one_ahead[][6] = {
        {10.5, 44.9, 0, 33.4, 33.7, 47.1}, {12.3, 45.9, 0, 33.5, 34.1, 46.9}, {14.2, 46.4, .3, 34, 35.6, 47.1},
        {15.6, 46.6, 1, 34.6, 37.9, 47.2}, {16.9, 46.8, 2.8, 34.8, 39.5, 47.1}, {18.4, 46.9, 4.6, 34.9, 41.1, 47.1},
        {20, 47, 6.3, 35, 42.8, 47}, {21.6, 47.1, 8, 35.1, 44.5, 46.9}};
    static const double up_first[][6] = {
        {34.5, 36.9, 46.4, 47.9, 69.5, 49.5}, {35.5, 38.1, 47.2, 48.3, 69.8, 49.6}, {36.9, 39.1, 49.4, 49.3, 71, 49.8},
        {37.9, 39.6, 50.6, 49.6, 72.1, 50}, {39, 40.1, 51.8, 50, 73.4, 50.1}, {40.3, 40.5, 53, 50.2, 74.8, 50.2},
        {41.6, 41, 54.4, 50.6, 76.3, 50.3}, {43.2, 41.4, 55.9, 50.9, 78, 50.4}};
    const double (*hands[])[6] = {one_ahead, up_first};
    for (int h = 0; h < 2; h++) {
        for (int named = 0; named < 2; named++) {
            lift(count);
            moves = ends = 0;
            for (int i = 0; i < 3; i++) land(i + 1, hands[h][0][2 * i], hands[h][0][2 * i + 1]);
            frame();
            for (int t = 1; t < 8; t++) {
                for (int i = 0; i < 3; i++) {
                    down[i].x = hands[h][t][2 * i] / WIDTH;
                    down[i].y = hands[h][t][2 * i + 1] / HEIGHT;
                }
                frame();
                // The Dock hears of it in the fifth or sixth frame, if macOS has a use for it.
                if (named && t == 5) assert(!dock(SIDEWAYS, BEGAN));
            }
            assert(moves && last.a == 3 && !ends);
            lift(3);
            if (named) assert(!dock(SIDEWAYS, ENDED));
        }
    }
}

static void a_palm_does_not_count(void) {
    fingers(4);
    for (int i = 0; i < 9; i++) move(1, 4, 3, 0);
    assert(moves && last.a == 3 && !ends);
}

static void the_last_three_of_four_fingers_do_nothing(void) {
    fingers(4);
    move(0, 4, 5, 0);
    lift(1);
    for (int i = 0; i < 9; i++) move(0, 3, 3, 0);
    assert(!moves);
}

static void a_late_fourth_finger_takes_it_back(void) {
    fingers(3);
    move(0, 3, 4, 0);
    move(0, 3, 1, 0);
    assert(moves == 1);
    land(9, 90, 30);
    frame();
    assert(ends == 1 && last.a == 1);
    for (int i = 0; i < 9; i++) move(0, 4, 3, 0);
    assert(moves == 1 && ends == 1);
    // Much later it is only a palm.
    fingers(3);
    for (int i = 0; i < 9; i++) move(0, 3, 3, 0);
    land(9, 90, 30);
    frame();
    assert(!ends);
}

static void the_dock_gets_every_other_swipe(void) {
    enum { UP = 2, CHANGED = 2 };
    // macOS names the direction before the fingers have gone far.
    fingers(3);
    move(0, 3, .4, 0);
    assert(!dock(SIDEWAYS, BEGAN) && !dock(SIDEWAYS, CHANGED));
    move(0, 3, 10, 0);
    assert(moves == 1 && near(last.x, 10 * content_sign));
    lift(3);
    assert(ends == 1 && !dock(SIDEWAYS, ENDED));

    fingers(3);
    move(0, 3, 0, .4);
    assert(dock(UP, BEGAN) && dock(UP, CHANGED));
    move(0, 3, 9, 0);
    assert(!moves && dock(UP, ENDED));

    fingers(4);
    move(0, 4, .4, 0);
    assert(dock(SIDEWAYS, BEGAN) && dock(SIDEWAYS, ENDED));
    // A gesture that another program sends has no fingers.
    lift(4);
    assert(dock(SIDEWAYS, BEGAN) && dock(SIDEWAYS, ENDED));

    hm_swipe_binds(0, 0, 0);
    fingers(3);
    move(0, 3, .4, 0);
    assert(dock(SIDEWAYS, BEGAN) && dock(SIDEWAYS, ENDED));
    hm_swipe_binds(1, 0, 0);
}

static void apps_do_not_scroll_along(void) {
    fingers(3);
    assert(passes(kCGEventScrollWheel, 0, 0) && passes(GESTURE, 0, 0));
    move(0, 3, 4, 0);
    assert(!passes(kCGEventScrollWheel, 0, 0) && !passes(GESTURE, 0, 0));
    assert(passes(kCGEventScrollWheel, 0, kCGScrollPhaseEnded));
    lift(1);
    assert(!passes(kCGEventScrollWheel, 0, 0));
    lift(2);
    assert(passes(kCGEventScrollWheel, 0, 0) && passes(GESTURE, 0, 0));
}

int main(void) {
    pads[0] = (pad){.device = (void *)PAD, .width = WIDTH, .height = HEIGHT};
    started = true; // No trackpad of this Mac takes part.
    combos[0] = 1;  // Three fingers without a modifier.
    three_fingers_move_the_strip();
    other_touches_stay_with_macos();
    fingers_do_not_start_together();
    a_palm_does_not_count();
    the_last_three_of_four_fingers_do_nothing();
    a_late_fourth_finger_takes_it_back();
    the_dock_gets_every_other_swipe();
    apps_do_not_scroll_along();
    printf("swipes told apart\n");
}

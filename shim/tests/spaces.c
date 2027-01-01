// Needs: nothing.
// clang -Ishim shim/tests/spaces.c shim/hm_{core,stubs}.c -framework Cocoa -framework ApplicationServices -framework CoreVideo -framework Carbon -lobjc -o build/spaces
// Which windows are on a macOS Space that no display shows.
#include "../hm_window.c"
#include <assert.h>

static CFArrayRef list(size_t n, const int64_t *ids) {
    CFMutableArrayRef out = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    for (size_t i = 0; i < n; i++) {
        CFNumberRef id = CFNumberCreate(NULL, kCFNumberSInt64Type, &ids[i]);
        CFArrayAppendValue(out, id);
        CFRelease(id);
    }
    return out;
}

int main(void) {
    Shown two = {.ids = {1, 40}, .count = 2}, none = {0};
    assert(none_shown(list(1, (int64_t[]){7}), &two));
    assert(!none_shown(list(1, (int64_t[]){40}), &two));
    // A window that joins all Spaces.
    assert(!none_shown(list(3, (int64_t[]){7, 1, 9}), &two));
    // An inactive tab can be on no Space at all. It is not away.
    assert(!none_shown(list(0, NULL), &two));
    assert(!none_shown(NULL, &two));
    // Without the window server calls nothing is away.
    assert(!none_shown(list(1, (int64_t[]){7}), &none));

    // Around native fullscreen a window is missing for a moment. It is not closed.
    Window w = {.fullscreen_at = 5};
    assert(in_transition(&w, 6) && !in_transition(&w, 5 + TRANSITION_NS));
    assert(!in_transition(&(Window){0}, 6));

    Shown same = two, other = {.ids = {1, 41}, .count = 2};
    assert(same_shown(&two, &same) && !same_shown(&two, &other) && !same_shown(&two, &none));
}

// Needs: nothing.
// Read-only. Pass window IDs in decimal or hexadecimal to inspect native radii too.
// clang -O2 -Ishim shim/tests/corners.c shim/hm_{core,stubs}.c -framework Cocoa -framework ApplicationServices -framework CoreVideo -framework Carbon -lobjc -o build/corners
#include "../hm_window.c"
#include <assert.h>
#include <stdio.h>

int main(int argc, char **argv) {
    assert(read_radius(kCGNullWindowID) < 0);
    assert(drawn_radius(0, true) == QUICK_LOOK_RADIUS);
    assert(drawn_radius(0, false) == 0);
    assert(drawn_radius(16, true) == 16 && drawn_radius(-1, true) == -1);
    for (int i = 1; i < argc; i++) {
        uint32_t wid = (uint32_t)strtoul(argv[i], NULL, 0);
        double radius = read_radius(wid);
        printf("Window %x: %.2f pt\n", wid, radius);
        assert(radius >= 0 && isfinite(radius));
    }
}

// Needs: nothing.
// clang -Ishim shim/tests/sticky.c shim/hm_{core,stubs}.c -framework Cocoa -framework ApplicationServices -framework CoreVideo -framework Carbon -lobjc -o build/sticky
#include "../hm_window.c"
#include <assert.h>

int main(void) {
    CGRect display = CGRectMake(0, 0, 1920, 1080);
    // It ends 14 points above the edge, so the way there leads out of the strip first.
    assert(sticky_detour((hm_frame){.x = 14, .y = 44, .w = 938, .h = 1022}, display) == 1011);
    assert(sticky_detour((hm_frame){.y = 30, .h = 1050}, display) == 1025);
    // 24 points above the edge macOS obeys. Below the edge there is nothing to reach.
    assert(!sticky_detour((hm_frame){.y = 30, .h = 1026}, display));
    assert(!sticky_detour((hm_frame){.y = 44, .h = 1050}, display));
    // A window this small would vanish on the way.
    assert(!sticky_detour((hm_frame){.y = 1030, .h = 40}, display));
    // A display that does not start at the top.
    assert(sticky_detour((hm_frame){.y = 1200, .h = 980}, CGRectMake(109, 1080, 1710, 1112)) == 967);
}

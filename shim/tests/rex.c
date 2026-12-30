// Needs: a display session, Accessibility permission and the app Rex.
// Read-only discovery check for an app that has a special case in hm_window.c. Rex
// (com.superlogical.rex) must run with its main window and overlay open.
// clang -Ishim shim/tests/rex.c shim/hm_{core,stubs}.c -framework Cocoa -framework ApplicationServices -framework CoreVideo -framework Carbon -lobjc -o build/rex
#include "../hm_window.c"
#include "needs.h"
#include <assert.h>

int main(int argc, char **argv) {
    needs_display();
    needs_permission();
    needs(argc == 2, "the pid of Rex, with its main window and overlay open. Usage: build/rex PID");
    App a = {.pid = atoi(argv[1]), .bundle = CFSTR("com.superlogical.rex")};
    a.ax = AXUIElementCreateApplication(a.pid);
    const void *attrs[] = {kAXPositionAttribute, kAXSizeAttribute, kAXMinimizedAttribute, CFSTR("AXFullScreen")};
    a.attributes = CFArrayCreate(NULL, attrs, 4, &kCFTypeArrayCallBacks);
    assert(!AXObserverCreate(a.pid, observe, &a.observer));
    CFArrayRef list = copy_attr(a.ax, kAXWindowsAttribute);
    assert(list);
    unsigned standard = 0, ignored = 0;
    for (CFIndex i = 0; i < CFArrayGetCount(list); i++) {
        AXUIElementRef ax = CFArrayGetValueAtIndex(list, i);
        CFTypeRef role = copy_attr(ax, kAXSubroleAttribute);
        uint32_t wid = 0, again = 0;
        assert(discover(&a, ax, &wid));
        assert(discover(&a, ax, &again) && again == wid);
        if (!wid) {
            assert(role && CFEqual(role, kAXSystemDialogSubrole));
            ignored++;
        } else if (role && CFEqual(role, kAXStandardWindowSubrole)) {
            standard++;
        }
        if (role) CFRelease(role);
    }
    printf("Rex standard %u, ignored %u\n", standard, ignored);
    assert(standard && ignored);
}

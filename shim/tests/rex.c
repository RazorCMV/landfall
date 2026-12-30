// Read-only discovery check for an app that has a special case in hm_window.c. It needs Rex
// (com.superlogical.rex) with its main window and overlay open.
// clang -Ishim shim/tests/rex.c shim/hm_{core,stubs}.c -framework Cocoa -framework ApplicationServices -framework CoreVideo -framework Carbon -lobjc -o build/rex
#include "../hm_window.c"
#include <assert.h>
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: rex PID. Rex must be running with its main window and overlay open.\n");
        return 2;
    }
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

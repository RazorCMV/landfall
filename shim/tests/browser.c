// Needs: nothing.
// clang -Ishim shim/tests/browser.c shim/hm_{core,stubs}.c -framework Cocoa -framework ApplicationServices -framework CoreVideo -framework Carbon -lobjc -o build/browser
#include "../hm_window.c"
#include <assert.h>

int main(void) {
    assert(!window_role(CFSTR("AXLink")));
    assert(!window_role(kAXTextFieldRole));
    assert(!window_role(kAXTextAreaRole));
    assert(window_role(kAXWindowRole));
    assert(window_role(kAXSheetRole));
    assert(browser_bundle(CFSTR("com.brave.Browser")));
    assert(browser_bundle(CFSTR("com.google.Chrome")));
    assert(!browser_bundle(CFSTR("com.superlogical.rex")));
    assert(browser_panel(false, kAXUnknownSubrole, 0));
    assert(browser_panel(false, kAXSystemDialogSubrole, HM_WIN_DIALOG));
    assert(!browser_panel(false, kAXStandardWindowSubrole, HM_WIN_STANDARD));
    assert(!browser_panel(false, kAXDialogSubrole, HM_WIN_DIALOG));
    assert(!browser_panel(true, NULL, HM_WIN_DIALOG));
}

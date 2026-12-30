// Says what a shim test needs when this Mac or this session does not have it.
#include <ApplicationServices/ApplicationServices.h>
#include <stdio.h>
#include <stdlib.h>

// scripts/shim-tests tells this status from a failure.
enum { NOT_RUN = 77 };

static void needs(bool there, const char *what) {
    if (there) return;
    printf("NOT RUN: this test needs %s.\n", what);
    exit(NOT_RUN);
}

static inline void needs_display(void) {
    CFDictionaryRef session = CGSessionCopyCurrentDictionary();
    needs(session != NULL, "a display session. Log in on the desktop of this Mac first");
    CFRelease(session);
}

static inline void needs_permission(void) {
    needs(AXIsProcessTrusted(), "Accessibility permission for the app that starts it, usually your terminal");
}

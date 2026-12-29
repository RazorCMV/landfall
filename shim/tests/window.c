// Run from the repo root. Link only the window shim and the other modules' stubs.
// clang -O2 -Ishim -framework Cocoa -framework ApplicationServices -framework CoreVideo -framework Carbon -lobjc shim/tests/window.c shim/hm_{core,window,stubs}.c -o /tmp/hm-window-test
#include "hm_internal.h"
#include <ApplicationServices/ApplicationServices.h>
#include <objc/message.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#define send0(type, obj, name) ((type (*)(id, SEL))objc_msgSend)((id)(obj), sel_registerName(name))
#define send1(type, obj, name, argtype, arg) ((type (*)(id, SEL, argtype))objc_msgSend)((id)(obj), sel_registerName(name), arg)

extern AXError _AXUIElementGetWindow(AXUIElementRef, CGWindowID *);
static uint32_t ids[4];
static int created, echoes;

static pid_t child;
static AXUIElementRef app, windows[4];

static void cleanup(void) {
    if (child > 0) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
    }
}

static void require(int ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "FAILED: %s\n", what);
        exit(1);
    }
}

static void fixture(void) {
    send0(id, objc_getClass("NSAutoreleasePool"), "new");
    id nsapp = send0(id, objc_getClass("NSApplication"), "sharedApplication");
    send1(BOOL, nsapp, "setActivationPolicy:", long, 0);
    for (int i = 0; i < 4; i++) {
        id w = send0(id, objc_getClass("NSWindow"), "alloc");
        w = ((id (*)(id, SEL, CGRect, unsigned long, unsigned long, BOOL))objc_msgSend)(
            w, sel_registerName("initWithContentRect:styleMask:backing:defer:"),
            CGRectMake(60 + i * 170, 110, 160, 100), 15, 2, NO);
        send1(void, w, "setTitle:", CFStringRef, CFSTR("hyprmac test"));
        send1(void, w, "orderFront:", id, nil);
    }
    send0(void, nsapp, "run");
}

static void launch(char *path) {
    char *args[] = {path, "fixture", NULL};
    extern char **environ;
    require(posix_spawn(&child, path, NULL, NULL, args, environ) == 0, "spawn");
    atexit(cleanup);
    app = AXUIElementCreateApplication(child);
    AXUIElementSetMessagingTimeout(app, .1);
    for (int i = 0; i < 100; i++) {
        CFArrayRef list = NULL;
        AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, (CFTypeRef *)&list);
        if (list && CFArrayGetCount(list) == 4) {
            for (int j = 0; j < 4; j++)
                windows[j] = CFRetain(CFArrayGetValueAtIndex(list, j));
            CFRelease(list);
            return;
        }
        if (list) CFRelease(list);
        usleep(50000);
    }
    require(0, "fixture windows");
}

static CGPoint position(AXUIElementRef w) {
    AXValueRef value = NULL;
    CGPoint p = {};
    require(!AXUIElementCopyAttributeValue(w, kAXPositionAttribute, (CFTypeRef *)&value), "AXPosition");
    require(AXValueGetValue(value, kAXValueCGPointType, &p), "CGPoint");
    CFRelease(value);
    return p;
}

static void offscreen(void) {
    CGRect all = CGDisplayBounds(CGMainDisplayID());
    CGDirectDisplayID displays[32];
    uint32_t n = 0;
    CGGetActiveDisplayList(32, displays, &n);
    for (uint32_t i = 0; i < n; i++) all = CGRectUnion(all, CGDisplayBounds(displays[i]));
    printf("display bounds %.0f %.0f %.0f %.0f\n", all.origin.x, all.origin.y, all.size.width, all.size.height);
    CGPoint start = position(windows[0]);
    CGPoint tests[] = {{CGRectGetMinX(all)-400, start.y}, {CGRectGetMaxX(all)+200, start.y},
                       {start.x, CGRectGetMaxY(all)+200}, start};
    for (int i = 0; i < 4; i++) {
        AXValueRef v = AXValueCreate(kAXValueCGPointType, &tests[i]);
        AXError err = AXUIElementSetAttributeValue(windows[0], kAXPositionAttribute, v);
        CFRelease(v);
        usleep(100000);
        CGPoint p = position(windows[0]);
        printf("AX %d wanted %.0f %.0f, got %.0f %.0f\n", err, tests[i].x, tests[i].y, p.x, p.y);
    }
}

static void pump(int ms) {
    uint64_t until = hm_now_ns() + ms * 1000000ull;
    hm_event e;
    while (hm_now_ns() < until) {
        if (!hm_next_event(&e, 1)) continue;
        for (int i = 0; i < 4; i++) {
            if (e.wid != ids[i]) continue;
            if (e.kind == HM_EV_WINDOW_CREATED) created++;
            if (e.kind == HM_EV_WINDOW_MOVED || e.kind == HM_EV_WINDOW_RESIZED) echoes++;
            printf("event %d window %u %.0f %.0f %.0f %.0f\n", e.kind, e.wid, e.x, e.y, e.w, e.h);
        }
    }
}

int main(int argc, char **argv) {
    if (argc > 1) { fixture(); return 0; }
    require(AXIsProcessTrusted(), "Accessibility permission");
    launch(argv[0]);
    offscreen();
    for (int i = 0; i < 4; i++) require(!_AXUIElementGetWindow(windows[i], &ids[i]), "window id");
    require(!hm_init(), "init");
    pump(1000);
    require(created == 4, "initial discovery");
    hm_window_info info;
    require(hm_window_info_get(ids[0], &info), "cache");
    hm_frame f = {.wid = ids[0], .x = 100, .y = 150, .w = info.w + 40, .h = info.h + 30};
    hm_set_frames(&f, 1);
    pump(200);
    CGPoint after = position(windows[0]);
    require(after.x == f.x && after.y == f.y, "move");
    require(!echoes, "move echoed");
    f.x += 50;
    hm_set_frames(&f, 1);
    hm_shutdown();
    require(position(windows[0]).x == f.x, "shutdown flush");
    return 0;
}

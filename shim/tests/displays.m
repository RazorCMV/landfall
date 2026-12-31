// Needs: a display session and Accessibility permission.
// clang -O2 -Wall -Wextra -Werror -Ishim shim/tests/displays.m shim/hm_{core,window,stubs}.c -framework Cocoa -framework ApplicationServices -framework CoreVideo -o build/displays
// The desktop stays as it is. One test sends a window server notice down the path that a real
// display change takes. The other announces a change that did not happen.
#include "hm_internal.h"
#include "needs.h"
#import <Cocoa/Cocoa.h>
#include <dlfcn.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>

static pid_t child;
static int notices;

static void require(bool ok, const char *message) {
    if (ok) return;
    fprintf(stderr, "Failed: %s\n", message);
    exit(1);
}

// A window of another process that moves on SIGUSR1.
static void fixture(void) {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(80, 80, 160, 100)
        styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
    [w orderFrontRegardless];
    signal(SIGUSR1, SIG_IGN);
    dispatch_source_t move = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR1, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(move, ^{ [w setFrameOrigin:NSMakePoint(w.frame.origin.x + 5, w.frame.origin.y)]; });
    dispatch_resume(move);
    dispatch_source_t parent = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, getppid(), DISPATCH_PROC_EXIT, dispatch_get_main_queue());
    dispatch_source_set_event_handler(parent, ^{ _exit(0); });
    dispatch_resume(parent);
    [NSApp run];
}

static void cleanup(void) {
    if (child) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
    }
}

static void notice(uint32_t event, void *data, size_t size, void *context) {
    (void)event; (void)data; (void)size; (void)context;
    notices++;
}

// Notices for the main connection must arrive while the main thread only waits.
static void check_delivery(char *program) {
    extern char **environ;
    char *args[] = {program, "fixture", NULL};
    require(!posix_spawn(&child, program, NULL, NULL, args, environ), "spawn");
    atexit(cleanup);
    uint32_t wid = 0;
    for (int i = 0; i < 100 && !wid; i++) {
        hm_main_pump(.03);
        @autoreleasepool {
            NSArray *list = [(id)CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID) autorelease];
            for (NSDictionary *d in list)
                if ([d[(id)kCGWindowOwnerPID] intValue] == child) wid = [d[(id)kCGWindowNumber] unsignedIntValue];
        }
    }
    require(wid, "fixture window");
    int (*connection)(void) = dlsym(RTLD_DEFAULT, "SLSMainConnectionID");
    CGError (*on)(void *, uint32_t, void *) = dlsym(RTLD_DEFAULT, "SLSRegisterNotifyProc");
    CGError (*watch)(int, const uint32_t *, int) = dlsym(RTLD_DEFAULT, "SLSRequestNotificationsForWindows");
    require(connection && on && watch && !on(notice, 806, NULL) && !watch(connection(), &wid, 1), "subscribe");
    for (int i = 1; i <= 10; i++) {
        uint64_t start = hm_now_ns();
        kill(child, SIGUSR1);
        while (notices < i && hm_now_ns() - start < 500000000) hm_main_pump(.5);
        require(notices >= i, "a notice arrives while the loop waits");
    }
}

int main(int argc, char **argv) {
    if (argc == 2) { fixture(); return 0; }
    needs_display();
    needs_permission();
    check_delivery(argv[0]);
    require(!hm_window_start(), "start");
    hm_monitor m[16];
    uint64_t n = hm_monitors(m, 16);
    require(n > 0 && m[0].is_main, "the main display comes first");
    for (uint64_t i = 0; i < n; i++) {
        CGRect r = CGDisplayBounds(m[i].id);
        require(m[i].x == r.origin.x && m[i].y == r.origin.y && m[i].w == r.size.width && m[i].h == r.size.height, "bounds");
        require(m[i].vw > 0 && m[i].vh > 0 && m[i].vw <= m[i].w && m[i].vh <= m[i].h && m[i].scale > 0, "usable area");
        require(m[i].key, "key");
        for (uint64_t j = 0; j < i; j++) require(m[i].key != m[j].key, "keys differ");
    }

    // A burst counts as one change. Two more checks follow, and the frame clock keeps running.
    hm_clock_displays_changed();
    hm_frame_clock(1);
    uint64_t start = hm_now_ns(), at[8] = {0};
    int checks = 0, frames = 0, late = 0;
    for (int i = 0; i < 5; i++)
        CFNotificationCenterPostNotification(CFNotificationCenterGetLocalCenter(),
            (CFStringRef)NSApplicationDidChangeScreenParametersNotification, NULL, NULL, true);
    hm_event e;
    while (hm_now_ns() - start < 3500000000ull) {
        hm_main_pump(.005);
        if (!hm_next_event(&e, 0)) continue;
        if (e.kind == HM_EV_FRAME) {
            frames++;
            late += checks > 0;
        }
        if (e.kind == HM_EV_MONITORS_CHANGED && checks < 8) at[checks++] = (hm_now_ns() - start) / 1000000;
    }
    hm_frame_clock(0);
    printf("checks at %llu, %llu, %llu ms, %d frames, %d after the change\n", at[0], at[1], at[2], frames, late);
    require(checks == 3, "three checks");
    require(late > 100, "the frame clock survives");
    hm_window_stop();
    puts("OK");
    return 0;
}

// hmdrag: a real mouse drag with the left button, for windows of one test app only.
//
// Usage: hmdrag PID X0 Y0 X1 Y1 [--ms MS] [--hold MS]
//   Presses at X0,Y0, moves to X1,Y1 in MS (default 400), waits --hold MS (default 300) with the
//   button down, then releases and puts the cursor back where it was.
//        hmdrag PID X Y X Y --double 1
//   Double-clicks at X,Y instead.
// It refuses to press when the thing under X0,Y0 does not belong to PID, so a stray window of
// the user is never dragged. Exit 3 means it refused.
// Stdout: "down T", "held T", "up T" in CLOCK_UPTIME_RAW nanoseconds.
#import <AppKit/AppKit.h>

static volatile sig_atomic_t stop;

static void on_stop(int sig) { stop = 1; }

static void post_click(CGEventType type, CGPoint p, int click) {
    CGEventRef e = CGEventCreateMouseEvent(NULL, type, p, kCGMouseButtonLeft);
    // The user may be holding a modifier. The drag must stay a plain one.
    CGEventSetFlags(e, 0);
    CGEventSetIntegerValueField(e, kCGMouseEventClickState, click);
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

static void post(CGEventType type, CGPoint p) { post_click(type, p, 1); }

static void mark(const char *name) {
    printf("%s %llu\n", name, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    fflush(stdout);
}

static pid_t owner_at(CGPoint p) {
    AXUIElementRef all = AXUIElementCreateSystemWide(), hit = NULL;
    pid_t pid = 0;
    if (!AXUIElementCopyElementAtPosition(all, p.x, p.y, &hit)) {
        AXUIElementGetPid(hit, &pid);
        CFRelease(hit);
    }
    CFRelease(all);
    return pid;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 6) {
            fputs("Usage: hmdrag PID X0 Y0 X1 Y1 [--ms MS] [--hold MS]\n", stderr);
            return 2;
        }
        pid_t pid = atoi(argv[1]);
        CGPoint a = {atof(argv[2]), atof(argv[3])}, b = {atof(argv[4]), atof(argv[5])};
        int ms = 400, hold = 300, twice = 0;
        for (int i = 6; i + 1 < argc; i += 2) {
            if (!strcmp(argv[i], "--ms")) ms = atoi(argv[i + 1]);
            if (!strcmp(argv[i], "--double")) twice = atoi(argv[i + 1]);
            if (!strcmp(argv[i], "--hold")) hold = atoi(argv[i + 1]);
        }
        signal(SIGTERM, on_stop);
        signal(SIGINT, on_stop);
        CGEventRef now = CGEventCreate(NULL);
        CGPoint home = CGEventGetLocation(now);
        CFRelease(now);
        post(kCGEventMouseMoved, a);
        usleep(60000);
        pid_t found = owner_at(a);
        if (found != pid) {
            fprintf(stderr, "The window at %g,%g belongs to pid %d, not %d. Nothing was dragged.\n", a.x, a.y, found, pid);
            CGWarpMouseCursorPosition(home);
            return 3;
        }
        if (twice) {
            for (int click = 1; click <= 2; click++) {
                post_click(kCGEventLeftMouseDown, a, click);
                usleep(30000);
                post_click(kCGEventLeftMouseUp, a, click);
                usleep(60000);
            }
            CGWarpMouseCursorPosition(home);
            return 0;
        }
        mark("down");
        post(kCGEventLeftMouseDown, a);
        usleep(50000);
        int steps = ms / 8 > 0 ? ms / 8 : 1;
        CGPoint p = a;
        for (int i = 1; i <= steps && !stop; i++) {
            p = CGPointMake(a.x + (b.x - a.x) * i / steps, a.y + (b.y - a.y) * i / steps);
            post(kCGEventLeftMouseDragged, p);
            usleep(8000);
        }
        mark("held");
        for (int t = 0; t < hold && !stop; t += 10) usleep(10000);
        mark("up");
        post(kCGEventLeftMouseUp, p);
        usleep(30000);
        CGWarpMouseCursorPosition(home);
    }
    return 0;
}

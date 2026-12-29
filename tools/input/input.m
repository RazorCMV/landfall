// hminput: real keyboard and mouse input for windows of one test app only.
//
// Usage: hminput drag PID X0 Y0 X1 Y1 [--ms MS] [--hold MS] [--right 1] [--mods M] [--drop-mods 1]
//          Presses at X0,Y0, moves to X1,Y1 in MS (default 400), waits --hold MS (default 300) with
//          the button down, releases, and puts the cursor back. --mods holds modifiers meanwhile.
//          --drop-mods lets go of them halfway, with the button still down.
//        hminput double PID X Y
//          Double-clicks and puts the cursor back.
//        hminput key PID KEYCODE [--mods M] [--repeat N]
//          Presses a key and releases it. --repeat sends N auto-repeats 30 ms apart while it is held.
//        hminput move X Y      Moves the cursor there in small steps and leaves it there.
//        hminput cursor        Prints the cursor position.
// M uses the HM_MOD bits: 1 shift, 2 control, 4 option, 8 command.
//
// drag, double and key refuse to start (exit 3) unless PID owns the thing under the cursor or has
// the keyboard. Input meant for a test never reaches an app of the user.
// Stdout: "down T", "held T", "up T" in CLOCK_UPTIME_RAW nanoseconds. For key, "down T" is when the
// key entered the system. Posting it takes about 10 ms before that, which a real keyboard does not.
#import <AppKit/AppKit.h>

static volatile sig_atomic_t stop;
static CGEventFlags flags;
static CGEventSourceRef source;

static const struct {
    CGKeyCode key;
    CGEventFlags flag;
} MODS[] = {{56, kCGEventFlagMaskShift}, {59, kCGEventFlagMaskControl}, {58, kCGEventFlagMaskAlternate}, {55, kCGEventFlagMaskCommand}};

static void on_stop(int sig) { stop = 1; }

static double option(int argc, char **argv, const char *name, double fallback) {
    for (int i = 2; i + 1 < argc; i++)
        if (!strcmp(argv[i], name)) return atof(argv[i + 1]);
    return fallback;
}

static void post(CGEventRef e) {
    CGEventSetFlags(e, flags);
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

static void key(CGKeyCode code, bool down, bool repeat) {
    CGEventRef e = CGEventCreateKeyboardEvent(source, code, down);
    if (repeat) CGEventSetIntegerValueField(e, kCGKeyboardEventAutorepeat, 1);
    post(e);
}

// Modifiers go out as their own key events, as from a keyboard, so nothing sees flags without keys.
static void hold_mods(int mods, bool down) {
    for (int i = 0; i < 4; i++) {
        if (!(mods & (1 << i))) continue;
        flags = down ? flags | MODS[i].flag : flags & ~MODS[i].flag;
        key(MODS[i].key, down, false);
    }
}

static void mouse(CGEventType type, CGPoint p, CGMouseButton button, int click) {
    CGEventRef e = CGEventCreateMouseEvent(source, type, p, button);
    CGEventSetIntegerValueField(e, kCGMouseEventClickState, click);
    post(e);
}

static void mark(const char *name) {
    printf("%s %llu\n", name, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    fflush(stdout);
}

static CGPoint cursor(void) {
    CGEventRef now = CGEventCreate(NULL);
    CGPoint p = CGEventGetLocation(now);
    CFRelease(now);
    return p;
}

static CGEventRef on_key(CGEventTapProxy proxy, CGEventType type, CGEventRef e, void *arrived) {
    if (type == kCGEventKeyDown && !*(uint64_t *)arrived) *(uint64_t *)arrived = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    return e;
}

static pid_t owner_of(AXUIElementRef e) {
    pid_t pid = 0;
    if (e) {
        AXUIElementGetPid(e, &pid);
        CFRelease(e);
    }
    return pid;
}

static void require(pid_t want, pid_t found, const char *what) {
    if (found == want) return;
    fprintf(stderr, "%s belongs to pid %d, not %d. Nothing was sent.\n", what, found, want);
    exit(3);
}

static void go(CGPoint from, CGPoint to, int steps, CGEventType type, CGMouseButton button) {
    for (int i = 1; i <= steps && !stop; i++) {
        mouse(type, CGPointMake(from.x + (to.x - from.x) * i / steps, from.y + (to.y - from.y) * i / steps), button, 1);
        usleep(8000);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *what = argc > 1 ? argv[1] : "";
        signal(SIGTERM, on_stop);
        signal(SIGINT, on_stop);
        source = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
        AXUIElementRef all = AXUIElementCreateSystemWide(), hit = NULL;
        CGPoint home = cursor();
        int mods = (int)option(argc, argv, "--mods", 0);
        if (!strcmp(what, "cursor")) {
            printf("%g %g\n", home.x, home.y);
        } else if (!strcmp(what, "move") && argc >= 4) {
            go(home, CGPointMake(atof(argv[2]), atof(argv[3])), 15, kCGEventMouseMoved, 0);
        } else if (!strcmp(what, "key") && argc >= 4) {
            CGKeyCode code = (CGKeyCode)atoi(argv[3]);
            require(atoi(argv[2]), NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier, "The keyboard");
            // Head of the HID tap: nothing in the session sees the key earlier.
            uint64_t arrived = 0;
            CFMachPortRef tap = CGEventTapCreate(kCGHIDEventTap, kCGHeadInsertEventTap, kCGEventTapOptionListenOnly,
                                                 CGEventMaskBit(kCGEventKeyDown), on_key, &arrived);
            if (!tap) {
                fputs("Cannot watch the keyboard. Nothing was sent.\n", stderr);
                return 1;
            }
            CFRunLoopAddSource(CFRunLoopGetMain(), CFMachPortCreateRunLoopSource(NULL, tap, 0), kCFRunLoopDefaultMode);
            hold_mods(mods, true);
            // The four modifier events take about 20 ms to pass through the system. A person also
            // holds the modifiers well before the key.
            usleep(80000);
            key(code, true, false);
            for (int i = 0; i < 20 && !arrived; i++) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
            if (arrived) printf("down %llu\n", arrived);
            int repeats = (int)option(argc, argv, "--repeat", 0);
            for (int i = 0; i < repeats && !stop; i++) {
                usleep(30000);
                key(code, true, true);
            }
            usleep(20000);
            mark("up");
            key(code, false, false);
            hold_mods(mods, false);
        } else if ((!strcmp(what, "drag") && argc >= 7) || (!strcmp(what, "double") && argc >= 5)) {
            CGPoint a = {atof(argv[3]), atof(argv[4])};
            mouse(kCGEventMouseMoved, a, 0, 1);
            usleep(60000);
            AXUIElementCopyElementAtPosition(all, a.x, a.y, &hit);
            pid_t found = owner_of(hit);
            if (found != atoi(argv[2])) CGWarpMouseCursorPosition(home);
            require(atoi(argv[2]), found, "The window under the cursor");
            if (!strcmp(what, "double")) {
                for (int click = 1; click <= 2; click++) {
                    mouse(kCGEventLeftMouseDown, a, 0, click);
                    usleep(30000);
                    mouse(kCGEventLeftMouseUp, a, 0, click);
                    usleep(60000);
                }
            } else {
                CGPoint b = {atof(argv[5]), atof(argv[6])}, half = {(a.x + b.x) / 2, (a.y + b.y) / 2};
                bool right = option(argc, argv, "--right", 0), drop = option(argc, argv, "--drop-mods", 0);
                CGMouseButton button = right ? kCGMouseButtonRight : kCGMouseButtonLeft;
                CGEventType moved = right ? kCGEventRightMouseDragged : kCGEventLeftMouseDragged;
                int steps = (int)option(argc, argv, "--ms", 400) / 16;
                if (steps < 1) steps = 1;
                hold_mods(mods, true);
                usleep(20000);
                mark("down");
                mouse(right ? kCGEventRightMouseDown : kCGEventLeftMouseDown, a, button, 1);
                usleep(50000);
                go(a, half, steps, moved, button);
                if (drop) hold_mods(mods, false);
                go(half, b, steps, moved, button);
                mark("held");
                for (int t = (int)option(argc, argv, "--hold", 300); t > 0 && !stop; t -= 10) usleep(10000);
                mark("up");
                mouse(right ? kCGEventRightMouseUp : kCGEventLeftMouseUp, stop ? cursor() : b, button, 1);
                if (!drop) hold_mods(mods, false);
                usleep(30000);
            }
            CGWarpMouseCursorPosition(home);
        } else {
            fputs("Usage: hminput drag|double|key|move|cursor. See the top of tools/input/input.m.\n", stderr);
            return 2;
        }
    }
    return 0;
}

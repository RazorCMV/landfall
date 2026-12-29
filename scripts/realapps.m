// realapps-ax: starts and drives separate instances of real apps for scripts/realapps.py.
// Everything is addressed by pid, so an instance the user runs is never touched.
//
// Usage: realapps-ax launch APP.app [--open FILE] [ARGS...]   Prints the pid of a NEW instance.
//        realapps-ax press PID CHAR     Presses the menu item with the shortcut Command+CHAR.
//        realapps-ax frame PID WID X Y W H   Sets a window's frame, as an app does to itself.
//        realapps-ax menu PID TITLE     Presses the menu item with that title.
//        realapps-ax focus SECONDS      Prints "T PID WID" when the front app or its focused
//                                       window changes. 0 prints the current one only.
//        realapps-ax cancel PID         Presses the Cancel button of an open sheet or panel.
//        realapps-ax windows PID        Lists the app's windows as a JSON array.
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>

extern AXError _AXUIElementGetWindow(AXUIElementRef element, CGWindowID *wid);

static id attr(AXUIElementRef e, CFStringRef name) {
    CFTypeRef v = NULL;
    return AXUIElementCopyAttributeValue(e, name, &v) == kAXErrorSuccess ? CFBridgingRelease(v) : nil;
}

static int launch(int argc, char **argv) {
    NSWorkspaceOpenConfiguration *c = [NSWorkspaceOpenConfiguration configuration];
    c.createsNewApplicationInstance = YES;
    c.addsToRecentItems = NO;
    NSMutableArray *args = [NSMutableArray new], *files = [NSMutableArray new];
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--open") && i + 1 < argc) [files addObject:[NSURL fileURLWithPath:@(argv[++i])]];
        else [args addObject:@(argv[i])];
    }
    c.arguments = args;
    __block int code = -1;
    void (^done)(NSRunningApplication *, NSError *) = ^(NSRunningApplication *app, NSError *error) {
        if (app) printf("%d\n", app.processIdentifier);
        else fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
        code = app ? 0 : 1;
    };
    NSURL *url = [NSURL fileURLWithPath:@(argv[0])];
    if (files.count) [NSWorkspace.sharedWorkspace openURLs:files withApplicationAtURL:url configuration:c completionHandler:done];
    else [NSWorkspace.sharedWorkspace openApplicationAtURL:url configuration:c completionHandler:done];
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:20];
    while (code < 0 && end.timeIntervalSinceNow > 0) [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
    return code < 0 ? 1 : code;
}

static BOOL press(AXUIElementRef e, NSString *key, NSString *title, int depth) {
    if (depth > 6) return NO;
    NSNumber *mods = attr(e, kAXMenuItemCmdModifiersAttribute);
    if (title ? [attr(e, kAXTitleAttribute) isEqual:title] && mods
              : [attr(e, kAXMenuItemCmdCharAttribute) isEqual:key] && mods && !mods.intValue) {
        return AXUIElementPerformAction(e, kAXPressAction) == kAXErrorSuccess;
    }
    for (id child in (NSArray *)attr(e, kAXChildrenAttribute)) {
        if (press((__bridge AXUIElementRef)child, key, title, depth + 1)) return YES;
    }
    return NO;
}

static BOOL cancel(AXUIElementRef e, int depth) {
    if ([attr(e, kAXRoleAttribute) isEqual:@"AXButton"] && [attr(e, kAXTitleAttribute) isEqual:@"Cancel"]) {
        return AXUIElementPerformAction(e, kAXPressAction) == kAXErrorSuccess;
    }
    if (depth > 8) return NO;
    for (id child in (NSArray *)attr(e, kAXChildrenAttribute)) {
        if (cancel((__bridge AXUIElementRef)child, depth + 1)) return YES;
    }
    return NO;
}

// NSWorkspace only updates in a run loop. The window server answers at once.
static pid_t front(void) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    ProcessSerialNumber psn;
    pid_t pid = 0;
    if (!GetFrontProcess(&psn)) GetProcessPID(&psn, &pid);
    return pid;
#pragma clang diagnostic pop
}

static void focus(double seconds) {
    uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + (uint64_t)(seconds * 1e9);
    pid_t last = -1;
    CGWindowID last_wid = 0;
    do {
        @autoreleasepool {
            pid_t pid = front();
            CGWindowID wid = 0;
            AXUIElementRef app = AXUIElementCreateApplication(pid);
            AXUIElementSetMessagingTimeout(app, 0.25);
            id w = attr(app, kAXFocusedWindowAttribute);
            if (w) _AXUIElementGetWindow((__bridge AXUIElementRef)w, &wid);
            CFRelease(app);
            if (pid != last || wid != last_wid) {
                printf("%llu %d %u\n", clock_gettime_nsec_np(CLOCK_UPTIME_RAW), pid, wid);
                fflush(stdout);
            }
            last = pid;
            last_wid = wid;
        }
        if (seconds > 0) usleep(1000);
    } while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < end);
}

static void windows(AXUIElementRef app) {
    NSMutableArray *out = [NSMutableArray new];
    for (id w in (NSArray *)attr(app, kAXWindowsAttribute)) {
        AXUIElementRef e = (__bridge AXUIElementRef)w;
        CGWindowID wid = 0;
        _AXUIElementGetWindow(e, &wid);
        CGSize s = CGSizeZero;
        id v = attr(e, kAXSizeAttribute);
        if (v) AXValueGetValue((__bridge AXValueRef)v, kAXValueCGSizeType, &s);
        NSMutableArray *kids = [NSMutableArray new];
        for (id c in (NSArray *)attr(e, kAXChildrenAttribute)) [kids addObject:attr((__bridge AXUIElementRef)c, kAXRoleAttribute) ?: @""];
        [out addObject:@{
            @"wid" : @(wid),
            @"title" : attr(e, kAXTitleAttribute) ?: @"",
            @"subrole" : attr(e, kAXSubroleAttribute) ?: @"",
            @"w" : @(s.width),
            @"h" : @(s.height),
            @"sheet" : @([kids containsObject:@"AXSheet"]),
            @"tabs" : @([kids containsObject:@"AXTabGroup"]),
        }];
    }
    NSData *d = [NSJSONSerialization dataWithJSONObject:out options:NSJSONWritingSortedKeys error:nil];
    printf("%.*s\n", (int)d.length, (const char *)d.bytes);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc >= 3 && !strcmp(argv[1], "launch")) return launch(argc - 2, argv + 2);
        if (argc < 3) return 2;
        if (!strcmp(argv[1], "focus")) {
            focus(atof(argv[2]));
            return 0;
        }
        AXUIElementRef app = AXUIElementCreateApplication(atoi(argv[2]));
        AXUIElementSetMessagingTimeout(app, 3);
        BOOL menu = !strcmp(argv[1], "menu");
        if ((menu || !strcmp(argv[1], "press")) && argc == 4) {
            id bar = attr(app, kAXMenuBarAttribute), arg = @(argv[3]);
            return bar && press((__bridge AXUIElementRef)bar, menu ? nil : arg, menu ? arg : nil, 0) ? 0 : 1;
        }
        if (!strcmp(argv[1], "cancel")) {
            for (id w in (NSArray *)attr(app, kAXWindowsAttribute)) {
                if (cancel((__bridge AXUIElementRef)w, 0)) return 0;
            }
            return 1;
        }
        if (!strcmp(argv[1], "frame") && argc == 8) {
            for (id w in (NSArray *)attr(app, kAXWindowsAttribute)) {
                AXUIElementRef e = (__bridge AXUIElementRef)w;
                CGWindowID wid = 0;
                _AXUIElementGetWindow(e, &wid);
                if (wid != (CGWindowID)atoi(argv[3])) continue;
                CGPoint p = {atof(argv[4]), atof(argv[5])};
                CGSize s = {atof(argv[6]), atof(argv[7])};
                AXError a = AXUIElementSetAttributeValue(e, kAXPositionAttribute, (__bridge CFTypeRef)CFBridgingRelease(AXValueCreate(kAXValueCGPointType, &p)));
                AXError b = AXUIElementSetAttributeValue(e, kAXSizeAttribute, (__bridge CFTypeRef)CFBridgingRelease(AXValueCreate(kAXValueCGSizeType, &s)));
                return a || b ? 1 : 0;
            }
            return 1;
        }
        if (!strcmp(argv[1], "windows")) {
            windows(app);
            return 0;
        }
        return 2;
    }
}

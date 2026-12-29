// winpos: what the window server says, independent of hyprmac.
//
// Usage: winpos OWNER [--pid PID[,PID]]
//          Every normal window of that app as a JSON array, front to back.
//        winpos --serve
//          For every line "PID[,PID]" on stdin, the same array for those apps on one line.
//          Saves a caller that polls the cost of starting a process each time.
//        winpos --screens
//          Every display: full frame and usable frame, as a JSON array.
//        winpos --watch FILE OWNER [--pid PID[,PID]] [--seconds S]
//          Samples as fast as possible until S passes or SIGTERM/SIGINT. FILE gets one line per
//          change: "T_NS PREV_NS WID X Y W H". PREV_NS is the previous sample, so the change
//          happened between the two. The first sample writes every window.
//          The last line is "# samples N seconds S maxgap_ns G".
//
// Coordinates are global display points with a top-left origin. Times are CLOCK_UPTIME_RAW.
#import <AppKit/AppKit.h>

enum { MAX_WINDOWS = 256 };

typedef struct {
    CGWindowID wid;
    CGRect rect;
} Sample;

static NSString *owner;
static NSMutableSet<NSNumber *> *pids;
static volatile sig_atomic_t stop;

static void on_stop(int sig) { stop = 1; }

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static BOOL wanted(NSDictionary *w) {
    if ([w[(id)kCGWindowLayer] intValue] != 0) return NO;
    if (pids.count) return [pids containsObject:w[(id)kCGWindowOwnerPID]];
    return [w[(id)kCGWindowOwnerName] isEqual:owner];
}

static CGRect bounds_of(NSDictionary *w) {
    CGRect r = CGRectNull;
    CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)w[(id)kCGWindowBounds], &r);
    return r;
}

static NSArray<NSDictionary *> *owned_windows(void) {
    NSArray *all = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionAll | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
    NSMutableArray *out = [NSMutableArray new];
    for (NSDictionary *w in all) {
        if (wanted(w)) [out addObject:w];
    }
    return out;
}

static void print_json(id value) {
    NSData *d = [NSJSONSerialization dataWithJSONObject:value options:NSJSONWritingSortedKeys error:nil];
    fwrite(d.bytes, 1, d.length, stdout);
    putchar('\n');
}

static void set_pids(const char *text) {
    pids = [NSMutableSet new];
    for (NSString *p in [@(text) componentsSeparatedByString:@","]) [pids addObject:@(p.intValue)];
}

static void list(void) {
    NSMutableArray *out = [NSMutableArray new];
    // OptionAll is not in z-order. The on-screen list is, front to back.
    NSArray *front = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
    NSMutableDictionary *z = [NSMutableDictionary new];
    for (NSDictionary *w in front) z[w[(id)kCGWindowNumber]] = @(z.count);
    for (NSDictionary *w in owned_windows()) {
        CGRect r = bounds_of(w);
        NSNumber *wid = w[(id)kCGWindowNumber];
        [out addObject:@{
            @"wid" : wid,
            @"pid" : w[(id)kCGWindowOwnerPID],
            @"x" : @(r.origin.x),
            @"y" : @(r.origin.y),
            @"w" : @(r.size.width),
            @"h" : @(r.size.height),
            @"onscreen" : @([w[(id)kCGWindowIsOnscreen] boolValue]),
            @"z" : z[wid] ?: @(-1),
        }];
    }
    [out sortUsingDescriptors:@[ [NSSortDescriptor sortDescriptorWithKey:@"z" ascending:YES] ]];
    print_json(out);
}

static void screens(void) {
    NSMutableArray *out = [NSMutableArray new];
    // AppKit's origin is the bottom-left corner of the first screen.
    CGFloat top = NSMaxY(NSScreen.screens.firstObject.frame);
    for (NSScreen *s in NSScreen.screens) {
        NSRect f = s.frame, v = s.visibleFrame;
        [out addObject:@{
            @"x" : @(f.origin.x),
            @"y" : @(top - NSMaxY(f)),
            @"w" : @(f.size.width),
            @"h" : @(f.size.height),
            @"vx" : @(v.origin.x),
            @"vy" : @(top - NSMaxY(v)),
            @"vw" : @(v.size.width),
            @"vh" : @(v.size.height),
            @"hz" : @(s.maximumFramesPerSecond),
            @"scale" : @(s.backingScaleFactor),
        }];
    }
    print_json(out);
}

static int watch(const char *path, double seconds) {
    FILE *f = fopen(path, "w");
    if (!f) {
        perror(path);
        return 1;
    }
    setvbuf(f, NULL, _IOFBF, 1 << 20);
    static Sample last[MAX_WINDOWS];
    size_t known = 0;
    uint64_t start = now_ns(), prev = start, relist = 0, maxgap = 0, samples = 0;
    uint64_t end = seconds > 0 ? start + (uint64_t)(seconds * 1e9) : UINT64_MAX;
    CFArrayRef wids = NULL;
    while (!stop && prev < end) {
        @autoreleasepool {
            // Asking about known ids is much cheaper than listing every window on the system.
            if (prev >= relist) {
                const void *ids[MAX_WINDOWS];
                CFIndex n = 0;
                for (NSDictionary *w in owned_windows()) {
                    if (n < MAX_WINDOWS) ids[n++] = (void *)(uintptr_t)[w[(id)kCGWindowNumber] unsignedIntValue];
                }
                if (wids) CFRelease(wids);
                wids = CFArrayCreate(NULL, ids, n, NULL);
                relist = now_ns() + 250000000ull;
            }
            NSArray *info = CFBridgingRelease(CGWindowListCreateDescriptionFromArray(wids));
            uint64_t t = now_ns();
            for (NSDictionary *w in info) {
                CGWindowID wid = [w[(id)kCGWindowNumber] unsignedIntValue];
                CGRect r = bounds_of(w);
                size_t i = 0;
                while (i < known && last[i].wid != wid) i++;
                if (i < known && CGRectEqualToRect(last[i].rect, r)) continue;
                if (i == known) {
                    if (known == MAX_WINDOWS) continue;
                    known++;
                }
                last[i] = (Sample){wid, r};
                fprintf(f, "%llu %llu %u %g %g %g %g\n", t, prev, wid, r.origin.x, r.origin.y, r.size.width, r.size.height);
            }
            if (samples && t - prev > maxgap) maxgap = t - prev;
            // Lets a caller know that sampling has begun.
            if (!samples) fflush(f);
            samples++;
            prev = t;
        }
    }
    fprintf(f, "# samples %llu seconds %.3f maxgap_ns %llu\n", samples, (double)(prev - start) / 1e9, maxgap);
    return fclose(f) ? 1 : 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *file = NULL;
        double seconds = 0;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--screens")) {
                screens();
                return 0;
            } else if (!strcmp(argv[i], "--serve")) {
                char line[4096];
                while (fgets(line, sizeof line, stdin)) {
                    @autoreleasepool {
                        set_pids(line);
                        list();
                        fflush(stdout);
                    }
                }
                return 0;
            } else if (!strcmp(argv[i], "--watch") && i + 1 < argc) {
                file = argv[++i];
            } else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
                seconds = atof(argv[++i]);
            } else if (!strcmp(argv[i], "--pid") && i + 1 < argc) {
                set_pids(argv[++i]);
            } else {
                owner = @(argv[i]);
            }
        }
        if (!owner && !pids.count) {
            fputs("Usage: winpos OWNER [--pid PID,PID] [--watch FILE [--seconds S]] | winpos --screens\n", stderr);
            return 2;
        }
        if (file) {
            signal(SIGTERM, on_stop);
            signal(SIGINT, on_stop);
            return watch(file, seconds);
        }
        list();
    }
    return 0;
}

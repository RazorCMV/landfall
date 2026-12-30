// From the repo root, build with
// clang -O2 -Wall -Wextra -Werror -DHM_INPUT_TEST shim/{tests/input_ipc,hm_input,hm_ipc,hm_stubs}.c -framework CoreGraphics -framework CoreFoundation -o build/input_ipc
#include "../hm_internal.h"
#include <CoreGraphics/CoreGraphics.h>
#include <Carbon/Carbon.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void pump(double seconds) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false);
}

static _Thread_local uint64_t entered;
static _Atomic uint64_t created;
static uint64_t latency;
static atomic_uint hotkeys, repeats;
static unsigned passed, leaked;
static atomic_bool done;
static char path[104];
static uint32_t queued;
static uint8_t large[512 * 1024];

void hm_test_tap_enter(void) { entered = ns(); }

void hm_post(const hm_event *ev) {
    if (ev->kind == HM_EV_HOTKEY) {
        latency += ns() - entered;
        assert(ev->a == 41);
        assert(ev->t_ns >= created && ev->t_ns <= entered);
        hotkeys++;
        repeats += ev->b;
    } else if (ev->kind == HM_EV_IPC) {
        assert(!queued);
        queued = ev->a;
        CFRunLoopStop(CFRunLoopGetMain());
    }
}

void hm_post_coalesced(const hm_event *ev) { hm_post(ev); }

enum { MARK = 0x48595453, ALL = 15 };
static const CGEventFlags flags = kCGEventFlagMaskShift | kCGEventFlagMaskControl |
    kCGEventFlagMaskAlternate | kCGEventFlagMaskCommand;

static CGEventRef observe(CGEventTapProxy proxy, CGEventType type, CGEventRef e, void *info) {
    (void)proxy;
    (void)type;
    (void)info;
    if (!e || CGEventGetIntegerValueField(e, kCGEventSourceUserData) != MARK) return e;
    if (CGEventGetIntegerValueField(e, kCGKeyboardEventKeycode) == kVK_F13) leaked++;
    else passed++;
    return NULL; // Test events stop here, before reaching the user's apps.
}

static void key(CGKeyCode code, bool down, bool repeat) {
    CGEventRef e = CGEventCreateKeyboardEvent(NULL, code, down);
    assert(e);
    CGEventSetFlags(e, flags | kCGEventFlagMaskSecondaryFn | kCGEventFlagMaskAlphaShift);
    CGEventSetIntegerValueField(e, kCGKeyboardEventAutorepeat, repeat);
    CGEventSetIntegerValueField(e, kCGEventSourceUserData, MARK);
    CGEventPost(kCGSessionEventTap, e);
    CFRelease(e);
}

static void test_keys(void) {
    assert(!hm_input_start());
    CFMachPortRef tap = CGEventTapCreate(kCGAnnotatedSessionEventTap, kCGTailAppendEventTap,
        kCGEventTapOptionDefault, CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp),
        observe, NULL);
    assert(tap);
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(NULL, tap, 0);
    CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
    assert(!hm_hotkey_register(41, ALL, kVK_F13));
    assert(hm_hotkey_register(42, ALL + 1, kVK_F13) == -1);
    created = ns();
    key(kVK_F13, true, false);
    for (int i = 0; i < 19; i++) key(kVK_F13, true, true);
    key(kVK_F13, false, false);
    key(kVK_F16, true, false);
    key(kVK_F16, false, false);
    pump(.15);
    assert(hotkeys == 20 && repeats == 19 && !leaked && passed == 2);
    // Install a binding after this key's original down reached the app.
    key(kVK_F16, true, false);
    pump(.03);
    assert(!hm_hotkey_register(42, ALL, kVK_F16));
    key(kVK_F16, true, true);
    key(kVK_F16, false, false);
    pump(.03);
    CFMachPortInvalidate(tap);
    CFRelease(source);
    CFRelease(tap);
    hm_input_stop();
    printf("F13 posted %u (repeat %u), leaked %u, F16 passed %u, tap to post mean %llu ns\n",
        hotkeys, repeats, leaked, passed, latency / (hotkeys ? hotkeys : 1));
    assert(hotkeys == 20 && repeats == 19 && !leaked && passed == 5);
}

static int raw_client(void) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_len = sizeof(addr)};
    strlcpy(addr.sun_path, path, sizeof(addr.sun_path));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0 && !connect(fd, (struct sockaddr *)&addr, sizeof(addr)));
    return fd;
}

static void *requests(void *context) {
    (void)context;
    int stalled = raw_client();
    assert(write(stalled, "half", 4) == 4);
    int fd = raw_client();
    assert(write(fd, "split", 5) == 5);
    usleep(5000);
    assert(write(fd, " line\nignore", 12) == 12);
    char buf[1024];
    assert(read(fd, buf, sizeof(buf)) == 10 && !memcmp(buf, "split line", 10));
    assert(read(fd, buf, sizeof(buf)) == 0);
    close(fd);
    fd = raw_client();
    assert(write(fd, "eof", 3) == 3 && !shutdown(fd, SHUT_WR));
    assert(read(fd, buf, sizeof(buf)) == 3 && !memcmp(buf, "eof", 3));
    close(fd);
    fd = raw_client();
    assert(write(fd, "dead\n", 5) == 5);
    close(fd);
    int slow = raw_client();
    assert(write(slow, "large\n", 6) == 6);
    usleep(10000);
    uint64_t start = ns();
    for (int i = 0; i < 100; i++) {
        int64_t n = hm_ipc_request((uint8_t *)path, strlen(path), (uint8_t *)"ping", 4, (uint8_t *)buf, 4);
        assert(n == 4 && !memcmp(buf, "ping", 4));
    }
    printf("IPC 100 round trips mean %.2f us\n", (ns() - start) / 100000.);
    size_t total = 0;
    for (;;) {
        ssize_t n = read(slow, buf, sizeof(buf));
        if (n == 0) break;
        assert(n > 0 && total + n <= sizeof(large) && !memcmp(buf, large + total, n));
        total += n;
    }
    assert(total == sizeof(large));
    close(slow);
    close(stalled);
    assert(hm_ipc_request((uint8_t *)path, strlen(path), (uint8_t *)"ping", 4, (uint8_t *)buf, 2) == -1);
    start = ns();
    assert(hm_ipc_request((uint8_t *)path, strlen(path), (uint8_t *)"wait", 4, (uint8_t *)buf, 4) == -1);
    double seconds = (ns() - start) / 1e9;
    printf("IPC timeout %.3f s, slow reader received %zu bytes\n", seconds, total);
    assert(seconds > 1.95 && seconds < 2.2);
    atomic_store(&done, true);
    return NULL;
}

static void test_lock(const char *program) {
    // The lock must survive both an unpumped listener and IPC shutdown.
    extern char **environ;
    pid_t pid;
    char *args[] = {(char *)program, "--compete", path, NULL};
    assert(!posix_spawn(&pid, program, NULL, NULL, args, environ));
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 2);
}

static void test_ipc(const char *program) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_len = sizeof(addr)};
    strlcpy(addr.sun_path, path, sizeof(addr.sun_path));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0 && !bind(fd, (struct sockaddr *)&addr, sizeof(addr)));
    close(fd);
    assert(!hm_ipc_listen((uint8_t *)path, strlen(path)));
    struct stat st;
    assert(!stat(path, &st) && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600);
    for (size_t i = 0; i < sizeof(large); i++) large[i] = (uint8_t)i;
    test_lock(program);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, requests, NULL));
    uint64_t deadline = ns() + 5000000000;
    while (!atomic_load(&done)) {
        assert(ns() < deadline);
        pump(.01);
        if (!queued) continue;
        uint8_t buf[256];
        size_t n = hm_ipc_read(queued, buf, sizeof(buf));
        assert(n);
        if (n == 5 && !memcmp(buf, "large", 5)) {
            hm_ipc_reply(queued, large, sizeof(large));
        } else if (n != 4 || memcmp(buf, "wait", 4)) {
            hm_ipc_reply(queued, buf, n);
        }
        queued = 0;
    }
    pthread_join(thread, NULL);
    hm_ipc_stop();
    assert(access(path, F_OK) && errno == ENOENT);
    test_lock(program);
    fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0);
    close(fd);
    assert(hm_ipc_listen((uint8_t *)path, strlen(path)) == -1);
    assert(!stat(path, &st) && S_ISREG(st.st_mode));
    unlink(path);
    assert(!hm_ipc_listen((uint8_t *)path, strlen(path)));
    hm_ipc_stop();
}

static void test_exec(const char *program) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0 && dup2(fd, 101) == 101);
    char cmd[2048];
    int len = snprintf(cmd, sizeof(cmd), "exec '%s' --child '%s'", program, path);
    assert(len > 0 && (size_t)len < sizeof(cmd));
    uint64_t start = ns();
    hm_exec((uint8_t *)cmd, len);
    uint64_t elapsed = ns() - start;
    while (access(path, F_OK) && ns() - start < 2000000000) pump(.005);
    close(101);
    close(fd);
    assert(!access(path, F_OK));
    unlink(path);
    for (;;) {
        siginfo_t info;
        int pid = waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT);
        if (pid < 0 && errno == ECHILD) break;
        assert(ns() - start < 2000000000);
        pump(.005);
    }
    printf("exec returned in %.2f us, new session, socket closed, child reaped\n", elapsed / 1000.);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--compete"))
        return hm_ipc_listen((uint8_t *)argv[2], strlen(argv[2]));
    if (argc == 3 && !strcmp(argv[1], "--child")) {
        if (getsid(0) != getpid() || fcntl(101, F_GETFD) != -1 || errno != EBADF) return 1;
        return close(open(argv[2], O_CREAT | O_EXCL | O_WRONLY, 0600));
    }
    setbuf(stdout, NULL);
    char dir[] = "/tmp/hm-input.XXXXXX";
    assert(mkdtemp(dir));
    snprintf(path, sizeof(path), "%s/socket", dir);
    test_ipc(argv[0]);
    char lock[112];
    snprintf(lock, sizeof(lock), "%s.lock", path);
    assert(!unlink(lock));
    test_exec(argv[0]);
    assert(!rmdir(dir));
    test_keys();
    return 0;
}

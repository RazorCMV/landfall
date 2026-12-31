#include "hm_internal.h"
#include <CoreFoundation/CoreFoundation.h>
#include <crt_externs.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <os/lock.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void reap(void *context) {
    dispatch_source_t source = context;
    pid_t pid = (pid_t)dispatch_source_get_handle(source);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    dispatch_source_cancel(source);
    dispatch_release(source);
}

static void launch(void *cmd) {
    posix_spawnattr_t attr;
    posix_spawn_file_actions_t files;
    sigset_t empty, defaults;
    sigemptyset(&empty);
    sigfillset(&defaults);
    pid_t pid;
    char *argv[] = {"/bin/sh", "-c", cmd, NULL};
    if (posix_spawnattr_init(&attr)) goto done;
    if (posix_spawn_file_actions_init(&files)) goto destroy_attr;
    if (posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID | POSIX_SPAWN_CLOEXEC_DEFAULT |
                                        POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF) ||
        posix_spawnattr_setsigmask(&attr, &empty) ||
        posix_spawnattr_setsigdefault(&attr, &defaults) ||
        posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDWR, 0) ||
        posix_spawn_file_actions_adddup2(&files, 0, 1) ||
        posix_spawn_file_actions_adddup2(&files, 0, 2) ||
        posix_spawn(&pid, argv[0], &files, &attr, argv, *_NSGetEnviron())) goto destroy_files;

    // Long-lived commands shouldn't tie up a worker thread or change SIGCHLD globally.
    dispatch_source_t exit = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, pid,
        DISPATCH_PROC_EXIT, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    if (exit) {
        dispatch_set_context(exit, exit);
        dispatch_source_set_event_handler_f(exit, reap);
        dispatch_resume(exit);
    } else {
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    }
destroy_files:
    posix_spawn_file_actions_destroy(&files);
destroy_attr:
    posix_spawnattr_destroy(&attr);
done:
    free(cmd);
}

void hm_exec(const uint8_t *cmd, size_t len) {
    if (!len || len == SIZE_MAX || memchr(cmd, 0, len)) return;
    char *copy = malloc(len + 1);
    if (!copy) return;
    memcpy(copy, cmd, len);
    copy[len] = 0;
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), copy, launch);
}

// The listener waits longer than hm_ipc_request. If it gave up first, the closed socket would
// look like a complete reply to a client that is still waiting for one.
enum { CLIENTS = 64, REQUEST_LIMIT = 65536, TIMEOUT_MS = 2000, CLIENT_LIMIT_MS = TIMEOUT_MS + 1000 };

static bool address(struct sockaddr_un *addr, const uint8_t *path, size_t len) {
    if (!len || len >= sizeof(addr->sun_path) || memchr(path, 0, len)) return false;
    *addr = (struct sockaddr_un){.sun_family = AF_UNIX, .sun_len = sizeof(*addr)};
    memcpy(addr->sun_path, path, len);
    return true;
}

static int configure(int fd) {
    int one = 1;
    if (fd < 0) return -1;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) || fcntl(fd, F_SETFL, O_NONBLOCK) ||
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one))) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool same_user(int fd) {
    uid_t uid;
    gid_t gid;
    return !getpeereid(fd, &uid, &gid) && uid == geteuid();
}

static uint64_t now_ms(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000;
}

// Only the CLI waits. All phases share one deadline, even for a trickle of data.
static bool ready(int fd, short events, uint64_t deadline) {
    struct pollfd p = {.fd = fd, .events = events};
    for (;;) {
        uint64_t now = now_ms();
        if (now >= deadline) return false;
        int n = poll(&p, 1, (int)(deadline - now));
        if (n >= 0 || errno != EINTR) return n > 0;
    }
}

static bool send_all(int fd, const uint8_t *bytes, size_t len, uint64_t deadline) {
    while (len && ready(fd, POLLOUT, deadline)) {
        ssize_t n = send(fd, bytes, len, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) return false;
        bytes += n;
        len -= n;
    }
    return !len;
}

int64_t hm_ipc_request(const uint8_t *path, size_t path_len, const uint8_t *req, size_t req_len,
                       uint8_t *out, size_t cap) {
    struct sockaddr_un addr;
    if (req_len > REQUEST_LIMIT || !address(&addr, path, path_len)) return -1;
    uint64_t deadline = now_ms() + TIMEOUT_MS;
    int fd = configure(socket(AF_UNIX, SOCK_STREAM, 0));
    if (fd < 0) return -1;
    int64_t result = -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr))) {
        if (errno != EINPROGRESS || !ready(fd, POLLOUT, deadline)) goto done;
        int err;
        socklen_t len = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) || err) goto done;
    }
    result = -2;
    if (!same_user(fd) || !send_all(fd, req, req_len, deadline) ||
        !send_all(fd, (const uint8_t *)"\n", 1, deadline)) goto done;
    size_t used = 0;
    while (ready(fd, POLLIN, deadline)) {
        uint8_t extra;
        ssize_t n = used < cap ? recv(fd, out + used, cap - used, 0) : recv(fd, &extra, 1, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n == 0 && used) result = (int64_t)used;
        if (n <= 0 || used == cap) break;
        used += n;
    }
done:
    close(fd);
    return result;
}

typedef struct {
    CFFileDescriptorRef source;
    uint32_t id;
    uint64_t deadline;
    uint8_t *bytes;
    size_t used, sent;
    bool pending, replying;
} client;

// Only the main thread changes the clients. It does so under lock, because the event loop reads
// their requests.
static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static client clients[CLIENTS];
static uint32_t next_id;
static CFFileDescriptorRef listener;
static int instance_lock = -1;
static CFRunLoopTimerRef sweep;
static struct sockaddr_un bound;
static struct stat identity;

static void drop(CFFileDescriptorRef source) {
    CFFileDescriptorInvalidate(source);
    CFRelease(source);
}

static CFFileDescriptorRef watch(int fd, CFFileDescriptorCallBack callback, void *info) {
    CFFileDescriptorContext context = {.info = info};
    CFFileDescriptorRef source = CFFileDescriptorCreate(NULL, fd, true, callback, &context);
    if (!source) {
        close(fd);
        return NULL;
    }
    CFRunLoopSourceRef run = CFFileDescriptorCreateRunLoopSource(NULL, source, 0);
    if (!run) {
        drop(source);
        return NULL;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), run, kCFRunLoopCommonModes);
    CFRelease(run);
    CFFileDescriptorEnableCallBacks(source, kCFFileDescriptorReadCallBack);
    return source;
}

static void disconnect(client *c) {
    drop(c->source);
    os_unfair_lock_lock(&lock);
    free(c->bytes);
    *c = (client){0};
    os_unfair_lock_unlock(&lock);
    if (!sweep) return;
    for (int i = 0; i < CLIENTS; i++)
        if (clients[i].source) return;
    CFRunLoopTimerInvalidate(sweep);
    CFRelease(sweep);
    sweep = NULL;
}

static void expire(CFRunLoopTimerRef timer, void *info) {
    (void)timer;
    (void)info;
    uint64_t now = now_ms();
    for (int i = 0; i < CLIENTS; i++)
        if (clients[i].source && clients[i].deadline <= now) disconnect(&clients[i]);
}

static void flush_reply(client *c) {
    int fd = CFFileDescriptorGetNativeDescriptor(c->source);
    ssize_t n = send(fd, c->bytes + c->sent, c->used - c->sent, 0);
    if (n > 0) c->sent += n;
    if (c->sent == c->used || !n || (n < 0 && errno != EAGAIN && errno != EINTR)) {
        disconnect(c);
        return;
    }
    CFFileDescriptorEnableCallBacks(c->source, kCFFileDescriptorWriteCallBack);
}

static void on_client(CFFileDescriptorRef source, CFOptionFlags types, void *info) {
    (void)types;
    client *c = info;
    if (c->replying) {
        flush_reply(c);
        return;
    }
    if (c->pending) return;
    int fd = CFFileDescriptorGetNativeDescriptor(source);
    ssize_t n = recv(fd, c->bytes + c->used, REQUEST_LIMIT + 1 - c->used, 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EINTR)
            CFFileDescriptorEnableCallBacks(source, kCFFileDescriptorReadCallBack);
        else disconnect(c);
        return;
    }
    uint8_t *end = memchr(c->bytes + c->used, '\n', n);
    c->used += n;
    if (end) c->used = (size_t)(end - c->bytes);
    if (c->used > REQUEST_LIMIT || (!c->used && !n)) {
        disconnect(c);
    } else if (end || !n) {
        os_unfair_lock_lock(&lock);
        c->pending = true;
        os_unfair_lock_unlock(&lock);
        hm_post(&(hm_event){.kind = HM_EV_IPC, .a = c->id});
    } else {
        CFFileDescriptorEnableCallBacks(source, kCFFileDescriptorReadCallBack);
    }
}

static void on_accept(CFFileDescriptorRef source, CFOptionFlags types, void *info) {
    (void)types;
    (void)info;
    int fd = configure(accept(CFFileDescriptorGetNativeDescriptor(source), NULL, NULL));
    CFFileDescriptorEnableCallBacks(source, kCFFileDescriptorReadCallBack);
    if (fd < 0) return;
    if (!same_user(fd)) {
        close(fd);
        return;
    }
    for (int i = 0; i < CLIENTS; i++) {
        client *c = &clients[i];
        if (c->source) continue;
        c->source = watch(fd, on_client, c);
        if (!c->source) return;
        c->bytes = malloc(REQUEST_LIMIT + 1);
        if (!c->bytes) {
            disconnect(c);
            return;
        }
        if (++next_id == 0) next_id++;
        c->id = next_id;
        c->deadline = now_ms() + CLIENT_LIMIT_MS;
        if (!sweep) {
            sweep = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1, 1, 0, 0, expire, NULL);
            if (sweep) CFRunLoopAddTimer(CFRunLoopGetMain(), sweep, kCFRunLoopCommonModes);
            else disconnect(c);
        }
        return;
    }
    close(fd);
}

static client *pending(uint32_t id) {
    for (int i = 0; i < CLIENTS; i++)
        if (clients[i].id == id && clients[i].pending) return &clients[i];
    return NULL;
}

uint64_t hm_ipc_read(uint32_t id, uint8_t *buf, size_t cap) {
    os_unfair_lock_lock(&lock);
    client *c = pending(id);
    // Never pass a truncated command to the dispatcher.
    size_t used = c && c->used <= cap ? c->used : 0;
    if (used) memcpy(buf, c->bytes, used);
    os_unfair_lock_unlock(&lock);
    return used;
}

typedef struct {
    uint32_t id;
    size_t len;
    uint8_t *bytes;
} answer;

static void send_answer(void *ctx) {
    answer a = *(answer *)ctx;
    free(ctx);
    client *c = pending(a.id);
    if (!c) {
        free(a.bytes);
        return;
    }
    os_unfair_lock_lock(&lock);
    free(c->bytes);
    c->bytes = a.bytes;
    c->used = a.len;
    c->pending = false;
    c->replying = true;
    os_unfair_lock_unlock(&lock);
    flush_reply(c);
}

void hm_ipc_reply(uint32_t id, const uint8_t *buf, size_t len) {
    if (!len) {
        buf = (const uint8_t *)"\n";
        len = 1;
    }
    answer *a = malloc(sizeof *a);
    uint8_t *bytes = malloc(len);
    // Without memory the client is left to its deadline.
    if (!a || !bytes) {
        free(a);
        free(bytes);
        return;
    }
    memcpy(bytes, buf, len);
    *a = (answer){id, len, bytes};
    hm_to_main(send_answer, a);
}

static void unlink_same(const char *path, const struct stat *original) {
    struct stat st;
    if (!lstat(path, &st) && st.st_dev == original->st_dev && st.st_ino == original->st_ino)
        unlink(path);
}

static void remove_stale(const struct sockaddr_un *addr) {
    struct stat st;
    if (lstat(addr->sun_path, &st) || !S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) return;
    int probe = configure(socket(AF_UNIX, SOCK_STREAM, 0));
    if (probe < 0) return;
    if (connect(probe, (const struct sockaddr *)addr, sizeof(*addr)) && errno == ECONNREFUSED)
        unlink_same(addr->sun_path, &st);
    close(probe);
}

static int start_listener(void) {
    int fd = configure(socket(AF_UNIX, SOCK_STREAM, 0));
    if (fd < 0) return -1;
    remove_stale(&bound);
    if (bind(fd, (struct sockaddr *)&bound, sizeof(bound)) || lstat(bound.sun_path, &identity)) {
        close(fd);
        return -1;
    }
    if (!S_ISSOCK(identity.st_mode) || identity.st_uid != geteuid()) {
        close(fd);
        return -1;
    }
    if (fchmodat(AT_FDCWD, bound.sun_path, 0600, AT_SYMLINK_NOFOLLOW) || listen(fd, CLIENTS)) {
        close(fd);
        unlink_same(bound.sun_path, &identity);
        return -1;
    }
    listener = watch(fd, on_accept, NULL);
    if (!listener) {
        unlink_same(bound.sun_path, &identity);
        return -1;
    }
    return 0;
}

static int32_t listen_at(const uint8_t *path, size_t len) {
    if (listener) return 2;
    if (!address(&bound, path, len)) return -1;
    char name[sizeof(bound.sun_path) + sizeof(".lock")];
    memcpy(name, path, len);
    memcpy(name + len, ".lock", sizeof(".lock"));
    // Shutdown closes IPC before window restoration finishes. Keep the lock
    // until process exit and reuse it if this process restarts its listener.
    struct stat st, held;
    if (instance_lock >= 0 && !fstat(instance_lock, &held) && !lstat(name, &st) &&
        held.st_dev == st.st_dev && held.st_ino == st.st_ino)
        return start_listener();
    int fd = open(name, O_CREAT | O_RDWR | O_EXLOCK | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return errno == EWOULDBLOCK ? 2 : -1;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        st.st_nlink != 1 || start_listener()) {
        close(fd);
        return -1;
    }
    if (instance_lock >= 0) close(instance_lock);
    instance_lock = fd;
    return 0;
}

typedef struct {
    const uint8_t *path;
    size_t len;
    int32_t result;
} place;

static void open_place(void *ctx) {
    place *p = ctx;
    p->result = listen_at(p->path, p->len);
}

int32_t hm_ipc_listen(const uint8_t *path, size_t len) {
    place p = {path, len, -1};
    hm_on_main(open_place, &p);
    return p.result;
}

void hm_ipc_stop(void) {
    if (listener) {
        unlink_same(bound.sun_path, &identity);
        drop(listener);
        listener = NULL;
    }
    for (int i = 0; i < CLIENTS; i++)
        if (clients[i].source) disconnect(&clients[i]);
}

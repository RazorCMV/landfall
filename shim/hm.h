// hm.h: landfall platform shim. The only boundary between Blood and macOS.
//
// Rules for every function here:
// - Called only from the thread of the event loop, except hm_main_run. That thread is not the main
//   one. AppKit and the window server can hold the main thread for hundreds of milliseconds.
// - None of them may block on another app (AX calls to other apps run on shim-owned queues,
//   never on the caller) or on the main thread. Only hm_init, hm_ipc_listen and hm_shutdown
//   wait for the main thread.
// - Strings cross as (ptr, len) UTF-8, never NUL-terminated.
// - Coordinates are global display points, origin at the top-left of the main display
//   (the CoreGraphics / Accessibility space), y grows downward.
// - The shim makes no window-management decisions. It reports facts and executes orders.
#ifndef HM_H
#define HM_H
#include <stddef.h>
#include <stdint.h>

enum {
    HM_EV_NONE = 0,
    HM_EV_WINDOW_CREATED = 1,     // wid, pid, x/y/w/h. Also sent for every existing window after hm_init.
    HM_EV_WINDOW_DESTROYED = 2,   // wid
    HM_EV_WINDOW_FOCUSED = 3,     // wid (0 = no managed window focused). OS focus changed.
    HM_EV_WINDOW_MOVED = 4,       // wid, x/y/w/h. Only for changes NOT caused by hm_set_frame(s). a = 1 while the left mouse button is down (a native drag in progress).
    HM_EV_WINDOW_RESIZED = 5,     // wid, x/y/w/h. Same rules.
    HM_EV_WINDOW_MINIMIZED = 6,   // wid
    HM_EV_WINDOW_DEMINIMIZED = 7, // wid
    HM_EV_APP_HIDDEN = 8,         // pid
    HM_EV_APP_SHOWN = 9,          // pid
    HM_EV_TITLE_CHANGED = 10,     // wid
    HM_EV_HOTKEY = 11,            // a = hotkey id, b = 1 if key repeat
    HM_EV_MONITORS_CHANGED = 12,  // re-read with hm_monitors
    HM_EV_MOUSE_MOVED = 13,       // x, y. Only while hm_mouse_follow(1). Throttled to display refresh.
    HM_EV_MOUSE_DOWN = 14,        // x, y, a = button (0 left, 1 right), b = mods, wid = window under cursor. Only for a combination of hm_mouse_binds.
    HM_EV_MOUSE_DRAG = 15,        // x, y, a = button, b = mods. Coalesced: at most one pending.
    HM_EV_MOUSE_UP = 16,          // x, y, a = button. b = 1 when it ends a swallowed mouse-bind gesture. b = 0 for an ordinary left release: passed through, reported so a native window drag can be finished.
    HM_EV_FRAME = 17,             // t_ns = when a frame sent now is on the display. One per display refresh while hm_frame_clock(1). Coalesced.
    HM_EV_IPC = 18,               // a = client id. Read the request with hm_ipc_read.
    HM_EV_QUIT = 19,              // SIGINT / SIGTERM
    HM_EV_NATIVE_FULLSCREEN = 20, // wid, a = 1 entered, 0 left
    HM_EV_WINDOW_AWAY = 21,       // wid, a = 1 while it is on a macOS Space that no display shows, for example behind a fullscreen video. 0 when it is back.
    HM_EV_SWIPE = 22,             // a = fingers, b = mods, x = how far they have moved the content since the swipe began, in mm. Right is positive. The content goes with the fingers, or against them when natural scrolling is off. t_ns = when the trackpad saw it, by a clock of its own. Only for a combination of hm_swipe_binds. Coalesced, and sent for resting fingers too.
    HM_EV_SWIPE_END = 23          // a finger lifted. a = 1 when it was no such swipe after all.
};

enum {
    HM_MOD_SHIFT = 1,
    HM_MOD_CTRL = 2,
    HM_MOD_ALT = 4,
    HM_MOD_SUPER = 8 // Command
};

enum {
    HM_WIN_STANDARD = 1,    // AXStandardWindow subrole: a normal, tileable window
    HM_WIN_RESIZABLE = 2,
    HM_WIN_MINIMIZED = 4,
    HM_WIN_FULLSCREEN = 8,  // native macOS fullscreen
    HM_WIN_DIALOG = 16,     // dialog / sheet / panel: should float
    HM_WIN_MOVABLE = 32,
    HM_WIN_HIDDEN = 64      // its app is hidden (Cmd+H) right now
};

typedef struct {
    int32_t kind;
    uint32_t wid; // CGWindowID
    int32_t pid;
    uint32_t a;
    uint32_t b;
    uint32_t pad;
    uint64_t t_ns;
    double x, y, w, h;
} hm_event;

typedef struct {
    uint32_t wid;
    int32_t pid;
    uint32_t flags; // HM_WIN_*
    uint32_t pad;
    double x, y, w, h;
} hm_window_info;

typedef struct {
    uint32_t id; // CGDirectDisplayID
    uint32_t is_main;
    double x, y, w, h;     // full frame
    double vx, vy, vw, vh; // usable frame (menu bar and Dock removed)
    double scale;
    double hz;
    uint64_t key; // Same for one physical display after a reconnect, unlike id. 0 when unknown.
} hm_monitor;

typedef struct {
    uint32_t wid;
    uint32_t pad;
    double x, y, w, h;
} hm_frame;

// ---- lifecycle (hm_core.c) ----
// Main thread. Serves AppKit, the window server and the socket until hm_main_stop.
void hm_main_run(void);
void hm_main_stop(void);
// 1 when macOS lets this process use Accessibility. ask != 0: when it does not, macOS shows its
// dialog and lists the app that is responsible for this process. Works before hm_init.
int32_t hm_trusted(int32_t ask);
// 0 ok. -1 the process is not trusted for Accessibility. Starts observers and queues
// HM_EV_WINDOW_CREATED for every existing window.
int32_t hm_init(void);
// Sleeps until an event is available or timeout_ms passes (<0 waits forever).
// Returns 1 and fills *out, or 0 on timeout.
int32_t hm_next_event(hm_event *out, int32_t timeout_ms);
uint64_t hm_now_ns(void); // monotonic
void hm_shutdown(void);
uint64_t hm_exe_path(uint8_t *buf, size_t cap); // this program's file without links. Bytes written, 0 when unknown
uint32_t hm_uid(void);

// ---- windows (hm_window.c) ----
int32_t hm_window_info_get(uint32_t wid, hm_window_info *out); // 1 found, 0 unknown. Served from the shim cache, no IPC.
uint64_t hm_window_title(uint32_t wid, uint8_t *buf, size_t cap);    // bytes written
uint64_t hm_window_app_id(uint32_t wid, uint8_t *buf, size_t cap);   // bundle id, e.g. com.apple.Terminal
uint64_t hm_window_app_name(uint32_t wid, uint8_t *buf, size_t cap); // e.g. Terminal
// Async. Latest frame wins per window: a newer call replaces one that has not been sent yet.
// Must stay smooth when called for many windows at display refresh rate.
void hm_set_frames(const hm_frame *frames, size_t n);
// Activate app + make key, and raise unless it has to stay below another window.
// wid 0: take the keyboard away from every managed window (the active workspace is empty),
// without raising or showing any of them.
void hm_focus_window(uint32_t wid, int32_t raise);
// The last hm_focus_window was for wid, and a report of another window came after it. Looks again a
// moment later, and repeats the request if macOS dropped it.
void hm_confirm_window(uint32_t wid);
void hm_raise_window(uint32_t wid); // bring to front only: no activation, OS focus stays where it is
void hm_close_window(uint32_t wid);
void hm_minimize_window(uint32_t wid, int32_t on);
uint64_t hm_monitors(hm_monitor *out, size_t cap); // count written

// ---- frame clock (hm_core.c) ----
void hm_frame_clock(int32_t on);
// When a frame sent now is on the display, in the time of hm_now_ns. Every call between two
// refreshes gives the same time, and it steps with the t_ns of HM_EV_FRAME.
uint64_t hm_frame_time(void);

// ---- input (hm_input.c) ----
// keycode is a macOS virtual keycode (kVK_*). A registered combination is swallowed.
int32_t hm_hotkey_register(uint32_t id, uint32_t mods, uint32_t keycode); // 0 ok
void hm_hotkey_clear(void);
// The modifier combinations that start a gesture with each button: bit N stands for the
// combination with the HM_MOD_* value N. A press with one of them is swallowed and reported,
// with its drags and its release. Every other press reaches the app.
void hm_mouse_binds(uint32_t left, uint32_t right);
// The same for sideways swipes with three, four and five fingers. Such a swipe is kept from macOS
// and from the apps, and reported. Any other one goes where macOS sends it.
void hm_swipe_binds(uint32_t three, uint32_t four, uint32_t five); // hm_swipe.c
void hm_mouse_follow(int32_t on);
void hm_warp_cursor(double x, double y);
uint32_t hm_window_at(double x, double y); // topmost managed window under a point, 0 if none

// ---- border (hm_border.m) ----
// One click-through ring just outside each window. A negative radius selects native corners.
void hm_border_attach(uint32_t wid, double width, double radius, uint32_t rgba_a, uint32_t rgba_b, double angle_deg);
void hm_border_detach(uint32_t wid);
void hm_border_clear(void);

// One free overlay ring around a rect. Not used by the window manager: the shim harnesses
// draw with it. w <= 0 hides it.
// Colors are 0xRRGGBBAA. A gradient runs from rgba_a to rgba_b at angle_deg.
void hm_border_set(double x, double y, double w, double h, double width, double radius, uint32_t rgba_a, uint32_t rgba_b, double angle_deg);

// ---- exec + ipc (hm_ipc.c) ----
void hm_exec(const uint8_t *cmd, size_t len); // /bin/sh -c, detached, never blocks
int32_t hm_ipc_listen(const uint8_t *path, size_t len); // unix stream socket. 0 ok
uint64_t hm_ipc_read(uint32_t client, uint8_t *buf, size_t cap);
// Write, then close the client. An empty reply goes out as one newline: without a byte it would
// look like a connection that broke.
void hm_ipc_reply(uint32_t client, const uint8_t *buf, size_t len);
// Client side for `landfall dispatch ...`: connect, send, read reply. Returns bytes read, or -1.
// -2 when something listens there but gives no whole reply.
int64_t hm_ipc_request(const uint8_t *path, size_t path_len, const uint8_t *req, size_t req_len, uint8_t *out, size_t cap);

#endif

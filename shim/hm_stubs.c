// hm_stubs.c: weak no-op fallbacks. A real (strong) definition in another shim file always wins.
// The programs in shim/tests link only the files they test, and these fill in for the rest.
#include "hm_internal.h"
#define WEAK __attribute__((weak))

WEAK int32_t hm_trusted(int32_t ask) { (void)ask; return 0; }
WEAK uint64_t hm_exe_path(uint8_t *buf, size_t cap) { (void)buf; (void)cap; return 0; }
WEAK uint32_t hm_uid(void) { return 0; }
WEAK int32_t hm_init(void) { return 0; }
WEAK int32_t hm_next_event(hm_event *out, int32_t timeout_ms) { (void)out; (void)timeout_ms; return 0; }
WEAK uint64_t hm_now_ns(void) { return 0; }
WEAK void hm_shutdown(void) {}
WEAK void hm_main_run(void) {}
WEAK void hm_main_stop(void) {}
WEAK void hm_main_pump(double seconds) { (void)seconds; }
WEAK void hm_to_main(dispatch_function_t work, void *ctx) { work(ctx); }
WEAK void hm_on_main(dispatch_function_t work, void *ctx) { work(ctx); }
WEAK void hm_post(const hm_event *ev) { (void)ev; }
WEAK void hm_post_coalesced(const hm_event *ev) { (void)ev; }
WEAK double hm_window_radius(uint32_t wid) { (void)wid; return -1; }
WEAK void hm_border_radius_changed(uint32_t wid, double radius) { (void)wid; (void)radius; }
WEAK void hm_border_stack_dirty(void) {}
WEAK void hm_drain_appkit(void) {}
WEAK void hm_border_displays_changed(void) {}
WEAK void hm_clock_displays_changed(void) {}
WEAK void hm_border_raised(uint32_t wid) { (void)wid; }
WEAK void hm_border_animating(bool active) { (void)active; }
WEAK void hm_window_press(uint32_t wid) { (void)wid; }
WEAK void hm_border_frame_applied(uint32_t wid, double x, double y, double w, double h) { (void)wid; (void)x; (void)y; (void)w; (void)h; }
WEAK void hm_border_frame_observed(uint32_t wid, double x, double y, double w, double h) { (void)wid; (void)x; (void)y; (void)w; (void)h; }
WEAK int32_t hm_window_start(void) { return 0; }
WEAK void hm_window_stop(void) {}
WEAK int32_t hm_input_start(void) { return 0; }
WEAK void hm_input_stop(void) {}
WEAK uint32_t hm_input_mods(void) { return 0; }
WEAK CFMachPortRef hm_input_tap(CGEventMask mask, CGEventTapCallBack callback, void *info) { (void)mask; (void)callback; (void)info; return NULL; }
WEAK void hm_swipe_stop(void) {}
WEAK void hm_swipe_renew(void) {}
WEAK int32_t hm_border_start(void) { return 0; }
WEAK void hm_border_stop(void) {}
WEAK void hm_border_attach(uint32_t wid, double width, double radius, uint32_t a, uint32_t b, double angle) { (void)wid; (void)width; (void)radius; (void)a; (void)b; (void)angle; }
WEAK void hm_border_detach(uint32_t wid) { (void)wid; }
WEAK void hm_border_clear(void) {}
WEAK void hm_ipc_stop(void) {}
WEAK int32_t hm_window_info_get(uint32_t wid, hm_window_info *out) { (void)wid; (void)out; return 0; }
WEAK uint64_t hm_window_title(uint32_t wid, uint8_t *buf, size_t cap) { (void)wid; (void)buf; (void)cap; return 0; }
WEAK uint64_t hm_window_app_id(uint32_t wid, uint8_t *buf, size_t cap) { (void)wid; (void)buf; (void)cap; return 0; }
WEAK uint64_t hm_window_app_name(uint32_t wid, uint8_t *buf, size_t cap) { (void)wid; (void)buf; (void)cap; return 0; }
WEAK void hm_set_frames(const hm_frame *frames, size_t n) { (void)frames; (void)n; }
WEAK void hm_focus_window(uint32_t wid, int32_t raise) { (void)wid; (void)raise; }
WEAK void hm_confirm_window(uint32_t wid) { (void)wid; }
WEAK void hm_raise_window(uint32_t wid) { (void)wid; }
WEAK void hm_close_window(uint32_t wid) { (void)wid; }
WEAK void hm_minimize_window(uint32_t wid, int32_t on) { (void)wid; (void)on; }
WEAK uint64_t hm_monitors(hm_monitor *out, size_t cap) { (void)out; (void)cap; return 0; }
WEAK void hm_frame_clock(int32_t on) { (void)on; }
WEAK uint64_t hm_frame_time(void) { return 0; }
WEAK void hm_clock_warm(void) {}
WEAK int32_t hm_hotkey_register(uint32_t id, uint32_t mods, uint32_t keycode) { (void)id; (void)mods; (void)keycode; return 0; }
WEAK void hm_hotkey_clear(void) {}
WEAK void hm_mouse_binds(uint32_t left, uint32_t right) { (void)left; (void)right; }
WEAK void hm_swipe_binds(uint32_t three, uint32_t four, uint32_t five) { (void)three; (void)four; (void)five; }
WEAK void hm_mouse_follow(int32_t on) { (void)on; }
WEAK void hm_warp_cursor(double x, double y) { (void)x; (void)y; }
WEAK uint32_t hm_window_at(double x, double y) { (void)x; (void)y; return 0; }
WEAK void hm_border_set(double x, double y, double w, double h, double width, double radius, uint32_t rgba_a, uint32_t rgba_b, double angle_deg) { (void)x; (void)y; (void)w; (void)h; (void)width; (void)radius; (void)rgba_a; (void)rgba_b; (void)angle_deg; }
WEAK void hm_exec(const uint8_t *cmd, size_t len) { (void)cmd; (void)len; }
WEAK int32_t hm_ipc_listen(const uint8_t *path, size_t len) { (void)path; (void)len; return 0; }
WEAK uint64_t hm_ipc_read(uint32_t client, uint8_t *buf, size_t cap) { (void)client; (void)buf; (void)cap; return 0; }
WEAK void hm_ipc_reply(uint32_t client, const uint8_t *buf, size_t len) { (void)client; (void)buf; (void)len; }
WEAK int64_t hm_ipc_request(const uint8_t *path, size_t path_len, const uint8_t *req, size_t req_len, uint8_t *out, size_t cap) { (void)path; (void)path_len; (void)req; (void)req_len; (void)out; (void)cap; return -1; }

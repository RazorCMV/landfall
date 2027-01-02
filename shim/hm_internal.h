// hm_internal.h: shared between shim .c files only. Not visible to Blood.
#ifndef HM_INTERNAL_H
#define HM_INTERNAL_H
#include "hm.h"
#include <CoreGraphics/CoreGraphics.h>
#include <dispatch/dispatch.h>
#include <stdbool.h>

// Runs work on the main thread: later, or before returning. On the main thread both run it at once.
// The event loop may wait for the main thread only while it starts and stops.
void hm_to_main(dispatch_function_t work, void *ctx);
void hm_on_main(dispatch_function_t work, void *ctx);
// Main thread. Serves its run loop once, for at most this long. hm_main_run repeats it.
void hm_main_pump(double seconds);

// Thread-safe. Appends an event and wakes hm_next_event. Implemented in hm_core.c.
void hm_post(const hm_event *ev);
// Like hm_post, but if an event of the same kind (and same wid) is still queued, it is
// overwritten instead. Use for MOUSE_MOVED, MOUSE_DRAG, SWIPE, FRAME, WINDOW_MOVED, WINDOW_RESIZED.
void hm_post_coalesced(const hm_event *ev);

// Cached on the AX queue. Negative means the window server supplied no radius.
double hm_window_radius(uint32_t wid);

// Thread-safe. The frame that an AX write by landfall produced.
void hm_border_frame_applied(uint32_t wid, double x, double y, double w, double h);
// Thread-safe. A frame that the app or the user changed. AX delivers it late, so the
// ring uses it only when the window server cannot report moves.
void hm_border_frame_observed(uint32_t wid, double x, double y, double w, double h);
// Thread-safe. Changes the native corner radius without replacing a pending frame.
void hm_border_radius_changed(uint32_t wid, double radius);
// Main thread. Takes everything off the AppKit event queue.
void hm_drain_appkit(void);
// Main thread. The display layout changed.
void hm_border_displays_changed(void);
void hm_clock_displays_changed(void);
// Thread-safe. Coalesces changes to window order and visibility.
void hm_border_stack_dirty(void);
// Thread-safe. A raise puts the window above its ring. Moves the ring back on top at once.
void hm_border_raised(uint32_t wid);
// Main thread. Defer WindowServer queries until the frame clock stops.
void hm_border_animating(bool active);

// Thread-safe, does not wait. Motion may start soon: the display link takes up to two refreshes
// to deliver its first tick, so it starts now.
void hm_clock_warm(void);

// A native left press owns its WindowServer target until release (wid = 0).
void hm_window_press(uint32_t wid);

// Thread-safe. The modifiers that are down, as HM_MOD_* bits.
uint32_t hm_input_mods(void);
// Main thread. A tap in front of the apps and the Dock that may swallow events, served by the input
// thread. NULL when macOS refuses it.
CFMachPortRef hm_input_tap(CGEventMask mask, CGEventTapCallBack callback, void *info);
// Main thread. The Mac woke up: listens to the trackpads anew.
void hm_swipe_renew(void);

// Module hooks called by hm_init / hm_shutdown on the main thread. Each returns 0 on success.
int32_t hm_window_start(void);
void hm_window_stop(void);
int32_t hm_input_start(void);
void hm_input_stop(void);
void hm_swipe_stop(void);
int32_t hm_border_start(void);
void hm_border_stop(void);
void hm_ipc_stop(void);

#endif

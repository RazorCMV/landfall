// hm_internal.h: shared between shim .c files only. Not visible to Blood.
#ifndef HM_INTERNAL_H
#define HM_INTERNAL_H
#include "hm.h"

// Thread-safe. Appends an event and wakes hm_next_event. Implemented in hm_core.c.
void hm_post(const hm_event *ev);
// Like hm_post, but if an event of the same kind (and same wid) is still queued, it is
// overwritten instead. Use for MOUSE_MOVED, MOUSE_DRAG, FRAME, WINDOW_MOVED, WINDOW_RESIZED.
void hm_post_coalesced(const hm_event *ev);

// Thread-safe. Report actual window geometry after AX writes and native moves.
void hm_border_frame_applied(uint32_t wid, double x, double y, double w, double h);

// Module hooks called by hm_init / hm_shutdown on the main thread. Each returns 0 on success.
int32_t hm_window_start(void);
void hm_window_stop(void);
int32_t hm_input_start(void);
void hm_input_stop(void);
int32_t hm_border_start(void);
void hm_border_stop(void);
void hm_ipc_stop(void);

#endif

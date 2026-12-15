#ifndef MOUSE_TRAIL_WLR_FOCUS_H
#define MOUSE_TRAIL_WLR_FOCUS_H

#include <stdint.h>

struct wl_output;
struct wl_registry;
typedef struct wlr_focus wlr_focus_t;

/* Dispatch-thread only. Bind after wl_outputs, so enter/leave can name them.
 * changed is only a cross-output hint: it supplies no pointer coordinates. */
wlr_focus_t *wlr_focus_bind(struct wl_registry *reg, uint32_t name, uint32_t version,
                            void (*changed)(void *user), void *user);
/* Call before releasing the borrowed wl_output proxy. */
void wlr_focus_forget_output(wlr_focus_t *focus, struct wl_output *output);
/* Also call on removal of the bound manager global. */
void wlr_focus_destroy(wlr_focus_t *focus);

#endif

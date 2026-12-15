#ifndef MOUSE_TRAIL_CAPTURE_H
#define MOUSE_TRAIL_CAPTURE_H

#include <stdint.h>

/* Anchors come ONLY from wl_pointer on the desktop sensor or on an armed
 * foreground surface. No compositor focus hint or timer supplies a position. */
typedef struct {
    int output;                   /* -1: wait for an actual pointer observation */
    int desktop_focus;            /* live head is driven by wl_pointer */
    uint64_t discard_through;     /* local CLOCK_MONOTONIC ms; fence evdev backlog */
} capture_state_t;

void capture_reset(capture_state_t *s);
void capture_leave(capture_state_t *s);
/* Returns true for first anchor/discontinuity, false for a continuous path. */
int capture_observe(capture_state_t *s, int output, int enter, double error_x,
                    double error_y, int ambiguous_layout, uint64_t received_ms);
int capture_accept_report(const capture_state_t *s, uint64_t event_ms);

#endif

#include "capture.h"

void capture_reset(capture_state_t *s) {
    *s = (capture_state_t){ .output = -1 };
}

void capture_leave(capture_state_t *s) {
    /* Usually the pointer just moved onto an application. Retain the last
     * trusted anchor so evdev can continue from it. */
    s->desktop_focus = 0;
}

int capture_observe(capture_state_t *s, int output, int enter, double error_x,
                    double error_y, int ambiguous_layout, uint64_t received_ms) {
    int continuous = !enter && s->desktop_focus && s->output == output;
    /* Don't cut a fast but continuous compositor-reported path simply
     * because the independent evdev worker hasn't read that motion yet. */
    int hard = s->output < 0 || (s->output != output && ambiguous_layout) ||
               (!continuous && error_x * error_x + error_y * error_y > 32.0 * 32.0);
    /* enter has no event timestamp and motion's clock needn't match evdev.
     * Fence pending raw reports conservatively at the local receive time. */
    s->discard_through = received_ms;
    s->output = output;
    s->desktop_focus = 1;
    return hard;
}

int capture_accept_report(const capture_state_t *s, uint64_t event_ms) {
    return s->output >= 0 && event_ms > s->discard_through;
}

#ifdef CAPTURE_TEST
#include <assert.h>
#include <stdio.h>
int main(void) {
    capture_state_t s;
    capture_reset(&s);
    assert(!capture_accept_report(&s, 1000));
    assert(capture_observe(&s, 2, 1, -1037.25, 18.5, 0, 3010));
    assert(!capture_accept_report(&s, 3010) && capture_accept_report(&s, 3011));
    assert(!capture_observe(&s, 2, 0, 110, 10, 0, 3015)); /* real desktop motion */
    capture_leave(&s);
    assert(!s.desktop_focus && s.output == 2 && capture_accept_report(&s, 3016));
    assert(!capture_observe(&s, 1, 1, 1, -2, 0, 3020)); /* ordinary seam */
    assert(capture_observe(&s, 2, 1, 507, -13, 0, 3022)); /* arbitrary landing */
    assert(!capture_accept_report(&s, 3021));
    assert(capture_observe(&s, 0, 1, 0, 0, 1, 3025)); /* overlapping origins */
    capture_reset(&s);
    assert(s.output == -1 && !s.desktop_focus && !capture_accept_report(&s, 99999));
    puts("PASS capture: passive desktop anchors, window handoff, jumps and backlog fence");
    return 0;
}
#endif

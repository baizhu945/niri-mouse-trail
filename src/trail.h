#ifndef TRAIL_H
#define TRAIL_H

#include <stdint.h>
#include <stdbool.h>

#define MAX_TRAIL_POINTS 1024
#define TRAIL_SMOOTH_MAX_OFFSET 3.0 /* maximum corner displacement, logical pixels */

typedef struct {
    double x, y;          // absolute global coordinates
    uint64_t timestamp_ms;
} trail_point_t;

typedef struct {
    trail_point_t points[MAX_TRAIL_POINTS]; // raw accepted reports, oldest at head
    int head;
    int count;
    double pos_x;          // estimated cursor global position
    double pos_y;
    double visual_x, visual_y; // compatibility mirrors of pos, never filtered
    double last_sample_x, last_sample_y;
    uint64_t last_point_ms;
    double max_radius;
    uint64_t max_age_ms;
    double min_speed;
    double smooth_factor;
    bool visible;
    double r, g, b, a;
} trail_state_t;

void trail_init(trail_state_t *t, double width, uint64_t length_ms,
                double min_speed, double smooth_factor,
                double r, double g, double b, double a);

/* Correct a small position error without breaking the trail. */
void trail_set_position(trail_state_t *t, double x, double y);
/* Discontinuous jump: discard history, preserve appearance and visibility. */
void trail_reanchor(trail_state_t *t, double x, double y);

int trail_feed(trail_state_t *t, double rel_x, double rel_y, uint64_t now_ms);

int trail_cleanup(trail_state_t *t, uint64_t now_ms);

typedef void (*trail_render_cb)(void *user, double x, double y,
                                 double radius, double alpha,
                                 double r, double g, double b);
int trail_render(const trail_state_t *t, uint64_t now_ms,
                  trail_render_cb cb, void *user);

void trail_set_color(trail_state_t *t, double r, double g, double b, double a);
void trail_set_color_rgb(trail_state_t *t, double r, double g, double b);

#endif

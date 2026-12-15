#include "trail.h"
#include "log.h"
#include <math.h>
#include <string.h>

static int slot(const trail_state_t *t, int i) {
    return (t->head + i) % MAX_TRAIL_POINTS;
}

static const trail_point_t *point(const trail_state_t *t, int i) {
    return &t->points[slot(t, i)];
}

static uint64_t elapsed(uint64_t now, uint64_t then) {
    return now > then ? now - then : 0;
}

void trail_init(trail_state_t *t, double width, uint64_t length_ms,
                double min_speed, double smooth_factor,
                double r, double g, double b, double a) {
    memset(t, 0, sizeof(*t));
    t->max_radius = width;
    t->max_age_ms = length_ms;
    t->min_speed = min_speed;
    t->smooth_factor = fmin(1, fmax(0, smooth_factor));
    t->r = r; t->g = g; t->b = b; t->a = a;
    t->visible = true;
    LOG_INFO("trail_init: width=%.2f length=%lu ms min_speed=%.2f smooth=%.2f",
             width, (unsigned long)length_ms, min_speed, t->smooth_factor);
}

void trail_set_position(trail_state_t *t, double x, double y) {
    double dx = x - t->pos_x, dy = y - t->pos_y;
    t->visual_x = t->pos_x = x;
    t->visual_y = t->pos_y = y;
    t->last_sample_x += dx;
    t->last_sample_y += dy;
    for (int i = 0; i < t->count; ++i) {
        trail_point_t *p = &t->points[slot(t, i)];
        p->x += dx;
        p->y += dy;
    }
    LOG_DEBUG("trail_set_position: (%.1f, %.1f)", x, y);
}

void trail_reanchor(trail_state_t *t, double x, double y) {
    t->head = t->count = 0;
    t->last_point_ms = 0;
    t->visual_x = t->last_sample_x = t->pos_x = x;
    t->visual_y = t->last_sample_y = t->pos_y = y;
}

int trail_feed(trail_state_t *t, double rel_x, double rel_y, uint64_t now_ms) {
    if (rel_x == 0 && rel_y == 0) return 0;
    t->visual_x = (t->pos_x += rel_x);
    t->visual_y = (t->pos_y += rel_y);
    if (!t->visible || hypot(t->pos_x - t->last_sample_x,
                             t->pos_y - t->last_sample_y) < t->min_speed) return 0;

    /* Keep a mutable tip between fixed history points. A 1000 Hz mouse
     * shouldn't cause 1000 Cairo strokes per second of trail, but even the
     * very last sub-interval movement should be drawn at its actual time.
     * Stretch the spacing for long trails to fit within the ring capacity. */
    uint64_t period = 1 + t->max_age_ms / (MAX_TRAIL_POINTS - 1);
    if (period < 4 && t->max_age_ms >= 16) period = 4;
    int replace = t->count && now_ms <= t->last_point_ms;
    if (replace) now_ms = t->last_point_ms; /* late report: keep displacement, not time reversal */
    else if (t->count >= 2 && now_ms - t->last_point_ms < period &&
             t->last_point_ms - point(t, t->count-2)->timestamp_ms < period)
        replace = 1;
    int i;
    if (replace) {
        i = slot(t, t->count - 1);
    } else {
        i = slot(t, t->count);
        if (t->count < MAX_TRAIL_POINTS) ++t->count;
        else t->head = slot(t, 1);
    }
    t->points[i] = (trail_point_t){t->pos_x, t->pos_y, now_ms};
    t->last_sample_x = t->pos_x;
    t->last_sample_y = t->pos_y;
    t->last_point_ms = now_ms;
    return 1;
}

static bool expired(const trail_state_t *t, int i, uint64_t now) {
    return elapsed(now, point(t, i)->timestamp_ms) > t->max_age_ms;
}

int trail_cleanup(trail_state_t *t, uint64_t now_ms) {
    while (t->count && expired(t, 0, now_ms)) {
        t->head = slot(t, 1);
        --t->count;
    }
    return t->count;
}

/* Integrate the piecewise-linear raw path over a symmetric time window.
 * Each segment contributes in proportion to time, not report count.
 * A report occupies at least one ms, so at most 24 segments are visited.
 * Shorten the window symmetrically near either end: straight lines are
 * unchanged and neither endpoint lags. Never write back filtered geometry. */
static void smooth(const trail_state_t *t, int first, int i, double *x, double *y) {
    const trail_point_t *p = point(t, i);
    *x = p->x; *y = p->y;
    if (t->smooth_factor <= 0 || i == first || i == t->count - 1) return;
    uint64_t span = 12;
    uint64_t left = p->timestamp_ms - point(t, first)->timestamp_ms;
    uint64_t right = point(t, t->count - 1)->timestamp_ms - p->timestamp_ms;
    if (span > left) span = left;
    if (span > right) span = right;
    double sx = 0, sy = 0;
    for (int dir = -1; dir <= 1; dir += 2) {
        uint64_t remaining = span;
        int j = i;
        while (remaining) {
            const trail_point_t *a = point(t, j);
            j += dir;
            const trail_point_t *b = point(t, j);
            uint64_t dt = dir > 0 ? b->timestamp_ms - a->timestamp_ms
                                  : a->timestamp_ms - b->timestamp_ms;
            uint64_t used = remaining < dt ? remaining : dt;
            double midpoint = 0.5 * (double)used / (double)dt;
            sx += used * ((a->x - p->x) + midpoint * (b->x - a->x));
            sy += used * ((a->y - p->y) + midpoint * (b->y - a->y));
            remaining -= used;
        }
    }
    sx /= 2.0 * span; sy /= 2.0 * span;
    /* Limit corner cutting at fast turns to three logical pixels. */
    double scale = t->smooth_factor *
        (TRAIL_SMOOTH_MAX_OFFSET / fmax(TRAIL_SMOOTH_MAX_OFFSET, hypot(sx, sy)));
    *x += scale * sx; *y += scale * sy;
}

int trail_render(const trail_state_t *t, uint64_t now_ms,
                 trail_render_cb cb, void *user) {
    if (!t->visible || !t->max_age_ms) return 0;
    int first = 0;
    while (first < t->count && expired(t, first, now_ms)) ++first;
    for (int i = first; i < t->count; ++i) {
        double x, y;
        smooth(t, first, i, &x, &y);
        double age = (double)elapsed(now_ms, point(t, i)->timestamp_ms) / t->max_age_ms;
        cb(user, x, y, t->max_radius * (1-age) * (1-age),
           t->a * (1-age*age*age), t->r, t->g, t->b);
    }
    return t->count - first;
}

void trail_set_color(trail_state_t *t, double r, double g, double b, double a) {
    t->r = r; t->g = g; t->b = b; t->a = a;
    LOG_INFO("trail_set_color: #%02x%02x%02x%02x",
             (int)(r*255), (int)(g*255), (int)(b*255), (int)(a*255));
}

void trail_set_color_rgb(trail_state_t *t, double r, double g, double b) {
    t->r = r; t->g = g; t->b = b;
    LOG_INFO("trail_set_color_rgb: #%02x%02x%02x",
             (int)(r*255), (int)(g*255), (int)(b*255));
}

#ifdef TRAIL_TEST
#include <stdio.h>
#include <assert.h>

FILE *g_log_file = NULL;
int g_log_level = 3;

typedef struct { double x[128], y[128], alpha; int n; } capture_t;
static void capture(void *user, double x, double y, double radius, double alpha,
                    double r, double g, double b) {
    capture_t *c = user;
    assert(c->n < 128 && radius >= 0 && radius <= 8 && alpha >= 0 && alpha <= 1);
    assert(r == 1 && g == 0 && b == 1);
    c->x[c->n] = x; c->y[c->n++] = y; c->alpha = alpha;
}

/* Same diagonal, sharp turn, diagonal at 125 and 1000 Hz. */
static capture_t trace(int step, double factor) {
    trail_state_t t;
    trail_init(&t, 8, 500, 0, factor, 1, 0, 1, 1);
    for (int ms = 0; ms <= 96; ms += step) {
        double y = ms <= 48 ? ms : 96-ms;
        assert(trail_feed(&t, ms+1-t.pos_x, y-t.pos_y, 1000+ms));
        assert(point(&t, t.count-1)->x == ms+1 && point(&t, t.count-1)->y == y);
    }
    capture_t c = {0}, stopped = {0};
    assert(trail_render(&t, 1096, capture, &c) == 96/(step < 4 ? 4 : step)+1);
    assert(c.x[c.n-1] == t.pos_x && c.y[c.n-1] == t.pos_y);
    assert(!trail_feed(&t, 0, 0, 1120));
    assert(trail_render(&t, 1300, capture, &stopped) == c.n);
    assert(stopped.alpha < c.alpha);
    for (int i = 0; i < c.n; ++i) assert(c.x[i] == stopped.x[i] && c.y[i] == stopped.y[i]);
    assert(point(&t, 48/(step < 4 ? 4 : step))->y == 48 && !trail_cleanup(&t, 1600));
    return c;
}

int main(void) {
    capture_t fast = trace(1, 1), slow = trace(8, 1), raw = trace(1, 0);
    for (int i = 0; i < slow.n; ++i) {
        assert(fabs(fast.x[2*i]-slow.x[i]) < 1e-10);
        assert(fabs(fast.y[2*i]-slow.y[i]) < 1e-10);
    }
    assert(raw.y[12] == 48 && fast.y[12] < 48 && fast.y[12] >= 45);
    assert(fast.x[6] == 25 && fast.y[6] == 24);

    trail_state_t t;
    trail_init(&t, 8, 500, 3, 1, 1, 0, 1, 1);
    assert(!trail_feed(&t, 1, 0, 0) && !trail_feed(&t, 1, 0, 1));
    assert(trail_feed(&t, 1, 0, 2) && trail_feed(&t, 4, -4, 10));
    trail_set_position(&t, 9, -1);
    assert(t.count == 2 && point(&t, 0)->x == 5 && point(&t, 0)->y == 3);
    assert(t.last_sample_x == 9 && t.last_point_ms == 10);
    assert(trail_feed(&t, 4, 0, 8) && t.count == 2 && point(&t, 1)->x == 13);
    capture_t c = {0};
    assert(trail_cleanup(&t, 0) == 2 && trail_render(&t, 0, capture, &c) == 2 && c.alpha == 1);
    t.visible = false;
    assert(!trail_feed(&t, 2, 3, 20) && t.pos_x == 15 && t.pos_y == 2);
    assert(!trail_render(&t, 20, capture, &c) && t.count == 2);
    trail_set_color(&t, .2, .4, .6, .8);
    trail_reanchor(&t, 500, -200);
    assert(!t.visible && t.count == 0 && !t.last_point_ms && !t.head);
    assert(t.r == .2 && t.g == .4 && t.b == .6 && t.a == .8);
    assert(t.pos_x == 500 && t.visual_x == 500 && t.last_sample_x == 500);
    assert(t.pos_y == -200 && t.visual_y == -200 && t.last_sample_y == -200);
    t.visible = true;
    for (int i = 0; i < MAX_TRAIL_POINTS+7; ++i) {
        assert(trail_feed(&t, 3, 0, 4*i)); assert(trail_feed(&t, 3, 0, 4*i));
    }
    assert(t.count == MAX_TRAIL_POINTS && point(&t, 0)->timestamp_ms == 28);
    assert(point(&t, t.count-1)->x == 500+6*(MAX_TRAIL_POINTS+7));
    puts("All trail tests passed");
    return 0;
}
#endif

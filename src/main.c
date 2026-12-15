#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "log.h"
#include "trail.h"
#include "input.h"
#include "capture.h"
#include "focus-source.h"
#include "wlr-focus.h"
#include "wlr-foreign-toplevel-client-protocol.h"
#include "desktop-sensor.h"
#include "wlr-layer-shell-client-protocol.h"
#include "xdg-output-client-protocol.h"
#include <wayland-client.h>
#include <cairo/cairo.h>
#include <math.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/eventfd.h>
#include <sys/epoll.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <limits.h>
#include <ctype.h>
#include <sys/stat.h>
#include <time.h>

FILE *g_log_file = NULL;
int g_log_level = 1;

#define MAX_OUTPUTS 8
#define BUFFER_SLOTS 3

typedef struct { int x, y, w, h; } rect_t; /* surface-local, half-open */

typedef struct {
    struct output *owner;
    rect_t contents;
    struct wl_buffer *buffer;
    void *data;
    int width, height, stride;
    int busy;
} buffer_slot_t;

typedef struct output {
    struct wl_output *wl_output;
    struct zxdg_output_v1 *xdg_output;
    uint32_t registry_name;
    int geometry_x, geometry_y; /* wl_output fallback */
    int pending_x, pending_y, pending_w, pending_h;
    int pending_position, pending_size, have_logical_position, have_logical_size;
    struct wl_surface *surface; /* click-through except while waiting for an actual anchor */
    struct zwlr_layer_surface_v1 *layer_surface;
    desktop_sensor_t sensor;    /* independent desktop layer, never draws the trail */
    int global_x, global_y;
    int width, height;       /* logical render surface dimensions */
    int choose_width, choose_height; /* render configure left these to the client */
    int cursor_width, cursor_height; /* logical cursor layout dimensions */
    int phys_w, phys_h;      /* physical pixel dimensions from mode */
    double scale;
    int configured;
    int removed;            /* marked when compositor removes this output */
    buffer_slot_t buffers[BUFFER_SLOTS];
    int has_committed; /* previous bounds valid at current size */
    int mapped, probe_armed; /* initial buffer submitted / full input requested */
    rect_t committed_bounds;
    struct wl_callback *frame;
    int waiting_for_buffer;
    _Atomic int paced;       /* input worker: next frame/release already wakes this output */
    uint64_t logged_sample, log_since, worst_submit_ms; /* debug-only timing window */
    unsigned measured_frames;
} output_t;

static void cancel_output_frame(output_t *out);

static struct wl_display *display = NULL;
static struct wl_registry *registry = NULL;
static struct wl_compositor *compositor = NULL;
static struct wl_shm *shm = NULL;
static struct wl_region *empty_input_region; /* immutable, shared by all surfaces */
static struct zwlr_layer_shell_v1 *layer_shell = NULL;
static struct zxdg_output_manager_v1 *xdg_outputs;
static uint32_t xdg_outputs_name;
static int registry_ready;
static struct wl_seat *seat = NULL;
static uint32_t seat_registry_name;
static struct wl_pointer *pointer = NULL;

static output_t outputs[MAX_OUTPUTS];
static int num_outputs = 0;

static capture_state_t capture = { .output = -1 }; /* protected by input_mutex */
static int pointer_available;                     /* same lock, for input worker */
static enum zwlr_layer_shell_v1_layer calibration_layer = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
static int legacy_guard_option;
static int foreground_capture = 1;
static int foreground_pending; /* one-shot latch, no deadline; protected by input_mutex */
/* Wayland ordering marker for a switch reported on another socket. */
static struct wl_callback *switch_fence;
static struct { struct wl_surface *surface; wl_fixed_t x, y; } candidate; /* main thread */
/* All focus sources are optional, read-only hints on the dispatch thread. */
static focus_watch_t *native_focus;
static wlr_focus_t *toplevel_focus;
static uint32_t toplevel_global, toplevel_version;
static int toplevel_requested;
/* Integrate evdev even while wl_pointer owns the visible head. On desktop
 * leave, the motion that crossed into a window may already have been read. */
static struct { double x, y; uint64_t stamp; } predicted; /* protected by input_mutex */
static int invalidate_frames; /* protected by input_mutex */
static uint64_t latest_report_ms; /* evdev report represented by the current head */
static struct wl_surface *current_pointer_surface = NULL;

static trail_state_t trail;
static uint64_t start_time_ms = 0;

static struct input_manager *inputs = NULL;
static pthread_mutex_t input_mutex = PTHREAD_MUTEX_INITIALIZER;

static int ctrl_fd = -1;
static int owns_control_socket = 0;
#define MAX_CLIENTS 16
#define MAX_CONTROL_MESSAGE 255
typedef struct {
    int fd;
    size_t used;
    uint64_t connected_ms;
    char message[MAX_CONTROL_MESSAGE + 1];
} control_client_t;
static control_client_t clients[MAX_CLIENTS];
static volatile sig_atomic_t wake_fd = -1;
static _Atomic int running = 1;
static _Atomic int need_redraw = 0;
static _Atomic int restart_requested = 0;
static int outputs_locked = 0;   /* set after initial setup, triggers restart on new outputs */

static int color_cycle_on = 0;
static double cycle_speed = 5.0;
static int trail_style_comet = 1;   /* 1=comet line, 0=dots */

/* wl_output.geometry need not uniquely locate an output. Anchors identify a
 * wl_surface, not a rectangle: never paint a duplicate on an overlapping one. */
static int output_layout_overlaps(const output_t *a, const output_t *b) {
    return !a->removed && !b->removed && a->configured && b->configured &&
           a->global_x < (double)b->global_x + b->cursor_width &&
           b->global_x < (double)a->global_x + a->cursor_width &&
           a->global_y < (double)b->global_y + b->cursor_height &&
           b->global_y < (double)a->global_y + a->cursor_height;
}

static void poke_main(void) {
    uint64_t one = 1;
    ssize_t rc;
    if (wake_fd < 0) return;
    do { rc = write(wake_fd, &one, sizeof(one)); } while (rc < 0 && errno == EINTR);
    /* EAGAIN: an unread wakeup is already pending. */
}

static void wake_redraw(void) {
    if (!atomic_exchange(&need_redraw, 1)) poke_main();
}

static int point_in_output(const output_t *out, double x, double y) {
    int width = out->cursor_width > 0 ? out->cursor_width : out->width;
    int height = out->cursor_height > 0 ? out->cursor_height : out->height;
    if (out->removed || !out->configured || out->width <= 0 || out->height <= 0)
        return 0;
    return x >= (double)out->global_x &&
           x < (double)out->global_x + (double)width &&
           y >= (double)out->global_y &&
           y < (double)out->global_y + (double)height;
}

static int point_in_any_output(double x, double y) {
    for (int i = 0; i < num_outputs; i++)
        if (point_in_output(&outputs[i], x, y)) return 1;
    return 0;
}

/* Keep an edge-clamped estimate infinitesimally inside its output. The
 * compositor permits moving back from an edge, while a strict half-open
 * rectangle would otherwise make the next inward event look invalid too. */
static int nudge_position_inside_outputs(double *x, double *y) {
    if (point_in_any_output(*x, *y)) return 1;
    for (int i = 0; i < num_outputs; i++) {
        output_t *out = &outputs[i];
        int width = out->cursor_width > 0 ? out->cursor_width : out->width;
        int height = out->cursor_height > 0 ? out->cursor_height : out->height;
        double left = out->global_x, right = left + width;
        double top = out->global_y, bottom = top + height;
        if (out->removed || !out->configured || width <= 0 || height <= 0 ||
            *x < left || *x > right || *y < top || *y > bottom)
            continue;
        if (*x >= right) *x = nextafter(right, left);
        if (*y >= bottom) *y = nextafter(bottom, top);
        if (point_in_any_output(*x, *y)) return 1;
    }
    return 0;
}

static int clip_axis(double origin, double delta, double min, double max,
                     double *lo, double *hi) {
    if (fabs(delta) < 1e-12)
        return origin >= min && origin < max;

    double a = (min - origin) / delta;
    double b = (max - origin) / delta;
    if (a > b) { double tmp = a; a = b; b = tmp; }
    if (a > *lo) *lo = a;
    if (b < *hi) *hi = b;
    return *lo <= *hi + 1e-12;
}

/* Return the furthest point along a motion segment that remains in the
 * connected union of output rectangles. A single bounding box is wrong for
 * monitors with different heights: it permits motion through the gap below
 * the shorter monitor. */
static double reachable_output_fraction(double x0, double y0,
                                         double x1, double y1) {
    if (!point_in_any_output(x0, y0)) return 0.0;

    double dx = x1 - x0, dy = y1 - y0;
    double reachable = 0.0;
    for (int pass = 0; pass < MAX_OUTPUTS; pass++) {
        double next = reachable;
        for (int i = 0; i < num_outputs; i++) {
            output_t *out = &outputs[i];
            if (out->removed || !out->configured || out->width <= 0 || out->height <= 0)
                continue;
            int cursor_width = out->cursor_width > 0 ? out->cursor_width : out->width;
            int cursor_height = out->cursor_height > 0 ? out->cursor_height : out->height;
            double lo = 0.0, hi = 1.0;
            if (!clip_axis(x0, dx, out->global_x, (double)out->global_x + cursor_width, &lo, &hi) ||
                !clip_axis(y0, dy, out->global_y, (double)out->global_y + cursor_height, &lo, &hi))
                continue;
            if (lo <= reachable + 1e-9 && hi > next) next = hi;
        }
        if (next <= reachable + 1e-9) break;
        reachable = next;
    }
    if (reachable < 0.0) return 0.0;
    if (reachable > 1.0) return 1.0;
    return reachable;
}

static double clip_motion(double x, double y, double dx, double dy, double *nx, double *ny) {
    double f = reachable_output_fraction(x, y, x + dx, y + dy);
    *nx = x + dx*f; *ny = y + dy*f;
    if (!point_in_any_output(*nx, *ny)) {
        f = fmax(0, f - 1e-6 / fmax(1.0, fmax(fabs(dx), fabs(dy))));
        *nx = x + dx*f; *ny = y + dy*f;
        if (!nudge_position_inside_outputs(nx, ny)) { *nx = x; *ny = y; return 0; }
    }
    return f;
}

static int predict_delta_locked(double dx, double dy, uint64_t event_ms) {
    if (dx == 0.0 && dy == 0.0) return 0;
    double x = predicted.x, y = predicted.y, nx = x + dx, ny = y + dy;
    output_t *active = &outputs[capture.output]; /* caller has a confirmed anchor */
    if (point_in_output(active, x, y) && point_in_output(active, nx, ny)) goto accepted;
    if (!nudge_position_inside_outputs(&x, &y)) return 0;
    if (clip_motion(x, y, dx, dy, &nx, &ny) < 1.0) {
        /* One report contains BOTH axes. Hitting the right edge should not
         * discard a perfectly valid downward component (and vice versa).
         * Follow a reachable edge, not a diagonal through a gap in the layout. */
        double tx, ty, unused;
        clip_motion(nx, ny, dx - (nx - x), 0, &tx, &unused);
        clip_motion(nx, ny, 0, dy - (ny - y), &unused, &ty);
        if (fabs(tx - nx) > fabs(ty - ny)) nx = tx; else ny = ty;
    }
accepted:
    if (fabs(nx - predicted.x) < 1e-12 && fabs(ny - predicted.y) < 1e-12) return 0;
    predicted.x = nx; predicted.y = ny;
    if (event_ms > predicted.stamp) predicted.stamp = event_ms;
    return 1;
}

static int publish_prediction_locked(void) {
    if (!predicted.stamp) return 0;
    latest_report_ms = predicted.stamp;
    predicted.stamp = 0;
    return trail_feed(&trail, predicted.x - trail.pos_x, predicted.y - trail.pos_y,
                      latest_report_ms);
}

static void reset_prediction_locked(double x, double y) {
    predicted.x = x; predicted.y = y; predicted.stamp = 0;
    latest_report_ms = 0;
}

static uint64_t get_time_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void reset_history_locked(double x, double y) {
    trail_reanchor(&trail, x, y);
    reset_prediction_locked(x, y);
    invalidate_frames = 1; /* clear stale pixels even if an old callback is pending */
}

static void forget_position_locked(void) {
    capture_reset(&capture);
    reset_history_locked(trail.pos_x, trail.pos_y);
}

/* A focus event is a hint to measure, never a new pointer coordinate. Drop
 * the old history and fence relative reports until an actual anchor arrives. */
static void start_probe_locked(void) {
    if (!foreground_capture || !trail.visible || !pointer_available) return;
    forget_position_locked();
    foreground_pending = 1;
    atomic_store(&need_redraw, 1);
}

/* A probe is independent of frame callbacks and wl_buffer availability. In
 * particular, a stalled/idle output must not retain a full input region just
 * because it has nothing to draw. The startup region latches with first map. */
static void sync_foreground_inputs(void) {
    pthread_mutex_lock(&input_mutex);
    if (!foreground_capture || !trail.visible || !pointer_available) foreground_pending = 0;
    int pending = foreground_pending;
    pthread_mutex_unlock(&input_mutex);
    int committed = 0;
    for (int i = 0; i < num_outputs; ++i) {
        output_t *o = &outputs[i];
        if (o->removed || !o->surface || !o->layer_surface) continue;
        int arm = pending && o->configured && o->width > 0 && o->height > 0;
        if (arm == o->probe_armed) continue;
        wl_surface_set_input_region(o->surface, arm ? NULL : empty_input_region);
        o->probe_armed = arm;
        if (o->mapped) { wl_surface_commit(o->surface); committed = 1; }
    }
    if (committed && display) (void)wl_display_flush(display); /* main loop handles EAGAIN */
}

static int observe_pointer(struct wl_surface *, wl_fixed_t, wl_fixed_t, int);

static void cancel_switch_fence(void) {
    if (switch_fence) wl_callback_destroy(switch_fence);
    switch_fence = NULL;
    candidate.surface = NULL;
}

static void switch_fence_done(void *data, struct wl_callback *cb, uint32_t serial) {
    (void)data; (void)serial;
    if (cb != switch_fence) return;
    struct wl_surface *sf = candidate.surface;
    wl_fixed_t x = candidate.x, y = candidate.y;
    cancel_switch_fence();
    /* Pre-switch enter/motion can be followed by a queued leave. Only a
     * genuine observation on the STILL focused surface survives the fence.
     * A sync reply without coordinates does nothing: stay armed. */
    if (sf && current_pointer_surface == sf) observe_pointer(sf, x, y, 1);
}
static const struct wl_callback_listener switch_listener = { .done = switch_fence_done };

static void request_switch_locked(void) {
    if (!foreground_capture || !trail.visible || !pointer_available) return;
    /* IPC and Wayland are independent sockets. An old desktop motion (or
     * enter from A→B) may still be in flight when B→C is announced. Queue a
     * marker before the new region commits; no sleep, no timeout. */
    cancel_switch_fence();
    if (display) {
        switch_fence = wl_display_sync(display);
        if (switch_fence && wl_callback_add_listener(switch_fence, &switch_listener, NULL) < 0)
            cancel_switch_fence();
    }
    start_probe_locked();
}

static void native_output_changed(void *user, const char *name) {
    (void)user;
    /* IPC reports keyboard focus, NOT pointer position. Measure on whichever
     * surface the compositor actually enters; do not assume a target/center. */
    pthread_mutex_lock(&input_mutex);
    request_switch_locked();
    pthread_mutex_unlock(&input_mutex);
    LOG_DEBUG("IPC focused output changed: %s", name);
}

static void toplevel_output_changed(void *data) {
    (void)data;
    if (focus_watch_ready(native_focus)) return; /* prefer the more specific notification */
    pthread_mutex_lock(&input_mutex);
    request_switch_locked();
    pthread_mutex_unlock(&input_mutex);
    LOG_DEBUG("Wayland active toplevel changed output; measuring pointer");
}

static void sync_focus_fallback(void) {
    if (!foreground_capture || !registry_ready || !toplevel_version) {
        wlr_focus_destroy(toplevel_focus);
        toplevel_focus = NULL;
        toplevel_requested = 0;
        return;
    }
    /* A healthy native session never needs the toplevel inventory. If a
     * native connection fails, keep a single fallback subscription across
     * reconnects (no re-enumeration or gap); ignore its hints while native
     * IPC is ready. Never repeatedly bind a denied/unavailable manager. */
    if (toplevel_requested || (native_focus && !focus_watch_backing_off(native_focus))) return;
    toplevel_requested = 1;
    toplevel_focus = wlr_focus_bind(registry, toplevel_global, toplevel_version,
                                    toplevel_output_changed, NULL);
    if (!toplevel_focus) LOG_WARN("Cannot subscribe to Wayland output hints; explicit warp still works");
}

static double hue2rgb(double p, double q, double t) {
    if (t < 0.0) t += 1.0; else if (t > 1.0) t -= 1.0;
    if (t < 1.0/6.0) return p + (q - p) * 6.0 * t;
    if (t < 1.0/2.0) return q;
    if (t < 2.0/3.0) return p + (q - p) * (2.0/3.0 - t) * 6.0;
    return p;
}
static void hsl_to_rgb(double h, double s, double l, double *r, double *g, double *b) {
    if (s == 0.0) { *r = *g = *b = l; return; }
    double q = l < 0.5 ? l * (1.0 + s) : l + s - l * s;
    double p = 2.0 * l - q;
    *r = hue2rgb(p, q, h + 1.0/3.0); *g = hue2rgb(p, q, h); *b = hue2rgb(p, q, h - 1.0/3.0);
}

static void update_sensor_extent(output_t *o) {
    /* Both surfaces request all edges and ignore exclusive zones. If the
     * sensor gets a zero configure axis, prefer the full layer extent. */
    desktop_sensor_set_output_size(&o->sensor, o->width > 0 ? o->width : o->cursor_width,
                                   o->height > 0 ? o->height : o->cursor_height);
}

static void set_render_extent_locked(output_t *o, int w, int h) {
    if (o->width == w && o->height == h) return;
    o->width = w; o->height = h;
    o->has_committed = 0;
    cancel_output_frame(o);
    atomic_store(&need_redraw, 1);
}

static void finish_geometry(output_t *o, int core_done, int logical_done);

static void output_geometry(void *data, struct wl_output *wo,
    int32_t x, int32_t y, int32_t pw, int32_t ph,
    int32_t subpixel, const char *make, const char *model, int32_t transform) {
    (void)pw;(void)ph;(void)subpixel;(void)make;(void)model;(void)transform;
    output_t *o = data;
    o->geometry_x = x;
    o->geometry_y = y;
    if (wl_output_get_version(wo) < WL_OUTPUT_DONE_SINCE_VERSION) finish_geometry(o, 1, 0);
}
static void output_mode(void *data, struct wl_output *wo,
    uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
    (void)wo;(void)refresh;
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    output_t *o = data;
    o->phys_w = w; o->phys_h = h;
}
static void output_scale(void *data, struct wl_output *wo, int32_t factor) {
    (void)wo;
    ((output_t *)data)->scale = (double)factor;
}
/* Only the main thread stages events. Publish a complete logical geometry
 * to the input worker at the done event appropriate to the bound version. */
static void finish_geometry(output_t *o, int core_done, int logical_done) {
    if (o->removed) return;
    pthread_mutex_lock(&input_mutex);
    int x = o->global_x, y = o->global_y;
    if (logical_done && o->pending_position) {
        x = o->pending_x; y = o->pending_y;
        o->have_logical_position = 1;
        o->pending_position = 0;
    } else if (core_done && !o->have_logical_position) {
        x = o->geometry_x; y = o->geometry_y;
    }
    if (x != o->global_x || y != o->global_y) {
        if (capture.output == o - outputs)
            reset_history_locked(trail.pos_x + ((double)x - o->global_x),
                                 trail.pos_y + ((double)y - o->global_y));
        o->global_x = x; o->global_y = y;
        atomic_store(&need_redraw, 1);
    }
    if (logical_done && o->pending_size) {
        o->cursor_width = o->pending_w; o->cursor_height = o->pending_h;
        o->have_logical_size = 1;
        o->pending_size = 0;
        if (o->configured)
            set_render_extent_locked(o, o->choose_width ? o->cursor_width : o->width,
                                     o->choose_height ? o->cursor_height : o->height);
        atomic_store(&need_redraw, 1);
    }
    pthread_mutex_unlock(&input_mutex);
    update_sensor_extent(o); /* allocation failure callback can take input_mutex */
}
static void output_done(void *data, struct wl_output *wo) {
    (void)wo;
    output_t *o = data;
    finish_geometry(o, 1, o->xdg_output && zxdg_output_v1_get_version(o->xdg_output) >= 3);
}
static void logical_position(void *data, struct zxdg_output_v1 *xdg, int32_t x, int32_t y) {
    (void)xdg;
    output_t *o = data;
    o->pending_x = x; o->pending_y = y; o->pending_position = 1;
}
static void logical_size(void *data, struct zxdg_output_v1 *xdg, int32_t w, int32_t h) {
    (void)xdg;
    if (w <= 0 || h <= 0) return;
    output_t *o = data;
    o->pending_w = w; o->pending_h = h; o->pending_size = 1;
}
static void logical_done(void *data, struct zxdg_output_v1 *xdg) {
    if (zxdg_output_v1_get_version(xdg) < 3) finish_geometry(data, 0, 1);
}
static void logical_text(void *data, struct zxdg_output_v1 *xdg, const char *text) {
    (void)data; (void)xdg; (void)text;
}
static const struct zxdg_output_v1_listener logical_listener = {
    .logical_position = logical_position, .logical_size = logical_size,
    .done = logical_done, .name = logical_text, .description = logical_text,
};
static void bind_logical_outputs(void) {
    if (!registry_ready || !xdg_outputs) return;
    for (int i = 0; i < num_outputs; i++) {
        output_t *o = &outputs[i];
        if (o->removed || o->xdg_output) continue;
        /* xdg-output v3 ends a batch with wl_output.done (core v2+). */
        if (zxdg_output_manager_v1_get_version(xdg_outputs) >= 3 &&
            wl_output_get_version(o->wl_output) < WL_OUTPUT_DONE_SINCE_VERSION) continue;
        o->xdg_output = zxdg_output_manager_v1_get_xdg_output(xdg_outputs, o->wl_output);
        if (o->xdg_output) zxdg_output_v1_add_listener(o->xdg_output, &logical_listener, o);
    }
}
static void output_name(void *d, struct wl_output *o, const char *n) { (void)d;(void)o;(void)n; }
static void output_desc(void *d, struct wl_output *o, const char *s) { (void)d;(void)o;(void)s; }
static const struct wl_output_listener output_listener = {
    .geometry = output_geometry, .mode = output_mode, .done = output_done,
    .scale = output_scale, .name = output_name, .description = output_desc,
};

static int observe_pointer(struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy, int enter) {
    if (surface == candidate.surface) candidate.surface = NULL; /* motion supersedes the old point */
    for (int i = 0; surface && i < num_outputs; i++) {
        output_t *o = &outputs[i];
        if (o->removed) continue;
        int upper = surface == o->surface;
        if (upper) {
            if (!o->mapped || !o->probe_armed) return 0; /* normal overlay / stale event */
        } else if (surface != o->sensor.surface || !o->sensor.mapped || !o->sensor.enabled)
            continue;
        double lx = wl_fixed_to_double(sx), ly = wl_fixed_to_double(sy);
        /* An implicit grab may report motion outside this output. */
        if (lx < 0 || ly < 0 || lx >= (upper ? o->width : o->sensor.width) ||
                                ly >= (upper ? o->height : o->sensor.height)) return 0;
        double x = o->global_x + lx, y = o->global_y + ly;
        pthread_mutex_lock(&input_mutex);
        uint64_t now = get_time_ms();
        int pending = foreground_pending;
        int accepted = trail.visible && pointer_available && (!upper || (foreground_capture && pending));
        if (accepted && pending && switch_fence) {
            candidate.surface = surface; candidate.x = sx; candidate.y = sy;
            pthread_mutex_unlock(&input_mutex);
            return 1; /* track focus until all events preceding the switch have been dispatched */
        }
        if (accepted) {
            int prev = capture.output;
            int ambiguous = prev >= 0 && output_layout_overlaps(&outputs[prev], o);
            double dx = x - predicted.x, dy = y - predicted.y;
            int hard = capture_observe(&capture, i, enter, dx, dy, ambiguous, now);
            if (hard) reset_history_locked(x, y);
            else {
                if (enter) trail_set_position(&trail, x, y); /* small calibration */
                else trail_feed(&trail, x - trail.pos_x, y - trail.pos_y, now);
                reset_prediction_locked(x, y); /* discard already-observed evdev movement */
            }
            foreground_pending = 0; /* a real upper OR background observation completes the request */
            if (upper) capture_leave(&capture); /* one sample; immediately resume evdev */
            atomic_store(&need_redraw, 1);
            if (enter || hard)
                LOG_DEBUG("Pointer anchor: output=%d local=(%.1f,%.1f) previous_output=%d error=(%.1f,%.1f) %s source=%s",
                          i, lx, ly, prev, prev >= 0 ? dx : 0, prev >= 0 ? dy : 0,
                          hard ? "reset" : "correction", upper ? "probe" : "desktop");
        }
        pthread_mutex_unlock(&input_mutex);
        if (pending || upper) sync_foreground_inputs(); /* release before rendering */
        return accepted;
    }
    return 0;
}

static void sync_desktop_inputs(int enabled) {
    /* This passive desktop path stays enabled during a foreground probe. */
    for (int i = 0; i < num_outputs; i++)
        desktop_sensor_set_enabled(&outputs[i].sensor, enabled);
}

static void end_absolute_motion(void) {
    pthread_mutex_lock(&input_mutex);
    if (capture.desktop_focus) {
        capture_leave(&capture);
        if (publish_prediction_locked()) atomic_store(&need_redraw, 1);
    }
    pthread_mutex_unlock(&input_mutex);
}
static void ptr_enter(void *data, struct wl_pointer *p,
    uint32_t serial, struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
    (void)data;(void)p;(void)serial;
    for (int i = 0; surface && i < num_outputs; i++) {
        if (surface != outputs[i].surface) continue;
        if (!outputs[i].probe_armed) return; /* queued enter after disarm */
        current_pointer_surface = surface; /* an in-bounds motion may follow an invalid enter */
        observe_pointer(surface, sx, sy, 1);
        return;
    }
    if (observe_pointer(surface, sx, sy, 1)) current_pointer_surface = surface;
    else { current_pointer_surface = NULL; end_absolute_motion(); }
}
static void ptr_leave(void *d,struct wl_pointer *p,uint32_t s,struct wl_surface *sf){
    (void)d;(void)p;(void)s;
    if (candidate.surface == sf) candidate.surface = NULL;
    if (current_pointer_surface != sf) return;
    current_pointer_surface = NULL;
    end_absolute_motion();
}
static void ptr_motion(void *d,struct wl_pointer *p,uint32_t t,wl_fixed_t sx,wl_fixed_t sy){
    (void)d;(void)p;(void)t;
    /* Keep the focus identity across out-of-bounds grab motion; a later
     * in-bounds motion can anchor again without another enter. */
    if (current_pointer_surface && !observe_pointer(current_pointer_surface, sx, sy, 0))
        end_absolute_motion();
}
static void ptr_button(void *d,struct wl_pointer *p,uint32_t s,uint32_t t,uint32_t b,uint32_t st){(void)d;(void)p;(void)s;(void)t;(void)b;(void)st;}
static void ptr_axis(void *d,struct wl_pointer *p,uint32_t t,uint32_t a,wl_fixed_t v){(void)d;(void)p;(void)t;(void)a;(void)v;}
static void ptr_frame(void *d,struct wl_pointer *p){(void)d;(void)p;}
static const struct wl_pointer_listener pointer_listener = {
    .enter=ptr_enter,.leave=ptr_leave,.motion=ptr_motion,.button=ptr_button,.axis=ptr_axis,.frame=ptr_frame,
};

static void destroy_pointer(void) {
    if (!pointer) return;
    if (wl_pointer_get_version(pointer) >= WL_POINTER_RELEASE_SINCE_VERSION)
        wl_pointer_release(pointer);
    else wl_pointer_destroy(pointer);
    pointer = NULL;
    current_pointer_surface = NULL;
}

static void seat_caps(void *data, struct wl_seat *s, uint32_t caps) {
    (void)data;
    if (!!(caps & WL_SEAT_CAPABILITY_POINTER) == !!pointer) return;
    if (caps & WL_SEAT_CAPABILITY_POINTER) {
        pointer = wl_seat_get_pointer(s);
        if (pointer) wl_pointer_add_listener(pointer, &pointer_listener, NULL);
    } else destroy_pointer();
    pthread_mutex_lock(&input_mutex);
    pointer_available = pointer != NULL;
    cancel_switch_fence();
    foreground_pending = 0;
    forget_position_locked();
    if (pointer_available && outputs_locked) start_probe_locked();
    atomic_store(&need_redraw, 1);
    pthread_mutex_unlock(&input_mutex);
    sync_foreground_inputs(); /* seat loss must also disarm an idle output */
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d;(void)s;(void)n; }
static const struct wl_seat_listener seat_listener = { .capabilities = seat_caps, .name = seat_name };

/* Preserve the existing restart path for topology additions, not pointer warps. */
static void request_restart(const char *reason) {
    if (atomic_exchange(&restart_requested, 1)) {
        atomic_store(&running, 0);
        return;
    }
    LOG_INFO("Restart requested: %s", reason);
    atomic_store(&running, 0);
}

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
    const char *interface, uint32_t version) {
    (void)data;
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    }
    else if (strcmp(interface, wl_shm_interface.name) == 0)
        shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, version < 3 ? version : 3);
    }
    else if (!strcmp(interface, zwlr_foreign_toplevel_manager_v1_interface.name) && !toplevel_version) {
        /* Bind only after all wl_outputs, and only when native IPC isn't ready. */
        toplevel_global = name;
        toplevel_version = version;
    }
    else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0 && !xdg_outputs) {
        xdg_outputs = wl_registry_bind(reg, name, &zxdg_output_manager_v1_interface,
                                       version < 3 ? version : 3);
        xdg_outputs_name = name;
        bind_logical_outputs();
    }
    else if (strcmp(interface, wl_output_interface.name) == 0) {
        if (num_outputs < MAX_OUTPUTS) {
            if (outputs_locked) {
                if (atomic_load(&running)) request_restart("new output detected");
                return;
            }
            struct wl_output *o = wl_registry_bind(reg, name, &wl_output_interface, version < 3 ? version : 3);
            memset(&outputs[num_outputs], 0, sizeof(output_t));
            wl_output_add_listener(o, &output_listener, &outputs[num_outputs]);
            outputs[num_outputs].wl_output = o;
            outputs[num_outputs].registry_name = name;
            outputs[num_outputs].scale = 1.0;
            num_outputs++;
            bind_logical_outputs();
        }
    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        if (!seat) {
            seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 3 ? version : 3);
            seat_registry_name = name;
            wl_seat_add_listener(seat, &seat_listener, NULL);
        }
    }
}
static void retire_output(int i) {
    output_t *o = &outputs[i];
    wlr_focus_forget_output(toplevel_focus, o->wl_output);
    cancel_output_frame(o);
    if (current_pointer_surface == o->sensor.surface || current_pointer_surface == o->surface)
        current_pointer_surface = NULL;
    if (candidate.surface == o->sensor.surface || candidate.surface == o->surface)
        candidate.surface = NULL;
    desktop_sensor_destroy(&o->sensor);
    /* Destroying the retired surface also drops a pending full input region. */
    if (o->layer_surface) zwlr_layer_surface_v1_destroy(o->layer_surface);
    if (o->surface) wl_surface_destroy(o->surface);
    o->layer_surface = NULL; o->surface = NULL;
    o->probe_armed = o->mapped = 0;
    pthread_mutex_lock(&input_mutex);
    o->removed = 1;
    o->configured = 0;
    if (capture.output == i) forget_position_locked();
    atomic_store(&need_redraw, 1);
    pthread_mutex_unlock(&input_mutex);
}

static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data;(void)reg;
    if (seat && name == seat_registry_name) {
        seat_caps(NULL, seat, 0);
        wl_seat_destroy(seat);
        seat = NULL;
        return;
    }
    if (toplevel_version && name == toplevel_global) {
        toplevel_version = 0;
        sync_focus_fallback();
        return;
    }
    if (xdg_outputs && name == xdg_outputs_name) {
        zxdg_output_manager_v1_destroy(xdg_outputs); /* children remain valid */
        xdg_outputs = NULL;
        return;
    }
    for (int i = 0; i < num_outputs; i++) {
        if (outputs[i].wl_output && outputs[i].registry_name == name) {
            retire_output(i);
            LOG_INFO("Output %d removed", i);
            return;
        }
    }
}
static const struct wl_registry_listener registry_listener = { .global=registry_global, .global_remove=registry_global_remove };

static void layer_surface_configure(void *data, struct zwlr_layer_surface_v1 *s,
    uint32_t serial, uint32_t w, uint32_t h) {
    (void)data; zwlr_layer_surface_v1_ack_configure(s, serial);
    for (int i = 0; i < num_outputs; i++)
        if (outputs[i].layer_surface == s) {
            output_t *o = &outputs[i];
            if (o->removed) return;
            if (w > INT_MAX || h > INT_MAX) { retire_output(i); return; }
            pthread_mutex_lock(&input_mutex);
            o->choose_width = !w; o->choose_height = !h;
            set_render_extent_locked(o, w ? (int)w : o->cursor_width,
                                     h ? (int)h : o->cursor_height);
            o->configured = 1;
            if (!o->have_logical_size) {
                o->cursor_width = o->width; o->cursor_height = o->height;
            }
            LOG_INFO("Output %d: logical=%dx%d phys=%dx%d scale=%.2f", i,
                     o->cursor_width, o->cursor_height, o->phys_w, o->phys_h, o->scale);
            pthread_mutex_unlock(&input_mutex);
            update_sensor_extent(o);
            return;
        }
}
static void layer_surface_closed(void *data, struct zwlr_layer_surface_v1 *s) {
    (void)data;
    for (int i = 0; i < num_outputs; i++) {
        if (outputs[i].layer_surface == s) {
            retire_output(i);
            LOG_INFO("Layer surface %d closed, destroyed", i);
            return;
        }
    }
    zwlr_layer_surface_v1_destroy(s);
}
static const struct zwlr_layer_surface_v1_listener layer_surface_listener = { .configure=layer_surface_configure, .closed=layer_surface_closed };

static void desktop_sensor_lost(void *data) {
    output_t *o = data;
    if (current_pointer_surface == o->sensor.surface) current_pointer_surface = NULL;
    if (candidate.surface == o->sensor.surface) candidate.surface = NULL;
    pthread_mutex_lock(&input_mutex);
    if (capture.output == o - outputs) forget_position_locked();
    atomic_store(&need_redraw, 1);
    pthread_mutex_unlock(&input_mutex);
    LOG_WARN("Desktop calibration unavailable on output %td", o-outputs);
}

/* Start click-through: only a pending startup/switch request may arm the
 * render overlay. Ordinary calibration stays on its separate desktop layer. */
static int create_output_surfaces(output_t *out) {
    if (!empty_input_region) return 0;
    out->surface = wl_compositor_create_surface(compositor);
    if (!out->surface) return 0;
    out->layer_surface = zwlr_layer_shell_v1_get_layer_surface(layer_shell, out->surface,
        out->wl_output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "mouse-trail");
    if (!out->layer_surface || zwlr_layer_surface_v1_add_listener(out->layer_surface,
                                        &layer_surface_listener, out) < 0) return 0;
    zwlr_layer_surface_v1_set_anchor(out->layer_surface, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(out->layer_surface, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(out->layer_surface,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_set_input_region(out->surface, empty_input_region);
    wl_surface_commit(out->surface); /* unbuffered until configured */
    if (!desktop_sensor_create(&out->sensor, compositor, shm, layer_shell, out->wl_output,
            empty_input_region, calibration_layer, trail.visible && pointer_available,
            desktop_sensor_lost, out)) return 0;
    update_sensor_extent(out);
    return 1;
}

static void cancel_output_frame(output_t *out) {
    if (out->frame) wl_callback_destroy(out->frame);
    out->frame = NULL;
    out->waiting_for_buffer = 0;
    atomic_store(&out->paced, 0);
}

static void frame_done(void *data, struct wl_callback *callback, uint32_t time) {
    (void)time;
    output_t *out = data;
    wl_callback_destroy(callback);
    out->frame = NULL;
    atomic_store(&out->paced, 0);
    atomic_store(&need_redraw, 1); /* Re-evaluate even after expiry to clear once. */
}
static const struct wl_callback_listener frame_listener = { .done = frame_done };

static void buffer_released(void *data, struct wl_buffer *buffer) {
    (void)buffer;
    buffer_slot_t *slot = data;
    slot->busy = 0;
    if (slot->owner->waiting_for_buffer) {
        slot->owner->waiting_for_buffer = 0;
        atomic_store(&slot->owner->paced, 0);
        atomic_store(&need_redraw, 1);
    }
}
static const struct wl_buffer_listener buffer_listener = { .release = buffer_released };

static void destroy_buffer_slot(buffer_slot_t *slot) {
    if (slot->buffer) wl_buffer_destroy(slot->buffer);
    if (slot->data) munmap(slot->data, (size_t)slot->stride * slot->height);
    memset(slot, 0, sizeof(*slot));
}

static int create_buffer_slot(buffer_slot_t *slot, int w, int h) {
    if (w <= 0 || h <= 0 || w > INT32_MAX / 4 || h > INT32_MAX / (w * 4))
        return 0;
    int stride = w * 4, size = stride * h;
    int fd = memfd_create("mouse-trail", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, size) < 0) { close(fd); return 0; }
    void *data = mmap(NULL, (size_t)size, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return 0; }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    close(fd);
    if (!pool) { munmap(data, (size_t)size); return 0; }
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!buffer) { munmap(data, (size_t)size); return 0; }
    /* Extending a fresh memfd zero-initializes every pixel, including on resize. */
    slot->contents = (rect_t){0};
    slot->buffer = buffer;
    slot->data = data;
    slot->width = w; slot->height = h; slot->stride = stride;
    wl_buffer_add_listener(buffer, &buffer_listener, slot);
    return 1;
}

static buffer_slot_t *acquire_buffer_slot(output_t *out) {
    for (int i = 0; i < BUFFER_SLOTS; i++) {
        buffer_slot_t *slot = &out->buffers[i];
        if (slot->busy) continue; /* compositor still reading the old contents */
        if (slot->buffer && (slot->width != out->width || slot->height != out->height))
            destroy_buffer_slot(slot);
        if (!slot->buffer && !create_buffer_slot(slot, out->width, out->height))
            return NULL;
        slot->owner = out;
        return slot;
    }
    out->waiting_for_buffer = 1; /* Only a wl_buffer.release can make progress. */
    atomic_store(&out->paced, 1);
    return NULL;
}

typedef struct { cairo_t *cr; double px, py; int has; } comet_ctx_t;

static void draw_trail_point(void *user, double x, double y, double radius,
    double alpha, double r, double g, double b) {
    comet_ctx_t *ctx = (comet_ctx_t*)user;
    cairo_set_source_rgba(ctx->cr, r, g, b, alpha);
    if (trail_style_comet && ctx->has) {
        cairo_set_line_width(ctx->cr, radius * 2.0);
        cairo_move_to(ctx->cr, ctx->px, ctx->py);
        cairo_line_to(ctx->cr, x, y);
        cairo_stroke(ctx->cr);
    } else {
        cairo_arc(ctx->cr, x, y, radius, 0.0, 2.0*M_PI);
        cairo_fill(ctx->cr);
    }
    ctx->px = x; ctx->py = y; ctx->has = 1;
}

static rect_t rect_union(rect_t a, rect_t b) {
    if (!a.w) return b;
    if (!b.w) return a;
    int x = a.x < b.x ? a.x : b.x, y = a.y < b.y ? a.y : b.y;
    int r = a.x+a.w > b.x+b.w ? a.x+a.w : b.x+b.w;
    int d = a.y+a.h > b.y+b.h ? a.y+a.h : b.y+b.h;
    return (rect_t){x, y, r-x, d-y};
}

/* Test each primitive separately: a gap between dots is not a comet stroke. */
static rect_t primitive_bounds(const output_t *out, double ax, double ay,
                               double bx, double by, double pad) {
    /* Usual multi-monitor case: reject both endpoints on the same side. */
    if ((ax <= -pad && bx <= -pad) || (ax >= out->width+pad && bx >= out->width+pad) ||
        (ay <= -pad && by <= -pad) || (ay >= out->height+pad && by >= out->height+pad))
        return (rect_t){0};
    double l = fmax(0, floor(fmin(ax,bx)-pad)), t = fmax(0, floor(fmin(ay,by)-pad));
    double r = fmin(out->width, ceil(fmax(ax,bx)+pad));
    double b = fmin(out->height, ceil(fmax(ay,by)+pad));
    if (l >= r || t >= b) return (rect_t){0};
    /* The projection normal to a diagonal may separate it from the padded
     * output even when its axis-aligned bounding box overlaps the output. */
    double dx = bx-ax, dy = by-ay, hw = out->width*0.5, hh = out->height*0.5;
    if (fabs(dx*(hh-ay) - dy*(hw-ax)) > fabs(dx)*(hh+pad) + fabs(dy)*(hw+pad))
        return (rect_t){0};
    return (rect_t){(int)l, (int)t, (int)(r-l), (int)(b-t)};
}

static rect_t trail_bounds(const output_t *out, const trail_state_t *state, uint64_t now) {
    rect_t bounds = {0};
    if (!state->visible || state->a <= 0 || !state->count || !state->max_age_ms) return bounds;
    int has = 0;
    /* Account for antialiasing and the bounded corner rounding in trail_render. */
    double px = 0, py = 0;
    double pad = state->max_radius + 2.0 + TRAIL_SMOOTH_MAX_OFFSET*state->smooth_factor;
    for (int i = 0; i <= state->count; ++i) {
        double x = state->pos_x, y = state->pos_y; /* raw cursor head */
        if (i < state->count) {
            const trail_point_t *pt = &state->points[(state->head+i) % MAX_TRAIL_POINTS];
            if (now > pt->timestamp_ms && now - pt->timestamp_ms > state->max_age_ms) continue;
            x = pt->x; y = pt->y;
        } else if (!has) break;
        x -= out->global_x; y -= out->global_y;
        int connect = trail_style_comet && has;
        bounds = rect_union(bounds, primitive_bounds(out, connect ? px : x,
                            connect ? py : y, x, y, pad));
        px = x; py = y; has = 1;
    }
    return bounds;
}

static void paint_slot(buffer_slot_t *slot, const output_t *out,
                       const trail_state_t *state, uint64_t now, rect_t bounds) {
    /* All pixels outside this particular slot's contents are already zero.
     * The compositor's previous commit can refer to a different slot. */
    rect_t old = slot->contents;
    for (int y = old.y; y < old.y+old.h; ++y)
        memset((char *)slot->data + (size_t)y*slot->stride + old.x*4, 0, (size_t)old.w*4);
    slot->contents = bounds;
    if (!bounds.w) return;
    cairo_surface_t *cs = cairo_image_surface_create_for_data(
        slot->data, CAIRO_FORMAT_ARGB32, slot->width, slot->height, slot->stride);
    cairo_t *cr = cairo_create(cs);
    cairo_rectangle(cr, bounds.x, bounds.y, bounds.w, bounds.h);
    cairo_clip(cr);
    cairo_translate(cr, -(double)out->global_x, -(double)out->global_y);
    comet_ctx_t ctx = { cr, 0, 0, 0 };
    int rendered = trail_render(state, now, draw_trail_point, &ctx);
    if (rendered > 0) {
        /* Smooth only the tail. Keep the head on the real cursor while giving
         * it the same age-based fade as the newest sample after a stop. */
        int latest = (state->head + state->count - 1) % MAX_TRAIL_POINTS;
        uint64_t stamp = state->points[latest].timestamp_ms;
        double age = now > stamp ? fmin(1.0, (double)(now-stamp)/state->max_age_ms) : 0;
        double alpha = state->a * (1.0 - age * age * age);
        double radius = state->max_radius * (1.0 - age) * (1.0 - age);
        if (trail_style_comet && ctx.has) {
            cairo_set_source_rgba(cr, state->r, state->g, state->b, alpha);
            cairo_set_line_width(cr, radius * 2.0);
            cairo_move_to(cr, ctx.px, ctx.py);
            cairo_line_to(cr, state->pos_x, state->pos_y);
            cairo_stroke(cr);
        }
        cairo_set_source_rgba(cr, state->r, state->g, state->b, alpha);
        cairo_arc(cr, state->pos_x, state->pos_y, radius, 0, 2 * M_PI);
        cairo_fill(cr);
    }
    cairo_destroy(cr); cairo_surface_destroy(cs);
}

static int output_can_render(const output_t *out) {
    return !out->removed && out->configured && out->surface && out->width > 0 &&
           out->height > 0 && !out->frame && !out->waiting_for_buffer;
}

static void render_output(output_t *out, const trail_state_t *state, uint64_t report_ms) {
    if (!output_can_render(out)) return;
    uint64_t now = get_time_ms();
    rect_t next = trail_bounds(out, state, now);
    rect_t damage = out->has_committed ? rect_union(out->committed_bounds, next)
                                       : (rect_t){0, 0, out->width, out->height};
    if (!damage.w) return;
    buffer_slot_t *slot = acquire_buffer_slot(out);
    if (!slot) return;
    paint_slot(slot, out, state, now, next);
    wl_surface_attach(out->surface, slot->buffer, 0, 0);
    /* Buffers are in surface logical units, with no buffer transform or viewport. */
    if (wl_surface_get_version(out->surface) >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION)
        wl_surface_damage_buffer(out->surface, damage.x, damage.y, damage.w, damage.h);
    else wl_surface_damage(out->surface, damage.x, damage.y, damage.w, damage.h);
    if (next.w) {
        out->frame = wl_surface_frame(out->surface);
        if (out->frame) {
            wl_callback_add_listener(out->frame, &frame_listener, out);
            atomic_store(&out->paced, 1);
        }
    }
    slot->busy = 1;
    wl_surface_commit(out->surface);
    out->mapped = out->has_committed = 1;
    out->committed_bounds = next;
    /* Client submission, NOT scanout/presentation. Don't count fade-only frames. */
    if (g_log_level <= 0 && next.w && report_ms && report_ms != out->logged_sample &&
        point_in_output(out, state->pos_x, state->pos_y)) {
        uint64_t submitted = get_time_ms();
        uint64_t lag = submitted > report_ms ? submitted - report_ms : 0;
        out->logged_sample = report_ms;
        out->measured_frames++;
        if (lag > out->worst_submit_ms) out->worst_submit_ms = lag;
        if (submitted - out->log_since >= 1000) {
            LOG_DEBUG("output=%td evdev-to-commit: max=%llums over %u new frames", out-outputs,
                      (unsigned long long)out->worst_submit_ms, out->measured_frames);
            out->log_since = submitted;
            out->measured_frames = 0;
            out->worst_submit_ms = 0;
        }
    }
}

static void render_all(void) {
    int i = 0;
    while (i < num_outputs && !output_can_render(&outputs[i])) ++i;
    if (i == num_outputs) return; /* callbacks/releases will snapshot the latest input */
    trail_state_t snapshot;
    pthread_mutex_lock(&input_mutex);
    snapshot = trail;
    int active = capture.output;
    uint64_t report_ms = latest_report_ms;
    pthread_mutex_unlock(&input_mutex);
    static const trail_state_t empty = {0};
    for (; i < num_outputs; i++) {
        int suppress = active >= 0 && active < num_outputs && i != active &&
            output_layout_overlaps(&outputs[active], &outputs[i]);
        render_output(&outputs[i], suppress ? &empty : &snapshot, report_ms);
    }
}

static int parse_number(const char *s, double min, double max, double *value) {
    if (!s || !*s) return 0;
    char *end;
    errno = 0;
    double v = strtod(s, &end);
    if (end == s || *end || errno || !isfinite(v) || v < min || v > max) return 0;
    *value = v;
    return 1;
}

static int parse_duration(const char *s, uint64_t *value) {
    if (!s || !*s || *s == '-') return 0;
    char *end;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (end == s || *end || errno || v == 0 || v > UINT32_MAX) return 0;
    *value = (uint64_t)v;
    return 1;
}

static int parse_color(const char *text, double *r, double *g, double *b) {
    const char *s = text && *text == '#' ? text + 1 : text;
    if (!s || strlen(s) != 6) return 0;
    for (int i = 0; i < 6; i++) if (!isxdigit((unsigned char)s[i])) return 0;
    unsigned int ri, gi, bi;
    if (sscanf(s, "%2x%2x%2x", &ri, &gi, &bi) != 3) return 0;
    *r = ri / 255.0; *g = gi / 255.0; *b = bi / 255.0;
    return 1;
}

static int handle_control_msg(const char *msg) {
    double value, r, g, b;
    uint64_t duration;
    if (strncmp(msg, "color ", 6) == 0) {
        if (!parse_color(msg + 6, &r, &g, &b)) return 0;
        trail_set_color_rgb(&trail, r, g, b);
    } else if (strcmp(msg, "color-cycle on") == 0) color_cycle_on = 1;
    else if (strcmp(msg, "color-cycle off") == 0) color_cycle_on = 0;
    else if (strncmp(msg, "width ", 6) == 0) {
        if (!parse_number(msg + 6, 0.01, 1000.0, &value)) return 0;
        trail.max_radius = value;
    } else if (strncmp(msg, "speed ", 6) == 0) {
        if (!parse_duration(msg + 6, &duration)) return 0;
        trail.max_age_ms = duration;
    } else if (strncmp(msg, "alpha ", 6) == 0) {
        if (!parse_number(msg + 6, 0.0, 1.0, &value)) return 0;
        trail.a = value;
    } else if (strcmp(msg, "show") == 0) {
        if (!trail.visible) forget_position_locked();
        trail.visible = true;
    } else if (strcmp(msg, "warp") == 0) {
        if (foreground_capture) request_switch_locked();
        else forget_position_locked(); /* passive-only opt-out */
    } else if (strcmp(msg, "hide") == 0) {
        trail.visible = false;
        cancel_switch_fence();
        foreground_pending = 0;
        forget_position_locked();
    } else return 0;
    atomic_store(&need_redraw, 1);
    return 1;
}

static int setup_control_socket(const char *path) {
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof(addr.sun_path)) {
        LOG_ERROR("Control socket path is too long: %s", path);
        return -1;
    }
    strcpy(addr.sun_path, path);
    ctrl_fd = socket(AF_UNIX, SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC, 0);
    if (ctrl_fd < 0) return -1;
    mode_t old_umask = umask(0077);
    int rc = bind(ctrl_fd, (struct sockaddr *)&addr, sizeof(addr));
    int saved_errno = errno;
    umask(old_umask);
    if (rc < 0 && saved_errno == EADDRINUSE) {
        struct stat st;
        int probe = socket(AF_UNIX, SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC, 0);
        if (probe < 0) goto fail;
        int connected = connect(probe, (struct sockaddr *)&addr, sizeof(addr));
        int probe_errno = errno;
        close(probe);
        if (connected == 0 || probe_errno == EINPROGRESS || probe_errno == EAGAIN) {
            LOG_ERROR("Another mouse-trail owns %s", path);
            goto fail;
        }
        if (probe_errno != ECONNREFUSED && probe_errno != ENOENT) {
            LOG_ERROR("Unable to verify whether control socket is stale: %s", path);
            goto fail;
        }
        if (lstat(path, &st) < 0 || !S_ISSOCK(st.st_mode) || st.st_uid != geteuid() ||
            unlink(path) < 0) {
            LOG_ERROR("Refusing to remove existing control path: %s", path);
            goto fail;
        }
        old_umask = umask(0077);
        rc = bind(ctrl_fd, (struct sockaddr *)&addr, sizeof(addr));
        saved_errno = errno;
        umask(old_umask);
    }
    if (rc < 0 || listen(ctrl_fd, MAX_CLIENTS) < 0) {
        LOG_ERROR("Control socket setup failed: %s", strerror(rc < 0 ? saved_errno : errno));
        if (rc == 0) unlink(path);
        goto fail;
    }
    owns_control_socket = 1;
    return 0;
fail:
    close(ctrl_fd); ctrl_fd = -1;
    return -1;
}

static void close_control_client(int epfd, control_client_t *client) {
    epoll_ctl(epfd, EPOLL_CTL_DEL, client->fd, NULL);
    close(client->fd);
    client->fd = -1;
    client->used = 0;
}

static void finish_control_client(int epfd, control_client_t *client, int complete) {
    int ok = 0;
    if (complete && client->used) {
        client->message[client->used] = '\0';
        char *newline = strchr(client->message, '\n');
        if (newline) *newline = '\0';
        pthread_mutex_lock(&input_mutex);
        ok = handle_control_msg(client->message);
        pthread_mutex_unlock(&input_mutex);
        if (ok && (!strcmp(client->message, "hide") || !strcmp(client->message, "warp")))
            sync_foreground_inputs();
    }
    const char *response = ok ? "OK\n" : "ERR\n";
    (void)send(client->fd, response, strlen(response), MSG_NOSIGNAL | MSG_DONTWAIT);
    close_control_client(epfd, client);
}

static void accept_control_clients(int epfd) {
    for (;;) {
        int fd = accept4(ctrl_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                LOG_WARN("Control accept failed: %s", strerror(errno));
            return;
        }
        int index = 0;
        while (index < MAX_CLIENTS && clients[index].fd >= 0) index++;
        if (index == MAX_CLIENTS) { close(fd); continue; }
        control_client_t *client = &clients[index];
        client->fd = fd;
        client->used = 0;
        client->connected_ms = get_time_ms();
        struct epoll_event event = { .events = EPOLLIN | EPOLLRDHUP,
                                     .data.fd = fd };
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &event) < 0)
            close_control_client(epfd, client);
    }
}

static void read_control_client(int epfd, control_client_t *client) {
    for (;;) {
        ssize_t n = recv(client->fd, client->message + client->used,
                         MAX_CONTROL_MESSAGE - client->used, 0);
        if (n > 0) {
            client->used += (size_t)n;
            client->connected_ms = get_time_ms();
            if (memchr(client->message, '\n', client->used)) {
                finish_control_client(epfd, client, 1);
                return;
            }
            if (client->used == MAX_CONTROL_MESSAGE) {
                finish_control_client(epfd, client, 0);
                return;
            }
        } else if (n == 0) {
            finish_control_client(epfd, client, 1);
            return;
        } else if (errno == EINTR) continue;
        else if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        else { close_control_client(epfd, client); return; }
    }
}

static void input_motion(void *user, double dx, double dy, int normalized,
                         uint64_t event_ms) {
    (void)user;
    if (!atomic_load(&running)) return;
    pthread_mutex_lock(&input_mutex);
    if (trail.visible && pointer_available && capture_accept_report(&capture, event_ms)) {
        if (normalized) {
            const output_t *out = &outputs[capture.output];
            dx *= out->cursor_width > 0 ? out->cursor_width : out->width;
            dy *= out->cursor_height > 0 ? out->cursor_height : out->height;
        }
        if (predict_delta_locked(dx, dy, event_ms) && !capture.desktop_focus &&
            publish_prediction_locked()) {
            /* Don't wake at mouse polling frequency when already frame-paced. */
            int i = capture.output;
            if (!point_in_output(&outputs[i], trail.pos_x, trail.pos_y)) {
                for (i = 0; i < num_outputs; i++)
                    if (point_in_output(&outputs[i], trail.pos_x, trail.pos_y)) break;
            }
            if (i == num_outputs || !atomic_load(&outputs[i].paced)) wake_redraw();
        }
    }
    pthread_mutex_unlock(&input_mutex);
}

static void input_desync(void *user) {
    (void)user;
    if (!atomic_load(&running)) return;
    pthread_mutex_lock(&input_mutex);
    if (trail.visible && pointer_available && capture.output >= 0) {
        forget_position_locked();
        wake_redraw();
    }
    pthread_mutex_unlock(&input_mutex);
}

static int send_control_cmd(const char *sock, const char *cmd) {
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    size_t len = strlen(cmd);
    if (strlen(sock) >= sizeof(addr.sun_path) || len == 0 || len >= MAX_CONTROL_MESSAGE)
        return 1;
    strcpy(addr.sun_path, sock);
    int fd = socket(AF_UNIX, SOCK_STREAM|SOCK_CLOEXEC, 0);
    if (fd < 0) return 1;
    struct timeval timeout = { .tv_sec = 2 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { close(fd); return 1; }
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, cmd + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return 1; }
        sent += (size_t)n;
    }
    if (shutdown(fd, SHUT_WR) < 0) { close(fd); return 1; }
    char reply[4] = {0};
    size_t received = 0;
    while (received < 3) {
        ssize_t n = recv(fd, reply + received, 3 - received, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        received += (size_t)n;
    }
    close(fd);
    return (received == 3 && strcmp(reply, "OK\n") == 0) ? 0 : 1;
}

static int parse_calibration_layer(const char *s) {
    if (!strcmp(s, "background")) calibration_layer = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
    else if (!strcmp(s, "bottom")) calibration_layer = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;
    else return 0; /* the persistent desktop sensor must stay below windows */
    return 1;
}

/* Config file parser */
#define MAX_CONFIG_INCLUDES 8
static int config_include_count = 0;

static void parse_config(const char *path,
    double *cr, double *cg, double *cb, double *ca,
    double *width, uint64_t *length_ms, double *min_speed, double *smooth_factor,
    int *color_cycle_on, double *cycle_speed, int *trail_style_comet,
    const char **device, const char **kbd_device) {
    if (config_include_count >= MAX_CONFIG_INCLUDES) return;
    config_include_count++;
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\0') continue;
        char *nl = strchr(p, '\n'); if (nl) *nl = '\0';
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = p, *val = eq + 1;
        while (*key && (key[strlen(key)-1]==' '||key[strlen(key)-1]=='\t')) key[strlen(key)-1]='\0';
        while (*val == ' ' || *val == '\t') val++;
        size_t vlen = strlen(val);
        while (vlen && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t' || val[vlen - 1] == '\r'))
            val[--vlen] = '\0';
        double number;
        uint64_t duration;
        int valid = 1;
        if (strcmp(key, "import") == 0) {
            parse_config(val, cr, cg, cb, ca, width, length_ms, min_speed,
                         smooth_factor, color_cycle_on, cycle_speed, trail_style_comet,
                         device, kbd_device);
        } else if (strcmp(key, "color") == 0) valid = parse_color(val, cr, cg, cb);
        else if (strcmp(key, "alpha") == 0) { valid = parse_number(val, 0.0, 1.0, &number); if (valid) *ca = number; }
        else if (strcmp(key, "width") == 0) { valid = parse_number(val, 0.01, 1000.0, &number); if (valid) *width = number; }
        else if (strcmp(key, "length") == 0) { valid = parse_duration(val, &duration); if (valid) *length_ms = duration; }
        else if (strcmp(key, "min_speed") == 0) { valid = parse_number(val, 0.0, 1000.0, &number); if (valid) *min_speed = number; }
        else if (strcmp(key, "smooth_factor") == 0) { valid = parse_number(val, 0.0, 1.0, &number); if (valid) *smooth_factor = number; }
        else if (strcmp(key, "calibration_layer") == 0) valid = parse_calibration_layer(val);
        else if (strcmp(key, "foreground_capture") == 0) { valid = !strcmp(val, "on") || !strcmp(val, "off"); if (valid) foreground_capture = !strcmp(val, "on"); }
        else if (strcmp(key, "guard_outputs") == 0) { valid = !strcmp(val, "on") || !strcmp(val, "off"); if (valid) legacy_guard_option = 1; }
        else if (strcmp(key, "color_cycle") == 0) { valid = strcmp(val, "on") == 0 || strcmp(val, "off") == 0; if (valid) *color_cycle_on = strcmp(val, "on") == 0; }
        else if (strcmp(key, "cycle_speed") == 0) { valid = parse_number(val, 0.01, 86400.0, &number); if (valid) *cycle_speed = number; }
        else if (strcmp(key, "device") == 0) { if (*val) *device = strdup(val); else valid = 0; }
        else if (strcmp(key, "kbd_device") == 0) { if (*val) *kbd_device = strdup(val); else valid = 0; }
        else if (strcmp(key, "trail_style") == 0) { valid = strcmp(val, "comet") == 0 || strcmp(val, "dots") == 0; if (valid) *trail_style_comet = strcmp(val, "comet") == 0; }
        if (!valid) fprintf(stderr, "mouse-trail: invalid %s in %s\n", key, path);
    }
    fclose(f);
}

static void usage(const char *p) {
        fprintf(stderr,
        "Usage: %s [OPTIONS]\n"
        "  --config PATH       Config file (default: ~/.config/mouse-trail/config)\n"
        "  --device PATH       Input device (default: auto-detect)\n"
        "  --kbd-device PATH   Deprecated; ignored (no keyboard monitoring)\n"
        "  --calibration-layer background|bottom  Desktop sensor layer (default: background)\n"
        "  --foreground-capture on|off  Capture at startup/output switch until pointer observed (default: on)\n"
        "  --guard-outputs on|off  Deprecated; ignored (no persistent guards)\n"
        "  --color RRGGBB     Trail color (default: ffffff)\n  --alpha N       Opacity 0-1\n"
        "  --width N           Head radius px\n  --length N    Duration ms\n"
        "  --min-speed N       Stationary threshold px\n  --smooth-factor N History smoothing 0-1\n"
        "  --color-cycle on|off\n  --cycle-speed N  Cycle period s\n"
        "  --socket PATH       Control socket path\n"
        "  --log-level debug|info|warn|error\n  --log-file PATH\n"
        "  --ctl \"CMD\"         Send command\n  --help\n", p);
    }

/* No animation or foreground-capture timer. Only IPC connection setup,
 * reconnects or incomplete control messages have deadlines. */
static int service_main(int epfd) {
    uint64_t deadline = focus_watch_service(native_focus, get_time_ms());
    sync_focus_fallback();
    sync_foreground_inputs();
    pthread_mutex_lock(&input_mutex);
    uint64_t now = get_time_ms(); /* no input sample can be newer than this snapshot time */
    int sensor_enabled = trail.visible && pointer_available;
    int redraw = atomic_exchange(&need_redraw, 0);
    int invalidate = invalidate_frames;
    invalidate_frames = 0;
    if (redraw) {
        trail_cleanup(&trail, now);
        if (color_cycle_on) {
            double t = fmod((double)(now - start_time_ms)/1000.0/cycle_speed, 1.0);
            hsl_to_rgb(t, 1.0, 0.5, &trail.r, &trail.g, &trail.b);
        }
    }
    pthread_mutex_unlock(&input_mutex);
    sync_desktop_inputs(sensor_enabled);
    if (invalidate) {
        for (int i = 0; i < num_outputs; i++)
            if (outputs[i].frame) cancel_output_frame(&outputs[i]);
    }
    if (redraw) render_all();

    now = get_time_ms();
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd < 0) continue;
        uint64_t expires = clients[i].connected_ms + 2000;
        if (now >= expires) finish_control_client(epfd, &clients[i], 0);
        else if (!deadline || expires < deadline) deadline = expires;
    }
    if (!deadline) return -1;
    return deadline <= now ? 0 : deadline-now > INT_MAX ? INT_MAX : (int)(deadline-now);
}

static void signal_handler(int sig) {
    (void)sig;
    int saved = errno;
    running = 0;
    poke_main();
    errno = saved;
}

int main(int argc, char *argv[]) {
    signal(SIGTERM, signal_handler);
    signal(SIGINT, signal_handler);
    const char *device_path = NULL;
    const char *kbd_device_path = NULL;
    double cr=1.0,cg=1.0,cb=1.0,ca=1.0, width=8.0;
    uint64_t length_ms=500; double min_speed=2.0, smooth_factor=0.6;
    int log_level=1; const char *log_path=NULL, *socket_path=NULL, *ctl_cmd=NULL;
    const char *config_path = NULL;

    /* Locate the config before applying CLI overrides, regardless of option order. */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0) { usage(argv[0]); return 0; }
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc)
            config_path = argv[++i];
        else if (strncmp(argv[i], "--", 2) == 0 && i + 1 < argc &&
                 strcmp(argv[i], "--config") != 0) i++;
    }
    if (!config_path) {
        const char *home = getenv("HOME");
        static char def_cfg[512];
        if (home) snprintf(def_cfg, sizeof(def_cfg), "%s/.config/mouse-trail/config", home);
        else snprintf(def_cfg, sizeof(def_cfg), "/tmp/mouse-trail-config");
        config_path = def_cfg;
    }
    parse_config(config_path, &cr, &cg, &cb, &ca, &width, &length_ms,
                 &min_speed, &smooth_factor, &color_cycle_on, &cycle_speed,
                 &trail_style_comet, &device_path, &kbd_device_path);

    for (int i = 1; i < argc; i++) {
        const char *opt = argv[i];
        if (strcmp(opt, "--config") == 0 && i + 1 < argc) { i++; continue; }
        if (i + 1 >= argc) { fprintf(stderr, "Missing value for %s\n", opt); return 1; }
        const char *val = argv[++i];
        int valid = 1;
        if (strcmp(opt, "--device") == 0) device_path = val;
        else if (strcmp(opt, "--kbd-device") == 0) kbd_device_path = val;
        else if (strcmp(opt, "--calibration-layer") == 0) valid = parse_calibration_layer(val);
        else if (strcmp(opt, "--foreground-capture") == 0) {
            valid = !strcmp(val, "on") || !strcmp(val, "off");
            if (valid) foreground_capture = !strcmp(val, "on");
        }
        else if (strcmp(opt, "--guard-outputs") == 0) {
            valid = !strcmp(val, "on") || !strcmp(val, "off");
            if (valid) legacy_guard_option = 1;
        }
        else if (strcmp(opt, "--color") == 0) valid = parse_color(val, &cr, &cg, &cb);
        else if (strcmp(opt, "--alpha") == 0) valid = parse_number(val, 0.0, 1.0, &ca);
        else if (strcmp(opt, "--width") == 0) valid = parse_number(val, 0.01, 1000.0, &width);
        else if (strcmp(opt, "--length") == 0) valid = parse_duration(val, &length_ms);
        else if (strcmp(opt, "--min-speed") == 0) valid = parse_number(val, 0.0, 1000.0, &min_speed);
        else if (strcmp(opt, "--smooth-factor") == 0) valid = parse_number(val, 0.0, 1.0, &smooth_factor);
        else if (strcmp(opt, "--color-cycle") == 0) {
            valid = strcmp(val, "on") == 0 || strcmp(val, "off") == 0;
            if (valid) color_cycle_on = strcmp(val, "on") == 0;
        } else if (strcmp(opt, "--cycle-speed") == 0) valid = parse_number(val, 0.01, 86400.0, &cycle_speed);
        else if (strcmp(opt, "--socket") == 0) socket_path = val;
        else if (strcmp(opt, "--log-level") == 0) {
            if (strcmp(val, "debug") == 0) log_level = 0;
            else if (strcmp(val, "info") == 0) log_level = 1;
            else if (strcmp(val, "warn") == 0) log_level = 2;
            else if (strcmp(val, "error") == 0) log_level = 3;
            else valid = 0;
        } else if (strcmp(opt, "--log-file") == 0) log_path = val;
        else if (strcmp(opt, "--ctl") == 0) ctl_cmd = val;
        else valid = 0;
        if (!valid) { fprintf(stderr, "Invalid option: %s %s\n", opt, val); return 1; }
    }

    if (log_path && strcmp(log_path,"-")!=0 && ctl_cmd==NULL) { FILE *f=fopen(log_path,"a"); if(f)log_init(f,log_level); else{log_init(stderr,log_level);LOG_ERROR("Cannot open: %s",log_path);} }
    else log_init(stderr, log_level);

    if (!socket_path) { const char *xdg=getenv("XDG_RUNTIME_DIR"); static char sbuf[256]; snprintf(sbuf,sizeof(sbuf),"%s/mouse-trail.sock",xdg?xdg:"/tmp"); socket_path=sbuf; }
    if (ctl_cmd) return send_control_cmd(socket_path, ctl_cmd);

    LOG_INFO("desktop calibration layer: %s", calibration_layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND ? "background" : "bottom");
    LOG_INFO("foreground capture: %s", foreground_capture ? "on" : "off");
    if (legacy_guard_option) LOG_WARN("guard_outputs is deprecated and ignored; no persistent output guards");
    if (kbd_device_path) LOG_WARN("kbd_device is deprecated and ignored");

    trail_init(&trail, width, length_ms, min_speed, smooth_factor, cr, cg, cb, ca);
    LOG_INFO("Input selection: mouse=%s (plus auto-detected pointing devices)",
             device_path ? device_path : "auto");

    display = wl_display_connect(NULL);
    if (!display) { LOG_ERROR("Wayland connect failed"); return 1; }

    registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);

    if (!compositor || !shm || !layer_shell) {
        LOG_ERROR("Need wl_compositor, wl_shm and zwlr_layer_shell_v1 to map an overlay");
        return 1;
    }
    if (num_outputs==0) { LOG_ERROR("No outputs"); return 1; }

    registry_ready = 1;
    bind_logical_outputs(); /* registry globals can arrive in either order */
    wl_display_roundtrip(display); /* output geometry/mode/scale, seat capabilities */

    /* Refuse a second instance before it maps any surfaces. */
    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].fd = -1;
    if (setup_control_socket(socket_path) < 0) return 1;

    int epfd = -1, exit_status = 0, should_restart;
    empty_input_region = wl_compositor_create_region(compositor); /* no rectangles, never modified */
    if (!empty_input_region) { LOG_ERROR("Cannot create empty input region"); exit_status = 1; goto shutdown; }
    outputs_locked = 1;
    for (int i = 0; i < num_outputs; i++) {
        if (!outputs[i].removed && !create_output_surfaces(&outputs[i])) {
            LOG_ERROR("Cannot create output %d surfaces", i);
            exit_status = 1;
            goto shutdown;
        }
    }
    if (wl_display_roundtrip(display) < 0) { exit_status = 1; goto shutdown; }

    epfd = epoll_create1(EPOLL_CLOEXEC);
    wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    int display_fd = wl_display_get_fd(display);
    int fds[] = {wake_fd, display_fd, ctrl_fd};
    uint32_t display_mask = EPOLLIN;
    for (size_t i = 0; i < sizeof(fds)/sizeof(*fds); i++) {
        struct epoll_event event = { .events = EPOLLIN, .data.fd = fds[i] };
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, fds[i], &event) < 0) {
            LOG_ERROR("Cannot set up event loop: %s", strerror(errno));
            exit_status = 1;
            goto shutdown;
        }
    }
    start_time_ms = get_time_ms();
    focus_endpoint_t endpoint;
    if (foreground_capture && focus_endpoint_from_env(&endpoint)) {
        native_focus = focus_watch_create(epfd, endpoint.backend, endpoint.path, native_output_changed, NULL);
        if (native_focus && endpoint.verify_peer && !focus_watch_require_same_server(native_focus, display_fd)) {
            focus_watch_destroy(native_focus);
            native_focus = NULL; /* ambiguous/proxied session: prefer its own Wayland globals */
        }
        if (native_focus) LOG_INFO("Output-switch hints: %s IPC when available", focus_backend_name(endpoint.backend));
        else LOG_WARN("Cannot initialize native switch notifications; using Wayland hints when available");
    }
    if (foreground_capture && !native_focus && !toplevel_version)
        LOG_INFO("No automatic switch source; call mouse-trail-ctl warp after a covered-window switch");
    /* Initial lower-surface events may already have given a valid anchor. */
    if (capture.output < 0) start_probe_locked(); /* input worker not started yet */
    atomic_store(&need_redraw, 1); /* map initial transparent buffers */
    inputs = input_manager_create(device_path, NULL, input_motion, NULL, input_desync, NULL);
    if (!inputs || input_manager_start(inputs) < 0) {
        LOG_ERROR("Cannot start input device manager");
        exit_status = 1;
        goto shutdown;
    }

    while (atomic_load(&running)) {
        while (wl_display_prepare_read(display) != 0) {
            if (wl_display_dispatch_pending(display) < 0) { exit_status = 1; goto shutdown; }
            if (!atomic_load(&running)) goto shutdown;
        }
        int timeout = service_main(epfd);
        if (!atomic_load(&running)) { wl_display_cancel_read(display); break; }
        uint32_t mask = EPOLLIN;
        if (wl_display_flush(display) < 0) {
            if (errno != EAGAIN) { wl_display_cancel_read(display); exit_status = 1; break; }
            mask |= EPOLLOUT;
        }
        if (display_mask != mask) {
            struct epoll_event e = {.events = mask, .data.fd = display_fd};
            if (epoll_ctl(epfd, EPOLL_CTL_MOD, display_fd, &e) < 0) {
                wl_display_cancel_read(display);
                exit_status = 1;
                break;
            }
            display_mask = mask;
        }
        struct epoll_event events[32];
        int n = epoll_wait(epfd, events, 32, timeout);
        if (n < 0) {
            int interrupted = errno == EINTR;
            wl_display_cancel_read(display);
            if (interrupted) continue;
            exit_status = 1;
            break;
        }
        int display_ready = 0;
        for (int i = 0; i < n; i++)
            if (events[i].data.fd == display_fd &&
                (events[i].events & (EPOLLIN|EPOLLERR|EPOLLHUP)))
                display_ready = 1;
        if (display_ready) {
            if (wl_display_read_events(display) < 0) { exit_status = 1; break; }
        } else {
            wl_display_cancel_read(display);
        }
        if (!atomic_load(&running)) break;
        if (wl_display_dispatch_pending(display) < 0) { exit_status = 1; break; }

        uint64_t event_now = get_time_ms();
        for (int i=0;i<n;i++) {
            if (focus_watch_dispatch(native_focus, events[i].data.fd, events[i].events, event_now))
                continue;
            if (events[i].data.fd == wake_fd) {
                uint64_t count;
                while (read(wake_fd, &count, sizeof(count)) < 0 && errno == EINTR) {}
            } else if (ctrl_fd >= 0 && events[i].data.fd == ctrl_fd) {
                accept_control_clients(epfd);
            } else {
                for (int c = 0; c < MAX_CLIENTS; c++)
                    if (clients[c].fd == events[i].data.fd) {
                        read_control_client(epfd, &clients[c]);
                        break;
                    }
            }
        }
    }

shutdown:
    atomic_store(&running, 0);
    should_restart = atomic_load(&restart_requested);
    LOG_INFO("Shutting down%s", should_restart ? " for restart" : "");
    /* Never block on a roundtrip while shutting down a stalled compositor. */
    cancel_switch_fence();
    focus_watch_destroy(native_focus);
    native_focus = NULL;
    wlr_focus_destroy(toplevel_focus); /* before borrowed wl_output proxies */
    toplevel_focus = NULL;
    input_manager_destroy(inputs);
    inputs = NULL;
    for (int i = 0; i < num_outputs; i++) {
        cancel_output_frame(&outputs[i]);
        desktop_sensor_destroy(&outputs[i].sensor);
        for (int j = 0; j < BUFFER_SLOTS; j++) destroy_buffer_slot(&outputs[i].buffers[j]);
        if (outputs[i].layer_surface) zwlr_layer_surface_v1_destroy(outputs[i].layer_surface);
        if (outputs[i].surface) wl_surface_destroy(outputs[i].surface);
        if (outputs[i].xdg_output) zxdg_output_v1_destroy(outputs[i].xdg_output);
        if (outputs[i].wl_output) wl_output_destroy(outputs[i].wl_output);
    }
    destroy_pointer();
    if (empty_input_region) wl_region_destroy(empty_input_region);
    if(seat) wl_seat_destroy(seat);
    if(compositor) wl_compositor_destroy(compositor);
    if(shm) wl_shm_destroy(shm);
    if(xdg_outputs) zxdg_output_manager_v1_destroy(xdg_outputs);
    if (layer_shell) {
        if (zwlr_layer_shell_v1_get_version(layer_shell) >= ZWLR_LAYER_SHELL_V1_DESTROY_SINCE_VERSION)
            zwlr_layer_shell_v1_destroy(layer_shell);
        else wl_proxy_destroy((struct wl_proxy *)layer_shell);
    }
    if(registry) wl_registry_destroy(registry);
    if(display) wl_display_disconnect(display);
    for (int c = 0; c < MAX_CLIENTS; c++)
        if (clients[c].fd >= 0) close_control_client(epfd, &clients[c]);
    if (ctrl_fd >= 0) { close(ctrl_fd); if (owns_control_socket) unlink(socket_path); }
    if (wake_fd >= 0) { int fd = wake_fd; wake_fd = -1; close(fd); }
    if(epfd >= 0) close(epfd);
    if(g_log_file && g_log_file != stderr) fclose(g_log_file);
    if (should_restart) {
        execvp(argv[0], argv);
        fprintf(stderr, "mouse-trail: restart failed: %s\n", strerror(errno));
        return 1;
    }
    return exit_status;
}

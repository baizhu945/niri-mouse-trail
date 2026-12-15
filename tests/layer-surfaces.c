/* Run the real output setup, observing the generated Wayland requests without
 * connecting to a display. Include both sources; link neither of their .o's. */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdarg.h>
#define wl_proxy_marshal_flags record_request
#define wl_proxy_get_version record_version
#define wl_proxy_add_listener record_listener
#define wl_proxy_destroy record_destroy
#define wl_display_flush record_flush
#define main unused_daemon_main
#include "../src/main.c"
#undef main
#include "../src/desktop-sensor.c"

/* Addresses stand in for opaque Wayland proxies. Each surface has a distinct
 * role object; request assertions must match the recipient, not just opcode. */
static struct observed {
    char surface_id, role_id;
    int commits, empty, committed_empty, layer, anchors, zone, keyboard;
    const char *ns;
    const struct zwlr_layer_surface_v1_listener *listener;
    void *data;
} seen[4];
static int created, allocations;
/* The fixture narrows this mask for each trigger. A NULL region is never
 * legal on an upper layer's creation commit or outside an active probe. */
static unsigned allowed_upper;
static void check_full_region(struct observed *o) {
    assert(o->ns);
    if (o->layer <= ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM) return;
    output_t *out = o->data;
    assert(out && out->configured && o->commits > 0 && foreground_pending);
    assert(allowed_upper & (1u << (out - outputs)));
}
static char compositor_id, shell_id, shm_id, output_id, region_id, pool_id, buffer_id;
static char display_id, marker_id;
static const struct wl_callback_listener *marker_listener;
#define ID(x) ((void *)&(x))

uint32_t record_version(struct wl_proxy *p) { assert(p); return 4; }
int record_flush(struct wl_display *d) { assert(d == ID(display_id)); return 0; }
void record_destroy(struct wl_proxy *p) { assert(p == ID(marker_id)); marker_listener = NULL; }

int record_listener(struct wl_proxy *p, void (**fn)(void), void *data) {
    if (p == ID(marker_id)) { marker_listener = (const struct wl_callback_listener *)fn; return 0; }
    for (int i = 0; i < created; ++i) if (p == ID(seen[i].role_id)) {
        seen[i].listener = (const struct zwlr_layer_surface_v1_listener *)fn;
        seen[i].data = data;
        return 0;
    }
    assert(!"unexpected listener");
    return -1;
}

struct wl_proxy *record_request(struct wl_proxy *p, uint32_t op,
        const struct wl_interface *iface, uint32_t version, uint32_t flags, ...) {
    (void)iface; (void)version;
    if (flags & WL_MARSHAL_FLAG_DESTROY) return NULL;
    if (p == ID(display_id) && op == WL_DISPLAY_SYNC) return ID(marker_id);
    if (p == ID(compositor_id) && op == WL_COMPOSITOR_CREATE_SURFACE) {
        assert(created < 4);
        return ID(seen[created++].surface_id);
    }
    va_list ap;
    va_start(ap, flags);
    void *result = NULL;
    if (p == ID(shm_id) && op == WL_SHM_CREATE_POOL) {
        (void)va_arg(ap, void *); /* new_id */
        int fd = va_arg(ap, int), size = va_arg(ap, int);
        unsigned char pixels[512];
        assert(size > 0 && (size_t)size <= sizeof(pixels));
        assert(pread(fd, pixels, (size_t)size, 0) == size);
        for (int i = 0; i < size; ++i) assert(!pixels[i]); /* static transparent layer */
        result = ID(pool_id);
    } else if (p == ID(pool_id) && op == WL_SHM_POOL_CREATE_BUFFER) {
        (void)va_arg(ap, void *);
        int off = va_arg(ap, int), w = va_arg(ap, int), h = va_arg(ap, int);
        int stride = va_arg(ap, int);
        assert(off == 0 && w > 0 && h > 0 && stride == w * 4);
        assert(va_arg(ap, uint32_t) == WL_SHM_FORMAT_ARGB8888);
        ++allocations;
        result = ID(buffer_id);
    } else if (p == ID(shell_id) && op == ZWLR_LAYER_SHELL_V1_GET_LAYER_SURFACE) {
        (void)va_arg(ap, void *); /* new_id */
        struct wl_surface *sf = va_arg(ap, struct wl_surface *);
        assert(va_arg(ap, struct wl_output *) == ID(output_id));
        for (int i = 0; i < created; ++i) if (sf == ID(seen[i].surface_id)) {
            assert(!seen[i].ns);
            seen[i].layer = va_arg(ap, uint32_t);
            seen[i].ns = va_arg(ap, const char *);
            result = ID(seen[i].role_id);
        }
        assert(result);
    } else {
        int i = 0;
        while (i < created && p != ID(seen[i].surface_id) && p != ID(seen[i].role_id)) ++i;
        assert(i < created);
        struct observed *o = &seen[i];
        if (p == ID(o->role_id)) switch (op) {
        case ZWLR_LAYER_SURFACE_V1_SET_ANCHOR: o->anchors = va_arg(ap, uint32_t); break;
        case ZWLR_LAYER_SURFACE_V1_SET_EXCLUSIVE_ZONE: o->zone = va_arg(ap, int32_t); break;
        case ZWLR_LAYER_SURFACE_V1_SET_KEYBOARD_INTERACTIVITY:
            o->keyboard = va_arg(ap, uint32_t); assert(!o->keyboard); break;
        case ZWLR_LAYER_SURFACE_V1_SET_SIZE:
        case ZWLR_LAYER_SURFACE_V1_ACK_CONFIGURE: break;
        default: assert(!"unexpected layer request");
        } else switch (op) {
        case WL_SURFACE_SET_INPUT_REGION: {
            struct wl_region *r = va_arg(ap, struct wl_region *);
            assert(!r || r == ID(region_id));
            o->empty = r != NULL;
            if (!r) check_full_region(o);
            break;
        }
        case WL_SURFACE_COMMIT:
            assert(o->ns && o->anchors == (ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                   ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                   ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT) && o->zone == -1 && !o->keyboard);
            if (!o->empty) check_full_region(o);
            o->committed_empty = o->empty;
            ++o->commits;
            break;
        case WL_SURFACE_ATTACH:
        case WL_SURFACE_DAMAGE: break;
        default: assert(!"unexpected surface request");
        }
    }
    va_end(ap);
    return result;
}

static void check_split(int expected_layer) {
    memset(seen, 0, sizeof(seen));
    created = allocations = 0;
    foreground_capture = 0; /* also exercise the opt-out with real request recording */
    foreground_pending = 0;
    capture_reset(&capture);
    output_t *out = &outputs[0];
    *out = (output_t){ .wl_output = ID(output_id) };
    num_outputs = 1;
    trail.visible = 1;
    pointer_available = 1;
    assert(create_output_surfaces(out) == 1 && created == 2);
    struct observed *render = out->surface == ID(seen[0].surface_id) ? &seen[0] : &seen[1];
    struct observed *sensor = render == &seen[0] ? &seen[1] : &seen[0];
    assert(out->surface == ID(render->surface_id) && out->layer_surface == ID(render->role_id));
    assert(render->layer == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY && render->empty && render->commits == 1);
    assert(out->sensor.surface == ID(sensor->surface_id) && out->sensor.role == ID(sensor->role_id));
    assert(sensor->layer == expected_layer && !strcmp(sensor->ns, "mouse-trail-calibration"));
    assert(!sensor->empty && sensor->commits == 1 && sensor->listener);
    sensor->listener->configure(sensor->data, out->sensor.role, 41, 0, 0);
    assert(!allocations && !out->sensor.mapped); /* no invented 1x1 desktop */
    render->listener->configure(render->data, out->layer_surface, 42, 8, 6);
    assert(sensor->commits == 2 && allocations == 1 && out->sensor.mapped);
    sensor->listener->configure(sensor->data, out->sensor.role, 43, 8, 6);
    assert(sensor->commits == 2 && allocations == 1);
    assert(handle_control_msg("hide"));
    sync_desktop_inputs(trail.visible);
    assert(sensor->empty && sensor->commits == 3 && render->empty);
    sync_desktop_inputs(0); /* idempotent every event-loop iteration */
    assert(sensor->commits == 3);
    assert(handle_control_msg("show"));
    sync_desktop_inputs(trail.visible);
    assert(!sensor->empty && sensor->commits == 4 && render->empty);
    assert(handle_control_msg("warp"));
    sync_foreground_inputs();
    assert(!foreground_pending);
    capture_observe(&capture, 0, 1, 0, 0, 0, get_time_ms());
    input_desync(NULL);
    sync_desktop_inputs(trail.visible);
    assert(capture.output == -1 && render->commits == 1 && sensor->commits == 4 && allocations == 1);
    sensor->listener->configure(sensor->data, out->sensor.role, 44, 10, 7);
    assert(allocations == 2 && out->width == 8 && out->sensor.width == 10);
    current_pointer_surface = out->sensor.surface;
    capture_observe(&capture, 0, 1, 0, 0, 0, get_time_ms());
    sensor->listener->closed(sensor->data, out->sensor.role);
    assert(capture.output == -1 && !current_pointer_surface && out->surface == ID(render->surface_id));
    assert(!out->sensor.surface && !out->sensor.role && !out->sensor.buffer);
    desktop_sensor_destroy(&out->sensor); /* output removal after sensor closed */
}

static struct observed *record_for(struct wl_surface *surface) {
    for (int i = 0; i < created; ++i)
        if (surface == ID(seen[i].surface_id)) return &seen[i];
    assert(!"unknown surface");
    return NULL;
}

static void expect_armed(unsigned mask) {
    for (int i = 0; i < num_outputs; ++i) {
        int armed = !!(mask & (1u << i));
        assert(!!outputs[i].probe_armed == armed);
        assert(record_for(outputs[i].surface)->committed_empty == !armed);
    }
}

static void check_foreground(void) {
    memset(seen, 0, sizeof(seen));
    memset(outputs, 0, sizeof(outputs));
    created = allocations = 0;
    num_outputs = 2;
    foreground_capture = pointer_available = 1;
    trail_init(&trail, 5, 400, 0, 0.8, 1, 1, 1, 1);
    capture_reset(&capture);
    foreground_pending = 0;
    current_pointer_surface = NULL;
    for (int i = 0; i < MAX_CLIENTS; ++i) clients[i].fd = -1;
    pthread_mutex_lock(&input_mutex);
    start_probe_locked(); /* startup request before surface creation */
    pthread_mutex_unlock(&input_mutex);
    for (int i = 0; i < num_outputs; ++i) {
        output_t *o = &outputs[i];
        o->wl_output = ID(output_id);
        o->global_x = (i - 1) * 8;
        o->global_y = -2;
        assert(create_output_surfaces(o));
        struct observed *upper = record_for(o->surface), *low = record_for(o->sensor.surface);
        assert(upper->committed_empty && upper->commits == 1);
        low->listener->configure(low->data, o->sensor.role, 10, 8, 6);
        upper->listener->configure(upper->data, o->layer_surface, 11, 8, 6);
        /* Already mapped, frame-paced and all slots busy: region changes must
         * not need a buffer or a frame callback to take effect. */
        o->mapped = 1;
        atomic_store(&o->paced, 1);
        for (int k = 0; k < BUFFER_SLOTS; ++k) o->buffers[k].busy = 1;
    }
    struct wl_surface *upper = outputs[0].surface, *bg = outputs[1].sensor.surface;
    wl_fixed_t x = wl_fixed_from_double(2.25), y = wl_fixed_from_int(3);
    allowed_upper = 3;
    sync_foreground_inputs();
    expect_armed(3);
    /* Motion can be the first usable absolute sample on an already-focused
     * upper surface. No enter or evdev delta is needed to compute its origin. */
    current_pointer_surface = upper;
    allowed_upper = 0;
    ptr_motion(NULL, NULL, 0, y, x);
    expect_armed(0);
    assert(capture.output == 0 && !capture.desktop_focus);
    assert(trail.pos_x == -5 && trail.pos_y == 0.25);
    ptr_enter(NULL, NULL, 1, bg, x, y);
    ptr_motion(NULL, NULL, 1, wl_fixed_from_int(4), y);
    assert(capture.desktop_focus && trail.count);
    ptr_leave(NULL, NULL, 2, bg);

    /* Warp over a covered window: no intervening desktop enter or leave. */
    allowed_upper = 3;
    assert(handle_control_msg("warp"));
    sync_foreground_inputs();
    expect_armed(3);
    assert(capture.output == -1 && !trail.count);
    ptr_enter(NULL, NULL, 2, upper, wl_fixed_from_int(8), y); /* outside extent */
    input_motion(NULL, 2, 1, 0, get_time_ms());
    assert(capture.output == -1 && !trail.count && foreground_pending);
    /* Nothing is drawable. The main loop must be willing to sleep forever
     * while waiting for a real observation, without changing either region. */
    atomic_store(&need_redraw, 0);
    int commits[2] = {record_for(upper)->commits, record_for(outputs[1].surface)->commits};
    for (int i = 0; i < 3; ++i) {
        assert(service_main(-1) == -1);
        expect_armed(3);
        assert(foreground_pending && capture.output == -1);
        for (int j = 0; j < 2; ++j) assert(record_for(outputs[j].surface)->commits == commits[j]);
    }
    allowed_upper = 0;
    ptr_enter(NULL, NULL, 3, upper, x, y);
    expect_armed(0); /* immediate restoration on BOTH outputs, not next frame */
    assert(!foreground_pending);
    assert(capture.output == 0 && !capture.desktop_focus && !trail.count);
    assert(trail.pos_x == -5.75 && trail.pos_y == 1);
    input_motion(NULL, 2, 0, 0, capture.discard_through);
    assert(trail.pos_x == -5.75);
    input_motion(NULL, 1, 0, 0, capture.discard_through + 1);
    assert(trail.pos_x == -4.75);
    ptr_enter(NULL, NULL, 4, upper, y, x);
    ptr_motion(NULL, NULL, 2, y, x);
    assert(trail.pos_x == -4.75 && trail.pos_y == 1 && !capture.desktop_focus);

    /* Focus != pointer. Every eligible output arms immediately; a desktop
     * observation on the other output retains normal motion ownership. */
    allowed_upper = 3;
    assert(trail.count);
    toplevel_output_changed(NULL); /* generic Wayland hint; same measurement path */
    assert(capture.output == -1 && !trail.count);
    sync_foreground_inputs();
    expect_armed(3);
    bg = outputs[0].sensor.surface;
    assert(!record_for(bg)->committed_empty);
    allowed_upper = 0;
    ptr_enter(NULL, NULL, 5, bg, x, y);
    expect_armed(0);
    assert(capture.desktop_focus && capture.output == 0 && !foreground_pending);
    /* A queued enter from the now-disarmed overlay isn't a desktop leave. */
    ptr_enter(NULL, NULL, 5, upper, y, x);
    assert(capture.desktop_focus && current_pointer_surface == bg && trail.pos_x == -5.75);
    ptr_motion(NULL, NULL, 3, y, x);
    assert(trail.pos_x == -5 && trail.pos_y == 0.25);
    ptr_leave(NULL, NULL, 6, bg);

    /* Two sockets, rapid switches: an old enter and leave are queued ahead
     * of the latest switch notification's Wayland marker. Neither the old
     * coordinate nor a sync reply without a coordinate may end the wait. */
    display = ID(display_id);
    allowed_upper = 3;
    native_output_changed(NULL, "LEFT");
    sync_foreground_inputs();
    native_output_changed(NULL, "RIGHT");
    expect_armed(3);
    ptr_enter(NULL, NULL, 7, upper, x, y);
    assert(foreground_pending && capture.output < 0 && marker_listener);
    ptr_leave(NULL, NULL, 8, upper);
    marker_listener->done(NULL, ID(marker_id), 9);
    expect_armed(3);
    assert(foreground_pending && !marker_listener && capture.output < 0);
    allowed_upper = 0;
    ptr_enter(NULL, NULL, 10, outputs[1].surface, y, x);
    expect_armed(0);
    assert(capture.output == 1 && trail.pos_x == 3 && trail.pos_y == 0.25);
    /* If a genuine sample remains focused at the marker it is sufficient;
     * a stationary pointer need not move again. */
    allowed_upper = 3;
    assert(handle_control_msg("warp"));
    sync_foreground_inputs();
    ptr_enter(NULL, NULL, 11, upper, x, y);
    assert(foreground_pending && marker_listener && capture.output < 0);
    allowed_upper = 0;
    marker_listener->done(NULL, ID(marker_id), 12);
    expect_armed(0);
    assert(!foreground_pending && capture.output == 0 && trail.pos_x == -5.75);
    display = NULL;

    allowed_upper = 3;
    assert(handle_control_msg("warp"));
    sync_foreground_inputs();
    expect_armed(3);
    allowed_upper = 0;
    assert(handle_control_msg("hide"));
    native_output_changed(NULL, "LEFT");
    sync_foreground_inputs();
    expect_armed(0);
    assert(!foreground_pending);
    allowed_upper = 3;
    assert(handle_control_msg("show"));
    assert(handle_control_msg("warp"));
    sync_foreground_inputs();
    expect_armed(3);
    allowed_upper = 0;
    static char pointer_id;
    pointer = ID(pointer_id);
    seat_caps(NULL, NULL, 0);
    native_output_changed(NULL, "RIGHT");
    sync_foreground_inputs();
    expect_armed(0);
    assert(!foreground_pending);
    for (int i = 0; i < num_outputs; ++i) {
        desktop_sensor_destroy(&outputs[i].sensor);
    }
}

int main(void) {
    compositor = ID(compositor_id);
    layer_shell = ID(shell_id);
    shm = ID(shm_id);
    empty_input_region = ID(region_id);
    check_split(ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND); /* unmodified daemon default */
    calibration_layer = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;
    check_split(ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM);
    check_foreground();
    puts("layer surface split and one-shot foreground capture: ok");
    return 0;
}

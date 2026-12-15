#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "desktop-sensor.h"

#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

/* Extending a fresh memfd supplies zero ARGB pixels without a client-side
 * mapping. Never write the storage, even after wl_buffer.release. */
static struct wl_buffer *transparent_buffer(struct wl_shm *shm, uint32_t w, uint32_t h) {
    if (!w || !h || w > INT32_MAX / 4 || h > INT32_MAX / (4 * w)) return NULL;
    int32_t stride = 4 * w, size = stride * (int32_t)h;
    int fd = memfd_create("mouse-trail-calibration", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    struct wl_shm_pool *pool = NULL;
    if (ftruncate(fd, size) == 0) pool = wl_shm_create_pool(shm, fd, size);
    close(fd);
    if (!pool) return NULL;
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride,
                                                         WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    return buffer;
}

void desktop_sensor_destroy(desktop_sensor_t *s) {
    if (!s) return;
    if (s->role) zwlr_layer_surface_v1_destroy(s->role);
    if (s->surface) wl_surface_destroy(s->surface);
    if (s->buffer) wl_buffer_destroy(s->buffer);
    *s = (desktop_sensor_t){0};
}

static void sensor_lost(desktop_sensor_t *s) {
    if (s->lost) s->lost(s->user);
    desktop_sensor_destroy(s);
}

static void map_sensor_size(desktop_sensor_t *s) {
    if (!s->configured) return;
    /* Zero lets the client choose that axis. Wait for the logical extent
     * rather than quietly mapping an unusable 1x1 fullscreen sensor. */
    uint32_t w = s->suggested_w ? s->suggested_w : (uint32_t)s->output_width;
    uint32_t h = s->suggested_h ? s->suggested_h : (uint32_t)s->output_height;
    if (!w || !h || (s->mapped && w == (uint32_t)s->width && h == (uint32_t)s->height)) return;

    struct wl_buffer *next = transparent_buffer(s->shm, w, h);
    if (!next) {
        sensor_lost(s);
        return;
    }
    wl_surface_attach(s->surface, next, 0, 0);
    wl_surface_damage(s->surface, 0, 0, w, h);
    wl_surface_commit(s->surface);
    /* The compositor retains the old backing storage as long as it needs it.
     * Destroying the proxy is safe: its memfd is never truncated or reused. */
    if (s->buffer) wl_buffer_destroy(s->buffer);
    s->buffer = next;
    s->width = w;
    s->height = h;
    s->mapped = 1;
}

void desktop_sensor_set_output_size(desktop_sensor_t *s, int width, int height) {
    if (!s || !s->surface || width <= 0 || height <= 0) return;
    s->output_width = width; s->output_height = height;
    map_sensor_size(s);
}

static void sensor_configure(void *data, struct zwlr_layer_surface_v1 *role,
                             uint32_t serial, uint32_t w, uint32_t h) {
    desktop_sensor_t *s = data;
    zwlr_layer_surface_v1_ack_configure(role, serial);
    s->configured = 1;
    s->suggested_w = w; s->suggested_h = h;
    map_sensor_size(s);
}

static void sensor_closed(void *data, struct zwlr_layer_surface_v1 *role) {
    (void)role;
    sensor_lost(data);
}

static const struct zwlr_layer_surface_v1_listener sensor_listener = {
    .configure = sensor_configure,
    .closed = sensor_closed,
};

int desktop_sensor_create(desktop_sensor_t *s, struct wl_compositor *compositor,
                          struct wl_shm *shm, struct zwlr_layer_shell_v1 *shell,
                          struct wl_output *output, struct wl_region *empty,
                          enum zwlr_layer_shell_v1_layer layer, int enabled,
                          void (*lost)(void *), void *user) {
    if (!s) return 0;
    *s = (desktop_sensor_t){0};
    if (!compositor || !shm || !shell || !output || !empty ||
        (layer != ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND &&
         layer != ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM)) return 0;
    s->shm = shm;
    s->empty = empty;
    s->enabled = !!enabled;
    s->lost = lost;
    s->user = user;
    s->surface = wl_compositor_create_surface(compositor);
    if (!s->surface) goto fail;
    s->role = zwlr_layer_shell_v1_get_layer_surface(shell, s->surface, output, layer,
                                                    "mouse-trail-calibration");
    if (!s->role || zwlr_layer_surface_v1_add_listener(s->role, &sensor_listener, s) < 0)
        goto fail;
    zwlr_layer_surface_v1_set_anchor(s->role, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_size(s->role, 0, 0);
    zwlr_layer_surface_v1_set_exclusive_zone(s->role, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(s->role,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_set_input_region(s->surface, s->enabled ? NULL : s->empty);
    wl_surface_commit(s->surface);
    return 1;
fail:
    sensor_lost(s);
    return 0;
}

void desktop_sensor_set_enabled(desktop_sensor_t *s, int enabled) {
    if (!s || !s->surface || s->enabled == !!enabled) return;
    s->enabled = !!enabled;
    wl_surface_set_input_region(s->surface, s->enabled ? NULL : s->empty);
    /* Before configure, let the initial buffer commit apply the region. */
    if (s->mapped) wl_surface_commit(s->surface);
}

#ifndef DESKTOP_SENSOR_H
#define DESKTOP_SENSOR_H

#include <wayland-client.h>
#include "wlr-layer-shell-client-protocol.h"

typedef struct desktop_sensor {
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *role;
    struct wl_buffer *buffer;
    struct wl_shm *shm;
    struct wl_region *empty;
    int width, height, mapped, enabled;
    int configured, output_width, output_height;
    uint32_t suggested_w, suggested_h;
    void (*lost)(void *);
    void *user;
} desktop_sensor_t;

/* s must not already own a live sensor. shm and the immutable empty region
 * are borrowed until destruction. lost may inspect the old identity; s must
 * remain valid until the callback and automatic teardown have finished. */
int desktop_sensor_create(desktop_sensor_t *s, struct wl_compositor *compositor,
                          struct wl_shm *shm, struct zwlr_layer_shell_v1 *shell,
                          struct wl_output *output, struct wl_region *empty,
                          enum zwlr_layer_shell_v1_layer layer, int enabled,
                          void (*lost)(void *), void *user);
/* If configure lets us choose an axis, use the logical output extent. */
void desktop_sensor_set_output_size(desktop_sensor_t *s, int width, int height);
void desktop_sensor_set_enabled(desktop_sensor_t *s, int enabled);
void desktop_sensor_destroy(desktop_sensor_t *s);

#endif

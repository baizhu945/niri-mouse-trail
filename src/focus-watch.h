#ifndef FOCUS_WATCH_H
#define FOCUS_WATCH_H
#include <stdint.h>

enum focus_backend { FOCUS_NIRI, FOCUS_SWAY, FOCUS_HYPRLAND };
typedef struct focus_watch focus_watch_t;

/* Single-threaded. epfd is borrowed and must outlive the watcher. A NULL
 * result (including disabled/empty path) is safe with every function below.
 * changed receives a borrowed output name and must not reenter the watcher. */
focus_watch_t *focus_watch_create(int epfd, enum focus_backend backend, const char *path,
                                  void (*changed)(void *, const char *), void *user);
/* Before service(): reject potentially inherited sockets owned by a different
 * server process instead of subscribing to another Wayland session. */
int focus_watch_require_same_server(focus_watch_t *watch, int wayland_fd);
/* Call before waiting, using monotonic milliseconds. Returns the next absolute
 * deadline (0 = none). Socket readiness uses level-triggered epoll, data.fd. */
uint64_t focus_watch_service(focus_watch_t *watch, uint64_t now_ms);
int focus_watch_dispatch(focus_watch_t *watch, int fd, uint32_t events, uint64_t now_ms);
/* True after the current connection's first snapshot (Niri/Sway) or once
 * connected (Hyprland's event-only stream). False while disconnected. */
int focus_watch_ready(const focus_watch_t *watch);
/* A real IPC attempt failed. The caller may now subscribe to an optional
 * Wayland fallback, without enumerating windows during a healthy startup. */
int focus_watch_backing_off(const focus_watch_t *watch);
void focus_watch_destroy(focus_watch_t *watch);
#endif

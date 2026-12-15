#ifndef MOUSE_TRAIL_FOCUS_SOURCE_H
#define MOUSE_TRAIL_FOCUS_SOURCE_H

#include "focus-watch.h"
#include <sys/un.h>

typedef struct {
    enum focus_backend backend;
    int verify_peer; /* possibly inherited endpoint: require the Wayland server's credentials */
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
} focus_endpoint_t;

/* Pick only a session-advertised endpoint. No scanning processes, user
 * configs, or guessing which compositor owns a socket in /tmp. */
int focus_endpoint_from_env(focus_endpoint_t *endpoint);
const char *focus_backend_name(enum focus_backend backend);

#endif

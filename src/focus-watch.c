#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "focus-watch.h"

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <json-c/json.h>

enum { RETRY_MIN = 250, RETRY_MAX = 30000, SETUP_TIMEOUT = 5000, LINE_MAX_BYTES = 512 * 1024 };
static const char niri_request[] = "\"EventStream\"\n";

enum { I3_HEADER = 14, I3_WORKSPACES = 1, I3_SUBSCRIBE = 2 };
#define I3_WORKSPACE_EVENT UINT32_C(0x80000000)

struct focus_watch {
    enum focus_backend backend;
    bool ready, querying, dirty, keep_frame;
    char tx[64], header[I3_HEADER];
    size_t txlen, hused;
    uint32_t frame_type, remaining;
    int epfd, fd;
    struct sockaddr_un addr;
    struct ucred wayland_peer; /* pid==0 means explicit, unambiguous session */
    enum { DOWN, CONNECTING, CONNECTED, ACK, STREAM } state;
    unsigned backoff;
    uint64_t deadline;
    size_t sent, used, capacity;
    bool skipping;
    char *line;
    struct json_tokener *parser;
    struct json_object *outputs, *focused;
    void (*changed)(void *, const char *);
    void *user;
};

static void disconnect_watch(focus_watch_t *w) {
    if (w->fd >= 0) {
        epoll_ctl(w->epfd, EPOLL_CTL_DEL, w->fd, NULL);
        close(w->fd);
        w->fd = -1;
    }
    json_object_put(w->outputs);
    w->outputs = NULL;
    /* Keep the last confirmed output: the first fresh snapshot on reconnect
     * can notify a switch that happened while IPC was down. */
    w->sent = w->used = w->hused = w->txlen = w->remaining = 0;
    w->ready = w->querying = w->dirty = false;
    w->skipping = false;
    w->state = DOWN;
}

static void retry(focus_watch_t *w, uint64_t now) {
    disconnect_watch(w);
    w->deadline = now + w->backoff;
    w->backoff = w->backoff < RETRY_MAX / 2 ? w->backoff * 2 : RETRY_MAX;
}

focus_watch_t *focus_watch_create(int epfd, enum focus_backend backend, const char *path,
                                  void (*changed)(void *, const char *), void *user) {
    if (backend < FOCUS_NIRI || backend > FOCUS_HYPRLAND || epfd < 0 ||
        !path || !*path || strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path))
        return NULL;
    focus_watch_t *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->parser = json_tokener_new();
    if (!w->parser) { free(w); return NULL; }
    json_tokener_set_flags(w->parser, JSON_TOKENER_STRICT);
    w->backend = backend;
    w->epfd = epfd;
    w->fd = -1;
    w->addr.sun_family = AF_UNIX;
    strcpy(w->addr.sun_path, path);
    w->backoff = RETRY_MIN;
    w->changed = changed;
    w->user = user;
    return w;
}

static bool get_peer(int fd, struct ucred *peer) {
    socklen_t len = sizeof(*peer);
    return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, peer, &len) &&
           len == sizeof(*peer) && peer->pid > 0;
}

int focus_watch_require_same_server(focus_watch_t *w, int wayland_fd) {
    return w && get_peer(wayland_fd, &w->wayland_peer);
}

uint64_t focus_watch_service(focus_watch_t *w, uint64_t now) {
    if (!w || (w->deadline && now < w->deadline)) return w ? w->deadline : 0;
    if (w->state == DOWN) {
        w->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (w->fd >= 0) {
            int r = connect(w->fd, (struct sockaddr *)&w->addr, sizeof(w->addr));
            /* AF_UNIX backlog full returns EAGAIN, not an in-progress connection. */
            if (!r || errno == EINPROGRESS) {
                struct epoll_event ev = { .events = EPOLLOUT, .data.fd = w->fd };
                if (!epoll_ctl(w->epfd, EPOLL_CTL_ADD, w->fd, &ev)) {
                    w->state = r ? CONNECTING : CONNECTED;
                    return w->deadline = now + SETUP_TIMEOUT;
                }
            }
        }
        retry(w, now);
    } else if (w->deadline) {
        retry(w, now);
    }
    return w->deadline;
}

static void set_focus(focus_watch_t *w, struct json_object *name) {
    if (name && w->focused && !strcmp(json_object_get_string(name), json_object_get_string(w->focused)))
        return;
    bool notify = name && (w->focused || w->backend == FOCUS_HYPRLAND);
    json_object_get(name);
    json_object_put(w->focused);
    w->focused = name;
    if (notify && w->changed) w->changed(w->user, json_object_get_string(name));
}

static void mark_ready(focus_watch_t *w) {
    w->ready = true;
    w->deadline = 0;
    w->backoff = RETRY_MIN;
}

static bool is_true(struct json_object *obj) {
    return json_object_is_type(obj, json_type_boolean) && json_object_get_boolean(obj);
}

static bool snapshot(focus_watch_t *w, struct json_object *list) {
    if (!json_object_is_type(list, json_type_array)) return false;
    struct json_object *map = json_object_new_object(), *focus = NULL;
    if (!map) return false;
    for (size_t i = 0; i < json_object_array_length(list); ++i) {
        struct json_object *ws = json_object_array_get_idx(list, i);
        struct json_object *id = json_object_object_get(ws, "id");
        struct json_object *name = json_object_object_get(ws, "output");
        if (!json_object_is_type(id, json_type_int) || !json_object_is_type(name, json_type_string)) continue;
        const char *s = json_object_get_string(name);
        if (!*s || strlen(s) != (size_t)json_object_get_string_len(name)) continue;
        if (json_object_object_add(map, json_object_get_string(id), json_object_get(name)) < 0) {
            json_object_put(name);
            json_object_put(map);
            return false;
        }
        if (is_true(json_object_object_get(ws, "is_focused"))) focus = name;
    }
    json_object_put(w->outputs);
    w->outputs = map;
    /* An empty snapshot has no new observation; compare the next known
     * output against the last known one (including across reconnects). */
    mark_ready(w);
    if (focus) set_focus(w, focus);
    return true;
}

/* Both JSON protocols require an object/array covering the complete frame. */
static struct json_object *parse_json(focus_watch_t *w) {
    if (!w->used) return NULL;
    json_tokener_reset(w->parser);
    struct json_object *obj = json_tokener_parse_ex(w->parser, w->line, (int)w->used);
    if (json_tokener_get_error(w->parser) == json_tokener_success &&
        json_tokener_get_parse_end(w->parser) == w->used) return obj;
    json_object_put(obj);
    return NULL;
}

static bool niri_line(focus_watch_t *w) {
    struct json_object *obj = parse_json(w);
    bool ok = json_object_is_type(obj, json_type_object);
    if (ok && w->state == ACK) {
        struct json_object *ack = json_object_object_get(obj, "Ok");
        ok = json_object_is_type(ack, json_type_string) && json_object_get_string_len(ack) == 7 &&
             !strcmp(json_object_get_string(ack), "Handled");
        if (ok) w->state = STREAM;
    } else if (ok) {
        struct json_object *event;
        if (json_object_object_get_ex(obj, "WorkspacesChanged", &event)) {
            ok = snapshot(w, json_object_object_get(event, "workspaces"));
        } else if (w->outputs && json_object_object_get_ex(obj, "WorkspaceActivated", &event) &&
                   is_true(json_object_object_get(event, "focused"))) {
            struct json_object *id = json_object_object_get(event, "id");
            if (json_object_is_type(id, json_type_int)) {
                struct json_object *name = json_object_object_get(w->outputs, json_object_get_string(id));
                if (name) set_focus(w, name);
            }
        }
    }
    json_object_put(obj);
    return ok;
}

/* Niri serializes events as a single externally tagged enum. For compact
 * messages skip unrelated payloads (including potentially very large window
 * inventories) without constructing JSON objects. Other formatting falls
 * back to the normal parser, as do fragmented/incomplete tag names. */
static bool unrelated_tag(const char *s, size_t n) {
    if (n < 4 || s[0] != '{' || s[1] != '"') return false;
    const char *end = memchr(s + 2, '"', n - 2);
    if (!end || end + 1 == s + n || end[1] != ':') return false;
    size_t len = (size_t)(end - (s + 2));
    if (memchr(s + 2, '\\', len)) return false;
    return !(len == sizeof("WorkspacesChanged")-1 && !memcmp(s+2, "WorkspacesChanged", len)) &&
           !(len == sizeof("WorkspaceActivated")-1 && !memcmp(s+2, "WorkspaceActivated", len));
}

/* Only enable writable notifications while there are unsent bytes. */
static bool interest(focus_watch_t *w) {
    struct epoll_event ev = { .events = EPOLLIN | EPOLLRDHUP, .data.fd = w->fd };
    if (w->txlen) ev.events |= EPOLLOUT;
    return epoll_ctl(w->epfd, EPOLL_CTL_MOD, w->fd, &ev) == 0;
}

static bool sway_request(focus_watch_t *w, uint32_t type, const char *payload) {
    uint32_t len = (uint32_t)strlen(payload);
    if (w->txlen || len > sizeof(w->tx) - I3_HEADER) return false;
    memcpy(w->tx, "i3-ipc", 6);
    memcpy(w->tx + 6, &len, 4);
    memcpy(w->tx + 10, &type, 4);
    memcpy(w->tx + I3_HEADER, payload, len);
    w->txlen = I3_HEADER + len;
    return interest(w);
}

static bool sway_query(focus_watch_t *w, uint64_t now) {
    if (w->querying) { w->dirty = true; return true; }
    w->querying = true;
    w->deadline = now + SETUP_TIMEOUT;
    return sway_request(w, I3_WORKSPACES, "");
}

static bool output_string(struct json_object *out) {
    return json_object_is_type(out, json_type_string) && json_object_get_string_len(out) &&
           strlen(json_object_get_string(out)) == (size_t)json_object_get_string_len(out);
}

static bool sway_message(focus_watch_t *w, uint64_t now) {
    struct json_object *obj = parse_json(w);
    bool ok = obj != NULL;
    if (ok && w->frame_type == I3_SUBSCRIBE) {
        ok = w->state == ACK && is_true(json_object_object_get(obj, "success"));
        if (ok) { w->state = STREAM; ok = sway_query(w, now); }
    } else if (ok && w->frame_type == I3_WORKSPACE_EVENT) {
        struct json_object *change = json_object_object_get(obj, "change");
        if (w->state == STREAM && json_object_is_type(change, json_type_string) &&
            json_object_get_string_len(change) == 5 && !strcmp(json_object_get_string(change), "focus")) {
            struct json_object *current = json_object_object_get(obj, "current");
            struct json_object *out = json_object_object_get(current, "output");
            if (w->ready && output_string(out)) {
                set_focus(w, out); /* preserve intermediate switches in a rapid A→B→A */
                if (w->querying) w->dirty = true;
            } else ok = sway_query(w, now); /* older events need not contain the output */
        }
    } else if (ok) {
        ok = w->querying && json_object_is_type(obj, json_type_array);
        if (ok) {
            mark_ready(w);
            for (size_t i = 0; i < json_object_array_length(obj); ++i) {
                struct json_object *ws = json_object_array_get_idx(obj, i);
                if (!is_true(json_object_object_get(ws, "focused"))) continue;
                struct json_object *out = json_object_object_get(ws, "output");
                if ((!w->dirty || !w->focused) && output_string(out)) set_focus(w, out);
                break;
            }
            w->querying = false;
            if (w->dirty) { w->dirty = false; ok = sway_query(w, now); }
        }
    }
    json_object_put(obj);
    return ok;
}

static bool reserve(focus_watch_t *w, size_t need) {
    if (need > LINE_MAX_BYTES) return false;
    if (need <= w->capacity) return true;
    size_t cap = w->capacity ? w->capacity : 4096;
    while (cap < need) cap *= 2;
    char *line = realloc(w->line, cap);
    if (!line) return false;
    w->line = line;
    w->capacity = cap;
    return true;
}

static bool sway_bytes(focus_watch_t *w, const char *p, size_t n, uint64_t now) {
    while (n) {
        if (w->hused < I3_HEADER) {
            size_t take = I3_HEADER - w->hused;
            if (take > n) take = n;
            memcpy(w->header + w->hused, p, take);
            w->hused += take; p += take; n -= take;
            if (w->hused != I3_HEADER) break;
            if (memcmp(w->header, "i3-ipc", 6)) return false;
            memcpy(&w->remaining, w->header + 6, 4);
            memcpy(&w->frame_type, w->header + 10, 4);
            w->keep_frame = w->frame_type == I3_SUBSCRIBE || w->frame_type == I3_WORKSPACES ||
                            w->frame_type == I3_WORKSPACE_EVENT;
            if (w->frame_type == I3_WORKSPACE_EVENT && w->remaining > LINE_MAX_BYTES) {
                /* Some compatible servers include entire subtrees in the
                 * workspace event. Skip that payload; query only workspaces. */
                w->keep_frame = false;
                if (w->state == STREAM && !sway_query(w, now)) return false;
            }
            if (w->keep_frame && !reserve(w, w->remaining)) return false;
        }
        size_t take = w->remaining < n ? w->remaining : n;
        if (w->keep_frame && take) {
            memcpy(w->line + w->used, p, take);
            w->used += take;
        }
        p += take; n -= take; w->remaining -= (uint32_t)take;
        if (!w->remaining) {
            if (w->keep_frame && !sway_message(w, now)) return false;
            w->hused = w->used = 0;
        }
    }
    return true;
}

static void hypr_line(focus_watch_t *w) {
    const char *s = w->line, *p;
    if (w->used >= 12 && !memcmp(s, "focusedmon>>", 12)) p = s + 12;
    else if (w->used >= 14 && !memcmp(s, "focusedmonv2>>", 14)) p = s + 14;
    else return;
    const char *comma = memchr(p, ',', (size_t)(s + w->used - p));
    if (!comma || comma == p || memchr(p, 0, (size_t)(comma-p))) return;
    struct json_object *out = json_object_new_string_len(p, (int)(comma-p));
    if (out) { set_focus(w, out); json_object_put(out); }
}

/* Exactly one bounded read per readiness notification; level triggering takes
 * care of unread kernel bytes, including final bytes delivered with EPOLLHUP. */
static bool read_events(focus_watch_t *w, uint64_t now) {
    char buf[4096];
    ssize_t n = recv(w->fd, buf, sizeof(buf), 0);
    if (n < 0) return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK;
    if (!n) return false;
    if (w->backend == FOCUS_SWAY) return sway_bytes(w, buf, (size_t)n, now);
    for (char *p = buf; p < buf + n;) {
        size_t len = (size_t)(buf + n - p);
        char *nl = memchr(p, '\n', len);
        if (nl) len = (size_t)(nl + 1 - p);
        if (w->skipping) { w->skipping = !nl; p += len; continue; }
        size_t need = w->used + len;
        if (!reserve(w, need)) return false;
        memcpy(w->line + w->used, p, len);
        p += len;
        w->used = need;
        if ((w->backend == FOCUS_NIRI && w->state == STREAM && unrelated_tag(w->line, need)) ||
            (w->backend == FOCUS_HYPRLAND && need >= 14 &&
             memcmp(w->line, "focusedmon>>", 12) && memcmp(w->line, "focusedmonv2>>", 14))) {
            w->skipping = !nl;
            w->used = 0;
        } else if (nl) {
            if (w->backend == FOCUS_HYPRLAND) hypr_line(w);
            else if (!niri_line(w)) return false;
            w->used = 0;
        }
    }
    return true;
}

int focus_watch_dispatch(focus_watch_t *w, int fd, uint32_t events, uint64_t now) {
    if (!w || fd < 0 || fd != w->fd) return 0;
    if (events & EPOLLERR) goto fail;
    if (w->state == CONNECTING) {
        int err = 0;
        socklen_t len = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) || err) goto fail;
        w->state = CONNECTED;
    }
    if (w->state == CONNECTED) {
        if (w->wayland_peer.pid) {
            struct ucred peer;
            if (!get_peer(fd, &peer) || peer.pid != w->wayland_peer.pid ||
                peer.uid != w->wayland_peer.uid) goto fail; /* do not even send a request */
        }
        w->state = ACK;
        if (w->backend == FOCUS_HYPRLAND) {
            w->state = STREAM;
            mark_ready(w);
            if (!interest(w)) goto fail;
        } else if (w->backend == FOCUS_NIRI) {
            memcpy(w->tx, niri_request, sizeof(niri_request)-1);
            w->txlen = sizeof(niri_request)-1;
        } else if (!sway_request(w, I3_SUBSCRIBE, "[\"workspace\"]")) goto fail;
    }
    if (w->txlen && (events & EPOLLOUT)) {
        ssize_t n = send(fd, w->tx + w->sent, w->txlen - w->sent, MSG_NOSIGNAL);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return 1;
        if (n <= 0) goto fail;
        w->sent += (size_t)n;
        if (w->sent == w->txlen) {
            w->txlen = w->sent = 0;
            if ((w->backend == FOCUS_NIRI && shutdown(fd, SHUT_WR)) || !interest(w)) goto fail;
        }
    }
    if ((events & (EPOLLIN | EPOLLHUP | EPOLLRDHUP)) && !read_events(w, now)) {
        goto fail;
    }
    return 1;
fail:
    retry(w, now);
    return 1;
}

int focus_watch_ready(const focus_watch_t *w) { return w && w->ready; }
int focus_watch_backing_off(const focus_watch_t *w) { return w && w->state == DOWN && w->deadline; }

void focus_watch_destroy(focus_watch_t *w) {
    if (!w) return;
    disconnect_watch(w);
    json_object_put(w->focused);
    json_tokener_free(w->parser);
    free(w->line);
    free(w);
}

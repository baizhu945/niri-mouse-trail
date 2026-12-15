/* Offline Sway/Hyprland protocol tests. No running compositor required. */
#define _GNU_SOURCE
#include "../src/focus-watch.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

struct fixture {
    int ep, listener, peer;
    focus_watch_t *watch;
    uint64_t now;
    char changes[16];
    size_t count;
};
static void changed(void *data, const char *name) {
    struct fixture *f = data;
    assert(strlen(name) == 1 && f->count + 1 < sizeof(f->changes));
    f->changes[f->count++] = *name;
}
static void dispatch(struct fixture *f) {
    struct epoll_event ev;
    assert(epoll_wait(f->ep, &ev, 1, 100) == 1);
    assert(focus_watch_dispatch(f->watch, ev.data.fd, ev.events, f->now));
}
static void connect_watch(struct fixture *f) {
    assert(focus_watch_service(f->watch, f->now) > f->now);
    f->peer = accept4(f->listener, NULL, NULL, SOCK_NONBLOCK);
    assert(f->peer >= 0);
    dispatch(f);
}
static void deliver(struct fixture *f, const void *buf, size_t len) {
    assert(write(f->peer, buf, len) == (ssize_t)len);
    dispatch(f);
}
static void idle(struct fixture *f) {
    struct epoll_event ev;
    assert(focus_watch_ready(f->watch) && !focus_watch_service(f->watch, f->now));
    assert(!epoll_wait(f->ep, &ev, 1, 0));
}
static void reconnect(struct fixture *f) {
    close(f->peer);
    dispatch(f);
    assert(!focus_watch_ready(f->watch) && focus_watch_backing_off(f->watch));
    uint64_t next = focus_watch_service(f->watch, f->now);
    assert(next > f->now);
    f->now = next;
    connect_watch(f);
}
static void header(char *buf, uint32_t type, uint32_t len) {
    memcpy(buf, "i3-ipc", 6); memcpy(buf + 6, &len, 4); memcpy(buf + 10, &type, 4);
}
static size_t packet(char *buf, uint32_t type, const char *payload) {
    size_t len = strlen(payload);
    header(buf, type, (uint32_t)len);
    memcpy(buf + 14, payload, len);
    return 14 + len;
}
static void request(struct fixture *f, uint32_t type, const char *payload) {
    char buf[256], expected[256];
    size_t len = packet(expected, type, payload);
    assert(read(f->peer, buf, sizeof(buf)) == (ssize_t)len && !memcmp(buf, expected, len));
}
#define WORKSPACE UINT32_C(0x80000000)
#define FOCUS "{\"change\":\"focus\",\"current\":{\"id\":42}}"
#define SNAP(out) "[{\"focused\":false,\"output\":\"Z\"},{\"focused\":true,\"output\":\"" out "\"}]"
static void sway_handshake(struct fixture *f) {
    char b[128];
    request(f, 2, "[\"workspace\"]");
    size_t n = packet(b, 2, "{\"success\":true}");
    deliver(f, b, 4); deliver(f, b+4, 12); deliver(f, b+16, n-16);
    dispatch(f); request(f, 1, "");
    assert(!focus_watch_ready(f->watch));
}
static void sway(struct fixture *f) {
    char b[4096];
    sway_handshake(f);
    size_t n = packet(b, 1, SNAP("A"));
    n += packet(b+n, WORKSPACE, "{\"change\":\"rename\"}");
    deliver(f, b, n);
    idle(f); assert(!f->count);
    /* Unsubscribed/unknown event: discard by length with no payload buffer. */
    header(b, WORKSPACE + 3, 130 * sizeof(b)); deliver(f, b, 14);
    memset(b, 'x', sizeof(b));
    for (int i = 0; i < 130; ++i) deliver(f, b, sizeof(b));
    n = packet(b, WORKSPACE, FOCUS);
    deliver(f, b, n); dispatch(f); request(f, 1, "");
    /* In-flight focus changes schedule just one fresh query. */
    n += packet(b+n, WORKSPACE, FOCUS);
    n += packet(b+n, 1, SNAP("A"));
    deliver(f, b, n); dispatch(f); request(f, 1, "");
    assert(!f->count);
    n = packet(b, 1, SNAP("B")); deliver(f, b, n);
    idle(f); assert(!strcmp(f->changes, "B"));
    reconnect(f); sway_handshake(f);
    n = packet(b, 1, SNAP("C")); deliver(f, b, n);
    idle(f); assert(!strcmp(f->changes, "BC"));
    /* Some servers provide the connector directly in the event: retain
     * both switches even if a later snapshot would only see C again. */
    n = packet(b, WORKSPACE, "{\"change\":\"focus\",\"current\":{\"output\":\"A\"}}");
    n += packet(b+n, WORKSPACE, "{\"change\":\"focus\",\"current\":{\"output\":\"C\"}}");
    deliver(f, b, n);
    idle(f); assert(!strcmp(f->changes, "BCAC"));
    /* A large workspace description is not a reason to disconnect. */
    header(b, WORKSPACE, 130 * sizeof(b)); deliver(f, b, 14);
    memset(b, ' ', sizeof(b));
    for (int i = 0; i < 130; ++i) deliver(f, b, sizeof(b));
    request(f, 1, "");
    n = packet(b, 1, SNAP("C")); deliver(f, b, n);
    idle(f); assert(!strcmp(f->changes, "BCAC"));
}
static void hypr(struct fixture *f) {
    char b;
    idle(f);
    assert(read(f->peer, &b, 1) < 0 && errno == EAGAIN); /* read-only subscription */
    const char *a = "workspace>>1\nfocusedmon";
    const char *z = ">>A,1\nfocusedmonv2>>A,123\nworkspacev2>>2,B\nactivewindow>>x,y\nfocusedmonv2>>B,2\n";
    deliver(f, a, strlen(a)); deliver(f, z, strlen(z));
    idle(f); assert(!strcmp(f->changes, "AB"));
    reconnect(f);
    const char *r = "focusedmonv2>>B,2\nfocusedmon>>C,3\n";
    deliver(f, r, strlen(r)); idle(f); assert(!strcmp(f->changes, "ABC"));
}
/* A nested desktop can inherit a valid but unrelated parent's IPC socket.
 * Credentials belong to the connecting/listening processes, not their fd names. */
static void reject_other_session(struct fixture *f, const struct sockaddr_un *addr) {
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        _exit(fd < 0 || connect(fd, (const struct sockaddr *)addr, sizeof(*addr)) != 0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    int display_peer = accept4(f->listener, NULL, NULL, SOCK_NONBLOCK);
    f->watch = focus_watch_create(f->ep, FOCUS_SWAY, addr->sun_path, changed, f);
    assert(f->watch && display_peer >= 0 && focus_watch_require_same_server(f->watch, display_peer));
    close(display_peer);
    connect_watch(f);
    char c;
    assert(focus_watch_backing_off(f->watch) && read(f->peer, &c, 1) == 0); /* nothing subscribed */
    close(f->peer); focus_watch_destroy(f->watch);
}

int main(void) {
    char dir[] = "/tmp/native-focus-XXXXXX";
    assert(mkdtemp(dir));
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/socket", dir);
    struct fixture f = { .ep = epoll_create1(EPOLL_CLOEXEC), .now = 1,
                         .listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0) };
    assert(f.ep >= 0 && f.listener >= 0 && !bind(f.listener, (struct sockaddr *)&addr, sizeof(addr)));
    assert(!listen(f.listener, 4));
    for (int i = 0; i < 2; ++i) {
        f.watch = focus_watch_create(f.ep, i ? FOCUS_HYPRLAND : FOCUS_SWAY, addr.sun_path, changed, &f);
        int pair[2];
        assert(f.watch && !socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        assert(focus_watch_require_same_server(f.watch, pair[0]));
        close(pair[0]); close(pair[1]);
        connect_watch(&f);
        if (i) hypr(&f); else sway(&f);
        focus_watch_destroy(f.watch); close(f.peer); f.count = 0; memset(f.changes, 0, sizeof(f.changes));
    }
    reject_other_session(&f, &addr);
    close(f.listener); close(f.ep); assert(!unlink(addr.sun_path) && !rmdir(dir));
    puts("native focus watchers: ok");
}

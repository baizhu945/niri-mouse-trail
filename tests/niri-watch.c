/* Offline Niri protocol test. Link with src/focus-watch.c and json-c. */
#define _GNU_SOURCE
#include "../src/focus-watch.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static const char *expect[] = {"B", "A", "B", "C", "A"};
static void changed(void *user, const char *name) {
    unsigned *count = user;
    assert(*count < sizeof(expect) / sizeof(*expect));
    assert(!strcmp(name, expect[(*count)++]));
}

static void dispatch(int ep, focus_watch_t *w, uint64_t now) {
    struct epoll_event ev;
    assert(epoll_wait(ep, &ev, 1, 100) == 1);
    assert(focus_watch_dispatch(w, ev.data.fd, ev.events, now));
}

static int accept_request(int ep, focus_watch_t *w, int listener, uint64_t now) {
    int peer = accept4(listener, NULL, NULL, SOCK_NONBLOCK);
    assert(peer >= 0);
    dispatch(ep, w, now);
    char buf[64];
    ssize_t n = read(peer, buf, sizeof(buf));
    assert(n == 14 && !memcmp(buf, "\"EventStream\"\n", 14));
    assert(!read(peer, buf, sizeof(buf)));
    return peer;
}

static void deliver(int ep, focus_watch_t *w, int peer, uint64_t now, const char *lines) {
    size_t bytes = strlen(lines);
    assert(write(peer, lines, bytes) == (ssize_t)bytes);
    dispatch(ep, w, now);
}

#define ACK "{\"Ok\":\"Handled\"}\n"
#define SNAP(out) "{\"WorkspacesChanged\":{\"workspaces\":[{\"id\":1,\"output\":\"" out "\",\"is_focused\":true}," \
                  "{\"id\":2,\"output\":\"A\"},{\"id\":18446744073709551615,\"output\":\"B\"}]}}\n"
#define ACT(id, focused) "{\"WorkspaceActivated\":{\"id\":" #id ",\"focused\":" #focused "}}\n"

int main(void) {
    int ep = epoll_create1(EPOLL_CLOEXEC);
    assert(ep >= 0 && !focus_watch_create(ep, FOCUS_NIRI, NULL, changed, NULL));
    assert(!focus_watch_create(ep, FOCUS_NIRI, "", changed, NULL));
    assert(!focus_watch_service(NULL, 10) && !focus_watch_dispatch(NULL, 0, 0, 10));
    assert(!focus_watch_ready(NULL));
    focus_watch_destroy(NULL);
    char dir[] = "/tmp/niri-watch-XXXXXX";
    assert(mkdtemp(dir));
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/socket", dir);
    unsigned count = 0;
    focus_watch_t *w = focus_watch_create(ep, FOCUS_NIRI, addr.sun_path, changed, &count);
    assert(w && !focus_watch_dispatch(w, -1, 0, 0));
    uint64_t now = focus_watch_service(w, 1); /* Path does not exist yet. */
    assert(now > 1 && focus_watch_service(w, now - 1) == now);
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    assert(listener >= 0 && !bind(listener, (struct sockaddr *)&addr, sizeof(addr)));
    assert(!listen(listener, 4));
    assert(focus_watch_service(w, now) > now);
    int peer = accept_request(ep, w, listener, now);
    deliver(ep, w, peer, now, "{\"Ok\":\"Han");
    deliver(ep, w, peer, now, "dled\"}\n{\"WorkspacesCh");
    deliver(ep, w, peer, now, SNAP("A") + strlen("{\"WorkspacesCh"));
    deliver(ep, w, peer, now, ACT(2,true) ACT(12345,true) ACT(18446744073709551615,false) "{\"Unknown\":{}}\n");
    assert(!count && focus_watch_ready(w) && !focus_watch_service(w, now));
    deliver(ep, w, peer, now, ACT(18446744073709551615,true) ACT(18446744073709551615,true)
            "{\"WorkspacesChanged\":{\"workspaces\":[]}}\n" ACT(2,true) SNAP("A") SNAP("A"));
    assert(count == 2);
    struct epoll_event ev;
    assert(!epoll_wait(ep, &ev, 1, 0));
    close(peer);
    dispatch(ep, w, now);
    uint64_t later = focus_watch_service(w, now);
    assert(!focus_watch_ready(w));
    assert(later > now && !epoll_wait(ep, &ev, 1, 0));
    now = later;
    assert(focus_watch_service(w, now) > now);
    peer = accept_request(ep, w, listener, now);
    deliver(ep, w, peer, now, ACK SNAP("B") SNAP("C"));
    assert(count == 4 && !focus_watch_service(w, now)); /* missed switch recovered from snapshot */
    char block[4096];
    memset(block, 'x', sizeof(block));
    /* Even a giant window inventory must not force a reconnect or hide a
     * later output switch. Split the event tag itself across reads. */
    deliver(ep, w, peer, now, "{\"Wind");
    deliver(ep, w, peer, now, "owsChanged\":{\"windows\":[{\"title\":\"");
    for (unsigned i = 0; i <= 128; ++i) {
        assert(write(peer, block, sizeof(block)) == sizeof(block));
        dispatch(ep, w, now);
    }
    deliver(ep, w, peer, now, "\"}]}}\n" ACT(2,true));
    assert(count == 5 && !focus_watch_service(w, now));
    /* Oversized malformed line: bounded reads, then disconnect/backoff. */
    for (unsigned i = 0; i <= 128; ++i) {
        assert(write(peer, block, sizeof(block)) == sizeof(block));
        dispatch(ep, w, now);
    }
    close(peer);
    later = focus_watch_service(w, now);
    assert(later > now);
    now = later;
    later = focus_watch_service(w, now);
    peer = accept_request(ep, w, listener, now);
    assert(later > now && focus_watch_service(w, later) > later); /* silent peer */
    focus_watch_destroy(w);
    close(peer);
    close(listener);
    close(ep);
    assert(!unlink(addr.sun_path) && !rmdir(dir));
    puts("niri watcher: ok");
}

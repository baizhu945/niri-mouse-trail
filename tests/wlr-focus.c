/* Exercise the actual registered listeners. Only the client proxy transport is
 * mocked; no socket, compositor, or input device is opened. */
#include "wlr-focus.h"
#include "wlr-foreign-toplevel-client-protocol.h"
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

struct fake {
    const void *listener;
    void *data;
    bool destroyed;
};
static struct fake registry, manager;
static int stops, hints;
static char monitor_a, monitor_b;
#define REG ((struct wl_registry *)&registry)
#define MGR ((struct zwlr_foreign_toplevel_manager_v1 *)&manager)
#define A ((struct wl_output *)&monitor_a)
#define B ((struct wl_output *)&monitor_b)
#define H(w) ((struct zwlr_foreign_toplevel_handle_v1 *)(w))
#define ML ((const struct zwlr_foreign_toplevel_manager_v1_listener *)manager.listener)
#define HL(w) ((const struct zwlr_foreign_toplevel_handle_v1_listener *)(w)->listener)
#define EVENT(w, ev, ...) HL(w)->ev((w)->data, H(w), ##__VA_ARGS__)

struct wl_proxy *wl_proxy_marshal_flags(struct wl_proxy *proxy, uint32_t opcode,
        const struct wl_interface *iface, uint32_t version, uint32_t flags, ...)
{
    struct fake *p = (struct fake *)proxy;
    assert(!p->destroyed && version == 1);
    if (p == &registry) {
        assert(iface == &zwlr_foreign_toplevel_manager_v1_interface);
        assert(opcode == WL_REGISTRY_BIND && !flags);
        manager = (struct fake){0};
        return (struct wl_proxy *)&manager;
    }
    assert(!iface);
    if (p == &manager) {
        assert(opcode == ZWLR_FOREIGN_TOPLEVEL_MANAGER_V1_STOP && !flags);
        ++stops;
    } else {
        assert(opcode == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_DESTROY);
        assert(flags == WL_MARSHAL_FLAG_DESTROY);
        p->destroyed = true;
    }
    return NULL;
}

int wl_proxy_add_listener(struct wl_proxy *proxy, void (**listener)(void), void *data)
{
    struct fake *p = (struct fake *)proxy;
    assert(!p->listener && !p->destroyed);
    p->listener = listener;
    p->data = data;
    return 0;
}

uint32_t wl_proxy_get_version(struct wl_proxy *p)
{
    assert(!((struct fake *)p)->destroyed);
    return 1;
}

void wl_proxy_destroy(struct wl_proxy *p)
{
    assert((struct fake *)p == &manager && !manager.destroyed);
    manager.destroyed = true;
}

static void changed(void *user) { ++*(int *)user; }

static void new_window(struct fake *w)
{
    *w = (struct fake){0};
    ML->toplevel(manager.data, MGR, H(w));
    assert(w->listener);
}

static void activation(struct fake *w, bool active)
{
    uint32_t words[] = {ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED,
                        ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED};
    struct wl_array a = {.size = active ? sizeof words : sizeof *words, .data = words};
    EVENT(w, state, &a);
}

static void switching(bool activate_first)
{
    hints = 0;
    wlr_focus_t *f = wlr_focus_bind(REG, 4, 3, changed, &hints);
    assert(f);
    struct fake x, y;
    new_window(&x);
    new_window(&y);
    EVENT(&x, output_enter, A);
    EVENT(&x, output_enter, A);
    activation(&x, true);
    EVENT(&x, done); /* first snapshot */
    EVENT(&y, output_enter, B);
    EVENT(&y, done);
    assert(hints == 0);

    activation(&x, false);
    activation(&y, true);
    struct fake *first = activate_first ? &y : &x;
    struct fake *second = activate_first ? &x : &y;
    EVENT(first, done);
    EVENT(first, title, "ignored");
    EVENT(first, app_id, "ignored");
    EVENT(first, done);
    assert(hints == 0); /* both active or neither */
    EVENT(second, done);
    activation(&y, true);
    EVENT(&y, done);
    assert(hints == 1);

    EVENT(&x, output_leave, A);
    EVENT(&x, output_enter, B);
    activation(&x, true);
    EVENT(&x, done);
    EVENT(&y, closed); /* active window changes, same monitor */
    assert(hints == 1 && y.destroyed);

    /* A pending switch is discarded at teardown, not published. */
    EVENT(&x, output_enter, A);
    EVENT(&x, output_leave, B);
    int before = stops;
    if (activate_first) {
        ML->finished(manager.data, MGR);
        assert(stops == before && manager.destroyed && x.destroyed);
        wlr_focus_forget_output(f, A);
    }
    wlr_focus_destroy(f);
    assert(x.destroyed && manager.destroyed && hints == 1);
    assert(stops == before + !activate_first);
}

static void membership(void)
{
    hints = 0;
    wlr_focus_t *f = wlr_focus_bind(REG, 7, 1, changed, &hints);
    struct fake w, z;
    new_window(&w);
    activation(&w, true);
    EVENT(&w, done); /* activated without output */
    EVENT(&w, output_enter, A);
    EVENT(&w, done); /* establish A */
    EVENT(&w, output_enter, B);
    EVENT(&w, done); /* spanning */
    assert(hints == 0);
    new_window(&z);
    EVENT(&z, output_enter, B);
    activation(&z, true);
    EVENT(&z, done); /* spanning + single */
    EVENT(&w, output_leave, B);
    EVENT(&w, done); /* two activated single-output windows */
    for (int i = 0; i < 3; ++i) {
        activation(&z, true);
        EVENT(&z, done);
        EVENT(&w, done);
    }
    assert(hints == 0);
    EVENT(&w, closed); /* B now the unique committed active output */
    assert(hints == 1);

    EVENT(&z, output_enter, A); /* pending, not yet spanning */
    wlr_focus_forget_output(f, B); /* clears committed B and the baseline */
    EVENT(&z, done); /* A establishes a new baseline */
    assert(hints == 1);
    EVENT(&z, output_enter, B); /* same address as unplugged output */
    EVENT(&z, output_leave, A);
    assert(hints == 1);
    EVENT(&z, done);
    assert(hints == 2);
    EVENT(&z, output_leave, B);
    EVENT(&z, done); /* no output now: retain B, no hint */
    EVENT(&z, output_enter, A);
    EVENT(&z, done);
    assert(hints == 3);
    EVENT(&z, output_enter, B);
    EVENT(&z, done);
    wlr_focus_forget_output(f, A); /* spanning -> single due only to unplug */
    EVENT(&z, done);
    assert(hints == 3);
    wlr_focus_destroy(f);
    assert(z.destroyed && manager.destroyed);
}

int main(void)
{
    assert(!wlr_focus_bind(NULL, 1, 1, NULL, NULL));
    assert(!wlr_focus_bind(REG, 1, 0, NULL, NULL));
    wlr_focus_destroy(NULL);
    wlr_focus_forget_output(NULL, A);
    switching(false);
    switching(true);
    membership();
    puts("wlr-focus: OK");
    return 0;
}

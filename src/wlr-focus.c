#include "wlr-focus.h"
#include "wlr-foreign-toplevel-client-protocol.h"

#include <stdbool.h>
#include <stdlib.h>

typedef struct zwlr_foreign_toplevel_handle_v1 Handle;
typedef struct zwlr_foreign_toplevel_manager_v1 Manager;

struct membership {
    struct wl_list link;
    struct wl_output *output; /* borrowed */
    bool pending, committed;
};

struct window {
    struct wl_list link, outputs;
    wlr_focus_t *focus;
    Handle *handle;
    bool pending_active, active, dirty;
    bool pending_lost, lost_output; /* Incomplete membership: fail closed. */
    struct wl_output *single; /* projection of last committed membership */
};

struct wlr_focus {
    Manager *manager;
    struct wl_list windows;
    struct wl_output *last;
    void (*changed)(void *);
    void *user;
};

static void observe(wlr_focus_t *f, bool notify)
{
    struct window *w;
    struct wl_output *sole = NULL;
    wl_list_for_each(w, &f->windows, link) {
        if (!w->active) continue;
        if (sole || !w->single) return; /* multiple seats, unknown or spanning */
        sole = w->single;
    }
    /* Retain last across ambiguous snapshots. A -> B may be delivered as
     * A -> none -> B or A -> both -> B, since done is per handle. */
    if (!sole || sole == f->last) return;
    bool moved = f->last != NULL;
    f->last = sole;
    if (notify && moved && f->changed) f->changed(f->user);
}

static void ignore_text(void *data, Handle *handle, const char *text)
{
    (void)data; (void)handle; (void)text;
}

static struct membership *lookup(struct window *w, struct wl_output *out)
{
    struct membership *m;
    wl_list_for_each(m, &w->outputs, link) if (m->output == out) return m;
    return NULL;
}

static void enter(void *data, Handle *handle, struct wl_output *out)
{
    (void)handle;
    struct window *w = data;
    if (!out) {
        w->pending_lost = w->dirty = true;
        return;
    }
    struct membership *m = lookup(w, out);
    if (!m) {
        m = calloc(1, sizeof *m);
        if (!m) {
            w->pending_lost = w->dirty = true;
            return;
        }
        m->output = out;
        wl_list_insert(&w->outputs, &m->link);
    }
    if (!m->pending) w->dirty = true;
    m->pending = true;
}

static void leave(void *data, Handle *handle, struct wl_output *out)
{
    (void)handle;
    struct window *w = data;
    struct membership *m = lookup(w, out);
    if (m && m->pending) {
        m->pending = false;
        w->dirty = true;
    }
}

static void state(void *data, Handle *handle, struct wl_array *states)
{
    (void)handle;
    struct window *w = data;
    bool active = false;
    uint32_t *s;
    wl_array_for_each(s, states) {
        if (*s == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED) active = true;
    }
    if (w->pending_active != active) w->dirty = true;
    w->pending_active = active;
}

static struct wl_output *single_output(struct window *w)
{
    struct wl_output *out = NULL;
    struct membership *m;
    if (w->lost_output) return NULL;
    wl_list_for_each(m, &w->outputs, link) {
        if (!m->committed) continue;
        if (out) return NULL;
        out = m->output;
    }
    return out;
}

static void done(void *data, Handle *handle)
{
    (void)handle;
    struct window *w = data;
    if (!w->dirty) return;
    struct membership *m, *tmp;
    wl_list_for_each_safe(m, tmp, &w->outputs, link) {
        m->committed = m->pending;
        if (m->committed) continue;
        wl_list_remove(&m->link);
        free(m);
    }
    w->dirty = false;
    w->lost_output = w->pending_lost;
    struct wl_output *out = single_output(w);
    bool relevant = w->active != w->pending_active || (w->active && out != w->single);
    w->single = out;
    w->active = w->pending_active;
    if (relevant) observe(w->focus, true);
}

static void free_window(struct window *w)
{
    struct membership *m, *tmp;
    wl_list_for_each_safe(m, tmp, &w->outputs, link) {
        wl_list_remove(&m->link);
        free(m);
    }
    zwlr_foreign_toplevel_handle_v1_destroy(w->handle);
    wl_list_remove(&w->link);
    free(w);
}

static void closed(void *data, Handle *handle)
{
    (void)handle;
    struct window *w = data;
    wlr_focus_t *f = w->focus;
    bool active = w->active;
    free_window(w);
    if (active) observe(f, true);
}

static const struct zwlr_foreign_toplevel_handle_v1_listener handle_listener = {
    .title = ignore_text, .app_id = ignore_text, .output_enter = enter,
    .output_leave = leave, .state = state, .done = done, .closed = closed,
};

static void shutdown_manager(wlr_focus_t *f, bool finished)
{
    struct window *w, *tmp;
    wl_list_for_each_safe(w, tmp, &f->windows, link) free_window(w);
    if (f->manager) {
        if (!finished) zwlr_foreign_toplevel_manager_v1_stop(f->manager);
        zwlr_foreign_toplevel_manager_v1_destroy(f->manager); /* local proxy */
        f->manager = NULL;
    }
    f->last = NULL;
}

static void toplevel(void *data, Manager *manager, Handle *handle)
{
    (void)manager;
    wlr_focus_t *f = data;
    struct window *w = calloc(1, sizeof *w);
    if (!w || zwlr_foreign_toplevel_handle_v1_add_listener(handle, &handle_listener, w) < 0) {
        free(w);
        zwlr_foreign_toplevel_handle_v1_destroy(handle);
        shutdown_manager(f, false); /* A missing handle could be active. */
        return;
    }
    w->focus = f;
    w->handle = handle;
    wl_list_init(&w->outputs);
    wl_list_insert(&f->windows, &w->link);
}

static void finished(void *data, Manager *manager)
{
    (void)manager;
    shutdown_manager(data, true);
}

static const struct zwlr_foreign_toplevel_manager_v1_listener manager_listener = {
    .toplevel = toplevel, .finished = finished,
};

wlr_focus_t *wlr_focus_bind(struct wl_registry *reg, uint32_t name, uint32_t version,
                            void (*changed)(void *), void *user)
{
    if (!reg || !version) return NULL;
    wlr_focus_t *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    wl_list_init(&f->windows);
    f->changed = changed;
    f->user = user;
    f->manager = wl_registry_bind(reg, name, &zwlr_foreign_toplevel_manager_v1_interface, 1);
    if (!f->manager || zwlr_foreign_toplevel_manager_v1_add_listener(f->manager, &manager_listener, f) < 0) {
        wlr_focus_destroy(f);
        return NULL;
    }
    return f;
}

void wlr_focus_forget_output(wlr_focus_t *f, struct wl_output *out)
{
    if (!f || !out) return;
    if (f->last == out) f->last = NULL;
    struct window *w;
    wl_list_for_each(w, &f->windows, link) {
        struct membership *m = lookup(w, out);
        if (!m) continue;
        wl_list_remove(&m->link);
        free(m);
        w->single = single_output(w);
    }
    observe(f, false); /* unplug is not a focus change */
}

void wlr_focus_destroy(wlr_focus_t *f)
{
    if (!f) return;
    shutdown_manager(f, false);
    free(f);
}

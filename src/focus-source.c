#define _POSIX_C_SOURCE 200809L
#include "focus-source.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

const char *focus_backend_name(enum focus_backend b) {
    switch (b) {
    case FOCUS_NIRI: return "niri";
    case FOCUS_SWAY: return "sway";
    case FOCUS_HYPRLAND: return "Hyprland";
    }
    return "unknown";
}

static int named(const char *start, size_t len, const char *s) {
    return len == strlen(s) && !strncasecmp(start, s, len);
}

static int pick(focus_endpoint_t *out, enum focus_backend b, const char *path) {
    if (!path || *path != '/' || strlen(path) >= sizeof(out->path)) return 0;
    out->backend = b;
    strcpy(out->path, path);
    return 1;
}

static int owned_socket(const char *path) {
    struct stat st;
    return !lstat(path, &st) && S_ISSOCK(st.st_mode) && st.st_uid == geteuid();
}

static int hypr_path(char *buf, size_t size) {
    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE"), *runtime = getenv("XDG_RUNTIME_DIR");
    if (!sig || !*sig || strchr(sig, '/') || !strcmp(sig, ".") || !strcmp(sig, "..")) return 0;
    int n = runtime && *runtime == '/' ? snprintf(buf, size, "%s/hypr/%s/.socket2.sock", runtime, sig) : -1;
    int modern = n > 0 && (size_t)n < size;
    if (modern && owned_socket(buf)) return 1;
    /* Older Hyprland used /tmp. Only use the exact advertised instance and
     * only if it already has a real socket owned by this user. */
    char legacy[sizeof(((focus_endpoint_t *)0)->path)];
    n = snprintf(legacy, sizeof(legacy), "/tmp/hypr/%s/.socket2.sock", sig);
    if (n > 0 && (size_t)n < sizeof(legacy) && (size_t)n < size && owned_socket(legacy)) {
        strcpy(buf, legacy);
        return 1;
    }
    return modern; /* watcher can reconnect if the runtime socket appears later */
}

int focus_endpoint_from_env(focus_endpoint_t *out) {
    const char *niri = getenv("NIRI_SOCKET"), *sway = getenv("SWAYSOCK");
    int generic_i3 = !sway || !*sway;
    if (generic_i3) sway = getenv("I3SOCK"); /* compatible Wayland servers only */
    char hypr[sizeof(out->path)];
    const char *hp = hypr_path(hypr, sizeof(hypr)) ? hypr : NULL;
    out->verify_peer = (!!(niri && *niri) + !!(sway && *sway) + !!hp) > 1;
    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    if (!desktop || !*desktop) desktop = getenv("XDG_SESSION_DESKTOP");
    /* Nested sessions may inherit another compositor's environment. Prefer
     * the explicitly identified desktop, never just the first socket found. */
    int recognized = 0;
    for (const char *p = desktop; p && *p;) {
        size_t len = strcspn(p, ":");
        if (named(p, len, "niri")) {
            recognized = 1; if (pick(out, FOCUS_NIRI, niri)) return 1;
        } else if (named(p, len, "sway") || named(p, len, "swayfx")) {
            recognized = 1;
            if (generic_i3) out->verify_peer = 1;
            if (pick(out, FOCUS_SWAY, sway)) return 1;
        } else if (named(p, len, "Hyprland")) {
            recognized = 1; if (pick(out, FOCUS_HYPRLAND, hp)) return 1;
        }
        p += len;
        if (*p) ++p;
    }
    if (recognized) return 0; /* no usable endpoint for this desktop */
    /* Custom session names often expose only a socket. Ambiguous evidence
     * is not a reason to arm input: use Wayland hints / the explicit hook. */
    out->verify_peer = 1; /* a lone socket might still belong to the parent session */
    int count = pick(out, FOCUS_NIRI, niri);
    count += pick(out, FOCUS_SWAY, sway);
    count += pick(out, FOCUS_HYPRLAND, hp);
    return count == 1;
}

#ifdef FOCUS_SOURCE_TEST
#include <assert.h>
int main(void) {
    focus_endpoint_t e;
    const char *vars[] = {"NIRI_SOCKET", "SWAYSOCK", "HYPRLAND_INSTANCE_SIGNATURE", "I3SOCK",
                          "XDG_RUNTIME_DIR", "XDG_CURRENT_DESKTOP", "XDG_SESSION_DESKTOP"};
    for (size_t i = 0; i < sizeof(vars)/sizeof(*vars); ++i) unsetenv(vars[i]);
    assert(!focus_endpoint_from_env(&e));
    setenv("NIRI_SOCKET", "/niri.sock", 1);
    assert(focus_endpoint_from_env(&e) && e.backend == FOCUS_NIRI && e.verify_peer);
    setenv("SWAYSOCK", "/sway.sock", 1);
    assert(!focus_endpoint_from_env(&e));
    setenv("XDG_CURRENT_DESKTOP", "custom:SwayFX", 1);
    assert(focus_endpoint_from_env(&e) && e.backend == FOCUS_SWAY && !strcmp(e.path, "/sway.sock") && e.verify_peer);
    unsetenv("SWAYSOCK");
    assert(!focus_endpoint_from_env(&e)); /* do not fall back to inherited NIRI_SOCKET */
    setenv("I3SOCK", "/sway-compat.sock", 1);
    assert(focus_endpoint_from_env(&e) && !strcmp(e.path, "/sway-compat.sock"));
    setenv("XDG_CURRENT_DESKTOP", "hYpRlAnD", 1);
    setenv("HYPRLAND_INSTANCE_SIGNATURE", "mouse-trail-test", 1);
    setenv("XDG_RUNTIME_DIR", "/unused-runtime", 1);
    assert(focus_endpoint_from_env(&e) && e.backend == FOCUS_HYPRLAND &&
           !strcmp(e.path, "/unused-runtime/hypr/mouse-trail-test/.socket2.sock"));
    setenv("HYPRLAND_INSTANCE_SIGNATURE", "../wrong", 1);
    assert(!focus_endpoint_from_env(&e));
    unsetenv("NIRI_SOCKET");
    setenv("XDG_CURRENT_DESKTOP", "custom-compositor", 1);
    assert(focus_endpoint_from_env(&e) && e.backend == FOCUS_SWAY && e.verify_peer);
    puts("focus source selection: ok");
    return 0;
}
#endif

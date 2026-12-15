/* Headless: exercise the actual renderer on ordinary process memory, without
 * connecting to Wayland or opening input devices. Link with normal daemon deps. */
#define main mouse_trail_daemon_main
#include "../src/main.c"
#undef main
#include <assert.h>

/* Exercise the daemon's actual enter/motion handlers. Surface tokens are
 * only compared, never sent to Wayland; there is no compositor or evdev fd. */
static void test_pointer_handoff(void) {
    foreground_capture = 0; /* passive path only: surface tokens aren't Wayland proxies */
    num_outputs = 2;
    for (int i = 0; i < num_outputs; i++) {
        output_t *o = &outputs[i];
        o->surface = (struct wl_surface *)(void *)o;
        o->sensor.surface = (struct wl_surface *)(void *)&o->sensor;
        o->sensor.enabled = o->sensor.mapped = 1;
        o->sensor.width = 800; o->sensor.height = 600;
        o->configured = 1;
        o->width = o->cursor_width = 800;
        o->height = o->cursor_height = 600;
        o->global_x = (i - 1) * 800;
    }
    pointer_available = 1;
    trail_init(&trail, 5, 400, 0, 0.8, 1, 1, 1, 1);
    capture_reset(&capture);
    struct wl_surface *a = outputs[0].sensor.surface, *b = outputs[1].sensor.surface;
    /* With probes disabled, an upper enter and raw motion cannot select an output. */
    ptr_enter(NULL, NULL, 1, outputs[0].surface, wl_fixed_from_int(17), wl_fixed_from_int(12));
    input_motion(NULL, 300, 90, 0, 1000);
    assert(capture.output == -1 && !trail.count && !current_pointer_surface);
    ptr_enter(NULL, NULL, 2, a, wl_fixed_from_int(17), wl_fixed_from_int(12));
    assert(capture.output == 0 && trail.pos_x == -783 && trail.pos_y == 12);
    input_motion(NULL, 6, 8, 0, capture.discard_through + 1);
    assert(trail.pos_x == -783 && !trail.count); /* desktop head isn't double-driven */
    ptr_motion(NULL, NULL, 10, wl_fixed_from_int(23), wl_fixed_from_int(20));
    assert(trail.pos_x == -777 && trail.pos_y == 20 && trail.count == 1);
    input_motion(NULL, 6, 8, 0, capture.discard_through); /* already seen */
    input_motion(NULL, 10, 1, 0, capture.discard_through + 1); /* crossing into an app */
    ptr_leave(NULL, NULL, 3, a);
    assert(capture.output == 0 && !capture.desktop_focus && trail.pos_x == -767 && trail.pos_y == 21);
    input_motion(NULL, 3, 0, 0, capture.discard_through + 2);
    assert(trail.pos_x == -764); /* normal evdev continuation over a window */
    /* Arbitrary landing on exposed desktop: break, don't translate old history. */
    ptr_enter(NULL, NULL, 4, b, wl_fixed_from_double(13.25), wl_fixed_from_int(90));
    assert(capture.output == 1 && trail.pos_x == 13.25 && trail.pos_y == 90 && !trail.count);
    input_motion(NULL, 300, 90, 0, capture.discard_through);
    ptr_leave(NULL, NULL, 5, b);
    assert(trail.pos_x == 13.25 && !trail.count);
    assert(handle_control_msg("warp"));
    input_motion(NULL, 10, 0, 0, get_time_ms() + 1);
    assert(!atomic_load(&restart_requested) && capture.output == -1 && !trail.count);
    assert(handle_control_msg("hide") && !trail.visible);
    ptr_enter(NULL, NULL, 6, b, wl_fixed_from_int(15), wl_fixed_from_int(90));
    assert(capture.output == -1);
    assert(handle_control_msg("show") && trail.visible && capture.output == -1);
    /* Combined X/Y reports must still slide along an exterior edge. */
    ptr_enter(NULL, NULL, 7, b, wl_fixed_from_double(799.75), wl_fixed_from_int(90));
    ptr_leave(NULL, NULL, 8, b);
    input_motion(NULL, 10, 12, 0, capture.discard_through + 1);
    assert(trail.pos_x > 799 && trail.pos_x < 800 && fabs(trail.pos_y - 102) < 1e-6);
    input_motion(NULL, -6, -12, 0, capture.discard_through + 2);
    assert(trail.pos_x > 793 && trail.pos_x < 794 && fabs(trail.pos_y - 90) < 1e-6);
    /* Some compositors do not give us distinct global wl_output origins. */
    outputs[1].global_x = outputs[0].global_x;
    assert(output_layout_overlaps(&outputs[0], &outputs[1]));
    ptr_enter(NULL, NULL, 9, a, wl_fixed_from_int(5), wl_fixed_from_int(5));
    ptr_motion(NULL, NULL, 42, wl_fixed_from_int(6), wl_fixed_from_int(5));
    assert(trail.count);
    ptr_enter(NULL, NULL, 10, b, wl_fixed_from_int(6), wl_fixed_from_int(5));
    assert(capture.output == 1 && !trail.count);
    input_desync(NULL);
    assert(capture.output == -1 && !trail.count);
    /* No foreground overrun probe. A real motion on the still-focused low
     * surface can re-anchor even without another enter. */
    input_motion(NULL, 2, 0, 0, get_time_ms() + 1);
    assert(capture.output == -1);
    ptr_motion(NULL, NULL, 43, wl_fixed_from_int(8), wl_fixed_from_int(5));
    assert(capture.output == 1 && trail.pos_x == -792);
    /* Drag outside a low surface during an implicit grab. Out-of-bounds
     * coordinates are not a desktop observation on a different monitor. */
    ptr_motion(NULL, NULL, 44, wl_fixed_from_int(-10), wl_fixed_from_int(6));
    assert(!capture.desktop_focus && trail.pos_x == -792);
    ptr_motion(NULL, NULL, 45, wl_fixed_from_int(9), wl_fixed_from_int(6));
    assert(capture.desktop_focus && trail.pos_x == -791);
    /* A logical transform is applied as a batch, not as physical mode pixels.
     * A later core geometry event cannot overwrite the logical coordinates. */
    output_t *o = &outputs[1];
    logical_position(o, NULL, 123, -55);
    logical_size(o, NULL, 799, 600);
    assert(o->global_x == -800 && o->cursor_width == 800);
    finish_geometry(o, 0, 1);
    o->geometry_x = -7;
    finish_geometry(o, 1, 0);
    assert(o->global_x == 123 && o->global_y == -55 && o->cursor_width == 799 && o->width == 800);
    puts("pointer-handoff: PASS");
}

int main(void) {
    test_pointer_handoff();
    enum { W = 80, H = 30 };
    uint32_t pixels[BUFFER_SLOTS][H][W] = {0};
    output_t out = {.width = W, .height = H, .global_x = -100};
    trail_state_t s;
    trail_init(&s, 2, 1000, 0, 0, 1, 1, 1, 1);
    s.count = 1;
    s.points[0].timestamp_ms = 100;
    s.points[0].y = s.pos_y = 10;
    for (int i = 0; i < BUFFER_SLOTS; ++i) {
        out.buffers[i] = (buffer_slot_t){.data = pixels[i], .width = W,
                                         .height = H, .stride = 4*W};
    }

    /* Each slot returns with a different history. Compare every pixel,
     * including background, to drawing onto a fresh transparent buffer. */
    rect_t committed = {0};
    for (int i = 0; i < 9; ++i) {
        int k = i % BUFFER_SLOTS;
        s.points[0].x = out.global_x + 5 + 7*i;
        s.pos_x = s.points[0].x + 8; /* raw head leads visual sample */
        s.visible = (i != 6);
        rect_t next = trail_bounds(&out, &s, 100);
        rect_t damage = rect_union(committed, next);
        paint_slot(&out.buffers[k], &out, &s, 100, next);
        uint32_t ref[H][W] = {0};
        buffer_slot_t fresh = {.data = ref, .width = W, .height = H, .stride = 4*W};
        paint_slot(&fresh, &out, &s, 100, s.visible ? (rect_t){0,0,W,H} : (rect_t){0});
        assert(memcmp(ref, pixels[k], sizeof ref) == 0);
        if (s.visible) assert(ref[10][(int)s.pos_x-out.global_x] != 0);
        if (i) for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
            if (ref[y][x] != pixels[(i-1)%BUFFER_SLOTS][y][x])
                assert(x >= damage.x && x < damage.x+damage.w &&
                       y >= damage.y && y < damage.y+damage.h);
        }
        committed = next;
    }
    assert(!trail_bounds(&out, &s, 1101).w);
    s.points[0].x = out.global_x - 20;
    s.pos_x = out.global_x + W + 20;
    assert(trail_bounds(&out, &s, 100).w == W); /* crossing segment */
    trail_style_comet = 0;
    assert(!trail_bounds(&out, &s, 100).w); /* off-output dots */
    trail_reanchor(&s, out.global_x + 10, 10);
    for (int k = 0; k < BUFFER_SLOTS; ++k) {
        rect_t reset = trail_bounds(&out, &s, 100);
        assert(!reset.w);
        paint_slot(&out.buffers[k], &out, &s, 100, reset);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) assert(!pixels[k][y][x]);
    }
    puts("render-dirty: PASS");
    return 0;
}

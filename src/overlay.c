#define _GNU_SOURCE
#include "fast_crop.h"

#include <errno.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>
#include <wayland-cursor.h>

#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"

typedef struct OverlayMonitor OverlayMonitor;

typedef struct {
    OverlayMonitor *owner;
    struct wl_buffer *wl_buffer;
    uint32_t *pixels;
    size_t byte_size;
    bool busy;
    PixelRect drawn_bounds;
} ShmBuffer;

struct OverlayMonitor {
    OverlaySession *session;
    const Monitor *monitor;

    struct wl_output *wl_output;
    struct zxdg_output_v1 *xdg_output;
    char name[MONITOR_NAME_MAX];
    int32_t logical_x;
    int32_t logical_y;
    int32_t logical_w;
    int32_t logical_h;

    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    struct wp_viewport *viewport;
    struct wl_callback *frame_callback;
    ShmBuffer buffers[SHM_BUFFER_COUNT];
    PixelRect displayed_bounds;
    int32_t surface_w;
    int32_t surface_h;
    bool configured;
    bool initial_frame_committed;
    bool needs_redraw;
};

struct OverlaySession {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct zxdg_output_manager_v1 *xdg_output_manager;
    struct wp_viewporter *viewporter;

    struct wl_cursor_theme *cursor_theme;
    struct wl_cursor_image *cursor_image;
    struct wl_surface *cursor_surface;

    OverlayMonitor outputs[MAX_MONITORS];
    size_t output_count;

    OverlayMonitor *pointer_output;
    double cursor_x;
    double cursor_y;
    bool dragging;
    double drag_start_x;
    double drag_start_y;
    double drag_end_x;
    double drag_end_y;

    bool running;
    bool debug;
    bool ever_had_input_focus;
    bool has_kbd_focus;
    uint64_t last_activity_ms;
    uint32_t border_color;
    OverlayResult result;
};

static volatile sig_atomic_t g_stop_requested = 0;

static void handle_stop_signal(int sig) {
    (void)sig;
    g_stop_requested = 1;
}

static uint64_t monotonic_ms(void) {
    struct timespec ts = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static bool env_debug_enabled(void) {
    const char *value = getenv("FAST_CROP_DEBUG");
    return value && value[0] != '\0' && strcmp(value, "0") != 0;
}

static void debug_log(const OverlaySession *session, const char *fmt, ...) {
    if (!session || !session->debug) return;
    fprintf(stderr, "fast-crop[%llu]: ", (unsigned long long)monotonic_ms());
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
}

static uint32_t min_u32(uint32_t a, uint32_t b) { return a < b ? a : b; }

static OverlayMonitor *find_output_by_surface(OverlaySession *session,
                                              struct wl_surface *surface) {
    for (size_t i = 0; i < session->output_count; i++) {
        if (session->outputs[i].surface == surface) return &session->outputs[i];
    }
    return NULL;
}

static void try_render_monitor(OverlaySession *session, OverlayMonitor *om);

static void buffer_handle_release(void *data, struct wl_buffer *wl_buffer) {
    (void)wl_buffer;
    ShmBuffer *slot = data;
    slot->busy = false;
    if (slot->owner && slot->owner->needs_redraw) {
        try_render_monitor(slot->owner->session, slot->owner);
    }
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_handle_release
};

static int create_shm_buffer(struct wl_shm *shm,
                             OverlayMonitor *owner,
                             const MonitorImage *image,
                             ShmBuffer *out_slot) {
    size_t byte_size = (size_t)image->width * (size_t)image->height * sizeof(uint32_t);
    if (byte_size == 0 || byte_size > (size_t)INT32_MAX ||
        image->width > (uint32_t)(INT32_MAX / (int32_t)BYTES_PER_PIXEL)) {
        fprintf(stderr, "fast-crop: SHM buffer size out of range\n");
        return 1;
    }
    int32_t stride_bytes = (int32_t)(image->width * BYTES_PER_PIXEL);

    int fd = memfd_create(WAYLAND_SHM_MEMFD_NAME, MFD_CLOEXEC);
    if (fd < 0) {
        perror("fast-crop: memfd_create");
        return 1;
    }
    if (ftruncate(fd, (off_t)byte_size) < 0) {
        perror("fast-crop: ftruncate shm buffer");
        close(fd);
        return 1;
    }

    void *mapped = mmap(NULL, byte_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        perror("fast-crop: mmap shm buffer");
        close(fd);
        return 1;
    }
    fill_dimmed_image(mapped, image);

    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)byte_size);
    close(fd);
    if (!pool) {
        fprintf(stderr, "fast-crop: wl_shm_create_pool failed\n");
        munmap(mapped, byte_size);
        return 1;
    }

    struct wl_buffer *buffer = wl_shm_pool_create_buffer(
        pool, 0, (int32_t)image->width, (int32_t)image->height,
        stride_bytes, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    if (!buffer) {
        fprintf(stderr, "fast-crop: wl_shm_pool_create_buffer failed\n");
        munmap(mapped, byte_size);
        return 1;
    }

    *out_slot = (ShmBuffer){
        .owner = owner,
        .wl_buffer = buffer,
        .pixels = mapped,
        .byte_size = byte_size,
        .busy = false,
        .drawn_bounds = {0, 0, 0, 0}
    };
    wl_buffer_add_listener(buffer, &buffer_listener, out_slot);
    return 0;
}

static void destroy_shm_buffer(ShmBuffer *slot) {
    if (slot->wl_buffer) wl_buffer_destroy(slot->wl_buffer);
    if (slot->pixels) munmap(slot->pixels, slot->byte_size);
    *slot = (ShmBuffer){0};
}

static ShmBuffer *acquire_free_buffer(OverlayMonitor *om) {
    for (size_t i = 0; i < SHM_BUFFER_COUNT; i++) {
        if (om->buffers[i].wl_buffer && !om->buffers[i].busy) {
            return &om->buffers[i];
        }
    }
    return NULL;
}

static void frame_handle_done(void *data,
                              struct wl_callback *callback,
                              uint32_t callback_data) {
    (void)callback_data;
    OverlayMonitor *om = data;
    if (om->frame_callback == callback) om->frame_callback = NULL;
    wl_callback_destroy(callback);

    if (om->needs_redraw) {
        try_render_monitor(om->session, om);
    }
}

static const struct wl_callback_listener frame_listener = {
    .done = frame_handle_done
};

// Double-buffered damage invariant:
//   Wayland forbids mutating a busy SHM buffer, so each monitor alternates
//   between two slots paced by wl_surface_frame. `update_display_buffer` only
//   reports changes inside the chosen slot (`buffer_damage`). Unioning with
//   `displayed_bounds` ensures KWin repaints erased areas when switching from
//   a slot showing a selection box to an already-clean slot.
static void try_render_monitor(OverlaySession *session, OverlayMonitor *om) {
    if (!om->configured || !om->needs_redraw || om->frame_callback != NULL) return;

    ShmBuffer *slot = acquire_free_buffer(om);
    if (!slot) return;

    PixelRect next_selection = {0, 0, 0, 0};
    BorderEdges edges = {false, false, false, false};
    if (session->dragging) {
        LogicalRect drag = logical_rect_from_drag(session->drag_start_x, session->drag_start_y,
                                                  session->drag_end_x, session->drag_end_y);
        map_selection_to_monitor(om->monitor, drag, &next_selection, &edges);
    }

    PixelRect next_bounds = {0, 0, 0, 0};
    PixelRect buffer_damage = {0, 0, 0, 0};
    update_display_buffer(slot->pixels, &om->monitor->image,
                          slot->drawn_bounds, next_selection, edges,
                          session->border_color,
                          &next_bounds, &buffer_damage);
    slot->drawn_bounds = next_bounds;
    om->needs_redraw = false;

    PixelRect screen_damage = pixel_rect_union(om->displayed_bounds, next_bounds);
    PixelRect total_damage = pixel_rect_union(buffer_damage, screen_damage);
    if (pixel_rect_is_empty(total_damage)) return;

    om->frame_callback = wl_surface_frame(om->surface);
    wl_callback_add_listener(om->frame_callback, &frame_listener, om);

    slot->busy = true;
    om->displayed_bounds = next_bounds;
    wl_surface_attach(om->surface, slot->wl_buffer, 0, 0);
    if (om->viewport && om->surface_w > 0 && om->surface_h > 0) {
        wp_viewport_set_destination(om->viewport, om->surface_w, om->surface_h);
    }
    wl_surface_damage_buffer(om->surface,
                             total_damage.x, total_damage.y,
                             total_damage.width, total_damage.height);
    wl_surface_commit(om->surface);
}

static bool monitor_has_drawn_content(const OverlayMonitor *om) {
    if (!pixel_rect_is_empty(om->displayed_bounds)) return true;
    for (size_t i = 0; i < SHM_BUFFER_COUNT; i++) {
        if (!pixel_rect_is_empty(om->buffers[i].drawn_bounds)) return true;
    }
    return false;
}

static void schedule_redraw_for_drag(OverlaySession *session) {
    LogicalRect drag = {0.0, 0.0, 0.0, 0.0};
    if (session->dragging) {
        drag = logical_rect_from_drag(session->drag_start_x, session->drag_start_y,
                                      session->drag_end_x, session->drag_end_y);
    }

    for (size_t i = 0; i < session->output_count; i++) {
        OverlayMonitor *om = &session->outputs[i];
        bool touches = session->dragging &&
                       map_selection_to_monitor(om->monitor, drag, NULL, NULL);
        if (touches || monitor_has_drawn_content(om)) {
            om->needs_redraw = true;
            try_render_monitor(session, om);
        }
    }
}

static void noop_registry_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static void noop_seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static void noop_pointer_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) { (void)d; (void)p; (void)t; (void)a; (void)v; }
static void noop_kbd_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t a, uint32_t b, uint32_t c, uint32_t g) { (void)d; (void)k; (void)s; (void)a; (void)b; (void)c; (void)g; }
static void noop_kbd_repeat(void *d, struct wl_keyboard *k, int32_t r, int32_t dl) { (void)d; (void)k; (void)r; (void)dl; }
static void noop_output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub, const char *mk, const char *md, int32_t tr) { (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sub; (void)mk; (void)md; (void)tr; }
static void noop_output_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) { (void)d; (void)o; (void)f; (void)w; (void)h; (void)r; }
static void noop_output_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void noop_output_scale(void *d, struct wl_output *o, int32_t f) { (void)d; (void)o; (void)f; }
static void noop_output_desc(void *d, struct wl_output *o, const char *desc) { (void)d; (void)o; (void)desc; }
static void noop_xdg_done(void *d, struct zxdg_output_v1 *x) { (void)d; (void)x; }
static void noop_xdg_desc(void *d, struct zxdg_output_v1 *x, const char *desc) { (void)d; (void)x; (void)desc; }

static void layer_surface_configure(void *data,
                                    struct zwlr_layer_surface_v1 *layer_surface,
                                    uint32_t serial,
                                    uint32_t width,
                                    uint32_t height) {
    OverlayMonitor *om = data;
    zwlr_layer_surface_v1_ack_configure(layer_surface, serial);

    om->surface_w = width > 0 ? (int32_t)width : om->logical_w;
    om->surface_h = height > 0 ? (int32_t)height : om->logical_h;
    om->configured = true;
    debug_log(om->session, "layer configure %s serial=%u %ux%u -> %dx%d",
              om->name, serial, width, height, om->surface_w, om->surface_h);

    if (!om->initial_frame_committed && om->buffers[0].wl_buffer) {
        ShmBuffer *initial = &om->buffers[0];
        initial->busy = true;
        wl_surface_attach(om->surface, initial->wl_buffer, 0, 0);
        if (om->viewport && om->surface_w > 0 && om->surface_h > 0) {
            wp_viewport_set_destination(om->viewport, om->surface_w, om->surface_h);
        }
        wl_surface_damage_buffer(om->surface, 0, 0,
                                 (int32_t)om->monitor->image.width,
                                 (int32_t)om->monitor->image.height);
        wl_surface_commit(om->surface);
        om->initial_frame_committed = true;
    } else if (om->needs_redraw) {
        try_render_monitor(om->session, om);
    }
}

static void layer_surface_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    (void)ls;
    OverlayMonitor *om = data;
    debug_log(om->session, "layer closed %s", om->name);
    om->session->result = OVERLAY_CANCELLED;
    om->session->running = false;
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
    .configure = layer_surface_configure,
    .closed = layer_surface_closed
};

static void apply_crosshair_cursor(OverlaySession *session, uint32_t serial) {
    if (!session->pointer || !session->cursor_surface || !session->cursor_image) return;
    struct wl_buffer *buf = wl_cursor_image_get_buffer(session->cursor_image);
    if (!buf) return;

    wl_surface_attach(session->cursor_surface, buf, 0, 0);
    wl_surface_damage_buffer(session->cursor_surface, 0, 0,
                             (int32_t)session->cursor_image->width,
                             (int32_t)session->cursor_image->height);
    wl_surface_commit(session->cursor_surface);
    wl_pointer_set_cursor(session->pointer, serial, session->cursor_surface,
                          (int32_t)session->cursor_image->hotspot_x,
                          (int32_t)session->cursor_image->hotspot_y);
}

static void update_global_cursor(OverlaySession *session,
                                 OverlayMonitor *om,
                                 wl_fixed_t surface_x,
                                 wl_fixed_t surface_y) {
    session->cursor_x = (double)om->logical_x + wl_fixed_to_double(surface_x);
    session->cursor_y = (double)om->logical_y + wl_fixed_to_double(surface_y);
    if (session->dragging) {
        session->drag_end_x = session->cursor_x;
        session->drag_end_y = session->cursor_y;
        schedule_redraw_for_drag(session);
    }
}

static void pointer_handle_enter(void *data, struct wl_pointer *p, uint32_t serial,
                                 struct wl_surface *surface,
                                 wl_fixed_t sx, wl_fixed_t sy) {
    (void)p;
    OverlaySession *session = data;
    OverlayMonitor *om = find_output_by_surface(session, surface);
    if (!om) return;

    session->pointer_output = om;
    session->ever_had_input_focus = true;
    session->last_activity_ms = monotonic_ms();
    debug_log(session, "ptr enter %s serial=%u", om->name, serial);
    apply_crosshair_cursor(session, serial);
    update_global_cursor(session, om, sx, sy);
}

static void pointer_handle_leave(void *data, struct wl_pointer *p, uint32_t serial,
                                 struct wl_surface *surface) {
    (void)p; (void)serial;
    OverlaySession *session = data;
    if (session->pointer_output && session->pointer_output->surface == surface) {
        debug_log(session, "ptr leave %s", session->pointer_output->name);
        session->pointer_output = NULL;
    }
}

static void pointer_handle_motion(void *data, struct wl_pointer *p, uint32_t time,
                                  wl_fixed_t sx, wl_fixed_t sy) {
    (void)p; (void)time;
    OverlaySession *session = data;
    if (!session->pointer_output) return;
    session->last_activity_ms = monotonic_ms();
    update_global_cursor(session, session->pointer_output, sx, sy);
}

static void pointer_handle_button(void *data, struct wl_pointer *p, uint32_t serial,
                                  uint32_t time, uint32_t button, uint32_t state) {
    (void)p; (void)serial; (void)time;
    OverlaySession *session = data;
    session->ever_had_input_focus = true;
    session->last_activity_ms = monotonic_ms();
    debug_log(session, "ptr button=%u state=%u ptr_out=%s dragging=%d",
              button, state, session->pointer_output ? session->pointer_output->name : "none",
              session->dragging ? 1 : 0);

    if (button == BTN_RIGHT && state == WL_POINTER_BUTTON_STATE_PRESSED) {
        session->result = OVERLAY_CANCELLED;
        session->running = false;
        return;
    }
    if (button != BTN_LEFT) return;

    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        // Cancel instead of trapping the user if the compositor delivered a
        // click without a preceding wl_pointer.enter on any overlay output.
        if (!session->pointer_output) {
            fprintf(stderr, "fast-crop: left-click without pointer_output; cancelling\n");
            session->result = OVERLAY_CANCELLED;
            session->running = false;
            return;
        }
        session->dragging = true;
        session->drag_start_x = session->cursor_x;
        session->drag_start_y = session->cursor_y;
        session->drag_end_x = session->cursor_x;
        session->drag_end_y = session->cursor_y;
        schedule_redraw_for_drag(session);
    } else if (state == WL_POINTER_BUTTON_STATE_RELEASED && session->dragging) {
        session->dragging = false;
        LogicalRect final_rect = logical_rect_from_drag(session->drag_start_x, session->drag_start_y,
                                                        session->drag_end_x, session->drag_end_y);
        session->result = (final_rect.width < MIN_SELECTION_LOGICAL_PX ||
                           final_rect.height < MIN_SELECTION_LOGICAL_PX)
                        ? OVERLAY_CANCELLED : OVERLAY_CONFIRMED;
        session->running = false;
    }
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_handle_enter,
    .leave = pointer_handle_leave,
    .motion = pointer_handle_motion,
    .button = pointer_handle_button,
    .axis = noop_pointer_axis
};

static void keyboard_handle_keymap(void *d, struct wl_keyboard *k,
                                   uint32_t fmt, int32_t fd, uint32_t size) {
    (void)d; (void)k; (void)fmt; (void)size;
    if (fd >= 0) close(fd);
}

static void keyboard_handle_enter(void *data, struct wl_keyboard *k, uint32_t serial,
                                  struct wl_surface *surface, struct wl_array *keys) {
    (void)k; (void)keys;
    OverlaySession *session = data;
    OverlayMonitor *om = find_output_by_surface(session, surface);
    session->has_kbd_focus = true;
    session->ever_had_input_focus = true;
    session->last_activity_ms = monotonic_ms();
    debug_log(session, "kbd enter %s serial=%u", om ? om->name : "unknown", serial);
}

static void keyboard_handle_leave(void *data, struct wl_keyboard *k, uint32_t serial,
                                  struct wl_surface *surface) {
    (void)k; (void)serial; (void)surface;
    OverlaySession *session = data;
    session->has_kbd_focus = false;
    debug_log(session, "kbd leave");
}

static void keyboard_handle_key(void *data, struct wl_keyboard *k, uint32_t serial,
                                uint32_t time, uint32_t key, uint32_t state) {
    (void)k; (void)serial; (void)time;
    OverlaySession *session = data;
    session->ever_had_input_focus = true;
    session->last_activity_ms = monotonic_ms();
    debug_log(session, "kbd key=%u state=%u", key, state);
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED && (key == KEY_ESC || key == KEY_Q)) {
        session->result = OVERLAY_CANCELLED;
        session->running = false;
    }
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_handle_keymap,
    .enter = keyboard_handle_enter,
    .leave = keyboard_handle_leave,
    .key = keyboard_handle_key,
    .modifiers = noop_kbd_mods,
    .repeat_info = noop_kbd_repeat
};

static void seat_handle_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
    OverlaySession *session = data;
    debug_log(session, "seat caps=0x%x", caps);

    bool has_ptr = (caps & WL_SEAT_CAPABILITY_POINTER) != 0;
    if (has_ptr && !session->pointer) {
        session->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(session->pointer, &pointer_listener, session);
    } else if (!has_ptr && session->pointer) {
        wl_pointer_release(session->pointer);
        session->pointer = NULL;
        session->pointer_output = NULL;
        session->dragging = false;
    }

    bool has_kbd = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
    if (has_kbd && !session->keyboard) {
        session->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(session->keyboard, &keyboard_listener, session);
    } else if (!has_kbd && session->keyboard) {
        wl_keyboard_release(session->keyboard);
        session->keyboard = NULL;
        session->has_kbd_focus = false;
    }
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_handle_capabilities,
    .name = noop_seat_name
};

static void wl_output_handle_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    OverlayMonitor *om = data;
    if (om->name[0] == '\0' && name && name[0] != '\0') {
        snprintf(om->name, sizeof(om->name), "%s", name);
    }
}

static const struct wl_output_listener wl_output_listener = {
    .geometry = noop_output_geometry,
    .mode = noop_output_mode,
    .done = noop_output_done,
    .scale = noop_output_scale,
    .name = wl_output_handle_name,
    .description = noop_output_desc
};

static void xdg_output_handle_pos(void *data, struct zxdg_output_v1 *x, int32_t px, int32_t py) {
    (void)x;
    OverlayMonitor *om = data;
    om->logical_x = px;
    om->logical_y = py;
}

static void xdg_output_handle_size(void *data, struct zxdg_output_v1 *x, int32_t w, int32_t h) {
    (void)x;
    OverlayMonitor *om = data;
    om->logical_w = w;
    om->logical_h = h;
}

static void xdg_output_handle_name(void *data, struct zxdg_output_v1 *x, const char *name) {
    (void)x;
    OverlayMonitor *om = data;
    if (name && name[0] != '\0') {
        snprintf(om->name, sizeof(om->name), "%s", name);
    }
}

static const struct zxdg_output_v1_listener xdg_output_listener = {
    .logical_position = xdg_output_handle_pos,
    .logical_size = xdg_output_handle_size,
    .done = noop_xdg_done,
    .name = xdg_output_handle_name,
    .description = noop_xdg_desc
};

static void registry_handle_global(void *data, struct wl_registry *registry,
                                   uint32_t name, const char *interface, uint32_t version) {
    OverlaySession *session = data;

    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        session->compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
                                               min_u32(version, 4U));
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        session->shm = wl_registry_bind(registry, name, &wl_shm_interface,
                                        min_u32(version, 1U));
    } else if (strcmp(interface, wl_seat_interface.name) == 0 && !session->seat) {
        session->seat = wl_registry_bind(registry, name, &wl_seat_interface,
                                         min_u32(version, 4U));
        wl_seat_add_listener(session->seat, &seat_listener, session);
    } else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        session->layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface,
                                                min_u32(version, 1U));
    } else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
        session->xdg_output_manager = wl_registry_bind(registry, name, &zxdg_output_manager_v1_interface,
                                                       min_u32(version, 3U));
    } else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
        session->viewporter = wl_registry_bind(registry, name, &wp_viewporter_interface,
                                               min_u32(version, 1U));
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        if (session->output_count >= MAX_MONITORS) return;
        OverlayMonitor *om = &session->outputs[session->output_count++];
        memset(om, 0, sizeof(*om));
        om->session = session;
        om->wl_output = wl_registry_bind(registry, name, &wl_output_interface,
                                         min_u32(version, 4U));
        wl_output_add_listener(om->wl_output, &wl_output_listener, om);
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_handle_global,
    .global_remove = noop_registry_remove
};

static void setup_crosshair_cursor(OverlaySession *session) {
    session->cursor_theme = wl_cursor_theme_load(
        getenv("XCURSOR_THEME"), CURSOR_SIZE, session->shm);
    if (!session->cursor_theme) return;

    struct wl_cursor *cursor = wl_cursor_theme_get_cursor(session->cursor_theme, CURSOR_NAME);
    if (!cursor || cursor->image_count == 0) return;

    session->cursor_image = cursor->images[0];
    session->cursor_surface = wl_compositor_create_surface(session->compositor);
}

static void destroy_freeze_surfaces(OverlaySession *session) {
    for (size_t i = 0; i < session->output_count; i++) {
        OverlayMonitor *om = &session->outputs[i];
        if (om->frame_callback) {
            wl_callback_destroy(om->frame_callback);
            om->frame_callback = NULL;
        }
        if (om->layer_surface) {
            zwlr_layer_surface_v1_destroy(om->layer_surface);
            om->layer_surface = NULL;
        }
        if (om->viewport) {
            wp_viewport_destroy(om->viewport);
            om->viewport = NULL;
        }
        if (om->surface) {
            wl_surface_destroy(om->surface);
            om->surface = NULL;
        }
        for (size_t b = 0; b < SHM_BUFFER_COUNT; b++) {
            destroy_shm_buffer(&om->buffers[b]);
        }
        om->displayed_bounds = (PixelRect){0, 0, 0, 0};
        om->configured = false;
        om->initial_frame_committed = false;
        om->needs_redraw = false;
    }

    if (session->cursor_surface) {
        wl_surface_destroy(session->cursor_surface);
        session->cursor_surface = NULL;
    }
    if (session->cursor_theme) {
        wl_cursor_theme_destroy(session->cursor_theme);
        session->cursor_theme = NULL;
    }
    session->cursor_image = NULL;
    session->pointer_output = NULL;

    wl_display_flush(session->display);
}

// Per-monitor freeze surface via wlr-layer-shell + wp_viewporter:
//   Attach the full native-resolution buffer and let wp_viewport_set_destination
//   fit it to logical_w x logical_h for 1:1 sharpness at fractional scales.
//   Commit an empty surface first because wp_viewport_set_destination(0, 0) is a
//   protocol error; set the destination inside layer_surface_configure.
static int create_monitor_freeze_surface(OverlaySession *session,
                                         OverlayMonitor *om,
                                         const Monitor *mon) {
    om->monitor = mon;
    for (size_t b = 0; b < SHM_BUFFER_COUNT; b++) {
        if (create_shm_buffer(session->shm, om, &mon->image, &om->buffers[b]) != 0) {
            return 1;
        }
    }

    om->surface = wl_compositor_create_surface(session->compositor);
    if (!om->surface) return 1;

    struct wl_region *opaque = wl_compositor_create_region(session->compositor);
    if (opaque) {
        wl_region_add(opaque, 0, 0, INT32_MAX, INT32_MAX);
        wl_surface_set_opaque_region(om->surface, opaque);
        wl_region_destroy(opaque);
    }

    om->viewport = wp_viewporter_get_viewport(session->viewporter, om->surface);
    if (!om->viewport) return 1;

    om->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        session->layer_shell, om->surface, om->wl_output,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, WAYLAND_LAYER_NAMESPACE);
    if (!om->layer_surface) return 1;

    uint32_t all_edges = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP
                       | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM
                       | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
                       | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    zwlr_layer_surface_v1_set_anchor(om->layer_surface, all_edges);
    zwlr_layer_surface_v1_set_exclusive_zone(om->layer_surface, WAYLAND_EXCLUSIVE_IGNORE);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        om->layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
    zwlr_layer_surface_v1_add_listener(om->layer_surface, &layer_surface_listener, om);

    wl_surface_commit(om->surface);
    return 0;
}

// Two-roundtrip Wayland discovery + output compaction:
//   Roundtrip 1 binds globals and wl_outputs; roundtrip 2 fetches xdg-output
//   logical geometry and connector names. Inactive outputs are dropped and
//   compacted in-place, updating wl_output user data so future events never
//   write to a stale array slot.
int overlay_connect_and_discover(OverlaySession **out_session,
                                 Monitor *monitors,
                                 size_t *out_count) {
    *out_session = NULL;
    *out_count = 0;

    OverlaySession *session = calloc(1, sizeof(*session));
    if (!session) {
        perror("fast-crop: allocate overlay session");
        return 1;
    }
    session->debug = env_debug_enabled();

    session->display = wl_display_connect(NULL);
    if (!session->display) {
        fprintf(stderr, "fast-crop: failed to connect to Wayland display\n");
        free(session);
        return 1;
    }

    session->registry = wl_display_get_registry(session->display);
    wl_registry_add_listener(session->registry, &registry_listener, session);

    if (wl_display_roundtrip(session->display) < 0) {
        fprintf(stderr, "fast-crop: Wayland initial roundtrip failed\n");
        overlay_disconnect(session);
        return 1;
    }

    if (!session->compositor || !session->shm || !session->layer_shell ||
        !session->xdg_output_manager || !session->viewporter || !session->seat) {
        fprintf(stderr, "fast-crop: compositor missing required Wayland globals "
                        "(compositor/shm/seat/wlr-layer-shell/xdg-output/viewporter)\n");
        overlay_disconnect(session);
        return 1;
    }

    for (size_t i = 0; i < session->output_count; i++) {
        OverlayMonitor *om = &session->outputs[i];
        om->xdg_output = zxdg_output_manager_v1_get_xdg_output(
            session->xdg_output_manager, om->wl_output);
        zxdg_output_v1_add_listener(om->xdg_output, &xdg_output_listener, om);
    }

    if (wl_display_roundtrip(session->display) < 0) {
        fprintf(stderr, "fast-crop: Wayland output discovery roundtrip failed\n");
        overlay_disconnect(session);
        return 1;
    }

    size_t active_count = 0;
    for (size_t i = 0; i < session->output_count; i++) {
        OverlayMonitor *om = &session->outputs[i];
        if (om->xdg_output) {
            zxdg_output_v1_destroy(om->xdg_output);
            om->xdg_output = NULL;
        }

        if (om->name[0] == '\0' || om->logical_w <= 0 || om->logical_h <= 0) {
            if (om->wl_output) {
                wl_output_destroy(om->wl_output);
                om->wl_output = NULL;
            }
            continue;
        }

        if (active_count != i) {
            session->outputs[active_count] = *om;
        }
        OverlayMonitor *kept = &session->outputs[active_count];
        kept->session = session;
        wl_output_set_user_data(kept->wl_output, kept);

        Monitor *dst = &monitors[active_count];
        memset(dst, 0, sizeof(*dst));
        snprintf(dst->name, sizeof(dst->name), "%s", kept->name);
        dst->logical_x = kept->logical_x;
        dst->logical_y = kept->logical_y;
        dst->logical_w = kept->logical_w;
        dst->logical_h = kept->logical_h;
        active_count++;
    }
    session->output_count = active_count;

    if (active_count == 0) {
        fprintf(stderr, "fast-crop: no active Wayland monitors found\n");
        overlay_disconnect(session);
        return 1;
    }

    *out_session = session;
    *out_count = active_count;
    return 0;
}

static int remaining_timeout_ms(const OverlaySession *session,
                                uint64_t start_ms,
                                uint64_t now_ms,
                                bool *out_no_focus) {
    uint64_t deadline_ms;
    if (!session->ever_had_input_focus) {
        deadline_ms = start_ms + OVERLAY_NO_FOCUS_TIMEOUT_MS;
        *out_no_focus = true;
    } else {
        uint64_t base_ms = session->last_activity_ms >= start_ms ? session->last_activity_ms : start_ms;
        deadline_ms = base_ms + OVERLAY_IDLE_TIMEOUT_MS;
        *out_no_focus = false;
    }
    if (now_ms >= deadline_ms) return 0;
    uint64_t delta = deadline_ms - now_ms;
    return delta > (uint64_t)INT_MAX ? INT_MAX : (int)delta;
}

static void log_timeout_cancel(bool no_focus) {
    if (no_focus) {
        fprintf(stderr, "fast-crop: no pointer/keyboard focus within %u ms; cancelling\n",
                OVERLAY_NO_FOCUS_TIMEOUT_MS);
        return;
    }
    fprintf(stderr, "fast-crop: overlay idle for %u ms; cancelling\n",
            OVERLAY_IDLE_TIMEOUT_MS);
}

// Guard the exclusive overlay event loop with ppoll() deadlines and masked
// signal wakeup so lost compositor focus, stalled input, or SIGTERM always
// unfreeze the desktop without a missed-signal race.
static int run_overlay_event_loop(OverlaySession *session, const sigset_t *poll_mask) {
    uint64_t start_ms = monotonic_ms();
    if (session->last_activity_ms == 0) session->last_activity_ms = start_ms;

    while (session->running) {
        if (g_stop_requested) {
            fprintf(stderr, "fast-crop: interrupted; cancelling overlay\n");
            session->result = OVERLAY_CANCELLED;
            return 0;
        }

        while (wl_display_prepare_read(session->display) != 0) {
            if (wl_display_dispatch_pending(session->display) < 0) return -1;
            if (!session->running) return 0;
        }

        bool need_pollout = false;
        if (wl_display_flush(session->display) < 0) {
            if (errno != EAGAIN) {
                wl_display_cancel_read(session->display);
                return -1;
            }
            need_pollout = true;
        }

        bool no_focus = false;
        int timeout_ms = remaining_timeout_ms(session, start_ms, monotonic_ms(), &no_focus);
        if (timeout_ms <= 0) {
            wl_display_cancel_read(session->display);
            log_timeout_cancel(no_focus);
            session->result = OVERLAY_CANCELLED;
            return 0;
        }

        struct pollfd pfd = {
            .fd = wl_display_get_fd(session->display),
            .events = (short)(POLLIN | (need_pollout ? POLLOUT : 0))
        };
        struct timespec ts = {
            .tv_sec = timeout_ms / 1000,
            .tv_nsec = (long)(timeout_ms % 1000) * 1000000L
        };
        int ready = ppoll(&pfd, 1, &ts, poll_mask);
        if (ready < 0) {
            int saved_errno = errno;
            wl_display_cancel_read(session->display);
            if (saved_errno == EINTR) continue;
            return -1;
        }
        if (ready == 0) {
            wl_display_cancel_read(session->display);
            log_timeout_cancel(no_focus);
            session->result = OVERLAY_CANCELLED;
            return 0;
        }

        if (pfd.revents & POLLOUT) {
            if (wl_display_flush(session->display) < 0 && errno != EAGAIN) {
                wl_display_cancel_read(session->display);
                return -1;
            }
        }
        if (pfd.revents & POLLIN) {
            if (wl_display_read_events(session->display) < 0) return -1;
            if (wl_display_dispatch_pending(session->display) < 0) return -1;
        } else {
            wl_display_cancel_read(session->display);
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
        }
    }
    return 0;
}

OverlayResult overlay_freeze_and_select(OverlaySession *session,
                                        const Monitor *monitors,
                                        size_t monitor_count,
                                        uint32_t border_color,
                                        LogicalRect *out_selection) {
    if (!session || !monitors || monitor_count != session->output_count) {
        return OVERLAY_FAILED;
    }

    session->pointer_output = NULL;
    session->dragging = false;
    session->running = true;
    session->ever_had_input_focus = false;
    session->has_kbd_focus = false;
    session->last_activity_ms = 0;
    session->border_color = border_color;
    session->result = OVERLAY_CANCELLED;
    g_stop_requested = 0;

    setup_crosshair_cursor(session);

    for (size_t i = 0; i < session->output_count; i++) {
        if (create_monitor_freeze_surface(session, &session->outputs[i], &monitors[i]) != 0) {
            destroy_freeze_surfaces(session);
            return OVERLAY_FAILED;
        }
    }

    if (wl_display_roundtrip(session->display) < 0) {
        destroy_freeze_surfaces(session);
        return OVERLAY_FAILED;
    }

    struct sigaction sa = {0};
    sa.sa_handler = handle_stop_signal;
    sigemptyset(&sa.sa_mask);
    struct sigaction old_term, old_int, old_hup;
    sigaction(SIGTERM, &sa, &old_term);
    sigaction(SIGINT, &sa, &old_int);
    sigaction(SIGHUP, &sa, &old_hup);

    sigset_t block_set, orig_mask;
    sigemptyset(&block_set);
    sigaddset(&block_set, SIGTERM);
    sigaddset(&block_set, SIGINT);
    sigaddset(&block_set, SIGHUP);
    sigprocmask(SIG_BLOCK, &block_set, &orig_mask);

    int loop_rc = run_overlay_event_loop(session, &orig_mask);

    sigprocmask(SIG_SETMASK, &orig_mask, NULL);
    sigaction(SIGTERM, &old_term, NULL);
    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGHUP, &old_hup, NULL);

    if (loop_rc < 0) {
        session->result = OVERLAY_FAILED;
    }

    destroy_freeze_surfaces(session);
    debug_log(session, "overlay exit result=%d ever_focus=%d kbd_focus=%d",
              (int)session->result, session->ever_had_input_focus ? 1 : 0,
              session->has_kbd_focus ? 1 : 0);

    if (session->result == OVERLAY_CONFIRMED && out_selection) {
        *out_selection = logical_rect_from_drag(session->drag_start_x, session->drag_start_y,
                                                session->drag_end_x, session->drag_end_y);
    }
    return session->result;
}

void overlay_disconnect(OverlaySession *session) {
    if (!session) return;

    if (session->display) destroy_freeze_surfaces(session);

    for (size_t i = 0; i < session->output_count; i++) {
        if (session->outputs[i].xdg_output) zxdg_output_v1_destroy(session->outputs[i].xdg_output);
        if (session->outputs[i].wl_output) wl_output_destroy(session->outputs[i].wl_output);
    }

    if (session->pointer) {
        wl_pointer_release(session->pointer);
        session->pointer = NULL;
    }
    if (session->keyboard) {
        wl_keyboard_release(session->keyboard);
        session->keyboard = NULL;
    }

    if (session->seat) wl_seat_destroy(session->seat);
    if (session->viewporter) wp_viewporter_destroy(session->viewporter);
    if (session->xdg_output_manager) zxdg_output_manager_v1_destroy(session->xdg_output_manager);
    if (session->layer_shell) zwlr_layer_shell_v1_destroy(session->layer_shell);
    if (session->shm) wl_shm_destroy(session->shm);
    if (session->compositor) wl_compositor_destroy(session->compositor);
    if (session->registry) wl_registry_destroy(session->registry);
    if (session->display) wl_display_disconnect(session->display);

    free(session);
}

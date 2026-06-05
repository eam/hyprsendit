/* Wayland overlay picker.
 *
 * One zwlr_layer_surface_v1 per output, on the Overlay layer, anchored to all
 * edges so it covers the whole monitor and sits above normal windows (the slurp
 * trick: owning a surface is what lets us legitimately receive the click). We
 * read each output's logical position via xdg-output so we can convert a
 * surface-local click into a global coordinate, then hit-test it against the
 * Hyprland window rectangles. */
#define _GNU_SOURCE /* memfd_create */

#include "picker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <wayland-client.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"

#define MAX_OUTPUTS 16
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#define KEY_ESC 1

/* Appearance (ARGB8888, premultiplied alpha). */
#define DIM_ALPHA 0x66
static const uint32_t ACCENT = 0xFF50A0FF; /* opaque blue: A=FF R=50 G=A0 B=FF */
static const uint32_t CLEAR = 0x00000000;  /* fully transparent (window shows) */
#define BORDER_PX 3

typedef struct {
    struct wl_output *output;
    uint32_t wl_name; /* registry name, for hotplug removal */
    struct zxdg_output_v1 *xdg;
    int lx, ly;   /* logical position (global coords) */
    int lw, lh;   /* logical size */
    int scale;
    int have_logical;

    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer;
    int width, height; /* configured logical size */
    int configured;

    void *data;
    size_t data_size;
    struct wl_buffer *buffer;
    int buf_w, buf_h;
} Overlay;

typedef struct {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct zxdg_output_manager_v1 *xdg_output_mgr;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;

    Overlay overlays[MAX_OUTPUTS];
    int n_overlays;

    Window *wins;
    size_t n_wins;
    int hovered; /* index into wins, or -1 */
    double gx, gy;
    Overlay *ptr_over;

    int done;
    int cancelled;
    unsigned long long result;
} App;

static App g;
static char g_err[256];
static int g_shutdown; /* set during teardown: stop drawing into freed buffers */

const char *picker_last_error(void) {
    return g_err;
}

/* ---- drawing ---------------------------------------------------------- */

static void fill_rect(uint32_t *px, int W, int H, int x0, int y0, int x1, int y1,
                      uint32_t color) {
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > W)
        x1 = W;
    if (y1 > H)
        y1 = H;
    for (int y = y0; y < y1; y++) {
        uint32_t *row = px + (size_t)y * W;
        for (int x = x0; x < x1; x++)
            row[x] = color;
    }
}

static int overlay_alloc_buffer(Overlay *o) {
    int w = o->width * o->scale;
    int h = o->height * o->scale;
    if (w <= 0 || h <= 0)
        return -1;
    if (o->buffer && o->buf_w == w && o->buf_h == h)
        return 0; /* reuse */
    if (o->buffer) {
        wl_buffer_destroy(o->buffer);
        o->buffer = NULL;
    }
    if (o->data) {
        munmap(o->data, o->data_size);
        o->data = NULL;
    }
    size_t size = (size_t)w * h * 4;
    int fd = memfd_create("hyprsendit", MFD_CLOEXEC);
    if (fd < 0) {
        snprintf(g_err, sizeof(g_err), "memfd_create failed");
        return -1;
    }
    if (ftruncate(fd, size) < 0) {
        close(fd);
        return -1;
    }
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        return -1;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(g.shm, fd, size);
    o->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    o->data = data;
    o->data_size = size;
    o->buf_w = w;
    o->buf_h = h;
    return 0;
}

static void overlay_draw(Overlay *o) {
    if (g_shutdown || !o->configured)
        return;
    if (overlay_alloc_buffer(o) != 0)
        return;
    uint32_t *px = (uint32_t *)o->data;
    int W = o->buf_w, H = o->buf_h;

    /* Dim the whole monitor. */
    fill_rect(px, W, H, 0, 0, W, H, (uint32_t)DIM_ALPHA << 24);

    /* Spotlight the hovered window if it falls on this output. */
    if (g.hovered >= 0) {
        const Window *win = &g.wins[g.hovered];
        int s = o->scale;
        int x0 = (win->x - o->lx) * s;
        int y0 = (win->y - o->ly) * s;
        int x1 = (win->x + win->w - o->lx) * s;
        int y1 = (win->y + win->h - o->ly) * s;
        if (x1 > 0 && y1 > 0 && x0 < W && y0 < H) {
            int b = BORDER_PX * s;
            fill_rect(px, W, H, x0, y0, x1, y1, ACCENT);     /* border frame */
            fill_rect(px, W, H, x0 + b, y0 + b, x1 - b, y1 - b, CLEAR); /* clear interior */
        }
    }

    wl_surface_set_buffer_scale(o->surface, o->scale);
    wl_surface_attach(o->surface, o->buffer, 0, 0);
    wl_surface_damage_buffer(o->surface, 0, 0, W, H);
    wl_surface_commit(o->surface);
}

static void redraw_all(void) {
    for (int i = 0; i < g.n_overlays; i++)
        overlay_draw(&g.overlays[i]);
}

/* ---- hit testing ------------------------------------------------------ */

static void recompute_hovered(void) {
    int best = -1;
    for (size_t i = 0; i < g.n_wins; i++) {
        if (!window_contains(&g.wins[i], g.gx, g.gy))
            continue;
        if (best < 0 || window_more_on_top(&g.wins[i], &g.wins[best]) > 0)
            best = (int)i;
    }
    if (best != g.hovered) {
        g.hovered = best;
        redraw_all();
    }
}

static Overlay *overlay_for_surface(struct wl_surface *s) {
    for (int i = 0; i < g.n_overlays; i++)
        if (g.overlays[i].surface == s)
            return &g.overlays[i];
    return NULL;
}

/* ---- layer surface ---------------------------------------------------- */

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer,
                            uint32_t serial, uint32_t w, uint32_t h) {
    Overlay *o = data;
    zwlr_layer_surface_v1_ack_configure(layer, serial);
    if (w > 0)
        o->width = (int)w;
    if (h > 0)
        o->height = (int)h;
    o->configured = 1;
    overlay_draw(o);
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer) {
    (void)data;
    (void)layer;
    g.done = 1;
    g.cancelled = 1;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure = layer_configure,
    .closed = layer_closed,
};

/* ---- xdg output (logical geometry) ------------------------------------ */

static void xdg_logical_position(void *data, struct zxdg_output_v1 *xdg, int32_t x,
                                 int32_t y) {
    (void)xdg;
    Overlay *o = data;
    o->lx = x;
    o->ly = y;
    o->have_logical = 1;
}

static void xdg_logical_size(void *data, struct zxdg_output_v1 *xdg, int32_t w,
                             int32_t h) {
    (void)xdg;
    Overlay *o = data;
    o->lw = w;
    o->lh = h;
}

static void xdg_output_done(void *d, struct zxdg_output_v1 *x) {
    (void)d;
    (void)x;
}
static void xdg_output_name(void *d, struct zxdg_output_v1 *x, const char *n) {
    (void)d;
    (void)x;
    (void)n;
}
static void xdg_output_desc(void *d, struct zxdg_output_v1 *x, const char *n) {
    (void)d;
    (void)x;
    (void)n;
}

static const struct zxdg_output_v1_listener xdg_output_listener = {
    .logical_position = xdg_logical_position,
    .logical_size = xdg_logical_size,
    .done = xdg_output_done,
    .name = xdg_output_name,
    .description = xdg_output_desc,
};

/* ---- wl_output (scale) ------------------------------------------------ */

static void output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t sp, const char *make,
                            const char *model, int32_t tr) {
    (void)d;
    (void)o;
    (void)x;
    (void)y;
    (void)pw;
    (void)ph;
    (void)sp;
    (void)make;
    (void)model;
    (void)tr;
}
static void output_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h,
                        int32_t r) {
    (void)d;
    (void)o;
    (void)f;
    (void)w;
    (void)h;
    (void)r;
}
static void output_done(void *d, struct wl_output *o) {
    (void)d;
    (void)o;
}
static void output_scale(void *data, struct wl_output *o, int32_t scale) {
    (void)o;
    Overlay *ov = data;
    if (scale > 0)
        ov->scale = scale;
}
static void output_name(void *d, struct wl_output *o, const char *n) {
    (void)d;
    (void)o;
    (void)n;
}
static void output_description(void *d, struct wl_output *o, const char *n) {
    (void)d;
    (void)o;
    (void)n;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
    .name = output_name,
    .description = output_description,
};

/* ---- pointer ---------------------------------------------------------- */

static void pointer_enter(void *d, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
    (void)d;
    (void)serial;
    /* Hide the cursor for an xprop-like crosshair-free spotlight. */
    wl_pointer_set_cursor(p, serial, NULL, 0, 0);
    Overlay *o = overlay_for_surface(surface);
    if (!o)
        return;
    g.ptr_over = o;
    g.gx = o->lx + wl_fixed_to_double(sx);
    g.gy = o->ly + wl_fixed_to_double(sy);
    recompute_hovered();
}

static void pointer_leave(void *d, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface) {
    (void)d;
    (void)p;
    (void)serial;
    (void)surface;
}

static void pointer_motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t sx,
                           wl_fixed_t sy) {
    (void)d;
    (void)p;
    (void)time;
    if (!g.ptr_over)
        return;
    g.gx = g.ptr_over->lx + wl_fixed_to_double(sx);
    g.gy = g.ptr_over->ly + wl_fixed_to_double(sy);
    recompute_hovered();
}

static void pointer_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time,
                           uint32_t button, uint32_t state) {
    (void)d;
    (void)p;
    (void)serial;
    (void)time;
    if (state != WL_POINTER_BUTTON_STATE_PRESSED)
        return;
    if (button == BTN_LEFT) {
        if (g.hovered >= 0) {
            g.result = g.wins[g.hovered].address;
            g.cancelled = 0;
        } else {
            g.cancelled = 1; /* clicked empty space */
        }
        g.done = 1;
    } else if (button == BTN_RIGHT) {
        g.cancelled = 1;
        g.done = 1;
    }
}

static void pointer_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a,
                         wl_fixed_t v) {
    (void)d;
    (void)p;
    (void)t;
    (void)a;
    (void)v;
}
static void pointer_frame(void *d, struct wl_pointer *p) {
    (void)d;
    (void)p;
}
static void pointer_axis_source(void *d, struct wl_pointer *p, uint32_t s) {
    (void)d;
    (void)p;
    (void)s;
}
static void pointer_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) {
    (void)d;
    (void)p;
    (void)t;
    (void)a;
}
static void pointer_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) {
    (void)d;
    (void)p;
    (void)a;
    (void)v;
}
static void pointer_axis_value120(void *d, struct wl_pointer *p, uint32_t a, int32_t v) {
    (void)d;
    (void)p;
    (void)a;
    (void)v;
}
static void pointer_axis_relative_direction(void *d, struct wl_pointer *p, uint32_t a,
                                            uint32_t dir) {
    (void)d;
    (void)p;
    (void)a;
    (void)dir;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
    .axis_value120 = pointer_axis_value120,
    .axis_relative_direction = pointer_axis_relative_direction,
};

/* ---- keyboard --------------------------------------------------------- */

static void kb_keymap(void *d, struct wl_keyboard *k, uint32_t f, int32_t fd,
                      uint32_t size) {
    (void)d;
    (void)k;
    (void)f;
    if (fd >= 0)
        close(fd);
    (void)size;
}
static void kb_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *su,
                     struct wl_array *keys) {
    (void)d;
    (void)k;
    (void)s;
    (void)su;
    (void)keys;
}
static void kb_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *su) {
    (void)d;
    (void)k;
    (void)s;
    (void)su;
}
static void kb_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time,
                   uint32_t key, uint32_t state) {
    (void)d;
    (void)k;
    (void)serial;
    (void)time;
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED && key == KEY_ESC) {
        g.cancelled = 1;
        g.done = 1;
    }
}
static void kb_modifiers(void *d, struct wl_keyboard *k, uint32_t s, uint32_t md,
                         uint32_t ml, uint32_t lk, uint32_t grp) {
    (void)d;
    (void)k;
    (void)s;
    (void)md;
    (void)ml;
    (void)lk;
    (void)grp;
}
static void kb_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {
    (void)d;
    (void)k;
    (void)rate;
    (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = kb_keymap,
    .enter = kb_enter,
    .leave = kb_leave,
    .key = kb_key,
    .modifiers = kb_modifiers,
    .repeat_info = kb_repeat,
};

/* ---- seat ------------------------------------------------------------- */

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
    (void)data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !g.pointer) {
        g.pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(g.pointer, &pointer_listener, NULL);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !g.keyboard) {
        g.keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(g.keyboard, &keyboard_listener, NULL);
    }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) {
    (void)d;
    (void)s;
    (void)n;
}
static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

/* ---- registry --------------------------------------------------------- */

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *iface, uint32_t version) {
    (void)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        g.compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                        version < 4 ? version : 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        g.shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        g.seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 5 ? version : 5);
        wl_seat_add_listener(g.seat, &seat_listener, NULL);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        g.layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface,
                                         version < 4 ? version : 4);
    } else if (strcmp(iface, zxdg_output_manager_v1_interface.name) == 0) {
        g.xdg_output_mgr = wl_registry_bind(reg, name, &zxdg_output_manager_v1_interface,
                                            version < 3 ? version : 3);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        if (g.n_overlays < MAX_OUTPUTS) {
            Overlay *o = &g.overlays[g.n_overlays++];
            memset(o, 0, sizeof(*o));
            o->scale = 1;
            o->wl_name = name;
            o->output = wl_registry_bind(reg, name, &wl_output_interface,
                                         version < 4 ? version : 4);
            wl_output_add_listener(o->output, &output_listener, o);
        }
    }
}

static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data;
    (void)reg;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

/* ---- driver ----------------------------------------------------------- */

int picker_pick(Window *wins, size_t n, unsigned long long *out_addr) {
    memset(&g, 0, sizeof(g));
    g_shutdown = 0;
    g.wins = wins;
    g.n_wins = n;
    g.hovered = -1;

    g.display = wl_display_connect(NULL);
    if (!g.display) {
        snprintf(g_err, sizeof(g_err), "cannot connect to Wayland display");
        return PICK_ERROR;
    }

    struct wl_registry *reg = wl_display_get_registry(g.display);
    wl_registry_add_listener(reg, &registry_listener, NULL);
    /* Round-trip to bind globals and discover outputs. */
    wl_display_roundtrip(g.display);

    if (!g.compositor || !g.shm || !g.layer_shell) {
        snprintf(g_err, sizeof(g_err),
                 "compositor missing required protocols (layer-shell / shm)");
        wl_display_disconnect(g.display);
        return PICK_ERROR;
    }
    if (!g.xdg_output_mgr) {
        snprintf(g_err, sizeof(g_err), "compositor lacks xdg-output-manager");
        wl_display_disconnect(g.display);
        return PICK_ERROR;
    }

    /* Request logical geometry for each output, then round-trip to receive it. */
    for (int i = 0; i < g.n_overlays; i++) {
        Overlay *o = &g.overlays[i];
        o->xdg = zxdg_output_manager_v1_get_xdg_output(g.xdg_output_mgr, o->output);
        zxdg_output_v1_add_listener(o->xdg, &xdg_output_listener, o);
    }
    wl_display_roundtrip(g.display);

    /* Create a layer surface covering each output. */
    for (int i = 0; i < g.n_overlays; i++) {
        Overlay *o = &g.overlays[i];
        o->surface = wl_compositor_create_surface(g.compositor);
        o->layer = zwlr_layer_shell_v1_get_layer_surface(
            g.layer_shell, o->surface, o->output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
            "hyprsendit");
        zwlr_layer_surface_v1_add_listener(o->layer, &layer_listener, o);
        zwlr_layer_surface_v1_set_anchor(o->layer,
                                         ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                                             ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                             ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                                             ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        zwlr_layer_surface_v1_set_exclusive_zone(o->layer, -1);
        zwlr_layer_surface_v1_set_keyboard_interactivity(
            o->layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
        /* Hint the size from xdg-output; the configure will confirm it. */
        if (o->lw > 0 && o->lh > 0)
            zwlr_layer_surface_v1_set_size(o->layer, o->lw, o->lh);
        wl_surface_commit(o->surface);
    }

    /* Event loop until a click / cancel. */
    while (!g.done && wl_display_dispatch(g.display) != -1)
        ;

    int rc;
    if (g.cancelled || g.result == 0) {
        rc = PICK_CANCELLED;
    } else {
        *out_addr = g.result;
        rc = PICK_OK;
    }

    /* Teardown. Stop drawing first: a leftover pointer event dispatched while we
     * free buffers must not call overlay_draw into unmapped memory. */
    g_shutdown = 1;
    for (int i = 0; i < g.n_overlays; i++) {
        Overlay *o = &g.overlays[i];
        if (o->layer) {
            zwlr_layer_surface_v1_destroy(o->layer);
            o->layer = NULL;
        }
        if (o->surface) {
            wl_surface_destroy(o->surface);
            o->surface = NULL;
        }
        if (o->buffer) {
            wl_buffer_destroy(o->buffer);
            o->buffer = NULL;
        }
        if (o->data) {
            munmap(o->data, o->data_size);
            o->data = NULL;
        }
        if (o->xdg)
            zxdg_output_v1_destroy(o->xdg);
    }
    wl_display_flush(g.display);
    wl_display_disconnect(g.display);
    return rc;
}

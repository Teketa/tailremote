/*
 * KDE Plasma backend through KWin's own Wayland protocols, as used by KRfb:
 *
 *   zkde_screencast_unstable_v1  PipeWire stream of an output, or of a new
 *                                virtual output of any size, with the cursor
 *                                hidden or embedded per stream
 *   org_kde_kwin_fake_input      pointer / keyboard injection in global
 *                                logical coordinates (works on virtual outputs)
 *   zxdg_output_manager_v1       logical output geometry for that mapping
 *
 * KWin only advertises the first two to programs whose .desktop file lists
 * them in X-KDE-Wayland-Interfaces (matched by executable path), so no
 * consent dialog is involved. Without them the portal backend is used.
 */
#include "rd/tr_rd.h"
#include "rd/tr_rd_kwin.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef TAILREMOTE_HAS_KWIN

#include <wayland-client.h>
#include "fake-input-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"
#include "zkde-screencast-unstable-v1-client-protocol.h"

#define KW_MAX_OUTPUTS 16
#define KW_VIRTUAL_OUTPUT_NAME "TailRemote"

enum { KW_POINTER_HIDDEN = 1, KW_POINTER_EMBEDDED = 2 };

typedef struct {
    bool used;
    uint32_t global;
    struct wl_output *output;
    struct zxdg_output_v1 *xdg;
    char name[64];
    int lx, ly, lw, lh;   /* logical geometry */
    int pw, ph;           /* current mode, pixels */
} kw_output_t;

typedef struct {
    struct zkde_screencast_stream_unstable_v1 *stream;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool done;
    bool ok;
    uint32_t node;
    tr_rd_stream_t *owner; /* set while open: receives "closed" */
} kw_stream_t;

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static struct wl_display *g_dpy = NULL;
static struct wl_registry *g_reg = NULL;
static struct zkde_screencast_unstable_v1 *g_sc = NULL;
static uint32_t g_sc_ver = 0;
static struct org_kde_kwin_fake_input *g_fi = NULL;
static uint32_t g_fi_ver = 0;
static struct zxdg_output_manager_v1 *g_xom = NULL;
static kw_output_t g_out[KW_MAX_OUTPUTS];
static bool g_ready = false;
static pthread_t g_thread;

/* ---------- outputs ---------- */

static void xo_pos(void *d, struct zxdg_output_v1 *x, int32_t px, int32_t py) {
    (void)x;
    kw_output_t *o = (kw_output_t *)d;
    pthread_mutex_lock(&g_mu);
    o->lx = px;
    o->ly = py;
    pthread_mutex_unlock(&g_mu);
}
static void xo_size(void *d, struct zxdg_output_v1 *x, int32_t w, int32_t h) {
    (void)x;
    kw_output_t *o = (kw_output_t *)d;
    pthread_mutex_lock(&g_mu);
    o->lw = w;
    o->lh = h;
    pthread_mutex_unlock(&g_mu);
}
static void xo_done(void *d, struct zxdg_output_v1 *x) { (void)d; (void)x; }
static void xo_name(void *d, struct zxdg_output_v1 *x, const char *n) {
    (void)x;
    kw_output_t *o = (kw_output_t *)d;
    pthread_mutex_lock(&g_mu);
    if (n && !o->name[0]) snprintf(o->name, sizeof(o->name), "%s", n);
    pthread_mutex_unlock(&g_mu);
}
static void xo_desc(void *d, struct zxdg_output_v1 *x, const char *s) { (void)d; (void)x; (void)s; }
static const struct zxdg_output_v1_listener k_xo = {
    .logical_position = xo_pos, .logical_size = xo_size, .done = xo_done,
    .name = xo_name, .description = xo_desc,
};

static void wo_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph,
                        int32_t sub, const char *make, const char *model, int32_t tr) {
    (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sub; (void)make; (void)model; (void)tr;
}
static void wo_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t r) {
    (void)o;
    (void)r;
    kw_output_t *out = (kw_output_t *)d;
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    pthread_mutex_lock(&g_mu);
    out->pw = w;
    out->ph = h;
    pthread_mutex_unlock(&g_mu);
}
static void wo_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void wo_scale(void *d, struct wl_output *o, int32_t f) { (void)d; (void)o; (void)f; }
static void wo_name(void *d, struct wl_output *o, const char *n) {
    (void)o;
    kw_output_t *out = (kw_output_t *)d;
    pthread_mutex_lock(&g_mu);
    if (n) snprintf(out->name, sizeof(out->name), "%s", n);
    pthread_mutex_unlock(&g_mu);
}
static void wo_desc(void *d, struct wl_output *o, const char *s) { (void)d; (void)o; (void)s; }
static const struct wl_output_listener k_wo = {
    .geometry = wo_geometry, .mode = wo_mode, .done = wo_done, .scale = wo_scale,
    .name = wo_name, .description = wo_desc,
};

/* g_mu held. */
static void attach_xdg_locked(kw_output_t *o) {
    if (g_xom && o->output && !o->xdg) {
        o->xdg = zxdg_output_manager_v1_get_xdg_output(g_xom, o->output);
        zxdg_output_v1_add_listener(o->xdg, &k_xo, o);
    }
}

static void reg_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
    (void)data;
    pthread_mutex_lock(&g_mu);
    if (strcmp(iface, zkde_screencast_unstable_v1_interface.name) == 0 && !g_sc) {
        g_sc_ver = ver < 5 ? ver : 5;
        g_sc = (struct zkde_screencast_unstable_v1 *)wl_registry_bind(
            reg, name, &zkde_screencast_unstable_v1_interface, g_sc_ver);
    } else if (strcmp(iface, org_kde_kwin_fake_input_interface.name) == 0 && !g_fi) {
        g_fi_ver = ver < 4 ? ver : 4;
        g_fi = (struct org_kde_kwin_fake_input *)wl_registry_bind(
            reg, name, &org_kde_kwin_fake_input_interface, g_fi_ver);
    } else if (strcmp(iface, zxdg_output_manager_v1_interface.name) == 0 && !g_xom) {
        g_xom = (struct zxdg_output_manager_v1 *)wl_registry_bind(
            reg, name, &zxdg_output_manager_v1_interface, ver < 3 ? ver : 3);
        for (int i = 0; i < KW_MAX_OUTPUTS; ++i) {
            if (g_out[i].used) attach_xdg_locked(&g_out[i]);
        }
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        for (int i = 0; i < KW_MAX_OUTPUTS; ++i) {
            if (g_out[i].used) continue;
            kw_output_t *o = &g_out[i];
            memset(o, 0, sizeof(*o));
            o->used = true;
            o->global = name;
            o->output = (struct wl_output *)wl_registry_bind(reg, name, &wl_output_interface, ver < 4 ? ver : 4);
            wl_output_add_listener(o->output, &k_wo, o);
            attach_xdg_locked(o);
            break;
        }
    }
    pthread_mutex_unlock(&g_mu);
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data;
    (void)reg;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < KW_MAX_OUTPUTS; ++i) {
        kw_output_t *o = &g_out[i];
        if (o->used && o->global == name) {
            if (o->xdg) zxdg_output_v1_destroy(o->xdg);
            if (o->output) wl_output_destroy(o->output);
            memset(o, 0, sizeof(*o));
        }
    }
    pthread_mutex_unlock(&g_mu);
}

static const struct wl_registry_listener k_reg = {.global = reg_global, .global_remove = reg_global_remove};

static void *dispatch_main(void *arg) {
    (void)arg;
    int fd = wl_display_get_fd(g_dpy);
    for (;;) {
        while (wl_display_prepare_read(g_dpy) != 0) {
            if (wl_display_dispatch_pending(g_dpy) < 0) goto broken;
        }
        if (wl_display_flush(g_dpy) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(g_dpy);
            goto broken;
        }
        struct pollfd p = {.fd = fd, .events = POLLIN, .revents = 0};
        int r = poll(&p, 1, 250);
        if (r > 0 && (p.revents & POLLIN)) {
            if (wl_display_read_events(g_dpy) < 0) goto broken;
        } else {
            wl_display_cancel_read(g_dpy);
            if (p.revents & (POLLERR | POLLHUP)) goto broken;
        }
        if (wl_display_dispatch_pending(g_dpy) < 0) goto broken;
    }
broken:
    fprintf(stderr, "[kwin] Wayland connection lost\n");
    pthread_mutex_lock(&g_mu);
    g_ready = false;
    pthread_mutex_unlock(&g_mu);
    tr_rd_mark_all_closed();
    return NULL;
}

static void init_once(void) {
    if (getenv("TAILREMOTE_NO_KWIN")) return;
    g_dpy = wl_display_connect(NULL);
    if (!g_dpy) return;
    g_reg = wl_display_get_registry(g_dpy);
    wl_registry_add_listener(g_reg, &k_reg, NULL);
    wl_display_roundtrip(g_dpy);
    wl_display_roundtrip(g_dpy);
    if (!g_sc || !g_fi || g_fi_ver < 4) {
        fprintf(stderr, "[kwin] screencast/fake-input not granted to this program; "
                        "using xdg-desktop-portal (see X-KDE-Wayland-Interfaces in tailremote.desktop)\n");
        wl_display_disconnect(g_dpy); /* drops every proxy bound above */
        g_dpy = NULL;
        g_sc = NULL;
        g_fi = NULL;
        g_xom = NULL;
        memset(g_out, 0, sizeof(g_out));
        return;
    }
    org_kde_kwin_fake_input_authenticate(g_fi, "TailRemote", "Remote control from a TailRemote viewer");
    wl_display_roundtrip(g_dpy);
    if (pthread_create(&g_thread, NULL, dispatch_main, NULL) != 0) return;
    pthread_detach(g_thread);
    g_ready = true;
    fprintf(stderr, "[kwin] using KWin screencast + fake input (screencast v%u)\n", g_sc_ver);
}

bool tr_rd_kwin_available(void) {
    pthread_once(&g_once, init_once);
    pthread_mutex_lock(&g_mu);
    bool ok = g_ready;
    pthread_mutex_unlock(&g_mu);
    return ok;
}

bool tr_rd_kwin_supports_virtual(void) {
    return tr_rd_kwin_available() && g_sc_ver >= 2;
}

/* ---------- streams ---------- */

static void st_closed(void *d, struct zkde_screencast_stream_unstable_v1 *s) {
    (void)s;
    kw_stream_t *k = (kw_stream_t *)d;
    pthread_mutex_lock(&k->mu);
    if (k->owner) atomic_store(&k->owner->closed, true);
    k->done = true;
    pthread_cond_broadcast(&k->cv);
    pthread_mutex_unlock(&k->mu);
}
static void st_created(void *d, struct zkde_screencast_stream_unstable_v1 *s, uint32_t node) {
    (void)s;
    kw_stream_t *k = (kw_stream_t *)d;
    pthread_mutex_lock(&k->mu);
    k->node = node;
    k->ok = true;
    k->done = true;
    pthread_cond_broadcast(&k->cv);
    pthread_mutex_unlock(&k->mu);
}
static void st_failed(void *d, struct zkde_screencast_stream_unstable_v1 *s, const char *error) {
    (void)s;
    kw_stream_t *k = (kw_stream_t *)d;
    fprintf(stderr, "[kwin] screencast stream failed: %s\n", error ? error : "");
    pthread_mutex_lock(&k->mu);
    k->ok = false;
    k->done = true;
    pthread_cond_broadcast(&k->cv);
    pthread_mutex_unlock(&k->mu);
}
static const struct zkde_screencast_stream_unstable_v1_listener k_st = {
    .closed = st_closed, .created = st_created, .failed = st_failed,
};

/* g_mu held. */
static kw_output_t *find_output_locked(const char *id) {
    kw_output_t *first = NULL, *origin = NULL;
    for (int i = 0; i < KW_MAX_OUTPUTS; ++i) {
        kw_output_t *o = &g_out[i];
        if (!o->used || strstr(o->name, KW_VIRTUAL_OUTPUT_NAME)) continue;
        if (id && id[0] && strcmp(o->name, id) == 0) return o;
        if (!first) first = o;
        if (!origin && o->lx == 0 && o->ly == 0) origin = o;
    }
    if (id && id[0]) return NULL;
    return origin ? origin : first; /* "primary": the output at the origin */
}

int tr_rd_kwin_open(tr_rd_stream_t *st, bool show_cursor) {
    if (!tr_rd_kwin_available()) return -1;
    kw_stream_t *k = (kw_stream_t *)calloc(1, sizeof(*k));
    if (!k) return -1;
    pthread_mutex_init(&k->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&k->cv, &ca);
    pthread_condattr_destroy(&ca);
    uint32_t pointer = show_cursor ? KW_POINTER_EMBEDDED : KW_POINTER_HIDDEN;

    pthread_mutex_lock(&g_mu);
    if (st->is_virtual) {
        if (g_sc_ver >= 4) {
            k->stream = zkde_screencast_unstable_v1_stream_virtual_output_with_description(
                g_sc, KW_VIRTUAL_OUTPUT_NAME, "TailRemote virtual display", st->virt_width, st->virt_height,
                wl_fixed_from_double(1.0), pointer);
        } else {
            k->stream = zkde_screencast_unstable_v1_stream_virtual_output(
                g_sc, KW_VIRTUAL_OUTPUT_NAME, st->virt_width, st->virt_height, wl_fixed_from_double(1.0), pointer);
        }
    } else {
        kw_output_t *o = find_output_locked(st->display_id);
        if (o) {
            k->stream = zkde_screencast_unstable_v1_stream_output(g_sc, o->output, pointer);
            st->width = o->lw > 0 ? o->lw : o->pw;
            st->height = o->lh > 0 ? o->lh : o->ph;
            st->pixel_width = o->pw;
            st->pixel_height = o->ph;
        }
    }
    if (k->stream) zkde_screencast_stream_unstable_v1_add_listener(k->stream, &k_st, k);
    pthread_mutex_unlock(&g_mu);
    if (!k->stream) {
        fprintf(stderr, "[kwin] no output named %s\n", st->display_id);
        pthread_cond_destroy(&k->cv);
        pthread_mutex_destroy(&k->mu);
        free(k);
        return -1;
    }
    wl_display_flush(g_dpy);

    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_sec += 5;
    pthread_mutex_lock(&k->mu);
    while (!k->done) {
        if (pthread_cond_timedwait(&k->cv, &k->mu, &dl) == ETIMEDOUT) break;
    }
    bool ok = k->ok;
    k->owner = ok ? st : NULL;
    pthread_mutex_unlock(&k->mu);
    if (!ok) {
        zkde_screencast_stream_unstable_v1_close(k->stream);
        wl_display_flush(g_dpy);
        k->stream = NULL;
        goto fail;
    }
    st->node_id = k->node;
    st->pw_fd = -1;
    st->kwin = k;
    snprintf(st->rd_path, sizeof(st->rd_path), "kwin");
    fprintf(stderr, "[kwin] %s stream %s -> PipeWire node %u\n", st->is_virtual ? "virtual" : "output",
            st->display_id[0] ? st->display_id : "primary", k->node);
    return 0;

fail:
    /* The listener may still be referenced if a late event arrives: keep k. */
    return -1;
}

void tr_rd_kwin_close(tr_rd_stream_t *st) {
    kw_stream_t *k = (kw_stream_t *)st->kwin;
    if (!k) return;
    pthread_mutex_lock(&k->mu);
    k->owner = NULL;
    pthread_mutex_unlock(&k->mu);
    if (k->stream && g_dpy) {
        zkde_screencast_stream_unstable_v1_close(k->stream);
        wl_display_flush(g_dpy);
    }
    st->kwin = NULL;
    /* k stays allocated: the proxy's listener data must outlive in-flight events. */
}

/* ---------- input ---------- */

void tr_rd_kwin_pointer_abs(const char *display_id, bool is_virtual, double nx, double ny) {
    if (!g_ready) return;
    pthread_mutex_lock(&g_mu);
    kw_output_t *o = NULL;
    for (int i = 0; i < KW_MAX_OUTPUTS && !o; ++i) {
        if (g_out[i].used && is_virtual && strstr(g_out[i].name, KW_VIRTUAL_OUTPUT_NAME)) o = &g_out[i];
    }
    if (!o) o = find_output_locked(is_virtual ? NULL : display_id);
    if (!o || o->lw <= 0 || o->lh <= 0) {
        pthread_mutex_unlock(&g_mu);
        return;
    }
    double x = o->lx + nx * (double)(o->lw - 1);
    double y = o->ly + ny * (double)(o->lh - 1);
    org_kde_kwin_fake_input_pointer_motion_absolute(g_fi, wl_fixed_from_double(x), wl_fixed_from_double(y));
    pthread_mutex_unlock(&g_mu);
    wl_display_flush(g_dpy);
}

void tr_rd_kwin_pointer_button(uint32_t evdev_button, bool down) {
    if (!g_ready) return;
    org_kde_kwin_fake_input_button(g_fi, evdev_button, down ? 1u : 0u);
    wl_display_flush(g_dpy);
}

void tr_rd_kwin_pointer_axis(double dx, double dy) {
    if (!g_ready) return;
    if (dy != 0.0) org_kde_kwin_fake_input_axis(g_fi, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(dy));
    if (dx != 0.0) org_kde_kwin_fake_input_axis(g_fi, WL_POINTER_AXIS_HORIZONTAL_SCROLL, wl_fixed_from_double(dx));
    wl_display_flush(g_dpy);
}

void tr_rd_kwin_key(uint32_t evdev_keycode, bool down) {
    if (!g_ready) return;
    org_kde_kwin_fake_input_keyboard_key(g_fi, evdev_keycode, down ? 1u : 0u);
    wl_display_flush(g_dpy);
}

#else /* !TAILREMOTE_HAS_KWIN */

bool tr_rd_kwin_available(void) { return false; }
bool tr_rd_kwin_supports_virtual(void) { return false; }
int tr_rd_kwin_open(tr_rd_stream_t *st, bool show_cursor) { (void)st; (void)show_cursor; return -1; }
void tr_rd_kwin_close(tr_rd_stream_t *st) { (void)st; }
void tr_rd_kwin_pointer_abs(const char *d, bool v, double x, double y) { (void)d; (void)v; (void)x; (void)y; }
void tr_rd_kwin_pointer_button(uint32_t b, bool down) { (void)b; (void)down; }
void tr_rd_kwin_pointer_axis(double dx, double dy) { (void)dx; (void)dy; }
void tr_rd_kwin_key(uint32_t k, bool down) { (void)k; (void)down; }

#endif

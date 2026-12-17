#include "rd/tr_rd.h"
#include "rd/tr_dbus.h"
#include "rd/tr_desktop.h"
#include "rd/tr_rd_kwin.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Open streams, newest first. Never hold g_reg_mu while taking the bus lock. */
static pthread_mutex_t g_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static tr_rd_stream_t *g_streams = NULL;

static struct {
    bool active;
    int width, height, fps;
    float scale;
    uint32_t generation;
} g_virtual = {0};

/* ---------- streams ---------- */

tr_rd_stream_t *tr_rd_stream_open(const char *display_id, bool show_cursor) {
    tr_rd_stream_t *st = (tr_rd_stream_t *)calloc(1, sizeof(*st));
    if (!st) return NULL;
    st->backend = (int)tr_desktop_backend();
    st->pw_fd = -1;
    atomic_init(&st->closed, false);
    atomic_init(&st->retire, false);
    if (display_id && display_id[0]) snprintf(st->display_id, sizeof(st->display_id), "%s", display_id);

    pthread_mutex_lock(&g_reg_mu);
    if (strcmp(st->display_id, TR_RD_VIRTUAL_NAME) == 0) {
        if (!g_virtual.active) {
            pthread_mutex_unlock(&g_reg_mu);
            free(st);
            return NULL;
        }
        st->is_virtual = true;
        st->virt_width = g_virtual.width;
        st->virt_height = g_virtual.height;
        st->virt_fps = g_virtual.fps;
        st->virt_generation = g_virtual.generation;
        st->width = g_virtual.width;
        st->height = g_virtual.height;
    }
    pthread_mutex_unlock(&g_reg_mu);

    int rc = -1;
    if (st->backend == TR_DESKTOP_MUTTER) {
        st->transport = TR_RD_VIA_MUTTER;
        rc = tr_rd_mutter_open(st, show_cursor);
    } else if (st->backend == TR_DESKTOP_PORTAL) {
        /* KDE: KWin's own screencast when granted, else the portal (no virtual displays). */
        if (tr_rd_kwin_available()) {
            st->transport = TR_RD_VIA_KWIN;
            rc = tr_rd_kwin_open(st, show_cursor);
        } else if (!st->is_virtual) {
            st->transport = TR_RD_VIA_PORTAL;
            rc = tr_rd_portal_open(st, show_cursor);
        }
    }
    if (rc != 0) {
        free(st);
        return NULL;
    }

    pthread_mutex_lock(&g_reg_mu);
    st->next = g_streams;
    g_streams = st;
    pthread_mutex_unlock(&g_reg_mu);
    return st;
}

void tr_rd_stream_close(tr_rd_stream_t *st) {
    if (!st) return;
    pthread_mutex_lock(&g_reg_mu);
    for (tr_rd_stream_t **pp = &g_streams; *pp; pp = &(*pp)->next) {
        if (*pp == st) {
            *pp = st->next;
            break;
        }
    }
    pthread_mutex_unlock(&g_reg_mu);

    if (st->transport == TR_RD_VIA_MUTTER) tr_rd_mutter_close(st);
    else if (st->transport == TR_RD_VIA_KWIN) tr_rd_kwin_close(st);
    else tr_rd_portal_close(st);
    if (st->pw_fd >= 0) close(st->pw_fd);
    free(st);
}

void tr_rd_mark_all_closed(void) {
    pthread_mutex_lock(&g_reg_mu);
    for (tr_rd_stream_t *s = g_streams; s; s = s->next) atomic_store(&s->closed, true);
    pthread_mutex_unlock(&g_reg_mu);
}

uint32_t tr_rd_virtual_generation(void) {
    pthread_mutex_lock(&g_reg_mu);
    uint32_t g = g_virtual.generation;
    pthread_mutex_unlock(&g_reg_mu);
    return g;
}

/* ---------- displays ---------- */

int tr_rd_list_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) return -1;
    int n = tr_rd_wayland_outputs(out, max_out);
    if (n < 0) n = 0;
    {
        /* Compositor-side virtual outputs (Mutter "Meta-N", KWin "...TailRemote")
         * are listed once, as TAILREMOTE below. */
        bool mutter = tr_desktop_backend() == TR_DESKTOP_MUTTER;
        int k = 0;
        for (int i = 0; i < n; ++i) {
            bool virt = mutter ? strncmp(out[i].id, "Meta-", 5) == 0 : strstr(out[i].id, "TailRemote") != NULL;
            if (!virt) out[k++] = out[i];
        }
        n = k;
    }
    pthread_mutex_lock(&g_reg_mu);
    if (g_virtual.active && n < max_out) {
        tr_display_t *d = &out[n++];
        memset(d, 0, sizeof(*d));
        snprintf(d->id, sizeof(d->id), "%s", TR_RD_VIRTUAL_NAME);
        snprintf(d->name, sizeof(d->name), "TailRemote virtual display");
        d->width = g_virtual.width;
        d->height = g_virtual.height;
        d->refresh_hz = g_virtual.fps;
        d->scale = g_virtual.scale > 0.0f ? g_virtual.scale : 1.0f;
        d->headless = true;
        d->primary = (n == 1);
        /* Mutter places virtual monitors to the right of the others (logical px). */
        for (int i = 0; i < n - 1; ++i) {
            float s = out[i].scale > 0.1f ? out[i].scale : 1.0f;
            int right = out[i].x + (int)((float)out[i].width / s + 0.5f);
            if (right > d->x) d->x = right;
        }
    }
    pthread_mutex_unlock(&g_reg_mu);
    return n;
}

int tr_rd_ensure_virtual(int width, int height, int fps, float scale, char *out_name, size_t out_cap) {
    if (tr_desktop_backend() != TR_DESKTOP_MUTTER && !tr_rd_kwin_supports_virtual()) {
        fprintf(stderr, "[rd] virtual displays need GNOME, or KDE with KWin screencast granted\n");
        return -1;
    }
    if (width <= 0 || height <= 0) return -1;
    pthread_mutex_lock(&g_reg_mu);
    if (!g_virtual.active || g_virtual.width != width || g_virtual.height != height ||
        g_virtual.fps != fps) {
        g_virtual.generation++;
    }
    g_virtual.active = true;
    g_virtual.width = width;
    g_virtual.height = height;
    g_virtual.fps = fps > 0 ? fps : 60;
    g_virtual.scale = scale;
    pthread_mutex_unlock(&g_reg_mu);
    if (out_name && out_cap) snprintf(out_name, out_cap, "%s", TR_RD_VIRTUAL_NAME);
    return 0;
}

int tr_rd_remove_virtual(const char *name) {
    if (!name || (strcmp(name, TR_RD_VIRTUAL_NAME) != 0 && strcmp(name, "virtual") != 0)) return -1;
    pthread_mutex_lock(&g_reg_mu);
    bool was = g_virtual.active;
    g_virtual.active = false;
    g_virtual.generation++;
    /* Streams recording it are closed so captures stop; Mutter removes the monitor. */
    for (tr_rd_stream_t *s = g_streams; s; s = s->next) {
        if (s->is_virtual) atomic_store(&s->retire, true);
    }
    pthread_mutex_unlock(&g_reg_mu);
    return was ? 0 : -1;
}

/* ---------- input ---------- */

typedef struct {
    int backend;
    int transport;
    bool is_virtual;
    char display_id[64];
    char session[256];
    char stream_path[128];
    uint32_t node;
    int width, height;
} route_t;

static bool find_route(const char *display_id, route_t *r) {
    bool ok = false;
    pthread_mutex_lock(&g_reg_mu);
    tr_rd_stream_t *pick = NULL;
    for (tr_rd_stream_t *s = g_streams; s; s = s->next) {
        if (atomic_load(&s->closed) || atomic_load(&s->retire)) continue;
        if (display_id && display_id[0] && strcmp(s->display_id, display_id) == 0) {
            pick = s;
            break;
        }
        if (!pick) pick = s;
    }
    if (pick) {
        r->backend = pick->backend;
        r->transport = pick->transport;
        r->is_virtual = pick->is_virtual;
        snprintf(r->display_id, sizeof(r->display_id), "%s", pick->display_id);
        snprintf(r->session, sizeof(r->session), "%s", pick->rd_path);
        snprintf(r->stream_path, sizeof(r->stream_path), "%s", pick->stream_path);
        r->node = pick->node_id;
        r->width = pick->width;
        r->height = pick->height;
        ok = r->session[0] != '\0';
    }
    pthread_mutex_unlock(&g_reg_mu);
    return ok;
}

#define MRD_NAME "org.gnome.Mutter.RemoteDesktop"
#define MRD_SESSION_IFACE "org.gnome.Mutter.RemoteDesktop.Session"
#define PORTAL_NAME "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define PORTAL_RD "org.freedesktop.portal.RemoteDesktop"

/* Async input replies: log failures (rate-limited) so broken injection is visible. */
static int on_input_reply(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)userdata;
    (void)ret_error;
    static unsigned logged = 0;
    if (sd_bus_message_is_method_error(m, NULL) && logged < 20) {
        const sd_bus_error *e = sd_bus_message_get_error(m);
        fprintf(stderr, "[rd] input call failed: %s\n", e && e->message ? e->message : "unknown error");
        logged++;
    }
    return 0;
}

static double clamp01(double v) {
    if (!isfinite(v) || v < 0.0) return 0.0;
    if (v > 1.0) return 1.0;
    return v;
}

void tr_rd_pointer_abs(const char *display_id, double nx, double ny) {
    route_t r;
    if (!find_route(display_id, &r) || r.width <= 0 || r.height <= 0) return;
    if (r.transport == TR_RD_VIA_KWIN) {
        tr_rd_kwin_pointer_abs(r.display_id, r.is_virtual, clamp01(nx), clamp01(ny));
        return;
    }
    double x = clamp01(nx) * (double)(r.width - 1);
    double y = clamp01(ny) * (double)(r.height - 1);
    sd_bus *bus = tr_dbus_lock();
    if (!bus) return;
    if (r.backend == TR_DESKTOP_MUTTER) {
        sd_bus_call_method_async(bus, NULL, MRD_NAME, r.session, MRD_SESSION_IFACE,
                                 "NotifyPointerMotionAbsolute", on_input_reply, NULL, "sdd",
                                 r.stream_path, x, y);
    } else {
        sd_bus_call_method_async(bus, NULL, PORTAL_NAME, PORTAL_PATH, PORTAL_RD,
                                 "NotifyPointerMotionAbsolute", on_input_reply, NULL, "oa{sv}udd",
                                 r.session, 0, r.node, x, y);
    }
    tr_dbus_unlock();
    tr_dbus_kick();
}

void tr_rd_pointer_button(uint32_t evdev_button, bool down) {
    route_t r;
    if (!find_route(NULL, &r)) return;
    if (r.transport == TR_RD_VIA_KWIN) {
        tr_rd_kwin_pointer_button(evdev_button, down);
        return;
    }
    sd_bus *bus = tr_dbus_lock();
    if (!bus) return;
    if (r.backend == TR_DESKTOP_MUTTER) {
        sd_bus_call_method_async(bus, NULL, MRD_NAME, r.session, MRD_SESSION_IFACE,
                                 "NotifyPointerButton", on_input_reply, NULL, "ib",
                                 (int32_t)evdev_button, (int)down);
    } else {
        sd_bus_call_method_async(bus, NULL, PORTAL_NAME, PORTAL_PATH, PORTAL_RD,
                                 "NotifyPointerButton", on_input_reply, NULL, "oa{sv}iu",
                                 r.session, 0, (int32_t)evdev_button, (uint32_t)(down ? 1 : 0));
    }
    tr_dbus_unlock();
    tr_dbus_kick();
}

void tr_rd_pointer_axis(double dx, double dy) {
    if (!isfinite(dx)) dx = 0.0;
    if (!isfinite(dy)) dy = 0.0;
    if (dx == 0.0 && dy == 0.0) return;
    route_t r;
    if (!find_route(NULL, &r)) return;
    if (r.transport == TR_RD_VIA_KWIN) {
        tr_rd_kwin_pointer_axis(dx, dy); /* wl_pointer axis units, like the viewer */
        return;
    }
    /* The viewer sends wl_pointer-style axis units (10 per wheel notch);
     * Mutter and the portal take smooth-scroll units (1 per notch-step of 10). */
    dx /= 10.0;
    dy /= 10.0;
    sd_bus *bus = tr_dbus_lock();
    if (!bus) return;
    if (r.backend == TR_DESKTOP_MUTTER) {
        /* flags: FINISH (1<<0) | SOURCE_CONTINUOUS (1<<3) */
        sd_bus_call_method_async(bus, NULL, MRD_NAME, r.session, MRD_SESSION_IFACE,
                                 "NotifyPointerAxis", on_input_reply, NULL, "ddu", dx, dy, (uint32_t)(1u << 3));
    } else {
        sd_bus_call_method_async(bus, NULL, PORTAL_NAME, PORTAL_PATH, PORTAL_RD,
                                 "NotifyPointerAxis", on_input_reply, NULL, "oa{sv}dd",
                                 r.session, 0, dx, dy);
    }
    tr_dbus_unlock();
    tr_dbus_kick();
}

void tr_rd_key(uint32_t evdev_keycode, bool down) {
    if (evdev_keycode == 0) return;
    route_t r;
    if (!find_route(NULL, &r)) return;
    if (r.transport == TR_RD_VIA_KWIN) {
        tr_rd_kwin_key(evdev_keycode, down);
        return;
    }
    sd_bus *bus = tr_dbus_lock();
    if (!bus) return;
    if (r.backend == TR_DESKTOP_MUTTER) {
        sd_bus_call_method_async(bus, NULL, MRD_NAME, r.session, MRD_SESSION_IFACE,
                                 "NotifyKeyboardKeycode", on_input_reply, NULL, "ub",
                                 evdev_keycode, (int)down);
    } else {
        sd_bus_call_method_async(bus, NULL, PORTAL_NAME, PORTAL_PATH, PORTAL_RD,
                                 "NotifyKeyboardKeycode", on_input_reply, NULL, "oa{sv}iu",
                                 r.session, 0, (int32_t)evdev_keycode, (uint32_t)(down ? 1 : 0));
    }
    tr_dbus_unlock();
    tr_dbus_kick();
}

/* ---------- idle inhibit ---------- */

static uint32_t g_inhibit_cookie = 0;
static bool g_inhibited = false;

void tr_rd_set_idle_inhibit(bool active) {
    sd_bus *bus = tr_dbus_lock();
    if (!bus) return;
    if (active == g_inhibited) {
        tr_dbus_unlock();
        return;
    }
    sd_bus_message *reply = NULL;
    int r;
    if (active) {
        if (tr_desktop_backend() == TR_DESKTOP_MUTTER) {
            /* flags 8 = inhibit idle (screen blank / suspend on idle) */
            r = sd_bus_call_method(bus, "org.gnome.SessionManager", "/org/gnome/SessionManager",
                                   "org.gnome.SessionManager", "Inhibit", NULL, &reply, "susu",
                                   "tailremote", (uint32_t)0, "Remote viewer connected", (uint32_t)8);
        } else {
            r = sd_bus_call_method(bus, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                                   "org.freedesktop.ScreenSaver", "Inhibit", NULL, &reply, "ss",
                                   "tailremote", "Remote viewer connected");
        }
        if (r >= 0 && sd_bus_message_read(reply, "u", &g_inhibit_cookie) >= 0) {
            g_inhibited = true;
        }
    } else {
        if (tr_desktop_backend() == TR_DESKTOP_MUTTER) {
            sd_bus_call_method(bus, "org.gnome.SessionManager", "/org/gnome/SessionManager",
                               "org.gnome.SessionManager", "Uninhibit", NULL, NULL, "u", g_inhibit_cookie);
        } else {
            sd_bus_call_method(bus, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                               "org.freedesktop.ScreenSaver", "UnInhibit", NULL, NULL, "u", g_inhibit_cookie);
        }
        g_inhibited = false;
        g_inhibit_cookie = 0;
    }
    if (reply) sd_bus_message_unref(reply);
    tr_dbus_unlock();
}

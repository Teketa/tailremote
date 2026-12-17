/*
 * Output enumeration for the D-Bus backends.
 *
 * wl_output (v4 for connector names) works on every compositor. On GNOME the
 * primary flag, logical position and fractional scale come from
 * org.gnome.Mutter.DisplayConfig, because wl_output only reports integer
 * scales there.
 */
#include "rd/tr_rd.h"
#include "rd/tr_dbus.h"
#include "rd/tr_desktop.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-client.h>

#define MAX_WL_OUTPUTS 16

typedef struct {
    struct wl_output *out;
    tr_display_t d;
    bool have_mode;
} wl_out_t;

typedef struct {
    wl_out_t outs[MAX_WL_OUTPUTS];
    int n;
} wl_enum_t;

static void out_geometry(void *data, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph,
                         int32_t subpixel, const char *make, const char *model, int32_t transform) {
    (void)o; (void)pw; (void)ph; (void)subpixel; (void)transform;
    wl_out_t *e = (wl_out_t *)data;
    e->d.x = x;
    e->d.y = y;
    if (!e->d.name[0] && make && model) snprintf(e->d.name, sizeof(e->d.name), "%s %s", make, model);
}

static void out_mode(void *data, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
    (void)o;
    wl_out_t *e = (wl_out_t *)data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        e->d.width = w;
        e->d.height = h;
        e->d.refresh_hz = (refresh + 500) / 1000;
        e->have_mode = true;
    }
}

static void out_done(void *data, struct wl_output *o) {
    (void)data; (void)o;
}

static void out_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)o;
    wl_out_t *e = (wl_out_t *)data;
    e->d.scale = factor > 0 ? (float)factor : 1.0f;
}

static void out_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    wl_out_t *e = (wl_out_t *)data;
    if (name) snprintf(e->d.id, sizeof(e->d.id), "%s", name);
}

static void out_description(void *data, struct wl_output *o, const char *desc) {
    (void)o;
    wl_out_t *e = (wl_out_t *)data;
    if (desc && desc[0]) snprintf(e->d.name, sizeof(e->d.name), "%s", desc);
}

static const struct wl_output_listener k_out_listener = {
    .geometry = out_geometry,
    .mode = out_mode,
    .done = out_done,
    .scale = out_scale,
    .name = out_name,
    .description = out_description,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
    wl_enum_t *en = (wl_enum_t *)data;
    if (strcmp(iface, wl_output_interface.name) != 0 || en->n >= MAX_WL_OUTPUTS) return;
    wl_out_t *e = &en->outs[en->n++];
    memset(e, 0, sizeof(*e));
    e->d.scale = 1.0f;
    uint32_t bind_ver = ver < 4 ? ver : 4;
    e->out = (struct wl_output *)wl_registry_bind(reg, name, &wl_output_interface, bind_ver);
    wl_output_add_listener(e->out, &k_out_listener, e);
    if (bind_ver < 4) snprintf(e->d.id, sizeof(e->d.id), "output-%u", name);
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener k_reg_listener = {
    .global = reg_global,
    .global_remove = reg_global_remove,
};

/* Fills primary flag, logical position and scale from Mutter's DisplayConfig. */
static void mutter_enrich(tr_display_t *out, int n) {
    sd_bus *bus = tr_dbus_lock();
    if (!bus) return;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(bus, "org.gnome.Mutter.DisplayConfig", "/org/gnome/Mutter/DisplayConfig",
                               "org.gnome.Mutter.DisplayConfig", "GetCurrentState", NULL, &reply, "");
    if (r < 0) {
        tr_dbus_unlock();
        return;
    }
    uint32_t serial = 0;
    sd_bus_message_read(reply, "u", &serial);
    sd_bus_message_skip(reply, "a((ssss)a(siiddada{sv})a{sv})");
    if (sd_bus_message_enter_container(reply, 'a', "(iiduba(ssss)a{sv})") > 0) {
        while (sd_bus_message_enter_container(reply, 'r', "iiduba(ssss)a{sv}") > 0) {
            int32_t x = 0, y = 0;
            double scale = 1.0;
            uint32_t transform = 0;
            int primary = 0;
            sd_bus_message_read(reply, "iidub", &x, &y, &scale, &transform, &primary);
            if (sd_bus_message_enter_container(reply, 'a', "(ssss)") > 0) {
                const char *conn = NULL, *vendor = NULL, *product = NULL, *serialno = NULL;
                while (sd_bus_message_read(reply, "(ssss)", &conn, &vendor, &product, &serialno) > 0) {
                    for (int i = 0; i < n; ++i) {
                        if (conn && strcmp(out[i].id, conn) == 0) {
                            out[i].x = x;
                            out[i].y = y;
                            out[i].scale = (float)scale;
                            out[i].primary = primary != 0;
                        }
                    }
                }
                sd_bus_message_exit_container(reply);
            }
            sd_bus_message_skip(reply, "a{sv}");
            sd_bus_message_exit_container(reply);
        }
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_unref(reply);
    tr_dbus_unlock();
}

int tr_rd_wayland_outputs(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) return -1;
    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) return -1;
    wl_enum_t *en = (wl_enum_t *)calloc(1, sizeof(*en));
    if (!en) {
        wl_display_disconnect(dpy);
        return -1;
    }
    struct wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &k_reg_listener, en);
    wl_display_roundtrip(dpy);
    wl_display_roundtrip(dpy);

    int n = 0;
    for (int i = 0; i < en->n && n < max_out; ++i) {
        if (en->outs[i].have_mode) out[n++] = en->outs[i].d;
    }
    for (int i = 0; i < en->n; ++i) {
        if (en->outs[i].out) wl_output_destroy(en->outs[i].out);
    }
    wl_registry_destroy(reg);
    wl_display_disconnect(dpy);
    free(en);

    if (tr_desktop_backend() == TR_DESKTOP_MUTTER) mutter_enrich(out, n);

    bool any_primary = false;
    for (int i = 0; i < n; ++i) any_primary = any_primary || out[i].primary;
    if (!any_primary && n > 0) out[0].primary = true;
    return n;
}

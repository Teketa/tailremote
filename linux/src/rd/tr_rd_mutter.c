/*
 * GNOME backend: org.gnome.Mutter.RemoteDesktop + org.gnome.Mutter.ScreenCast.
 *
 * Each capture stream gets its own RemoteDesktop session with a linked
 * ScreenCast session recording one monitor (or a virtual monitor). Mutter
 * exposes these APIs on the session bus without a consent dialog, which is
 * what gnome-remote-desktop uses for unattended access.
 */
#include "rd/tr_rd.h"
#include "rd/tr_rd_clipboard.h"
#include "rd/tr_dbus.h"
#include "rd/tr_desktop.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MRD_NAME "org.gnome.Mutter.RemoteDesktop"
#define MRD_PATH "/org/gnome/Mutter/RemoteDesktop"
#define MRD_SESSION_IFACE "org.gnome.Mutter.RemoteDesktop.Session"
#define MSC_NAME "org.gnome.Mutter.ScreenCast"
#define MSC_PATH "/org/gnome/Mutter/ScreenCast"
#define MSC_SESSION_IFACE "org.gnome.Mutter.ScreenCast.Session"
#define MSC_STREAM_IFACE "org.gnome.Mutter.ScreenCast.Stream"

/* cursor-mode values of RecordMonitor / RecordVirtual */
enum { MUTTER_CURSOR_HIDDEN = 0, MUTTER_CURSOR_EMBEDDED = 1 };

static int on_session_closed(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)m;
    (void)err;
    tr_rd_stream_t *st = (tr_rd_stream_t *)userdata;
    atomic_store(&st->closed, true);
    fprintf(stderr, "[gnome] remote desktop session %s closed by the compositor\n", st->rd_path);
    return 0;
}

static void log_err(const char *what, int r, const sd_bus_error *err) {
    fprintf(stderr, "[gnome] %s failed: %s\n", what,
            (err && err->message) ? err->message : strerror(r < 0 ? -r : r));
}

static int read_object_path(sd_bus_message *reply, char *out, size_t cap) {
    const char *path = NULL;
    int r = sd_bus_message_read(reply, "o", &path);
    if (r < 0 || !path) return -1;
    snprintf(out, cap, "%s", path);
    return 0;
}

/* Reads "size" (ii) from the stream's Parameters a{sv}. */
static void read_stream_size(sd_bus *bus, tr_rd_stream_t *st) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_get_property(bus, MSC_NAME, st->stream_path, MSC_STREAM_IFACE, "Parameters",
                                &err, &reply, "a{sv}");
    sd_bus_error_free(&err);
    if (r < 0) return;
    /* sd_bus_get_property() leaves the reply positioned inside the variant. */
    if (sd_bus_message_enter_container(reply, 'a', "{sv}") > 0) {
        while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
            const char *key = NULL;
            if (sd_bus_message_read(reply, "s", &key) < 0) break;
            if (key && strcmp(key, "size") == 0 &&
                sd_bus_message_enter_container(reply, 'v', "(ii)") > 0) {
                int32_t w = 0, h = 0;
                if (sd_bus_message_read(reply, "(ii)", &w, &h) >= 0 && w > 0 && h > 0) {
                    st->width = w;
                    st->height = h;
                }
                sd_bus_message_exit_container(reply);
            } else {
                sd_bus_message_skip(reply, "v");
            }
            sd_bus_message_exit_container(reply);
        }
    }
    sd_bus_message_unref(reply);
}

int tr_rd_mutter_open(tr_rd_stream_t *st, bool show_cursor) {
    sd_bus *bus = tr_dbus_lock();
    if (!bus) return -1;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    sd_bus_slot *added_slot = NULL;
    char *session_id = NULL;
    tr_dbus_waiter_t added;
    tr_dbus_waiter_init(&added);
    const uint32_t cursor_mode = show_cursor ? MUTTER_CURSOR_EMBEDDED : MUTTER_CURSOR_HIDDEN;
    int r;

    r = sd_bus_call_method(bus, MRD_NAME, MRD_PATH, MRD_NAME, "CreateSession", &err, &reply, "");
    if (r < 0 || read_object_path(reply, st->rd_path, sizeof(st->rd_path)) != 0) {
        log_err("RemoteDesktop.CreateSession", r, &err);
        goto fail;
    }
    reply = sd_bus_message_unref(reply);

    r = sd_bus_get_property_string(bus, MRD_NAME, st->rd_path, MRD_SESSION_IFACE, "SessionId",
                                   &err, &session_id);
    if (r < 0 || !session_id) {
        log_err("RemoteDesktop.Session.SessionId", r, &err);
        goto fail;
    }

    r = sd_bus_call_method(bus, MSC_NAME, MSC_PATH, MSC_NAME, "CreateSession", &err, &reply,
                           "a{sv}", 1, "remote-desktop-session-id", "s", session_id);
    if (r < 0 || read_object_path(reply, st->sc_path, sizeof(st->sc_path)) != 0) {
        log_err("ScreenCast.CreateSession", r, &err);
        goto fail;
    }
    reply = sd_bus_message_unref(reply);

    if (st->is_virtual) {
        r = sd_bus_call_method(bus, MSC_NAME, st->sc_path, MSC_SESSION_IFACE, "RecordVirtual",
                               &err, &reply, "a{sv}", 1, "cursor-mode", "u", cursor_mode);
    } else {
        r = sd_bus_call_method(bus, MSC_NAME, st->sc_path, MSC_SESSION_IFACE, "RecordMonitor",
                               &err, &reply, "sa{sv}", st->display_id, 1,
                               "cursor-mode", "u", cursor_mode);
    }
    if (r < 0 || read_object_path(reply, st->stream_path, sizeof(st->stream_path)) != 0) {
        log_err(st->is_virtual ? "ScreenCast.RecordVirtual" : "ScreenCast.RecordMonitor", r, &err);
        goto fail;
    }
    reply = sd_bus_message_unref(reply);

    r = sd_bus_match_signal(bus, &added_slot, NULL, st->stream_path, MSC_STREAM_IFACE,
                            "PipeWireStreamAdded", tr_dbus_waiter_signal_cb, &added);
    if (r < 0) {
        log_err("match PipeWireStreamAdded", r, NULL);
        goto fail;
    }
    sd_bus_slot *closed_slot = NULL;
    r = sd_bus_match_signal(bus, &closed_slot, NULL, st->rd_path, MRD_SESSION_IFACE,
                            "Closed", on_session_closed, st);
    if (r >= 0) st->slot_closed = closed_slot;

    r = sd_bus_call_method(bus, MRD_NAME, st->rd_path, MRD_SESSION_IFACE, "Start", &err, NULL, "");
    if (r < 0) {
        log_err("RemoteDesktop.Session.Start", r, &err);
        goto fail;
    }
    tr_rd_clipboard_attach_locked(bus, st);
    tr_dbus_unlock();
    tr_dbus_kick();

    if (!tr_dbus_waiter_wait(&added, 5000)) {
        fprintf(stderr, "[gnome] timed out waiting for the PipeWire stream\n");
        bus = tr_dbus_lock();
        goto fail;
    }

    bus = tr_dbus_lock();
    uint32_t node = 0;
    if (!added.msg || sd_bus_message_read(added.msg, "u", &node) < 0 || node == 0) {
        fprintf(stderr, "[gnome] PipeWireStreamAdded carried no node id\n");
        goto fail;
    }
    st->node_id = node;
    st->pw_fd = -1;
    read_stream_size(bus, st);
    sd_bus_slot_unref(added_slot);
    if (added.msg) {
        sd_bus_message_unref(added.msg);
        added.msg = NULL;
    }
    tr_dbus_unlock();
    tr_dbus_waiter_destroy(&added);
    free(session_id);
    fprintf(stderr, "[gnome] %s stream %s -> PipeWire node %u (%dx%d)\n",
            st->is_virtual ? "virtual" : "monitor",
            st->display_id[0] ? st->display_id : "primary", node, st->width, st->height);
    return 0;

fail:
    if (reply) sd_bus_message_unref(reply);
    if (added_slot) sd_bus_slot_unref(added_slot);
    if (added.msg) {
        sd_bus_message_unref(added.msg);
        added.msg = NULL;
    }
    sd_bus_error_free(&err);
    if (bus) {
        tr_rd_clipboard_detach_locked(bus, st);
        if (st->slot_closed) {
            sd_bus_slot_unref((sd_bus_slot *)st->slot_closed);
            st->slot_closed = NULL;
        }
        if (st->rd_path[0]) {
            sd_bus_call_method(bus, MRD_NAME, st->rd_path, MRD_SESSION_IFACE, "Stop", NULL, NULL, "");
        }
        tr_dbus_unlock();
    }
    tr_dbus_waiter_destroy(&added);
    free(session_id);
    return -1;
}

void tr_rd_mutter_close(tr_rd_stream_t *st) {
    sd_bus *bus = tr_dbus_lock();
    if (!bus) return;
    tr_rd_clipboard_detach_locked(bus, st);
    if (st->slot_closed) {
        sd_bus_slot_unref((sd_bus_slot *)st->slot_closed);
        st->slot_closed = NULL;
    }
    if (st->rd_path[0] && !atomic_load(&st->closed)) {
        sd_bus_call_method_async(bus, NULL, MRD_NAME, st->rd_path, MRD_SESSION_IFACE, "Stop",
                                 NULL, NULL, "");
    }
    tr_dbus_unlock();
    tr_dbus_kick();
}

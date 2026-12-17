/*
 * xdg-desktop-portal backend (KDE Plasma and other non-GNOME desktops).
 *
 * One RemoteDesktop + ScreenCast portal session is shared by every capture
 * for the lifetime of the host. The first start shows the desktop's consent
 * dialog ("share screens" + "allow remote control"); the returned restore
 * token is saved so later starts, including after a reboot, are silent.
 */
#include "rd/tr_rd.h"
#include "rd/tr_dbus.h"
#include "rd/tr_desktop.h"
#include "tr_settings.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PORTAL_NAME "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define PORTAL_RD "org.freedesktop.portal.RemoteDesktop"
#define PORTAL_SC "org.freedesktop.portal.ScreenCast"
#define PORTAL_SESSION "org.freedesktop.portal.Session"
#define PORTAL_REQUEST "org.freedesktop.portal.Request"

#define MAX_PORTAL_STREAMS 8

typedef struct {
    uint32_t node;
    int x, y, w, h;
} portal_stream_t;

static pthread_mutex_t g_setup_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    bool active;
    char session[256];
    int pw_fd;
    int nstreams;
    portal_stream_t streams[MAX_PORTAL_STREAMS];
    sd_bus_slot *closed_slot;
    unsigned token_seq;
} g_portal = {.pw_fd = -1};

static void token_path(char *out, size_t cap) {
    char dir[512];
    if (!tr_settings_config_dir(dir, sizeof(dir))) {
        out[0] = '\0';
        return;
    }
    snprintf(out, cap, "%s/portal-restore-token", dir);
}

static void load_restore_token(char *out, size_t cap) {
    out[0] = '\0';
    char path[600];
    token_path(path, sizeof(path));
    if (!path[0]) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(out, (int)cap, f)) {
        out[strcspn(out, "\r\n")] = '\0';
    }
    fclose(f);
}

static void save_restore_token(const char *tok) {
    if (!tok || !tok[0]) return;
    char path[600];
    token_path(path, sizeof(path));
    if (!path[0]) return;
    char dir[600];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        mkdir(dir, 0700);
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    size_t n = strlen(tok);
    ssize_t w = write(fd, tok, n);
    (void)w;
    close(fd);
}

static int on_portal_session_closed(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)m;
    (void)userdata;
    (void)err;
    fprintf(stderr, "[portal] remote desktop session closed\n");
    g_portal.active = false;
    tr_rd_mark_all_closed();
    return 0;
}

typedef int (*append_fn)(sd_bus_message *m, const char *token, void *ctx);

/*
 * Calls a portal method that answers through a Request object, and waits for
 * its Response. On success *results holds the referenced Response message,
 * positioned at the results a{sv}. Must be called without the bus lock.
 */
static int portal_request(const char *iface, const char *method, append_fn append, void *ctx,
                          int timeout_ms, sd_bus_message **results) {
    *results = NULL;
    sd_bus *bus = tr_dbus_lock();
    if (!bus) return -1;

    const char *unique = NULL;
    if (sd_bus_get_unique_name(bus, &unique) < 0 || !unique) {
        tr_dbus_unlock();
        return -1;
    }
    char sender[128];
    snprintf(sender, sizeof(sender), "%s", unique[0] == ':' ? unique + 1 : unique);
    for (char *p = sender; *p; ++p) {
        if (*p == '.') *p = '_';
    }
    char token[64];
    snprintf(token, sizeof(token), "tailremote%u", ++g_portal.token_seq);
    char req_path[256];
    snprintf(req_path, sizeof(req_path), PORTAL_PATH "/request/%s/%s", sender, token);

    tr_dbus_waiter_t w;
    tr_dbus_waiter_init(&w);
    sd_bus_slot *slot = NULL;
    sd_bus_message *m = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int rc = -1;

    if (sd_bus_match_signal(bus, &slot, NULL, req_path, PORTAL_REQUEST, "Response",
                            tr_dbus_waiter_signal_cb, &w) < 0) {
        goto out_locked;
    }
    if (sd_bus_message_new_method_call(bus, &m, PORTAL_NAME, PORTAL_PATH, iface, method) < 0 ||
        append(m, token, ctx) < 0) {
        goto out_locked;
    }
    int r = sd_bus_call(bus, m, 0, &err, NULL);
    if (r < 0) {
        fprintf(stderr, "[portal] %s.%s failed: %s\n", iface, method,
                err.message ? err.message : strerror(-r));
        goto out_locked;
    }
    tr_dbus_unlock();
    tr_dbus_kick();

    bool got = tr_dbus_waiter_wait(&w, timeout_ms);
    bus = tr_dbus_lock();
    if (!bus) {
        rc = -1;
        goto out_unlocked;
    }
    if (!got) {
        fprintf(stderr, "[portal] %s.%s: no response (consent dialog not answered?)\n", iface, method);
        goto out_locked;
    }
    uint32_t response = 2;
    if (sd_bus_message_read(w.msg, "u", &response) < 0 || response != 0) {
        fprintf(stderr, "[portal] %s.%s was %s\n", iface, method,
                response == 1 ? "cancelled by the user" : "refused");
        goto out_locked;
    }
    *results = sd_bus_message_ref(w.msg);
    rc = 0;

out_locked:
    if (m) sd_bus_message_unref(m);
    if (slot) sd_bus_slot_unref(slot);
    if (w.msg) {
        sd_bus_message_unref(w.msg);
        w.msg = NULL;
    }
    tr_dbus_unlock();
out_unlocked:
    sd_bus_error_free(&err);
    tr_dbus_waiter_destroy(&w);
    return rc;
}

static int append_create(sd_bus_message *m, const char *token, void *ctx) {
    (void)ctx;
    return sd_bus_message_append(m, "a{sv}", 2,
                                 "handle_token", "s", token,
                                 "session_handle_token", "s", token);
}

static int append_select_devices(sd_bus_message *m, const char *token, void *ctx) {
    const char *restore = (const char *)ctx;
    if (restore && restore[0]) {
        return sd_bus_message_append(m, "oa{sv}", g_portal.session, 4,
                                     "handle_token", "s", token,
                                     "types", "u", (uint32_t)3, /* keyboard | pointer */
                                     "persist_mode", "u", (uint32_t)2,
                                     "restore_token", "s", restore);
    }
    return sd_bus_message_append(m, "oa{sv}", g_portal.session, 3,
                                 "handle_token", "s", token,
                                 "types", "u", (uint32_t)3,
                                 "persist_mode", "u", (uint32_t)2);
}

static int append_select_sources(sd_bus_message *m, const char *token, void *ctx) {
    (void)ctx;
    return sd_bus_message_append(m, "oa{sv}", g_portal.session, 4,
                                 "handle_token", "s", token,
                                 "types", "u", (uint32_t)1,       /* monitors */
                                 "multiple", "b", 1,
                                 "cursor_mode", "u", (uint32_t)2); /* embedded */
}

static int append_start(sd_bus_message *m, const char *token, void *ctx) {
    (void)ctx;
    return sd_bus_message_append(m, "osa{sv}", g_portal.session, "", 1, "handle_token", "s", token);
}

/* Parses the Start results: streams a(ua{sv}) and restore_token s. */
static void parse_start_results(sd_bus_message *msg) {
    g_portal.nstreams = 0;
    if (sd_bus_message_enter_container(msg, 'a', "{sv}") < 0) return;
    while (sd_bus_message_enter_container(msg, 'e', "sv") > 0) {
        const char *key = NULL;
        sd_bus_message_read(msg, "s", &key);
        if (key && strcmp(key, "streams") == 0 &&
            sd_bus_message_enter_container(msg, 'v', "a(ua{sv})") > 0) {
            if (sd_bus_message_enter_container(msg, 'a', "(ua{sv})") > 0) {
                while (sd_bus_message_enter_container(msg, 'r', "ua{sv}") > 0) {
                    portal_stream_t ps = {0};
                    sd_bus_message_read(msg, "u", &ps.node);
                    if (sd_bus_message_enter_container(msg, 'a', "{sv}") > 0) {
                        while (sd_bus_message_enter_container(msg, 'e', "sv") > 0) {
                            const char *k = NULL;
                            sd_bus_message_read(msg, "s", &k);
                            int32_t a = 0, b = 0;
                            if (k && (strcmp(k, "position") == 0 || strcmp(k, "size") == 0) &&
                                sd_bus_message_enter_container(msg, 'v', "(ii)") > 0) {
                                sd_bus_message_read(msg, "(ii)", &a, &b);
                                sd_bus_message_exit_container(msg);
                                if (strcmp(k, "position") == 0) {
                                    ps.x = a;
                                    ps.y = b;
                                } else {
                                    ps.w = a;
                                    ps.h = b;
                                }
                            } else {
                                sd_bus_message_skip(msg, "v");
                            }
                            sd_bus_message_exit_container(msg);
                        }
                        sd_bus_message_exit_container(msg);
                    }
                    sd_bus_message_exit_container(msg);
                    if (g_portal.nstreams < MAX_PORTAL_STREAMS && ps.node) {
                        g_portal.streams[g_portal.nstreams++] = ps;
                    }
                }
                sd_bus_message_exit_container(msg);
            }
            sd_bus_message_exit_container(msg);
        } else if (key && strcmp(key, "restore_token") == 0 &&
                   sd_bus_message_enter_container(msg, 'v', "s") > 0) {
            const char *tok = NULL;
            if (sd_bus_message_read(msg, "s", &tok) >= 0 && tok) save_restore_token(tok);
            sd_bus_message_exit_container(msg);
        } else {
            sd_bus_message_skip(msg, "v");
        }
        sd_bus_message_exit_container(msg);
    }
    sd_bus_message_exit_container(msg);
}

static void session_close_locked(sd_bus *bus) {
    if (g_portal.closed_slot) {
        sd_bus_slot_unref(g_portal.closed_slot);
        g_portal.closed_slot = NULL;
    }
    if (g_portal.session[0]) {
        sd_bus_call_method_async(bus, NULL, PORTAL_NAME, g_portal.session, PORTAL_SESSION, "Close",
                                 NULL, NULL, "");
    }
    if (g_portal.pw_fd >= 0) {
        close(g_portal.pw_fd);
        g_portal.pw_fd = -1;
    }
    g_portal.session[0] = '\0';
    g_portal.nstreams = 0;
    g_portal.active = false;
}

/* g_setup_mu held. */
static int portal_session_start(void) {
    sd_bus *bus = tr_dbus_lock();
    if (!bus) return -1;
    session_close_locked(bus);
    tr_dbus_unlock();

    sd_bus_message *res = NULL;
    if (portal_request(PORTAL_RD, "CreateSession", append_create, NULL, 10000, &res) != 0) return -1;
    bus = tr_dbus_lock();
    if (!bus) return -1;
    if (sd_bus_message_enter_container(res, 'a', "{sv}") > 0) {
        while (sd_bus_message_enter_container(res, 'e', "sv") > 0) {
            const char *key = NULL;
            sd_bus_message_read(res, "s", &key);
            if (key && strcmp(key, "session_handle") == 0 &&
                sd_bus_message_enter_container(res, 'v', "s") > 0) {
                const char *h = NULL;
                sd_bus_message_read(res, "s", &h);
                if (h) snprintf(g_portal.session, sizeof(g_portal.session), "%s", h);
                sd_bus_message_exit_container(res);
            } else {
                sd_bus_message_skip(res, "v");
            }
            sd_bus_message_exit_container(res);
        }
    }
    sd_bus_message_unref(res);
    if (!g_portal.session[0]) {
        tr_dbus_unlock();
        fprintf(stderr, "[portal] CreateSession returned no session handle\n");
        return -1;
    }
    sd_bus_match_signal(bus, &g_portal.closed_slot, NULL, g_portal.session, PORTAL_SESSION,
                        "Closed", on_portal_session_closed, NULL);
    tr_dbus_unlock();

    char restore[512];
    load_restore_token(restore, sizeof(restore));
    if (portal_request(PORTAL_RD, "SelectDevices", append_select_devices, restore, 10000, &res) != 0) {
        goto fail;
    }
    if ((bus = tr_dbus_lock())) {
        sd_bus_message_unref(res);
        tr_dbus_unlock();
    }
    if (portal_request(PORTAL_SC, "SelectSources", append_select_sources, NULL, 10000, &res) != 0) {
        goto fail;
    }
    if ((bus = tr_dbus_lock())) {
        sd_bus_message_unref(res);
        tr_dbus_unlock();
    }
    if (!restore[0]) {
        fprintf(stderr, "[portal] asking for screen sharing + remote control permission on the host desktop...\n");
    }
    /* First start waits for a person to approve the dialog on the host. */
    if (portal_request(PORTAL_RD, "Start", append_start, NULL, restore[0] ? 30000 : 120000, &res) != 0) {
        goto fail;
    }
    bus = tr_dbus_lock();
    if (!bus) return -1;
    parse_start_results(res);
    sd_bus_message_unref(res);

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(bus, PORTAL_NAME, PORTAL_PATH, PORTAL_SC, "OpenPipeWireRemote", &err,
                               &reply, "oa{sv}", g_portal.session, 0);
    int fd = -1;
    if (r >= 0 && sd_bus_message_read(reply, "h", &fd) >= 0 && fd >= 0) {
        g_portal.pw_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    }
    if (reply) sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    if (g_portal.pw_fd < 0 || g_portal.nstreams == 0) {
        fprintf(stderr, "[portal] no PipeWire remote or no streams were granted\n");
        session_close_locked(bus);
        tr_dbus_unlock();
        return -1;
    }
    g_portal.active = true;
    fprintf(stderr, "[portal] session ready with %d stream(s)\n", g_portal.nstreams);
    tr_dbus_unlock();
    return 0;

fail:
    if ((bus = tr_dbus_lock())) {
        session_close_locked(bus);
        tr_dbus_unlock();
    }
    return -1;
}

int tr_rd_portal_open(tr_rd_stream_t *st, bool show_cursor) {
    (void)show_cursor; /* fixed per portal session: cursor is always embedded */
    pthread_mutex_lock(&g_setup_mu);
    if (!g_portal.active && portal_session_start() != 0) {
        pthread_mutex_unlock(&g_setup_mu);
        return -1;
    }

    /* Match the requested display to a granted stream by position. */
    tr_display_t displays[16];
    int nd = tr_rd_wayland_outputs(displays, 16);
    const tr_display_t *want = NULL;
    for (int i = 0; i < nd; ++i) {
        if ((st->display_id[0] && strcmp(displays[i].id, st->display_id) == 0) ||
            (!st->display_id[0] && displays[i].primary)) {
            want = &displays[i];
            break;
        }
    }
    const portal_stream_t *pick = &g_portal.streams[0];
    if (want) {
        for (int i = 0; i < g_portal.nstreams; ++i) {
            if (g_portal.streams[i].x == want->x && g_portal.streams[i].y == want->y) {
                pick = &g_portal.streams[i];
                break;
            }
        }
    }
    st->node_id = pick->node;
    st->width = pick->w;
    st->height = pick->h;
    if (want && want->width > 0 && want->height > 0) {
        st->pixel_width = want->width;  /* wl_output mode: native pixels */
        st->pixel_height = want->height;
    }
    snprintf(st->rd_path, sizeof(st->rd_path), "%s", g_portal.session);
    st->pw_fd = fcntl(g_portal.pw_fd, F_DUPFD_CLOEXEC, 3);
    pthread_mutex_unlock(&g_setup_mu);
    if (st->pw_fd < 0) return -1;
    fprintf(stderr, "[portal] stream for %s -> PipeWire node %u (%dx%d)\n",
            st->display_id[0] ? st->display_id : "primary", st->node_id, st->width, st->height);
    return 0;
}

void tr_rd_portal_close(tr_rd_stream_t *st) {
    /* The shared portal session stays open; the PipeWire fd is closed by the consumer. */
    (void)st;
}

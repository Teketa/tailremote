/*
 * Clipboard over the Mutter RemoteDesktop session (GNOME).
 *
 * GNOME does not let background clients such as wl-copy / wl-paste own or
 * read the clipboard, but a remote desktop session may:
 *
 *   EnableClipboard          opt in for this session
 *   SelectionOwnerChanged    the host's clipboard changed (mime types)
 *   SelectionRead(mime)      fd that streams the host's clipboard
 *   SetSelection(mimes)      TailRemote now owns the clipboard
 *   SelectionTransfer        an app pastes: SelectionWrite(serial) gives an
 *                            fd for the data, then SelectionWriteDone
 *
 * Lock order: bus lock -> g_mu (D-Bus callbacks run with the bus lock held);
 * public functions never take the bus lock while holding g_mu.
 */
#include "rd/tr_rd_clipboard.h"
#include "rd/tr_dbus.h"
#include "rd/tr_desktop.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MRD_NAME "org.gnome.Mutter.RemoteDesktop"
#define MRD_SESSION_IFACE "org.gnome.Mutter.RemoteDesktop.Session"

#define MAX_ATTACHED 8
#define MAX_MIMES 32
#define CLIP_TIMEOUT_MS 2000

typedef struct {
    bool used;
    const tr_rd_stream_t *stream;
    char path[256];
    sd_bus_slot *slot_owner;
    sd_bus_slot *slot_transfer;
} attached_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static attached_t g_att[MAX_ATTACHED];
static char g_remote_mimes[MAX_MIMES][128]; /* host clipboard's types */
static int g_remote_nmimes = 0;
static bool g_we_own = false;
static char g_own_mime[128];
static uint8_t *g_own_data = NULL;
static size_t g_own_len = 0;

static bool is_text_mime(const char *m) {
    return strncmp(m, "text/plain", 10) == 0 || strcmp(m, "UTF8_STRING") == 0 ||
           strcmp(m, "STRING") == 0 || strcmp(m, "TEXT") == 0;
}

/* g_mu held. First attached session, or "" when none. */
static void current_path_locked(char *out, size_t cap) {
    out[0] = '\0';
    for (int i = 0; i < MAX_ATTACHED; ++i) {
        if (g_att[i].used) {
            snprintf(out, cap, "%s", g_att[i].path);
            return;
        }
    }
}

/* ---------- D-Bus callbacks (bus lock held) ---------- */

static int on_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata;
    (void)err;
    char mimes[MAX_MIMES][128];
    int n = 0;
    int is_owner = 0;
    if (sd_bus_message_enter_container(m, 'a', "{sv}") > 0) {
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            const char *key = NULL;
            sd_bus_message_read(m, "s", &key);
            const char *vt = NULL;
            if (key && strcmp(key, "mime-types") == 0 &&
                sd_bus_message_peek_type(m, NULL, &vt) > 0 && vt &&
                (strcmp(vt, "(as)") == 0 || strcmp(vt, "as") == 0) &&
                sd_bus_message_enter_container(m, 'v', vt) > 0) {
                /* Mutter sends "(as)"; accept a bare "as" as well. */
                bool wrapped = vt[0] == '(';
                if (!wrapped || sd_bus_message_enter_container(m, 'r', "as") > 0) {
                    if (sd_bus_message_enter_container(m, 'a', "s") > 0) {
                        const char *mt = NULL;
                        while (sd_bus_message_read(m, "s", &mt) > 0) {
                            if (n < MAX_MIMES && mt) snprintf(mimes[n++], sizeof(mimes[0]), "%s", mt);
                        }
                        sd_bus_message_exit_container(m);
                    }
                    if (wrapped) sd_bus_message_exit_container(m);
                }
                sd_bus_message_exit_container(m);
            } else if (key && strcmp(key, "session-is-owner") == 0 &&
                       sd_bus_message_enter_container(m, 'v', "b") > 0) {
                sd_bus_message_read(m, "b", &is_owner);
                sd_bus_message_exit_container(m);
            } else {
                sd_bus_message_skip(m, "v");
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
    }
    pthread_mutex_lock(&g_mu);
    if (!is_owner) {
        memcpy(g_remote_mimes, mimes, sizeof(mimes));
        g_remote_nmimes = n;
        g_we_own = false;
    }
    pthread_mutex_unlock(&g_mu);
    return 0;
}

typedef struct {
    int fd;
    uint32_t serial;
    char path[256];
    uint8_t *data;
    size_t len;
} write_job_t;

static void *write_job_main(void *arg) {
    write_job_t *job = (write_job_t *)arg;
    size_t off = 0;
    bool ok = true;
    while (off < job->len) {
        ssize_t w = write(job->fd, job->data + off, job->len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += (size_t)w;
    }
    close(job->fd);
    sd_bus *bus = tr_dbus_lock();
    if (bus) {
        sd_bus_call_method_async(bus, NULL, MRD_NAME, job->path, MRD_SESSION_IFACE,
                                 "SelectionWriteDone", NULL, NULL, "ub", job->serial, (int)ok);
        tr_dbus_unlock();
        tr_dbus_kick();
    }
    free(job->data);
    free(job);
    return NULL;
}

static int on_transfer(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    const char *path = (const char *)userdata;
    const char *mime = NULL;
    uint32_t serial = 0;
    if (sd_bus_message_read(m, "su", &mime, &serial) < 0) return 0;
    sd_bus *bus = sd_bus_message_get_bus(m);

    /* Copy what we own; text is served under every text type we offered. */
    uint8_t *copy = NULL;
    size_t len = 0;
    bool have = false;
    pthread_mutex_lock(&g_mu);
    if (g_we_own && g_own_data && mime &&
        (strcmp(mime, g_own_mime) == 0 || (is_text_mime(mime) && is_text_mime(g_own_mime)))) {
        copy = (uint8_t *)malloc(g_own_len ? g_own_len : 1);
        if (copy) {
            memcpy(copy, g_own_data, g_own_len);
            len = g_own_len;
            have = true;
        }
    }
    pthread_mutex_unlock(&g_mu);

    sd_bus_message *reply = NULL;
    int fd = -1;
    if (have && sd_bus_call_method(bus, MRD_NAME, path, MRD_SESSION_IFACE, "SelectionWrite", NULL,
                                   &reply, "u", serial) >= 0) {
        int rfd = -1;
        if (sd_bus_message_read(reply, "h", &rfd) >= 0 && rfd >= 0) {
            fd = fcntl(rfd, F_DUPFD_CLOEXEC, 3);
        }
    }
    if (reply) sd_bus_message_unref(reply);

    write_job_t *job = (fd >= 0) ? (write_job_t *)calloc(1, sizeof(*job)) : NULL;
    if (job) {
        job->fd = fd;
        job->serial = serial;
        snprintf(job->path, sizeof(job->path), "%s", path);
        job->data = copy;
        job->len = len;
        pthread_t th;
        if (pthread_create(&th, NULL, write_job_main, job) == 0) {
            pthread_detach(th);
            return 0;
        }
        free(job);
    }
    if (fd >= 0) close(fd);
    free(copy);
    sd_bus_call_method_async(bus, NULL, MRD_NAME, path, MRD_SESSION_IFACE, "SelectionWriteDone",
                             NULL, NULL, "ub", serial, 0);
    return 0;
}

/* ---------- session lifetime (bus lock held) ---------- */

void tr_rd_clipboard_attach_locked(sd_bus *bus, const tr_rd_stream_t *st) {
    if (!bus || !st || !st->rd_path[0]) return;
    pthread_mutex_lock(&g_mu);
    int slot = -1;
    for (int i = 0; i < MAX_ATTACHED; ++i) {
        if (!g_att[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_mu);
        return;
    }
    attached_t *a = &g_att[slot];
    memset(a, 0, sizeof(*a));
    a->used = true;
    a->stream = st;
    snprintf(a->path, sizeof(a->path), "%s", st->rd_path);
    pthread_mutex_unlock(&g_mu);

    /* Callbacks only take g_mu, and userdata (a->path) lives until detach. */
    sd_bus_match_signal(bus, &a->slot_owner, NULL, a->path, MRD_SESSION_IFACE,
                        "SelectionOwnerChanged", on_owner_changed, NULL);
    sd_bus_match_signal(bus, &a->slot_transfer, NULL, a->path, MRD_SESSION_IFACE,
                        "SelectionTransfer", on_transfer, a->path);
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r = sd_bus_call_method(bus, MRD_NAME, a->path, MRD_SESSION_IFACE, "EnableClipboard",
                               &err, NULL, "a{sv}", 0);
    if (r < 0) {
        fprintf(stderr, "[gnome] EnableClipboard failed: %s\n", err.message ? err.message : strerror(-r));
    }
    sd_bus_error_free(&err);
}

void tr_rd_clipboard_detach_locked(sd_bus *bus, const tr_rd_stream_t *st) {
    (void)bus;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < MAX_ATTACHED; ++i) {
        attached_t *a = &g_att[i];
        if (a->used && a->stream == st) {
            if (a->slot_owner) sd_bus_slot_unref(a->slot_owner);
            if (a->slot_transfer) sd_bus_slot_unref(a->slot_transfer);
            memset(a, 0, sizeof(*a));
        }
    }
    bool any = false;
    for (int i = 0; i < MAX_ATTACHED; ++i) any = any || g_att[i].used;
    if (!any) g_we_own = false; /* Mutter drops our selection with the session */
    pthread_mutex_unlock(&g_mu);
}

/* ---------- public ---------- */

static int read_fd_all(int fd, size_t max_bytes, uint8_t **out, size_t *out_len) {
    size_t cap = 65536, len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) return -1;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - t0.tv_sec) * 1000L + (now.tv_nsec - t0.tv_nsec) / 1000000L;
        if (elapsed >= CLIP_TIMEOUT_MS) break;
        struct pollfd p = {.fd = fd, .events = POLLIN, .revents = 0};
        int pr = poll(&p, 1, (int)(CLIP_TIMEOUT_MS - elapsed));
        if (pr <= 0) break;
        if (len == cap) {
            if (cap >= max_bytes) {
                free(buf);
                return -1;
            }
            size_t ncap = cap * 2 > max_bytes ? max_bytes : cap * 2;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) {
                free(buf);
                return -1;
            }
            buf = nb;
            cap = ncap;
        }
        ssize_t r = read(fd, buf + len, cap - len);
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            free(buf);
            return -1;
        }
        if (r == 0) {
            *out = buf;
            *out_len = len;
            return 0;
        }
        len += (size_t)r;
    }
    free(buf);
    return -1; /* timed out */
}

bool tr_rd_clipboard_read(char *mime_out, size_t mime_cap, size_t max_bytes,
                          uint8_t **data_out, size_t *len_out, int *rc_out) {
    if (tr_desktop_backend() != TR_DESKTOP_MUTTER) return false;
    char path[256];
    char chosen[128] = {0};
    pthread_mutex_lock(&g_mu);
    current_path_locked(path, sizeof(path));
    if (!path[0]) {
        pthread_mutex_unlock(&g_mu);
        return false; /* no session: let the wl-paste path try */
    }
    if (g_we_own && g_own_data) {
        /* The host clipboard is what a viewer pushed: answer from memory. */
        *data_out = (uint8_t *)malloc(g_own_len ? g_own_len : 1);
        if (*data_out) memcpy(*data_out, g_own_data, g_own_len);
        *len_out = g_own_len;
        if (mime_out && mime_cap) snprintf(mime_out, mime_cap, "%s", g_own_mime);
        pthread_mutex_unlock(&g_mu);
        *rc_out = *data_out ? 0 : -1;
        return true;
    }
    static const char *prefs[] = {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "image/png"};
    if (mime_out && mime_out[0]) {
        for (int i = 0; i < g_remote_nmimes; ++i) {
            if (strcmp(g_remote_mimes[i], mime_out) == 0) snprintf(chosen, sizeof(chosen), "%s", mime_out);
        }
    }
    for (size_t p = 0; !chosen[0] && p < sizeof(prefs) / sizeof(prefs[0]); ++p) {
        for (int i = 0; i < g_remote_nmimes; ++i) {
            if (strcmp(g_remote_mimes[i], prefs[p]) == 0) {
                snprintf(chosen, sizeof(chosen), "%s", prefs[p]);
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_mu);
    if (!chosen[0]) {
        *rc_out = -1; /* empty or unsupported clipboard */
        return true;
    }

    int fd = -1;
    sd_bus *bus = tr_dbus_lock();
    if (bus) {
        sd_bus_message *reply = NULL;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        if (sd_bus_call_method(bus, MRD_NAME, path, MRD_SESSION_IFACE, "SelectionRead", &err, &reply,
                               "s", chosen) >= 0) {
            int rfd = -1;
            if (sd_bus_message_read(reply, "h", &rfd) >= 0 && rfd >= 0) fd = fcntl(rfd, F_DUPFD_CLOEXEC, 3);
        } else {
            fprintf(stderr, "[gnome] SelectionRead(%s) failed: %s\n", chosen, err.message ? err.message : "");
        }
        if (reply) sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
        tr_dbus_unlock();
    }
    if (fd < 0) {
        *rc_out = -1;
        return true;
    }
    *rc_out = read_fd_all(fd, max_bytes, data_out, len_out);
    close(fd);
    if (*rc_out == 0 && mime_out && mime_cap) {
        snprintf(mime_out, mime_cap, "%s",
                 is_text_mime(chosen) ? "text/plain;charset=utf-8" : chosen);
    }
    return true;
}

bool tr_rd_clipboard_write(const char *mime, const uint8_t *data, size_t len, int *rc_out) {
    if (tr_desktop_backend() != TR_DESKTOP_MUTTER) return false;
    const char *m = (mime && mime[0]) ? mime : "text/plain;charset=utf-8";
    char path[256];
    uint8_t *copy = (uint8_t *)malloc(len ? len : 1);
    if (!copy) {
        *rc_out = -1;
        return true;
    }
    if (len) memcpy(copy, data, len);

    pthread_mutex_lock(&g_mu);
    current_path_locked(path, sizeof(path));
    if (!path[0]) {
        pthread_mutex_unlock(&g_mu);
        free(copy);
        return false;
    }
    free(g_own_data);
    g_own_data = copy;
    g_own_len = len;
    snprintf(g_own_mime, sizeof(g_own_mime), "%s", m);
    g_we_own = true;
    pthread_mutex_unlock(&g_mu);

    const char *text_types[] = {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "STRING", "TEXT", NULL};
    const char *one[] = {m, NULL};
    char **types = (char **)(is_text_mime(m) ? text_types : one);

    int rc = -1;
    sd_bus *bus = tr_dbus_lock();
    if (bus) {
        sd_bus_message *call = NULL;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        if (sd_bus_message_new_method_call(bus, &call, MRD_NAME, path, MRD_SESSION_IFACE, "SetSelection") >= 0 &&
            sd_bus_message_open_container(call, 'a', "{sv}") >= 0 &&
            sd_bus_message_open_container(call, 'e', "sv") >= 0 &&
            sd_bus_message_append(call, "s", "mime-types") >= 0 &&
            sd_bus_message_open_container(call, 'v', "(as)") >= 0 &&
            sd_bus_message_open_container(call, 'r', "as") >= 0 &&
            sd_bus_message_append_strv(call, types) >= 0 &&
            sd_bus_message_close_container(call) >= 0 &&
            sd_bus_message_close_container(call) >= 0 &&
            sd_bus_message_close_container(call) >= 0 &&
            sd_bus_message_close_container(call) >= 0) {
            int r = sd_bus_call(bus, call, 0, &err, NULL);
            if (r >= 0) rc = 0;
            else fprintf(stderr, "[gnome] SetSelection failed: %s\n", err.message ? err.message : strerror(-r));
        }
        if (call) sd_bus_message_unref(call);
        sd_bus_error_free(&err);
        tr_dbus_unlock();
    }
    *rc_out = rc;
    return true;
}

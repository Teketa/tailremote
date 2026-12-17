#include "rd/tr_dbus.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static sd_bus *g_bus = NULL;
static bool g_failed = false;
static int g_wake_fd = -1;
static pthread_t g_thread;

static uint64_t now_usec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static void *dispatch_main(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_mu);
        sd_bus *bus = g_bus;
        if (!bus) {
            pthread_mutex_unlock(&g_mu);
            break;
        }
        int r;
        do {
            r = sd_bus_process(bus, NULL);
        } while (r > 0);
        if (r < 0 && r != -EBUSY) {
            fprintf(stderr, "[dbus] session bus connection lost: %s\n", strerror(-r));
            pthread_mutex_unlock(&g_mu);
            break;
        }
        int fd = sd_bus_get_fd(bus);
        int events = sd_bus_get_events(bus);
        uint64_t until = UINT64_MAX;
        sd_bus_get_timeout(bus, &until);
        pthread_mutex_unlock(&g_mu);

        int timeout_ms = 250;
        if (until != UINT64_MAX) {
            uint64_t now = now_usec();
            uint64_t ms = until > now ? (until - now + 999) / 1000 : 0;
            if (ms < (uint64_t)timeout_ms) timeout_ms = (int)ms;
        }
        struct pollfd pfd[2] = {
            {.fd = fd, .events = (short)(events > 0 ? events : POLLIN), .revents = 0},
            {.fd = g_wake_fd, .events = POLLIN, .revents = 0},
        };
        int prc = poll(pfd, 2, timeout_ms);
        if (prc > 0 && (pfd[1].revents & POLLIN)) {
            uint64_t v;
            ssize_t ign = read(g_wake_fd, &v, sizeof(v));
            (void)ign;
        }
    }
    return NULL;
}

sd_bus *tr_dbus_lock(void) {
    pthread_mutex_lock(&g_mu);
    if (g_bus) return g_bus;
    if (g_failed) {
        pthread_mutex_unlock(&g_mu);
        return NULL;
    }
    sd_bus *bus = NULL;
    int r = sd_bus_open_user(&bus);
    if (r < 0) {
        fprintf(stderr, "[dbus] cannot connect to the session bus: %s\n", strerror(-r));
        g_failed = true;
        pthread_mutex_unlock(&g_mu);
        return NULL;
    }
    g_wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    g_bus = bus;
    if (pthread_create(&g_thread, NULL, dispatch_main, NULL) != 0) {
        sd_bus_flush_close_unref(bus);
        g_bus = NULL;
        g_failed = true;
        pthread_mutex_unlock(&g_mu);
        return NULL;
    }
    pthread_detach(g_thread);
    return g_bus;
}

void tr_dbus_unlock(void) {
    pthread_mutex_unlock(&g_mu);
}

void tr_dbus_kick(void) {
    if (g_wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t ign = write(g_wake_fd, &one, sizeof(one));
        (void)ign;
    }
}

void tr_dbus_waiter_init(tr_dbus_waiter_t *w) {
    memset(w, 0, sizeof(*w));
    pthread_mutex_init(&w->mu, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&w->cv, &attr);
    pthread_condattr_destroy(&attr);
}

void tr_dbus_waiter_destroy(tr_dbus_waiter_t *w) {
    if (w->msg) {
        /* Message refcounts are not atomic: drop it under the bus lock. */
        if (tr_dbus_lock()) {
            sd_bus_message_unref(w->msg);
            tr_dbus_unlock();
        }
        w->msg = NULL;
    }
    pthread_cond_destroy(&w->cv);
    pthread_mutex_destroy(&w->mu);
}

bool tr_dbus_waiter_wait(tr_dbus_waiter_t *w, int timeout_ms) {
    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_sec += timeout_ms / 1000;
    dl.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) {
        dl.tv_sec += 1;
        dl.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&w->mu);
    while (!w->done) {
        if (pthread_cond_timedwait(&w->cv, &w->mu, &dl) == ETIMEDOUT) break;
    }
    bool done = w->done;
    pthread_mutex_unlock(&w->mu);
    return done;
}

int tr_dbus_waiter_signal_cb(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    tr_dbus_waiter_t *w = (tr_dbus_waiter_t *)userdata;
    pthread_mutex_lock(&w->mu);
    if (!w->done) {
        w->msg = sd_bus_message_ref(m);
        w->done = true;
        pthread_cond_broadcast(&w->cv);
    }
    pthread_mutex_unlock(&w->mu);
    return 0;
}

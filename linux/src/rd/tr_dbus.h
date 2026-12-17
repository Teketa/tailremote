#pragma once

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <systemd/sd-bus.h>

/*
 * One shared session-bus connection for the whole process.
 *
 * sd-bus objects are not thread safe, so every use of the bus (and of
 * messages/slots created from it) must happen between tr_dbus_lock() and
 * tr_dbus_unlock(). A dispatcher thread processes incoming messages, so
 * signal/async-reply callbacks run on that thread with the lock held.
 *
 * Mutter ties remote desktop sessions to the bus connection that created
 * them, so this connection lives as long as the process.
 */

/* Returns the locked bus, connecting and starting the dispatcher on first use.
 * Returns NULL (unlocked) when the session bus is unreachable. */
sd_bus *tr_dbus_lock(void);
void tr_dbus_unlock(void);

/* Wake the dispatcher so queued outgoing messages are flushed promptly.
 * Call after sending with the lock held or just after releasing it. */
void tr_dbus_kick(void);

/* A one-shot event filled in from a dispatcher callback. */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool done;
    sd_bus_message *msg; /* referenced message (signal), released by tr_dbus_waiter_destroy */
} tr_dbus_waiter_t;

void tr_dbus_waiter_init(tr_dbus_waiter_t *w);
void tr_dbus_waiter_destroy(tr_dbus_waiter_t *w);
/* Waits without holding the bus lock. Returns true when signalled. */
bool tr_dbus_waiter_wait(tr_dbus_waiter_t *w, int timeout_ms);
/* For use as an sd_bus_message_handler_t with userdata = tr_dbus_waiter_t*. */
int tr_dbus_waiter_signal_cb(sd_bus_message *m, void *userdata, sd_bus_error *err);

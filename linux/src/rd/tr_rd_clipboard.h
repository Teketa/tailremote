#pragma once

#include "rd/tr_rd.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <systemd/sd-bus.h>

/*
 * GNOME clipboard through the Mutter RemoteDesktop session.
 *
 * The public functions return false when they do not apply (not GNOME, or no
 * remote desktop session is open yet) so the caller can fall back to
 * wl-copy / wl-paste; otherwise they return true and set *rc_out.
 */
bool tr_rd_clipboard_read(char *mime_out, size_t mime_cap, size_t max_bytes,
                          uint8_t **data_out, size_t *len_out, int *rc_out);
bool tr_rd_clipboard_write(const char *mime, const uint8_t *data, size_t len, int *rc_out);

/* Session lifetime hooks for tr_rd_mutter.c, called with the bus lock held. */
void tr_rd_clipboard_attach_locked(sd_bus *bus, const tr_rd_stream_t *st);
void tr_rd_clipboard_detach_locked(sd_bus *bus, const tr_rd_stream_t *st);

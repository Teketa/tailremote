#pragma once

/*
 * Remote desktop layer for GNOME (Mutter D-Bus API) and other desktops
 * (xdg-desktop-portal). Gives the capture code a PipeWire node to read and
 * routes injected input into the session that owns that node.
 */

#include "tr_capture.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TR_RD_VIRTUAL_NAME "TAILREMOTE"

typedef enum {
    TR_RD_VIA_MUTTER = 0,
    TR_RD_VIA_PORTAL = 1,
    TR_RD_VIA_KWIN = 2,
} tr_rd_transport_t;

typedef struct tr_rd_stream {
    int backend;              /* tr_desktop_backend_t */
    char display_id[64];
    uint32_t node_id;
    int pw_fd;                /* portal: PipeWire remote fd owned by the stream, -1 = default daemon */
    int width;                /* stream coordinate space for absolute pointer motion */
    int height;
    int pixel_width;          /* native pixel size when known (0 = unknown) */
    int pixel_height;
    bool is_virtual;
    int virt_width;           /* requested virtual size (negotiated in the format) */
    int virt_height;
    int virt_fps;
    uint32_t virt_generation;
    atomic_bool closed;       /* compositor closed the session: capture should reopen */
    atomic_bool retire;       /* host removed the display: capture should stop using it */

    int transport;            /* tr_rd_transport_t: who opened the stream */
    void *kwin;               /* KWin screencast stream (tr_rd_kwin.c) */

    /* backend private */
    char rd_path[256];        /* Mutter RemoteDesktop session / portal session handle */
    char sc_path[128];
    char stream_path[128];
    void *slot_closed;        /* sd_bus_slot* */
    struct tr_rd_stream *next;
} tr_rd_stream_t;

/* Open a capture stream for display_id ("" = primary). Blocks up to a few
 * seconds (or, for the portal, until the user answers the consent dialog
 * the first time). Returns NULL on failure. */
tr_rd_stream_t *tr_rd_stream_open(const char *display_id, bool show_cursor);
void tr_rd_stream_close(tr_rd_stream_t *st);
/* Monotonic counter bumped whenever the virtual display size changes. */
uint32_t tr_rd_virtual_generation(void);

/* Displays (physical outputs plus the virtual display while it exists). */
int tr_rd_list_displays(tr_display_t *out, int max_out);
int tr_rd_ensure_virtual(int width, int height, int fps, float scale, char *out_name, size_t out_cap);
int tr_rd_remove_virtual(const char *name);

/* Input, routed to the open stream for display_id (or any open stream). */
void tr_rd_pointer_abs(const char *display_id, double nx, double ny);
void tr_rd_pointer_button(uint32_t evdev_button, bool down);
void tr_rd_pointer_axis(double dx, double dy);
void tr_rd_key(uint32_t evdev_keycode, bool down);

/* Keep the screen awake while a viewer is connected. */
void tr_rd_set_idle_inhibit(bool active);

/* Backend internals shared between tr_rd*.c */
void tr_rd_mark_all_closed(void);
int tr_rd_mutter_open(tr_rd_stream_t *st, bool show_cursor);
void tr_rd_mutter_close(tr_rd_stream_t *st);
int tr_rd_portal_open(tr_rd_stream_t *st, bool show_cursor);
void tr_rd_portal_close(tr_rd_stream_t *st);
int tr_rd_wayland_outputs(tr_display_t *out, int max_out);

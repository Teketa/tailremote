#pragma once

#include "tr_capture.h"

/* PipeWire screen capture for the GNOME (Mutter) and portal backends. */
typedef struct tr_pw_capture tr_pw_capture_t;

tr_pw_capture_t *tr_pw_capture_create(const char *display_id, int target_fps,
                                      tr_frame_cb on_frame, void *userdata);
int tr_pw_capture_start(tr_pw_capture_t *cap);
void tr_pw_capture_stop(tr_pw_capture_t *cap);
void tr_pw_capture_set_show_cursor(tr_pw_capture_t *cap, bool show);
/* The encoder could not import a GPU buffer: reopen with shared memory. */
void tr_pw_capture_disable_dmabuf(tr_pw_capture_t *cap);
void tr_pw_capture_request_settle(tr_pw_capture_t *cap);
void tr_pw_capture_destroy(tr_pw_capture_t *cap);

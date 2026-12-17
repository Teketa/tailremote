#pragma once

#include "rd/tr_rd.h"

#include <stdbool.h>
#include <stdint.h>

/* KDE Plasma via KWin's screencast + fake-input protocols (see tr_rd_kwin.c). */
bool tr_rd_kwin_available(void);
bool tr_rd_kwin_supports_virtual(void);
int tr_rd_kwin_open(tr_rd_stream_t *st, bool show_cursor);
void tr_rd_kwin_close(tr_rd_stream_t *st);

void tr_rd_kwin_pointer_abs(const char *display_id, bool is_virtual, double nx, double ny);
void tr_rd_kwin_pointer_button(uint32_t evdev_button, bool down);
void tr_rd_kwin_pointer_axis(double dx, double dy);
void tr_rd_kwin_key(uint32_t evdev_keycode, bool down);

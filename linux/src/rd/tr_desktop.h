#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Which compositor integration the host uses for capture and input.
 *
 *   WLR     wlroots / Hyprland: wlr-screencopy, wlr-virtual-pointer,
 *           virtual-keyboard and hyprctl (the original Omarchy path).
 *   MUTTER  GNOME Shell: org.gnome.Mutter.RemoteDesktop + ScreenCast over
 *           D-Bus, video over PipeWire. No consent prompt, so it works
 *           unattended.
 *   PORTAL  Everything else (KDE Plasma, ...): xdg-desktop-portal
 *           RemoteDesktop + ScreenCast with a persisted restore token,
 *           video over PipeWire.
 *
 * TAILREMOTE_BACKEND=wlr|gnome|portal overrides the detection.
 */
typedef enum {
    TR_DESKTOP_WLR = 0,
    TR_DESKTOP_MUTTER = 1,
    TR_DESKTOP_PORTAL = 2,
} tr_desktop_backend_t;

tr_desktop_backend_t tr_desktop_backend(void);

/* True when capture/input go through the D-Bus + PipeWire remote desktop layer. */
static inline bool tr_desktop_uses_rd(void) {
    return tr_desktop_backend() != TR_DESKTOP_WLR;
}

const char *tr_desktop_backend_name(tr_desktop_backend_t b);

/* Human readable platform label, e.g. "Linux/GNOME", "Linux/KDE", "Linux/Hyprland". */
const char *tr_desktop_platform_label(void);

#ifdef __cplusplus
}
#endif

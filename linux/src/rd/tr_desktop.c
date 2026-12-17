#include "rd/tr_desktop.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static tr_desktop_backend_t g_backend = TR_DESKTOP_WLR;
static char g_label[64] = "Linux";

static bool contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t n = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        size_t i = 0;
        while (i < n && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) ++i;
        if (i == n) return true;
    }
    return false;
}

static void detect(void) {
    const char *forced = getenv("TAILREMOTE_BACKEND");
    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    const char *hypr = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    const char *swaysock = getenv("SWAYSOCK");

    if (forced && forced[0]) {
        if (strcmp(forced, "gnome") == 0 || strcmp(forced, "mutter") == 0) g_backend = TR_DESKTOP_MUTTER;
        else if (strcmp(forced, "portal") == 0 || strcmp(forced, "kde") == 0) g_backend = TR_DESKTOP_PORTAL;
        else g_backend = TR_DESKTOP_WLR;
    } else if ((hypr && hypr[0]) || contains_ci(desktop, "hyprland")) {
        g_backend = TR_DESKTOP_WLR;
    } else if (contains_ci(desktop, "gnome")) {
        g_backend = TR_DESKTOP_MUTTER;
    } else if ((swaysock && swaysock[0]) || contains_ci(desktop, "sway") ||
               contains_ci(desktop, "river") || contains_ci(desktop, "wayfire") ||
               contains_ci(desktop, "labwc")) {
        g_backend = TR_DESKTOP_WLR;
    } else {
        g_backend = TR_DESKTOP_PORTAL;
    }

    if ((hypr && hypr[0]) || contains_ci(desktop, "hyprland")) {
        snprintf(g_label, sizeof(g_label), "Linux/Hyprland");
    } else if (contains_ci(desktop, "gnome")) {
        snprintf(g_label, sizeof(g_label), "Linux/GNOME");
    } else if (contains_ci(desktop, "kde")) {
        snprintf(g_label, sizeof(g_label), "Linux/KDE");
    } else if (desktop && desktop[0]) {
        snprintf(g_label, sizeof(g_label), "Linux/%.48s", desktop);
    } else {
        snprintf(g_label, sizeof(g_label), "Linux");
    }
}

tr_desktop_backend_t tr_desktop_backend(void) {
    pthread_once(&g_once, detect);
    return g_backend;
}

const char *tr_desktop_backend_name(tr_desktop_backend_t b) {
    switch (b) {
        case TR_DESKTOP_MUTTER: return "gnome-remote-desktop";
        case TR_DESKTOP_PORTAL: return "xdg-desktop-portal";
        case TR_DESKTOP_WLR:
        default: return "wlroots";
    }
}

const char *tr_desktop_platform_label(void) {
    pthread_once(&g_once, detect);
    return g_label;
}

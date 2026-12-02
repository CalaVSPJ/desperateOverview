#ifndef DESPERATEOVERVIEW_TYPES_H
#define DESPERATEOVERVIEW_TYPES_H

#include <glib.h>
#include <stdint.h>
#include "desperateOverview_core.h"

typedef struct _GdkPixbuf GdkPixbuf;

typedef struct {
    int  x, y, w, h;
    char  addr[64];
    GdkPixbuf *thumb_pixbuf;
    GdkPixbuf *live_pixbuf;
    char *thumb_b64;
    char *class_name;
    char *initial_class;
    char *title;
    guint32 thumb_crc;
    guint64 live_cookie;
    double top_preview_x, top_preview_y, top_preview_w, top_preview_h;
    gboolean top_preview_valid;
    double close_btn_cx, close_btn_cy, close_btn_r;
    gboolean close_btn_valid;
} WindowInfo;

typedef struct {
    int count;
    WindowInfo wins[MAX_WINS_PER_WS];
    char name[CORE_WS_NAME_LEN];
    int  mon_id;      /* Hyprland monitor id, -1 if unknown */
} WorkspaceWindows;

#endif /* DESPERATEOVERVIEW_TYPES_H */



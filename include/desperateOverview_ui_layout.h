#ifndef DESPERATEOVERVIEW_UI_LAYOUT_H
#define DESPERATEOVERVIEW_UI_LAYOUT_H

#include <gtk/gtk.h>

void desperateOverview_ui_build_overlay_content(GtkWidget *root_box);

/* Fill `root_box` with a single cell for `wsid` (secondary-monitor panel).
 * Returns the cell, which is the panel's "content" for outside-click tests. */
GtkWidget *desperateOverview_ui_build_single_cell_content(GtkWidget *root_box, int wsid);

#endif /* DESPERATEOVERVIEW_UI_LAYOUT_H */


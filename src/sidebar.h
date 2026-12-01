/* sidebar.h: places, bookmarks and drives.
 *
 * Sections: Places (Home, Desktop, Documents, Downloads, Music, Pictures,
 * Videos — the XDG special dirs that exist —, File System, Trash),
 * Bookmarks (~/.config/gtk-3.0/bookmarks, monitored, shared with GTK and
 * other file managers), Devices (drives.h).  Right click on a bookmark:
 * Remove; on a drive: Mount / Unmount / Eject.
 */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define DORY_TYPE_SIDEBAR (dory_sidebar_get_type ())
G_DECLARE_FINAL_TYPE (DorySidebar, dory_sidebar, DORY, SIDEBAR, GtkWidget)

DorySidebar *dory_sidebar_new (void);

/* Highlight the row matching @location (NULL: none). */
void dory_sidebar_set_location   (DorySidebar *self, GFile *location);
void dory_sidebar_set_trash_selected (DorySidebar *self);

/* Signals:
 *   "open-location" (GFile *location)  a place, bookmark or mounted drive;
 *                    activating an unmounted drive mounts it first
 *   "open-trash"    ()
 */

/* Append @dir to the GTK bookmarks file (no-op if already present). */
gboolean dory_bookmarks_add    (GFile *dir, GError **error);
gboolean dory_bookmarks_remove (GFile *dir, GError **error);
gboolean dory_bookmarks_contains (GFile *dir);

G_END_DECLS

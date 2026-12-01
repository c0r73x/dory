/* dory-app.h: the GtkApplication for both modes, in one process.
 *
 * Unique app "io.github.c0r73x.Dory".  `dory [DIR|FILE...]` opens a file
 * manager window per argument (home by default).  `dory --portal` (D-Bus
 * activation) makes the running instance, or a new one without a window,
 * own the FileChooser portal bus name; it keeps running while it does.
 */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define DORY_TYPE_APP (dory_app_get_type ())
G_DECLARE_FINAL_TYPE (DoryApp, dory_app, DORY, APP, GtkApplication)

DoryApp *dory_app_new (void);

G_END_DECLS

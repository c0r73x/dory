/* dory-app.h: the GtkApplication for both modes.
 *
 * File manager: unique app "io.github.c0r73x.Dory"; `dory [DIR|FILE...]`
 * opens a window per argument (the current directory by default).
 * Portal: `dory --portal` (non-unique), owns the portal bus name, stays
 * alive while the name is owned.
 */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define DORY_TYPE_APP (dory_app_get_type ())
G_DECLARE_FINAL_TYPE (DoryApp, dory_app, DORY, APP, GtkApplication)

DoryApp *dory_app_new (gboolean portal_mode);
gboolean dory_app_is_portal (DoryApp *self);

G_END_DECLS

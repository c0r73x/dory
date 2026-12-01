/* dory-window.h: the file manager window: a DoryFrame in manager mode. */
#pragma once

#include <gtk/gtk.h>
#include "dory-frame.h"

G_BEGIN_DECLS

#define DORY_TYPE_WINDOW (dory_window_get_type ())
G_DECLARE_FINAL_TYPE (DoryWindow, dory_window, DORY, WINDOW, GtkApplicationWindow)

DoryWindow *dory_window_new (GtkApplication *app, GFile *location);
DoryFrame  *dory_window_get_frame (DoryWindow *self);

G_END_DECLS

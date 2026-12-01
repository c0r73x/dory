/* gtk-util.h: small GTK helpers. */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

/* Modal error with @primary as heading and the error message as detail. */
void dory_show_error (GtkWindow *parent, const char *primary, const GError *error);

/* "4 items", "1 item" */
char *dory_format_item_count (guint64 n);

/* "%Y-%m-%d %H:%M" in local time; for today "Today %H:%M". */
char *dory_format_date (GDateTime *date);

/* GFileInfo modification time as GDateTime (transfer full, NULL if unset). */
GDateTime *dory_info_get_modified (GFileInfo *info);

/* Find the GtkWindow of @widget, or NULL. */
GtkWindow *dory_widget_get_window (GtkWidget *widget);

G_END_DECLS

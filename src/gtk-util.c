/* gtk-util.c: small GTK helpers. */
#include "gtk-util.h"

void
dory_show_error (GtkWindow *parent, const char *primary, const GError *error)
{
  g_return_if_fail (primary != NULL);

  GtkAlertDialog *dialog = gtk_alert_dialog_new ("%s", primary);
  if (error != NULL)
    gtk_alert_dialog_set_detail (dialog, error->message);
  gtk_alert_dialog_set_modal (dialog, TRUE);
  gtk_alert_dialog_show (dialog, parent);
  g_object_unref (dialog);
}

char *
dory_format_item_count (guint64 n)
{
  return g_strdup_printf (g_dngettext (NULL, "%" G_GUINT64_FORMAT " item",
                                       "%" G_GUINT64_FORMAT " items", n), n);
}

char *
dory_format_date (GDateTime *date)
{
  g_return_val_if_fail (date != NULL, NULL);

  g_autoptr (GDateTime) local = g_date_time_to_local (date);
  g_autoptr (GDateTime) now = g_date_time_new_now_local ();
  if (local == NULL || now == NULL)
    return g_strdup ("");

  if (g_date_time_get_year (local) == g_date_time_get_year (now)
      && g_date_time_get_day_of_year (local) == g_date_time_get_day_of_year (now))
    return g_date_time_format (local, "Today %H:%M");

  return g_date_time_format (local, "%Y-%m-%d %H:%M");
}

GDateTime *
dory_info_get_modified (GFileInfo *info)
{
  g_return_val_if_fail (G_IS_FILE_INFO (info), NULL);

  if (!g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_TIME_MODIFIED))
    return NULL;
  return g_file_info_get_modification_date_time (info);
}

GtkWindow *
dory_widget_get_window (GtkWidget *widget)
{
  if (widget == NULL)
    return NULL;

  GtkRoot *root = gtk_widget_get_root (widget);
  return GTK_IS_WINDOW (root) ? GTK_WINDOW (root) : NULL;
}

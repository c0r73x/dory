/* dory-window.c: the file manager window. */
#include "dory-window.h"
#include "settings.h"

struct _DoryWindow
{
  GtkApplicationWindow parent_instance;
  DoryFrame *frame;
};

G_DEFINE_FINAL_TYPE (DoryWindow, dory_window, GTK_TYPE_APPLICATION_WINDOW)

static void
update_title (DoryWindow *self)
{
  GFile *location = dory_frame_get_location (self->frame);
  g_autofree char *name = NULL;

  if (location != NULL)
    {
      g_autoptr (GFileInfo) info = g_file_query_info (location, G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME,
                                                      G_FILE_QUERY_INFO_NONE, NULL, NULL);
      if (info != NULL)
        name = g_strdup (g_file_info_get_display_name (info));
      else
        name = g_file_get_basename (location);
    }

  gtk_window_set_title (GTK_WINDOW (self), name != NULL ? name : "Dory");
}

static gboolean
dory_window_close_request (GtkWindow *window)
{
  if (!gtk_window_is_maximized (window) && !gtk_window_is_fullscreen (window))
    {
      int width = 0, height = 0;
      gtk_window_get_default_size (window, &width, &height);
      if (width > 0 && height > 0)
        {
          dory_settings_set_int (DORY_SETTING_WINDOW_WIDTH, width);
          dory_settings_set_int (DORY_SETTING_WINDOW_HEIGHT, height);
        }
    }

  return GTK_WINDOW_CLASS (dory_window_parent_class)->close_request (window);
}

static void
dory_window_class_init (DoryWindowClass *klass)
{
  GTK_WINDOW_CLASS (klass)->close_request = dory_window_close_request;
}

static void
dory_window_init (DoryWindow *self)
{
  self->frame = dory_frame_new (DORY_FRAME_MANAGER);
  gtk_window_set_child (GTK_WINDOW (self), GTK_WIDGET (self->frame));
  gtk_window_set_default_size (GTK_WINDOW (self),
                               dory_settings_get_int (DORY_SETTING_WINDOW_WIDTH),
                               dory_settings_get_int (DORY_SETTING_WINDOW_HEIGHT));
  g_signal_connect_swapped (self->frame, "location-changed", G_CALLBACK (update_title), self);
}

DoryWindow *
dory_window_new (GtkApplication *app, GFile *location)
{
  DoryWindow *self = g_object_new (DORY_TYPE_WINDOW, "application", app, NULL);
  dory_frame_set_location (self->frame, location);
  return self;
}

DoryFrame *
dory_window_get_frame (DoryWindow *self)
{
  return self->frame;
}

/* dory-app.c: the GtkApplication for the file manager and the portal. */
#include "config.h"
#include "dory-app.h"
#include "dory-window.h"
#include "picker.h"
#include "settings.h"

struct _DoryApp
{
  GtkApplication parent_instance;
  gboolean portal;
  guint owner_id;
};

G_DEFINE_FINAL_TYPE (DoryApp, dory_app, GTK_TYPE_APPLICATION)

static const char app_css[] =
  "dory-browser .dory-cut { opacity: 0.5; }\n"
  "dory-browser .dory-dimmed { opacity: 0.45; }\n"
  "dory-browser gridview > child { padding: 6px; border-radius: 6px; }\n"
  "dory-browser .dory-statusbar { padding: 2px 8px; }\n"
  "dory-pathbar button.dory-current { font-weight: bold; }\n"
  "dory-preview { padding: 12px; }\n"
  "dory-preview .dory-preview-key { opacity: 0.7; }\n";

static void
load_css (void)
{
  GdkDisplay *display = gdk_display_get_default ();
  if (display == NULL)
    return;

  g_autoptr (GtkCssProvider) provider = gtk_css_provider_new ();
  gtk_css_provider_load_from_string (provider, app_css);
  gtk_style_context_add_provider_for_display (display, GTK_STYLE_PROVIDER (provider),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
}

static void
on_bus_acquired (GDBusConnection *connection, const char *name, gpointer user_data)
{
  DoryApp *self = DORY_APP (user_data);
  g_autoptr (GError) error = NULL;

  if (!dory_picker_export (GTK_APPLICATION (self), connection, &error))
    {
      g_critical ("Could not export the FileChooser portal: %s", error->message);
      g_application_quit (G_APPLICATION (self));
    }
}

static void
on_name_lost (GDBusConnection *connection, const char *name, gpointer user_data)
{
  /* Another instance owns the name, or the bus went away. */
  g_message ("Lost bus name %s, exiting", name);
  g_application_quit (G_APPLICATION (user_data));
}

static void
new_window_activated (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  GtkApplication *app = GTK_APPLICATION (user_data);
  GtkWindow *active = gtk_application_get_active_window (app);
  GFile *location = NULL;

  if (DORY_IS_WINDOW (active))
    location = dory_frame_get_location (dory_window_get_frame (DORY_WINDOW (active)));

  g_autoptr (GFile) home = g_file_new_for_path (g_get_home_dir ());
  gtk_window_present (GTK_WINDOW (dory_window_new (app, location != NULL ? location : home)));
}

static void
quit_activated (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  GtkApplication *app = GTK_APPLICATION (user_data);
  GList *windows = g_list_copy (gtk_application_get_windows (app));
  for (GList *l = windows; l != NULL; l = l->next)
    gtk_window_close (l->data);
  g_list_free (windows);
}

static void
dory_app_startup (GApplication *app)
{
  DoryApp *self = DORY_APP (app);

  G_APPLICATION_CLASS (dory_app_parent_class)->startup (app);

  dory_settings_init ();
  load_css ();

  if (self->portal)
    {
      /* Stay alive while we own the name; xdg-desktop-portal activates us
       * through the D-Bus service file. */
      g_application_hold (app);
      self->owner_id = g_bus_own_name (G_BUS_TYPE_SESSION, DORY_PORTAL_BUS_NAME,
                                       G_BUS_NAME_OWNER_FLAGS_NONE,
                                       on_bus_acquired, NULL, on_name_lost,
                                       self, NULL);
      return;
    }

  static const GActionEntry entries[] = {
    { .name = "new-window", .activate = new_window_activated },
    { .name = "quit", .activate = quit_activated },
  };
  g_action_map_add_action_entries (G_ACTION_MAP (app), entries, G_N_ELEMENTS (entries), app);

  static const char *const new_window_accels[] = { "<Control>n", NULL };
  static const char *const quit_accels[] = { "<Control>q", NULL };
  static const char *const close_accels[] = { "<Control>w", NULL };
  gtk_application_set_accels_for_action (GTK_APPLICATION (app), "app.new-window", new_window_accels);
  gtk_application_set_accels_for_action (GTK_APPLICATION (app), "app.quit", quit_accels);
  gtk_application_set_accels_for_action (GTK_APPLICATION (app), "window.close", close_accels);
}

static void
dory_app_shutdown (GApplication *app)
{
  DoryApp *self = DORY_APP (app);

  g_clear_handle_id (&self->owner_id, g_bus_unown_name);
  dory_settings_flush ();

  G_APPLICATION_CLASS (dory_app_parent_class)->shutdown (app);
}

static void
dory_app_activate (GApplication *app)
{
  if (DORY_APP (app)->portal)
    return;

  g_autoptr (GFile) home = g_file_new_for_path (g_get_home_dir ());
  gtk_window_present (GTK_WINDOW (dory_window_new (GTK_APPLICATION (app), home)));
}

static void
dory_app_open (GApplication *app, GFile **files, int n_files, const char *hint)
{
  if (DORY_APP (app)->portal)
    return;

  for (int i = 0; i < n_files; i++)
    gtk_window_present (GTK_WINDOW (dory_window_new (GTK_APPLICATION (app), files[i])));
}

static void
dory_app_class_init (DoryAppClass *klass)
{
  GApplicationClass *app_class = G_APPLICATION_CLASS (klass);

  app_class->startup = dory_app_startup;
  app_class->shutdown = dory_app_shutdown;
  app_class->activate = dory_app_activate;
  app_class->open = dory_app_open;
}

static void
dory_app_init (DoryApp *self)
{
}

DoryApp *
dory_app_new (gboolean portal_mode)
{
  GApplicationFlags flags = portal_mode ? G_APPLICATION_NON_UNIQUE : G_APPLICATION_HANDLES_OPEN;
  DoryApp *self = g_object_new (DORY_TYPE_APP,
                                "application-id", portal_mode ? DORY_APP_ID ".Portal" : DORY_APP_ID,
                                "flags", flags,
                                NULL);
  self->portal = portal_mode;
  return self;
}

gboolean
dory_app_is_portal (DoryApp *self)
{
  return self->portal;
}

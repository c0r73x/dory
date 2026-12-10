/* dory-app.c: the GtkApplication for the file manager and the portal. */
#include "config.h"
#include "dory-app.h"
#include "deps.h"
#include "desktop-settings.h"
#include "dory-window.h"
#include "picker.h"
#include "settings.h"

struct _DoryApp
{
  GtkApplication parent_instance;
  guint owner_id;           /* portal bus name, 0 when not serving */
  gboolean portal_launch;   /* this run was started by `--portal`: no window */
};

G_DEFINE_FINAL_TYPE (DoryApp, dory_app, GTK_TYPE_APPLICATION)

static const char app_css[] =
  "dory-browser .dory-cut { opacity: 0.5; }\n"
  "dory-browser .dory-dimmed { opacity: 0.45; }\n"
  "dory-browser gridview > child { padding: 6px; margin: 3px; border-radius: 6px; }\n"
  /* GTK marks the items under a rubberband :active while it is dragged
   * and selects them only on release; themes leave :active unstyled
   * there, so show them as selected already. */
  "dory-browser gridview > child:active,\n"
  "dory-browser columnview > listview > row:active {"
  " background-color: @theme_selected_bg_color; color: @theme_selected_fg_color; }\n"
  ".dory-statusbar { padding: 4px 8px; }\n"
  /* Badges: git state, git repository, mount point (see README). */
  ".dory-badge { padding: 0 4px; border-radius: 4px; font-weight: bold;"
  " color: #ffffff; background-color: #5e5c64; }\n"
  ".dory-badge.dory-git-untracked { background-color: #77767b; }\n"
  ".dory-badge.dory-git-added { background-color: #2e9a4c; }\n"
  ".dory-badge.dory-git-renamed { background-color: #3584e4; }\n"
  ".dory-badge.dory-git-modified { background-color: #c07000; }\n"
  ".dory-badge.dory-git-conflict { background-color: #e01b24; }\n"
  ".dory-badge.dory-badge-repo { background-color: #d2482a; }\n"
  ".dory-badge.dory-badge-tmpfs { background-color: #9141ac; }\n"
  /* The pane dividers stay draggable but draw nothing; a theme or
   * ~/.config/gtk-4.0/gtk.css can bring them back (see README). */
  "paned.dory-sidebar-paned > separator,\n"
  "paned.dory-preview-paned > separator { background: none; }\n"
  /* Some themes give GtkTreeView, used only by the path completion
   * popup, a light background; let the popover's colours through. */
  "popover.entry-completion treeview.view:not(:selected) {"
  " background-color: transparent; color: inherit; }\n"
  /* GTK's own theme spaces a menu item's shortcut from its label; many
   * GTK 3-era themes do not, and the two run together. */
  "popover.menu accelerator:dir(ltr) { margin-left: 16px; }\n"
  "popover.menu accelerator:dir(rtl) { margin-right: 16px; }\n"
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
  DoryApp *self = DORY_APP (user_data);

  /* Another process owns the name, or the bus went away.  File manager
   * windows stay; the process exits once the last one closes. */
  g_message ("Lost bus name %s", name);
  if (self->owner_id != 0)
    {
      g_clear_handle_id (&self->owner_id, g_bus_unown_name);
      g_application_release (G_APPLICATION (self));
    }
}

/* Serve the FileChooser portal from this process.  Holds the application
 * while the bus name is ours, so closing the last window keeps it running. */
static void
dory_app_start_portal (DoryApp *self)
{
  if (self->owner_id != 0)
    return;

  g_application_hold (G_APPLICATION (self));
  self->owner_id = g_bus_own_name (G_BUS_TYPE_SESSION, DORY_PORTAL_BUS_NAME,
                                   G_BUS_NAME_OWNER_FLAGS_NONE,
                                   on_bus_acquired, NULL, on_name_lost,
                                   self, NULL);
}

static void
portal_activated (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  dory_app_start_portal (DORY_APP (user_data));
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

/* Closes the file manager windows.  Open pickers stay, and a process that
 * serves the portal keeps running for the next request. */
static void
quit_activated (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  GtkApplication *app = GTK_APPLICATION (user_data);
  GList *windows = g_list_copy (gtk_application_get_windows (app));
  for (GList *l = windows; l != NULL; l = l->next)
    if (DORY_IS_WINDOW (l->data))
      gtk_window_close (l->data);
  g_list_free (windows);
}

static void
dory_app_startup (GApplication *app)
{
  G_APPLICATION_CLASS (dory_app_parent_class)->startup (app);

  /* Windows without an application (alert dialogs) take their Wayland
   * app id from the program name; match the desktop file so they get the
   * Dory icon.  Set here, after option parsing, so --help still says dory. */
  g_set_prgname (DORY_APP_ID);
  gtk_window_set_default_icon_name (DORY_APP_ID);

  dory_desktop_settings_init ();
  dory_settings_init ();
  load_css ();
  dory_deps_check (g_application_get_dbus_connection (app));

  static const GActionEntry entries[] = {
    { .name = "new-window", .activate = new_window_activated },
    { .name = "quit", .activate = quit_activated },
    { .name = "portal", .activate = portal_activated },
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
on_portal_owner_appeared (GDBusConnection *connection, const char *name,
                          const char *owner, gpointer user_data)
{
  g_main_loop_quit (user_data);
}

static gboolean
on_portal_owner_timeout (gpointer user_data)
{
  g_main_loop_quit (user_data);
  return G_SOURCE_REMOVE;
}

/* Blocks until DORY_PORTAL_BUS_NAME has an owner, at most 5 s. */
static gboolean
wait_for_portal_owner (GDBusConnection *connection)
{
  g_autoptr (GMainLoop) loop = g_main_loop_new (NULL, FALSE);
  guint watch = g_bus_watch_name_on_connection (connection, DORY_PORTAL_BUS_NAME,
                                                G_BUS_NAME_WATCHER_FLAGS_NONE,
                                                on_portal_owner_appeared, NULL,
                                                loop, NULL);
  guint timeout = g_timeout_add_seconds (5, on_portal_owner_timeout, loop);
  g_main_loop_run (loop);

  gboolean owned = g_main_context_find_source_by_id (NULL, timeout) != NULL;
  if (owned)
    g_source_remove (timeout);
  else
    g_printerr ("dory: the running instance did not take the portal name\n");
  g_bus_unwatch_name (watch);
  return owned;
}

/* `dory --portal`, run by D-Bus activation.  The first process becomes
 * the primary instance and serves the portal itself; when a file manager
 * already runs, it is asked to serve it and this process exits.  The
 * portal ignores --new-instance and the single-instance setting. */
static int
dory_app_handle_local_options (GApplication *app, GVariantDict *options)
{
  DoryApp *self = DORY_APP (app);
  g_autoptr (GError) error = NULL;

  if (g_variant_dict_contains (options, "version"))
    {
      g_print ("dory %s\n", DORY_VERSION);
      return 0;
    }

  if (!g_variant_dict_contains (options, "portal"))
    {
      /* A separate process: it has no bus name, so it never serves the
       * portal and later `dory` runs don't open their windows in it. */
      if (g_variant_dict_contains (options, "new-instance")
          || !dory_settings_get_bool (DORY_SETTING_SINGLE_INSTANCE))
        g_application_set_flags (app, g_application_get_flags (app) | G_APPLICATION_NON_UNIQUE);
      return -1;
    }

  if (!g_application_register (app, NULL, &error))
    {
      g_printerr ("dory: %s\n", error->message);
      return 1;
    }

  if (g_application_get_is_remote (app))
    {
      g_action_group_activate_action (G_ACTION_GROUP (app), "portal", NULL);
      /* When D-Bus started us, activation only succeeds if the name has an
       * owner before we exit, so wait for the running instance to take it. */
      GDBusConnection *connection = g_application_get_dbus_connection (app);
      if (connection == NULL)
        return 1;
      return wait_for_portal_owner (connection) ? 0 : 1;
    }

  self->portal_launch = TRUE;
  dory_app_start_portal (self);
  return -1;
}

static void
dory_app_activate (GApplication *app)
{
  DoryApp *self = DORY_APP (app);

  /* The activation that follows `--portal` opens nothing. */
  if (self->portal_launch)
    {
      self->portal_launch = FALSE;
      return;
    }

  g_autoptr (GFile) home = g_file_new_for_path (g_get_home_dir ());
  gtk_window_present (GTK_WINDOW (dory_window_new (GTK_APPLICATION (app), home)));
}

static void
dory_app_open (GApplication *app, GFile **files, int n_files, const char *hint)
{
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
  app_class->handle_local_options = dory_app_handle_local_options;
}

static void
dory_app_init (DoryApp *self)
{
  static const GOptionEntry options[] = {
    { "portal", 0, 0, G_OPTION_ARG_NONE, NULL,
      "Serve the FileChooser portal (started by D-Bus)", NULL },
    { "new-instance", 0, 0, G_OPTION_ARG_NONE, NULL,
      "Run a separate process instead of opening the window in the running one", NULL },
    { "version", 0, 0, G_OPTION_ARG_NONE, NULL, "Show the version", NULL },
    { NULL }
  };
  g_application_add_main_option_entries (G_APPLICATION (self), options);
  g_application_set_option_context_parameter_string (G_APPLICATION (self), "[DIR|FILE…]");
}

DoryApp *
dory_app_new (void)
{
  return g_object_new (DORY_TYPE_APP,
                       "application-id", DORY_APP_ID,
                       "flags", G_APPLICATION_HANDLES_OPEN,
                       NULL);
}

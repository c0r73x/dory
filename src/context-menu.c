/* context-menu.c: the right-click menu, "Open With", the rename and new
 * folder prompts, and custom actions.  See context-menu.h. */
#include "config.h"

#include "context-menu.h"

#include <gio/gdesktopappinfo.h>
#include <string.h>

#include "dory-frame.h"
#include "gtk-util.h"
#include "sidebar.h"
#include "util.h"

/* Recommended apps shown in "Open With" besides the default one. */
#define MAX_RECOMMENDED_APPS 6

/* Object data key holding a custom action's id (the .desktop basename). */
#define ACTION_ID_KEY "dory-action-id"

/* ------------------------------------------------------------------ */
/* Content types                                                        */
/* ------------------------------------------------------------------ */

static const char *
info_content_type (GFileInfo *info)
{
  const char *type = NULL;

  if (dory_info_is_dir (info))
    return "inode/directory";
  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE))
    type = g_file_info_get_content_type (info);
  if (type == NULL)
    type = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE);
  return type != NULL ? type : "application/octet-stream";
}

/* Content type of @file, queried synchronously (local files are cheap:
 * the name decides unless it is ambiguous).  Free with g_free(). */
static char *
file_content_type (GFile *file)
{
  g_autoptr (GFileInfo) info = g_file_query_info (file,
                                                  G_FILE_ATTRIBUTE_STANDARD_TYPE ","
                                                  G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE ","
                                                  G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE,
                                                  G_FILE_QUERY_INFO_NONE, NULL, NULL);

  if (info == NULL)
    return g_strdup ("application/octet-stream");
  return g_strdup (info_content_type (info));
}

static char *
file_display_name (GFile *file)
{
  g_autofree char *basename = g_file_get_basename (file);

  if (basename == NULL)
    return g_file_get_uri (file);
  return g_filename_display_name (basename);
}

/* ------------------------------------------------------------------ */
/* Launching                                                            */
/* ------------------------------------------------------------------ */

typedef struct
{
  GtkWindow *parent;  /* owned, may be NULL */
  char *what;         /* "“photo.jpg”" or "3 files" */
} LaunchData;

static void
launch_data_free (LaunchData *data)
{
  g_clear_object (&data->parent);
  g_free (data->what);
  g_free (data);
}

/* @parent for an error dialog, or NULL when it went away meanwhile. */
static GtkWindow *
usable_parent (GtkWindow *parent)
{
  if (parent != NULL && gtk_widget_get_visible (GTK_WIDGET (parent)))
    return parent;
  return NULL;
}

static GAppLaunchContext *
launch_context_new (GtkWindow *parent)
{
  GdkDisplay *display = parent != NULL ? gtk_widget_get_display (GTK_WIDGET (parent))
                                       : gdk_display_get_default ();

  return G_APP_LAUNCH_CONTEXT (gdk_display_get_app_launch_context (display));
}

static char *
describe_files (GList *files)
{
  guint n = g_list_length (files);

  if (n == 1)
    {
      g_autofree char *name = file_display_name (files->data);
      return g_strdup_printf ("“%s”", name);
    }
  return g_strdup_printf (g_dngettext (NULL, "%u file", "%u files", n), n);
}

static void
launch_done_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  LaunchData *data = user_data;
  g_autoptr (GError) error = NULL;

  if (!g_app_info_launch_uris_finish (G_APP_INFO (source), result, &error))
    {
      g_autofree char *primary = g_strdup_printf ("Could not open %s with %s", data->what,
                                                  g_app_info_get_name (G_APP_INFO (source)));
      dory_show_error (usable_parent (data->parent), primary, error);
    }
  launch_data_free (data);
}

/* Launch @app on @files.  GIO turns the URIs into paths for apps that only
 * take files (%f/%F) and never runs a shell. */
static void
launch_app (GtkWindow *parent, GAppInfo *app, GList *files)
{
  g_autoptr (GAppLaunchContext) context = launch_context_new (parent);
  GList *uris = NULL;
  LaunchData *data = g_new0 (LaunchData, 1);

  for (GList *l = files; l != NULL; l = l->next)
    uris = g_list_prepend (uris, g_file_get_uri (l->data));
  uris = g_list_reverse (uris);

  data->parent = parent != NULL ? g_object_ref (parent) : NULL;
  data->what = describe_files (files);
  g_app_info_launch_uris_async (app, uris, context, NULL, launch_done_cb, data);
  g_list_free_full (uris, g_free);
}

typedef struct
{
  GAppInfo *app;
  GList *files;  /* GFile*, owned */
} LaunchGroup;

static void
launch_group_free (LaunchGroup *group)
{
  g_object_unref (group->app);
  dory_file_list_free (group->files);
  g_free (group);
}

typedef struct
{
  GtkWindow *parent;   /* weak */
  GList *files;        /* GFile*, owned */
  GPtrArray *types;    /* char*, one per file */
} OpenData;

static void
open_data_free (gpointer data)
{
  OpenData *od = data;

  g_clear_weak_pointer (&od->parent);
  dory_file_list_free (od->files);
  g_clear_pointer (&od->types, g_ptr_array_unref);
  g_free (od);
}

/* Worker thread: content types can need a read (ambiguous names, slow
 * FUSE mounts); keep that off the main loop. */
static void
open_types_thread (GTask *task, gpointer source_object, gpointer task_data,
                   GCancellable *cancellable)
{
  OpenData *od = task_data;

  for (GList *l = od->files; l != NULL; l = l->next)
    g_ptr_array_add (od->types, file_content_type (l->data));
  g_task_return_boolean (task, TRUE);
}

static void
open_types_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
  OpenData *od = g_task_get_task_data (G_TASK (result));
  GtkWindow *parent = od->parent;
  GList *groups = NULL;
  GList *no_app = NULL;
  GPtrArray *no_app_types = g_ptr_array_new ();
  guint i = 0;

  for (GList *l = od->files; l != NULL; l = l->next, i++)
    {
      GFile *file = l->data;
      const char *type = od->types->pdata[i];
      g_autoptr (GAppInfo) app = g_app_info_get_default_for_type (type, !g_file_is_native (file));
      LaunchGroup *group = NULL;

      if (app == NULL)
        {
          no_app = g_list_prepend (no_app, file);
          gboolean seen = FALSE;
          for (guint j = 0; j < no_app_types->len; j++)
            seen = seen || g_content_type_equals (no_app_types->pdata[j], type);
          if (!seen)
            g_ptr_array_add (no_app_types, (gpointer) type);
          continue;
        }

      for (GList *g = groups; g != NULL; g = g->next)
        if (g_app_info_equal (((LaunchGroup *) g->data)->app, app))
          {
            group = g->data;
            break;
          }
      if (group == NULL)
        {
          group = g_new0 (LaunchGroup, 1);
          group->app = g_steal_pointer (&app);
          groups = g_list_append (groups, group);
        }
      group->files = g_list_append (group->files, g_object_ref (file));
    }

  for (GList *g = groups; g != NULL; g = g->next)
    {
      LaunchGroup *group = g->data;
      launch_app (parent, group->app, group->files);
    }
  g_list_free_full (groups, (GDestroyNotify) launch_group_free);

  if (no_app != NULL)
    {
      no_app = g_list_reverse (no_app);
      g_autofree char *what = describe_files (no_app);
      g_autofree char *primary = g_strdup_printf ("Could not open %s", what);
      g_autoptr (GString) descriptions = g_string_new (NULL);
      for (guint j = 0; j < no_app_types->len; j++)
        {
          g_autofree char *d = g_content_type_get_description (no_app_types->pdata[j]);
          if (j > 0)
            g_string_append (descriptions, j + 1 == no_app_types->len ? " or " : ", ");
          g_string_append_printf (descriptions, "“%s”", d);
        }
      g_autoptr (GError) error = g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                              "No application is set to open %s files.",
                                              descriptions->str);
      dory_show_error (parent, primary, error);
      g_list_free (no_app);
    }
  g_ptr_array_unref (no_app_types);
}

void
dory_open_files (GtkWindow *parent, GList *files)
{
  if (files == NULL)
    return;

  OpenData *od = g_new0 (OpenData, 1);
  g_set_weak_pointer (&od->parent, parent);
  od->files = dory_file_list_copy (files);
  od->types = g_ptr_array_new_with_free_func (g_free);

  g_autoptr (GTask) task = g_task_new (NULL, NULL, open_types_done, NULL);
  g_task_set_source_tag (task, dory_open_files);
  g_task_set_task_data (task, od, open_data_free);
  g_task_run_in_thread (task, open_types_thread);
}

void
dory_open_with_app (GtkWindow *parent, GList *files, const char *desktop_id)
{
  g_return_if_fail (desktop_id != NULL);

  if (files == NULL)
    return;

  g_autoptr (GDesktopAppInfo) app = g_desktop_app_info_new (desktop_id);
  if (app == NULL)
    {
      g_autoptr (GError) error = g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                                              "The application “%s” is not installed.",
                                              desktop_id);
      dory_show_error (parent, "Could not open the files", error);
      return;
    }
  launch_app (parent, G_APP_INFO (app), files);
}

/* ------------------------------------------------------------------ */
/* "Open With" dialog                                                   */
/* ------------------------------------------------------------------ */

/* GTK's app chooser lists every desktop entry in its "all" view, hidden
 * ones too: Krita alone installs some twenty NoDisplay entries, one per
 * format.  This list shows the apps for the file's type first (hidden
 * ones included: they are what claims the type), then the visible apps,
 * with entries that run the same command listed once.  A custom command
 * covers programs that have no desktop entry. */

typedef struct
{
  GtkWindow *window;
  GList *files;              /* GFile*, owned */
  char *content_type;        /* of the first file; NULL if unknown */
  GtkWidget *search;
  GtkWidget *list;           /* GtkListBox of app rows */
  GtkWidget *command;        /* custom command entry */
  GtkWidget *check;          /* "Set as default" */
  GtkWidget *open_button;
  char *filter;              /* casefolded search text */
  int n_recommended;         /* rows before the "all apps" header */
} OpenWith;

#define OPEN_WITH_KEY "dory-open-with"
#define ROW_APP_KEY "dory-app"
#define ROW_TEXT_KEY "dory-search-text"

static void
open_with_free (OpenWith *ow)
{
  dory_file_list_free (ow->files);
  g_free (ow->content_type);
  g_free (ow->filter);
  g_free (ow);
}

/* Entries running the same program with the same arguments are one app
 * (Krita's per-format entries); field codes do not tell them apart. */
static char *
app_dedup_key (GAppInfo *app)
{
  const char *cmd = g_app_info_get_commandline (app);

  if (cmd == NULL)
    return g_strdup (g_app_info_get_id (app));
  GString *key = g_string_new (NULL);
  for (const char *p = cmd; *p != '\0'; p++)
    {
      if (p[0] == '%' && p[1] != '\0')
        {
          p++;
          continue;
        }
      g_string_append_c (key, *p);
    }
  g_strstrip (key->str);
  return g_string_free (key, FALSE);
}

static GtkWidget *
app_row_new (GAppInfo *app)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  GIcon *icon = g_app_info_get_icon (app);
  GtkWidget *image = icon ? gtk_image_new_from_gicon (icon)
                          : gtk_image_new_from_icon_name ("application-x-executable");
  GtkWidget *label = gtk_label_new (g_app_info_get_name (app));
  GtkWidget *row = gtk_list_box_row_new ();

  gtk_image_set_pixel_size (GTK_IMAGE (image), 24);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
  gtk_widget_set_hexpand (label, TRUE);
  gtk_box_append (GTK_BOX (box), image);
  gtk_box_append (GTK_BOX (box), label);
  gtk_widget_set_margin_start (box, 6);
  gtk_widget_set_margin_end (box, 6);
  gtk_widget_set_margin_top (box, 4);
  gtk_widget_set_margin_bottom (box, 4);
  gtk_list_box_row_set_child (GTK_LIST_BOX_ROW (row), box);

  const char *exe = g_app_info_get_executable (app);
  g_autofree char *text = g_strjoin (" ", g_app_info_get_name (app),
                                     g_app_info_get_id (app) ? g_app_info_get_id (app) : "",
                                     exe ? exe : "", NULL);
  g_object_set_data_full (G_OBJECT (row), ROW_TEXT_KEY, g_utf8_casefold (text, -1), g_free);
  g_object_set_data_full (G_OBJECT (row), ROW_APP_KEY, g_object_ref (app), g_object_unref);
  if (exe != NULL)
    gtk_widget_set_tooltip_text (row, g_app_info_get_commandline (app));
  return row;
}

/* Appends the apps not listed yet; returns how many. */
static int
add_apps (OpenWith *ow, GHashTable *seen, GList *apps, gboolean visible_only)
{
  int n = 0;

  for (GList *l = apps; l != NULL; l = l->next)
    {
      GAppInfo *app = l->data;
      if (visible_only && !g_app_info_should_show (app))
        continue;
      char *key = app_dedup_key (app);
      if (key == NULL || !g_hash_table_add (seen, key))
        continue;
      gtk_list_box_append (GTK_LIST_BOX (ow->list), app_row_new (app));
      n++;
    }
  return n;
}

static int
compare_app_names (gconstpointer a, gconstpointer b)
{
  return g_utf8_collate (g_app_info_get_name ((GAppInfo *) a), g_app_info_get_name ((GAppInfo *) b));
}

static void
open_with_header (GtkListBoxRow *row, GtkListBoxRow *before, gpointer user_data)
{
  OpenWith *ow = user_data;
  int index = gtk_list_box_row_get_index (row);
  const char *title = NULL;

  if (index == 0 && ow->n_recommended > 0)
    title = "Recommended";
  else if (index == ow->n_recommended)
    title = "All Applications";
  if (title == NULL)
    {
      gtk_list_box_row_set_header (row, NULL);
      return;
    }
  GtkWidget *label = gtk_label_new (title);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_widget_add_css_class (label, "heading");
  gtk_widget_set_margin_start (label, 6);
  gtk_widget_set_margin_top (label, index == 0 ? 4 : 12);
  gtk_widget_set_margin_bottom (label, 4);
  gtk_list_box_row_set_header (row, label);
}

static gboolean
open_with_filter (GtkListBoxRow *row, gpointer user_data)
{
  OpenWith *ow = user_data;
  const char *text = g_object_get_data (G_OBJECT (row), ROW_TEXT_KEY);

  return ow->filter == NULL || (text != NULL && strstr (text, ow->filter) != NULL);
}

static GAppInfo *
open_with_selected_app (OpenWith *ow)
{
  GtkListBoxRow *row = gtk_list_box_get_selected_row (GTK_LIST_BOX (ow->list));

  return row && gtk_widget_get_child_visible (GTK_WIDGET (row))
           ? g_object_get_data (G_OBJECT (row), ROW_APP_KEY) : NULL;
}

static void
open_with_update (OpenWith *ow)
{
  const char *command = gtk_editable_get_text (GTK_EDITABLE (ow->command));
  gboolean custom = command[0] != '\0';

  gtk_widget_set_sensitive (ow->list, !custom);
  gtk_widget_set_sensitive (ow->search, !custom);
  gtk_widget_set_sensitive (ow->open_button, custom || open_with_selected_app (ow) != NULL);
}

static void
open_with_open (OpenWith *ow)
{
  const char *command = gtk_editable_get_text (GTK_EDITABLE (ow->command));
  g_autoptr (GAppInfo) app = NULL;
  g_autoptr (GError) error = NULL;
  GtkWindow *parent = gtk_window_get_transient_for (ow->window);

  if (command[0] != '\0')
    {
      /* GIO splits the command like a shell would, but runs no shell, and
       * adds the files at the end. */
      g_auto (GStrv) argv = NULL;
      if (!g_shell_parse_argv (command, NULL, &argv, &error))
        {
          dory_show_error (ow->window, "Could not run the command", error);
          return;
        }
      g_autofree char *name = g_path_get_basename (argv[0]);
      app = g_app_info_create_from_commandline (command, name, G_APP_INFO_CREATE_NONE, &error);
    }
  else if (open_with_selected_app (ow) != NULL)
    app = g_object_ref (open_with_selected_app (ow));
  if (app == NULL)
    {
      if (error != NULL)
        dory_show_error (ow->window, "Could not run the command", error);
      return;
    }

  /* Remember the choice, as other file managers do: the default if asked,
   * else "last used", which lists it under Open With from now on. */
  if (ow->content_type != NULL)
    {
      g_autoptr (GError) assoc_error = NULL;
      gboolean as_default = gtk_check_button_get_active (GTK_CHECK_BUTTON (ow->check));
      gboolean ok = as_default
                      ? g_app_info_set_as_default_for_type (app, ow->content_type, &assoc_error)
                      : g_app_info_set_as_last_used_for_type (app, ow->content_type, &assoc_error);
      if (!ok && as_default)
        dory_show_error (parent, "Could not set the default application", assoc_error);
      else if (!ok)
        g_debug ("Could not remember the application: %s", assoc_error->message);
    }

  GList *files = g_steal_pointer (&ow->files);
  g_object_ref (parent);
  gtk_window_destroy (ow->window);   /* frees ow */
  launch_app (parent, app, files);
  dory_file_list_free (files);
  g_object_unref (parent);
}

static void on_open_with_row_activated (GtkListBox *box, GtkListBoxRow *row, gpointer user_data) { open_with_open (user_data); }
static void on_open_with_open_clicked (GtkButton *button, gpointer user_data) { open_with_open (user_data); }
static void on_open_with_cancel_clicked (GtkButton *button, gpointer user_data) { gtk_window_destroy (((OpenWith *) user_data)->window); }
static void on_open_with_selected (GtkListBox *box, GtkListBoxRow *row, gpointer user_data) { open_with_update (user_data); }
static void on_open_with_command_changed (GtkEditable *editable, gpointer user_data) { open_with_update (user_data); }
static void on_open_with_command_activate (GtkEntry *entry, gpointer user_data) { open_with_open (user_data); }

static void
on_open_with_search_changed (GtkSearchEntry *entry, gpointer user_data)
{
  OpenWith *ow = user_data;
  const char *text = gtk_editable_get_text (GTK_EDITABLE (entry));

  g_clear_pointer (&ow->filter, g_free);
  if (text[0] != '\0')
    ow->filter = g_utf8_casefold (text, -1);
  gtk_list_box_invalidate_filter (GTK_LIST_BOX (ow->list));

  /* Keep a visible row selected so Enter opens something. */
  GtkListBoxRow *selected = gtk_list_box_get_selected_row (GTK_LIST_BOX (ow->list));
  if (selected == NULL || !open_with_filter (selected, ow))
    {
      GtkListBoxRow *first = NULL;
      for (int i = 0; (first = gtk_list_box_get_row_at_index (GTK_LIST_BOX (ow->list), i)); i++)
        if (open_with_filter (first, ow))
          break;
      gtk_list_box_select_row (GTK_LIST_BOX (ow->list), first);
    }
  open_with_update (ow);
}

static void
on_open_with_search_activate (GtkSearchEntry *entry, gpointer user_data)
{
  OpenWith *ow = user_data;

  if (open_with_selected_app (ow) != NULL)
    open_with_open (ow);
}

static void
open_with_present (GtkWindow *parent, GList *files, const char *content_type)
{
  OpenWith *ow = g_new0 (OpenWith, 1);
  GtkWidget *window = gtk_window_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  GtkWidget *scroll = gtk_scrolled_window_new ();
  GtkWidget *buttons = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  GtkWidget *cancel = gtk_button_new_with_mnemonic ("_Cancel");
  GtkEventController *shortcuts = gtk_shortcut_controller_new ();
  g_autoptr (GHashTable) seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

  ow->window = GTK_WINDOW (window);
  ow->files = files;
  ow->content_type = g_strdup (content_type);

  gtk_window_set_title (ow->window, "Open With");
  gtk_window_set_modal (ow->window, TRUE);
  gtk_window_set_transient_for (ow->window, parent);
  gtk_window_set_destroy_with_parent (ow->window, TRUE);
  gtk_window_set_default_size (ow->window, 420, 560);

  gtk_widget_set_margin_start (box, 12);
  gtk_widget_set_margin_end (box, 12);
  gtk_widget_set_margin_top (box, 12);
  gtk_widget_set_margin_bottom (box, 12);

  ow->search = gtk_search_entry_new ();
  gtk_search_entry_set_placeholder_text (GTK_SEARCH_ENTRY (ow->search), "Search applications");
  gtk_box_append (GTK_BOX (box), ow->search);

  ow->list = gtk_list_box_new ();
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (ow->list), GTK_SELECTION_BROWSE);
  gtk_list_box_set_activate_on_single_click (GTK_LIST_BOX (ow->list), FALSE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), ow->list);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_has_frame (GTK_SCROLLED_WINDOW (scroll), TRUE);
  gtk_widget_set_vexpand (scroll, TRUE);
  gtk_box_append (GTK_BOX (box), scroll);

  /* Apps for the type: default, then recommended, then fallback ones (for
   * a parent type), hidden ones included. */
  if (content_type != NULL)
    {
      GList *recommended = NULL;
      GAppInfo *def = g_app_info_get_default_for_type (content_type, FALSE);
      if (def != NULL)
        recommended = g_list_append (recommended, def);
      recommended = g_list_concat (recommended, g_app_info_get_recommended_for_type (content_type));
      recommended = g_list_concat (recommended, g_app_info_get_fallback_for_type (content_type));
      ow->n_recommended = add_apps (ow, seen, recommended, FALSE);
      g_list_free_full (recommended, g_object_unref);
    }
  GList *all = g_list_sort (g_app_info_get_all (), compare_app_names);
  add_apps (ow, seen, all, TRUE);
  g_list_free_full (all, g_object_unref);

  gtk_list_box_set_header_func (GTK_LIST_BOX (ow->list), open_with_header, ow, NULL);
  gtk_list_box_set_filter_func (GTK_LIST_BOX (ow->list), open_with_filter, ow, NULL);
  gtk_list_box_select_row (GTK_LIST_BOX (ow->list),
                           gtk_list_box_get_row_at_index (GTK_LIST_BOX (ow->list), 0));

  ow->command = gtk_entry_new ();
  gtk_entry_set_placeholder_text (GTK_ENTRY (ow->command), "Or a custom command, without the file name");
  gtk_widget_set_tooltip_text (ow->command,
                               "The files are added at the end. No shell is used: "
                               "pipes and redirections do not work.");
  gtk_box_append (GTK_BOX (box), ow->command);

  g_autofree char *description = content_type ? g_content_type_get_description (content_type) : NULL;
  g_autofree char *check_label = g_strdup_printf ("Always use for “%s” files",
                                                  description ? description : "these");
  ow->check = gtk_check_button_new_with_label (check_label);
  gtk_widget_set_sensitive (ow->check, content_type != NULL);
  gtk_box_append (GTK_BOX (box), ow->check);

  ow->open_button = gtk_button_new_with_mnemonic ("_Open");
  gtk_widget_add_css_class (ow->open_button, "suggested-action");
  gtk_widget_set_halign (buttons, GTK_ALIGN_END);
  gtk_widget_set_margin_top (buttons, 6);
  gtk_box_append (GTK_BOX (buttons), cancel);
  gtk_box_append (GTK_BOX (buttons), ow->open_button);
  gtk_box_append (GTK_BOX (box), buttons);

  gtk_window_set_child (ow->window, box);
  gtk_window_set_focus (ow->window, ow->search);

  gtk_shortcut_controller_add_shortcut (GTK_SHORTCUT_CONTROLLER (shortcuts),
                                        gtk_shortcut_new (gtk_keyval_trigger_new (GDK_KEY_Escape, 0),
                                                          gtk_named_action_new ("window.close")));
  gtk_widget_add_controller (window, shortcuts);
  gtk_search_entry_set_key_capture_widget (GTK_SEARCH_ENTRY (ow->search), ow->list);

  g_object_set_data_full (G_OBJECT (window), OPEN_WITH_KEY, ow, (GDestroyNotify) open_with_free);
  g_signal_connect (ow->search, "search-changed", G_CALLBACK (on_open_with_search_changed), ow);
  g_signal_connect (ow->search, "activate", G_CALLBACK (on_open_with_search_activate), ow);
  g_signal_connect (ow->list, "row-activated", G_CALLBACK (on_open_with_row_activated), ow);
  g_signal_connect (ow->list, "row-selected", G_CALLBACK (on_open_with_selected), ow);
  g_signal_connect (ow->command, "changed", G_CALLBACK (on_open_with_command_changed), ow);
  g_signal_connect (ow->command, "activate", G_CALLBACK (on_open_with_command_activate), ow);
  g_signal_connect (ow->open_button, "clicked", G_CALLBACK (on_open_with_open_clicked), ow);
  g_signal_connect (cancel, "clicked", G_CALLBACK (on_open_with_cancel_clicked), ow);

  open_with_update (ow);
  gtk_window_present (ow->window);
}

typedef struct
{
  GtkWindow *parent;   /* weak: cleared if the window goes first */
  GList *files;
} OpenWithQuery;

static void
on_open_with_type (GObject *source, GAsyncResult *result, gpointer user_data)
{
  OpenWithQuery *q = user_data;
  g_autoptr (GFileInfo) info = g_file_query_info_finish (G_FILE (source), result, NULL);
  const char *type = NULL;

  if (info != NULL)
    type = g_file_info_get_content_type (info);
  if (q->parent != NULL)
    {
      g_object_remove_weak_pointer (G_OBJECT (q->parent), (gpointer *) &q->parent);
      open_with_present (q->parent, g_steal_pointer (&q->files), type);
    }
  dory_file_list_free (q->files);
  g_free (q);
}

void
dory_open_with_dialog (GtkWindow *parent, GList *files)
{
  if (files == NULL)
    return;

  /* The type comes from the file, off the main thread. */
  OpenWithQuery *q = g_new0 (OpenWithQuery, 1);
  q->parent = parent;
  if (parent != NULL)
    g_object_add_weak_pointer (G_OBJECT (parent), (gpointer *) &q->parent);
  q->files = dory_file_list_copy (files);
  g_file_query_info_async (files->data, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE,
                           G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, NULL,
                           on_open_with_type, q);
}

/* ------------------------------------------------------------------ */
/* Rename / new folder prompt                                           */
/* ------------------------------------------------------------------ */

typedef enum
{
  NAME_DIALOG_RENAME,
  NAME_DIALOG_NEW_FOLDER,
} NameDialogMode;

#define NAME_DIALOG_KEY "dory-name-dialog"

typedef struct
{
  NameDialogMode mode;
  GtkWindow *window;     /* unowned; the data lives on it */
  GtkWidget *entry;
  GtkWidget *error_label;
  GtkWidget *apply_button;

  GFile *file;           /* rename: the file; new folder: the parent folder */
  GFile *pending;        /* new folder: the folder being created */
  char *original;        /* rename: the current name */
  int select_end;        /* characters to select, -1 for all */
  gboolean selected;     /* initial selection done */
  gboolean busy;         /* an operation is running */
  gboolean finished;     /* done() was called */
  gboolean closed;       /* window closed while busy; result still due */
  GCancellable *cancellable;

  DoryFileFunc done;
  gpointer user_data;
} NameDialog;

static void
name_dialog_free (NameDialog *self)
{
  g_clear_object (&self->file);
  g_clear_object (&self->pending);
  g_clear_object (&self->cancellable);
  g_free (self->original);
  g_free (self);
}

static NameDialog *
name_dialog_get (GtkWindow *window)
{
  return g_object_get_data (G_OBJECT (window), NAME_DIALOG_KEY);
}

/* Call done() exactly once. */
static void
name_dialog_finish (NameDialog *self, GFile *result)
{
  if (self->finished)
    return;
  self->finished = TRUE;
  if (self->done != NULL)
    self->done (result, self->user_data);
}

static void
name_dialog_show_error (NameDialog *self, const char *message)
{
  gtk_label_set_text (GTK_LABEL (self->error_label), message);
  gtk_widget_set_visible (self->error_label, TRUE);
}

static void
name_dialog_update (NameDialog *self)
{
  const char *text = gtk_editable_get_text (GTK_EDITABLE (self->entry));
  gboolean ok = text[0] != '\0' && !self->busy;

  if (self->mode == NAME_DIALOG_RENAME && g_strcmp0 (text, self->original) == 0)
    ok = FALSE;
  gtk_widget_set_sensitive (self->apply_button, ok);
}

static void
on_name_changed (GtkEditable *editable, gpointer user_data)
{
  NameDialog *self = user_data;

  gtk_widget_set_visible (self->error_label, FALSE);
  name_dialog_update (self);
}

static void
name_dialog_set_busy (NameDialog *self, gboolean busy)
{
  self->busy = busy;
  gtk_editable_set_editable (GTK_EDITABLE (self->entry), !busy);
  name_dialog_update (self);
}

static char *
io_error_message (const GError *error, const char *name)
{
  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_EXISTS))
    return g_strdup_printf ("A file or folder named “%s” already exists.", name);
  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED))
    return g_strdup ("You do not have permission to do this here.");
  return g_strdup (error->message);
}

/* The dialog when it still waits for the result of its operation.  NULL
 * when there is nothing left to show: the operation was cancelled, or the
 * window was closed while it ran (then done() gets @created, the real
 * outcome). */
static NameDialog *
name_dialog_from_result (GtkWindow *window, GFile *created, const GError *error)
{
  NameDialog *self = name_dialog_get (window);

  if (self == NULL || self->finished
      || g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return NULL;
  if (self->closed)
    {
      name_dialog_finish (self, created);
      return NULL;
    }
  name_dialog_set_busy (self, FALSE);
  return self;
}

static void
rename_done_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  GtkWindow *window = user_data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GFile) renamed = g_file_set_display_name_finish (G_FILE (source), result, &error);
  NameDialog *self = name_dialog_from_result (window, renamed, error);

  if (self != NULL)
    {
      if (renamed != NULL)
        {
          name_dialog_finish (self, renamed);
          gtk_window_destroy (window);
        }
      else
        {
          const char *text = gtk_editable_get_text (GTK_EDITABLE (self->entry));
          g_autofree char *message = io_error_message (error, text);
          name_dialog_show_error (self, message);
          gtk_widget_grab_focus (self->entry);
        }
    }
  g_object_unref (window);
}

static void
make_directory_done_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  GtkWindow *window = user_data;
  g_autoptr (GError) error = NULL;
  gboolean ok = g_file_make_directory_finish (G_FILE (source), result, &error);
  NameDialog *self = name_dialog_from_result (window, ok ? G_FILE (source) : NULL, error);

  if (self != NULL)
    {
      if (ok)
        {
          name_dialog_finish (self, G_FILE (source));
          gtk_window_destroy (window);
        }
      else
        {
          const char *text = gtk_editable_get_text (GTK_EDITABLE (self->entry));
          g_autofree char *message = io_error_message (error, text);
          name_dialog_show_error (self, message);
          gtk_widget_grab_focus (self->entry);
        }
    }
  g_object_unref (window);
}

/* NULL when @name can be used as a file name, else the reason. */
static const char *
invalid_name_reason (const char *name)
{
  if (name[0] == '\0')
    return "The name cannot be empty.";
  if (strchr (name, '/') != NULL)
    return "File names cannot contain “/”.";
  if (g_str_equal (name, ".") || g_str_equal (name, ".."))
    return "“.” and “..” are not valid file names.";
  return NULL;
}

static void
name_dialog_apply (NameDialog *self)
{
  const char *name = gtk_editable_get_text (GTK_EDITABLE (self->entry));
  const char *reason;

  if (self->busy || !gtk_widget_get_sensitive (self->apply_button))
    return;

  reason = invalid_name_reason (name);
  if (reason != NULL)
    {
      name_dialog_show_error (self, reason);
      return;
    }

  if (self->mode == NAME_DIALOG_RENAME)
    {
      name_dialog_set_busy (self, TRUE);
      g_file_set_display_name_async (self->file, name, G_PRIORITY_DEFAULT, self->cancellable,
                                     rename_done_cb, g_object_ref (self->window));
    }
  else
    {
      g_autoptr (GError) error = NULL;
      GFile *child = g_file_get_child_for_display_name (self->file, name, &error);

      if (child == NULL)
        {
          name_dialog_show_error (self, error->message);
          return;
        }
      g_clear_object (&self->pending);
      self->pending = child;
      name_dialog_set_busy (self, TRUE);
      g_file_make_directory_async (child, G_PRIORITY_DEFAULT, self->cancellable,
                                   make_directory_done_cb, g_object_ref (self->window));
    }
}

static void
on_name_activate (GtkEntry *entry, gpointer user_data)
{
  name_dialog_apply (user_data);
}

static void
on_apply_clicked (GtkButton *button, gpointer user_data)
{
  name_dialog_apply (user_data);
}

static void
on_cancel_clicked (GtkButton *button, gpointer user_data)
{
  NameDialog *self = user_data;

  gtk_window_destroy (self->window);
}

static void
on_name_dialog_destroy (GtkWidget *window, gpointer user_data)
{
  NameDialog *self = user_data;

  /* A rename or mkdir may already have happened; let its callback report
   * the outcome instead of claiming nothing changed. */
  if (self->busy)
    {
      self->closed = TRUE;
      return;
    }
  g_cancellable_cancel (self->cancellable);
  name_dialog_finish (self, NULL);
}

static gboolean
select_name_idle (gpointer user_data)
{
  GtkWindow *window = user_data;
  NameDialog *self = name_dialog_get (window);

  if (self != NULL && !self->finished)
    gtk_editable_select_region (GTK_EDITABLE (self->entry), 0, self->select_end);
  return G_SOURCE_REMOVE;
}

/* GtkText selects everything when it gains focus; replace that with our
 * selection afterwards, the first time only. */
static void
on_text_focus (GObject *text, GParamSpec *pspec, gpointer user_data)
{
  NameDialog *self = user_data;

  if (self->selected || !gtk_widget_has_focus (GTK_WIDGET (text)))
    return;
  self->selected = TRUE;
  g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, select_name_idle,
                   g_object_ref (self->window), g_object_unref);
}

/* Characters to preselect: the name without its extension ("photo" of
 * "photo.jpg", "backup" of "backup.tar.gz"); -1 (all) for folders,
 * dotfiles and names without an extension. */
static int
name_select_end (const char *name, gboolean is_dir)
{
  const char *dot;

  if (is_dir)
    return -1;
  dot = strrchr (name, '.');
  if (dot == NULL || dot == name)
    return -1;
  if (dot - name > 4 && strncmp (dot - 4, ".tar", 4) == 0)
    dot -= 4;
  return (int) g_utf8_pointer_to_offset (name, dot);
}

static NameDialog *
name_dialog_new (GtkWindow *parent, NameDialogMode mode, const char *title,
                 const char *heading, const char *apply_label, const char *text)
{
  NameDialog *self = g_new0 (NameDialog, 1);
  GtkWidget *window = gtk_window_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  GtkWidget *label = gtk_label_new (heading);
  GtkWidget *buttons = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  GtkWidget *cancel = gtk_button_new_with_mnemonic ("_Cancel");
  GtkEventController *shortcuts = gtk_shortcut_controller_new ();

  self->mode = mode;
  self->window = GTK_WINDOW (window);
  self->select_end = -1;
  self->cancellable = g_cancellable_new ();

  gtk_window_set_title (GTK_WINDOW (window), title);
  gtk_window_set_modal (GTK_WINDOW (window), TRUE);
  gtk_window_set_transient_for (GTK_WINDOW (window), parent);
  gtk_window_set_destroy_with_parent (GTK_WINDOW (window), TRUE);
  gtk_window_set_resizable (GTK_WINDOW (window), FALSE);
  gtk_window_set_default_size (GTK_WINDOW (window), 380, -1);

  gtk_widget_set_margin_start (box, 18);
  gtk_widget_set_margin_end (box, 18);
  gtk_widget_set_margin_top (box, 18);
  gtk_widget_set_margin_bottom (box, 18);

  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_wrap (GTK_LABEL (label), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (label), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_max_width_chars (GTK_LABEL (label), 40);
  gtk_widget_add_css_class (label, "heading");
  gtk_box_append (GTK_BOX (box), label);

  self->entry = gtk_entry_new ();
  gtk_editable_set_text (GTK_EDITABLE (self->entry), text);
  gtk_widget_set_hexpand (self->entry, TRUE);
  gtk_box_append (GTK_BOX (box), self->entry);

  self->error_label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (self->error_label), 0);
  gtk_label_set_wrap (GTK_LABEL (self->error_label), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (self->error_label), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_max_width_chars (GTK_LABEL (self->error_label), 40);
  gtk_widget_add_css_class (self->error_label, "error");
  gtk_widget_set_visible (self->error_label, FALSE);
  gtk_box_append (GTK_BOX (box), self->error_label);

  self->apply_button = gtk_button_new_with_mnemonic (apply_label);
  gtk_widget_add_css_class (self->apply_button, "suggested-action");
  gtk_widget_set_halign (buttons, GTK_ALIGN_END);
  gtk_widget_set_margin_top (buttons, 12);
  gtk_box_append (GTK_BOX (buttons), cancel);
  gtk_box_append (GTK_BOX (buttons), self->apply_button);
  gtk_box_append (GTK_BOX (box), buttons);

  gtk_window_set_child (GTK_WINDOW (window), box);
  gtk_window_set_default_widget (GTK_WINDOW (window), self->apply_button);
  gtk_window_set_focus (GTK_WINDOW (window), self->entry);

  gtk_shortcut_controller_add_shortcut (GTK_SHORTCUT_CONTROLLER (shortcuts),
                                        gtk_shortcut_new (gtk_keyval_trigger_new (GDK_KEY_Escape, 0),
                                                          gtk_named_action_new ("window.close")));
  gtk_widget_add_controller (window, shortcuts);

  g_object_set_data_full (G_OBJECT (window), NAME_DIALOG_KEY, self,
                          (GDestroyNotify) name_dialog_free);
  g_signal_connect (self->entry, "changed", G_CALLBACK (on_name_changed), self);
  g_signal_connect (self->entry, "activate", G_CALLBACK (on_name_activate), self);
  g_signal_connect (gtk_editable_get_delegate (GTK_EDITABLE (self->entry)), "notify::has-focus",
                    G_CALLBACK (on_text_focus), self);
  g_signal_connect (self->apply_button, "clicked", G_CALLBACK (on_apply_clicked), self);
  g_signal_connect (cancel, "clicked", G_CALLBACK (on_cancel_clicked), self);
  g_signal_connect (window, "destroy", G_CALLBACK (on_name_dialog_destroy), self);

  return self;
}

/* Opening a name dialog needs file I/O (the current name, a free "New
 * Folder" name); it runs off the main thread so a hung mount cannot freeze
 * the window, and the dialog appears when it is done. */
typedef struct
{
  GtkWindow *parent;
  GFile *file;
  DoryFileFunc done;
  gpointer user_data;
} OpenRequest;

static OpenRequest *
open_request_new (GtkWindow *parent, GFile *file, DoryFileFunc done, gpointer user_data)
{
  OpenRequest *req = g_new0 (OpenRequest, 1);

  req->parent = parent ? g_object_ref (parent) : NULL;
  req->file = g_object_ref (file);
  req->done = done;
  req->user_data = user_data;
  return req;
}

static void
open_request_free (OpenRequest *req)
{
  g_clear_object (&req->parent);
  g_clear_object (&req->file);
  g_free (req);
}

/* FALSE (and done(NULL)) when the parent window went away meanwhile. */
static gboolean
open_request_still_wanted (OpenRequest *req)
{
  if (req->parent == NULL || gtk_widget_get_realized (GTK_WIDGET (req->parent)))
    return TRUE;
  if (req->done != NULL)
    req->done (NULL, req->user_data);
  return FALSE;
}

static void
on_rename_info (GObject *source, GAsyncResult *result, gpointer user_data)
{
  OpenRequest *req = user_data;
  GFile *file = req->file;
  g_autoptr (GFileInfo) info = g_file_query_info_finish (G_FILE (source), result, NULL);
  g_autofree char *name = NULL;
  gboolean is_dir = FALSE;

  if (!open_request_still_wanted (req))
    {
      open_request_free (req);
      return;
    }

  if (info != NULL)
    {
      const char *edit = g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_STANDARD_EDIT_NAME);
      name = g_strdup (edit != NULL ? edit : g_file_info_get_display_name (info));
      is_dir = g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY;
    }
  if (name == NULL)
    name = file_display_name (file);

  g_autofree char *heading = g_strdup_printf (is_dir ? "Rename the folder “%s”" : "Rename “%s”", name);
  NameDialog *self = name_dialog_new (req->parent, NAME_DIALOG_RENAME,
                                      is_dir ? "Rename Folder" : "Rename File",
                                      heading, "_Rename", name);

  self->file = g_object_ref (file);
  self->original = g_steal_pointer (&name);
  self->select_end = name_select_end (self->original, is_dir);
  self->done = req->done;
  self->user_data = req->user_data;
  name_dialog_update (self);
  gtk_window_present (self->window);
  open_request_free (req);
}

void
dory_rename_dialog (GtkWindow *parent, GFile *file, DoryFileFunc done, gpointer user_data)
{
  g_return_if_fail (G_IS_FILE (file));

  g_file_query_info_async (file,
                           G_FILE_ATTRIBUTE_STANDARD_TYPE ","
                           G_FILE_ATTRIBUTE_STANDARD_EDIT_NAME ","
                           G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME,
                           G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, G_PRIORITY_DEFAULT, NULL,
                           on_rename_info, open_request_new (parent, file, done, user_data));
}

/* "New Folder", or "New Folder (n)" when that exists. */
static void
free_folder_name_thread (GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable)
{
  GFile *dir = task_data;
  char *name = g_strdup ("New Folder");

  for (guint i = 2; i < 10000; i++)
    {
      g_autoptr (GFile) child = g_file_get_child (dir, name);

      if (!g_file_query_exists (child, NULL))
        break;
      g_free (name);
      name = g_strdup_printf ("New Folder (%u)", i);
    }
  g_task_return_pointer (task, name, g_free);
}

static void
on_free_folder_name (GObject *source, GAsyncResult *result, gpointer user_data)
{
  OpenRequest *req = user_data;
  g_autofree char *name = g_task_propagate_pointer (G_TASK (result), NULL);

  if (!open_request_still_wanted (req))
    {
      open_request_free (req);
      return;
    }

  NameDialog *self = name_dialog_new (req->parent, NAME_DIALOG_NEW_FOLDER, "New Folder",
                                      "Folder name", "C_reate", name);

  self->file = g_object_ref (req->file);
  self->done = req->done;
  self->user_data = req->user_data;
  name_dialog_update (self);
  gtk_window_present (self->window);
  open_request_free (req);
}

void
dory_new_folder_dialog (GtkWindow *parent, GFile *dir, DoryFileFunc done, gpointer user_data)
{
  g_return_if_fail (G_IS_FILE (dir));

  g_autoptr (GTask) task = g_task_new (NULL, NULL, on_free_folder_name,
                                       open_request_new (parent, dir, done, user_data));
  g_task_set_source_tag (task, dory_new_folder_dialog);
  g_task_set_task_data (task, g_object_ref (dir), g_object_unref);
  g_task_run_in_thread (task, free_folder_name_thread);
}

/* ------------------------------------------------------------------ */
/* Custom actions                                                       */
/* ------------------------------------------------------------------ */

static int
compare_strings (gconstpointer a, gconstpointer b)
{
  return strcmp (*(const char *const *) a, *(const char *const *) b);
}

static int
compare_actions (gconstpointer a, gconstpointer b)
{
  return g_utf8_collate (g_app_info_get_name ((GAppInfo *) a), g_app_info_get_name ((GAppInfo *) b));
}

static GDesktopAppInfo *
load_action (const char *path, const char *id)
{
  g_autoptr (GKeyFile) keyfile = g_key_file_new ();
  g_autoptr (GError) error = NULL;
  GDesktopAppInfo *app;
  const char *name;

  if (!g_key_file_load_from_file (keyfile, path, G_KEY_FILE_KEEP_TRANSLATIONS, &error))
    {
      g_warning ("Custom action %s: %s", path, error->message);
      return NULL;
    }
  if (g_key_file_get_boolean (keyfile, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_HIDDEN, NULL))
    return NULL;

  /* Checks Type=Application and TryExec=. */
  app = g_desktop_app_info_new_from_keyfile (keyfile);
  if (app == NULL)
    return NULL;
  name = g_app_info_get_name (G_APP_INFO (app));
  if (name == NULL || name[0] == '\0' || g_app_info_get_commandline (G_APP_INFO (app)) == NULL)
    {
      g_warning ("Custom action %s: Name= and Exec= are required", path);
      g_object_unref (app);
      return NULL;
    }
  g_object_set_data_full (G_OBJECT (app), ACTION_ID_KEY, g_strdup (id), g_free);
  return app;
}

/* Every custom action, sorted by name.  The user's folder comes first, so
 * its files hide system ones with the same basename (also Hidden=true ones).
 * GList of GDesktopAppInfo*, transfer full. */
static GList *
load_actions (void)
{
  g_autoptr (GHashTable) seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GPtrArray) bases = g_ptr_array_new_with_free_func (g_free);
  const char *const *system_dirs = g_get_system_data_dirs ();
  GList *actions = NULL;

  g_ptr_array_add (bases, g_build_filename (g_get_user_data_dir (), "dory", "actions", NULL));
  for (guint i = 0; system_dirs[i] != NULL; i++)
    g_ptr_array_add (bases, g_build_filename (system_dirs[i], "dory", "actions", NULL));

  for (guint i = 0; i < bases->len; i++)
    {
      const char *base = bases->pdata[i];
      g_autoptr (GDir) dir = g_dir_open (base, 0, NULL);
      g_autoptr (GPtrArray) names = g_ptr_array_new_with_free_func (g_free);
      const char *entry;

      if (dir == NULL)
        continue;
      while ((entry = g_dir_read_name (dir)) != NULL)
        if (g_str_has_suffix (entry, ".desktop"))
          g_ptr_array_add (names, g_strdup (entry));
      g_ptr_array_sort (names, compare_strings);

      for (guint j = 0; j < names->len; j++)
        {
          const char *id = names->pdata[j];
          g_autofree char *path = NULL;
          GDesktopAppInfo *app;

          if (g_hash_table_contains (seen, id))
            continue;
          g_hash_table_add (seen, g_strdup (id));
          path = g_build_filename (base, id, NULL);
          app = load_action (path, id);
          if (app != NULL)
            actions = g_list_prepend (actions, app);
        }
    }
  return g_list_sort (actions, compare_actions);
}

static const char *
action_id (GDesktopAppInfo *app)
{
  return g_object_get_data (G_OBJECT (app), ACTION_ID_KEY);
}

/* MimeType= entry @pattern against one file. */
static gboolean
mime_pattern_matches (const char *pattern, const char *type, gboolean is_dir)
{
  if (g_str_equal (pattern, "all/all"))
    return TRUE;
  if (g_str_equal (pattern, "all/allfiles"))
    return !is_dir;
  if (is_dir)
    return g_str_equal (pattern, "inode/directory") || g_str_equal (pattern, "inode/*");
  if (g_str_has_suffix (pattern, "/*"))
    return strncmp (type, pattern, strlen (pattern) - 1) == 0;
  return g_content_type_is_a (type, pattern);
}

/* TRUE when @app applies to every file in @infos (no MimeType= = all). */
static gboolean
action_applies (GDesktopAppInfo *app, GList *infos)
{
  const char **patterns = g_app_info_get_supported_types (G_APP_INFO (app));

  if (patterns == NULL || patterns[0] == NULL)
    return TRUE;

  for (GList *l = infos; l != NULL; l = l->next)
    {
      const char *type = info_content_type (l->data);
      gboolean is_dir = dory_info_is_dir (l->data);
      gboolean match = FALSE;

      for (guint i = 0; patterns[i] != NULL && !match; i++)
        match = mime_pattern_matches (patterns[i], type, is_dir);
      if (!match)
        return FALSE;
    }
  return TRUE;
}

GList *
dory_custom_actions_for (GList *infos)
{
  GList *actions;
  GList *l;

  if (infos == NULL)
    return NULL;

  actions = load_actions ();
  l = actions;
  while (l != NULL)
    {
      GList *next = l->next;

      if (!action_applies (l->data, infos))
        {
          g_object_unref (l->data);
          actions = g_list_delete_link (actions, l);
        }
      l = next;
    }
  return actions;
}

void
dory_custom_action_run (GtkWindow *parent, const char *id, GList *files)
{
  g_return_if_fail (id != NULL);

  GList *actions = load_actions ();
  GDesktopAppInfo *app = NULL;
  g_autoptr (GError) error = NULL;

  for (GList *l = actions; l != NULL; l = l->next)
    if (g_strcmp0 (action_id (l->data), id) == 0)
      {
        app = l->data;
        break;
      }

  if (app == NULL)
    {
      error = g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "The action “%s” no longer exists.", id);
      dory_show_error (parent, "Could not run the action", error);
    }
  else
    {
      g_autoptr (GAppLaunchContext) context = launch_context_new (parent);

      /* GIO fills in %f/%F/%u/%U and spawns without a shell. */
      if (!g_app_info_launch (G_APP_INFO (app), files, context, &error))
        {
          g_autofree char *primary = g_strdup_printf ("Could not run “%s”",
                                                      g_app_info_get_name (G_APP_INFO (app)));
          dory_show_error (parent, primary, error);
        }
    }
  g_list_free_full (actions, g_object_unref);
}

/* ------------------------------------------------------------------ */
/* Menu                                                                 */
/* ------------------------------------------------------------------ */

static void
append_item (GMenu *menu, const char *label, const char *action)
{
  g_autoptr (GMenuItem) item = g_menu_item_new (label, action);
  const char *accel = action ? dory_frame_get_accel (action) : NULL;

  /* Show the frame's shortcut next to the label. */
  if (accel)
    g_menu_item_set_attribute (item, "accel", "s", accel);
  g_menu_append_item (menu, item);
}

static void
append_section (GMenu *menu, GMenu *section)
{
  if (g_menu_model_get_n_items (G_MENU_MODEL (section)) > 0)
    g_menu_append_section (menu, NULL, G_MENU_MODEL (section));
}

static GMenuItem *
app_menu_item (GAppInfo *app, const char *action)
{
  GMenuItem *item = g_menu_item_new (g_app_info_get_name (app), NULL);
  GIcon *icon = g_app_info_get_icon (app);
  const char *id = G_IS_DESKTOP_APP_INFO (app) && action_id (G_DESKTOP_APP_INFO (app)) != NULL
                     ? action_id (G_DESKTOP_APP_INFO (app))
                     : g_app_info_get_id (app);

  g_menu_item_set_action_and_target_value (item, action, g_variant_new_string (id));
  if (icon != NULL)
    g_menu_item_set_icon (item, icon);
  return item;
}

static gboolean
app_in_list (GList *apps, GAppInfo *app)
{
  for (GList *l = apps; l != NULL; l = l->next)
    if (g_app_info_equal (l->data, app))
      return TRUE;
  return FALSE;
}

static void
free_app_list (GList *apps)
{
  g_list_free_full (apps, g_object_unref);
}

/* Apps that can open @type: its default plus the recommended ones. */
static GList *
apps_for_type (const char *type)
{
  GList *apps = g_app_info_get_recommended_for_type (type);
  GAppInfo *def = g_app_info_get_default_for_type (type, FALSE);

  if (def != NULL)
    {
      if (app_in_list (apps, def))
        g_object_unref (def);
      else
        apps = g_list_prepend (apps, def);
    }
  return apps;
}

/* The "Open With" submenu: default app, recommended apps that open every
 * selected type, "Other Application…". */
static GMenu *
open_with_menu (GList *infos)
{
  GMenu *menu = g_menu_new ();
  g_autoptr (GMenu) default_section = g_menu_new ();
  g_autoptr (GMenu) apps_section = g_menu_new ();
  g_autoptr (GMenu) other_section = g_menu_new ();
  g_autoptr (GPtrArray) types = g_ptr_array_new ();
  g_autoptr (GPtrArray) others = g_ptr_array_new_with_free_func ((GDestroyNotify) free_app_list);
  g_autoptr (GAppInfo) def = NULL;
  GList *candidates;
  guint n_shown = 0;

  for (GList *l = infos; l != NULL; l = l->next)
    {
      const char *type = info_content_type (l->data);
      gboolean dup = FALSE;

      for (guint i = 0; i < types->len && !dup; i++)
        dup = g_str_equal (types->pdata[i], type);
      if (!dup)
        g_ptr_array_add (types, (gpointer) type);
    }

  if (types->len > 0)
    {
      def = g_app_info_get_default_for_type (types->pdata[0], FALSE);
      candidates = g_app_info_get_recommended_for_type (types->pdata[0]);
      for (guint i = 1; i < types->len; i++)
        g_ptr_array_add (others, apps_for_type (types->pdata[i]));
    }
  else
    candidates = NULL;

  /* The default app goes first when it opens every type. */
  if (def != NULL)
    {
      gboolean ok = g_app_info_get_id (def) != NULL;

      for (guint i = 0; i < others->len && ok; i++)
        ok = app_in_list (others->pdata[i], def);
      if (ok)
        {
          g_autoptr (GMenuItem) item = app_menu_item (def, "frame.open-with-app");
          g_menu_append_item (default_section, item);
        }
      else
        g_clear_object (&def);
    }

  for (GList *l = candidates; l != NULL && n_shown < MAX_RECOMMENDED_APPS; l = l->next)
    {
      GAppInfo *app = l->data;
      gboolean ok = g_app_info_get_id (app) != NULL && (def == NULL || !g_app_info_equal (app, def));

      for (guint i = 0; i < others->len && ok; i++)
        ok = app_in_list (others->pdata[i], app);
      if (ok)
        {
          g_autoptr (GMenuItem) item = app_menu_item (app, "frame.open-with-app");
          g_menu_append_item (apps_section, item);
          n_shown++;
        }
    }

  g_list_free_full (candidates, g_object_unref);

  append_item (other_section, "Other Application…", "frame.open-with");
  append_section (menu, default_section);
  append_section (menu, apps_section);
  append_section (menu, other_section);
  return menu;
}

static GMenu *
custom_actions_section (GList *infos)
{
  GMenu *section = g_menu_new ();
  GList *actions = dory_custom_actions_for (infos);

  for (GList *l = actions; l != NULL; l = l->next)
    {
      g_autoptr (GMenuItem) item = app_menu_item (l->data, "frame.custom-action");
      g_menu_append_item (section, item);
    }
  g_list_free_full (actions, g_object_unref);
  return section;
}

static GMenuModel *
trash_menu (GList *files, gboolean in_picker)
{
  GMenu *menu = g_menu_new ();
  g_autoptr (GMenu) restore = g_menu_new ();
  g_autoptr (GMenu) destroy = g_menu_new ();

  if (!in_picker)
    {
      if (files != NULL)
        {
          append_item (restore, "Restore", "frame.restore");
          append_item (destroy, "Delete Permanently", "frame.delete");
        }
      else
        append_item (destroy, "Empty Trash", "frame.empty-trash");
    }
  append_section (menu, restore);
  append_section (menu, destroy);
  return G_MENU_MODEL (menu);
}

static GMenuModel *
background_menu (DoryBrowserKind kind, GFile *location, gboolean in_picker)
{
  GMenu *menu = g_menu_new ();
  g_autoptr (GMenu) create = g_menu_new ();
  g_autoptr (GMenu) select = g_menu_new ();
  g_autoptr (GMenu) place = g_menu_new ();
  g_autoptr (GMenu) view = g_menu_new ();
  gboolean dir_view = kind == DORY_BROWSER_DIRECTORY;

  if (dir_view)
    {
      append_item (create, "New Folder…", "frame.new-folder");
      if (!in_picker)
        append_item (create, "Paste", "frame.paste");
    }
  append_item (select, "Select All", "frame.select-all");
  if (dir_view)
    {
      if (!in_picker)
        append_item (place, "Open Terminal Here", "frame.open-terminal");
      /* The frame toggles: it removes the bookmark when there is one. */
      append_item (place,
                   location && dory_bookmarks_contains (location) ? "Remove Bookmark" : "Add Bookmark",
                   "frame.bookmark");
    }
  append_item (view, "Show Hidden Files", "frame.show-hidden");

  append_section (menu, create);
  append_section (menu, select);
  append_section (menu, place);
  append_section (menu, view);
  return G_MENU_MODEL (menu);
}

static GMenuModel *
selection_menu (GList *files, GList *infos, gboolean in_picker)
{
  GMenu *menu = g_menu_new ();
  g_autoptr (GMenu) open = g_menu_new ();
  g_autoptr (GMenu) actions = NULL;
  g_autoptr (GMenu) clipboard = g_menu_new ();
  g_autoptr (GMenu) rename = g_menu_new ();
  g_autoptr (GMenu) destroy = g_menu_new ();
  g_autoptr (GMenu) place = g_menu_new ();
  gboolean single = files->next == NULL;
  gboolean single_dir = single && infos != NULL && dory_info_is_dir (infos->data);

  append_item (open, "Open", "frame.open");
  if (!in_picker)
    {
      g_autoptr (GMenu) open_with = open_with_menu (infos);
      g_menu_append_submenu (open, "Open With", G_MENU_MODEL (open_with));
      actions = custom_actions_section (infos);
    }

  if (!in_picker)
    append_item (clipboard, "Cut", "frame.cut");
  append_item (clipboard, "Copy", "frame.copy");
  if (!in_picker && single_dir)
    append_item (clipboard, "Paste Into Folder", "frame.paste-into");

  if (single)
    append_item (rename, "Rename…", "frame.rename");

  if (!in_picker)
    {
      append_item (destroy, "Move to Trash", "frame.trash");
      append_item (destroy, "Delete Permanently", "frame.delete");
    }

  if (single_dir)
    {
      if (!in_picker)
        append_item (place, "Open Terminal Here", "frame.open-terminal");
      append_item (place, dory_bookmarks_contains (files->data) ? "Remove Bookmark" : "Add Bookmark",
                   "frame.bookmark");
    }
  append_item (place, "Properties", "frame.properties-toggle");

  append_section (menu, open);
  if (actions != NULL)
    append_section (menu, actions);
  append_section (menu, clipboard);
  append_section (menu, rename);
  append_section (menu, destroy);
  append_section (menu, place);
  return G_MENU_MODEL (menu);
}

GMenuModel *
dory_context_menu_build (DoryBrowserKind kind, GList *files, GList *infos, GFile *location,
                         gboolean in_picker)
{
  GMenuModel *menu;

  if (kind == DORY_BROWSER_TRASH)
    menu = trash_menu (files, in_picker);
  else if (files == NULL)
    menu = background_menu (kind, location, in_picker);
  else
    menu = selection_menu (files, infos, in_picker);

  if (g_menu_model_get_n_items (menu) == 0)
    g_clear_object (&menu);
  return menu;
}

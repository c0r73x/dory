/* picker.c: org.freedesktop.impl.portal.FileChooser backend.
 *
 * SPDX-License-Identifier: MIT
 */
#include "picker.h"
#include "dory-frame.h"
#include "gtk-util.h"
#include "settings.h"
#include "util.h"

#include <gdk/wayland/gdkwayland.h>
#include <string.h>

#define PORTAL_OBJECT_PATH   "/org/freedesktop/portal/desktop"
#define FILE_CHOOSER_IFACE   "org.freedesktop.impl.portal.FileChooser"
#define REQUEST_IFACE        "org.freedesktop.impl.portal.Request"
#define FILE_CHOOSER_VERSION 4
#define REQUEST_VERSION      2
#define STATE_GROUP          "picker"
#define STATE_KEY_LAST       "last-folder"

enum
{
  RESPONSE_SUCCESS = 0,
  RESPONSE_CANCELLED = 1,
  RESPONSE_OTHER = 2,
};

#define CHOOSER_METHOD(name) \
  "    <method name='" name "'>" \
  "      <arg type='o' name='handle' direction='in'/>" \
  "      <arg type='s' name='app_id' direction='in'/>" \
  "      <arg type='s' name='parent_window' direction='in'/>" \
  "      <arg type='s' name='title' direction='in'/>" \
  "      <arg type='a{sv}' name='options' direction='in'/>" \
  "      <arg type='u' name='response' direction='out'/>" \
  "      <arg type='a{sv}' name='results' direction='out'/>" \
  "    </method>"

static const char introspection_xml[] =
  "<node>"
  "  <interface name='" FILE_CHOOSER_IFACE "'>"
  CHOOSER_METHOD ("OpenFile")
  CHOOSER_METHOD ("SaveFile")
  CHOOSER_METHOD ("SaveFiles")
  "    <property name='version' type='u' access='read'/>"
  "  </interface>"
  "  <interface name='" REQUEST_IFACE "'>"
  "    <method name='Close'/>"
  "    <signal name='Created'/>"
  "    <property name='version' type='u' access='read'/>"
  "  </interface>"
  "</node>";

static GDBusNodeInfo *node_info;

typedef enum
{
  PICKER_OPEN_FILE,
  PICKER_SAVE_FILE,
  PICKER_SAVE_FILES,
} PickerKind;

typedef struct
{
  char *id;
  char *label;
  GStrv option_ids;     /* empty = boolean check box */
  GStrv option_labels;
  const char *selected; /* points into option_ids, or "true"/"false" */
} PickerChoice;

typedef struct
{
  PickerKind kind;
  char *accept_label;         /* NULL = default */
  gboolean modal;
  gboolean multiple;
  gboolean directory;
  GPtrArray *filters;         /* GtkFileFilter*, owned */
  GPtrArray *filter_variants; /* GVariant* (sa(us)), parallel to filters */
  gboolean filters_fixed;     /* only current_filter given: no drop-down */
  guint current_filter;       /* index into filters (valid if filters->len) */
  GPtrArray *choices;         /* PickerChoice*, owned */
  char *current_name;
  GFile *current_folder;
  GFile *current_file;
  GStrv files;                /* SaveFiles names, filename encoding */
} PickerOptions;

typedef struct
{
  PickerOptions opts;
  GtkApplication *app;
  GDBusConnection *connection;
  GDBusMethodInvocation *invocation; /* NULL once answered */
  char *handle;                      /* Request object path */
  char *parent_window;
  guint request_id;                  /* Request registration, 0 if none */
  GtkWindow *window;
  DoryFrame *frame;
  GtkWidget *accept_button;
  GtkWidget *name_entry;
  GCancellable *cancellable;
  GList *start_candidates;           /* GFile*, folders still to try */
  GPtrArray *pending_uris;           /* awaiting the overwrite prompt */
  GFile *pending_folder;             /* folder to remember on success */
  gboolean busy;
  gboolean finished;
} PickerDialog;

static GList *active_dialogs;

static void picker_finish (PickerDialog *d, guint response, GVariant *results);
static void picker_update_accept (PickerDialog *d);

/* Options: parsed from the FileChooser spec (org.freedesktop.impl.portal.FileChooser). */

#define PICKER_FILTER_TYPE  "(sa(us))"
#define PICKER_FILTERS_TYPE "a(sa(us))"
#define PICKER_CHOICE_TYPE  "(ssa(ss)s)"
#define PICKER_CHOICES_TYPE "a(ssa(ss)s)"

/* Filter rule types from the spec: 0 = glob pattern, 1 = MIME type. */
enum
{
  PICKER_FILTER_RULE_GLOB = 0,
  PICKER_FILTER_RULE_MIME = 1,
};

static void
picker_choice_free (gpointer data)
{
  PickerChoice *choice = data;

  if (choice == NULL)
    return;

  g_free (choice->id);
  g_free (choice->label);
  g_strfreev (choice->option_ids);
  g_strfreev (choice->option_labels);
  g_free (choice);
}

static void
picker_options_init (PickerOptions *o, PickerKind kind)
{
  memset (o, 0, sizeof *o);
  o->kind = kind;
  o->modal = TRUE;
  o->filters = g_ptr_array_new_with_free_func (g_object_unref);
  o->filter_variants = g_ptr_array_new_with_free_func ((GDestroyNotify) g_variant_unref);
  o->choices = g_ptr_array_new_with_free_func (picker_choice_free);
}

static void
picker_options_clear (PickerOptions *o)
{
  g_clear_pointer (&o->accept_label, g_free);
  g_clear_pointer (&o->filters, g_ptr_array_unref);
  g_clear_pointer (&o->filter_variants, g_ptr_array_unref);
  g_clear_pointer (&o->choices, g_ptr_array_unref);
  g_clear_pointer (&o->current_name, g_free);
  g_clear_object (&o->current_folder);
  g_clear_object (&o->current_file);
  g_clear_pointer (&o->files, g_strfreev);
  memset (o, 0, sizeof *o);
}

static GtkFileFilter *
filter_from_variant (GVariant *variant)
{
  GtkFileFilter *filter;
  const char *name;
  GVariantIter *rules;
  guint32 rule_type;
  const char *rule;

  if (variant == NULL
      || !g_variant_is_of_type (variant, G_VARIANT_TYPE (PICKER_FILTER_TYPE)))
    return NULL;

  g_variant_get (variant, "(&sa(us))", &name, &rules);

  filter = gtk_file_filter_new ();
  gtk_file_filter_set_name (filter, name);

  while (g_variant_iter_next (rules, "(u&s)", &rule_type, &rule))
    {
      switch (rule_type)
        {
        case PICKER_FILTER_RULE_GLOB:
          gtk_file_filter_add_pattern (filter, rule);
          break;
        case PICKER_FILTER_RULE_MIME:
          gtk_file_filter_add_mime_type (filter, rule);
          break;
        default:
          /* Unknown rule type: not in the spec, skip it. */
          break;
        }
    }

  g_variant_iter_free (rules);
  return filter;
}

static PickerChoice *
choice_from_variant (GVariant *variant)
{
  PickerChoice *choice;
  const char *id;
  const char *label;
  const char *initial;
  GVariantIter *options;
  const char *option_id;
  const char *option_label;
  GStrvBuilder *ids;
  GStrvBuilder *labels;

  if (variant == NULL
      || !g_variant_is_of_type (variant, G_VARIANT_TYPE (PICKER_CHOICE_TYPE)))
    return NULL;

  g_variant_get (variant, "(&s&sa(ss)&s)", &id, &label, &options, &initial);

  ids = g_strv_builder_new ();
  labels = g_strv_builder_new ();
  while (g_variant_iter_next (options, "(&s&s)", &option_id, &option_label))
    {
      g_strv_builder_add (ids, option_id);
      g_strv_builder_add (labels, option_label);
    }
  g_variant_iter_free (options);

  choice = g_new0 (PickerChoice, 1);
  choice->id = g_strdup (id);
  choice->label = g_strdup (label);
  choice->option_ids = g_strv_builder_end (ids);
  choice->option_labels = g_strv_builder_end (labels);
  g_strv_builder_unref (ids);
  g_strv_builder_unref (labels);

  if (choice->option_ids[0] == NULL)
    {
      /* Empty option list: a boolean check box with "true"/"false". */
      choice->selected = g_str_equal (initial, "true") ? "true" : "false";
    }
  else
    {
      choice->selected = choice->option_ids[0];
      for (guint i = 0; choice->option_ids[i] != NULL; i++)
        {
          if (g_str_equal (choice->option_ids[i], initial))
            {
              choice->selected = choice->option_ids[i];
              break;
            }
        }
    }

  return choice;
}

static GFile *
lookup_path (GVariant *options, const char *key)
{
  g_autoptr (GVariant) value = NULL;
  const char *path;

  if (options == NULL)
    return NULL;

  value = g_variant_lookup_value (options, key, G_VARIANT_TYPE_BYTESTRING);
  if (value == NULL)
    return NULL;

  /* Returns "" when the byte array is not NUL-terminated. */
  path = g_variant_get_bytestring (value);
  if (path[0] == '\0' || !g_path_is_absolute (path))
    return NULL;

  return g_file_new_for_path (path);
}

static gboolean
file_name_is_valid (const char *name)
{
  return name != NULL
         && name[0] != '\0'
         && strchr (name, '/') == NULL
         && !g_str_equal (name, ".")
         && !g_str_equal (name, "..");
}

static void
picker_parse_filters (PickerOptions *o, GVariant *options)
{
  g_autoptr (GVariant) filters = NULL;
  g_autoptr (GVariant) current = NULL;
  const char *current_name;
  gboolean had_list;

  filters = g_variant_lookup_value (options, "filters", G_VARIANT_TYPE (PICKER_FILTERS_TYPE));
  if (filters != NULL)
    {
      gsize n = g_variant_n_children (filters);

      for (gsize i = 0; i < n; i++)
        {
          GVariant *child = g_variant_get_child_value (filters, i);

          g_ptr_array_add (o->filters, filter_from_variant (child));
          g_ptr_array_add (o->filter_variants, child); /* takes the child ref */
        }
    }

  had_list = o->filters->len > 0;

  current = g_variant_lookup_value (options, "current_filter", G_VARIANT_TYPE (PICKER_FILTER_TYPE));
  if (current == NULL)
    return;

  g_variant_get_child (current, 0, "&s", &current_name);

  if (had_list)
    {
      for (guint i = 0; i < o->filter_variants->len; i++)
        {
          const char *name;

          g_variant_get_child (g_ptr_array_index (o->filter_variants, i), 0, "&s", &name);
          if (g_str_equal (name, current_name))
            {
              o->current_filter = i;
              return;
            }
        }
    }

  /* Not in the list (or no list): append it and select it. */
  g_ptr_array_add (o->filters, filter_from_variant (current));
  g_ptr_array_add (o->filter_variants, g_variant_ref (current));
  o->current_filter = o->filters->len - 1;
  if (!had_list)
    o->filters_fixed = TRUE;
}

static void
picker_parse_choices (PickerOptions *o, GVariant *options)
{
  g_autoptr (GVariant) choices = NULL;
  gsize n;

  choices = g_variant_lookup_value (options, "choices", G_VARIANT_TYPE (PICKER_CHOICES_TYPE));
  if (choices == NULL)
    return;

  n = g_variant_n_children (choices);
  for (gsize i = 0; i < n; i++)
    {
      g_autoptr (GVariant) child = g_variant_get_child_value (choices, i);
      PickerChoice *choice = choice_from_variant (child);

      if (choice != NULL)
        g_ptr_array_add (o->choices, choice);
    }
}

static gboolean
picker_parse_files (PickerOptions *o, GVariant *options, GError **error)
{
  g_autoptr (GVariant) files = NULL;
  g_auto (GStrv) names = NULL;

  files = g_variant_lookup_value (options, "files", G_VARIANT_TYPE_BYTESTRING_ARRAY);
  if (files != NULL)
    names = g_variant_dup_bytestring_array (files, NULL);

  if (names == NULL || names[0] == NULL)
    {
      g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                           "SaveFiles requires a non-empty \"files\" option");
      return FALSE;
    }

  for (guint i = 0; names[i] != NULL; i++)
    {
      if (!file_name_is_valid (names[i]))
        {
          g_autofree char *display = g_filename_display_name (names[i]);

          g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                       "Invalid file name in \"files\": \"%s\"", display);
          return FALSE;
        }
    }

  o->files = g_steal_pointer (&names);
  return TRUE;
}

static gboolean
picker_options_parse (PickerOptions *o, GVariant *options, GError **error)
{
  const char *str;
  gboolean flag;

  g_return_val_if_fail (o != NULL, FALSE);

  if (options == NULL || !g_variant_is_of_type (options, G_VARIANT_TYPE_VARDICT))
    {
      if (o->kind == PICKER_SAVE_FILES)
        {
          g_set_error_literal (error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                               "SaveFiles requires a non-empty \"files\" option");
          return FALSE;
        }
      return TRUE;
    }

  if (g_variant_lookup (options, "accept_label", "&s", &str) && str[0] != '\0')
    {
      g_free (o->accept_label);
      o->accept_label = g_strdup (str);
    }

  if (g_variant_lookup (options, "modal", "b", &flag))
    o->modal = flag;
  if (g_variant_lookup (options, "multiple", "b", &flag))
    o->multiple = flag;
  if (g_variant_lookup (options, "directory", "b", &flag))
    o->directory = flag;

  picker_parse_filters (o, options);
  picker_parse_choices (o, options);

  /* An empty suggestion carries no information: treat it as absent. */
  if (g_variant_lookup (options, "current_name", "&s", &str) && str[0] != '\0')
    {
      if (!file_name_is_valid (str))
        {
          g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                       "Invalid \"current_name\": \"%s\"", str);
          return FALSE;
        }
      g_free (o->current_name);
      o->current_name = g_strdup (str);
    }

  g_clear_object (&o->current_folder);
  o->current_folder = lookup_path (options, "current_folder");
  g_clear_object (&o->current_file);
  o->current_file = lookup_path (options, "current_file");

  if (o->kind == PICKER_SAVE_FILES && !picker_parse_files (o, options, error))
    return FALSE;

  return TRUE;
}

static char *
file_to_portal_uri (GFile *file)
{
  g_autofree char *path = NULL;

  if (file == NULL)
    return NULL;

  if (g_file_is_native (file))
    return g_file_get_uri (file);

  /* Non-native but backed by a local path (e.g. a FUSE mount). */
  path = g_file_get_path (file);
  if (path == NULL)
    return NULL;

  return g_filename_to_uri (path, NULL, NULL);
}

static GVariant *
build_choices (PickerOptions *o)
{
  GVariantBuilder builder;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(ss)"));
  for (guint i = 0; o->choices != NULL && i < o->choices->len; i++)
    {
      PickerChoice *choice = g_ptr_array_index (o->choices, i);

      g_variant_builder_add (&builder, "(ss)", choice->id,
                             choice->selected != NULL ? choice->selected : "");
    }

  return g_variant_builder_end (&builder);
}

static GVariant *
build_results (PickerOptions *o, GPtrArray *uris)
{
  GVariantBuilder results;
  GVariantBuilder uri_list;

  g_variant_builder_init (&results, G_VARIANT_TYPE_VARDICT);

  g_variant_builder_init (&uri_list, G_VARIANT_TYPE_STRING_ARRAY);
  for (guint i = 0; uris != NULL && i < uris->len; i++)
    g_variant_builder_add (&uri_list, "s", (const char *) g_ptr_array_index (uris, i));
  g_variant_builder_add (&results, "{sv}", "uris", g_variant_builder_end (&uri_list));

  if (o->choices != NULL && o->choices->len > 0)
    g_variant_builder_add (&results, "{sv}", "choices", build_choices (o));

  if (o->filter_variants != NULL && o->filter_variants->len > 0
      && o->current_filter < o->filter_variants->len)
    g_variant_builder_add (&results, "{sv}", "current_filter",
                           g_ptr_array_index (o->filter_variants, o->current_filter));

  /* OpenFile results carry "writable" (default false).  Like
   * xdg-desktop-portal-gtk, grant write access: an editor that opens a file
   * expects to save it back. */
  if (o->kind == PICKER_OPEN_FILE)
    g_variant_builder_add (&results, "{sv}", "writable", g_variant_new_boolean (TRUE));

  return g_variant_builder_end (&results);
}

/* "name (n).ext" for the n-th copy of @name: "report.v2 (2).pdf",
 * "archive (2).tar.gz", ".bashrc (2)". */
static char *
numbered_name (const char *name, guint n)
{
  const char *dot = strrchr (name, '.');

  if (dot != NULL && dot > name)
    {
      const char *before = dot - 4;
      if (before > name && g_ascii_strncasecmp (before, ".tar", 4) == 0)
        dot = before;
    }
  if (dot == NULL || dot == name)
    return g_strdup_printf ("%s (%u)", name, n);
  return g_strdup_printf ("%.*s (%u)%s", (int) (dot - name), name, n, dot);
}

/* GFile* for each SaveFiles name inside @folder.  The app may pass the same
 * name twice; later ones get numbered so no file overwrites another. */
static GPtrArray *
save_files_targets (GFile *folder, GStrv names)
{
  GPtrArray *targets = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr (GHashTable) used = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

  for (guint i = 0; names[i] != NULL; i++)
    {
      char *name = g_strdup (names[i]);
      for (guint n = 2; g_hash_table_contains (used, name); n++)
        {
          g_free (name);
          name = numbered_name (names[i], n);
        }
      g_ptr_array_add (targets, g_file_get_child (folder, name));
      g_hash_table_add (used, name);
    }
  return targets;
}

/* Last used folder, in $XDG_CONFIG_HOME/dory/picker-state.ini */

static char *
state_file_path (void)
{
  return g_build_filename (dory_config_dir (), "picker-state.ini", NULL);
}

static GFile *
last_folder_load (void)
{
  g_autofree char *path = state_file_path ();
  g_autoptr (GKeyFile) keyfile = g_key_file_new ();

  /* A tiny file in the config dir, read once per dialog. */
  if (!g_key_file_load_from_file (keyfile, path, G_KEY_FILE_NONE, NULL))
    return NULL;
  g_autofree char *folder = g_key_file_get_string (keyfile, STATE_GROUP, STATE_KEY_LAST, NULL);
  if (folder == NULL || !g_path_is_absolute (folder))
    return NULL;
  return g_file_new_for_path (folder);
}

static void
last_folder_saved (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GError) error = NULL;

  if (!g_file_replace_contents_finish (G_FILE (source), result, NULL, &error))
    g_warning ("Could not save the picker state: %s", error->message);
}

static void
last_folder_save (GFile *folder)
{
  g_autofree char *folder_path = g_file_get_path (folder);
  if (folder_path == NULL)
    return;

  g_autoptr (GKeyFile) keyfile = g_key_file_new ();
  g_key_file_set_string (keyfile, STATE_GROUP, STATE_KEY_LAST, folder_path);

  gsize length = 0;
  g_autofree char *data = g_key_file_to_data (keyfile, &length, NULL);
  g_autoptr (GBytes) bytes = g_bytes_new_take (g_steal_pointer (&data), length);
  g_autofree char *path = state_file_path ();
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_file_replace_contents_bytes_async (file, bytes, NULL, FALSE, G_FILE_CREATE_NONE,
                                       NULL, last_folder_saved, NULL);
}

/* Dialog lifetime: a reference-counted PickerDialog.  References are held
 * by the pending method call (dropped in picker_finish), the exported
 * Request object, the window and every async operation in flight. */

static void
picker_dialog_clear (gpointer data)
{
  PickerDialog *d = data;

  picker_options_clear (&d->opts);
  g_clear_object (&d->app);
  g_clear_object (&d->connection);
  g_clear_pointer (&d->handle, g_free);
  g_clear_pointer (&d->parent_window, g_free);
  g_clear_object (&d->cancellable);
  g_list_free_full (g_steal_pointer (&d->start_candidates), g_object_unref);
  g_clear_pointer (&d->pending_uris, g_ptr_array_unref);
  g_clear_object (&d->pending_folder);
}

static PickerDialog *
picker_dialog_ref (PickerDialog *d)
{
  return g_rc_box_acquire (d);
}

static void
picker_dialog_unref (gpointer d)
{
  g_rc_box_release_full (d, picker_dialog_clear);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (PickerDialog, picker_dialog_unref)

static void
picker_set_busy (PickerDialog *d, gboolean busy)
{
  d->busy = busy;
  picker_update_accept (d);
}

/* Answer the method call, unexport the Request and close the window.
 * @results: floating or NULL (empty vardict). */
static void
picker_finish (PickerDialog *d, guint response, GVariant *results)
{
  g_autoptr (GVariant) owned = results != NULL ? g_variant_ref_sink (results) : NULL;

  if (d->finished)
    return;
  d->finished = TRUE;
  g_cancellable_cancel (d->cancellable);

  if (owned == NULL)
    owned = g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE ("{sv}"), NULL, 0));
  if (d->invocation != NULL)
    g_dbus_method_invocation_return_value (g_steal_pointer (&d->invocation),
                                           g_variant_new ("(u@a{sv})", response, owned));

  if (d->request_id != 0)
    {
      g_dbus_connection_unregister_object (d->connection, d->request_id);
      d->request_id = 0;
    }

  active_dialogs = g_list_remove (active_dialogs, d);

  GtkWindow *window = g_steal_pointer (&d->window);
  if (window != NULL)
    {
      int width = 0, height = 0;

      if (!gtk_window_is_maximized (window) && !gtk_window_is_fullscreen (window))
        gtk_window_get_default_size (window, &width, &height);
      if (width > 0 && height > 0)
        {
          dory_settings_set_int (DORY_SETTING_PICKER_WIDTH, width);
          dory_settings_set_int (DORY_SETTING_PICKER_HEIGHT, height);
        }
      d->frame = NULL;
      d->accept_button = NULL;
      d->name_entry = NULL;
      gtk_window_destroy (window);
    }

  picker_dialog_unref (d); /* the pending method call's reference */
}

static void
picker_finish_success (PickerDialog *d, GPtrArray *uris, GFile *folder)
{
  if (folder != NULL)
    last_folder_save (folder);
  picker_finish (d, RESPONSE_SUCCESS, build_results (&d->opts, uris));
}

/* Accept */

static void
picker_update_accept (PickerDialog *d)
{
  if (d->finished || d->accept_button == NULL)
    return;

  gboolean ok = !d->busy && dory_frame_get_location (d->frame) != NULL;
  if (ok && d->opts.kind == PICKER_OPEN_FILE && !d->opts.directory)
    {
      GList *selection = dory_frame_get_selection (d->frame);
      ok = selection != NULL;
      dory_file_list_free (selection);
    }
  else if (ok && d->opts.kind == PICKER_SAVE_FILE)
    ok = gtk_editable_get_text (GTK_EDITABLE (d->name_entry))[0] != '\0';

  gtk_widget_set_sensitive (d->accept_button, ok);
}

static void
uris_add_file (GPtrArray *uris, GFile *file)
{
  char *uri = file_to_portal_uri (file);
  if (uri != NULL)
    g_ptr_array_add (uris, uri);
  else
    g_message ("Skipping %s: no local path", g_file_peek_path (file) ? g_file_peek_path (file) : "file");
}

static GList *
picker_selected_infos (PickerDialog *d)
{
  return dory_browser_get_selected_infos (dory_frame_get_browser (d->frame));
}

/* OpenFile, files: the selected non-directories.  When only folders are
 * selected, the first is opened instead.  @activated (may be NULL) is a
 * file the user double clicked: used alone when it is not selected. */
static void
accept_open_files (PickerDialog *d, GFile *activated)
{
  g_autoptr (GPtrArray) uris = g_ptr_array_new_with_free_func (g_free);
  GList *infos = picker_selected_infos (d);
  GFile *first_dir = NULL;
  gboolean activated_selected = activated == NULL;

  for (GList *l = infos; l != NULL; l = l->next)
    {
      GFile *file = dory_info_get_file (l->data);
      if (file == NULL)
        continue;
      if (dory_info_is_dir (l->data))
        {
          if (first_dir == NULL)
            first_dir = file;
          continue;
        }
      if (activated != NULL && g_file_equal (file, activated))
        activated_selected = TRUE;
      uris_add_file (uris, file);
    }

  if (!activated_selected)
    {
      g_ptr_array_set_size (uris, 0);
      uris_add_file (uris, activated);
    }

  if (uris->len > 0)
    picker_finish_success (d, uris, dory_frame_get_location (d->frame));
  else if (first_dir != NULL && activated == NULL)
    dory_frame_set_location (d->frame, first_dir);
  else
    dory_frame_show_message (d->frame, "These files are not on a local disk and cannot be opened");

  g_list_free_full (infos, g_object_unref);
}

/* OpenFile with directory, SaveFiles: the first selected folder, else the
 * current one.  Transfer full, NULL if there is none. */
static GFile *
picker_chosen_folder (PickerDialog *d)
{
  GList *infos = picker_selected_infos (d);
  GFile *folder = NULL;

  for (GList *l = infos; l != NULL && folder == NULL; l = l->next)
    if (dory_info_is_dir (l->data) && dory_info_get_file (l->data) != NULL)
      folder = g_object_ref (dory_info_get_file (l->data));
  g_list_free_full (infos, g_object_unref);

  if (folder == NULL && dory_frame_get_location (d->frame) != NULL)
    folder = g_object_ref (dory_frame_get_location (d->frame));
  return folder;
}

static void
accept_open_folders (PickerDialog *d)
{
  g_autoptr (GPtrArray) uris = g_ptr_array_new_with_free_func (g_free);
  GList *infos = picker_selected_infos (d);

  for (GList *l = infos; l != NULL; l = l->next)
    if (dory_info_is_dir (l->data) && dory_info_get_file (l->data) != NULL)
      {
        uris_add_file (uris, dory_info_get_file (l->data));
        if (!d->opts.multiple)
          break;
      }
  g_list_free_full (infos, g_object_unref);

  GFile *location = dory_frame_get_location (d->frame);
  if (uris->len == 0 && location != NULL)
    uris_add_file (uris, location);

  if (uris->len > 0)
    picker_finish_success (d, uris, location);
  else
    dory_frame_show_message (d->frame, "This folder is not on a local disk and cannot be chosen");
}

static void
overwrite_answered (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (PickerDialog) d = user_data;
  g_autoptr (GError) error = NULL;

  int button = gtk_alert_dialog_choose_finish (GTK_ALERT_DIALOG (source), result, &error);
  if (d->finished)
    return;

  g_autoptr (GPtrArray) uris = g_steal_pointer (&d->pending_uris);
  g_autoptr (GFile) folder = g_steal_pointer (&d->pending_folder);
  if (button == 1 && uris != NULL)
    picker_finish_success (d, uris, folder);
  else
    picker_set_busy (d, FALSE);
}

/* Ask before replacing; on "Replace" the dialog finishes with
 * d->pending_uris.  @message is the heading. */
static void
picker_confirm_overwrite (PickerDialog *d, const char *message, const char *detail)
{
  g_autoptr (GtkAlertDialog) alert = gtk_alert_dialog_new ("%s", message);
  static const char *const buttons[] = { "Cancel", "Replace", NULL };

  gtk_alert_dialog_set_detail (alert, detail);
  gtk_alert_dialog_set_buttons (alert, buttons);
  gtk_alert_dialog_set_cancel_button (alert, 0);
  gtk_alert_dialog_set_default_button (alert, 0);
  gtk_alert_dialog_set_modal (alert, TRUE);
  gtk_alert_dialog_choose (alert, d->window, d->cancellable, overwrite_answered,
                           picker_dialog_ref (d));
}

static void
save_set_pending (PickerDialog *d, GFile *target)
{
  g_clear_pointer (&d->pending_uris, g_ptr_array_unref);
  d->pending_uris = g_ptr_array_new_with_free_func (g_free);
  uris_add_file (d->pending_uris, target);
  g_clear_object (&d->pending_folder);
  d->pending_folder = g_file_get_parent (target);
}

static void
save_parent_queried (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (PickerDialog) d = user_data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GFileInfo) info = g_file_query_info_finish (G_FILE (source), result, &error);

  if (d->finished)
    return;

  if (info != NULL && g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY
      && d->pending_uris != NULL && d->pending_uris->len == 1)
    {
      g_autoptr (GPtrArray) uris = g_steal_pointer (&d->pending_uris);
      g_autoptr (GFile) folder = g_steal_pointer (&d->pending_folder);
      picker_finish_success (d, uris, folder);
      return;
    }

  picker_set_busy (d, FALSE);
  g_autofree char *where = dory_file_get_display_path (G_FILE (source));
  g_autofree char *primary = g_strdup_printf ("Cannot save in “%s”", where);
  if (error == NULL)
    g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_NOT_DIRECTORY,
                         d->pending_uris != NULL && d->pending_uris->len == 1
                         ? "It is not a folder" : "The file is not on a local disk");
  dory_show_error (d->window, primary, error);
}

static void
save_target_queried (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (PickerDialog) d = user_data;
  g_autoptr (GError) error = NULL;
  GFile *target = G_FILE (source);
  g_autoptr (GFileInfo) info = g_file_query_info_finish (target, result, &error);

  if (d->finished)
    return;

  /* A dangling symlink reads as missing, but writing to it would create
   * its target somewhere else: ask as for an existing file. */
  gboolean dangling = info == NULL
                      && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND)
                      && g_file_query_file_type (target, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                                 NULL) == G_FILE_TYPE_SYMBOLIC_LINK;

  if (info == NULL && !dangling && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
    {
      /* New file: its folder must exist ("sub/name" may name a missing one). */
      g_autoptr (GFile) parent = g_file_get_parent (target);
      if (parent == NULL)
        {
          picker_set_busy (d, FALSE);
          dory_frame_show_message (d->frame, "Cannot save here. Choose a folder.");
          return;
        }
      save_set_pending (d, target);
      g_file_query_info_async (parent, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE,
                               G_PRIORITY_DEFAULT, d->cancellable, save_parent_queried,
                               picker_dialog_ref (d));
      return;
    }

  if (info == NULL && !dangling)
    {
      picker_set_busy (d, FALSE);
      dory_show_error (d->window, "Cannot save the file", error);
      return;
    }

  if (info && g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
    {
      picker_set_busy (d, FALSE);
      gtk_editable_set_text (GTK_EDITABLE (d->name_entry), "");
      dory_frame_set_location (d->frame, target);
      return;
    }

  save_set_pending (d, target);
  if (d->pending_uris->len == 0)
    {
      picker_set_busy (d, FALSE);
      dory_frame_show_message (d->frame, "This location is not on a local disk");
      return;
    }

  g_autofree char *where = d->pending_folder != NULL
                           ? dory_file_get_display_path (d->pending_folder) : g_strdup ("/");
  g_autofree char *base = info ? g_strdup (g_file_info_get_display_name (info))
                               : g_file_get_basename (target);
  g_autofree char *message =
    g_strdup_printf ("A file named “%s” already exists. Do you want to replace it?", base);
  g_autofree char *detail =
    g_strdup_printf ("The file already exists in “%s”. Replacing it will overwrite its contents.",
                     where);
  picker_confirm_overwrite (d, message, detail);
}

static void
accept_save_file (PickerDialog *d)
{
  const char *text = gtk_editable_get_text (GTK_EDITABLE (d->name_entry));
  GFile *folder = dory_frame_get_location (d->frame);

  if (text[0] == '\0' || folder == NULL)
    return;

  g_autofree char *name = g_filename_from_utf8 (text, -1, NULL, NULL, NULL);
  if (name == NULL)
    {
      dory_frame_show_message (d->frame, "The name cannot be used as a file name");
      return;
    }

  /* "sub/name" is relative to the current folder, "/abs/name" absolute. */
  g_autoptr (GFile) target = g_file_resolve_relative_path (folder, name);
  picker_set_busy (d, TRUE);
  g_file_query_info_async (target,
                           G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME,
                           G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, d->cancellable,
                           save_target_queried, picker_dialog_ref (d));
}

static void
save_files_check_thread (GTask *task, gpointer source, gpointer task_data,
                         GCancellable *cancellable)
{
  GPtrArray *targets = task_data;
  gssize existing = 0;

  for (guint i = 0; i < targets->len; i++)
    {
      GFile *target = g_ptr_array_index (targets, i);

      if (g_task_return_error_if_cancelled (task))
        return;
      GFileType type = g_file_query_file_type (target, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                               cancellable);
      if (type == G_FILE_TYPE_DIRECTORY)
        {
          g_autofree char *base = g_file_get_basename (target);
          g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_IS_DIRECTORY,
                                   "“%s” is a folder here. Choose another folder.", base);
          return;
        }
      if (type != G_FILE_TYPE_UNKNOWN)
        existing++;
    }
  g_task_return_int (task, existing);
}

static void
save_files_checked (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (PickerDialog) d = user_data;
  g_autoptr (GError) error = NULL;
  gssize existing = g_task_propagate_int (G_TASK (result), &error);
  guint total = g_strv_length (d->opts.files);

  if (d->finished)
    return;

  if (existing < 0)
    {
      picker_set_busy (d, FALSE);
      dory_show_error (d->window, "Cannot save the files", error);
      return;
    }

  if (existing == 0)
    {
      g_autoptr (GPtrArray) uris = g_steal_pointer (&d->pending_uris);
      g_autoptr (GFile) folder = g_steal_pointer (&d->pending_folder);
      picker_finish_success (d, uris, folder);
      return;
    }

  g_autofree char *where = dory_file_get_display_path (d->pending_folder);
  g_autofree char *message = NULL;
  if (total == 1)
    message = g_strdup_printf ("A file named “%s” already exists. Do you want to replace it?",
                               d->opts.files[0]);
  else if (existing == 1)
    message = g_strdup_printf ("1 of the %u files already exists. Do you want to replace it?",
                               total);
  else
    message = g_strdup_printf ("%" G_GSSIZE_FORMAT " of the %u files already exist. "
                               "Do you want to replace them?", existing, total);
  g_autofree char *detail =
    g_strdup_printf ("The files are in “%s”. Replacing them will overwrite their contents.",
                     where);
  picker_confirm_overwrite (d, message, detail);
}

static void
accept_save_files (PickerDialog *d)
{
  g_autoptr (GFile) folder = picker_chosen_folder (d);
  if (folder == NULL)
    return;

  g_autoptr (GPtrArray) targets = save_files_targets (folder, d->opts.files);
  g_autoptr (GPtrArray) uris = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; i < targets->len; i++)
    {
      char *uri = file_to_portal_uri (g_ptr_array_index (targets, i));
      if (uri == NULL)
        {
          dory_frame_show_message (d->frame, "This folder is not on a local disk");
          return;
        }
      g_ptr_array_add (uris, uri);
    }

  g_clear_pointer (&d->pending_uris, g_ptr_array_unref);
  d->pending_uris = g_steal_pointer (&uris);
  g_set_object (&d->pending_folder, folder);
  picker_set_busy (d, TRUE);

  g_autoptr (GTask) task = g_task_new (NULL, d->cancellable, save_files_checked,
                                       picker_dialog_ref (d));
  g_task_set_source_tag (task, accept_save_files);
  g_task_set_task_data (task, g_steal_pointer (&targets), (GDestroyNotify) g_ptr_array_unref);
  g_task_run_in_thread (task, save_files_check_thread);
}

static void
picker_accept (PickerDialog *d)
{
  if (d->finished || d->busy || !gtk_widget_get_sensitive (d->accept_button))
    return;

  switch (d->opts.kind)
    {
    case PICKER_OPEN_FILE:
      if (d->opts.directory)
        accept_open_folders (d);
      else
        accept_open_files (d, NULL);
      break;
    case PICKER_SAVE_FILE:
      accept_save_file (d);
      break;
    case PICKER_SAVE_FILES:
      accept_save_files (d);
      break;
    default:
      g_assert_not_reached ();
    }
}

/* Window */

static void
on_accept_clicked (GtkButton *button, gpointer user_data)
{
  picker_accept (user_data);
}

static void
on_cancel_clicked (GtkButton *button, gpointer user_data)
{
  picker_finish (user_data, RESPONSE_CANCELLED, NULL);
}

static gboolean
on_close_request (GtkWindow *window, gpointer user_data)
{
  picker_finish (user_data, RESPONSE_CANCELLED, NULL);
  return GDK_EVENT_STOP;
}

static gboolean
on_escape (GtkWidget *widget, GVariant *args, gpointer user_data)
{
  picker_finish (user_data, RESPONSE_CANCELLED, NULL);
  return TRUE;
}

static void
on_window_destroy (GtkWidget *widget, gpointer user_data)
{
  PickerDialog *d = user_data;

  /* Destroyed from outside (application shutdown). */
  if (d->window == GTK_WINDOW (widget))
    {
      d->window = NULL;
      d->frame = NULL;
      d->accept_button = NULL;
      d->name_entry = NULL;
      picker_finish (d, RESPONSE_OTHER, NULL);
    }
}

static void
on_window_realize (GtkWidget *widget, gpointer user_data)
{
  PickerDialog *d = user_data;

  if (d->parent_window == NULL || !g_str_has_prefix (d->parent_window, "wayland:"))
    return;

  const char *handle = d->parent_window + strlen ("wayland:");
  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (widget));
  if (handle[0] == '\0' || !GDK_IS_WAYLAND_TOPLEVEL (surface))
    return;
  if (!gdk_wayland_toplevel_set_transient_for_exported (GDK_TOPLEVEL (surface), handle))
    g_warning ("Could not set the picker transient for %s", d->parent_window);
}

static void
on_frame_location_changed (DoryFrame *frame, gpointer user_data)
{
  picker_update_accept (user_data);
}

static void
on_frame_selection_changed (DoryFrame *frame, gpointer user_data)
{
  PickerDialog *d = user_data;

  if (d->finished)
    return;

  /* Save: a clicked file lends its name to the Name field. */
  if (d->opts.kind == PICKER_SAVE_FILE && !d->busy)
    {
      GList *infos = picker_selected_infos (d);
      if (infos != NULL && infos->next == NULL && !dory_info_is_dir (infos->data)
          && dory_info_get_file (infos->data) != NULL)
        {
          g_autofree char *base = g_file_get_basename (dory_info_get_file (infos->data));
          g_autofree char *utf8 = base != NULL
                                  ? g_filename_to_utf8 (base, -1, NULL, NULL, NULL) : NULL;
          if (utf8 != NULL)
            gtk_editable_set_text (GTK_EDITABLE (d->name_entry), utf8);
        }
      g_list_free_full (infos, g_object_unref);
    }
  picker_update_accept (d);
}

static void
on_frame_file_activated (DoryFrame *frame, GFile *file, gpointer user_data)
{
  PickerDialog *d = user_data;

  if (d->finished || d->busy)
    return;

  if (d->opts.kind == PICKER_OPEN_FILE && !d->opts.directory)
    accept_open_files (d, file);
  else if (d->opts.kind == PICKER_SAVE_FILE)
    {
      g_autofree char *base = g_file_get_basename (file);
      g_autofree char *utf8 = base != NULL ? g_filename_to_utf8 (base, -1, NULL, NULL, NULL) : NULL;
      if (utf8 == NULL)
        return;
      gtk_editable_set_text (GTK_EDITABLE (d->name_entry), utf8);
      picker_update_accept (d);
      picker_accept (d);
    }
}

static void
on_name_changed (GtkEditable *editable, gpointer user_data)
{
  picker_update_accept (user_data);
}

static void
on_filter_selected (GtkDropDown *dropdown, GParamSpec *pspec, gpointer user_data)
{
  PickerDialog *d = user_data;
  guint selected = gtk_drop_down_get_selected (dropdown);

  if (d->finished || selected >= d->opts.filters->len)
    return;
  d->opts.current_filter = selected;
  dory_frame_set_filter (d->frame, GTK_FILTER (g_ptr_array_index (d->opts.filters, selected)));
}

static void
on_choice_selected (GtkDropDown *dropdown, GParamSpec *pspec, gpointer user_data)
{
  PickerChoice *choice = g_object_get_data (G_OBJECT (dropdown), "dory-picker-choice");
  guint selected = gtk_drop_down_get_selected (dropdown);

  if (choice != NULL && selected < g_strv_length (choice->option_ids))
    choice->selected = choice->option_ids[selected];
}

static void
on_choice_toggled (GtkCheckButton *check, gpointer user_data)
{
  PickerChoice *choice = g_object_get_data (G_OBJECT (check), "dory-picker-choice");

  if (choice != NULL)
    choice->selected = gtk_check_button_get_active (check) ? "true" : "false";
}

static GtkWidget *
choice_widget_new (PickerChoice *choice)
{
  guint n = g_strv_length (choice->option_ids);

  if (n == 0)
    {
      GtkWidget *check = gtk_check_button_new_with_label (choice->label);
      gtk_check_button_set_active (GTK_CHECK_BUTTON (check), strcmp (choice->selected, "true") == 0);
      g_object_set_data (G_OBJECT (check), "dory-picker-choice", choice);
      g_signal_connect (check, "toggled", G_CALLBACK (on_choice_toggled), NULL);
      return check;
    }

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  GtkWidget *label = gtk_label_new (choice->label);
  GtkWidget *dropdown =
    gtk_drop_down_new_from_strings ((const char *const *) choice->option_labels);
  for (guint i = 0; i < n; i++)
    if (choice->option_ids[i] == choice->selected)
      gtk_drop_down_set_selected (GTK_DROP_DOWN (dropdown), i);
  gtk_accessible_update_relation (GTK_ACCESSIBLE (dropdown),
                                  GTK_ACCESSIBLE_RELATION_LABELLED_BY, label, NULL, -1);
  g_object_set_data (G_OBJECT (dropdown), "dory-picker-choice", choice);
  g_signal_connect (dropdown, "notify::selected", G_CALLBACK (on_choice_selected), NULL);
  gtk_box_append (GTK_BOX (box), label);
  gtk_box_append (GTK_BOX (box), dropdown);
  return box;
}

static GtkWidget *
filter_dropdown_new (PickerDialog *d)
{
  GListStore *store = g_list_store_new (GTK_TYPE_FILE_FILTER);
  for (guint i = 0; i < d->opts.filters->len; i++)
    g_list_store_append (store, g_ptr_array_index (d->opts.filters, i));

  GtkExpression *expression =
    gtk_property_expression_new (GTK_TYPE_FILE_FILTER, NULL, "name");
  /* Takes ownership of the store and the expression. */
  GtkWidget *dropdown = gtk_drop_down_new (G_LIST_MODEL (store), expression);
  gtk_drop_down_set_selected (GTK_DROP_DOWN (dropdown), d->opts.current_filter);
  gtk_widget_set_tooltip_text (dropdown, "File type");
  gtk_accessible_update_property (GTK_ACCESSIBLE (dropdown),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, "File type", -1);
  g_signal_connect (dropdown, "notify::selected", G_CALLBACK (on_filter_selected), d);
  return dropdown;
}

static const char *
default_accept_label (PickerOptions *o)
{
  if (o->kind == PICKER_OPEN_FILE)
    return o->directory ? "_Select" : "_Open";
  return "_Save";
}

static const char *
default_title (PickerOptions *o)
{
  switch (o->kind)
    {
    case PICKER_OPEN_FILE:
      return o->directory ? "Select Folder" : (o->multiple ? "Open Files" : "Open File");
    case PICKER_SAVE_FILE:
      return "Save File";
    case PICKER_SAVE_FILES:
      return "Select Folder to Save Files";
    default:
      g_assert_not_reached ();
    }
}

/* Select the name without its extension, as file choosers do. */
static void
select_base_name (GtkEditable *editable)
{
  const char *text = gtk_editable_get_text (editable);
  const char *dot = strrchr (text, '.');
  int end = dot != NULL && dot != text ? (int) g_utf8_pointer_to_offset (text, dot) : -1;

  gtk_editable_select_region (editable, 0, end);
}

static void
picker_build_window (PickerDialog *d, const char *title)
{
  PickerOptions *o = &d->opts;
  GtkWindow *window = GTK_WINDOW (gtk_window_new ());

  d->window = window;
  g_object_set_data_full (G_OBJECT (window), "dory-picker", picker_dialog_ref (d),
                          picker_dialog_unref);
  gtk_window_set_application (window, d->app);
  gtk_window_set_title (window, title[0] != '\0' ? title : default_title (o));
  gtk_window_set_default_size (window, dory_settings_get_int (DORY_SETTING_PICKER_WIDTH),
                               dory_settings_get_int (DORY_SETTING_PICKER_HEIGHT));
  gtk_window_set_modal (window, o->modal);
  g_signal_connect (window, "close-request", G_CALLBACK (on_close_request), d);
  g_signal_connect (window, "destroy", G_CALLBACK (on_window_destroy), d);
  g_signal_connect_after (window, "realize", G_CALLBACK (on_window_realize), d);

  GtkEventController *shortcuts = gtk_shortcut_controller_new ();
  gtk_shortcut_controller_add_shortcut (GTK_SHORTCUT_CONTROLLER (shortcuts),
                                        gtk_shortcut_new (gtk_keyval_trigger_new (GDK_KEY_Escape, 0),
                                                          gtk_callback_action_new (on_escape, d, NULL)));
  gtk_widget_add_controller (GTK_WIDGET (window), shortcuts);

  /* Header bar: Cancel ... title ... Accept */
  GtkWidget *header = gtk_header_bar_new ();
  gtk_header_bar_set_show_title_buttons (GTK_HEADER_BAR (header), FALSE);
  GtkWidget *cancel = gtk_button_new_with_mnemonic ("_Cancel");
  g_signal_connect (cancel, "clicked", G_CALLBACK (on_cancel_clicked), d);
  gtk_header_bar_pack_start (GTK_HEADER_BAR (header), cancel);
  d->accept_button = gtk_button_new_with_mnemonic (o->accept_label != NULL
                                                   ? o->accept_label : default_accept_label (o));
  gtk_widget_add_css_class (d->accept_button, "suggested-action");
  g_signal_connect (d->accept_button, "clicked", G_CALLBACK (on_accept_clicked), d);
  gtk_header_bar_pack_end (GTK_HEADER_BAR (header), d->accept_button);
  gtk_window_set_titlebar (window, header);
  gtk_window_set_default_widget (window, d->accept_button);

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_window_set_child (window, box);

  d->frame = dory_frame_new (DORY_FRAME_PICKER);
  gtk_widget_set_vexpand (GTK_WIDGET (d->frame), TRUE);
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (d->frame));
  dory_frame_set_select_folders (d->frame, o->kind == PICKER_SAVE_FILES
                                           || (o->kind == PICKER_OPEN_FILE && o->directory));
  dory_frame_set_multiple (d->frame, o->kind == PICKER_OPEN_FILE && o->multiple);
  if (o->filters->len > 0)
    dory_frame_set_filter (d->frame, GTK_FILTER (g_ptr_array_index (o->filters, o->current_filter)));
  g_signal_connect (d->frame, "location-changed", G_CALLBACK (on_frame_location_changed), d);
  g_signal_connect (d->frame, "selection-changed", G_CALLBACK (on_frame_selection_changed), d);
  g_signal_connect (d->frame, "file-activated", G_CALLBACK (on_frame_file_activated), d);

  /* Bottom area: Name field, then choices and the file type. */
  GtkWidget *bottom = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_margin_start (bottom, 12);
  gtk_widget_set_margin_end (bottom, 12);
  gtk_widget_set_margin_top (bottom, 6);
  gtk_widget_set_margin_bottom (bottom, 6);
  gboolean bottom_used = FALSE;

  if (o->kind == PICKER_SAVE_FILE)
    {
      GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
      GtkWidget *label = gtk_label_new_with_mnemonic ("_Name:");
      d->name_entry = gtk_entry_new ();
      gtk_widget_set_hexpand (d->name_entry, TRUE);
      gtk_entry_set_activates_default (GTK_ENTRY (d->name_entry), TRUE);
      gtk_label_set_mnemonic_widget (GTK_LABEL (label), d->name_entry);

      g_autofree char *name = NULL;
      if (o->current_file != NULL)
        {
          g_autofree char *base = g_file_get_basename (o->current_file);
          name = base != NULL ? g_filename_to_utf8 (base, -1, NULL, NULL, NULL) : NULL;
        }
      if (name == NULL && o->current_name != NULL)
        name = g_strdup (o->current_name);
      if (name != NULL)
        gtk_editable_set_text (GTK_EDITABLE (d->name_entry), name);
      g_signal_connect (d->name_entry, "changed", G_CALLBACK (on_name_changed), d);

      gtk_box_append (GTK_BOX (row), label);
      gtk_box_append (GTK_BOX (row), d->name_entry);
      gtk_box_append (GTK_BOX (bottom), row);
      bottom_used = TRUE;
    }

  gboolean show_filters = o->filters->len > 0 && !o->filters_fixed;
  if (o->choices->len > 0 || show_filters)
    {
      GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
      for (guint i = 0; i < o->choices->len; i++)
        gtk_box_append (GTK_BOX (row), choice_widget_new (g_ptr_array_index (o->choices, i)));
      if (show_filters)
        {
          GtkWidget *dropdown = filter_dropdown_new (d);
          gtk_widget_set_hexpand (dropdown, TRUE);
          gtk_widget_set_halign (dropdown, GTK_ALIGN_END);
          gtk_box_append (GTK_BOX (row), dropdown);
        }
      gtk_box_append (GTK_BOX (bottom), row);
      bottom_used = TRUE;
    }

  if (bottom_used)
    {
      gtk_box_append (GTK_BOX (box), gtk_separator_new (GTK_ORIENTATION_HORIZONTAL));
      gtk_box_append (GTK_BOX (box), bottom);
    }

  picker_update_accept (d);
}

/* Starting folder: the first candidate that is a directory, else $HOME. */

static void start_folder_try_next (PickerDialog *d);

static void
start_folder_queried (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (PickerDialog) d = user_data;
  g_autoptr (GError) error = NULL;
  GFile *folder = G_FILE (source);
  g_autoptr (GFileInfo) info = g_file_query_info_finish (folder, result, &error);

  if (d->finished)
    return;

  if (info == NULL || g_file_info_get_file_type (info) != G_FILE_TYPE_DIRECTORY)
    {
      start_folder_try_next (d);
      return;
    }

  dory_frame_set_location (d->frame, folder);
  if (d->opts.current_file != NULL)
    {
      g_autoptr (GFile) parent = g_file_get_parent (d->opts.current_file);
      if (parent != NULL && g_file_equal (parent, folder))
        {
          GList files = { .data = d->opts.current_file };
          dory_frame_select_files (d->frame, &files);
        }
    }
  picker_update_accept (d);
}

static void
start_folder_try_next (PickerDialog *d)
{
  if (d->start_candidates == NULL)
    {
      g_autoptr (GFile) home = g_file_new_for_path (g_get_home_dir ());
      dory_frame_set_location (d->frame, home);
      picker_update_accept (d);
      return;
    }

  GList *first = d->start_candidates;
  d->start_candidates = g_list_remove_link (d->start_candidates, first);
  g_autoptr (GFile) folder = first->data;
  g_list_free_1 (first);

  g_file_query_info_async (folder, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE,
                           G_PRIORITY_DEFAULT, d->cancellable, start_folder_queried,
                           picker_dialog_ref (d));
}

static void
picker_start (PickerDialog *d)
{
  PickerOptions *o = &d->opts;
  GQueue candidates = G_QUEUE_INIT;

  if (o->current_file != NULL)
    {
      GFile *parent = g_file_get_parent (o->current_file);
      if (parent != NULL)
        g_queue_push_tail (&candidates, parent);
    }
  if (o->current_folder != NULL)
    g_queue_push_tail (&candidates, g_object_ref (o->current_folder));
  GFile *last = last_folder_load ();
  if (last != NULL)
    g_queue_push_tail (&candidates, last);

  d->start_candidates = candidates.head;
  start_folder_try_next (d);
}

/* D-Bus */

static GVariant *
get_version_property (GDBusConnection *connection, const char *sender,
                      const char *object_path, const char *interface_name,
                      const char *property_name, GError **error, gpointer user_data)
{
  if (g_strcmp0 (property_name, "version") != 0)
    {
      g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY,
                   "No such property “%s”", property_name);
      return NULL;
    }
  return g_variant_new_uint32 (strcmp (interface_name, REQUEST_IFACE) == 0
                               ? REQUEST_VERSION : FILE_CHOOSER_VERSION);
}

static void
request_method_call (GDBusConnection *connection, const char *sender,
                     const char *object_path, const char *interface_name,
                     const char *method_name, GVariant *parameters,
                     GDBusMethodInvocation *invocation, gpointer user_data)
{
  PickerDialog *d = user_data;

  if (strcmp (method_name, "Close") != 0)
    {
      g_dbus_method_invocation_return_error (invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
                                             "No such method “%s”", method_name);
      return;
    }
  /* Like xdg-desktop-portal-gtk, no sender check: the handle path is only
   * known to the frontend, and closing is harmless. */

  /* Keep d alive: unregistering the object drops a reference. */
  g_autoptr (PickerDialog) hold = picker_dialog_ref (d);
  picker_finish (d, RESPONSE_OTHER, NULL);
  g_dbus_method_invocation_return_value (invocation, NULL);
}

static const GDBusInterfaceVTable request_vtable = {
  .method_call = request_method_call,
  .get_property = get_version_property,
};

static void
file_chooser_method_call (GDBusConnection *connection, const char *sender,
                          const char *object_path, const char *interface_name,
                          const char *method_name, GVariant *parameters,
                          GDBusMethodInvocation *invocation, gpointer user_data)
{
  GtkApplication *app = user_data;
  PickerKind kind;
  const char *handle;
  const char *app_id;
  const char *parent_window;
  const char *title;
  g_autoptr (GVariant) options = NULL;
  g_autoptr (GError) error = NULL;

  if (strcmp (method_name, "OpenFile") == 0)
    kind = PICKER_OPEN_FILE;
  else if (strcmp (method_name, "SaveFile") == 0)
    kind = PICKER_SAVE_FILE;
  else if (strcmp (method_name, "SaveFiles") == 0)
    kind = PICKER_SAVE_FILES;
  else
    {
      g_dbus_method_invocation_return_error (invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
                                             "No such method “%s”", method_name);
      return;
    }

  g_variant_get (parameters, "(&o&s&s&s@a{sv})", &handle, &app_id, &parent_window, &title,
                 &options);

  g_autoptr (PickerDialog) d = g_rc_box_new0 (PickerDialog);
  picker_options_init (&d->opts, kind);
  d->app = g_object_ref (app);
  d->connection = g_object_ref (connection);
  d->handle = g_strdup (handle);
  d->parent_window = g_strdup (parent_window);
  d->cancellable = g_cancellable_new ();

  if (!picker_options_parse (&d->opts, options, &error))
    {
      g_warning ("%s from %s: %s", method_name, app_id, error->message);
      g_dbus_method_invocation_return_value (invocation,
                                             g_variant_new ("(u@a{sv})", RESPONSE_OTHER,
                                                            g_variant_new_array (G_VARIANT_TYPE ("{sv}"),
                                                                                 NULL, 0)));
      return;
    }

  GDBusInterfaceInfo *request_info = g_dbus_node_info_lookup_interface (node_info, REQUEST_IFACE);
  d->request_id = g_dbus_connection_register_object (connection, handle, request_info,
                                                     &request_vtable, picker_dialog_ref (d),
                                                     picker_dialog_unref, &error);
  if (d->request_id == 0)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return;
    }
  if (!g_dbus_connection_emit_signal (connection, NULL, handle, REQUEST_IFACE, "Created",
                                      NULL, &error))
    {
      g_warning ("Could not emit Request.Created: %s", error->message);
      g_clear_error (&error);
    }

  /* From here on the reference taken below belongs to the pending call
   * and is dropped by picker_finish(). */
  d->invocation = invocation;
  picker_dialog_ref (d);
  active_dialogs = g_list_prepend (active_dialogs, d);

  picker_build_window (d, title);
  picker_start (d);
  gtk_window_present (d->window);

  if (d->name_entry != NULL)
    {
      gtk_entry_grab_focus_without_selecting (GTK_ENTRY (d->name_entry));
      select_base_name (GTK_EDITABLE (d->name_entry));
    }
}

static const GDBusInterfaceVTable file_chooser_vtable = {
  .method_call = file_chooser_method_call,
  .get_property = get_version_property,
};

gboolean
dory_picker_export (GtkApplication *app, GDBusConnection *connection, GError **error)
{
  g_return_val_if_fail (GTK_IS_APPLICATION (app), FALSE);
  g_return_val_if_fail (G_IS_DBUS_CONNECTION (connection), FALSE);
  g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

  if (node_info == NULL)
    {
      node_info = g_dbus_node_info_new_for_xml (introspection_xml, error);
      if (node_info == NULL)
        return FALSE;
    }

  GDBusInterfaceInfo *info = g_dbus_node_info_lookup_interface (node_info, FILE_CHOOSER_IFACE);
  guint id = g_dbus_connection_register_object (connection, PORTAL_OBJECT_PATH, info,
                                                &file_chooser_vtable, g_object_ref (app),
                                                g_object_unref, error);
  return id != 0;
}

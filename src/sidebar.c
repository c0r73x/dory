/* sidebar.c: places, bookmarks and drives.
 *
 * One GtkListBox ("navigation-sidebar") with three sections: the places
 * (rows 0 .. n_places-1), the bookmarks (next n_bookmarks rows) and the
 * drives (the rest, mirroring dory_drives_get_model() item by item).
 */
#include "sidebar.h"

#include "drives.h"
#include "gtk-util.h"
#include "trash.h"
#include "util.h"

#include <errno.h>
#include <string.h>

#define ROW_DATA_KEY "dory-sidebar-row"

typedef enum
{
  SECTION_PLACES,
  SECTION_BOOKMARKS,
  SECTION_DEVICES,
} Section;

typedef enum
{
  ROW_PLACE,
  ROW_TRASH,
  ROW_BOOKMARK,
  ROW_DRIVE,
} RowKind;

typedef struct
{
  RowKind kind;
  Section section;
  GFile *location;  /* NULL for the trash and unmounted drives */
  DoryDrive *drive; /* ROW_DRIVE only */
} RowData;

struct _DorySidebar
{
  GtkWidget parent_instance;

  GtkWidget *scroller;
  GtkListBox *list;
  GtkImage *trash_icon;
  GtkWidget *popover;
  GSimpleActionGroup *actions;

  guint n_places;
  guint n_bookmarks;

  GListModel *trash_model;
  gulong trash_changed_id;
  GListModel *drives_model;
  gulong drives_changed_id;

  GFileMonitor *bookmarks_monitor;
  GCancellable *bookmarks_cancellable;

  GFile *location;
  gboolean trash_selected;
  GtkListBoxRow *menu_row; /* the row the context menu is for (owned) */
};

G_DEFINE_FINAL_TYPE (DorySidebar, dory_sidebar, GTK_TYPE_WIDGET)

enum
{
  SIGNAL_OPEN_LOCATION,
  SIGNAL_OPEN_TRASH,
  N_SIGNALS
};

static guint signals[N_SIGNALS];

static const struct
{
  GUserDirectory directory;
  const char *label;
  const char *icon;
} special_dirs[] = {
  { G_USER_DIRECTORY_DESKTOP, "Desktop", "user-desktop-symbolic" },
  { G_USER_DIRECTORY_DOCUMENTS, "Documents", "folder-documents-symbolic" },
  { G_USER_DIRECTORY_DOWNLOAD, "Downloads", "folder-download-symbolic" },
  { G_USER_DIRECTORY_MUSIC, "Music", "folder-music-symbolic" },
  { G_USER_DIRECTORY_PICTURES, "Pictures", "folder-pictures-symbolic" },
  { G_USER_DIRECTORY_VIDEOS, "Videos", "folder-videos-symbolic" },
};

/* ---- bookmarks file ----------------------------------------------------- */

static char *
bookmarks_path (void)
{
  return g_build_filename (g_get_user_config_dir (), "gtk-3.0", "bookmarks", NULL);
}

/* The URI part of a bookmarks line ("URI [label]"), or NULL. */
static char *
bookmark_line_uri (const char *line, char **label)
{
  const char *space = strchr (line, ' ');
  char *uri = space != NULL ? g_strndup (line, (gsize) (space - line)) : g_strdup (line);

  if (label != NULL)
    {
      *label = NULL;
      if (space != NULL)
        {
          char *text = g_strstrip (g_strdup (space + 1));
          if (text[0] != '\0')
            *label = text;
          else
            g_free (text);
        }
    }

  g_strstrip (uri);
  if (uri[0] == '\0')
    g_clear_pointer (&uri, g_free);
  return uri;
}

static gboolean
bookmark_line_matches (const char *line, GFile *dir)
{
  g_autofree char *uri = bookmark_line_uri (line, NULL);
  if (uri == NULL)
    return FALSE;
  g_autoptr (GFile) file = g_file_new_for_uri (uri);
  return g_file_equal (file, dir);
}

/* The bookmarks file's contents ("" when it does not exist). */
static char *
bookmarks_read (GError **error)
{
  g_autofree char *path = bookmarks_path ();
  g_autoptr (GError) local_error = NULL;
  char *contents = NULL;

  if (!g_file_get_contents (path, &contents, NULL, &local_error))
    {
      if (g_error_matches (local_error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
        return g_strdup ("");
      g_propagate_error (error, g_steal_pointer (&local_error));
      return NULL;
    }
  return contents;
}

static gboolean
bookmarks_write (const char *contents, GError **error)
{
  g_autofree char *path = bookmarks_path ();
  g_autofree char *dir = g_path_get_dirname (path);

  if (g_mkdir_with_parents (dir, 0700) != 0)
    {
      int saved = errno;
      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (saved),
                   "Cannot create %s: %s", dir, g_strerror (saved));
      return FALSE;
    }
  return g_file_set_contents (path, contents, -1, error);
}

gboolean
dory_bookmarks_contains (GFile *dir)
{
  g_return_val_if_fail (G_IS_FILE (dir), FALSE);

  g_autofree char *contents = bookmarks_read (NULL);
  if (contents == NULL)
    return FALSE;

  g_auto (GStrv) lines = g_strsplit (contents, "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    if (bookmark_line_matches (lines[i], dir))
      return TRUE;
  return FALSE;
}

gboolean
dory_bookmarks_add (GFile *dir, GError **error)
{
  g_return_val_if_fail (G_IS_FILE (dir), FALSE);

  g_autofree char *contents = bookmarks_read (error);
  if (contents == NULL)
    return FALSE;

  g_auto (GStrv) lines = g_strsplit (contents, "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    if (bookmark_line_matches (lines[i], dir))
      return TRUE;

  g_autofree char *uri = g_file_get_uri (dir);
  gsize len = strlen (contents);
  g_autofree char *updated = g_strconcat (contents,
                                          len > 0 && contents[len - 1] != '\n' ? "\n" : "",
                                          uri, "\n", NULL);
  return bookmarks_write (updated, error);
}

gboolean
dory_bookmarks_remove (GFile *dir, GError **error)
{
  g_return_val_if_fail (G_IS_FILE (dir), FALSE);

  g_autofree char *contents = bookmarks_read (error);
  if (contents == NULL)
    return FALSE;

  g_auto (GStrv) lines = g_strsplit (contents, "\n", -1);
  g_autoptr (GStrvBuilder) keep = g_strv_builder_new ();
  gboolean removed = FALSE;

  for (guint i = 0; lines[i] != NULL; i++)
    {
      if (bookmark_line_matches (lines[i], dir))
        removed = TRUE;
      else
        g_strv_builder_add (keep, lines[i]);
    }

  if (!removed)
    return TRUE;

  g_auto (GStrv) kept = g_strv_builder_end (keep);
  g_autofree char *updated = g_strjoinv ("\n", kept);
  return bookmarks_write (updated, error);
}

/* ---- rows --------------------------------------------------------------- */

static void
row_data_free (gpointer data)
{
  RowData *row = data;
  g_clear_object (&row->location);
  g_clear_object (&row->drive);
  g_free (row);
}

static RowData *
row_get_data (GtkListBoxRow *row)
{
  return row != NULL ? g_object_get_data (G_OBJECT (row), ROW_DATA_KEY) : NULL;
}

static GtkListBoxRow *
row_new (RowKind     kind,
         Section     section,
         const char *label,
         GIcon      *icon,
         GFile      *location,
         DoryDrive  *drive,
         GtkWidget  *suffix,
         GtkImage  **icon_out)
{
  GtkWidget *row = gtk_list_box_row_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  GtkWidget *image = gtk_image_new_from_gicon (icon);
  GtkWidget *text = gtk_label_new (label);

  gtk_label_set_xalign (GTK_LABEL (text), 0);
  gtk_label_set_ellipsize (GTK_LABEL (text), PANGO_ELLIPSIZE_END);
  gtk_widget_set_hexpand (text, TRUE);
  gtk_box_append (GTK_BOX (box), image);
  gtk_box_append (GTK_BOX (box), text);
  if (suffix != NULL)
    gtk_box_append (GTK_BOX (box), suffix);
  gtk_list_box_row_set_child (GTK_LIST_BOX_ROW (row), box);

  if (location != NULL)
    {
      g_autofree char *tooltip = dory_file_get_display_path (location);
      gtk_widget_set_tooltip_text (row, tooltip);
    }
  else if (drive != NULL)
    gtk_widget_set_tooltip_text (row, dory_drive_get_device (drive));

  RowData *data = g_new0 (RowData, 1);
  data->kind = kind;
  data->section = section;
  data->location = location != NULL ? g_object_ref (location) : NULL;
  data->drive = drive != NULL ? g_object_ref (drive) : NULL;
  g_object_set_data_full (G_OBJECT (row), ROW_DATA_KEY, data, row_data_free);

  if (icon_out != NULL)
    *icon_out = GTK_IMAGE (image);
  return GTK_LIST_BOX_ROW (row);
}

static GtkListBoxRow *
row_new_named (RowKind     kind,
               Section     section,
               const char *label,
               const char *icon_name,
               GFile      *location,
               GtkImage  **icon_out)
{
  g_autoptr (GIcon) icon = g_themed_icon_new (icon_name);
  return row_new (kind, section, label, icon, location, NULL, NULL, icon_out);
}

static void
header_func (GtkListBoxRow *row, GtkListBoxRow *before, gpointer user_data)
{
  RowData *data = row_get_data (row);
  RowData *prev = row_get_data (before);

  if (data == NULL || (prev != NULL && prev->section == data->section))
    {
      gtk_list_box_row_set_header (row, NULL);
      return;
    }

  /* Keep an existing header for the same section. */
  GtkWidget *header = gtk_list_box_row_get_header (row);
  if (header != NULL
      && GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (header), "section")) == data->section + 1)
    return;

  static const char * const titles[] = { "Places", "Bookmarks", "Devices" };
  header = gtk_label_new (titles[data->section]);
  gtk_label_set_xalign (GTK_LABEL (header), 0);
  gtk_widget_add_css_class (header, "dim-label");
  gtk_widget_add_css_class (header, "caption-heading");
  gtk_widget_set_margin_start (header, 12);
  gtk_widget_set_margin_end (header, 12);
  gtk_widget_set_margin_top (header, prev != NULL ? 12 : 6);
  gtk_widget_set_margin_bottom (header, 4);
  g_object_set_data (G_OBJECT (header), "section", GUINT_TO_POINTER (data->section + 1));
  gtk_list_box_row_set_header (row, header);
}

static void
sync_selection (DorySidebar *self)
{
  for (guint i = 0;; i++)
    {
      GtkListBoxRow *row = gtk_list_box_get_row_at_index (self->list, (int) i);
      if (row == NULL)
        break;

      RowData *data = row_get_data (row);
      gboolean match = self->trash_selected
                         ? data->kind == ROW_TRASH
                         : self->location != NULL && data->location != NULL
                             && g_file_equal (data->location, self->location);
      if (match)
        {
          if (gtk_list_box_get_selected_row (self->list) != row)
            gtk_list_box_select_row (self->list, row);
          return;
        }
    }

  gtk_list_box_unselect_all (self->list);
}

/* ---- places ------------------------------------------------------------- */

static void
update_trash_icon (DorySidebar *self)
{
  gboolean empty = g_list_model_get_n_items (self->trash_model) == 0;
  gtk_image_set_from_icon_name (self->trash_icon,
                                empty ? "user-trash-symbolic" : "user-trash-full-symbolic");
}

static void
trash_items_changed_cb (GListModel  *model,
                        guint        position,
                        guint        removed,
                        guint        added,
                        DorySidebar *self)
{
  update_trash_icon (self);
}

static void
add_places (DorySidebar *self)
{
  const char *home = g_get_home_dir ();
  g_autoptr (GFile) home_file = g_file_new_for_path (home);
  guint n = 0;

  gtk_list_box_append (self->list,
                       GTK_WIDGET (row_new_named (ROW_PLACE, SECTION_PLACES, "Home",
                                                  "user-home-symbolic", home_file, NULL)));
  n++;

  for (guint i = 0; i < G_N_ELEMENTS (special_dirs); i++)
    {
      const char *path = g_get_user_special_dir (special_dirs[i].directory);
      if (path == NULL || !g_file_test (path, G_FILE_TEST_IS_DIR))
        continue;

      g_autoptr (GFile) file = g_file_new_for_path (path);
      if (g_file_equal (file, home_file))
        continue;

      gtk_list_box_append (self->list,
                           GTK_WIDGET (row_new_named (ROW_PLACE, SECTION_PLACES,
                                                      special_dirs[i].label,
                                                      special_dirs[i].icon, file, NULL)));
      n++;
    }

  g_autoptr (GFile) root = g_file_new_for_path ("/");
  gtk_list_box_append (self->list,
                       GTK_WIDGET (row_new_named (ROW_PLACE, SECTION_PLACES, "File System",
                                                  "drive-harddisk-symbolic", root, NULL)));
  n++;

  gtk_list_box_append (self->list,
                       GTK_WIDGET (row_new_named (ROW_TRASH, SECTION_PLACES, "Trash",
                                                  "user-trash-symbolic", NULL,
                                                  &self->trash_icon)));
  n++;

  self->n_places = n;
}

/* ---- bookmarks ---------------------------------------------------------- */

static const char *
bookmark_icon_name (GFile *file)
{
  g_autofree char *path = g_file_get_path (file);

  if (path == NULL)
    return "folder-symbolic";
  if (strcmp (path, g_get_home_dir ()) == 0)
    return "user-home-symbolic";
  if (dory_path_is_network_mount (path))
    return "folder-remote-symbolic";
  for (guint i = 0; i < G_N_ELEMENTS (special_dirs); i++)
    {
      const char *special = g_get_user_special_dir (special_dirs[i].directory);
      if (special != NULL && strcmp (special, path) == 0)
        return special_dirs[i].icon;
    }
  return "folder-symbolic";
}

static void
set_bookmarks (DorySidebar *self, const char *contents)
{
  for (guint i = 0; i < self->n_bookmarks; i++)
    {
      GtkListBoxRow *row = gtk_list_box_get_row_at_index (self->list, (int) self->n_places);
      gtk_list_box_remove (self->list, GTK_WIDGET (row));
    }
  self->n_bookmarks = 0;

  g_auto (GStrv) lines = g_strsplit (contents, "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    {
      g_autofree char *label = NULL;
      g_autofree char *uri = bookmark_line_uri (lines[i], &label);
      if (uri == NULL || !g_str_has_prefix (uri, "file://"))
        continue;

      g_autoptr (GFile) file = g_file_new_for_uri (uri);
      if (!g_file_is_native (file))
        continue;

      g_autofree char *display = NULL;
      if (label != NULL)
        display = g_utf8_make_valid (label, -1);
      else
        {
          g_autofree char *path = g_file_get_path (file);
          display = g_filename_display_basename (path);
        }

      GtkListBoxRow *row = row_new_named (ROW_BOOKMARK, SECTION_BOOKMARKS, display,
                                          bookmark_icon_name (file), file, NULL);
      gtk_list_box_insert (self->list, GTK_WIDGET (row), (int) (self->n_places + self->n_bookmarks));
      self->n_bookmarks++;
    }

  sync_selection (self);
}

static void
bookmarks_loaded_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GError) error = NULL;
  g_autofree char *contents = NULL;
  gsize len = 0;

  if (!g_file_load_contents_finish (G_FILE (source), result, &contents, &len, NULL, &error))
    {
      if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return; /* @user_data may be gone */
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
        g_warning ("Cannot read bookmarks: %s", error->message);
      g_clear_pointer (&contents, g_free);
    }

  DorySidebar *self = user_data;
  set_bookmarks (self, contents != NULL ? contents : "");
}

static void
bookmarks_reload (DorySidebar *self)
{
  g_autofree char *path = bookmarks_path ();
  g_autoptr (GFile) file = g_file_new_for_path (path);

  g_cancellable_cancel (self->bookmarks_cancellable);
  g_clear_object (&self->bookmarks_cancellable);
  self->bookmarks_cancellable = g_cancellable_new ();

  g_file_load_contents_async (file, self->bookmarks_cancellable, bookmarks_loaded_cb, self);
}

static void
bookmarks_changed_cb (GFileMonitor     *monitor,
                      GFile            *file,
                      GFile            *other_file,
                      GFileMonitorEvent event,
                      DorySidebar      *self)
{
  switch (event)
    {
    case G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT:
    case G_FILE_MONITOR_EVENT_DELETED:
    case G_FILE_MONITOR_EVENT_CREATED:
    case G_FILE_MONITOR_EVENT_MOVED_IN:
    case G_FILE_MONITOR_EVENT_MOVED_OUT:
    case G_FILE_MONITOR_EVENT_RENAMED:
      bookmarks_reload (self);
      break;
    case G_FILE_MONITOR_EVENT_CHANGED:
    case G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED:
    case G_FILE_MONITOR_EVENT_PRE_UNMOUNT:
    case G_FILE_MONITOR_EVENT_UNMOUNTED:
    case G_FILE_MONITOR_EVENT_MOVED:
    default:
      break;
    }
}

/* ---- drives ------------------------------------------------------------- */

static void eject_clicked_cb (GtkButton *button, DorySidebar *self);

static GtkListBoxRow *
drive_row_new (DorySidebar *self, DoryDrive *drive)
{
  const char *mountpoint = dory_drive_get_mountpoint (drive);
  g_autoptr (GFile) location = mountpoint != NULL ? g_file_new_for_path (mountpoint) : NULL;
  GtkWidget *eject = NULL;

  if (mountpoint != NULL)
    {
      eject = gtk_button_new_from_icon_name ("media-eject-symbolic");
      gtk_widget_add_css_class (eject, "flat");
      gtk_widget_add_css_class (eject, "dory-eject");
      gtk_widget_set_valign (eject, GTK_ALIGN_CENTER);
      gtk_widget_set_tooltip_text (eject, dory_drive_is_removable (drive) ? "Eject" : "Unmount");
      g_signal_connect (eject, "clicked", G_CALLBACK (eject_clicked_cb), self);
    }

  GtkListBoxRow *row = row_new (ROW_DRIVE, SECTION_DEVICES, dory_drive_get_label (drive),
                                dory_drive_get_icon (drive), location, drive, eject, NULL);
  if (eject != NULL)
    g_object_set_data (G_OBJECT (eject), "row", row);
  return row;
}

static void
drives_items_changed_cb (GListModel  *model,
                         guint        position,
                         guint        removed,
                         guint        added,
                         DorySidebar *self)
{
  int base = (int) (self->n_places + self->n_bookmarks + position);

  for (guint i = 0; i < removed; i++)
    {
      GtkListBoxRow *row = gtk_list_box_get_row_at_index (self->list, base);
      if (row != NULL)
        gtk_list_box_remove (self->list, GTK_WIDGET (row));
    }

  for (guint i = 0; i < added; i++)
    {
      g_autoptr (DoryDrive) drive = g_list_model_get_item (model, position + i);
      gtk_list_box_insert (self->list, GTK_WIDGET (drive_row_new (self, drive)), base + (int) i);
    }

  sync_selection (self);
}

static void
show_error (DorySidebar *self, const char *primary, const GError *error)
{
  dory_show_error (dory_widget_get_window (GTK_WIDGET (self)), primary, error);
}

static void
mount_done_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (DorySidebar) self = user_data;
  DoryDrive *drive = DORY_DRIVE (source);
  g_autoptr (GError) error = NULL;
  g_autoptr (GFile) mountpoint = dory_drive_mount_finish (drive, result, &error);

  if (self->list == NULL)
    return; /* disposed */

  if (mountpoint == NULL)
    {
      g_autofree char *primary = g_strdup_printf ("Could not mount “%s”", dory_drive_get_label (drive));
      show_error (self, primary, error);
      sync_selection (self);
      return;
    }

  g_signal_emit (self, signals[SIGNAL_OPEN_LOCATION], 0, mountpoint);
}

static void
unmount_done_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (DorySidebar) self = user_data;
  DoryDrive *drive = DORY_DRIVE (source);
  g_autoptr (GError) error = NULL;

  if (!dory_drive_unmount_finish (drive, result, &error) && self->list != NULL)
    {
      g_autofree char *primary = g_strdup_printf ("Could not unmount “%s”", dory_drive_get_label (drive));
      show_error (self, primary, error);
    }
}

static void
eject_done_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (DorySidebar) self = user_data;
  DoryDrive *drive = DORY_DRIVE (source);
  g_autoptr (GError) error = NULL;

  if (!dory_drive_eject_finish (drive, result, &error) && self->list != NULL)
    {
      g_autofree char *primary = g_strdup_printf ("Could not eject “%s”", dory_drive_get_label (drive));
      show_error (self, primary, error);
    }
}

static void
drive_mount (DorySidebar *self, DoryDrive *drive)
{
  dory_drive_mount (drive, mount_done_cb, g_object_ref (self));
}

static void
drive_unmount (DorySidebar *self, DoryDrive *drive)
{
  dory_drive_unmount (drive, unmount_done_cb, g_object_ref (self));
}

/* Eject a removable drive; for a fixed disk mounted under /media only
 * unmount (powering it off would be wrong). */
static void
drive_eject (DorySidebar *self, DoryDrive *drive)
{
  if (dory_drive_is_removable (drive))
    dory_drive_eject (drive, eject_done_cb, g_object_ref (self));
  else
    drive_unmount (self, drive);
}

static void
eject_clicked_cb (GtkButton *button, DorySidebar *self)
{
  RowData *data = row_get_data (g_object_get_data (G_OBJECT (button), "row"));
  if (data != NULL && data->drive != NULL)
    drive_eject (self, data->drive);
}

/* ---- activation --------------------------------------------------------- */

static void
row_open (DorySidebar *self, GtkListBoxRow *row)
{
  RowData *data = row_get_data (row);
  if (data == NULL)
    return;

  switch (data->kind)
    {
    case ROW_TRASH:
      g_signal_emit (self, signals[SIGNAL_OPEN_TRASH], 0);
      break;
    case ROW_DRIVE:
      if (data->location == NULL)
        {
          drive_mount (self, data->drive);
          break;
        }
      G_GNUC_FALLTHROUGH;
    case ROW_PLACE:
    case ROW_BOOKMARK:
    default:
      g_signal_emit (self, signals[SIGNAL_OPEN_LOCATION], 0, data->location);
      break;
    }
}

static void
row_activated_cb (GtkListBox *list, GtkListBoxRow *row, DorySidebar *self)
{
  row_open (self, row);
}

/* ---- context menu ------------------------------------------------------- */

static GtkListBoxRow *
menu_row (DorySidebar *self)
{
  if (self->menu_row == NULL
      || gtk_widget_get_parent (GTK_WIDGET (self->menu_row)) != GTK_WIDGET (self->list))
    return NULL;
  return self->menu_row;
}

static void
action_open (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DorySidebar *self = user_data;
  GtkListBoxRow *row = menu_row (self);
  if (row != NULL)
    row_open (self, row);
}

static void
action_remove_bookmark (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DorySidebar *self = user_data;
  RowData *data = row_get_data (menu_row (self));
  g_autoptr (GError) error = NULL;

  if (data == NULL || data->kind != ROW_BOOKMARK)
    return;
  if (!dory_bookmarks_remove (data->location, &error))
    show_error (self, "Could not remove the bookmark", error);
  else
    bookmarks_reload (self);
}

static void
action_drive (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DorySidebar *self = user_data;
  RowData *data = row_get_data (menu_row (self));
  const char *name = g_action_get_name (G_ACTION (action));

  if (data == NULL || data->drive == NULL)
    return;

  if (strcmp (name, "mount") == 0)
    drive_mount (self, data->drive);
  else if (strcmp (name, "unmount") == 0)
    drive_unmount (self, data->drive);
  else
    dory_drive_eject (data->drive, eject_done_cb, g_object_ref (self));
}

static const GActionEntry action_entries[] = {
  { .name = "open", .activate = action_open },
  { .name = "remove-bookmark", .activate = action_remove_bookmark },
  { .name = "mount", .activate = action_drive },
  { .name = "unmount", .activate = action_drive },
  { .name = "eject", .activate = action_drive },
};

static void
show_menu (DorySidebar *self, GtkListBoxRow *row, const graphene_rect_t *area)
{
  RowData *data = row_get_data (row);
  if (data == NULL)
    return;

  g_autoptr (GMenu) menu = g_menu_new ();
  g_autoptr (GMenu) open = g_menu_new ();
  g_menu_append (open, "Open", "sidebar.open");
  g_menu_append_section (menu, NULL, G_MENU_MODEL (open));

  if (data->kind == ROW_BOOKMARK)
    {
      g_autoptr (GMenu) section = g_menu_new ();
      g_menu_append (section, "Remove Bookmark", "sidebar.remove-bookmark");
      g_menu_append_section (menu, NULL, G_MENU_MODEL (section));
    }
  else if (data->kind == ROW_DRIVE)
    {
      g_autoptr (GMenu) section = g_menu_new ();
      if (dory_drive_get_mountpoint (data->drive) == NULL)
        g_menu_append (section, "Mount", "sidebar.mount");
      else
        g_menu_append (section, "Unmount", "sidebar.unmount");
      if (dory_drive_is_removable (data->drive))
        g_menu_append (section, "Eject", "sidebar.eject");
      g_menu_append_section (menu, NULL, G_MENU_MODEL (section));
    }

  g_set_object (&self->menu_row, row);

  GdkRectangle rect = {
    .x = (int) area->origin.x,
    .y = (int) area->origin.y,
    .width = MAX (1, (int) area->size.width),
    .height = MAX (1, (int) area->size.height),
  };
  gtk_popover_menu_set_menu_model (GTK_POPOVER_MENU (self->popover), G_MENU_MODEL (menu));
  gtk_popover_set_pointing_to (GTK_POPOVER (self->popover), &rect);
  gtk_popover_popup (GTK_POPOVER (self->popover));
}

static void
right_click_cb (GtkGestureClick *gesture,
                int              n_press,
                double           x,
                double           y,
                DorySidebar     *self)
{
  GtkListBoxRow *row = gtk_list_box_get_row_at_y (self->list, (int) y);
  if (row == NULL)
    return;

  graphene_point_t point;
  if (!gtk_widget_compute_point (GTK_WIDGET (self->list), GTK_WIDGET (self),
                                 &GRAPHENE_POINT_INIT ((float) x, (float) y), &point))
    return;

  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  graphene_rect_t area = GRAPHENE_RECT_INIT (point.x, point.y, 1, 1);
  show_menu (self, row, &area);
}

static gboolean
key_pressed_cb (GtkEventControllerKey *controller,
                guint                  keyval,
                guint                  keycode,
                GdkModifierType        state,
                DorySidebar           *self)
{
  if (keyval != GDK_KEY_Menu
      && !(keyval == GDK_KEY_F10 && (state & GDK_SHIFT_MASK) != 0))
    return FALSE;

  GtkWidget *focus = gtk_widget_get_focus_child (GTK_WIDGET (self->list));
  GtkListBoxRow *row = GTK_IS_LIST_BOX_ROW (focus)
                         ? GTK_LIST_BOX_ROW (focus)
                         : gtk_list_box_get_selected_row (self->list);
  if (row == NULL)
    return FALSE;

  graphene_rect_t bounds;
  if (!gtk_widget_compute_bounds (GTK_WIDGET (row), GTK_WIDGET (self), &bounds))
    return FALSE;

  show_menu (self, row, &bounds);
  return TRUE;
}

/* ---- widget ------------------------------------------------------------- */

static void
dory_sidebar_dispose (GObject *object)
{
  DorySidebar *self = DORY_SIDEBAR (object);

  g_cancellable_cancel (self->bookmarks_cancellable);
  g_clear_object (&self->bookmarks_cancellable);
  if (self->bookmarks_monitor != NULL)
    {
      g_signal_handlers_disconnect_by_data (self->bookmarks_monitor, self);
      g_file_monitor_cancel (self->bookmarks_monitor);
      g_clear_object (&self->bookmarks_monitor);
    }
  g_clear_signal_handler (&self->trash_changed_id, self->trash_model);
  g_clear_signal_handler (&self->drives_changed_id, self->drives_model);
  self->trash_model = NULL;
  self->drives_model = NULL;

  g_clear_object (&self->menu_row);
  g_clear_object (&self->location);
  g_clear_pointer (&self->popover, gtk_widget_unparent);
  g_clear_pointer (&self->scroller, gtk_widget_unparent);
  self->list = NULL;
  self->trash_icon = NULL;
  g_clear_object (&self->actions);

  G_OBJECT_CLASS (dory_sidebar_parent_class)->dispose (object);
}

static void
dory_sidebar_class_init (DorySidebarClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->dispose = dory_sidebar_dispose;

  gtk_widget_class_set_layout_manager_type (widget_class, GTK_TYPE_BIN_LAYOUT);
  gtk_widget_class_set_css_name (widget_class, "dory-sidebar");

  signals[SIGNAL_OPEN_LOCATION] =
    g_signal_new ("open-location", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                  NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_FILE);
  signals[SIGNAL_OPEN_TRASH] =
    g_signal_new ("open-trash", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                  NULL, NULL, NULL, G_TYPE_NONE, 0);
}

/* Keep rows with an eject button as tall as the others. */
static void
install_css (GtkWidget *widget)
{
  static gboolean installed;

  if (installed)
    return;
  installed = TRUE;

  GtkCssProvider *provider = gtk_css_provider_new ();
  gtk_css_provider_load_from_string (provider,
                                     "dory-sidebar button.dory-eject {"
                                     "  min-height: 0; min-width: 0; padding: 2px 4px;"
                                     "  margin-top: -4px; margin-bottom: -4px; }");
  gtk_style_context_add_provider_for_display (gtk_widget_get_display (widget),
                                              GTK_STYLE_PROVIDER (provider),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref (provider);
}

static void
dory_sidebar_init (DorySidebar *self)
{
  install_css (GTK_WIDGET (self));

  self->scroller = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (self->scroller),
                                  GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_widget_set_parent (self->scroller, GTK_WIDGET (self));

  self->list = GTK_LIST_BOX (gtk_list_box_new ());
  gtk_widget_add_css_class (GTK_WIDGET (self->list), "navigation-sidebar");
  gtk_list_box_set_selection_mode (self->list, GTK_SELECTION_SINGLE);
  gtk_list_box_set_header_func (self->list, header_func, NULL, NULL);
  g_signal_connect (self->list, "row-activated", G_CALLBACK (row_activated_cb), self);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (self->scroller), GTK_WIDGET (self->list));

  /* Context menu. */
  self->actions = g_simple_action_group_new ();
  g_action_map_add_action_entries (G_ACTION_MAP (self->actions), action_entries,
                                   G_N_ELEMENTS (action_entries), self);
  gtk_widget_insert_action_group (GTK_WIDGET (self), "sidebar", G_ACTION_GROUP (self->actions));

  self->popover = gtk_popover_menu_new_from_model (NULL);
  gtk_popover_set_has_arrow (GTK_POPOVER (self->popover), FALSE);
  gtk_widget_set_halign (self->popover, GTK_ALIGN_START);
  gtk_widget_set_parent (self->popover, GTK_WIDGET (self));

  GtkGesture *click = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (click), GDK_BUTTON_SECONDARY);
  g_signal_connect (click, "pressed", G_CALLBACK (right_click_cb), self);
  gtk_widget_add_controller (GTK_WIDGET (self->list), GTK_EVENT_CONTROLLER (click));

  GtkEventController *keys = gtk_event_controller_key_new ();
  g_signal_connect (keys, "key-pressed", G_CALLBACK (key_pressed_cb), self);
  gtk_widget_add_controller (GTK_WIDGET (self->list), keys);

  /* Places. */
  add_places (self);
  self->trash_model = dory_trash_get_model ();
  self->trash_changed_id = g_signal_connect (self->trash_model, "items-changed",
                                             G_CALLBACK (trash_items_changed_cb), self);
  update_trash_icon (self);

  /* Bookmarks. */
  g_autofree char *path = bookmarks_path ();
  g_autoptr (GFile) file = g_file_new_for_path (path);
  self->bookmarks_monitor = g_file_monitor_file (file, G_FILE_MONITOR_NONE, NULL, NULL);
  if (self->bookmarks_monitor != NULL)
    g_signal_connect (self->bookmarks_monitor, "changed", G_CALLBACK (bookmarks_changed_cb), self);
  bookmarks_reload (self);

  /* Drives. */
  self->drives_model = dory_drives_get_model ();
  self->drives_changed_id = g_signal_connect (self->drives_model, "items-changed",
                                              G_CALLBACK (drives_items_changed_cb), self);
  guint n_drives = g_list_model_get_n_items (self->drives_model);
  if (n_drives > 0)
    drives_items_changed_cb (self->drives_model, 0, 0, n_drives, self);
}

DorySidebar *
dory_sidebar_new (void)
{
  return g_object_new (DORY_TYPE_SIDEBAR, NULL);
}

void
dory_sidebar_set_location (DorySidebar *self, GFile *location)
{
  g_return_if_fail (DORY_IS_SIDEBAR (self));
  g_return_if_fail (location == NULL || G_IS_FILE (location));

  g_set_object (&self->location, location);
  self->trash_selected = FALSE;
  sync_selection (self);
}

void
dory_sidebar_set_trash_selected (DorySidebar *self)
{
  g_return_if_fail (DORY_IS_SIDEBAR (self));

  self->trash_selected = TRUE;
  sync_selection (self);
}

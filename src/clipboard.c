/* clipboard.c: clipboard and drag-and-drop interoperable with other file
 * managers.  See clipboard.h. */
#include "config.h"

#include "clipboard.h"

#include <string.h>

#include "fileops-ui.h"
#include "gtk-util.h"
#include "util.h"

#define MIME_GNOME_COPIED "x-special/gnome-copied-files"
#define MIME_URI_LIST     "text/uri-list"
#define MIME_PORTAL       "application/vnd.portal.filetransfer"
#define MIME_TEXT_UTF8    "text/plain;charset=utf-8"
#define MIME_TEXT         "text/plain"

#define DATA_WATCHED "dory-clipboard-watched"
#define DATA_SERIAL  "dory-clipboard-serial"

#define DRAG_ICON_SIZE 32

/* Files cut by us that are still on the clipboard, and the provider that
 * carries them.  The set is emptied when the clipboard holds anything else. */
static GHashTable *cut_set;
static GdkContentProvider *cut_provider;

/* ------------------------------------------------------------------ */
/* Helpers                                                              */
/* ------------------------------------------------------------------ */

static GdkClipboard *
widget_clipboard (GtkWidget *widget)
{
  return gdk_display_get_clipboard (gtk_widget_get_display (widget));
}

/* Deep-copied GList of the local files in a GdkFileList. */
static GList *
file_list_to_glist (const GdkFileList *list)
{
  GSList *files = gdk_file_list_get_files ((GdkFileList *) list);
  GList *out = NULL;

  for (GSList *l = files; l; l = l->next)
    if (g_file_peek_path (l->data))
      out = g_list_prepend (out, g_object_ref (l->data));
  g_slist_free (files);
  return g_list_reverse (out);
}

static GdkFileList *
file_list_new (GList *files)
{
  g_autoptr (GPtrArray) array = g_ptr_array_new ();

  for (GList *l = files; l; l = l->next)
    g_ptr_array_add (array, l->data);
  return gdk_file_list_new_from_array ((GFile **) array->pdata, array->len);
}

static void
cut_set_clear (void)
{
  if (cut_set)
    g_hash_table_remove_all (cut_set);
  g_clear_object (&cut_provider);
}

static guint
clipboard_serial (GdkClipboard *clipboard)
{
  return GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (clipboard), DATA_SERIAL));
}

static void
on_clipboard_changed (GdkClipboard *clipboard, gpointer user_data)
{
  g_object_set_data (G_OBJECT (clipboard), DATA_SERIAL,
                     GUINT_TO_POINTER (clipboard_serial (clipboard) + 1));
  /* get_content() is NULL unless the content is ours and local. */
  if (cut_provider && gdk_clipboard_get_content (clipboard) != cut_provider)
    cut_set_clear ();
}

static void
clipboard_watch (GdkClipboard *clipboard)
{
  if (g_object_get_data (G_OBJECT (clipboard), DATA_WATCHED))
    return;
  g_object_set_data (G_OBJECT (clipboard), DATA_WATCHED, GINT_TO_POINTER (1));
  g_signal_connect (clipboard, "changed", G_CALLBACK (on_clipboard_changed), NULL);
}

/* ------------------------------------------------------------------ */
/* Copy / cut                                                           */
/* ------------------------------------------------------------------ */

static GdkContentProvider *
clipboard_provider_new (GList *files, gboolean cut)
{
  GString *gnome = g_string_new (cut ? "cut" : "copy");
  GString *text = g_string_new (NULL);
  g_autoptr (GBytes) gnome_bytes = NULL;
  g_autoptr (GBytes) text_bytes = NULL;
  GdkFileList *list = file_list_new (files);
  GdkContentProvider *providers[4];
  GdkContentProvider *provider;

  for (GList *l = files; l; l = l->next)
    {
      g_autofree char *uri = g_file_get_uri (l->data);
      const char *path = g_file_peek_path (l->data);

      g_string_append_c (gnome, '\n');
      g_string_append (gnome, uri);
      if (text->len > 0)
        g_string_append_c (text, '\n');
      g_string_append (text, path ? path : uri);
    }
  gnome_bytes = g_string_free_to_bytes (gnome);
  text_bytes = g_string_free_to_bytes (text);

  providers[0] = gdk_content_provider_new_for_bytes (MIME_GNOME_COPIED, gnome_bytes);
  providers[1] = gdk_content_provider_new_typed (GDK_TYPE_FILE_LIST, list);
  providers[2] = gdk_content_provider_new_for_bytes (MIME_TEXT_UTF8, text_bytes);
  providers[3] = gdk_content_provider_new_for_bytes (MIME_TEXT, text_bytes);
  provider = gdk_content_provider_new_union (providers, G_N_ELEMENTS (providers));
  g_boxed_free (GDK_TYPE_FILE_LIST, list);
  return provider;
}

static void
clipboard_set (GtkWidget *widget, GList *files, gboolean cut)
{
  GdkClipboard *clipboard = widget_clipboard (widget);
  g_autoptr (GdkContentProvider) provider = NULL;

  g_return_if_fail (files != NULL);

  clipboard_watch (clipboard);
  provider = clipboard_provider_new (files, cut);

  /* Update the cut state first: set_content() emits ::changed. */
  cut_set_clear ();
  if (cut)
    {
      if (!cut_set)
        cut_set = g_hash_table_new_full (g_file_hash, (GEqualFunc) g_file_equal,
                                         g_object_unref, NULL);
      for (GList *l = files; l; l = l->next)
        g_hash_table_add (cut_set, g_object_ref (l->data));
      cut_provider = g_object_ref (provider);
    }
  gdk_clipboard_set_content (clipboard, provider);
}

void
dory_clipboard_copy (GtkWidget *widget, GList *files)
{
  clipboard_set (widget, files, FALSE);
}

void
dory_clipboard_cut (GtkWidget *widget, GList *files)
{
  clipboard_set (widget, files, TRUE);
}

gboolean
dory_clipboard_is_cut (GFile *file)
{
  return cut_set && file && g_hash_table_contains (cut_set, file);
}

gboolean
dory_clipboard_has_files (GtkWidget *widget)
{
  GdkClipboard *clipboard = widget_clipboard (widget);
  GdkContentFormats *formats = gdk_clipboard_get_formats (clipboard);

  clipboard_watch (clipboard);
  return gdk_content_formats_contain_gtype (formats, GDK_TYPE_FILE_LIST)
         || gdk_content_formats_contain_mime_type (formats, MIME_GNOME_COPIED)
         || gdk_content_formats_contain_mime_type (formats, MIME_URI_LIST)
         || gdk_content_formats_contain_mime_type (formats, MIME_PORTAL);
}

/* ------------------------------------------------------------------ */
/* Paste                                                                */
/* ------------------------------------------------------------------ */

typedef struct
{
  GtkWidget *widget;
  GdkClipboard *clipboard;
  GFile *dest_dir;
  DoryPasteDoneFunc done;
  gpointer user_data;
  guint serial;       /* clipboard serial when the paste started */
  gboolean cut;
  GList *files;
} PasteData;

static void
paste_data_free (PasteData *data)
{
  g_object_unref (data->widget);
  g_object_unref (data->clipboard);
  g_object_unref (data->dest_dir);
  dory_file_list_free (data->files);
  g_free (data);
}

static void
paste_finish (PasteData *data, GList *created)
{
  if (data->done)
    data->done (created, data->user_data);
  paste_data_free (data);
}

static void
paste_fileops_done (GList *created, gboolean success, gpointer user_data)
{
  PasteData *data = user_data;

  /* A finished cut is spent; leave the clipboard alone if it changed. */
  if (success && data->cut && clipboard_serial (data->clipboard) == data->serial)
    gdk_clipboard_set_content (data->clipboard, NULL);
  paste_finish (data, created);
}

static void
paste_run (PasteData *data)
{
  GtkWindow *parent = dory_widget_get_window (data->widget);

  if (data->cut)
    {
      /* Moving a file into the folder it is in does nothing: drop those so
       * cut + paste in the same folder keeps the clipboard. */
      GList *l = data->files;
      while (l)
        {
          GList *next = l->next;
          g_autoptr (GFile) parent_dir = g_file_get_parent (l->data);
          if (parent_dir && g_file_equal (parent_dir, data->dest_dir))
            {
              g_object_unref (l->data);
              data->files = g_list_delete_link (data->files, l);
            }
          l = next;
        }
      if (!data->files)
        {
          paste_finish (data, NULL);
          return;
        }
      dory_fileops_move (parent, data->files, data->dest_dir, paste_fileops_done, data);
    }
  else
    dory_fileops_copy (parent, data->files, data->dest_dir, paste_fileops_done, data);
}

/* "copy\nfile:///a\nfile:///b" -> files; FALSE when malformed or empty. */
static gboolean
parse_gnome_copied (const char *text, gboolean *cut, GList **files)
{
  g_auto (GStrv) lines = g_strsplit (text, "\n", -1);
  gboolean have_op = FALSE;
  GList *out = NULL;

  for (char **p = lines; *p; p++)
    {
      char *line = g_strstrip (*p);

      if (*line == '\0' || *line == '#')
        continue;
      if (!have_op)
        {
          if (strcmp (line, "copy") == 0)
            *cut = FALSE;
          else if (strcmp (line, "cut") == 0)
            *cut = TRUE;
          else
            break;
          have_op = TRUE;
          continue;
        }

      GFile *file = NULL;
      if (g_uri_peek_scheme (line))
        file = g_file_new_for_uri (line);
      else if (g_path_is_absolute (line))
        file = g_file_new_for_path (line);
      if (file && g_file_peek_path (file))
        out = g_list_prepend (out, file);
      else
        g_clear_object (&file);
    }

  *files = g_list_reverse (out);
  return have_op && *files != NULL;
}

/* Every non-empty line is an absolute path or file:// URI of an existing
 * file; anything else means the text is not a file list. */
static GList *
parse_text_paths (const char *text)
{
  g_auto (GStrv) lines = g_strsplit (text, "\n", -1);
  GList *out = NULL;

  for (char **p = lines; *p; p++)
    {
      char *line = g_strstrip (*p);
      GFile *file = NULL;

      if (*line == '\0')
        continue;
      if (g_ascii_strncasecmp (line, "file://", 7) == 0)
        file = g_file_new_for_uri (line);
      else if (g_path_is_absolute (line))
        file = g_file_new_for_path (line);

      if (!file || !g_file_peek_path (file) || !g_file_query_exists (file, NULL))
        {
          g_clear_object (&file);
          dory_file_list_free (out);
          return NULL;
        }
      out = g_list_prepend (out, file);
    }
  return g_list_reverse (out);
}

static gboolean
paste_finish_idle (gpointer user_data)
{
  paste_finish (user_data, NULL);
  return G_SOURCE_REMOVE;
}

static void
parse_text_thread (GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable)
{
  g_task_return_pointer (task, parse_text_paths (task_data),
                         (GDestroyNotify) dory_file_list_free);
}

static void
on_text_parsed (GObject *source, GAsyncResult *result, gpointer user_data)
{
  PasteData *data = user_data;

  data->files = g_task_propagate_pointer (G_TASK (result), NULL);
  if (!data->files)
    {
      paste_finish (data, NULL);
      return;
    }
  data->cut = FALSE;
  paste_run (data);
}

static void
on_read_text (GObject *source, GAsyncResult *result, gpointer user_data)
{
  PasteData *data = user_data;
  char *text = gdk_clipboard_read_text_finish (GDK_CLIPBOARD (source), result, NULL);

  if (!text)
    {
      paste_finish (data, NULL);
      return;
    }

  /* The existence checks stat every line; keep them off the main thread so
   * a hung network mount cannot freeze the window. */
  g_autoptr (GTask) task = g_task_new (NULL, NULL, on_text_parsed, data);
  g_task_set_source_tag (task, on_read_text);
  g_task_set_task_data (task, text, g_free);
  g_task_run_in_thread (task, parse_text_thread);
}

static void
paste_try_text (PasteData *data)
{
  GdkContentFormats *formats = gdk_clipboard_get_formats (data->clipboard);

  if (!gdk_content_formats_contain_gtype (formats, G_TYPE_STRING)
      && !gdk_content_formats_contain_mime_type (formats, MIME_TEXT_UTF8)
      && !gdk_content_formats_contain_mime_type (formats, MIME_TEXT))
    {
      /* Reachable straight from dory_clipboard_paste(): finish from the
       * main loop so done never runs inside the caller. */
      g_idle_add (paste_finish_idle, data);
      return;
    }
  gdk_clipboard_read_text_async (data->clipboard, NULL, on_read_text, data);
}

static void
on_read_file_list (GObject *source, GAsyncResult *result, gpointer user_data)
{
  PasteData *data = user_data;
  const GValue *value = gdk_clipboard_read_value_finish (GDK_CLIPBOARD (source), result, NULL);

  if (value && G_VALUE_HOLDS (value, GDK_TYPE_FILE_LIST) && g_value_get_boxed (value))
    data->files = file_list_to_glist (g_value_get_boxed (value));
  if (!data->files)
    {
      paste_try_text (data);
      return;
    }
  data->cut = FALSE;
  paste_run (data);
}

static void
paste_try_file_list (PasteData *data)
{
  g_autoptr (GdkContentFormats) formats =
    gdk_content_formats_union_deserialize_gtypes (
      gdk_content_formats_ref (gdk_clipboard_get_formats (data->clipboard)));

  if (!gdk_content_formats_contain_gtype (formats, GDK_TYPE_FILE_LIST))
    {
      paste_try_text (data);
      return;
    }
  gdk_clipboard_read_value_async (data->clipboard, GDK_TYPE_FILE_LIST, G_PRIORITY_DEFAULT,
                                  NULL, on_read_file_list, data);
}

static void
on_gnome_spliced (GObject *source, GAsyncResult *result, gpointer user_data)
{
  PasteData *data = user_data;
  GMemoryOutputStream *out = G_MEMORY_OUTPUT_STREAM (source);
  g_autofree char *text = NULL;
  gboolean cut = FALSE;
  GList *files = NULL;

  if (g_output_stream_splice_finish (G_OUTPUT_STREAM (out), result, NULL) >= 0)
    text = g_strndup (g_memory_output_stream_get_data (out),
                      g_memory_output_stream_get_data_size (out));
  g_object_unref (out);

  if (text && parse_gnome_copied (text, &cut, &files))
    {
      data->files = files;
      data->cut = cut;
      paste_run (data);
      return;
    }
  dory_file_list_free (files);
  paste_try_file_list (data);
}

static void
on_read_gnome (GObject *source, GAsyncResult *result, gpointer user_data)
{
  PasteData *data = user_data;
  g_autoptr (GInputStream) stream =
    gdk_clipboard_read_finish (GDK_CLIPBOARD (source), result, NULL, NULL);
  GOutputStream *out;

  if (!stream)
    {
      paste_try_file_list (data);
      return;
    }
  out = g_memory_output_stream_new_resizable ();
  g_output_stream_splice_async (out, stream,
                                G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE
                                | G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
                                G_PRIORITY_DEFAULT, NULL, on_gnome_spliced, data);
}

void
dory_clipboard_paste (GtkWidget *widget, GFile *dest_dir,
                      DoryPasteDoneFunc done, gpointer user_data)
{
  static const char *const gnome_mimes[] = { MIME_GNOME_COPIED, NULL };
  GdkClipboard *clipboard = widget_clipboard (widget);
  PasteData *data = g_new0 (PasteData, 1);

  clipboard_watch (clipboard);
  data->widget = g_object_ref (widget);
  data->clipboard = g_object_ref (clipboard);
  data->dest_dir = g_object_ref (dest_dir);
  data->done = done;
  data->user_data = user_data;
  data->serial = clipboard_serial (clipboard);

  if (gdk_content_formats_contain_mime_type (gdk_clipboard_get_formats (clipboard),
                                             MIME_GNOME_COPIED))
    gdk_clipboard_read_async (clipboard, (const char **) gnome_mimes, G_PRIORITY_DEFAULT,
                              NULL, on_read_gnome, data);
  else
    paste_try_file_list (data);
}

/* ------------------------------------------------------------------ */
/* Drag source                                                          */
/* ------------------------------------------------------------------ */

typedef struct
{
  DoryDndFilesFunc func;
  gpointer user_data;
} DragSourceData;

static GdkContentProvider *
on_drag_prepare (GtkDragSource *source, double x, double y, gpointer user_data)
{
  DragSourceData *data = user_data;
  GtkWidget *widget = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (source));
  gboolean is_dir = FALSE;
  GList *files = data->func (widget, x, y, &is_dir, data->user_data);
  g_autoptr (GtkIconPaintable) icon = NULL;
  GdkFileList *list;
  GdkContentProvider *provider;

  if (!files)
    return NULL;

  icon = gtk_icon_theme_lookup_icon (gtk_icon_theme_get_for_display (gtk_widget_get_display (widget)),
                                     is_dir ? "folder" : "text-x-generic", NULL,
                                     DRAG_ICON_SIZE, gtk_widget_get_scale_factor (widget),
                                     gtk_widget_get_direction (widget), 0);
  gtk_drag_source_set_icon (source, GDK_PAINTABLE (icon), 0, 0);

  list = file_list_new (files);
  provider = gdk_content_provider_new_typed (GDK_TYPE_FILE_LIST, list);
  g_boxed_free (GDK_TYPE_FILE_LIST, list);
  dory_file_list_free (files);
  return provider;
}

void
dory_dnd_add_drag_source (GtkWidget *widget, DoryDndFilesFunc func, gpointer user_data)
{
  GtkDragSource *source = gtk_drag_source_new ();
  DragSourceData *data = g_new0 (DragSourceData, 1);

  data->func = func;
  data->user_data = user_data;
  gtk_drag_source_set_actions (source, GDK_ACTION_COPY | GDK_ACTION_MOVE);
  g_signal_connect_data (source, "prepare", G_CALLBACK (on_drag_prepare), data,
                         (GClosureNotify) (void (*) (void)) g_free, 0);
  gtk_widget_add_controller (widget, GTK_EVENT_CONTROLLER (source));
  /* Lets a view find out whether a press landed on something draggable. */
  g_object_set_data (G_OBJECT (widget), "dory-drag-source", source);
}

/* ------------------------------------------------------------------ */
/* Drop target                                                          */
/* ------------------------------------------------------------------ */

typedef struct
{
  DoryDndDestFunc func;
  DoryPasteDoneFunc done;
  gpointer user_data;

  /* Per-drag cache, reset on ::enter.  @drop is only compared, never used. */
  GdkDrop *drop;
  gboolean src_known;
  char *src_fs;       /* id::filesystem shared by all sources, NULL if mixed */
  GFile *dest;
  char *dest_fs;
} DropData;

static void
drop_data_reset (DropData *data)
{
  data->drop = NULL;
  data->src_known = FALSE;
  g_clear_pointer (&data->src_fs, g_free);
  g_clear_object (&data->dest);
  g_clear_pointer (&data->dest_fs, g_free);
}

static void
drop_data_free (gpointer user_data, GClosure *closure)
{
  DropData *data = user_data;

  drop_data_reset (data);
  g_free (data);
}

static char *
query_filesystem (GFile *file)
{
  g_autoptr (GFileInfo) info = g_file_query_info (file, G_FILE_ATTRIBUTE_ID_FILESYSTEM,
                                                  G_FILE_QUERY_INFO_NONE, NULL, NULL);
  const char *fs = info ? g_file_info_get_attribute_string (info, G_FILE_ATTRIBUTE_ID_FILESYSTEM) : NULL;

  return g_strdup (fs);
}

static gboolean
same_filesystem (DropData *data, GdkDrop *drop, GList *files, GFile *dest)
{
  if (data->drop != drop)
    {
      drop_data_reset (data);
      data->drop = drop;
    }
  if (!data->src_known)
    {
      data->src_known = TRUE;
      for (GList *l = files; l; l = l->next)
        {
          g_autofree char *fs = query_filesystem (l->data);
          if (!fs || (data->src_fs && strcmp (fs, data->src_fs) != 0))
            {
              g_clear_pointer (&data->src_fs, g_free);
              break;
            }
          if (!data->src_fs)
            data->src_fs = g_steal_pointer (&fs);
        }
    }
  if (!data->dest || !g_file_equal (data->dest, dest))
    {
      g_set_object (&data->dest, dest);
      g_free (data->dest_fs);
      data->dest_fs = query_filesystem (dest);
    }
  return data->src_fs && data->dest_fs && strcmp (data->src_fs, data->dest_fs) == 0;
}

static GdkModifierType
current_modifiers (GtkDropTarget *target)
{
  GtkEventController *controller = GTK_EVENT_CONTROLLER (target);
  GtkWidget *widget = gtk_event_controller_get_widget (controller);
  GdkSeat *seat = gdk_display_get_default_seat (gtk_widget_get_display (widget));
  GdkDevice *keyboard = seat ? gdk_seat_get_keyboard (seat) : NULL;
  GdkModifierType state = gtk_event_controller_get_current_event_state (controller);

  if (keyboard)
    state |= gdk_device_get_modifier_state (keyboard);
  return state;
}

/* Whether @action of @files into @dest makes sense. */
static gboolean
drop_allowed (GList *files, GFile *dest, GdkDragAction action)
{
  gboolean all_in_dest = TRUE;

  for (GList *l = files; l; l = l->next)
    {
      g_autoptr (GFile) parent = g_file_get_parent (l->data);

      /* A folder onto itself or into its own descendant. */
      if (dory_file_is_inside (dest, l->data))
        return FALSE;
      if (!parent || !g_file_equal (parent, dest))
        all_in_dest = FALSE;
    }
  return !(action == GDK_ACTION_MOVE && all_in_dest);
}

/* The action for dropping @value at @x/@y, or 0 to refuse.  @dest_out gets
 * the destination folder.  @value may be NULL while it is still loading. */
static GdkDragAction
drop_choose_action (GtkDropTarget *target, DropData *data, const GValue *value,
                    double x, double y, GFile **dest_out, GList **files_out)
{
  GtkWidget *widget = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (target));
  GdkDrop *drop = gtk_drop_target_get_current_drop (target);
  GdkModifierType state = current_modifiers (target);
  g_autoptr (GFile) dest = data->func (widget, x, y, data->user_data);
  GList *files = NULL;
  GdkDragAction action;

  if (!dest)
    return 0;
  if (value && G_VALUE_HOLDS (value, GDK_TYPE_FILE_LIST) && g_value_get_boxed (value))
    files = file_list_to_glist (g_value_get_boxed (value));

  if (!files)
    {
      /* Not loaded yet (or nothing local): provisional answer. */
      if (value)
        return 0;
      return (state & GDK_SHIFT_MASK) ? GDK_ACTION_MOVE : GDK_ACTION_COPY;
    }

  if (state & GDK_SHIFT_MASK)
    action = GDK_ACTION_MOVE;
  else if (state & GDK_CONTROL_MASK)
    action = GDK_ACTION_COPY;
  else if (same_filesystem (data, drop, files, dest))
    action = GDK_ACTION_MOVE;
  else
    action = GDK_ACTION_COPY;

  if (!drop_allowed (files, dest, action))
    action = 0;

  if (action && dest_out)
    *dest_out = g_steal_pointer (&dest);
  if (action && files_out)
    *files_out = g_steal_pointer (&files);
  dory_file_list_free (files);
  return action;
}

static GdkDragAction
on_drop_enter (GtkDropTarget *target, double x, double y, gpointer user_data)
{
  DropData *data = user_data;

  drop_data_reset (data);
  data->drop = gtk_drop_target_get_current_drop (target);
  return drop_choose_action (target, data, gtk_drop_target_get_value (target), x, y, NULL, NULL);
}

static GdkDragAction
on_drop_motion (GtkDropTarget *target, double x, double y, gpointer user_data)
{
  return drop_choose_action (target, user_data, gtk_drop_target_get_value (target),
                             x, y, NULL, NULL);
}

typedef struct
{
  GtkWidget *widget;
  DoryPasteDoneFunc done;
  gpointer user_data;
} DropOp;

static void
drop_fileops_done (GList *created, gboolean success, gpointer user_data)
{
  DropOp *op = user_data;

  /* The caller's data belongs to the widget's owner: skip the callback once
   * the widget has left its window. */
  if (op->done && gtk_widget_get_root (op->widget))
    op->done (created, op->user_data);
  g_object_unref (op->widget);
  g_free (op);
}

static gboolean
on_drop (GtkDropTarget *target, const GValue *value, double x, double y, gpointer user_data)
{
  DropData *data = user_data;
  GtkWidget *widget = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (target));
  GdkDrop *drop = gtk_drop_target_get_current_drop (target);
  g_autoptr (GFile) dest = NULL;
  GList *files = NULL;
  GdkDragAction action = drop_choose_action (target, data, value, x, y, &dest, &files);
  GdkDragAction negotiated = drop ? gdk_drop_get_actions (drop) : 0;
  DropOp *op;

  /* When the compositor settled on one action (modifiers), honour it. */
  if (action && (negotiated == GDK_ACTION_COPY || negotiated == GDK_ACTION_MOVE)
      && negotiated != action)
    {
      action = negotiated;
      if (!drop_allowed (files, dest, action))
        action = 0;
    }
  drop_data_reset (data);
  if (!action)
    {
      dory_file_list_free (files);
      return FALSE;
    }

  op = g_new0 (DropOp, 1);
  op->widget = g_object_ref (widget);
  op->done = data->done;
  op->user_data = data->user_data;
  if (action == GDK_ACTION_MOVE)
    dory_fileops_move (dory_widget_get_window (widget), files, dest, drop_fileops_done, op);
  else
    dory_fileops_copy (dory_widget_get_window (widget), files, dest, drop_fileops_done, op);
  dory_file_list_free (files);
  return TRUE;
}

static void
on_drop_leave (GtkDropTarget *target, gpointer user_data)
{
  drop_data_reset (user_data);
}

void
dory_dnd_add_drop_target (GtkWidget *widget, DoryDndDestFunc func,
                          DoryPasteDoneFunc done, gpointer user_data)
{
  GtkDropTarget *target = gtk_drop_target_new (GDK_TYPE_FILE_LIST,
                                               GDK_ACTION_COPY | GDK_ACTION_MOVE);
  DropData *data = g_new0 (DropData, 1);

  data->func = func;
  data->done = done;
  data->user_data = user_data;
  /* Preloading lets ::motion look at the files to pick copy or move. */
  gtk_drop_target_set_preload (target, TRUE);
  g_signal_connect_data (target, "enter", G_CALLBACK (on_drop_enter), data, drop_data_free, 0);
  g_signal_connect (target, "motion", G_CALLBACK (on_drop_motion), data);
  g_signal_connect (target, "leave", G_CALLBACK (on_drop_leave), data);
  g_signal_connect (target, "drop", G_CALLBACK (on_drop), data);
  gtk_widget_add_controller (widget, GTK_EVENT_CONTROLLER (target));
}

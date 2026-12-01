/* trash.c: trash listing and restore without gvfs.
 *
 * Trash directories: $XDG_DATA_HOME/Trash and, for every mounted
 * non-system filesystem, $topdir/.Trash/$uid (sticky .Trash) and
 * $topdir/.Trash-$uid.  The model is rebuilt in a thread (debounced) when an
 * info/ or files/ directory or the mount table changes, and diffed into the
 * GListStore so unchanged items keep their GFileInfo.
 */
#include "trash.h"

#include "fileops.h"
#include "util.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <gio/gunixmounts.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define RESCAN_DEBOUNCE_MS 200
#define RM_BATCH           256
#define TRASHINFO_SUFFIX   ".trashinfo"

/* ---- trash directories -------------------------------------------------- */

typedef struct
{
  char *path;   /* the trash directory (contains files/ and info/) */
  char *topdir; /* mount point for a topdir trash, NULL for the home trash */
} TrashDirSpec;

static void
trash_dir_spec_free (gpointer data)
{
  TrashDirSpec *spec = data;
  g_free (spec->path);
  g_free (spec->topdir);
  g_free (spec);
}

static void
add_spec (GPtrArray *specs, char *path, const char *topdir)
{
  for (guint i = 0; i < specs->len; i++)
    {
      TrashDirSpec *other = specs->pdata[i];
      if (strcmp (other->path, path) == 0)
        {
          g_free (path);
          return;
        }
    }

  TrashDirSpec *spec = g_new0 (TrashDirSpec, 1);
  spec->path = path;
  spec->topdir = g_strdup (topdir);
  g_ptr_array_add (specs, spec);
}

/* A real directory (not a symlink) owned by @uid. */
static gboolean
is_own_dir (const char *path, uid_t uid)
{
  GStatBuf st;
  return g_lstat (path, &st) == 0 && S_ISDIR (st.st_mode) && st.st_uid == uid;
}

/* Every trash directory to show, home trash first.  Thread safe. */
static GPtrArray *
collect_trash_dirs (void)
{
  GPtrArray *specs = g_ptr_array_new_with_free_func (trash_dir_spec_free);
  uid_t uid = getuid ();
  g_autofree char *uid_str = g_strdup_printf ("%u", (unsigned) uid);
  g_autofree char *dot_trash_uid = g_strdup_printf (".Trash-%u", (unsigned) uid);

  add_spec (specs, g_build_filename (g_get_user_data_dir (), "Trash", NULL), NULL);

  GList *mounts = g_unix_mounts_get (NULL);
  for (GList *l = mounts; l != NULL; l = l->next)
    {
      GUnixMountEntry *mount = l->data;
      if (g_unix_mount_is_system_internal (mount))
        continue;

      const char *top = g_unix_mount_get_mount_path (mount);
      if (top == NULL || top[0] != '/')
        continue;

      /* $topdir/.Trash/$uid: .Trash must be a real directory with the
       * sticky bit (spec), the per-user directory a real one too. */
      g_autofree char *shared = g_build_filename (top, ".Trash", NULL);
      GStatBuf st;
      if (g_lstat (shared, &st) == 0 && S_ISDIR (st.st_mode) && (st.st_mode & S_ISVTX) != 0)
        {
          char *path = g_build_filename (shared, uid_str, NULL);
          if (is_own_dir (path, uid))
            add_spec (specs, path, top);
          else
            g_free (path);
        }

      char *path = g_build_filename (top, dot_trash_uid, NULL);
      if (is_own_dir (path, uid))
        add_spec (specs, path, top);
      else
        g_free (path);
    }
  g_list_free_full (mounts, (GDestroyNotify) g_unix_mount_free);

  return specs;
}

/* ---- scanning ----------------------------------------------------------- */

static char *
orig_path_from_trashinfo (const char *value, const char *topdir)
{
  g_autofree char *unescaped = g_uri_unescape_string (value, NULL);
  const char *path = unescaped != NULL ? unescaped : value;

  if (g_path_is_absolute (path))
    return g_canonicalize_filename (path, NULL);
  return g_canonicalize_filename (path, topdir != NULL ? topdir : "/");
}

/* The GFileInfo for one .trashinfo, or NULL when it is broken or its files/
 * entry is gone. */
static GFileInfo *
trash_item_load (TrashDirSpec *spec,
                 const char   *info_dir,
                 const char   *files_dir,
                 const char   *info_name)
{
  g_autofree char *info_path = g_build_filename (info_dir, info_name, NULL);
  g_autofree char *base = g_strndup (info_name, strlen (info_name) - strlen (TRASHINFO_SUFFIX));
  g_autofree char *files_path = g_build_filename (files_dir, base, NULL);
  g_autoptr (GKeyFile) keyfile = g_key_file_new ();

  if (base[0] == '\0' || !g_key_file_load_from_file (keyfile, info_path, G_KEY_FILE_NONE, NULL))
    return NULL;

  g_autofree char *path = g_key_file_get_value (keyfile, "Trash Info", "Path", NULL);
  if (path == NULL || path[0] == '\0')
    return NULL;
  g_autofree char *date = g_key_file_get_value (keyfile, "Trash Info", "DeletionDate", NULL);

  g_autoptr (GFile) file = g_file_new_for_path (files_path);
  g_autoptr (GFileInfo) info = g_file_query_info (file, DORY_FILE_ATTRIBUTES,
                                                  G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                                  NULL, NULL);
  if (info == NULL)
    return NULL;

  g_autofree char *orig = orig_path_from_trashinfo (path, spec->topdir);
  g_autofree char *orig_base = g_path_get_basename (orig);
  g_autofree char *display = g_filename_display_name (orig_base);

  g_file_info_set_display_name (info, display);
  g_file_info_set_edit_name (info, display);
  dory_info_set_file (info, file);
  g_file_info_set_attribute_string (info, DORY_ATTR_TRASH_ORIG_PATH, orig);
  g_file_info_set_attribute_string (info, DORY_ATTR_TRASH_DELETION_DATE, date != NULL ? date : "");
  g_file_info_set_attribute_string (info, DORY_ATTR_TRASH_INFO_PATH, info_path);

  return g_steal_pointer (&info);
}

static void
scan_trash_dir (TrashDirSpec *spec, GPtrArray *infos, GCancellable *cancellable)
{
  g_autofree char *info_dir = g_build_filename (spec->path, "info", NULL);
  g_autofree char *files_dir = g_build_filename (spec->path, "files", NULL);
  g_autoptr (GDir) dir = g_dir_open (info_dir, 0, NULL);
  const char *name;

  if (dir == NULL)
    return;

  while ((name = g_dir_read_name (dir)) != NULL)
    {
      if (g_cancellable_is_cancelled (cancellable))
        return;
      if (!g_str_has_suffix (name, TRASHINFO_SUFFIX))
        continue;

      GFileInfo *info = trash_item_load (spec, info_dir, files_dir, name);
      if (info != NULL)
        g_ptr_array_add (infos, info);
    }
}

typedef struct
{
  GPtrArray *dirs;  /* TrashDirSpec* */
  GPtrArray *infos; /* GFileInfo* */
} ScanResult;

static void
scan_result_free (gpointer data)
{
  ScanResult *scan = data;
  g_clear_pointer (&scan->dirs, g_ptr_array_unref);
  g_clear_pointer (&scan->infos, g_ptr_array_unref);
  g_free (scan);
}

static void
scan_thread (GTask        *task,
             gpointer      source_object,
             gpointer      task_data,
             GCancellable *cancellable)
{
  ScanResult *scan = g_new0 (ScanResult, 1);
  scan->dirs = collect_trash_dirs ();
  scan->infos = g_ptr_array_new_with_free_func (g_object_unref);

  for (guint i = 0; i < scan->dirs->len; i++)
    scan_trash_dir (scan->dirs->pdata[i], scan->infos, cancellable);

  g_task_return_pointer (task, scan, scan_result_free);
}

/* ---- the model ---------------------------------------------------------- */

typedef struct
{
  TrashDirSpec spec;
  GFileMonitor *info_monitor;
  GFileMonitor *files_monitor;
} TrashDir;

static struct
{
  GListStore *store;
  GHashTable *dirs; /* path -> TrashDir* */
  GUnixMountMonitor *mount_monitor;
  guint debounce_id;
  gboolean scanning;
  gboolean scan_pending;
} trash;

static void trash_rescan (void);

static void
trash_dir_free (gpointer data)
{
  TrashDir *dir = data;

  if (dir->info_monitor != NULL)
    {
      g_signal_handlers_disconnect_by_data (dir->info_monitor, dir);
      g_file_monitor_cancel (dir->info_monitor);
      g_object_unref (dir->info_monitor);
    }
  if (dir->files_monitor != NULL)
    {
      g_signal_handlers_disconnect_by_data (dir->files_monitor, dir);
      g_file_monitor_cancel (dir->files_monitor);
      g_object_unref (dir->files_monitor);
    }
  g_free (dir->spec.path);
  g_free (dir->spec.topdir);
  g_free (dir);
}

static gboolean
debounce_cb (gpointer user_data)
{
  trash.debounce_id = 0;
  trash_rescan ();
  return G_SOURCE_REMOVE;
}

static void
trash_schedule_rescan (void)
{
  if (trash.store == NULL)
    return;
  if (trash.debounce_id != 0)
    g_source_remove (trash.debounce_id);
  trash.debounce_id = g_timeout_add (RESCAN_DEBOUNCE_MS, debounce_cb, NULL);
}

static void
dir_changed_cb (GFileMonitor     *monitor,
                GFile            *file,
                GFile            *other_file,
                GFileMonitorEvent event,
                gpointer          user_data)
{
  switch (event)
    {
    case G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT:
    case G_FILE_MONITOR_EVENT_DELETED:
    case G_FILE_MONITOR_EVENT_CREATED:
    case G_FILE_MONITOR_EVENT_MOVED_IN:
    case G_FILE_MONITOR_EVENT_MOVED_OUT:
    case G_FILE_MONITOR_EVENT_RENAMED:
    case G_FILE_MONITOR_EVENT_UNMOUNTED:
      trash_schedule_rescan ();
      break;
    case G_FILE_MONITOR_EVENT_CHANGED:
    case G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED:
    case G_FILE_MONITOR_EVENT_PRE_UNMOUNT:
    case G_FILE_MONITOR_EVENT_MOVED:
    default:
      break;
    }
}

static GFileMonitor *
monitor_subdir (TrashDir *dir, const char *name)
{
  g_autofree char *path = g_build_filename (dir->spec.path, name, NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GError) error = NULL;

  /* GLib's inotify backend also handles a directory that does not exist
   * yet (an empty home trash). */
  GFileMonitor *monitor = g_file_monitor_directory (file, G_FILE_MONITOR_WATCH_MOVES, NULL, &error);
  if (monitor == NULL)
    {
      g_debug ("Cannot monitor %s: %s", path, error->message);
      return NULL;
    }
  g_signal_connect (monitor, "changed", G_CALLBACK (dir_changed_cb), dir);
  return monitor;
}

static void
sync_dirs (GPtrArray *specs)
{
  g_autoptr (GHashTable) keep = g_hash_table_new (g_str_hash, g_str_equal);

  for (guint i = 0; i < specs->len; i++)
    {
      TrashDirSpec *spec = specs->pdata[i];
      g_hash_table_add (keep, spec->path);
      if (g_hash_table_contains (trash.dirs, spec->path))
        continue;

      TrashDir *dir = g_new0 (TrashDir, 1);
      dir->spec.path = g_strdup (spec->path);
      dir->spec.topdir = g_strdup (spec->topdir);
      dir->info_monitor = monitor_subdir (dir, "info");
      dir->files_monitor = monitor_subdir (dir, "files");
      g_hash_table_insert (trash.dirs, dir->spec.path, dir);
    }

  GHashTableIter iter;
  gpointer key;
  g_hash_table_iter_init (&iter, trash.dirs);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    if (!g_hash_table_contains (keep, key))
      g_hash_table_iter_remove (&iter);
}

static const char *
info_get_info_path (GFileInfo *info)
{
  return g_file_info_get_attribute_string (info, DORY_ATTR_TRASH_INFO_PATH);
}

static gboolean
info_same (GFileInfo *a, GFileInfo *b)
{
  static const char * const string_attrs[] = {
    DORY_ATTR_TRASH_ORIG_PATH,
    DORY_ATTR_TRASH_DELETION_DATE,
    G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME,
  };

  for (guint i = 0; i < G_N_ELEMENTS (string_attrs); i++)
    if (g_strcmp0 (g_file_info_get_attribute_string (a, string_attrs[i]),
                   g_file_info_get_attribute_string (b, string_attrs[i])) != 0)
      return FALSE;

  return g_file_info_get_attribute_uint32 (a, G_FILE_ATTRIBUTE_STANDARD_TYPE)
           == g_file_info_get_attribute_uint32 (b, G_FILE_ATTRIBUTE_STANDARD_TYPE)
         && g_file_info_get_attribute_uint64 (a, G_FILE_ATTRIBUTE_STANDARD_SIZE)
           == g_file_info_get_attribute_uint64 (b, G_FILE_ATTRIBUTE_STANDARD_SIZE)
         && g_file_info_get_attribute_uint64 (a, G_FILE_ATTRIBUTE_TIME_MODIFIED)
           == g_file_info_get_attribute_uint64 (b, G_FILE_ATTRIBUTE_TIME_MODIFIED)
         && g_file_info_get_attribute_uint32 (a, G_FILE_ATTRIBUTE_UNIX_MODE)
           == g_file_info_get_attribute_uint32 (b, G_FILE_ATTRIBUTE_UNIX_MODE);
}

/* Bring the store in line with @fresh: unchanged items keep their object
 * and position, changed ones are replaced in place, new ones appended.  The
 * difference is applied as a single splice. */
static void
store_update (GPtrArray *fresh)
{
  GListModel *model = G_LIST_MODEL (trash.store);
  guint n_old = g_list_model_get_n_items (model);
  g_autoptr (GHashTable) by_path = g_hash_table_new (g_str_hash, g_str_equal);
  g_autoptr (GHashTable) used = g_hash_table_new (g_str_hash, g_str_equal);
  g_autoptr (GPtrArray) old = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr (GPtrArray) result = g_ptr_array_new ();

  for (guint i = 0; i < fresh->len; i++)
    {
      const char *path = info_get_info_path (fresh->pdata[i]);
      if (path != NULL)
        g_hash_table_insert (by_path, (gpointer) path, fresh->pdata[i]);
    }

  for (guint i = 0; i < n_old; i++)
    {
      GFileInfo *item = g_list_model_get_item (model, i);
      const char *path = info_get_info_path (item);
      GFileInfo *update = path != NULL ? g_hash_table_lookup (by_path, path) : NULL;

      g_ptr_array_add (old, item);
      if (update == NULL)
        continue;
      g_hash_table_add (used, (gpointer) path);
      g_ptr_array_add (result, info_same (item, update) ? item : update);
    }

  for (guint i = 0; i < fresh->len; i++)
    {
      const char *path = info_get_info_path (fresh->pdata[i]);
      if (path != NULL && !g_hash_table_contains (used, path))
        {
          g_hash_table_add (used, (gpointer) path);
          g_ptr_array_add (result, fresh->pdata[i]);
        }
    }

  guint n_new = result->len;
  guint prefix = 0, suffix = 0;
  while (prefix < n_old && prefix < n_new && old->pdata[prefix] == result->pdata[prefix])
    prefix++;
  while (suffix < n_old - prefix && suffix < n_new - prefix
         && old->pdata[n_old - 1 - suffix] == result->pdata[n_new - 1 - suffix])
    suffix++;

  guint removed = n_old - prefix - suffix;
  guint added = n_new - prefix - suffix;
  if (removed == 0 && added == 0)
    return;

  g_list_store_splice (trash.store, prefix, removed, result->pdata + prefix, added);
}

static void
scan_done_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  ScanResult *scan = g_task_propagate_pointer (G_TASK (result), NULL);

  trash.scanning = FALSE;

  if (scan != NULL)
    {
      sync_dirs (scan->dirs);
      store_update (scan->infos);
      scan_result_free (scan);
    }

  if (trash.scan_pending)
    {
      trash.scan_pending = FALSE;
      trash_rescan ();
    }
}

static void
trash_rescan (void)
{
  if (trash.scanning)
    {
      trash.scan_pending = TRUE;
      return;
    }

  trash.scanning = TRUE;
  g_autoptr (GTask) task = g_task_new (NULL, NULL, scan_done_cb, NULL);
  g_task_set_source_tag (task, trash_rescan);
  g_task_run_in_thread (task, scan_thread);
}

static void
mounts_changed_cb (GUnixMountMonitor *monitor, gpointer user_data)
{
  trash_schedule_rescan ();
}

GListModel *
dory_trash_get_model (void)
{
  if (trash.store == NULL)
    {
      trash.store = g_list_store_new (G_TYPE_FILE_INFO);
      trash.dirs = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, trash_dir_free);
      trash.mount_monitor = g_unix_mount_monitor_get ();
      g_signal_connect (trash.mount_monitor, "mounts-changed", G_CALLBACK (mounts_changed_cb), NULL);
      trash_rescan ();
    }
  return G_LIST_MODEL (trash.store);
}

gboolean
dory_trash_is_empty (void)
{
  return g_list_model_get_n_items (dory_trash_get_model ()) == 0;
}

/* Called from worker threads when they are done. */
static gboolean
rescan_idle_cb (gpointer user_data)
{
  trash_schedule_rescan ();
  return G_SOURCE_REMOVE;
}

/* ---- commands ----------------------------------------------------------- */

/* Run @argv synchronously (worker threads only).  Non-zero exit: error with
 * the trimmed stderr. */
static gboolean
run_sync (const char * const *argv, GCancellable *cancellable, GError **error)
{
  g_autoptr (GSubprocessLauncher) launcher =
    g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
  g_subprocess_launcher_setenv (launcher, "LC_ALL", "C", TRUE);

  g_autoptr (GSubprocess) proc = g_subprocess_launcher_spawnv (launcher, argv, error);
  if (proc == NULL)
    return FALSE;

  g_autoptr (GBytes) err = NULL;
  if (!g_subprocess_communicate (proc, NULL, cancellable, NULL, &err, error))
    {
      g_subprocess_force_exit (proc);
      return FALSE;
    }

  if (g_subprocess_get_if_exited (proc) && g_subprocess_get_exit_status (proc) == 0)
    return TRUE;

  gsize len = 0;
  const char *data = err != NULL ? g_bytes_get_data (err, &len) : NULL;
  g_autofree char *message = g_strstrip (g_strndup (data != NULL ? data : "", len));
  g_autofree char *valid = g_utf8_make_valid (message, -1);
  if (valid[0] == '\0')
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s failed", argv[0]);
  else
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, valid);
  return FALSE;
}

/* ---- restore / delete --------------------------------------------------- */

typedef struct
{
  char *files_path;
  char *info_path;
  char *orig_path;
} TrashItem;

static void
trash_item_free (gpointer data)
{
  TrashItem *item = data;
  g_free (item->files_path);
  g_free (item->info_path);
  g_free (item->orig_path);
  g_free (item);
}

/* A trash directory, whether or not the model's first scan has run yet. */
static gboolean
is_trash_dir (const char *dir)
{
  if (trash.dirs != NULL && g_hash_table_contains (trash.dirs, dir))
    return TRUE;

  g_autoptr (GPtrArray) specs = collect_trash_dirs ();
  for (guint i = 0; i < specs->len; i++)
    if (strcmp (((TrashDirSpec *) g_ptr_array_index (specs, i))->path, dir) == 0)
      return TRUE;
  return FALSE;
}

/* @path is @dir/@sub/<name> for a known trash directory @dir: never act on
 * anything outside the trash directories. */
static gboolean
is_in_trash_subdir (const char *path, const char *sub)
{
  if (path == NULL || !g_path_is_absolute (path))
    return FALSE;

  g_autofree char *canonical = g_canonicalize_filename (path, NULL);
  if (strcmp (canonical, path) != 0)
    return FALSE;

  g_autofree char *parent = g_path_get_dirname (path);
  g_autofree char *parent_name = g_path_get_basename (parent);
  g_autofree char *dir = g_path_get_dirname (parent);
  g_autofree char *name = g_path_get_basename (path);

  return strcmp (parent_name, sub) == 0
         && strcmp (name, ".") != 0 && strcmp (name, "..") != 0 && strcmp (name, "/") != 0
         && is_trash_dir (dir);
}

/* Copy what the worker needs out of the GFileInfos (main thread). */
static GPtrArray *
items_from_infos (GList *infos, GError **error)
{
  GPtrArray *items = g_ptr_array_new_with_free_func (trash_item_free);

  for (GList *l = infos; l != NULL; l = l->next)
    {
      GFileInfo *info = l->data;
      GFile *file = dory_info_get_file (info);
      g_autofree char *files_path = file != NULL ? g_file_get_path (file) : NULL;
      const char *info_path = g_file_info_get_attribute_string (info, DORY_ATTR_TRASH_INFO_PATH);
      const char *orig_path = g_file_info_get_attribute_string (info, DORY_ATTR_TRASH_ORIG_PATH);

      if (!is_in_trash_subdir (files_path, "files") || !is_in_trash_subdir (info_path, "info"))
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                       "“%s” is not a trashed item", g_file_info_get_display_name (info));
          g_ptr_array_unref (items);
          return NULL;
        }

      g_autofree char *files_trash = g_path_get_dirname (files_path);
      g_autofree char *info_trash = g_path_get_dirname (info_path);
      g_autofree char *files_top = g_path_get_dirname (files_trash);
      g_autofree char *info_top = g_path_get_dirname (info_trash);
      if (strcmp (files_top, info_top) != 0)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                       "“%s” is not a trashed item", g_file_info_get_display_name (info));
          g_ptr_array_unref (items);
          return NULL;
        }

      TrashItem *item = g_new0 (TrashItem, 1);
      item->files_path = g_steal_pointer (&files_path);
      item->info_path = g_strdup (info_path);
      item->orig_path = g_strdup (orig_path);
      g_ptr_array_add (items, item);
    }

  return items;
}

static gboolean
delete_trashinfo (const char *info_path, GError **error)
{
  if (g_unlink (info_path) == 0 || errno == ENOENT)
    return TRUE;

  int saved = errno;
  g_autofree char *display = g_filename_display_name (info_path);
  g_set_error (error, G_IO_ERROR, g_io_error_from_errno (saved),
               "Cannot delete “%s”: %s", display, g_strerror (saved));
  return FALSE;
}

static gboolean
path_exists_nofollow (GFile *file, GCancellable *cancellable)
{
  return g_file_query_file_type (file, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable)
         != G_FILE_TYPE_UNKNOWN;
}

static gboolean
restore_one (TrashItem *item, GCancellable *cancellable, GError **error)
{
  if (item->orig_path == NULL || !g_path_is_absolute (item->orig_path))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                   "The original location of “%s” is unknown", item->files_path);
      return FALSE;
    }

  g_autoptr (GFile) src = g_file_new_for_path (item->files_path);
  g_autoptr (GFile) dest = g_file_new_for_path (item->orig_path);
  g_autoptr (GFile) parent = g_file_get_parent (dest);
  g_autoptr (GError) local_error = NULL;

  if (parent == NULL)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                   "Cannot restore to “%s”", item->orig_path);
      return FALSE;
    }

  if (!g_file_make_directory_with_parents (parent, cancellable, &local_error)
      && !g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_EXISTS))
    {
      g_propagate_error (error, g_steal_pointer (&local_error));
      return FALSE;
    }
  g_clear_error (&local_error);

  if (path_exists_nofollow (dest, cancellable))
    {
      g_autofree char *basename = g_file_get_basename (dest);
      g_object_unref (dest);
      dest = dory_fileops_unique_name (parent, basename);
      if (dest == NULL || path_exists_nofollow (dest, cancellable))
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                       "“%s” already exists", item->orig_path);
          return FALSE;
        }
    }

  /* No OVERWRITE flag: a file appearing at @dest in the meantime makes this
   * fail instead of being replaced. */
  if (!g_file_move (src, dest,
                    G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_NO_FALLBACK_FOR_MOVE,
                    cancellable, NULL, NULL, &local_error))
    {
      if (!g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED)
          && !g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_WOULD_RECURSE))
        {
          g_propagate_error (error, g_steal_pointer (&local_error));
          return FALSE;
        }

      /* Another filesystem: coreutils copies and removes, preserving
       * everything it can. */
      g_autofree char *dest_path = g_file_get_path (dest);
      const char *argv[] = { "mv", "-T", "--no-clobber", "--", item->files_path, dest_path, NULL };
      if (!run_sync (argv, cancellable, error))
        return FALSE;

      /* mv --no-clobber exits 0 when it skips. */
      if (path_exists_nofollow (src, cancellable))
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                       "Cannot restore “%s”: the destination already exists", item->orig_path);
          return FALSE;
        }
    }

  return delete_trashinfo (item->info_path, error);
}

static gboolean
delete_one (TrashItem *item, GCancellable *cancellable, GError **error)
{
  const char *argv[] = { "rm", "-rf", "--", item->files_path, NULL };

  if (!run_sync (argv, cancellable, error))
    return FALSE;
  return delete_trashinfo (item->info_path, error);
}

typedef gboolean (*ItemFunc) (TrashItem *item, GCancellable *cancellable, GError **error);

static void
items_thread (GTask        *task,
              gpointer      source_object,
              gpointer      task_data,
              GCancellable *cancellable)
{
  GPtrArray *items = task_data;
  ItemFunc func = g_task_get_source_tag (task) == dory_trash_restore_async
                    ? restore_one : delete_one;
  GError *first_error = NULL;

  for (guint i = 0; i < items->len; i++)
    {
      g_autoptr (GError) error = NULL;

      if (g_cancellable_set_error_if_cancelled (cancellable, &error))
        {
          if (first_error == NULL)
            first_error = g_steal_pointer (&error);
          break;
        }

      if (!func (items->pdata[i], cancellable, &error) && first_error == NULL)
        first_error = g_steal_pointer (&error);
    }

  g_idle_add (rescan_idle_cb, NULL);

  if (first_error != NULL)
    g_task_return_error (task, first_error);
  else
    g_task_return_boolean (task, TRUE);
}

static void
items_run_async (GList              *infos,
                 GCancellable       *cancellable,
                 GAsyncReadyCallback callback,
                 gpointer            user_data,
                 gpointer            source_tag)
{
  g_autoptr (GTask) task = g_task_new (NULL, cancellable, callback, user_data);
  g_autoptr (GError) error = NULL;

  g_task_set_source_tag (task, source_tag);
  dory_trash_get_model ();

  GPtrArray *items = items_from_infos (infos, &error);
  if (items == NULL)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  g_task_set_task_data (task, items, (GDestroyNotify) g_ptr_array_unref);
  g_task_run_in_thread (task, items_thread);
}

void
dory_trash_restore_async (GList              *infos,
                          GCancellable       *cancellable,
                          GAsyncReadyCallback callback,
                          gpointer            user_data)
{
  items_run_async (infos, cancellable, callback, user_data, dory_trash_restore_async);
}

gboolean
dory_trash_restore_finish (GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, NULL), FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

void
dory_trash_delete_async (GList              *infos,
                         GCancellable       *cancellable,
                         GAsyncReadyCallback callback,
                         gpointer            user_data)
{
  items_run_async (infos, cancellable, callback, user_data, dory_trash_delete_async);
}

gboolean
dory_trash_delete_finish (GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, NULL), FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

/* ---- empty -------------------------------------------------------------- */

static gboolean
rm_batch (GPtrArray *argv, GCancellable *cancellable, GError **error)
{
  /* argv = "rm" "-rf" "--" paths... NULL */
  if (argv->len <= 3)
    return TRUE;

  g_ptr_array_add (argv, NULL);
  gboolean ok = run_sync ((const char * const *) argv->pdata, cancellable, error);
  g_ptr_array_set_size (argv, 3);
  return ok;
}

static GPtrArray *
rm_argv_new (void)
{
  GPtrArray *argv = g_ptr_array_new_with_free_func (g_free);
  g_ptr_array_add (argv, g_strdup ("rm"));
  g_ptr_array_add (argv, g_strdup ("-rf"));
  g_ptr_array_add (argv, g_strdup ("--"));
  return argv;
}

static gboolean
empty_trash_dir (const char *trash_dir, GCancellable *cancellable, GError **error)
{
  static const char * const subdirs[] = { "files", "info", "expunged" };
  g_autoptr (GPtrArray) argv = rm_argv_new ();

  for (guint i = 0; i < G_N_ELEMENTS (subdirs); i++)
    {
      g_autofree char *sub = g_build_filename (trash_dir, subdirs[i], NULL);
      g_autoptr (GDir) dir = g_dir_open (sub, 0, NULL);
      const char *name;

      if (dir == NULL)
        continue;

      while ((name = g_dir_read_name (dir)) != NULL)
        {
          g_ptr_array_add (argv, g_build_filename (sub, name, NULL));
          if (argv->len - 3 >= RM_BATCH && !rm_batch (argv, cancellable, error))
            return FALSE;
        }
    }

  g_autofree char *sizes = g_build_filename (trash_dir, "directorysizes", NULL);
  if (g_file_test (sizes, G_FILE_TEST_EXISTS))
    g_ptr_array_add (argv, g_steal_pointer (&sizes));

  return rm_batch (argv, cancellable, error);
}

static void
empty_thread (GTask        *task,
              gpointer      source_object,
              gpointer      task_data,
              GCancellable *cancellable)
{
  g_autoptr (GPtrArray) dirs = collect_trash_dirs ();
  GError *first_error = NULL;

  for (guint i = 0; i < dirs->len; i++)
    {
      TrashDirSpec *spec = dirs->pdata[i];
      g_autoptr (GError) error = NULL;

      if (g_cancellable_set_error_if_cancelled (cancellable, &error))
        {
          if (first_error == NULL)
            first_error = g_steal_pointer (&error);
          break;
        }
      if (!empty_trash_dir (spec->path, cancellable, &error) && first_error == NULL)
        first_error = g_steal_pointer (&error);
    }

  g_idle_add (rescan_idle_cb, NULL);

  if (first_error != NULL)
    g_task_return_error (task, first_error);
  else
    g_task_return_boolean (task, TRUE);
}

void
dory_trash_empty_async (GCancellable       *cancellable,
                        GAsyncReadyCallback callback,
                        gpointer            user_data)
{
  g_autoptr (GTask) task = g_task_new (NULL, cancellable, callback, user_data);
  g_task_set_source_tag (task, dory_trash_empty_async);
  g_task_run_in_thread (task, empty_thread);
}

gboolean
dory_trash_empty_finish (GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, NULL), FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

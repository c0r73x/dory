/* drives.c: removable drives via lsblk and udisksctl.
 *
 * `lsblk -P` is parsed into DoryDrive objects; `udisksctl monitor` tells us
 * when to parse again.  The model is a GListStore spliced only where it
 * changed so the sidebar rows do not flicker.
 */
#include "drives.h"

#include <signal.h>
#include <string.h>
#include <sys/prctl.h>

#define LSBLK_COLUMNS "NAME,PATH,PKNAME,TYPE,RM,HOTPLUG,SIZE,LABEL,MODEL,FSTYPE,MOUNTPOINT"
#define REFRESH_DEBOUNCE_MS  500
#define MONITOR_RESTART_S    5
#define MONITOR_MAX_RESTARTS 5
#define MONITOR_STABLE_S 60
#define MAX_DEPTH            16

struct _DoryDrive
{
  GObject parent_instance;

  char *device;
  char *label;
  char *mountpoint;
  char *parent;
  char *fstype;
  guint64 size;
  gboolean removable;
  GIcon *icon;
};

G_DEFINE_FINAL_TYPE (DoryDrive, dory_drive, G_TYPE_OBJECT)

static void
dory_drive_finalize (GObject *object)
{
  DoryDrive *self = DORY_DRIVE (object);

  g_free (self->device);
  g_free (self->label);
  g_free (self->mountpoint);
  g_free (self->parent);
  g_free (self->fstype);
  g_clear_object (&self->icon);

  G_OBJECT_CLASS (dory_drive_parent_class)->finalize (object);
}

static void
dory_drive_class_init (DoryDriveClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = dory_drive_finalize;
}

static void
dory_drive_init (DoryDrive *self)
{
}

const char *
dory_drive_get_device (DoryDrive *drive)
{
  g_return_val_if_fail (DORY_IS_DRIVE (drive), NULL);
  return drive->device;
}

const char *
dory_drive_get_label (DoryDrive *drive)
{
  g_return_val_if_fail (DORY_IS_DRIVE (drive), NULL);
  return drive->label;
}

const char *
dory_drive_get_mountpoint (DoryDrive *drive)
{
  g_return_val_if_fail (DORY_IS_DRIVE (drive), NULL);
  return drive->mountpoint;
}

const char *
dory_drive_get_parent (DoryDrive *drive)
{
  g_return_val_if_fail (DORY_IS_DRIVE (drive), NULL);
  return drive->parent;
}

guint64
dory_drive_get_size (DoryDrive *drive)
{
  g_return_val_if_fail (DORY_IS_DRIVE (drive), 0);
  return drive->size;
}

GIcon *
dory_drive_get_icon (DoryDrive *drive)
{
  g_return_val_if_fail (DORY_IS_DRIVE (drive), NULL);
  return drive->icon;
}

gboolean
dory_drive_is_removable (DoryDrive *drive)
{
  g_return_val_if_fail (DORY_IS_DRIVE (drive), FALSE);
  return drive->removable;
}

static gboolean
drive_equal (DoryDrive *a, DoryDrive *b)
{
  return g_strcmp0 (a->device, b->device) == 0
         && g_strcmp0 (a->label, b->label) == 0
         && g_strcmp0 (a->mountpoint, b->mountpoint) == 0
         && g_strcmp0 (a->parent, b->parent) == 0
         && g_strcmp0 (a->fstype, b->fstype) == 0
         && a->size == b->size
         && a->removable == b->removable
         && g_icon_equal (a->icon, b->icon);
}

/* ---- lsblk parsing ------------------------------------------------------ */

/* One line of `lsblk -P`: KEY="VALUE" pairs, VALUE with \xNN escapes. */
static GHashTable *
lsblk_parse_line (const char *line)
{
  GHashTable *pairs = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  const char *p = line;

  for (;;)
    {
      while (*p == ' ' || *p == '\t')
        p++;
      if (*p == '\0')
        break;

      const char *eq = strchr (p, '=');
      if (eq == NULL || eq[1] != '"')
        break;

      char *key = g_strndup (p, (gsize) (eq - p));
      GString *value = g_string_new (NULL);

      p = eq + 2;
      while (*p != '\0' && *p != '"')
        {
          if (p[0] == '\\' && p[1] == 'x'
              && g_ascii_isxdigit (p[2]) && g_ascii_isxdigit (p[3]))
            {
              int c = g_ascii_xdigit_value (p[2]) * 16 + g_ascii_xdigit_value (p[3]);
              if (c != 0)
                g_string_append_c (value, (char) c);
              p += 4;
            }
          else if (p[0] == '\\' && p[1] != '\0')
            {
              g_string_append_c (value, p[1]);
              p += 2;
            }
          else
            g_string_append_c (value, *p++);
        }
      if (*p == '"')
        p++;

      g_hash_table_replace (pairs, key, g_string_free (value, FALSE));
    }

  return pairs;
}

static const char *
entry_get (GHashTable *entry, const char *key)
{
  const char *value = g_hash_table_lookup (entry, key);
  return value != NULL ? value : "";
}

static gboolean
entry_flag (GHashTable *entry, const char *key)
{
  return strcmp (entry_get (entry, key), "1") == 0;
}

/* GPtrArray of GHashTable* (one per lsblk line), in lsblk order. */
static GPtrArray *
lsblk_parse (const char *output)
{
  GPtrArray *entries = g_ptr_array_new_with_free_func ((GDestroyNotify) g_hash_table_unref);
  g_auto (GStrv) lines = g_strsplit (output, "\n", -1);

  for (guint i = 0; lines[i] != NULL; i++)
    {
      if (lines[i][0] == '\0')
        continue;
      GHashTable *entry = lsblk_parse_line (lines[i]);
      if (g_hash_table_size (entry) == 0)
        {
          g_hash_table_unref (entry);
          continue;
        }
      g_ptr_array_add (entries, entry);
    }

  return entries;
}

/* NAME -> entry (borrowed). */
static GHashTable *
lsblk_index (GPtrArray *entries)
{
  GHashTable *by_name = g_hash_table_new (g_str_hash, g_str_equal);

  for (guint i = 0; i < entries->len; i++)
    {
      GHashTable *entry = entries->pdata[i];
      const char *name = entry_get (entry, "NAME");
      if (name[0] != '\0' && !g_hash_table_contains (by_name, name))
        g_hash_table_insert (by_name, (gpointer) name, entry);
    }

  return by_name;
}

/* The device path of an entry ("/dev/" + NAME when PATH is missing). */
static char *
entry_path (GHashTable *entry)
{
  const char *path = entry_get (entry, "PATH");
  if (path[0] != '\0')
    return g_strdup (path);
  return g_strconcat ("/dev/", entry_get (entry, "NAME"), NULL);
}

/* The topmost ancestor of @entry following PKNAME (the whole disk). */
static GHashTable *
entry_top (GHashTable *by_name, GHashTable *entry)
{
  GHashTable *top = entry;

  for (guint depth = 0; depth < MAX_DEPTH; depth++)
    {
      const char *pkname = entry_get (top, "PKNAME");
      GHashTable *parent = pkname[0] != '\0' ? g_hash_table_lookup (by_name, pkname) : NULL;
      if (parent == NULL || parent == top)
        break;
      top = parent;
    }

  return top;
}

static gboolean
mounted_under_media (const char *mountpoint)
{
  return g_str_has_prefix (mountpoint, "/run/media/") || g_str_has_prefix (mountpoint, "/media/");
}

static DoryDrive *
drive_from_entry (GHashTable *by_name, GHashTable *entry)
{
  const char *name = entry_get (entry, "NAME");
  const char *type = entry_get (entry, "TYPE");
  const char *fstype = entry_get (entry, "FSTYPE");
  const char *mountpoint = entry_get (entry, "MOUNTPOINT");

  if (fstype[0] == '\0'
      || strcmp (fstype, "swap") == 0
      || strcmp (fstype, "crypto_LUKS") == 0
      || strcmp (type, "loop") == 0
      || g_str_has_prefix (name, "zram")
      || g_str_has_prefix (name, "loop"))
    return NULL;

  /* Removable / hotplug, model and optical type are inherited from the
   * ancestors (the partition of a USB stick says RM=0 on some kernels). */
  gboolean rm = FALSE, hotplug = FALSE, optical = FALSE;
  const char *model = "";
  GHashTable *e = entry;
  GHashTable *top = entry;
  for (guint depth = 0; e != NULL && depth < MAX_DEPTH; depth++)
    {
      rm = rm || entry_flag (e, "RM");
      hotplug = hotplug || entry_flag (e, "HOTPLUG");
      optical = optical || strcmp (entry_get (e, "TYPE"), "rom") == 0;
      if (model[0] == '\0')
        model = entry_get (e, "MODEL");
      top = e;

      const char *pkname = entry_get (e, "PKNAME");
      GHashTable *parent = pkname[0] != '\0' ? g_hash_table_lookup (by_name, pkname) : NULL;
      e = parent != e ? parent : NULL;
    }

  gboolean removable = rm || hotplug;
  if (!removable && !mounted_under_media (mountpoint))
    return NULL;

  DoryDrive *drive = g_object_new (DORY_TYPE_DRIVE, NULL);
  drive->device = entry_path (entry);
  drive->parent = entry_path (top);
  drive->fstype = g_strdup (fstype);
  drive->size = g_ascii_strtoull (entry_get (entry, "SIZE"), NULL, 10);
  drive->removable = removable;
  drive->mountpoint = mountpoint[0] == '/' ? g_strdup (mountpoint) : NULL;

  const char *label = entry_get (entry, "LABEL");
  g_autofree char *size = g_format_size (drive->size);
  g_autofree char *model_clean = g_strstrip (g_strdup (model));
  g_autofree char *raw_label = NULL;
  if (label[0] != '\0')
    raw_label = g_strdup (label);
  else if (model_clean[0] != '\0')
    raw_label = g_strdup_printf ("%s %s", model_clean, size);
  else
    raw_label = g_strdup_printf ("%s Volume", size);
  drive->label = g_utf8_make_valid (raw_label, -1);

  const char *icon_name;
  if (optical)
    icon_name = "drive-optical-symbolic";
  else if (rm)
    icon_name = "media-flash-symbolic";
  else
    icon_name = "drive-removable-media-symbolic";
  drive->icon = g_themed_icon_new (icon_name);

  return drive;
}

/* GPtrArray of DoryDrive* shown in the sidebar. */
static GPtrArray *
drives_from_lsblk (const char *output)
{
  g_autoptr (GPtrArray) entries = lsblk_parse (output);
  g_autoptr (GHashTable) by_name = lsblk_index (entries);
  g_autoptr (GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);
  GPtrArray *drives = g_ptr_array_new_with_free_func (g_object_unref);

  for (guint i = 0; i < entries->len; i++)
    {
      DoryDrive *drive = drive_from_entry (by_name, entries->pdata[i]);
      if (drive == NULL)
        continue;
      /* The same device can appear more than once (multipath, etc.). */
      if (g_hash_table_contains (seen, drive->device))
        {
          g_object_unref (drive);
          continue;
        }
      g_hash_table_add (seen, drive->device);
      g_ptr_array_add (drives, drive);
    }

  return drives;
}

/* ---- running commands --------------------------------------------------- */

static void
monitor_child_setup (gpointer user_data)
{
  /* Do not leave `udisksctl monitor` behind when we die. */
  prctl (PR_SET_PDEATHSIG, SIGTERM);
}

static GSubprocessLauncher *
launcher_new (GSubprocessFlags flags)
{
  GSubprocessLauncher *launcher = g_subprocess_launcher_new (flags);
  /* Stable, parseable output and messages. */
  g_subprocess_launcher_setenv (launcher, "LC_ALL", "C", TRUE);
  return launcher;
}

static char *
bytes_to_string (GBytes *bytes)
{
  if (bytes == NULL)
    return g_strdup ("");
  gsize len = 0;
  const char *data = g_bytes_get_data (bytes, &len);
  return g_strndup (data, len);
}

static void
command_communicate_cb (GObject      *source,
                        GAsyncResult *result,
                        gpointer      user_data)
{
  GSubprocess *proc = G_SUBPROCESS (source);
  g_autoptr (GTask) task = user_data;
  g_autoptr (GBytes) out = NULL;
  g_autoptr (GBytes) err = NULL;
  g_autoptr (GError) error = NULL;

  if (!g_subprocess_communicate_finish (proc, result, &out, &err, &error))
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  if (!g_subprocess_get_if_exited (proc) || g_subprocess_get_exit_status (proc) != 0)
    {
      g_autofree char *message = g_strstrip (bytes_to_string (err));
      if (message[0] == '\0')
        {
          g_free (message);
          message = g_strdup_printf ("%s failed", (const char *) g_task_get_task_data (task));
        }
      g_autofree char *valid = g_utf8_make_valid (message, -1);
      g_task_return_new_error_literal (task, G_IO_ERROR, G_IO_ERROR_FAILED, valid);
      return;
    }

  g_task_return_pointer (task, bytes_to_string (out), g_free);
}

/* Run @argv; the result is its stdout.  Non-zero exit: error with the
 * trimmed stderr. */
static void
command_run_async (const char * const *argv,
                   GAsyncReadyCallback callback,
                   gpointer            user_data)
{
  GTask *task = g_task_new (NULL, NULL, callback, user_data);
  g_task_set_source_tag (task, command_run_async);
  g_task_set_task_data (task, g_strdup (argv[0]), g_free);

  g_autoptr (GSubprocessLauncher) launcher =
    launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
  g_autoptr (GError) error = NULL;
  g_autoptr (GSubprocess) proc = g_subprocess_launcher_spawnv (launcher, argv, &error);
  if (proc == NULL)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      g_object_unref (task);
      return;
    }

  g_subprocess_communicate_async (proc, NULL, NULL, command_communicate_cb, task);
}

static char *
command_run_finish (GAsyncResult *result, GError **error)
{
  return g_task_propagate_pointer (G_TASK (result), error);
}

/* ---- the model ---------------------------------------------------------- */

static struct
{
  GListStore *store;
  GSubprocess *monitor;
  guint monitor_restarts;
  gint64 monitor_started;   /* monotonic µs */
  guint debounce_id;
  gboolean refreshing;
  gboolean refresh_pending;
} drives;

static void
store_update (GListStore *store, GPtrArray *fresh)
{
  GListModel *model = G_LIST_MODEL (store);
  guint n_old = g_list_model_get_n_items (model);
  guint n_new = fresh->len;
  guint prefix = 0, suffix = 0;

  while (prefix < n_old && prefix < n_new)
    {
      g_autoptr (DoryDrive) old = g_list_model_get_item (model, prefix);
      if (!drive_equal (old, fresh->pdata[prefix]))
        break;
      prefix++;
    }
  while (suffix < n_old - prefix && suffix < n_new - prefix)
    {
      g_autoptr (DoryDrive) old = g_list_model_get_item (model, n_old - 1 - suffix);
      if (!drive_equal (old, fresh->pdata[n_new - 1 - suffix]))
        break;
      suffix++;
    }

  guint removed = n_old - prefix - suffix;
  guint added = n_new - prefix - suffix;
  if (removed == 0 && added == 0)
    return;

  g_list_store_splice (store, prefix, removed, fresh->pdata + prefix, added);
}

static void drives_refresh (void);

static void
refresh_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GError) error = NULL;
  g_autofree char *output = command_run_finish (result, &error);

  drives.refreshing = FALSE;

  if (output == NULL)
    g_warning ("lsblk failed: %s", error->message);
  else
    {
      g_autoptr (GPtrArray) fresh = drives_from_lsblk (output);
      store_update (drives.store, fresh);
    }

  if (drives.refresh_pending)
    {
      drives.refresh_pending = FALSE;
      drives_refresh ();
    }
}

static void
drives_refresh (void)
{
  if (drives.store == NULL)
    return;
  if (drives.refreshing)
    {
      drives.refresh_pending = TRUE;
      return;
    }

  static const char * const argv[] = { "lsblk", "-P", "-b", "-o", LSBLK_COLUMNS, NULL };
  drives.refreshing = TRUE;
  command_run_async (argv, refresh_cb, NULL);
}

static gboolean
debounce_cb (gpointer user_data)
{
  drives.debounce_id = 0;
  drives_refresh ();
  return G_SOURCE_REMOVE;
}

static void
drives_schedule_refresh (void)
{
  if (drives.debounce_id != 0)
    g_source_remove (drives.debounce_id);
  drives.debounce_id = g_timeout_add (REFRESH_DEBOUNCE_MS, debounce_cb, NULL);
}

static void monitor_start (void);

static gboolean
monitor_restart_cb (gpointer user_data)
{
  monitor_start ();
  drives_refresh ();
  return G_SOURCE_REMOVE;
}

static void
monitor_stopped (void)
{
  if (drives.monitor != NULL)
    {
      g_subprocess_force_exit (drives.monitor);
      g_clear_object (&drives.monitor);
    }

  /* A monitor that ran for a while exited for an outside reason (udisks
   * restarted on an update, suspend); only quick failures count. */
  if (g_get_monotonic_time () - drives.monitor_started > MONITOR_STABLE_S * G_USEC_PER_SEC)
    drives.monitor_restarts = 0;

  if (drives.monitor_restarts >= MONITOR_MAX_RESTARTS)
    {
      g_warning ("udisksctl monitor keeps exiting; drives are no longer refreshed automatically");
      return;
    }
  drives.monitor_restarts++;
  g_timeout_add_seconds (MONITOR_RESTART_S, monitor_restart_cb, NULL);
}

static void
monitor_read_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  GInputStream *stream = G_INPUT_STREAM (source);
  g_autoptr (GError) error = NULL;
  g_autoptr (GBytes) bytes = g_input_stream_read_bytes_finish (stream, result, &error);

  if (bytes == NULL || g_bytes_get_size (bytes) == 0)
    {
      if (error != NULL)
        g_warning ("udisksctl monitor: %s", error->message);
      monitor_stopped ();
      return;
    }

  drives_schedule_refresh ();
  g_input_stream_read_bytes_async (stream, 4096, G_PRIORITY_DEFAULT, NULL,
                                   monitor_read_cb, NULL);
}

static void
monitor_start (void)
{
  static const char * const argv[] = { "udisksctl", "monitor", NULL };
  g_autoptr (GSubprocessLauncher) launcher =
    launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
  g_autoptr (GError) error = NULL;

  g_subprocess_launcher_set_child_setup (launcher, monitor_child_setup, NULL, NULL);
  drives.monitor_started = g_get_monotonic_time ();
  drives.monitor = g_subprocess_launcher_spawnv (launcher, argv, &error);
  if (drives.monitor == NULL)
    {
      g_warning ("Could not run udisksctl monitor: %s", error->message);
      monitor_stopped ();
      return;
    }

  g_input_stream_read_bytes_async (g_subprocess_get_stdout_pipe (drives.monitor), 4096,
                                   G_PRIORITY_DEFAULT, NULL, monitor_read_cb, NULL);
}

GListModel *
dory_drives_get_model (void)
{
  if (drives.store == NULL)
    {
      drives.store = g_list_store_new (DORY_TYPE_DRIVE);
      drives_refresh ();
      monitor_start ();
    }
  return G_LIST_MODEL (drives.store);
}

/* ---- mount -------------------------------------------------------------- */

static void
mount_lsblk_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GTask) task = user_data;
  DoryDrive *drive = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  g_autofree char *output = command_run_finish (result, &error);

  drives_refresh ();

  if (output == NULL)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  g_autoptr (GPtrArray) entries = lsblk_parse (output);
  for (guint i = 0; i < entries->len; i++)
    {
      GHashTable *entry = entries->pdata[i];
      g_autofree char *path = entry_path (entry);
      const char *mountpoint = entry_get (entry, "MOUNTPOINT");
      if (strcmp (path, drive->device) == 0 && mountpoint[0] == '/')
        {
          g_task_return_pointer (task, g_file_new_for_path (mountpoint), g_object_unref);
          return;
        }
    }

  g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_MOUNTED,
                           "%s was mounted but its mount point is unknown", drive->device);
}

static void
mount_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GTask) task = user_data;
  DoryDrive *drive = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  g_autofree char *output = command_run_finish (result, &error);

  if (output == NULL)
    {
      drives_refresh ();
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  const char *argv[] = { "lsblk", "-P", "-b", "-o", LSBLK_COLUMNS, "--", drive->device, NULL };
  command_run_async (argv, mount_lsblk_cb, g_steal_pointer (&task));
}

void
dory_drive_mount (DoryDrive          *drive,
                  GAsyncReadyCallback callback,
                  gpointer            user_data)
{
  g_return_if_fail (DORY_IS_DRIVE (drive));

  GTask *task = g_task_new (drive, NULL, callback, user_data);
  g_task_set_source_tag (task, dory_drive_mount);

  if (drive->mountpoint != NULL)
    {
      g_task_return_pointer (task, g_file_new_for_path (drive->mountpoint), g_object_unref);
      g_object_unref (task);
      return;
    }

  const char *argv[] = { "udisksctl", "mount", "-b", drive->device, NULL };
  command_run_async (argv, mount_cb, task);
}

GFile *
dory_drive_mount_finish (DoryDrive *drive, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, drive), NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

/* ---- unmount ------------------------------------------------------------ */

static void
unmount_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GTask) task = user_data;
  g_autoptr (GError) error = NULL;
  g_autofree char *output = command_run_finish (result, &error);

  drives_refresh ();

  if (output == NULL)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    g_task_return_boolean (task, TRUE);
}

void
dory_drive_unmount (DoryDrive          *drive,
                    GAsyncReadyCallback callback,
                    gpointer            user_data)
{
  g_return_if_fail (DORY_IS_DRIVE (drive));

  GTask *task = g_task_new (drive, NULL, callback, user_data);
  g_task_set_source_tag (task, dory_drive_unmount);

  const char *argv[] = { "udisksctl", "unmount", "-b", drive->device, NULL };
  command_run_async (argv, unmount_cb, task);
}

gboolean
dory_drive_unmount_finish (DoryDrive *drive, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, drive), FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

/* ---- eject -------------------------------------------------------------- */

typedef struct
{
  GPtrArray *to_unmount; /* char* steps: "unmount\t/dev/x" or "lock\t/dev/y" */
  guint next;
} EjectData;

static void
eject_data_free (gpointer data)
{
  EjectData *eject = data;
  g_clear_pointer (&eject->to_unmount, g_ptr_array_unref);
  g_free (eject);
}

static void eject_next (GTask *task);

static void
eject_step_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GTask) task = user_data;
  g_autoptr (GError) error = NULL;
  g_autofree char *output = command_run_finish (result, &error);

  if (output == NULL)
    {
      drives_refresh ();
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  eject_next (g_steal_pointer (&task));
}

static void
power_off_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GTask) task = user_data;
  g_autoptr (GError) error = NULL;
  g_autofree char *output = command_run_finish (result, &error);

  drives_refresh ();

  if (output == NULL)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    g_task_return_boolean (task, TRUE);
}

/* Takes ownership of @task. */
static void
eject_next (GTask *task)
{
  DoryDrive *drive = g_task_get_source_object (task);
  EjectData *eject = g_task_get_task_data (task);

  if (eject->next < eject->to_unmount->len)
    {
      const char *step = eject->to_unmount->pdata[eject->next++];
      const char *tab = strchr (step, '\t');
      g_autofree char *verb = g_strndup (step, (gsize) (tab - step));
      const char *argv[] = { "udisksctl", verb, "-b", tab + 1, NULL };
      command_run_async (argv, eject_step_cb, task);
      return;
    }

  const char *argv[] = { "udisksctl", "power-off", "-b", drive->parent, NULL };
  command_run_async (argv, power_off_cb, task);
}

static void
eject_lsblk_cb (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GTask) task = user_data;
  DoryDrive *drive = g_task_get_source_object (task);
  EjectData *eject = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autofree char *output = command_run_finish (result, &error);

  if (output == NULL)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  /* Every mounted filesystem whose whole disk is the drive's parent, and
   * every unlocked LUKS container on it (the mapping keeps the disk busy,
   * so power-off would fail).  Children come after their parent in lsblk
   * output, so walk it backwards: a filesystem inside a container is
   * unmounted before the container is locked. */
  g_autoptr (GPtrArray) entries = lsblk_parse (output);
  g_autoptr (GHashTable) by_name = lsblk_index (entries);
  for (guint i = entries->len; i-- > 0;)
    {
      GHashTable *entry = entries->pdata[i];
      gboolean mounted = entry_get (entry, "MOUNTPOINT")[0] == '/';
      gboolean crypt = strcmp (entry_get (entry, "TYPE"), "crypt") == 0;
      if (!mounted && !crypt)
        continue;
      g_autofree char *top = entry_path (entry_top (by_name, entry));
      if (strcmp (top, drive->parent) != 0)
        continue;
      if (mounted)
        {
          g_autofree char *path = entry_path (entry);
          g_ptr_array_add (eject->to_unmount, g_strconcat ("unmount\t", path, NULL));
        }
      /* udisksctl locks the encrypted device (the container's parent), not
       * the /dev/mapper node. */
      GHashTable *backing = g_hash_table_lookup (by_name, entry_get (entry, "PKNAME"));
      if (crypt && backing != NULL)
        {
          g_autofree char *path = entry_path (backing);
          g_ptr_array_add (eject->to_unmount, g_strconcat ("lock\t", path, NULL));
        }
    }

  eject_next (g_steal_pointer (&task));
}

void
dory_drive_eject (DoryDrive          *drive,
                  GAsyncReadyCallback callback,
                  gpointer            user_data)
{
  g_return_if_fail (DORY_IS_DRIVE (drive));

  GTask *task = g_task_new (drive, NULL, callback, user_data);
  g_task_set_source_tag (task, dory_drive_eject);

  EjectData *eject = g_new0 (EjectData, 1);
  eject->to_unmount = g_ptr_array_new_with_free_func (g_free);
  g_task_set_task_data (task, eject, eject_data_free);

  static const char * const argv[] = { "lsblk", "-P", "-b", "-o", LSBLK_COLUMNS, NULL };
  command_run_async (argv, eject_lsblk_cb, task);
}

gboolean
dory_drive_eject_finish (DoryDrive *drive, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, drive), FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

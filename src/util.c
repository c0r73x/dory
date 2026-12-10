/* util.c: small GIO-only helpers shared by every module. */
#include "util.h"

#include <errno.h>
#include <gio/gunixmounts.h>
#include <glib/gstdio.h>
#include <string.h>

GFile *
dory_info_get_file (GFileInfo *info)
{
  g_return_val_if_fail (G_IS_FILE_INFO (info), NULL);

  GObject *obj = g_file_info_get_attribute_object (info, "standard::file");
  return G_IS_FILE (obj) ? G_FILE (obj) : NULL;
}

void
dory_info_set_file (GFileInfo *info, GFile *file)
{
  g_return_if_fail (G_IS_FILE_INFO (info));
  g_return_if_fail (G_IS_FILE (file));

  g_file_info_set_attribute_object (info, "standard::file", G_OBJECT (file));
}

gboolean
dory_info_is_dir (GFileInfo *info)
{
  g_return_val_if_fail (G_IS_FILE_INFO (info), FALSE);

  if (!g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_TYPE))
    return FALSE;
  return g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY;
}

GList *
dory_file_list_copy (GList *files)
{
  return g_list_copy_deep (files, (GCopyFunc) (void (*) (void)) g_object_ref, NULL);
}

void
dory_file_list_free (GList *files)
{
  g_list_free_full (files, g_object_unref);
}

char *
dory_file_get_display_path (GFile *file)
{
  g_return_val_if_fail (G_IS_FILE (file), NULL);

  g_autofree char *path = g_file_get_path (file);
  if (path == NULL)
    return g_file_get_uri (file);

  const char *home = g_get_home_dir ();
  size_t home_len = strlen (home);
  if (home_len > 1 && strncmp (path, home, home_len) == 0
      && (path[home_len] == '\0' || path[home_len] == '/'))
    return g_strconcat ("~", path + home_len, NULL);

  return g_steal_pointer (&path);
}

gboolean
dory_file_is_inside (GFile *file, GFile *dir)
{
  g_return_val_if_fail (G_IS_FILE (file), FALSE);
  g_return_val_if_fail (G_IS_FILE (dir), FALSE);

  return g_file_equal (file, dir) || g_file_has_prefix (file, dir);
}

GFile *
dory_file_parse_user_input (const char *text, GFile *base)
{
  if (text == NULL)
    return NULL;

  g_autofree char *trimmed = g_strstrip (g_strdup (text));
  if (trimmed[0] == '\0')
    return NULL;

  if (trimmed[0] == '~' && (trimmed[1] == '\0' || trimmed[1] == '/'))
    {
      g_autofree char *path = g_build_filename (g_get_home_dir (), trimmed + 1, NULL);
      return g_file_new_for_path (path);
    }

  if (g_path_is_absolute (trimmed))
    return g_file_new_for_path (trimmed);

  g_autofree char *scheme = g_uri_parse_scheme (trimmed);
  if (scheme != NULL)
    return g_file_new_for_uri (trimmed);

  if (base != NULL)
    return g_file_resolve_relative_path (base, trimmed);

  return g_file_new_for_commandline_arg (trimmed);
}

const char *
dory_config_dir (void)
{
  static char *dir = NULL;

  if (g_once_init_enter_pointer (&dir))
    {
      char *d = g_build_filename (g_get_user_config_dir (), "dory", NULL);
      if (g_mkdir_with_parents (d, 0700) != 0)
        g_warning ("Could not create %s: %s", d, g_strerror (errno));
      g_once_init_leave_pointer (&dir, d);
    }
  return dir;
}

/* argv of the terminal to run: $TERMINAL (which may carry arguments,
 * e.g. "kitty -1"), else the first known terminal on $PATH. */
GStrv
dory_find_terminal (void)
{
  static const char *const candidates[] = {
    "xdg-terminal-exec", "foot", "kitty", "alacritty", "wezterm", "ghostty",
    "gnome-terminal", "kgx", "konsole", "xfce4-terminal", "tilix", "xterm",
  };
  const char *env = g_getenv ("TERMINAL");

  if (env && *env)
    {
      g_auto (GStrv) argv = NULL;
      if (g_shell_parse_argv (env, NULL, &argv, NULL))
        {
          char *path = g_find_program_in_path (argv[0]);
          if (path)
            {
              g_free (argv[0]);
              argv[0] = path;
              return g_steal_pointer (&argv);
            }
        }
    }
  for (gsize i = 0; i < G_N_ELEMENTS (candidates); i++)
    {
      char *path = g_find_program_in_path (candidates[i]);
      if (path)
        {
          char **argv = g_new0 (char *, 2);
          argv[0] = path;
          return argv;
        }
    }
  return NULL;
}

/* ---- mounts ------------------------------------------------------------ */

static GHashTable *mount_types;   /* mount path -> fs type; NULL = stale */

static gboolean
fs_type_is_network (const char *type)
{
  static const char *const types[] = {
    "nfs", "nfs4", "cifs", "smb3", "smbfs", "9p", "ceph", "glusterfs",
    "afs", "davfs", "fuse.sshfs", "fuse.rclone", "fuse.davfs2",
  };

  if (type == NULL)
    return FALSE;
  for (gsize i = 0; i < G_N_ELEMENTS (types); i++)
    if (strcmp (type, types[i]) == 0)
      return TRUE;
  return FALSE;
}

static void
mounts_changed (GUnixMountMonitor *monitor, gpointer data)
{
  g_clear_pointer (&mount_types, g_hash_table_unref);
}

const char *
dory_path_get_mount_type (const char *path)
{
  static GUnixMountMonitor *monitor;

  if (path == NULL)
    return NULL;
  if (monitor == NULL)
    {
      monitor = g_unix_mount_monitor_get ();
      g_signal_connect (monitor, "mounts-changed", G_CALLBACK (mounts_changed), NULL);
    }
  if (mount_types == NULL)
    {
      GList *mounts = g_unix_mounts_get (NULL);

      /* In mount order, so of two mounts on one path the later one, the
       * one that is seen, stays. */
      mount_types = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
      for (GList *l = mounts; l != NULL; l = l->next)
        {
          const char *type = g_unix_mount_get_fs_type (l->data);
          g_hash_table_insert (mount_types, g_strdup (g_unix_mount_get_mount_path (l->data)),
                               g_strdup (type ? type : ""));
        }
      g_list_free_full (mounts, (GDestroyNotify) g_unix_mount_free);
    }
  return g_hash_table_lookup (mount_types, path);
}

gboolean
dory_path_is_network_mount (const char *path)
{
  return fs_type_is_network (dory_path_get_mount_type (path));
}

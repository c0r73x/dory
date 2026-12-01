/* util.c: small GIO-only helpers shared by every module. */
#include "util.h"

#include <errno.h>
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

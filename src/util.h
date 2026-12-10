/* util.h: small GIO-only helpers shared by every module.
 *
 * Nothing here may depend on GTK: fileops.c links against this file in the
 * GTK-free core library used by the tests.
 */
#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/* Attributes every GFileInfo shown in the browser carries.  Producers of
 * GFileInfo models other than GtkDirectoryList (search, trash) must query
 * these and also set "standard::file" with dory_info_set_file(). */
#define DORY_FILE_ATTRIBUTES \
  "standard::name,standard::display-name,standard::edit-name," \
  "standard::type,standard::size,standard::icon,standard::symbolic-icon," \
  "standard::content-type,standard::fast-content-type," \
  "standard::is-hidden,standard::is-backup,standard::is-symlink," \
  "standard::symlink-target,standard::target-uri," \
  "time::modified,time::modified-usec,unix::mode,unix::uid," \
  "owner::user,owner::group," \
  "access::can-read,access::can-write,access::can-trash," \
  "access::can-rename,access::can-delete,access::can-execute," \
  "thumbnail::path,thumbnail::failed,thumbnail::is-valid," \
  "id::filesystem,filesystem::readonly"

/* Custom attributes used by the trash and search models. */
#define DORY_ATTR_TRASH_ORIG_PATH     "dory::trash-orig-path"     /* string: absolute path the item came from */
#define DORY_ATTR_TRASH_DELETION_DATE "dory::trash-deletion-date" /* string: ISO 8601 local time from .trashinfo */
#define DORY_ATTR_TRASH_INFO_PATH     "dory::trash-info-path"     /* string: absolute path of the .trashinfo file */

/* The GFile stored in the "standard::file" attribute (GtkDirectoryList sets
 * it).  Transfer none.  Never NULL for infos in a browser model. */
GFile *dory_info_get_file (GFileInfo *info);
void   dory_info_set_file (GFileInfo *info, GFile *file);

gboolean dory_info_is_dir (GFileInfo *info);

/* TRUE when @path is where a network file system (NFS, SMB, sshfs, ...)
 * is mounted.  Reads the mount table once and again when it changes
 * (needs the main loop for that). */
gboolean dory_path_is_network_mount (const char *path);

/* File system type ("ext4", "tmpfs", "fuse.sshfs") of what is mounted at
 * @path, or NULL when nothing is.  Transfer none: use it at once, the
 * table is reread after mounts change. */
const char *dory_path_get_mount_type (const char *path);

/* GList of GFile* helpers. */
GList *dory_file_list_copy (GList *files);   /* deep copy, refs each GFile */
void   dory_file_list_free (GList *files);   /* g_list_free_full (files, g_object_unref) */

/* "~/foo" for paths under $HOME, the absolute path for other local files,
 * the URI otherwise.  Free with g_free(). */
char *dory_file_get_display_path (GFile *file);

/* TRUE when @file is @dir itself or anywhere below it (local paths only). */
gboolean dory_file_is_inside (GFile *file, GFile *dir);

/* Parse what a user typed into a location entry: absolute paths, "~",
 * "~/sub", URIs (file://...), and paths relative to @base.
 * Returns NULL for an empty string. */
GFile *dory_file_parse_user_input (const char *text, GFile *base);

/* Location of the dory config dir ($XDG_CONFIG_HOME/dory), created on demand. */
const char *dory_config_dir (void);

/* argv of the terminal to run ($TERMINAL, else the first known one on
 * $PATH), or NULL when there is none.  Free with g_strfreev(). */
GStrv dory_find_terminal (void);

G_END_DECLS

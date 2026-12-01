/* trash.h: trash listing and restore without gvfs.
 *
 * Reads $XDG_DATA_HOME/Trash/{files,info} and $topdir/.Trash-$uid (plus
 * $topdir/.Trash/$uid) for every mounted filesystem, parsing .trashinfo files
 * with GKeyFile.  Trashing itself is g_file_trash() (fileops.h).
 */
#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/* A GListModel of GFileInfo for the trashed items, kept up to date with file
 * monitors on every info/ directory.  Each info has DORY_FILE_ATTRIBUTES of
 * the trashed file in files/, "standard::file" = that file, and the
 * DORY_ATTR_TRASH_* attributes; display-name is the original basename.
 * Singleton, transfer none. */
GListModel *dory_trash_get_model (void);

gboolean dory_trash_is_empty (void);

/* Move each trashed item (GList of GFileInfo* from the model) back to its
 * original path, recreating missing parent folders, and delete its
 * .trashinfo.  An existing file at the original path is not overwritten: the
 * item is restored as "name (2)" next to it.  Runs in a thread. */
void     dory_trash_restore_async  (GList *infos, GCancellable *cancellable,
                                    GAsyncReadyCallback callback, gpointer user_data);
gboolean dory_trash_restore_finish (GAsyncResult *result, GError **error);

/* Permanently delete these trashed items (files/ entry with rm -rf, then the
 * .trashinfo). */
void     dory_trash_delete_async  (GList *infos, GCancellable *cancellable,
                                   GAsyncReadyCallback callback, gpointer user_data);
gboolean dory_trash_delete_finish (GAsyncResult *result, GError **error);

/* Delete everything in every trash directory. */
void     dory_trash_empty_async  (GCancellable *cancellable,
                                  GAsyncReadyCallback callback, gpointer user_data);
gboolean dory_trash_empty_finish (GAsyncResult *result, GError **error);

G_END_DECLS

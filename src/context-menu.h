/* context-menu.h: the right-click menu and the dialogs it opens.
 *
 * The menu is built from "frame.*" actions (dory-frame.h) so it works the
 * same in the file manager and in the picker.
 *
 * Custom actions: .desktop files in ~/.local/share/dory/actions and
 * $XDG_DATA_DIRS/dory/actions with Type=Application, Name=, Exec= (%f %F %u
 * %U), optional MimeType= (matches every selected file; "inode/directory"
 * for folders, "all/allfiles" for any file, "all/all" for anything),
 * optional Icon=.  Launched with GDesktopAppInfo.
 */
#pragma once

#include <gtk/gtk.h>
#include "browser.h"

G_BEGIN_DECLS

/* @files: selection (GList of GFile*, may be empty: background menu).
 * @infos: matching GList of GFileInfo* (same order) for content types.
 * Sections: Open / Open With (default app first, up to 6 recommended apps,
 * "Other Application...") / custom actions / Cut Copy Paste / Rename /
 * Trash Delete / New Folder / Bookmark / Show Hidden.  Trash kind: Restore,
 * Delete Permanently, Empty Trash. */
GMenuModel *dory_context_menu_build (DoryBrowserKind kind, GList *files, GList *infos,
                                     GFile *location, gboolean in_picker);

/* Open with the default app per content type (folders are not handled
 * here).  Errors are shown in a dialog over @parent. */
void dory_open_files (GtkWindow *parent, GList *files);
/* Open with a specific app (desktop id, e.g. "org.gnome.eog.desktop"). */
void dory_open_with_app (GtkWindow *parent, GList *files, const char *desktop_id);
/* GtkAppChooserDialog for the first file's content type, with a
 * "Set as default" checkbox. */
void dory_open_with_dialog (GtkWindow *parent, GList *files);

/* Rename prompt; base name selected without extension.  @done gets the new
 * GFile (NULL when cancelled). */
typedef void (*DoryFileFunc) (GFile *file, gpointer user_data);
void dory_rename_dialog     (GtkWindow *parent, GFile *file, DoryFileFunc done, gpointer user_data);
/* New folder prompt in @dir ("New Folder", unique). */
void dory_new_folder_dialog (GtkWindow *parent, GFile *dir, DoryFileFunc done, gpointer user_data);

/* Custom actions applicable to @infos (GList of GFileInfo*).
 * Returns GList of GDesktopAppInfo*, transfer full. */
GList *dory_custom_actions_for (GList *infos);
/* Run custom action @id (the .desktop basename) on @files. */
void   dory_custom_action_run  (GtkWindow *parent, const char *id, GList *files);

G_END_DECLS

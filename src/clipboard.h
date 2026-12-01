/* clipboard.h: copy/cut/paste and drag-and-drop interoperable with other
 * file managers.
 *
 * Clipboard formats offered: "x-special/gnome-copied-files" ("copy\n" or
 * "cut\n" followed by URIs), "text/uri-list" (GdkFileList), "text/plain"
 * (paths).  On paste, gnome-copied-files is preferred (to know cut vs copy),
 * then GdkFileList.  Pasting a cut clears the clipboard.
 */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

/* @files: GList of GFile*, not consumed. */
void dory_clipboard_copy (GtkWidget *widget, GList *files);
void dory_clipboard_cut  (GtkWidget *widget, GList *files);

/* Read the clipboard and copy/move into @dest_dir via fileops-ui.
 * @done gets the created files (selected afterwards by the caller). */
typedef void (*DoryPasteDoneFunc) (GList *created, gpointer user_data);
void dory_clipboard_paste (GtkWidget *widget, GFile *dest_dir,
                           DoryPasteDoneFunc done, gpointer user_data);

/* Whether the clipboard currently offers files (for enabling Paste).
 * Emits nothing; callers re-check on GdkClipboard::changed. */
gboolean dory_clipboard_has_files (GtkWidget *widget);

/* Files that were cut and are still on the clipboard: the browser dims them.
 * TRUE when @file is one of them. */
gboolean dory_clipboard_is_cut (GFile *file);

/* ---- Drag and drop ---- */

/* Return the files to drag (transfer full GList of GFile*), or NULL to
 * refuse the drag.  @x/@y: where the drag started in @widget coordinates. */
/* Files to drag from @widget at (@x, @y); sets *@is_dir when the grabbed
 * item is a folder (picks the drag icon without file I/O). */
typedef GList *(*DoryDndFilesFunc) (GtkWidget *widget, double x, double y,
                                    gboolean *is_dir, gpointer user_data);
/* Return the folder to drop into at @x/@y (transfer full), or NULL to refuse. */
typedef GFile *(*DoryDndDestFunc)  (GtkWidget *widget, double x, double y, gpointer user_data);

/* Drag files out of @widget (to other apps too: GdkFileList + uri-list).
 * Copy by default, move with Shift; drags between folders on the same
 * filesystem move by default (like other file managers). */
void dory_dnd_add_drag_source (GtkWidget *widget, DoryDndFilesFunc func, gpointer user_data);
/* Accept file drops on @widget; runs dory_fileops_copy/move into the
 * folder returned by @func.  @done gets the created files. */
void dory_dnd_add_drop_target (GtkWidget *widget, DoryDndDestFunc func,
                               DoryPasteDoneFunc done, gpointer user_data);

G_END_DECLS

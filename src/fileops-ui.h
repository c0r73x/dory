/* fileops-ui.h: dialogs around the fileops engine.
 *
 * Conflict prompt (Skip / Replace / Keep both, "Apply to all"), confirmation
 * for permanent deletion, progress window for jobs that run longer than
 * 500 ms, error dialog on failure.  Several jobs may run at the same time.
 */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

/* @created: GList of GFile* now present in the destination (transfer none,
 * valid during the callback; empty for TRASH/DELETE or when everything was
 * skipped).  @success is FALSE when the job failed or was cancelled (the
 * error has already been shown). */
typedef void (*DoryFileopsDoneFunc) (GList *created, gboolean success, gpointer user_data);

/* @parent: window the dialogs are transient for (may be NULL).
 * @files: GList of GFile*, not consumed.  @done may be NULL. */
void dory_fileops_copy   (GtkWindow *parent, GList *files, GFile *dest_dir,
                          DoryFileopsDoneFunc done, gpointer user_data);
void dory_fileops_move   (GtkWindow *parent, GList *files, GFile *dest_dir,
                          DoryFileopsDoneFunc done, gpointer user_data);
void dory_fileops_trash  (GtkWindow *parent, GList *files,
                          DoryFileopsDoneFunc done, gpointer user_data);
/* Asks "Permanently delete N items?" first. */
void dory_fileops_delete (GtkWindow *parent, GList *files,
                          DoryFileopsDoneFunc done, gpointer user_data);

G_END_DECLS

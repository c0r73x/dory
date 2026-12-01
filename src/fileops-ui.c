/* fileops-ui.c: dialogs around the fileops engine.  STUB. */
#include "fileops-ui.h"

void dory_fileops_copy (GtkWindow *parent, GList *files, GFile *dest_dir, DoryFileopsDoneFunc done, gpointer user_data) { if (done) done (NULL, FALSE, user_data); }
void dory_fileops_move (GtkWindow *parent, GList *files, GFile *dest_dir, DoryFileopsDoneFunc done, gpointer user_data) { if (done) done (NULL, FALSE, user_data); }
void dory_fileops_trash (GtkWindow *parent, GList *files, DoryFileopsDoneFunc done, gpointer user_data) { if (done) done (NULL, FALSE, user_data); }
void dory_fileops_delete (GtkWindow *parent, GList *files, DoryFileopsDoneFunc done, gpointer user_data) { if (done) done (NULL, FALSE, user_data); }

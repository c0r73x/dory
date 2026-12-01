/* clipboard.c: clipboard and drag-and-drop.  STUB. */
#include "clipboard.h"

void dory_clipboard_copy (GtkWidget *widget, GList *files) {}
void dory_clipboard_cut (GtkWidget *widget, GList *files) {}
void dory_clipboard_paste (GtkWidget *widget, GFile *dest_dir, DoryPasteDoneFunc done, gpointer user_data) {}
gboolean dory_clipboard_has_files (GtkWidget *widget) { return FALSE; }
gboolean dory_clipboard_is_cut (GFile *file) { return FALSE; }
void dory_dnd_add_drag_source (GtkWidget *widget, DoryDndFilesFunc func, gpointer user_data) {}
void dory_dnd_add_drop_target (GtkWidget *widget, DoryDndDestFunc func, DoryPasteDoneFunc done, gpointer user_data) {}

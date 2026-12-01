/* trash.c: trash listing and restore without gvfs.  STUB. */
#include "trash.h"

GListModel *
dory_trash_get_model (void)
{
  static GListStore *store;
  if (store == NULL)
    store = g_list_store_new (G_TYPE_FILE_INFO);
  return G_LIST_MODEL (store);
}

gboolean dory_trash_is_empty (void) { return TRUE; }

#define NOT_IMPL(cb, data, tag) \
  g_task_report_new_error (NULL, cb, data, tag, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Not implemented")

void dory_trash_restore_async (GList *infos, GCancellable *c, GAsyncReadyCallback cb, gpointer d) { NOT_IMPL (cb, d, dory_trash_restore_async); }
gboolean dory_trash_restore_finish (GAsyncResult *r, GError **e) { return g_task_propagate_boolean (G_TASK (r), e); }
void dory_trash_delete_async (GList *infos, GCancellable *c, GAsyncReadyCallback cb, gpointer d) { NOT_IMPL (cb, d, dory_trash_delete_async); }
gboolean dory_trash_delete_finish (GAsyncResult *r, GError **e) { return g_task_propagate_boolean (G_TASK (r), e); }
void dory_trash_empty_async (GCancellable *c, GAsyncReadyCallback cb, gpointer d) { NOT_IMPL (cb, d, dory_trash_empty_async); }
gboolean dory_trash_empty_finish (GAsyncResult *r, GError **e) { return g_task_propagate_boolean (G_TASK (r), e); }

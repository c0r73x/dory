/* drives.c: removable drives via lsblk and udisksctl.  STUB. */
#include "drives.h"

struct _DoryDrive { GObject parent_instance; };
G_DEFINE_FINAL_TYPE (DoryDrive, dory_drive, G_TYPE_OBJECT)
static void dory_drive_class_init (DoryDriveClass *klass) {}
static void dory_drive_init (DoryDrive *self) {}

const char *dory_drive_get_device (DoryDrive *drive) { return ""; }
const char *dory_drive_get_label (DoryDrive *drive) { return ""; }
const char *dory_drive_get_mountpoint (DoryDrive *drive) { return NULL; }
const char *dory_drive_get_parent (DoryDrive *drive) { return ""; }
guint64 dory_drive_get_size (DoryDrive *drive) { return 0; }
GIcon *dory_drive_get_icon (DoryDrive *drive) { return NULL; }

GListModel *
dory_drives_get_model (void)
{
  static GListStore *store;
  if (store == NULL)
    store = g_list_store_new (DORY_TYPE_DRIVE);
  return G_LIST_MODEL (store);
}

#define NOT_IMPL(cb, data, tag) \
  g_task_report_new_error (drive, cb, data, tag, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Not implemented")

void dory_drive_mount (DoryDrive *drive, GAsyncReadyCallback callback, gpointer user_data) { NOT_IMPL (callback, user_data, dory_drive_mount); }
GFile *dory_drive_mount_finish (DoryDrive *drive, GAsyncResult *result, GError **error) { return g_task_propagate_pointer (G_TASK (result), error); }
void dory_drive_unmount (DoryDrive *drive, GAsyncReadyCallback callback, gpointer user_data) { NOT_IMPL (callback, user_data, dory_drive_unmount); }
gboolean dory_drive_unmount_finish (DoryDrive *drive, GAsyncResult *result, GError **error) { return g_task_propagate_boolean (G_TASK (result), error); }
void dory_drive_eject (DoryDrive *drive, GAsyncReadyCallback callback, gpointer user_data) { NOT_IMPL (callback, user_data, dory_drive_eject); }
gboolean dory_drive_eject_finish (DoryDrive *drive, GAsyncResult *result, GError **error) { return g_task_propagate_boolean (G_TASK (result), error); }

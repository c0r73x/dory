/* drives.h: removable drives via `lsblk -P` and `udisksctl`.
 *
 * The list is refreshed when `udisksctl monitor` prints anything (debounced).
 * Shown: partitions/filesystems on removable or hotplug devices (RM=1 or
 * HOTPLUG=1) and any mounted filesystem under /run/media or /media.
 */
#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

#define DORY_TYPE_DRIVE (dory_drive_get_type ())
G_DECLARE_FINAL_TYPE (DoryDrive, dory_drive, DORY, DRIVE, GObject)

const char *dory_drive_get_device     (DoryDrive *drive); /* "/dev/sdb1" */
const char *dory_drive_get_label      (DoryDrive *drive); /* LABEL, else MODEL + size */
const char *dory_drive_get_mountpoint (DoryDrive *drive); /* NULL when not mounted */
const char *dory_drive_get_parent     (DoryDrive *drive); /* whole disk "/dev/sdb" for power-off */
guint64     dory_drive_get_size       (DoryDrive *drive);
GIcon      *dory_drive_get_icon       (DoryDrive *drive); /* transfer none */
/* RM=1 or HOTPLUG=1 on the drive or its parent disk: can be ejected
 * (powered off).  FALSE for e.g. an internal disk mounted under /media. */
gboolean    dory_drive_is_removable   (DoryDrive *drive);

/* A GListModel of DoryDrive kept up to date.  Singleton, transfer none. */
GListModel *dory_drives_get_model (void);

/* `udisksctl mount -b DEV`; on success @callback gets the mount point via
 * dory_drive_mount_finish. */
void   dory_drive_mount        (DoryDrive *drive, GAsyncReadyCallback callback, gpointer user_data);
GFile *dory_drive_mount_finish (DoryDrive *drive, GAsyncResult *result, GError **error);
/* `udisksctl unmount -b DEV` */
void     dory_drive_unmount        (DoryDrive *drive, GAsyncReadyCallback callback, gpointer user_data);
gboolean dory_drive_unmount_finish (DoryDrive *drive, GAsyncResult *result, GError **error);
/* Unmount every mounted partition of the parent disk, then
 * `udisksctl power-off -b PARENT`. */
void     dory_drive_eject        (DoryDrive *drive, GAsyncReadyCallback callback, gpointer user_data);
gboolean dory_drive_eject_finish (DoryDrive *drive, GAsyncResult *result, GError **error);

G_END_DECLS

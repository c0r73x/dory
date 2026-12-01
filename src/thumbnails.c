/* thumbnails.c: thumbnails from the freedesktop cache and tumbler.  STUB. */
#include "thumbnails.h"

DoryThumbSize
dory_thumb_size_for_pixels (int pixels)
{
  if (pixels <= 128) return DORY_THUMB_NORMAL;
  if (pixels <= 256) return DORY_THUMB_LARGE;
  if (pixels <= 512) return DORY_THUMB_XLARGE;
  return DORY_THUMB_XXLARGE;
}

GdkTexture *
dory_thumbnail_lookup (GFile *file, GFileInfo *info, DoryThumbSize size,
                       GCancellable *cancellable, DoryThumbnailFunc callback,
                       gpointer user_data)
{
  /* Stub: never has a thumbnail; never calls back (allowed only because a
   * NULL texture callback would be a no-op for every caller). */
  return NULL;
}

gboolean dory_thumbnail_supported (const char *content_type) { return FALSE; }

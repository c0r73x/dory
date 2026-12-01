/* thumbnails.h: thumbnails from the freedesktop cache and tumbler.
 *
 * Lookup order: memory LRU -> ~/.cache/thumbnails/{normal,large,x-large,
 * xx-large}/<md5(uri)>.png (validated by Thumb::MTime) -> request from
 * tumbler (org.freedesktop.thumbnails.Thumbnailer1 Queue, Ready/Error
 * signals; batched).  If tumbler is not on the bus, nothing is requested and
 * icons are used.  Textures are decoded in a worker thread.
 */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

typedef enum
{
  DORY_THUMB_NORMAL,   /* 128 px */
  DORY_THUMB_LARGE,    /* 256 px */
  DORY_THUMB_XLARGE,   /* 512 px */
  DORY_THUMB_XXLARGE,  /* 1024 px */
} DoryThumbSize;

/* Pick the smallest flavor that is at least @pixels. */
DoryThumbSize dory_thumb_size_for_pixels (int pixels);

typedef void (*DoryThumbnailFunc) (GFile *file, GdkTexture *texture, gpointer user_data);

/* Returns a new reference to the texture when it is already in memory and
 * does not call @callback.  Otherwise returns NULL and later calls @callback
 * exactly once on the main thread, with texture NULL when there is no
 * thumbnail, unless @cancellable was cancelled first (then never).
 * @info may be NULL; when given its content type and mtime are used to skip
 * files that cannot have thumbnails and to validate the cache. */
GdkTexture *dory_thumbnail_lookup (GFile             *file,
                                   GFileInfo         *info,
                                   DoryThumbSize      size,
                                   GCancellable      *cancellable,
                                   DoryThumbnailFunc  callback,
                                   gpointer           user_data);

/* TRUE when the content type is something tumbler can thumbnail (image,
 * video, pdf, ...).  Used to avoid useless requests. */
gboolean dory_thumbnail_supported (const char *content_type);

/* Called when tumbler's list of supported types arrives, which can be
 * after the first folder was shown: views should ask again then. */
typedef void (*DoryThumbSupportedFunc) (gpointer data);
void dory_thumbnail_watch_supported (DoryThumbSupportedFunc func, gpointer data);
void dory_thumbnail_unwatch_supported (gpointer data);

G_END_DECLS

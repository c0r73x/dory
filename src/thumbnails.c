/* thumbnails.c: thumbnails from the freedesktop cache and tumbler.
 *
 * Lookups are answered from an in-memory LRU of textures.  Misses read the
 * freedesktop thumbnail cache ($XDG_CACHE_HOME/thumbnails) in a worker
 * thread; a thumbnail is valid when its Thumb::URI and Thumb::MTime text
 * chunks match the file.  When the cache has nothing usable the request is
 * handed to tumbler (org.freedesktop.thumbnails.Thumbnailer1) and the cache
 * is read again once tumbler reports the file ready.  Dory never generates
 * thumbnails itself.
 *
 * Everything except the worker thread runs on the main thread.
 */
#include "config.h"

#include "thumbnails.h"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <string.h>

#define LRU_MAX_TEXTURES 500
#define LRU_MAX_BYTES (384 * 1024 * 1024)
#define NEGATIVE_MAX 5000
#define BATCH_DELAY_MS 25
#define BATCH_TIMEOUT_S 120
#define N_FLAVORS 4

#define TUMBLER_NAME "org.freedesktop.thumbnails.Thumbnailer1"
#define TUMBLER_PATH "/org/freedesktop/thumbnails/Thumbnailer1"
#define TUMBLER_IFACE "org.freedesktop.thumbnails.Thumbnailer1"

static const char *const flavor_names[N_FLAVORS] = {
  "normal", "large", "x-large", "xx-large"
};
static const int flavor_pixels[N_FLAVORS] = { 128, 256, 512, 1024 };

DoryThumbSize
dory_thumb_size_for_pixels (int pixels)
{
  if (pixels <= 128)
    return DORY_THUMB_NORMAL;
  if (pixels <= 256)
    return DORY_THUMB_LARGE;
  if (pixels <= 512)
    return DORY_THUMB_XLARGE;
  return DORY_THUMB_XXLARGE;
}

static int
flavor_index (DoryThumbSize size)
{
  switch (size)
    {
    case DORY_THUMB_NORMAL:
      return 0;
    case DORY_THUMB_LARGE:
      return 1;
    case DORY_THUMB_XLARGE:
      return 2;
    case DORY_THUMB_XXLARGE:
    default:
      return 3;
    }
}

/* ------------------------------------------------------------------ */
/* Supported content types                                              */
/* ------------------------------------------------------------------ */

/* Set once from tumbler's GetSupported reply, never modified afterwards. */
static GHashTable *tumbler_mimes;

typedef struct
{
  DoryThumbSupportedFunc func;
  gpointer data;
} SupportedWatch;

static GArray *supported_watches;   /* of SupportedWatch */

static void tumbler_ensure_checked (void);

void
dory_thumbnail_watch_supported (DoryThumbSupportedFunc func, gpointer data)
{
  SupportedWatch w = { func, data };

  if (supported_watches == NULL)
    supported_watches = g_array_new (FALSE, FALSE, sizeof (SupportedWatch));
  g_array_append_val (supported_watches, w);
}

void
dory_thumbnail_unwatch_supported (gpointer data)
{
  for (guint i = 0; supported_watches != NULL && i < supported_watches->len; i++)
    if (g_array_index (supported_watches, SupportedWatch, i).data == data)
      {
        g_array_remove_index (supported_watches, i);
        return;
      }
}

static const char *const fallback_prefixes[] = {
  "image/",
  "video/",
  "font/",
  "application/vnd.oasis.opendocument.",
  "application/vnd.openxmlformats-officedocument.",
  "application/vnd.ms-",
};

static const char *const fallback_types[] = {
  "application/pdf",
  "application/x-pdf",
  "application/postscript",
  "application/epub+zip",
  "application/msword",
  "application/rtf",
  "application/x-font-ttf",
  "application/x-font-otf",
  "application/x-font-type1",
  "application/vnd.comicbook+zip",
  "application/x-cbz",
};

gboolean
dory_thumbnail_supported (const char *content_type)
{
  g_autofree char *mime = NULL;

  if (content_type == NULL || *content_type == '\0')
    return FALSE;

  mime = g_content_type_get_mime_type (content_type);
  if (mime == NULL)
    mime = g_strdup (content_type);

  if (tumbler_mimes != NULL)
    return g_hash_table_contains (tumbler_mimes, mime);
  /* Until tumbler's own list arrives (watchers are told), guess.  Ask
   * for it now: a folder of types only tumbler knows would otherwise
   * never make the request that fetches it. */
  tumbler_ensure_checked ();

  for (gsize i = 0; i < G_N_ELEMENTS (fallback_types); i++)
    if (strcmp (mime, fallback_types[i]) == 0)
      return TRUE;
  for (gsize i = 0; i < G_N_ELEMENTS (fallback_prefixes); i++)
    if (g_str_has_prefix (mime, fallback_prefixes[i]))
      return TRUE;
  return FALSE;
}

/* ------------------------------------------------------------------ */
/* Memory LRU and negative cache                                        */
/* ------------------------------------------------------------------ */

typedef struct
{
  char *key;
  GdkTexture *texture;
  guint64 mtime;
  gboolean have_mtime;
  gsize bytes;
  GList link;
} LruEntry;

static GHashTable *lru_table;   /* key -> LruEntry (owned) */
static GQueue lru_queue = G_QUEUE_INIT;  /* head = most recently used */
static gsize lru_bytes;

/* key -> mtime (guint64 boxed in a pointer-sized allocation) */
static GHashTable *negative_table;

static void
lru_entry_free (gpointer data)
{
  LruEntry *e = data;

  g_free (e->key);
  g_clear_object (&e->texture);
  g_free (e);
}

static void
lru_ensure (void)
{
  if (lru_table == NULL)
    lru_table = g_hash_table_new_full (g_str_hash, g_str_equal, NULL,
                                       lru_entry_free);
  if (negative_table == NULL)
    negative_table = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                            g_free);
}

static void
lru_remove (LruEntry *e)
{
  g_queue_unlink (&lru_queue, &e->link);
  lru_bytes -= e->bytes;
  g_hash_table_remove (lru_table, e->key);
}

static void
lru_store (const char *key, GdkTexture *texture, gboolean have_mtime,
           guint64 mtime)
{
  LruEntry *e;
  gsize bytes;

  lru_ensure ();
  e = g_hash_table_lookup (lru_table, key);
  if (e != NULL)
    lru_remove (e);

  bytes = (gsize) gdk_texture_get_width (texture)
          * (gsize) gdk_texture_get_height (texture) * 4;

  e = g_new0 (LruEntry, 1);
  e->key = g_strdup (key);
  e->texture = g_object_ref (texture);
  e->mtime = mtime;
  e->have_mtime = have_mtime;
  e->bytes = bytes;
  e->link.data = e;
  g_hash_table_insert (lru_table, e->key, e);
  g_queue_push_head_link (&lru_queue, &e->link);
  lru_bytes += bytes;

  while (lru_queue.length > 1
         && (lru_queue.length > LRU_MAX_TEXTURES || lru_bytes > LRU_MAX_BYTES))
    lru_remove (lru_queue.tail->data);
}

static void
negative_store (const char *key, guint64 mtime)
{
  guint64 *value;

  lru_ensure ();
  if (g_hash_table_size (negative_table) >= NEGATIVE_MAX)
    g_hash_table_remove_all (negative_table);
  value = g_new (guint64, 1);
  *value = mtime;
  g_hash_table_replace (negative_table, g_strdup (key), value);
}

/* ------------------------------------------------------------------ */
/* PNG text chunks and decoding (worker thread)                         */
/* ------------------------------------------------------------------ */

static guint32
read_be32 (const guint8 *p)
{
  return ((guint32) p[0] << 24) | ((guint32) p[1] << 16)
         | ((guint32) p[2] << 8) | (guint32) p[3];
}

/* Extracts Thumb::URI and Thumb::MTime from tEXt and uncompressed iTXt
 * chunks.  Returns FALSE when the data is not a PNG. */
static gboolean
png_get_thumb_text (const guint8 *data, gsize len, char **uri, char **mtime)
{
  static const guint8 signature[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
  gsize pos = 8;

  *uri = NULL;
  *mtime = NULL;
  if (len < 8 || memcmp (data, signature, 8) != 0)
    return FALSE;

  while (len - pos >= 12)
    {
      guint32 clen = read_be32 (data + pos);
      const guint8 *type = data + pos + 4;
      const guint8 *cdata = data + pos + 8;
      const guint8 *nul;
      const guint8 *value = NULL;
      gsize klen;
      gsize vlen = 0;
      char **target = NULL;

      if (clen > len - pos - 12)
        break;
      if (memcmp (type, "IEND", 4) == 0)
        break;

      if (memcmp (type, "tEXt", 4) == 0 || memcmp (type, "iTXt", 4) == 0)
        {
          nul = memchr (cdata, '\0', clen);
          if (nul != NULL)
            {
              klen = (gsize) (nul - cdata);
              if (klen == 12 && memcmp (cdata, "Thumb::MTime", 12) == 0)
                target = mtime;
              else if (klen == 10 && memcmp (cdata, "Thumb::URI", 10) == 0)
                target = uri;
            }
          else
            klen = 0;

          if (target != NULL && *target == NULL)
            {
              const guint8 *end = cdata + clen;
              const guint8 *p = nul + 1;

              if (type[0] == 't')
                value = p;
              else if (end - p >= 2 && p[0] == 0)
                {
                  /* iTXt: compression flag, method, language tag,
                   * translated keyword, text.  Only uncompressed text. */
                  p += 2;
                  p = memchr (p, '\0', (gsize) (end - p));
                  if (p != NULL)
                    p = memchr (p + 1, '\0', (gsize) (end - p - 1));
                  if (p != NULL)
                    value = p + 1;
                }
              if (value != NULL)
                {
                  vlen = (gsize) (end - value);
                  *target = g_strndup ((const char *) value, vlen);
                }
            }
        }

      pos += 12 + (gsize) clen;
    }

  return TRUE;
}

/* Microseconds of time::modified, or -1 when @info lacks them. */
static int
info_mtime_usec (GFileInfo *info)
{
  if (!g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC))
    return -1;
  return (int) g_file_info_get_attribute_uint32 (info,
                                                 G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC);
}

/* Thumb::MTime is whole seconds, or seconds with a fraction (tumbler 4.20
 * writes "1796147338.712704").  The fraction is compared only when the
 * file's microseconds are known (@usec >= 0). */
static gboolean
thumb_mtime_matches (const char *text, guint64 mtime, int usec)
{
  g_autofree char *copy = g_strstrip (g_strdup (text));
  char *dot = strchr (copy, '.');
  guint64 value;

  if (dot != NULL)
    *dot = '\0';
  if (!g_ascii_string_to_unsigned (copy, 10, 0, G_MAXUINT64, &value, NULL)
      || value != mtime)
    return FALSE;
  if (dot == NULL || usec < 0)
    return TRUE;

  /* Up to six fraction digits, padded: ".7127" is 712700 us. */
  const char *frac = dot + 1;
  guint64 t_usec = 0;
  int digits = 0;

  for (; frac[digits] != '\0'; digits++)
    {
      if (!g_ascii_isdigit (frac[digits]))
        return FALSE;
      if (digits < 6)
        t_usec = t_usec * 10 + (guint64) (frac[digits] - '0');
    }
  if (digits == 0)
    return FALSE;
  for (int i = digits; i < 6; i++)
    t_usec *= 10;
  /* Fewer than six digits means the writer rounded; compare at its precision. */
  if (digits < 6)
    {
      guint64 scale = 1;
      for (int i = digits; i < 6; i++)
        scale *= 10;
      return t_usec / scale == (guint64) usec / scale;
    }
  return t_usec == (guint64) usec;
}

static gboolean
thumb_is_valid (GBytes *bytes, const char *uri, guint64 mtime, int usec)
{
  g_autofree char *t_uri = NULL;
  g_autofree char *t_mtime = NULL;
  gsize len;
  const guint8 *data = g_bytes_get_data (bytes, &len);

  if (!png_get_thumb_text (data, len, &t_uri, &t_mtime))
    return FALSE;
  if (t_uri == NULL || t_mtime == NULL)
    return FALSE;
  if (strcmp (t_uri, uri) != 0)
    return FALSE;
  return thumb_mtime_matches (t_mtime, mtime, usec);
}

static GdkTexture *
texture_from_pixbuf (GdkPixbuf *pixbuf)
{
  g_autoptr(GBytes) pixels = gdk_pixbuf_read_pixel_bytes (pixbuf);

  return gdk_memory_texture_new (gdk_pixbuf_get_width (pixbuf),
                                 gdk_pixbuf_get_height (pixbuf),
                                 gdk_pixbuf_get_has_alpha (pixbuf)
                                   ? GDK_MEMORY_R8G8B8A8
                                   : GDK_MEMORY_R8G8B8,
                                 pixels,
                                 (gsize) gdk_pixbuf_get_rowstride (pixbuf));
}

/* Decodes a cached PNG.  When @max_pixels > 0 the result is scaled down to
 * fit in that box, so larger flavours do not bloat the memory cache. */
static GdkTexture *
decode_thumbnail (GBytes *bytes, int max_pixels, GCancellable *cancellable)
{
  g_autoptr(GInputStream) stream = NULL;
  g_autoptr(GdkPixbuf) pixbuf = NULL;
  int w, h;

  if (max_pixels <= 0)
    return gdk_texture_new_from_bytes (bytes, NULL);

  stream = g_memory_input_stream_new_from_bytes (bytes);
  pixbuf = gdk_pixbuf_new_from_stream (stream, cancellable, NULL);
  if (pixbuf == NULL)
    return NULL;

  w = gdk_pixbuf_get_width (pixbuf);
  h = gdk_pixbuf_get_height (pixbuf);
  if (w > max_pixels || h > max_pixels)
    {
      GdkPixbuf *scaled;
      int sw, sh;

      if (w >= h)
        {
          sw = max_pixels;
          sh = MAX (1, (int) ((gint64) h * max_pixels / w));
        }
      else
        {
          sh = max_pixels;
          sw = MAX (1, (int) ((gint64) w * max_pixels / h));
        }
      scaled = gdk_pixbuf_scale_simple (pixbuf, sw, sh, GDK_INTERP_BILINEAR);
      if (scaled == NULL)
        return NULL;
      g_object_unref (pixbuf);
      pixbuf = scaled;
    }

  return texture_from_pixbuf (pixbuf);
}

static GBytes *
read_valid_thumb (const char *path, const char *uri, guint64 mtime, int usec)
{
  char *contents = NULL;
  gsize len = 0;
  g_autoptr(GBytes) bytes = NULL;

  if (!g_file_get_contents (path, &contents, &len, NULL))
    return NULL;
  bytes = g_bytes_new_take (contents, len);
  if (!thumb_is_valid (bytes, uri, mtime, usec))
    return NULL;
  return g_steal_pointer (&bytes);
}

/* A fail entry lives in $cache/thumbnails/fail/<application>/<md5>.png. */
static gboolean
has_fail_entry (const char *root, const char *name, const char *uri,
                guint64 mtime, int usec)
{
  g_autofree char *fail_dir = g_build_filename (root, "fail", NULL);
  g_autoptr(GDir) dir = g_dir_open (fail_dir, 0, NULL);
  const char *app;

  if (dir == NULL)
    return FALSE;
  while ((app = g_dir_read_name (dir)) != NULL)
    {
      g_autofree char *path = g_build_filename (fail_dir, app, name, NULL);
      g_autoptr(GBytes) bytes = read_valid_thumb (path, uri, mtime, usec);

      if (bytes != NULL)
        return TRUE;
    }
  return FALSE;
}

typedef struct
{
  char *uri;
  GFile *file;
  char *root;
  int flavor;
  guint64 mtime;
  int mtime_usec;        /* -1 when unknown */
  gboolean have_mtime;
  char *content_type;
  gboolean check_fail;
} LoadData;

typedef struct
{
  GdkTexture *texture;
  gboolean exact;        /* flavor >= requested */
  gboolean failed;       /* a valid fail entry exists */
  gboolean is_dir;
  gboolean have_mtime;
  guint64 mtime;
  int mtime_usec;        /* -1 when unknown */
  char *content_type;
} LoadResult;

static void
load_data_free (gpointer data)
{
  LoadData *d = data;

  g_free (d->uri);
  g_clear_object (&d->file);
  g_free (d->root);
  g_free (d->content_type);
  g_free (d);
}

static void
load_result_free (gpointer data)
{
  LoadResult *r = data;

  g_clear_object (&r->texture);
  g_free (r->content_type);
  g_free (r);
}

static void
load_thread (GTask        *task,
             gpointer      source_object,
             gpointer      task_data,
             GCancellable *cancellable)
{
  LoadData *d = task_data;
  LoadResult *r = g_new0 (LoadResult, 1);
  g_autofree char *md5 = NULL;
  g_autofree char *name = NULL;
  int order[N_FLAVORS];
  int n = 0;

  r->have_mtime = d->have_mtime;
  r->mtime = d->mtime;
  r->mtime_usec = d->mtime_usec;
  r->content_type = g_strdup (d->content_type);

  if (!r->have_mtime || r->content_type == NULL)
    {
      g_autoptr(GFileInfo) info = NULL;

      info = g_file_query_info (d->file,
                                G_FILE_ATTRIBUTE_STANDARD_TYPE ","
                                G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE ","
                                G_FILE_ATTRIBUTE_TIME_MODIFIED ","
                                G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC,
                                G_FILE_QUERY_INFO_NONE, cancellable, NULL);
      if (info == NULL)
        goto out;
      if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
        {
          r->is_dir = TRUE;
          goto out;
        }
      if (r->content_type == NULL
          && g_file_info_has_attribute (info,
                                        G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE))
        r->content_type = g_strdup (g_file_info_get_content_type (info));
      if (!r->have_mtime
          && g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_TIME_MODIFIED))
        {
          r->mtime = g_file_info_get_attribute_uint64 (
            info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
          r->mtime_usec = info_mtime_usec (info);
          r->have_mtime = TRUE;
        }
    }

  /* Without an mtime no cached thumbnail can be validated. */
  if (!r->have_mtime)
    goto out;

  md5 = g_compute_checksum_for_string (G_CHECKSUM_MD5, d->uri, -1);
  name = g_strconcat (md5, ".png", NULL);

  /* Best flavour >= requested, else the largest smaller one. */
  for (int f = d->flavor; f < N_FLAVORS; f++)
    order[n++] = f;
  for (int f = d->flavor - 1; f >= 0; f--)
    order[n++] = f;

  for (int i = 0; i < n; i++)
    {
      int f = order[i];
      g_autofree char *path = NULL;
      g_autoptr(GBytes) bytes = NULL;
      GdkTexture *texture;

      if (g_cancellable_is_cancelled (cancellable))
        goto out;

      path = g_build_filename (d->root, flavor_names[f], name, NULL);
      bytes = read_valid_thumb (path, d->uri, r->mtime, r->mtime_usec);
      if (bytes == NULL)
        continue;
      texture = decode_thumbnail (bytes,
                                  f > d->flavor ? flavor_pixels[d->flavor] : 0,
                                  cancellable);
      if (texture == NULL)
        continue;
      r->texture = texture;
      r->exact = f >= d->flavor;
      break;
    }

  if (!r->exact && d->check_fail)
    r->failed = has_fail_entry (d->root, name, d->uri, r->mtime,
                                r->mtime_usec);

out:
  g_task_return_pointer (task, r, load_result_free);
}

/* ------------------------------------------------------------------ */
/* Pending requests                                                     */
/* ------------------------------------------------------------------ */

typedef struct _Pending Pending;

typedef struct
{
  Pending *pending;
  DoryThumbnailFunc callback;
  gpointer user_data;
  GCancellable *cancellable;
  gulong handler_id;
  int cancelled;   /* atomic */
} Waiter;

struct _Pending
{
  int ref_count;
  char *key;
  char *uri;
  GFile *file;
  int flavor;           /* requested */
  int tumbler_flavor;   /* flavour asked from tumbler */
  gboolean have_mtime;
  guint64 mtime;
  int mtime_usec;              /* -1 when unknown */
  char *content_type;
  GCancellable *cancellable;   /* internal, cancelled when nobody waits */
  GPtrArray *waiters;
  int live;                    /* atomic: waiters not cancelled */
  GdkTexture *fallback;        /* smaller flavour found in the cache */
  gboolean done;
};

static GHashTable *pending_table;   /* key -> Pending (ref) */

static Pending *
pending_ref (Pending *p)
{
  p->ref_count++;
  return p;
}

static void
waiter_free (gpointer data)
{
  Waiter *w = data;

  g_clear_object (&w->cancellable);
  g_free (w);
}

static void
pending_unref (gpointer data)
{
  Pending *p = data;

  if (--p->ref_count > 0)
    return;
  /* Waiters are always disconnected by pending_finish before the last
   * reference goes away; a non-finished pending is never released. */
  g_free (p->key);
  g_free (p->uri);
  g_clear_object (&p->file);
  g_free (p->content_type);
  g_clear_object (&p->cancellable);
  g_clear_pointer (&p->waiters, g_ptr_array_unref);
  g_clear_object (&p->fallback);
  g_free (p);
}

static gboolean
pending_is_dead (Pending *p)
{
  return p->done || g_cancellable_is_cancelled (p->cancellable);
}

static void
waiter_cancelled_cb (GCancellable *cancellable, gpointer data)
{
  Waiter *w = data;

  if (!g_atomic_int_compare_and_exchange (&w->cancelled, 0, 1))
    return;
  if (g_atomic_int_dec_and_test (&w->pending->live))
    g_cancellable_cancel (w->pending->cancellable);
}

static void
pending_add_waiter (Pending           *p,
                    GCancellable      *cancellable,
                    DoryThumbnailFunc  callback,
                    gpointer           user_data)
{
  Waiter *w = g_new0 (Waiter, 1);

  w->pending = p;
  w->callback = callback;
  w->user_data = user_data;
  g_ptr_array_add (p->waiters, w);
  g_atomic_int_inc (&p->live);
  if (cancellable != NULL)
    {
      w->cancellable = g_object_ref (cancellable);
      w->handler_id = g_cancellable_connect (cancellable,
                                             G_CALLBACK (waiter_cancelled_cb),
                                             w, NULL);
    }
}

static Pending *
pending_new (const char *key, const char *uri, GFile *file, int flavor)
{
  Pending *p = g_new0 (Pending, 1);

  p->ref_count = 1;
  p->mtime_usec = -1;
  p->key = g_strdup (key);
  p->uri = g_strdup (uri);
  p->file = g_object_ref (file);
  p->flavor = flavor;
  p->tumbler_flavor = flavor;
  p->cancellable = g_cancellable_new ();
  p->waiters = g_ptr_array_new_with_free_func (waiter_free);
  return p;
}

/* Calls every waiter whose cancellable is not cancelled, exactly once. */
static void
pending_finish (Pending *p, GdkTexture *texture)
{
  g_autoptr(GPtrArray) waiters = NULL;

  if (p->done)
    return;
  p->done = TRUE;
  pending_ref (p);

  if (pending_table != NULL && g_hash_table_lookup (pending_table, p->key) == p)
    g_hash_table_remove (pending_table, p->key);

  waiters = g_steal_pointer (&p->waiters);
  p->waiters = g_ptr_array_new_with_free_func (waiter_free);

  for (guint i = 0; i < waiters->len; i++)
    {
      Waiter *w = g_ptr_array_index (waiters, i);

      if (w->cancellable != NULL)
        g_cancellable_disconnect (w->cancellable, w->handler_id);
      w->handler_id = 0;
    }
  for (guint i = 0; i < waiters->len; i++)
    {
      Waiter *w = g_ptr_array_index (waiters, i);

      if (w->cancellable != NULL && g_cancellable_is_cancelled (w->cancellable))
        continue;
      w->callback (p->file, texture, w->user_data);
    }

  pending_unref (p);
}

/* Delivers the smaller flavour (if any) or NULL, remembering a miss. */
static void
pending_finish_fallback (Pending *p, gboolean remember_miss)
{
  if (p->fallback == NULL && remember_miss && p->have_mtime)
    negative_store (p->key, p->mtime);
  pending_finish (p, p->fallback);
}

static gboolean
finish_null_idle (gpointer data)
{
  pending_finish (data, NULL);
  return G_SOURCE_REMOVE;
}

/* ------------------------------------------------------------------ */
/* Tumbler                                                              */
/* ------------------------------------------------------------------ */

typedef enum
{
  TUMBLER_UNKNOWN,
  TUMBLER_CHECKING,
  TUMBLER_AVAILABLE,
  TUMBLER_UNAVAILABLE,
} TumblerState;

typedef struct
{
  guint handle;
  GPtrArray *pendings;   /* Pending refs not yet answered */
  guint timeout_id;
} Batch;

static TumblerState tumbler_state = TUMBLER_UNKNOWN;
static GDBusConnection *tumbler_bus;
static GPtrArray *tumbler_waiting;          /* pendings during the check */
static GPtrArray *queued[N_FLAVORS];        /* pendings not yet sent */
static guint flush_ids[N_FLAVORS];
static GHashTable *sent_batches;            /* handle -> Batch */
static guint tumbler_flavors_mask = 0xf;    /* flavours tumbler supports */

static void start_load (Pending *p, gboolean after_tumbler);

static void
batch_free (gpointer data)
{
  Batch *b = data;

  g_clear_handle_id (&b->timeout_id, g_source_remove);
  g_ptr_array_unref (b->pendings);
  g_free (b);
}

/* Re-reads the cache for every remaining pending and drops the batch. */
static void
batch_complete (Batch *b)
{
  g_autoptr(GPtrArray) pendings = g_ptr_array_ref (b->pendings);

  g_hash_table_remove (sent_batches, GUINT_TO_POINTER (b->handle));
  for (guint i = 0; i < pendings->len; i++)
    start_load (g_ptr_array_index (pendings, i), TRUE);
}

static gboolean
batch_timeout_cb (gpointer data)
{
  Batch *b = data;

  b->timeout_id = 0;
  batch_complete (b);
  return G_SOURCE_REMOVE;
}

static gboolean
batch_all_dead (Batch *b)
{
  for (guint i = 0; i < b->pendings->len; i++)
    if (!pending_is_dead (g_ptr_array_index (b->pendings, i)))
      return FALSE;
  return TRUE;
}

static void
dequeue_dead_batches (void)
{
  GHashTableIter iter;
  gpointer value;
  g_autoptr(GPtrArray) dead = g_ptr_array_new ();

  if (sent_batches == NULL)
    return;
  g_hash_table_iter_init (&iter, sent_batches);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    if (batch_all_dead (value))
      g_ptr_array_add (dead, value);

  for (guint i = 0; i < dead->len; i++)
    {
      Batch *b = g_ptr_array_index (dead, i);
      g_autoptr(GPtrArray) pendings = g_ptr_array_ref (b->pendings);

      g_dbus_connection_call (tumbler_bus, TUMBLER_NAME, TUMBLER_PATH,
                              TUMBLER_IFACE, "Dequeue",
                              g_variant_new ("(u)", b->handle), NULL,
                              G_DBUS_CALL_FLAGS_NO_AUTO_START, -1, NULL,
                              NULL, NULL);
      g_hash_table_remove (sent_batches, GUINT_TO_POINTER (b->handle));
      for (guint j = 0; j < pendings->len; j++)
        pending_finish (g_ptr_array_index (pendings, j), NULL);
    }
}

static void
queue_reply_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  Batch *b = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) reply = NULL;

  reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), res,
                                         &error);
  if (reply == NULL)
    {
      g_debug ("tumbler Queue failed: %s", error->message);
      for (guint i = 0; i < b->pendings->len; i++)
        pending_finish_fallback (g_ptr_array_index (b->pendings, i), FALSE);
      batch_free (b);
      return;
    }

  g_variant_get (reply, "(u)", &b->handle);
  if (sent_batches == NULL)
    sent_batches = g_hash_table_new_full (g_direct_hash, g_direct_equal,
                                          NULL, batch_free);
  g_hash_table_replace (sent_batches, GUINT_TO_POINTER (b->handle), b);
  b->timeout_id = g_timeout_add_seconds (BATCH_TIMEOUT_S, batch_timeout_cb, b);
}

static gboolean
flush_batch_cb (gpointer data)
{
  int flavor = GPOINTER_TO_INT (data);
  g_autoptr(GPtrArray) pendings = g_steal_pointer (&queued[flavor]);
  GVariantBuilder uris;
  GVariantBuilder mimes;
  Batch *b;

  flush_ids[flavor] = 0;
  dequeue_dead_batches ();
  if (pendings == NULL)
    return G_SOURCE_REMOVE;

  b = g_new0 (Batch, 1);
  b->pendings = g_ptr_array_new_with_free_func (pending_unref);
  g_variant_builder_init (&uris, G_VARIANT_TYPE_STRING_ARRAY);
  g_variant_builder_init (&mimes, G_VARIANT_TYPE_STRING_ARRAY);

  for (guint i = 0; i < pendings->len; i++)
    {
      Pending *p = g_ptr_array_index (pendings, i);
      g_autofree char *mime = NULL;

      if (pending_is_dead (p))
        {
          pending_finish (p, NULL);
          continue;
        }
      mime = p->content_type ? g_content_type_get_mime_type (p->content_type)
                             : NULL;
      g_variant_builder_add (&uris, "s", p->uri);
      g_variant_builder_add (&mimes, "s",
                             mime ? mime : "application/octet-stream");
      g_ptr_array_add (b->pendings, pending_ref (p));
    }

  if (b->pendings->len == 0)
    {
      g_variant_builder_clear (&uris);
      g_variant_builder_clear (&mimes);
      batch_free (b);
      return G_SOURCE_REMOVE;
    }

  g_dbus_connection_call (tumbler_bus, TUMBLER_NAME, TUMBLER_PATH,
                          TUMBLER_IFACE, "Queue",
                          g_variant_new ("(asasssu)", &uris, &mimes,
                                         flavor_names[flavor], "foreground",
                                         0u),
                          G_VARIANT_TYPE ("(u)"), G_DBUS_CALL_FLAGS_NONE, -1,
                          NULL, queue_reply_cb, b);
  return G_SOURCE_REMOVE;
}

static int
tumbler_flavor_for (int flavor)
{
  for (int f = flavor; f < N_FLAVORS; f++)
    if (tumbler_flavors_mask & (1u << f))
      return f;
  for (int f = flavor - 1; f >= 0; f--)
    if (tumbler_flavors_mask & (1u << f))
      return f;
  return flavor;
}

static void
tumbler_enqueue (Pending *p)
{
  int f = tumbler_flavor_for (p->flavor);

  p->tumbler_flavor = f;
  if (queued[f] == NULL)
    queued[f] = g_ptr_array_new_with_free_func (pending_unref);
  g_ptr_array_add (queued[f], pending_ref (p));
  if (flush_ids[f] == 0)
    flush_ids[f] = g_timeout_add (BATCH_DELAY_MS, flush_batch_cb,
                                  GINT_TO_POINTER (f));
}

/* Finds the batch a signal refers to; NULL for other clients' handles. */
static Batch *
batch_lookup (guint handle)
{
  if (sent_batches == NULL)
    return NULL;
  return g_hash_table_lookup (sent_batches, GUINT_TO_POINTER (handle));
}

/* Removes and returns (as a new array) the pendings for @uris. */
static GPtrArray *
batch_take_uris (Batch *b, const char *const *uris)
{
  GPtrArray *taken = g_ptr_array_new_with_free_func (pending_unref);

  for (guint i = 0; i < b->pendings->len;)
    {
      Pending *p = g_ptr_array_index (b->pendings, i);

      if (g_strv_contains (uris, p->uri))
        {
          g_ptr_array_add (taken, pending_ref (p));
          g_ptr_array_remove_index_fast (b->pendings, i);
        }
      else
        i++;
    }
  return taken;
}

static void
tumbler_signal_cb (GDBusConnection *connection,
                   const char      *sender_name,
                   const char      *object_path,
                   const char      *interface_name,
                   const char      *signal_name,
                   GVariant        *parameters,
                   gpointer         user_data)
{
  guint handle;
  Batch *b;

  if (strcmp (signal_name, "Ready") == 0
      && g_variant_is_of_type (parameters, G_VARIANT_TYPE ("(uas)")))
    {
      g_autofree const char **uris = NULL;
      g_autoptr(GPtrArray) taken = NULL;

      g_variant_get (parameters, "(u^a&s)", &handle, &uris);
      b = batch_lookup (handle);
      if (b == NULL)
        return;
      taken = batch_take_uris (b, uris);
      for (guint i = 0; i < taken->len; i++)
        start_load (g_ptr_array_index (taken, i), TRUE);
    }
  else if (strcmp (signal_name, "Error") == 0
           && g_variant_is_of_type (parameters, G_VARIANT_TYPE ("(uasis)")))
    {
      g_autofree const char **uris = NULL;
      g_autoptr(GPtrArray) taken = NULL;
      const char *message;
      gint32 code;

      g_variant_get (parameters, "(u^a&si&s)", &handle, &uris, &code,
                     &message);
      b = batch_lookup (handle);
      if (b == NULL)
        return;
      g_debug ("tumbler error %d: %s", code, message);
      taken = batch_take_uris (b, uris);
      for (guint i = 0; i < taken->len; i++)
        pending_finish_fallback (g_ptr_array_index (taken, i), TRUE);
    }
  else if (strcmp (signal_name, "Finished") == 0
           && g_variant_is_of_type (parameters, G_VARIANT_TYPE ("(u)")))
    {
      g_variant_get (parameters, "(u)", &handle);
      b = batch_lookup (handle);
      if (b != NULL)
        batch_complete (b);
    }
}

static void
tumbler_vanished_cb (GDBusConnection *connection,
                     const char      *name,
                     gpointer         user_data)
{
  g_autoptr(GList) batches = NULL;

  /* Batches that were sent will never see Finished; settle them from
   * whatever the cache holds now.  Tumbler is restarted by activation on
   * the next Queue. */
  if (sent_batches == NULL)
    return;
  batches = g_hash_table_get_values (sent_batches);
  for (GList *l = batches; l != NULL; l = l->next)
    batch_complete (l->data);
}

static void
get_supported_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  g_autoptr(GVariant) reply = NULL;
  g_autoptr(GVariantIter) schemes = NULL;
  g_autoptr(GVariantIter) mimes = NULL;
  GHashTable *table;
  const char *scheme;
  const char *mime;

  reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), res,
                                         NULL);
  if (reply == NULL)
    return;
  g_variant_get (reply, "(asas)", &schemes, &mimes);
  table = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  /* The two arrays are parallel: (scheme[i], mime[i]) pairs. */
  while (g_variant_iter_next (schemes, "&s", &scheme)
         && g_variant_iter_next (mimes, "&s", &mime))
    g_hash_table_add (table, g_strdup (mime));
  if (g_hash_table_size (table) == 0)
    {
      g_hash_table_unref (table);
      return;
    }
  if (tumbler_mimes != NULL)
    {
      g_hash_table_unref (table);
      return;
    }
  tumbler_mimes = table;
  /* Copied: a callback may unwatch. */
  if (supported_watches != NULL && supported_watches->len > 0)
    {
      g_autoptr (GArray) watches = g_array_copy (supported_watches);
      for (guint i = 0; i < watches->len; i++)
        {
          SupportedWatch *w = &g_array_index (watches, SupportedWatch, i);
          w->func (w->data);
        }
    }
}

static void
get_flavors_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  g_autoptr(GVariant) reply = NULL;
  g_autoptr(GVariantIter) iter = NULL;
  const char *name;
  guint mask = 0;

  reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), res,
                                         NULL);
  if (reply == NULL)
    return;
  g_variant_get (reply, "(as)", &iter);
  while (g_variant_iter_next (iter, "&s", &name))
    for (int f = 0; f < N_FLAVORS; f++)
      if (strcmp (name, flavor_names[f]) == 0)
        mask |= 1u << f;
  if (mask != 0)
    tumbler_flavors_mask = mask;
}

static void
tumbler_resolved (gboolean available)
{
  g_autoptr(GPtrArray) waiting = g_steal_pointer (&tumbler_waiting);

  tumbler_state = available ? TUMBLER_AVAILABLE : TUMBLER_UNAVAILABLE;
  if (available)
    {
      g_dbus_connection_signal_subscribe (tumbler_bus, TUMBLER_NAME,
                                          TUMBLER_IFACE, NULL, TUMBLER_PATH,
                                          NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                          tumbler_signal_cb, NULL, NULL);
      g_bus_watch_name_on_connection (tumbler_bus, TUMBLER_NAME,
                                      G_BUS_NAME_WATCHER_FLAGS_NONE, NULL,
                                      tumbler_vanished_cb, NULL, NULL);
      g_dbus_connection_call (tumbler_bus, TUMBLER_NAME, TUMBLER_PATH,
                              TUMBLER_IFACE, "GetSupported", NULL,
                              G_VARIANT_TYPE ("(asas)"),
                              G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                              get_supported_cb, NULL);
      g_dbus_connection_call (tumbler_bus, TUMBLER_NAME, TUMBLER_PATH,
                              TUMBLER_IFACE, "GetFlavors", NULL,
                              G_VARIANT_TYPE ("(as)"),
                              G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                              get_flavors_cb, NULL);
    }

  if (waiting == NULL)
    return;
  for (guint i = 0; i < waiting->len; i++)
    {
      Pending *p = g_ptr_array_index (waiting, i);

      if (pending_is_dead (p))
        pending_finish (p, NULL);
      else if (available)
        tumbler_enqueue (p);
      else
        pending_finish_fallback (p, TRUE);
    }
}

static void
list_activatable_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  g_autoptr(GVariant) reply = NULL;
  g_autofree const char **names = NULL;

  reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), res,
                                         NULL);
  if (reply == NULL)
    {
      tumbler_resolved (FALSE);
      return;
    }
  g_variant_get (reply, "(^a&s)", &names);
  tumbler_resolved (names != NULL && g_strv_contains (names, TUMBLER_NAME));
}

static void
name_has_owner_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  g_autoptr(GVariant) reply = NULL;
  gboolean owned = FALSE;

  reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), res,
                                         NULL);
  if (reply != NULL)
    g_variant_get (reply, "(b)", &owned);
  if (owned)
    {
      tumbler_resolved (TRUE);
      return;
    }
  g_dbus_connection_call (tumbler_bus, "org.freedesktop.DBus",
                          "/org/freedesktop/DBus", "org.freedesktop.DBus",
                          "ListActivatableNames", NULL,
                          G_VARIANT_TYPE ("(as)"), G_DBUS_CALL_FLAGS_NONE, -1,
                          NULL, list_activatable_cb, NULL);
}

static void
bus_get_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  g_autoptr(GError) error = NULL;

  tumbler_bus = g_bus_get_finish (res, &error);
  if (tumbler_bus == NULL)
    {
      g_debug ("no session bus: %s", error->message);
      tumbler_resolved (FALSE);
      return;
    }
  g_dbus_connection_call (tumbler_bus, "org.freedesktop.DBus",
                          "/org/freedesktop/DBus", "org.freedesktop.DBus",
                          "NameHasOwner", g_variant_new ("(s)", TUMBLER_NAME),
                          G_VARIANT_TYPE ("(b)"), G_DBUS_CALL_FLAGS_NONE, -1,
                          NULL, name_has_owner_cb, NULL);
}

static void
tumbler_ensure_checked (void)
{
  if (tumbler_state != TUMBLER_UNKNOWN)
    return;
  tumbler_state = TUMBLER_CHECKING;
  g_bus_get (G_BUS_TYPE_SESSION, NULL, bus_get_cb, NULL);
}

/* Hands a cache miss to tumbler (or settles it when there is none). */
static void
tumbler_request (Pending *p)
{
  tumbler_ensure_checked ();
  switch (tumbler_state)
    {
    case TUMBLER_AVAILABLE:
      tumbler_enqueue (p);
      break;
    case TUMBLER_UNAVAILABLE:
      pending_finish_fallback (p, TRUE);
      break;
    case TUMBLER_UNKNOWN:
    case TUMBLER_CHECKING:
    default:
      if (tumbler_waiting == NULL)
        tumbler_waiting = g_ptr_array_new_with_free_func (pending_unref);
      g_ptr_array_add (tumbler_waiting, pending_ref (p));
      break;
    }
}

/* ------------------------------------------------------------------ */
/* Cache loading                                                        */
/* ------------------------------------------------------------------ */

typedef struct
{
  Pending *pending;
  gboolean after_tumbler;
} LoadCtx;

static void
load_done_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  LoadCtx *ctx = data;
  Pending *p = ctx->pending;
  gboolean after_tumbler = ctx->after_tumbler;
  LoadResult *r;

  g_free (ctx);
  r = g_task_propagate_pointer (G_TASK (res), NULL);
  if (r == NULL || pending_is_dead (p))
    {
      pending_finish (p, NULL);
      goto out;
    }

  if (r->have_mtime)
    {
      p->have_mtime = TRUE;
      p->mtime = r->mtime;
      p->mtime_usec = r->mtime_usec;
    }
  if (p->content_type == NULL && r->content_type != NULL)
    p->content_type = g_strdup (r->content_type);

  if (r->texture != NULL && r->exact)
    {
      lru_store (p->key, r->texture, p->have_mtime, p->mtime);
      pending_finish (p, r->texture);
      goto out;
    }
  if (r->texture != NULL)
    g_set_object (&p->fallback, r->texture);

  if (r->is_dir || !r->have_mtime
      || !dory_thumbnail_supported (p->content_type))
    {
      pending_finish (p, p->fallback);
      goto out;
    }

  if (after_tumbler || r->failed)
    pending_finish_fallback (p, TRUE);
  else
    tumbler_request (p);

out:
  g_clear_pointer (&r, load_result_free);
  pending_unref (p);
}

static void
start_load (Pending *p, gboolean after_tumbler)
{
  g_autoptr(GTask) task = NULL;
  LoadData *d;
  LoadCtx *ctx;

  if (pending_is_dead (p))
    {
      pending_finish (p, NULL);
      return;
    }

  d = g_new0 (LoadData, 1);
  d->uri = g_strdup (p->uri);
  d->file = g_object_ref (p->file);
  d->root = g_build_filename (g_get_user_cache_dir (), "thumbnails", NULL);
  d->flavor = p->flavor;
  d->have_mtime = p->have_mtime;
  d->mtime = p->mtime;
  d->mtime_usec = p->mtime_usec;
  d->content_type = g_strdup (p->content_type);
  d->check_fail = !after_tumbler;

  ctx = g_new0 (LoadCtx, 1);
  ctx->pending = pending_ref (p);
  ctx->after_tumbler = after_tumbler;

  task = g_task_new (NULL, p->cancellable, load_done_cb, ctx);
  g_task_set_source_tag (task, start_load);
  g_task_set_task_data (task, d, load_data_free);
  g_task_run_in_thread (task, load_thread);
}

/* ------------------------------------------------------------------ */
/* Public lookup                                                        */
/* ------------------------------------------------------------------ */

static const char *
info_content_type (GFileInfo *info)
{
  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE))
    return g_file_info_get_content_type (info);
  if (g_file_info_has_attribute (info,
                                 G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE))
    return g_file_info_get_attribute_string (
      info, G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE);
  return NULL;
}

GdkTexture *
dory_thumbnail_lookup (GFile             *file,
                       GFileInfo         *info,
                       DoryThumbSize      size,
                       GCancellable      *cancellable,
                       DoryThumbnailFunc  callback,
                       gpointer           user_data)
{
  g_autofree char *uri = NULL;
  g_autofree char *key = NULL;
  const char *content_type = NULL;
  gboolean have_mtime = FALSE;
  gboolean skip = FALSE;
  guint64 mtime = 0;
  int mtime_usec = -1;
  int flavor = flavor_index (size);
  LruEntry *e;
  Pending *p;

  g_return_val_if_fail (G_IS_FILE (file), NULL);
  g_return_val_if_fail (callback != NULL, NULL);

  lru_ensure ();
  if (pending_table == NULL)
    pending_table = g_hash_table_new_full (g_str_hash, g_str_equal, NULL,
                                           pending_unref);

  uri = g_file_get_uri (file);
  key = g_strdup_printf ("%s:%s", flavor_names[flavor], uri);

  if (info != NULL)
    {
      content_type = info_content_type (info);
      if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_TIME_MODIFIED))
        {
          have_mtime = TRUE;
          mtime = g_file_info_get_attribute_uint64 (
            info, G_FILE_ATTRIBUTE_TIME_MODIFIED);
          mtime_usec = info_mtime_usec (info);
        }
      if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_TYPE)
          && g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
        skip = TRUE;
      else if (content_type != NULL
               && g_file_info_has_attribute (
                    info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE)
               && !dory_thumbnail_supported (content_type))
        skip = TRUE;
    }

  e = g_hash_table_lookup (lru_table, key);
  if (e != NULL)
    {
      if (!have_mtime || !e->have_mtime || e->mtime == mtime)
        {
          g_queue_unlink (&lru_queue, &e->link);
          g_queue_push_head_link (&lru_queue, &e->link);
          return g_object_ref (e->texture);
        }
      lru_remove (e);
    }

  if (cancellable != NULL && g_cancellable_is_cancelled (cancellable))
    return NULL;

  if (!skip && have_mtime)
    {
      guint64 *miss = g_hash_table_lookup (negative_table, key);

      if (miss != NULL && *miss == mtime)
        skip = TRUE;
    }

  if (skip)
    {
      p = pending_new (key, uri, file, flavor);
      pending_add_waiter (p, cancellable, callback, user_data);
      g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, finish_null_idle, p,
                       pending_unref);
      return NULL;
    }

  p = g_hash_table_lookup (pending_table, key);
  if (p != NULL && !pending_is_dead (p)
      && (!have_mtime || !p->have_mtime || p->mtime == mtime))
    {
      pending_add_waiter (p, cancellable, callback, user_data);
      return NULL;
    }

  p = pending_new (key, uri, file, flavor);
  p->have_mtime = have_mtime;
  p->mtime = mtime;
  p->mtime_usec = mtime_usec;
  p->content_type = g_strdup (content_type);
  pending_add_waiter (p, cancellable, callback, user_data);
  g_hash_table_replace (pending_table, p->key, pending_ref (p));
  start_load (p, FALSE);
  pending_unref (p);
  return NULL;
}

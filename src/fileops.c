/* fileops.c: GTK-free file operations engine.
 *
 * A job runs in one worker thread (GTask): it plans every source (conflict
 * action, destination name, method), then transfers them one after the
 * other with rsync, g_file_move(), g_file_trash() or rm.  The worker never
 * touches GObject state; it posts progress under a mutex and a 100 ms timer
 * on the caller's main context turns that into property notifications.
 */
#include "fileops.h"
#include "util.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>

#define NOTIFY_INTERVAL_MS 100
#define MAX_LINE_LEN       8192
#define MAX_ERROR_TEXT     4096

/* ------------------------------------------------------------------ */
/* Conflicts, names, filesystems                                       */
/* ------------------------------------------------------------------ */

void
dory_conflict_free (DoryConflict *conflict)
{
  if (conflict == NULL)
    return;
  g_clear_object (&conflict->source);
  g_clear_object (&conflict->dest);
  g_free (conflict);
}

/* lstat semantics: TRUE when @file exists (a dangling symlink counts). */
static gboolean
query_type_nofollow (GFile *file, GFileType *out_type)
{
  g_autoptr (GFileInfo) info = g_file_query_info (file, G_FILE_ATTRIBUTE_STANDARD_TYPE,
                                                  G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                                  NULL, NULL);
  if (info == NULL)
    return FALSE;
  if (out_type != NULL)
    *out_type = g_file_info_get_file_type (info);
  return TRUE;
}

static gboolean
exists_nofollow (GFile *file)
{
  return query_type_nofollow (file, NULL);
}

/* Path of @file with every symlink resolved; the last component is kept
 * as is unless @follow_last.  NULL when it cannot be resolved. */
static char *
canonical_path (GFile *file, gboolean follow_last)
{
  g_autofree char *path = g_file_get_path (file);

  if (path == NULL)
    return NULL;
  if (follow_last)
    return realpath (path, NULL);

  g_autoptr (GFile) parent = g_file_get_parent (file);
  g_autofree char *base = g_file_get_basename (file);
  if (parent == NULL)
    return g_strdup (path);
  g_autofree char *parent_path = g_file_get_path (parent);
  char *real_parent = realpath (parent_path, NULL);
  if (real_parent == NULL)
    return NULL;
  char *result = g_build_filename (real_parent, base, NULL);
  free (real_parent);
  return result;
}

/* Like dory_file_is_inside(), but through symlinked paths: is @inner (the
 * item itself, not followed) @outer or inside it? */
static gboolean
canonical_is_inside (GFile *inner, GFile *outer)
{
  g_autofree char *a = canonical_path (inner, FALSE);
  g_autofree char *b = canonical_path (outer, FALSE);

  if (a == NULL || b == NULL)
    return FALSE;
  if (strcmp (b, "/") == 0)
    return TRUE;
  size_t n = strlen (b);
  return strncmp (a, b, n) == 0 && (a[n] == '\0' || a[n] == '/');
}

/* Is @dir (followed, since it is written into) @source or inside it? */
static gboolean
canonical_dir_inside (GFile *dir, GFile *source)
{
  g_autofree char *a = canonical_path (dir, TRUE);
  g_autofree char *b = canonical_path (source, FALSE);

  if (a == NULL || b == NULL)
    return FALSE;
  size_t n = strlen (b);
  if (strcmp (b, "/") == 0)
    return TRUE;
  return strncmp (a, b, n) == 0 && (a[n] == '\0' || a[n] == '/');
}

GPtrArray *
dory_fileops_find_conflicts (GList *sources, GFile *dest_dir)
{
  GPtrArray *conflicts = g_ptr_array_new_with_free_func ((GDestroyNotify) dory_conflict_free);

  g_return_val_if_fail (G_IS_FILE (dest_dir), conflicts);

  for (GList *l = sources; l != NULL; l = l->next)
    {
      GFile *source = l->data;
      g_autofree char *basename = g_file_get_basename (source);
      GFileType dest_type = G_FILE_TYPE_UNKNOWN;
      GFileType source_type = G_FILE_TYPE_UNKNOWN;

      if (basename == NULL || strchr (basename, '/') != NULL)
        continue;

      g_autoptr (GFile) dest = g_file_get_child (dest_dir, basename);
      if (g_file_equal (dest, source))
        continue;
      if (!query_type_nofollow (dest, &dest_type))
        continue;
      query_type_nofollow (source, &source_type);

      DoryConflict *conflict = g_new0 (DoryConflict, 1);
      conflict->source = g_object_ref (source);
      conflict->dest = g_steal_pointer (&dest);
      conflict->source_is_dir = source_type == G_FILE_TYPE_DIRECTORY;
      conflict->dest_is_dir = dest_type == G_FILE_TYPE_DIRECTORY;
      g_ptr_array_add (conflicts, conflict);
    }

  return conflicts;
}

/* Splits @name into stem and extension.  A leading dot is never an
 * extension, a trailing dot neither; ".tar.X" counts as one extension. */
static char *
split_extension (const char *name, const char **out_ext)
{
  const char *search = name[0] == '.' ? name + 1 : name;
  const char *dot = strrchr (search, '.');

  if (dot != NULL && dot[1] == '\0')
    dot = NULL;
  if (dot != NULL && (size_t) (dot - search) > 4
      && strncmp (dot - 4, ".tar", 4) == 0)
    dot -= 4;
  if (dot == NULL)
    dot = name + strlen (name);

  *out_ext = dot;
  return g_strndup (name, (gsize) (dot - name));
}

/* When @stem ends in " (N)", cuts it off and returns N; otherwise 0. */
static guint64
strip_counter (char *stem)
{
  size_t len = strlen (stem);
  guint64 value = 0;

  if (len < 4 || stem[len - 1] != ')')
    return 0;

  size_t i = len - 1;
  while (i > 0 && g_ascii_isdigit (stem[i - 1]))
    i--;
  if (i == len - 1 || i < 2 || stem[i - 1] != '(' || stem[i - 2] != ' ')
    return 0;
  g_autofree char *digits = g_strndup (stem + i, len - 1 - i);
  if (!g_ascii_string_to_unsigned (digits, 10, 1, G_MAXUINT64 - 1, &value, NULL))
    return 0;
  stem[i - 2] = '\0';
  return value;
}

static GFile *
unique_name_excluding (GFile *dir, const char *basename, GHashTable *claimed)
{
  const char *ext = NULL;
  g_autofree char *stem = split_extension (basename, &ext);
  guint64 n = strip_counter (stem);

  n = n == 0 ? 2 : n + 1;
  for (;; n++)
    {
      g_autofree char *name = g_strdup_printf ("%s (%" G_GUINT64_FORMAT ")%s", stem, n, ext);
      g_autoptr (GFile) child = g_file_get_child (dir, name);

      if (n == G_MAXUINT64
          || (!exists_nofollow (child)
              && (claimed == NULL || !g_hash_table_contains (claimed, child))))
        return g_steal_pointer (&child);
    }
}

GFile *
dory_fileops_unique_name (GFile *dir, const char *basename)
{
  g_return_val_if_fail (G_IS_FILE (dir), NULL);
  g_return_val_if_fail (basename != NULL && basename[0] != '\0', NULL);

  return unique_name_excluding (dir, basename, NULL);
}

/* st_dev of @file or of its nearest existing ancestor. */
static gboolean
get_device (GFile *file, guint32 *out_dev)
{
  g_autoptr (GFile) current = g_object_ref (file);

  while (current != NULL)
    {
      g_autoptr (GError) error = NULL;
      g_autoptr (GFileInfo) info = g_file_query_info (current, G_FILE_ATTRIBUTE_UNIX_DEVICE,
                                                      G_FILE_QUERY_INFO_NONE, NULL, &error);
      if (info != NULL)
        {
          if (!g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_UNIX_DEVICE))
            return FALSE;
          *out_dev = g_file_info_get_attribute_uint32 (info, G_FILE_ATTRIBUTE_UNIX_DEVICE);
          return TRUE;
        }
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
        return FALSE;

      GFile *parent = g_file_get_parent (current);
      g_object_unref (current);
      current = parent;
    }

  return FALSE;
}

gboolean
dory_fileops_same_filesystem (GFile *a, GFile *b)
{
  guint32 dev_a = 0, dev_b = 0;

  g_return_val_if_fail (G_IS_FILE (a), FALSE);
  g_return_val_if_fail (G_IS_FILE (b), FALSE);

  return get_device (a, &dev_a) && get_device (b, &dev_b) && dev_a == dev_b;
}

/* ------------------------------------------------------------------ */
/* Names                                                               */
/* ------------------------------------------------------------------ */

static gboolean
check_name (const char *name, GError **error)
{
  if (name == NULL || name[0] == '\0' || strcmp (name, ".") == 0
      || strcmp (name, "..") == 0 || strchr (name, '/') != NULL)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME,
                   "“%s” is not a valid name", name != NULL ? name : "");
      return FALSE;
    }
  return TRUE;
}

/* Display form of @file's basename. */
static char *
display_basename (GFile *file)
{
  g_autofree char *basename = g_file_get_basename (file);

  if (basename == NULL)
    return g_file_get_uri (file);
  return g_filename_display_name (basename);
}

gboolean
dory_fileops_new_folder (GFile *dir, const char *name, GFile **out_file, GError **error)
{
  g_return_val_if_fail (G_IS_FILE (dir), FALSE);

  if (!check_name (name, error))
    return FALSE;

  g_autoptr (GFile) child = g_file_get_child_for_display_name (dir, name, error);
  if (child == NULL)
    return FALSE;
  if (!g_file_make_directory (child, NULL, error))
    return FALSE;

  if (out_file != NULL)
    *out_file = g_steal_pointer (&child);
  return TRUE;
}

gboolean
dory_fileops_rename (GFile *file, const char *new_name, GFile **out_file, GError **error)
{
  g_return_val_if_fail (G_IS_FILE (file), FALSE);

  if (!check_name (new_name, error))
    return FALSE;

  g_autoptr (GFile) parent = g_file_get_parent (file);
  if (parent == NULL)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                           "The root folder cannot be renamed");
      return FALSE;
    }

  g_autoptr (GFile) target = g_file_get_child_for_display_name (parent, new_name, error);
  if (target == NULL)
    return FALSE;

  if (g_file_equal (target, file))
    {
      if (out_file != NULL)
        *out_file = g_object_ref (file);
      return TRUE;
    }

  if (exists_nofollow (target))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                   "An item named “%s” already exists", new_name);
      return FALSE;
    }

  GFile *renamed = g_file_set_display_name (file, new_name, NULL, error);
  if (renamed == NULL)
    return FALSE;

  if (out_file != NULL)
    *out_file = renamed;
  else
    g_object_unref (renamed);
  return TRUE;
}

/* ------------------------------------------------------------------ */
/* DoryJob                                                             */
/* ------------------------------------------------------------------ */

struct _DoryJob
{
  GObject parent_instance;

  DoryJobKind kind;
  GList *sources;                  /* GFile*, owned */
  GFile *dest_dir;                 /* owned, NULL for TRASH/DELETE */
  GHashTable *actions;             /* GFile* -> GINT_TO_POINTER (action) */
  DoryConflictAction default_action;
  gboolean force_rsync;
  gboolean started;

  /* Main context only. */
  GList *results;
  double fraction;
  char *status_text;
  char *title;
  gboolean running;
  GSource *notify_source;
  GCancellable *cancellable;
  gulong cancelled_id;

  /* Shared with the worker thread and the cancel handler. */
  GMutex lock;
  GSubprocess *process;            /* the running rsync / rm */
  gboolean cancel_requested;
  double pending_fraction;
  char *pending_status;
  gboolean pending_dirty;
};

G_DEFINE_FINAL_TYPE (DoryJob, dory_job, G_TYPE_OBJECT)

enum
{
  PROP_0,
  PROP_FRACTION,
  PROP_STATUS_TEXT,
  PROP_TITLE,
  PROP_RUNNING,
  N_PROPS
};

static GParamSpec *properties[N_PROPS];

static void
dory_job_finalize (GObject *object)
{
  DoryJob *self = DORY_JOB (object);

  dory_file_list_free (self->sources);
  g_clear_object (&self->dest_dir);
  g_clear_pointer (&self->actions, g_hash_table_unref);
  dory_file_list_free (self->results);
  g_free (self->status_text);
  g_free (self->title);
  g_free (self->pending_status);
  if (self->notify_source != NULL)
    {
      g_source_destroy (self->notify_source);
      g_source_unref (self->notify_source);
    }
  g_clear_object (&self->cancellable);
  g_clear_object (&self->process);
  g_mutex_clear (&self->lock);

  G_OBJECT_CLASS (dory_job_parent_class)->finalize (object);
}

static void
dory_job_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
  DoryJob *self = DORY_JOB (object);

  switch (prop_id)
    {
    case PROP_FRACTION:
      g_value_set_double (value, self->fraction);
      break;
    case PROP_STATUS_TEXT:
      g_value_set_string (value, dory_job_get_status_text (self));
      break;
    case PROP_TITLE:
      g_value_set_string (value, dory_job_get_title (self));
      break;
    case PROP_RUNNING:
      g_value_set_boolean (value, self->running);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
dory_job_class_init (DoryJobClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = dory_job_finalize;
  object_class->get_property = dory_job_get_property;

  properties[PROP_FRACTION] =
    g_param_spec_double ("fraction", NULL, NULL, -1.0, 1.0, -1.0,
                         G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  properties[PROP_STATUS_TEXT] =
    g_param_spec_string ("status-text", NULL, NULL, "",
                         G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  properties[PROP_TITLE] =
    g_param_spec_string ("title", NULL, NULL, "",
                         G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  properties[PROP_RUNNING] =
    g_param_spec_boolean ("running", NULL, NULL, FALSE,
                          G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, N_PROPS, properties);
}

static void
dory_job_init (DoryJob *self)
{
  g_mutex_init (&self->lock);
  self->actions = g_hash_table_new_full (g_file_hash, (GEqualFunc) g_file_equal,
                                         g_object_unref, NULL);
  self->default_action = DORY_CONFLICT_SKIP;
  self->fraction = -1.0;
  self->pending_fraction = -1.0;
  self->status_text = g_strdup ("");
}

static char *
make_title (DoryJobKind kind, GList *sources, GFile *dest_dir)
{
  guint n = g_list_length (sources);
  g_autofree char *what = NULL;
  g_autofree char *where = dest_dir != NULL ? display_basename (dest_dir) : NULL;

  if (n == 1)
    {
      g_autofree char *name = display_basename (sources->data);
      what = g_strdup_printf ("“%s”", name);
    }
  else
    what = g_strdup_printf ("%u items", n);

  switch (kind)
    {
    case DORY_JOB_COPY:
      return g_strdup_printf ("Copying %s to %s", what, where != NULL ? where : "?");
    case DORY_JOB_MOVE:
      return g_strdup_printf ("Moving %s to %s", what, where != NULL ? where : "?");
    case DORY_JOB_TRASH:
      return g_strdup_printf ("Moving %s to the trash", what);
    case DORY_JOB_DELETE:
      return g_strdup_printf ("Deleting %s", what);
    default:
      return g_strdup ("");
    }
}

DoryJob *
dory_job_new (DoryJobKind kind, GList *sources, GFile *dest_dir)
{
  DoryJob *self = g_object_new (DORY_TYPE_JOB, NULL);

  self->kind = kind;
  self->sources = dory_file_list_copy (sources);
  if (dest_dir != NULL && (kind == DORY_JOB_COPY || kind == DORY_JOB_MOVE))
    self->dest_dir = g_object_ref (dest_dir);
  self->title = make_title (kind, self->sources, self->dest_dir);

  return self;
}

DoryJobKind
dory_job_get_kind (DoryJob *job)
{
  g_return_val_if_fail (DORY_IS_JOB (job), DORY_JOB_COPY);
  return job->kind;
}

void
dory_job_set_conflict_action (DoryJob *job, GFile *source, DoryConflictAction action)
{
  g_return_if_fail (DORY_IS_JOB (job));
  g_return_if_fail (G_IS_FILE (source));
  g_return_if_fail (!job->started);

  g_hash_table_replace (job->actions, g_object_ref (source), GINT_TO_POINTER (action));
}

void
dory_job_set_default_conflict_action (DoryJob *job, DoryConflictAction action)
{
  g_return_if_fail (DORY_IS_JOB (job));
  g_return_if_fail (!job->started);

  job->default_action = action;
}

void
dory_job_set_force_rsync (DoryJob *job, gboolean force)
{
  g_return_if_fail (DORY_IS_JOB (job));
  g_return_if_fail (!job->started);

  job->force_rsync = force;
}

GList *
dory_job_get_results (DoryJob *job)
{
  g_return_val_if_fail (DORY_IS_JOB (job), NULL);
  return job->results;
}

double
dory_job_get_fraction (DoryJob *job)
{
  g_return_val_if_fail (DORY_IS_JOB (job), -1.0);
  return job->fraction;
}

const char *
dory_job_get_status_text (DoryJob *job)
{
  g_return_val_if_fail (DORY_IS_JOB (job), "");
  return job->status_text != NULL ? job->status_text : "";
}

const char *
dory_job_get_title (DoryJob *job)
{
  g_return_val_if_fail (DORY_IS_JOB (job), "");
  return job->title != NULL ? job->title : "";
}

gboolean
dory_job_get_running (DoryJob *job)
{
  g_return_val_if_fail (DORY_IS_JOB (job), FALSE);
  return job->running;
}

/* Main context: property setters with notify. */
static void
set_fraction (DoryJob *self, double fraction)
{
  fraction = CLAMP (fraction, -1.0, 1.0);
  if (fraction != self->fraction)
    {
      self->fraction = fraction;
      g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_FRACTION]);
    }
}

static void
set_status_text (DoryJob *self, const char *text)
{
  if (text == NULL)
    text = "";
  if (g_strcmp0 (text, self->status_text) != 0)
    {
      g_free (self->status_text);
      self->status_text = g_strdup (text);
      g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_STATUS_TEXT]);
    }
}

static void
set_running (DoryJob *self, gboolean running)
{
  if (running != self->running)
    {
      self->running = running;
      g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_RUNNING]);
    }
}

/* Worker thread: hands progress to the main context.  Takes @status. */
static void
post_progress (DoryJob *self, double fraction, char *status)
{
  g_mutex_lock (&self->lock);
  if (fraction > self->pending_fraction)
    self->pending_fraction = MIN (fraction, 1.0);
  if (status != NULL)
    {
      g_free (self->pending_status);
      self->pending_status = status;
    }
  self->pending_dirty = TRUE;
  g_mutex_unlock (&self->lock);
}

/* Main context: applies what the worker posted (at most every 100 ms). */
static void
flush_progress (DoryJob *self)
{
  g_autofree char *status = NULL;
  double fraction;
  gboolean dirty;

  g_mutex_lock (&self->lock);
  dirty = self->pending_dirty;
  fraction = self->pending_fraction;
  status = g_steal_pointer (&self->pending_status);
  self->pending_dirty = FALSE;
  g_mutex_unlock (&self->lock);

  if (!dirty)
    return;

  g_object_freeze_notify (G_OBJECT (self));
  if (fraction > self->fraction)
    set_fraction (self, fraction);
  if (status != NULL)
    set_status_text (self, status);
  g_object_thaw_notify (G_OBJECT (self));
}

static gboolean
notify_timeout_cb (gpointer user_data)
{
  flush_progress (DORY_JOB (user_data));
  return G_SOURCE_CONTINUE;
}

/* Any thread: kills the running process.  The worker sees the flag before
 * it starts the next one. */
static void
on_cancelled (GCancellable *cancellable, gpointer user_data)
{
  DoryJob *self = user_data;

  g_mutex_lock (&self->lock);
  self->cancel_requested = TRUE;
  if (self->process != NULL)
    g_subprocess_send_signal (self->process, SIGTERM);
  g_mutex_unlock (&self->lock);
}

/* ------------------------------------------------------------------ */
/* Worker                                                              */
/* ------------------------------------------------------------------ */

typedef enum
{
  METHOD_SKIP,      /* conflict resolved with SKIP */
  METHOD_NOOP,      /* move onto itself */
  METHOD_GIO_MOVE,  /* rename(2) through g_file_move() */
  METHOD_RSYNC,
} Method;

typedef struct
{
  GFile *source;
  char *src_path;
  char *name;            /* display name, for messages */
  gboolean is_dir;       /* lstat */
  GFile *dest;           /* final destination */
  char *dest_path;
  Method method;
  gboolean replace;      /* overwrite existing files */
  gboolean merge;        /* directory over directory */
  gboolean remove_first; /* type mismatch: rm -rf the destination first */
  guint64 size;          /* bytes, for progress weighting (rsync only) */
} Item;

typedef struct
{
  DoryJob *job;          /* not owned: the task holds a reference */
  GCancellable *cancellable;
  GPtrArray *items;      /* Item* */
  GList *results;        /* GFile*, reversed while running */
  GError *error;         /* first error */
  guint64 total_bytes;
  guint64 done_bytes;
  guint n_items;
  guint items_done;
  gint64 start_time;
  GString *output;       /* non-progress output of the current process */
} Worker;

static void
item_free (Item *item)
{
  g_clear_object (&item->source);
  g_clear_object (&item->dest);
  g_free (item->src_path);
  g_free (item->dest_path);
  g_free (item->name);
  g_free (item);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Item, item_free)

static void
worker_free (Worker *w)
{
  g_clear_pointer (&w->items, g_ptr_array_unref);
  dory_file_list_free (w->results);
  g_clear_error (&w->error);
  if (w->output != NULL)
    g_string_free (w->output, TRUE);
  g_free (w);
}

/* Keeps the first error, takes ownership of @error. */
static void
record_error (Worker *w, GError *error)
{
  if (error == NULL)
    return;
  if (w->error == NULL && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    w->error = error;
  else
    g_error_free (error);
}

static gboolean
worker_cancelled (Worker *w)
{
  return g_cancellable_is_cancelled (w->cancellable);
}

static void
worker_post (Worker *w, guint64 current_item_bytes, const Item *item)
{
  double fraction;
  char *status;

  if (w->total_bytes > 0)
    {
      guint64 done = w->done_bytes;
      if (item != NULL)
        done += MIN (current_item_bytes, item->size);
      done = MIN (done, w->total_bytes);
      fraction = (double) done / (double) w->total_bytes;

      g_autofree char *done_str = g_format_size (done);
      g_autofree char *total_str = g_format_size (w->total_bytes);
      gint64 elapsed = g_get_monotonic_time () - w->start_time;

      if (elapsed >= G_USEC_PER_SEC / 2 && done > 0)
        {
          guint64 rate = (guint64) ((double) done * G_USEC_PER_SEC / (double) elapsed);
          g_autofree char *rate_str = g_format_size (rate);
          status = g_strdup_printf ("%s of %s, %s/s", done_str, total_str, rate_str);
        }
      else
        status = g_strdup_printf ("%s of %s", done_str, total_str);
    }
  else
    {
      fraction = w->n_items > 0 ? (double) w->items_done / (double) w->n_items : 1.0;
      status = g_strdup_printf ("%u of %u items", w->items_done, w->n_items);
    }

  post_progress (w->job, fraction, status);
}

/* Parses an rsync --info=progress2 line ("  1,234,567B  45%  12.34MB/s
 * 0:00:10 (xfr#1, to-chk=0/4)"): the first column is the byte count. */
static gboolean
parse_progress_line (const char *line, guint64 *out_bytes)
{
  const char *p = line;
  double value = 0;
  double fraction_scale = 0;

  while (*p == ' ')
    p++;
  if (!g_ascii_isdigit (*p))
    return FALSE;

  for (; g_ascii_isdigit (*p) || *p == ',' || *p == '.'; p++)
    {
      if (*p == ',')
        continue;
      if (*p == '.')
        {
          if (fraction_scale != 0)
            return FALSE;
          fraction_scale = 1;
          continue;
        }
      if (fraction_scale != 0)
        {
          fraction_scale /= 10;
          value += (*p - '0') * fraction_scale;
        }
      else
        value = value * 10 + (*p - '0');
    }

  /* Optional unit: "B", or "K"/"M"/"G"/"T" with --human-readable. */
  static const char units[] = "KMGTP";
  const char *unit = *p != '\0' ? strchr (units, g_ascii_toupper (*p)) : NULL;
  if (unit != NULL)
    {
      for (const char *u = units; u <= unit; u++)
        value *= 1000;
      p++;
    }
  while (g_ascii_isalpha (*p))
    p++;

  if (*p != ' ')
    return FALSE;
  while (*p == ' ')
    p++;
  if (!g_ascii_isdigit (*p))
    return FALSE;
  while (g_ascii_isdigit (*p))
    p++;
  if (*p != '%')
    return FALSE;

  *out_bytes = value >= 1.8e19 ? G_MAXUINT64 : (guint64) value;
  return TRUE;
}

static void
handle_output_line (Worker *w, GString *line, const Item *item)
{
  guint64 bytes = 0;

  if (line->len == 0)
    return;

  if (item != NULL && parse_progress_line (line->str, &bytes))
    worker_post (w, bytes, item);
  else if (w->output->len < MAX_ERROR_TEXT)
    {
      g_autofree char *valid = g_utf8_make_valid (line->str, (gssize) line->len);
      g_string_append (w->output, g_strstrip (valid));
      g_string_append_c (w->output, '\n');
    }

  g_string_truncate (line, 0);
}

/* Runs @argv, reading its combined output.  With @item, rsync progress
 * lines update the job.  Fails with G_IO_ERROR_CANCELLED when the job was
 * cancelled, G_IO_ERROR_FAILED with the command's output when it exits
 * with a non-zero status. */
static gboolean
run_command (Worker *w, const char * const *argv, const Item *item, GError **error)
{
  DoryJob *job = w->job;
  g_autoptr (GSubprocessLauncher) launcher = NULL;
  g_autoptr (GSubprocess) process = NULL;
  g_autoptr (GString) line = g_string_new (NULL);
  g_autoptr (GError) read_error = NULL;
  GInputStream *out;
  char buffer[4096];
  gssize n;

  if (worker_cancelled (w))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Operation was cancelled");
      return FALSE;
    }

  launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDIN_INHERIT
                                        | G_SUBPROCESS_FLAGS_STDOUT_PIPE
                                        | G_SUBPROCESS_FLAGS_STDERR_MERGE);
  g_subprocess_launcher_setenv (launcher, "LC_ALL", "C", TRUE);
  process = g_subprocess_launcher_spawnv (launcher, argv, error);
  if (process == NULL)
    return FALSE;

  g_mutex_lock (&job->lock);
  g_set_object (&job->process, process);
  if (job->cancel_requested)
    g_subprocess_send_signal (process, SIGTERM);
  g_mutex_unlock (&job->lock);

  g_string_truncate (w->output, 0);
  out = g_subprocess_get_stdout_pipe (process);

  /* Just keep swimming. */
  while ((n = g_input_stream_read (out, buffer, sizeof buffer, NULL, &read_error)) > 0)
    {
      for (gssize i = 0; i < n; i++)
        {
          char c = buffer[i];

          if (c == '\r' || c == '\n')
            handle_output_line (w, line, item);
          else if (c != '\0' && line->len < MAX_LINE_LEN)
            g_string_append_c (line, c);
        }
    }
  handle_output_line (w, line, item);

  gboolean waited = g_subprocess_wait (process, NULL, error);

  g_mutex_lock (&job->lock);
  g_clear_object (&job->process);
  g_mutex_unlock (&job->lock);

  /* A command that finished before the cancel landed did its work. */
  if (waited && g_subprocess_get_if_exited (process)
      && g_subprocess_get_exit_status (process) == 0)
    return TRUE;

  if (worker_cancelled (w))
    {
      g_clear_error (error);
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Operation was cancelled");
      return FALSE;
    }
  if (!waited)
    return FALSE;

  g_autofree char *text = g_strdup (g_strstrip (w->output->str));
  if (text[0] != '\0')
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, text);
  else if (read_error != NULL)
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, read_error->message);
  else if (g_subprocess_get_if_exited (process))
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s exited with status %d",
                 argv[0], g_subprocess_get_exit_status (process));
  else
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s was terminated", argv[0]);
  return FALSE;
}

/* Wraps @error (owned) as "Could not copy “name”: ...". */
static GError *
item_error (const Item *item, DoryJobKind kind, GError *error)
{
  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return error;

  GError *wrapped = g_error_new (error->domain, error->code, "Could not %s “%s”: %s",
                                 kind == DORY_JOB_MOVE ? "move" : "copy",
                                 item->name, error->message);
  g_error_free (error);
  return wrapped;
}

/* Total size of everything below @file (lstat, no symlinks followed). */
static guint64
scan_size (GFile *file, GFileType type, GCancellable *cancellable)
{
  guint64 total = 0;

  if (type != G_FILE_TYPE_DIRECTORY)
    {
      g_autoptr (GFileInfo) info = g_file_query_info (file, G_FILE_ATTRIBUTE_STANDARD_SIZE,
                                                      G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                                      cancellable, NULL);
      return info != NULL ? (guint64) MAX (g_file_info_get_size (info), 0) : 0;
    }

  g_autoptr (GFileEnumerator) enumerator =
    g_file_enumerate_children (file, G_FILE_ATTRIBUTE_STANDARD_NAME ","
                               G_FILE_ATTRIBUTE_STANDARD_TYPE ","
                               G_FILE_ATTRIBUTE_STANDARD_SIZE,
                               G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, NULL);
  if (enumerator == NULL)
    return 0;

  for (;;)
    {
      GFileInfo *info = NULL;
      GFile *child = NULL;

      if (!g_file_enumerator_iterate (enumerator, &info, &child, cancellable, NULL)
          || info == NULL)
        break;

      guint64 size;
      if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
        size = scan_size (child, G_FILE_TYPE_DIRECTORY, cancellable);
      else
        size = (guint64) MAX (g_file_info_get_size (info), 0);
      total = size > G_MAXUINT64 - total ? G_MAXUINT64 : total + size;
    }

  return total;
}

/* After rsync --remove-source-files: removes the directories left behind,
 * bottom-up, and only those that are empty (rmdir never removes content). */
static void
remove_empty_dirs (GFile *dir, GCancellable *cancellable)
{
  g_autoptr (GFileEnumerator) enumerator =
    g_file_enumerate_children (dir, G_FILE_ATTRIBUTE_STANDARD_NAME ","
                               G_FILE_ATTRIBUTE_STANDARD_TYPE,
                               G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, NULL);
  if (enumerator == NULL)
    return;

  for (;;)
    {
      GFileInfo *info = NULL;
      GFile *child = NULL;

      if (!g_file_enumerator_iterate (enumerator, &info, &child, cancellable, NULL)
          || info == NULL)
        break;
      if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
        remove_empty_dirs (child, cancellable);
    }
  g_file_enumerator_close (enumerator, NULL, NULL);

  /* g_file_delete() on a directory is rmdir(2): fails when not empty. */
  g_file_delete (dir, NULL, NULL);
}

/* Decides what happens to one source.  Returns NULL for sources that are
 * skipped with an error (recorded). */
static Item *
plan_item (Worker *w, GFile *source, GHashTable *claimed)
{
  DoryJob *job = w->job;
  g_autoptr (Item) item = g_new0 (Item, 1);
  GFileType src_type = G_FILE_TYPE_UNKNOWN;
  GFileType dest_type = G_FILE_TYPE_UNKNOWN;

  item->source = g_object_ref (source);
  item->name = display_basename (source);
  item->src_path = g_file_get_path (source);
  if (item->src_path == NULL)
    {
      record_error (w, g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                    "“%s” is not a local file", item->name));
      return NULL;
    }
  if (!query_type_nofollow (source, &src_type))
    {
      record_error (w, g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                                    "“%s” does not exist", item->name));
      return NULL;
    }
  item->is_dir = src_type == G_FILE_TYPE_DIRECTORY;

  /* validate_transfer() compares paths as given; a symlinked path to the
   * same folder gets through it. */
  if (item->is_dir && canonical_dir_inside (job->dest_dir, source))
    {
      record_error (w, g_error_new (G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                    "Cannot %s “%s” into itself",
                                    job->kind == DORY_JOB_MOVE ? "move" : "copy", item->name));
      return NULL;
    }

  g_autofree char *basename = g_file_get_basename (source);
  g_autoptr (GFile) parent = g_file_get_parent (source);
  gboolean in_parent = parent != NULL && g_file_equal (parent, job->dest_dir);
  if (!in_parent && parent != NULL)
    {
      /* The destination may be a symlinked path to the same folder. */
      g_autofree char *a = canonical_path (parent, TRUE);
      g_autofree char *b = canonical_path (job->dest_dir, TRUE);
      in_parent = a != NULL && b != NULL && strcmp (a, b) == 0;
    }

  if (in_parent && job->kind == DORY_JOB_MOVE)
    {
      item->method = METHOD_NOOP;
      return g_steal_pointer (&item);
    }

  item->dest = g_file_get_child (job->dest_dir, basename);

  if (in_parent || g_hash_table_contains (claimed, item->dest))
    {
      g_clear_object (&item->dest);
      item->dest = unique_name_excluding (job->dest_dir, basename, claimed);
    }
  else if (query_type_nofollow (item->dest, &dest_type))
    {
      gpointer value;
      DoryConflictAction action = job->default_action;

      if (g_hash_table_lookup_extended (job->actions, source, NULL, &value))
        action = GPOINTER_TO_INT (value);

      switch (action)
        {
        case DORY_CONFLICT_SKIP:
          item->method = METHOD_SKIP;
          return g_steal_pointer (&item);

        case DORY_CONFLICT_KEEP_BOTH:
          g_clear_object (&item->dest);
          item->dest = unique_name_excluding (job->dest_dir, basename, claimed);
          break;

        case DORY_CONFLICT_REPLACE:
        default:
          if (dory_file_is_inside (source, item->dest)
              || canonical_is_inside (source, item->dest))
            {
              record_error (w, g_error_new (G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                            "Cannot replace a folder with “%s”, which is inside it",
                                            item->name));
              return NULL;
            }
          item->replace = TRUE;
          item->merge = item->is_dir && dest_type == G_FILE_TYPE_DIRECTORY;
          /* A symlink in the way is always replaced itself: rsync would
           * follow a link to a folder and write into its target. */
          item->remove_first = item->is_dir != (dest_type == G_FILE_TYPE_DIRECTORY)
                               || dest_type == G_FILE_TYPE_SYMBOLIC_LINK;
          break;
        }
    }

  item->dest_path = g_file_get_path (item->dest);
  if (item->dest_path == NULL)
    {
      record_error (w, g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                    "The destination is not a local folder"));
      return NULL;
    }
  g_hash_table_add (claimed, g_object_ref (item->dest));

  if (job->kind == DORY_JOB_MOVE && !job->force_rsync && !item->merge
      && dory_fileops_same_filesystem (source, job->dest_dir))
    item->method = METHOD_GIO_MOVE;
  else
    {
      item->method = METHOD_RSYNC;
      item->size = scan_size (source, src_type, w->cancellable);
    }

  return g_steal_pointer (&item);
}

/* rm -rf that ignores cancellation: cleanup must finish once started. */
static gboolean
remove_tree_now (GFile *file, GError **error)
{
  g_autofree char *path = g_file_get_path (file);
  const char *argv[] = { "rm", "-rf", "--", path, NULL };
  g_autoptr (GSubprocess) process = NULL;

  if (path == NULL || !g_path_is_absolute (path))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Not a local file");
      return FALSE;
    }
  process = g_subprocess_newv (argv, G_SUBPROCESS_FLAGS_STDERR_SILENCE, error);
  return process != NULL && g_subprocess_wait_check (process, NULL, error);
}

/* Hidden sibling that holds a replaced item until its replacement is in
 * place, so a failed or cancelled transfer can put it back. */
static GFile *
move_aside (GFile *dest, GError **error)
{
  g_autoptr (GFile) parent = g_file_get_parent (dest);
  g_autofree char *base = g_file_get_basename (dest);

  if (parent == NULL || base == NULL)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid destination");
      return NULL;
    }
  for (int attempt = 0; attempt < 16; attempt++)
    {
      g_autofree char *name = g_strdup_printf (".%s.dory-replaced-%08x", base, g_random_int ());
      g_autoptr (GFile) backup = g_file_get_child (parent, name);
      g_autoptr (GError) local_error = NULL;

      if (g_file_move (dest, backup,
                       G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_NO_FALLBACK_FOR_MOVE,
                       NULL, NULL, NULL, &local_error))
        return g_steal_pointer (&backup);
      if (!g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_EXISTS))
        {
          g_propagate_error (error, g_steal_pointer (&local_error));
          return NULL;
        }
    }
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_EXISTS, "No free temporary name");
  return NULL;
}

static gboolean
transfer_rsync (Worker *w, Item *item, GError **error)
{
  DoryJobKind kind = w->job->kind;
  g_autoptr (GStrvBuilder) builder = g_strv_builder_new ();
  /* "src/" copies the directory's contents into dest, which rsync creates
   * when missing (or merges into when present).  A file or symlink is
   * copied to exactly dest. */
  g_autofree char *src_arg = item->is_dir ? g_strconcat (item->src_path, "/", NULL)
                                          : g_strdup (item->src_path);

  g_strv_builder_add_many (builder, "rsync", "-a", "--no-inc-recursive",
                           "--info=progress2", NULL);
  if (item->replace)
    g_strv_builder_add (builder, "--ignore-times");
  if (kind == DORY_JOB_MOVE)
    g_strv_builder_add (builder, "--remove-source-files");
  g_strv_builder_add_many (builder, "--", src_arg, item->dest_path, NULL);

  g_auto (GStrv) argv = g_strv_builder_end (builder);
  if (!run_command (w, (const char * const *) argv, item, error))
    return FALSE;

  if (kind == DORY_JOB_MOVE && item->is_dir)
    remove_empty_dirs (item->source, NULL);

  return TRUE;
}

static gboolean transfer_item_inner (Worker *w, Item *item, GError **error);

static gboolean
transfer_item (Worker *w, Item *item, GError **error)
{
  g_autoptr (GFile) backup = NULL;
  g_autoptr (GError) cleanup_error = NULL;

  if (item->remove_first)
    {
      if (worker_cancelled (w))
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Operation was cancelled");
          return FALSE;
        }
      backup = move_aside (item->dest, error);
      if (backup == NULL)
        return FALSE;
    }

  if (transfer_item_inner (w, item, error))
    {
      if (backup != NULL && !remove_tree_now (backup, &cleanup_error))
        g_warning ("Could not remove the replaced item: %s", cleanup_error->message);
      return TRUE;
    }

  if (backup == NULL)
    return FALSE;

  /* Put the replaced item back.  A partial copy is removed first; a partial
   * move is not, since files already moved exist nowhere else. */
  if (w->job->kind == DORY_JOB_COPY && query_type_nofollow (item->dest, NULL))
    remove_tree_now (item->dest, NULL);
  if (!query_type_nofollow (item->dest, NULL)
      && g_file_move (backup, item->dest,
                      G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_NO_FALLBACK_FOR_MOVE,
                      NULL, NULL, NULL, &cleanup_error))
    return FALSE;

  g_autofree char *kept = g_file_get_path (backup);
  if (error != NULL && *error != NULL)
    g_prefix_error (error, "The replaced item was kept as “%s”: ", kept);
  return FALSE;
}

static gboolean
transfer_item_inner (Worker *w, Item *item, GError **error)
{
  if (item->method == METHOD_GIO_MOVE)
    {
      g_autoptr (GError) local_error = NULL;
      GFileCopyFlags flags = G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_NO_FALLBACK_FOR_MOVE;

      if (item->replace)
        flags |= G_FILE_COPY_OVERWRITE;
      if (g_file_move (item->source, item->dest, flags, w->cancellable, NULL, NULL, &local_error))
        return TRUE;

      /* Directory merges and moves the kernel cannot rename (EXDEV) go
       * through rsync instead. */
      if (!g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_WOULD_MERGE)
          && !g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_WOULD_RECURSE)
          && !g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED)
          && !(item->replace && g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_EXISTS)))
        {
          g_propagate_error (error, g_steal_pointer (&local_error));
          return FALSE;
        }

      /* Weigh the fallback in the progress total. */
      GFileType type = item->is_dir ? G_FILE_TYPE_DIRECTORY : G_FILE_TYPE_REGULAR;
      item->size = scan_size (item->source, type, w->cancellable);
      if (item->size > G_MAXUINT64 - w->total_bytes)
        w->total_bytes = G_MAXUINT64;
      else
        w->total_bytes += item->size;
    }

  return transfer_rsync (w, item, error);
}

static void
run_transfer (Worker *w)
{
  DoryJob *job = w->job;
  g_autoptr (GHashTable) claimed = g_hash_table_new_full (g_file_hash, (GEqualFunc) g_file_equal,
                                                          g_object_unref, NULL);

  for (GList *l = job->sources; l != NULL && !worker_cancelled (w); l = l->next)
    {
      Item *item = plan_item (w, l->data, claimed);
      if (item == NULL)
        continue;
      g_ptr_array_add (w->items, item);
      if (item->size > G_MAXUINT64 - w->total_bytes)
        w->total_bytes = G_MAXUINT64;
      else
        w->total_bytes += item->size;
    }
  w->n_items = w->items->len;
  worker_post (w, 0, NULL);

  for (guint i = 0; i < w->items->len && !worker_cancelled (w); i++)
    {
      Item *item = g_ptr_array_index (w->items, i);
      g_autoptr (GError) error = NULL;

      if (item->method == METHOD_RSYNC || item->method == METHOD_GIO_MOVE)
        {
          if (transfer_item (w, item, &error))
            w->results = g_list_prepend (w->results, g_object_ref (item->dest));
          else
            record_error (w, item_error (item, job->kind, g_steal_pointer (&error)));
        }

      w->done_bytes += item->size;
      w->items_done++;
      worker_post (w, 0, NULL);
    }

  w->results = g_list_reverse (w->results);
}

static void
run_trash (Worker *w)
{
  DoryJob *job = w->job;
  guint n = g_list_length (job->sources);

  w->n_items = n;
  for (GList *l = job->sources; l != NULL && !worker_cancelled (w); l = l->next)
    {
      g_autoptr (GError) error = NULL;

      if (!g_file_trash (l->data, w->cancellable, &error))
        {
          g_autofree char *name = display_basename (l->data);
          g_prefix_error (&error, "Could not move “%s” to the trash: ", name);
          record_error (w, g_steal_pointer (&error));
        }
      w->items_done++;
      worker_post (w, 0, NULL);
    }
}

static void
run_delete (Worker *w)
{
  DoryJob *job = w->job;
  g_autoptr (GPtrArray) argv = g_ptr_array_new_with_free_func (g_free);
  guint n_paths = 0;

  g_ptr_array_add (argv, g_strdup ("rm"));
  g_ptr_array_add (argv, g_strdup ("-rf"));
  g_ptr_array_add (argv, g_strdup ("--"));
  for (GList *l = job->sources; l != NULL; l = l->next)
    {
      char *path = g_file_get_path (l->data);

      if (path == NULL || !g_path_is_absolute (path))
        {
          g_autofree char *name = display_basename (l->data);
          record_error (w, g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                        "“%s” is not a local file", name));
          g_free (path);
          continue;
        }
      g_ptr_array_add (argv, path);
      n_paths++;
    }
  g_ptr_array_add (argv, NULL);

  w->n_items = 1;
  if (n_paths > 0)
    {
      g_autoptr (GError) error = NULL;

      post_progress (job, 0.0, g_strdup_printf ("Deleting %u %s", n_paths,
                                                n_paths == 1 ? "item" : "items"));
      if (!run_command (w, (const char * const *) argv->pdata, NULL, &error))
        {
          g_prefix_error (&error, "Could not delete: ");
          record_error (w, g_steal_pointer (&error));
        }
    }
  w->items_done = 1;
  worker_post (w, 0, NULL);
}

static void
worker_thread (GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable)
{
  Worker *w = task_data;

  switch (w->job->kind)
    {
    case DORY_JOB_TRASH:
      run_trash (w);
      break;
    case DORY_JOB_DELETE:
      run_delete (w);
      break;
    case DORY_JOB_COPY:
    case DORY_JOB_MOVE:
    default:
      run_transfer (w);
      break;
    }

  /* A real failure before the cancel is worth more than "cancelled". */
  if (w->error != NULL && !g_error_matches (w->error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_task_return_error (task, g_steal_pointer (&w->error));
  else if (worker_cancelled (w))
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Operation was cancelled");
  else if (w->error != NULL)
    g_task_return_error (task, g_steal_pointer (&w->error));
  else
    g_task_return_boolean (task, TRUE);
}

/* Main context: the worker is done; update state, then complete @user_data
 * (the caller's task). */
static void
on_worker_done (GObject *source_object, GAsyncResult *result, gpointer user_data)
{
  DoryJob *self = DORY_JOB (source_object);
  g_autoptr (GTask) outer = user_data;
  Worker *w = g_task_get_task_data (G_TASK (result));
  g_autoptr (GError) error = NULL;
  gboolean success;

  if (self->cancelled_id != 0)
    g_cancellable_disconnect (self->cancellable, self->cancelled_id);
  self->cancelled_id = 0;
  g_clear_object (&self->cancellable);

  if (self->notify_source != NULL)
    {
      g_source_destroy (self->notify_source);
      g_clear_pointer (&self->notify_source, g_source_unref);
    }

  dory_file_list_free (self->results);
  self->results = g_steal_pointer (&w->results);

  success = g_task_propagate_boolean (G_TASK (result), &error);

  g_object_freeze_notify (G_OBJECT (self));
  flush_progress (self);
  if (success)
    set_fraction (self, 1.0);
  set_running (self, FALSE);
  g_object_thaw_notify (G_OBJECT (self));

  if (success)
    g_task_return_boolean (outer, TRUE);
  else
    g_task_return_error (outer, g_steal_pointer (&error));
}

/* COPY/MOVE preconditions that need no I/O. */
static gboolean
validate_transfer (DoryJob *self, GError **error)
{
  if (self->dest_dir == NULL)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                           "No destination folder");
      return FALSE;
    }

  for (GList *l = self->sources; l != NULL; l = l->next)
    {
      if (dory_file_is_inside (self->dest_dir, l->data))
        {
          g_autofree char *name = display_basename (l->data);
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                       "Cannot %s “%s” into itself",
                       self->kind == DORY_JOB_MOVE ? "move" : "copy", name);
          return FALSE;
        }
    }

  return TRUE;
}

void
dory_job_run_async (DoryJob             *job,
                    GCancellable        *cancellable,
                    GAsyncReadyCallback  callback,
                    gpointer             user_data)
{
  g_autoptr (GTask) outer = NULL;
  g_autoptr (GTask) inner = NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (GMainContext) context = NULL;
  Worker *w;

  g_return_if_fail (DORY_IS_JOB (job));
  g_return_if_fail (cancellable == NULL || G_IS_CANCELLABLE (cancellable));

  outer = g_task_new (job, cancellable, callback, user_data);
  g_task_set_source_tag (outer, dory_job_run_async);

  if (job->started)
    {
      g_task_return_new_error (outer, G_IO_ERROR, G_IO_ERROR_PENDING,
                               "The job has already been started");
      return;
    }
  job->started = TRUE;

  if ((job->kind == DORY_JOB_COPY || job->kind == DORY_JOB_MOVE)
      && !validate_transfer (job, &error))
    {
      g_task_return_error (outer, g_steal_pointer (&error));
      return;
    }

  w = g_new0 (Worker, 1);
  w->job = job;
  w->cancellable = cancellable;
  w->items = g_ptr_array_new_with_free_func ((GDestroyNotify) item_free);
  w->output = g_string_new (NULL);
  w->start_time = g_get_monotonic_time ();

  g_object_freeze_notify (G_OBJECT (job));
  set_fraction (job, 0.0);
  set_running (job, TRUE);
  g_object_thaw_notify (G_OBJECT (job));
  job->pending_fraction = 0.0;

  context = g_main_context_ref_thread_default ();
  job->notify_source = g_timeout_source_new (NOTIFY_INTERVAL_MS);
  g_source_set_callback (job->notify_source, notify_timeout_cb, job, NULL);
  g_source_set_static_name (job->notify_source, "[dory] job progress");
  g_source_attach (job->notify_source, context);

  if (cancellable != NULL)
    {
      job->cancellable = g_object_ref (cancellable);
      job->cancelled_id = g_cancellable_connect (cancellable, G_CALLBACK (on_cancelled),
                                                 job, NULL);
    }

  inner = g_task_new (job, cancellable, on_worker_done, g_steal_pointer (&outer));
  /* The worker decides: a cancel that lands after the last item finished
   * must not turn a completed job into a cancelled one. */
  g_task_set_check_cancellable (inner, FALSE);
  g_task_set_source_tag (inner, dory_job_run_async);
  g_task_set_task_data (inner, w, (GDestroyNotify) worker_free);
  g_task_run_in_thread (inner, worker_thread);
}

gboolean
dory_job_run_finish (DoryJob *job, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (DORY_IS_JOB (job), FALSE);
  g_return_val_if_fail (g_task_is_valid (result, job), FALSE);

  return g_task_propagate_boolean (G_TASK (result), error);
}

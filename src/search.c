/* search.c: recursive search with fd (fallback: locate, then find) and the
 * search bar.
 *
 * Engine: each search is a refcounted Job.  The process's stdout is read
 * asynchronously and split on NUL; paths are sent in chunks to worker
 * threads that query their GFileInfo; finished infos are appended to the
 * result store in batches from a 100 ms timeout on the main thread.
 * Starting a new search (or cancelling) kills the process and cancels the
 * job, so callbacks still in flight drop their results.
 */
#include "search.h"
#include "util.h"

#include <string.h>

#define MAX_RESULTS     5000
#define READ_SIZE       65536
#define FLUSH_INTERVAL  100   /* ms */

/* --- Engine --------------------------------------------------------------- */

typedef struct _Job Job;

struct _DorySearch
{
  GObject parent_instance;

  GListStore *store;   /* results of the current search */
  Job *job;            /* current search, NULL when idle */
  gboolean running;
  gboolean capped;
};

G_DEFINE_FINAL_TYPE (DorySearch, dory_search, G_TYPE_OBJECT)

enum
{
  PROP_0,
  PROP_RUNNING,
  PROP_CAPPED,
  N_PROPS
};

static GParamSpec *search_props[N_PROPS];

struct _Job
{
  DorySearch *search;          /* NULL once abandoned */
  GCancellable *cancellable;   /* cancelled once abandoned */
  GSubprocess *process;
  GInputStream *stdout_pipe;
  GListStore *store;
  GByteArray *partial;         /* bytes after the last NUL */
  GPtrArray *pending;          /* GFileInfo not yet in @store */
  guint flush_id;
  guint outstanding;           /* worker tasks in flight */
  guint count;                 /* paths accepted so far */
  gboolean reading;

  /* Filtering, for the locate fallback. */
  gboolean use_locate;
  gboolean hidden;
  gboolean full_path;
  char *root_prefix;           /* root path ending in '/' */
  char *query_folded;
};

static void
job_free (Job *job)
{
  g_assert (job->flush_id == 0);
  g_clear_object (&job->cancellable);
  g_clear_object (&job->process);
  g_clear_object (&job->stdout_pipe);
  g_clear_object (&job->store);
  g_clear_pointer (&job->partial, g_byte_array_unref);
  g_clear_pointer (&job->pending, g_ptr_array_unref);
  g_free (job->root_prefix);
  g_free (job->query_folded);
}

static Job *
job_ref (Job *job)
{
  return g_rc_box_acquire (job);
}

static void
job_unref (Job *job)
{
  g_rc_box_release_full (job, (GDestroyNotify) job_free);
}

static gboolean
job_is_abandoned (Job *job)
{
  return job->search == NULL || g_cancellable_is_cancelled (job->cancellable);
}

static void
set_running (DorySearch *self, gboolean running)
{
  if (self->running == running)
    return;
  self->running = running;
  g_object_notify_by_pspec (G_OBJECT (self), search_props[PROP_RUNNING]);
}

static void
set_capped (DorySearch *self, gboolean capped)
{
  if (self->capped == capped)
    return;
  self->capped = capped;
  g_object_notify_by_pspec (G_OBJECT (self), search_props[PROP_CAPPED]);
}

static void
job_stop_process (Job *job)
{
  if (job->process != NULL)
    g_subprocess_force_exit (job->process);
}

static void
job_flush (Job *job)
{
  if (job->pending->len == 0)
    return;
  g_list_store_splice (job->store, g_list_model_get_n_items (G_LIST_MODEL (job->store)), 0,
                       job->pending->pdata, job->pending->len);
  g_ptr_array_set_size (job->pending, 0);
}

static gboolean
on_flush_timeout (gpointer user_data)
{
  Job *job = user_data;

  job->flush_id = 0;
  job_flush (job);
  return G_SOURCE_REMOVE;
}

/* Abandon @job: kill the process, drop pending results.  Releases the
 * search's reference. */
static void
job_abandon (Job *job)
{
  g_cancellable_cancel (job->cancellable);
  job_stop_process (job);
  g_clear_handle_id (&job->flush_id, g_source_remove);
  g_ptr_array_set_size (job->pending, 0);
  job->search = NULL;
  job_unref (job);
}

/* Called whenever reading or a worker finished. */
static void
job_check_done (Job *job)
{
  if (job_is_abandoned (job) || job->reading || job->outstanding > 0)
    return;

  g_clear_handle_id (&job->flush_id, g_source_remove);
  job_flush (job);

  DorySearch *self = job->search;
  self->job = NULL;
  set_running (self, FALSE);
  job->search = NULL;
  job_unref (job);   /* the search's reference */
}

/* Worker thread: query infos for a chunk of paths. */
static void
query_thread (GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable)
{
  GPtrArray *paths = task_data;
  g_autoptr (GPtrArray) infos = g_ptr_array_new_with_free_func (g_object_unref);

  for (guint i = 0; i < paths->len; i++)
    {
      if (g_cancellable_is_cancelled (cancellable))
        break;

      g_autoptr (GFile) file = g_file_new_for_path (g_ptr_array_index (paths, i));
      g_autoptr (GFileInfo) info = g_file_query_info (file, DORY_FILE_ATTRIBUTES,
                                                      G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                                      cancellable, NULL);
      if (info == NULL)
        continue;   /* vanished since the search found it */
      dory_info_set_file (info, file);
      g_ptr_array_add (infos, g_steal_pointer (&info));
    }

  g_task_return_pointer (task, g_steal_pointer (&infos), (GDestroyNotify) g_ptr_array_unref);
}

static void
on_query_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
  Job *job = user_data;
  g_autoptr (GPtrArray) infos = g_task_propagate_pointer (G_TASK (result), NULL);

  job->outstanding--;
  if (!job_is_abandoned (job) && infos != NULL && infos->len > 0)
    {
      for (guint i = 0; i < infos->len; i++)
        g_ptr_array_add (job->pending, g_object_ref (g_ptr_array_index (infos, i)));
      if (job->flush_id == 0)
        job->flush_id = g_timeout_add (FLUSH_INTERVAL, on_flush_timeout, job);
    }
  job_check_done (job);
  job_unref (job);
}

static void
dispatch_paths (Job *job, GPtrArray *paths)
{
  if (paths->len == 0)
    return;

  GTask *task = g_task_new (NULL, job->cancellable, on_query_done, job_ref (job));
  g_task_set_task_data (task, g_ptr_array_ref (paths), (GDestroyNotify) g_ptr_array_unref);
  job->outstanding++;
  g_task_run_in_thread (task, query_thread);
  g_object_unref (task);
}

/* @text as a POSIX extended regex matching it literally. */
static char *
ere_escape (const char *text)
{
  GString *out = g_string_new (NULL);

  for (const char *p = text; *p != '\0'; p++)
    {
      if (strchr (".[]{}()\\*+?^$|", *p) != NULL)
        g_string_append_c (out, '\\');
      g_string_append_c (out, *p);
    }
  return g_string_free (out, FALSE);
}

/* @text as an fnmatch() pattern matching it literally. */
static char *
glob_escape (const char *text)
{
  GString *out = g_string_new (NULL);

  for (const char *p = text; *p != '\0'; p++)
    {
      if (strchr ("*?[]\\", *p) != NULL)
        g_string_append_c (out, '\\');
      g_string_append_c (out, *p);
    }
  return g_string_free (out, FALSE);
}

/* Case-insensitive substring test for the locate and find fallbacks; it
 * gives them fd's rules (under the root, hidden, name or full path). */
static gboolean
locate_accepts (Job *job, const char *path)
{
  if (!g_str_has_prefix (path, job->root_prefix))
    return FALSE;

  const char *rel = path + strlen (job->root_prefix);
  if (rel[0] == '\0')
    return FALSE;

  if (!job->hidden)
    {
      if (rel[0] == '.' || strstr (rel, "/.") != NULL)
        return FALSE;
    }

  const char *subject = rel;
  if (!job->full_path)
    {
      const char *slash = strrchr (rel, '/');
      if (slash != NULL)
        subject = slash + 1;
    }

  g_autofree char *valid = g_utf8_make_valid (subject, -1);
  g_autofree char *folded = g_utf8_casefold (valid, -1);
  return strstr (folded, job->query_folded) != NULL;
}

/* Consume complete NUL-terminated paths from @job->partial. */
static void
process_output (Job *job, gboolean at_eof)
{
  g_autoptr (GPtrArray) paths = g_ptr_array_new_with_free_func (g_free);
  gsize start = 0;

  if (at_eof && job->partial->len > 0 && job->partial->data[job->partial->len - 1] != '\0')
    g_byte_array_append (job->partial, (const guint8 *) "", 1);

  for (gsize i = 0; i < job->partial->len && job->count < MAX_RESULTS; i++)
    {
      if (job->partial->data[i] != '\0')
        continue;

      const char *raw = (const char *) job->partial->data + start;
      gsize len = i - start;
      start = i + 1;

      /* fd prints directories with a trailing '/'. */
      while (len > 1 && raw[len - 1] == '/')
        len--;
      if (len == 0)
        continue;

      char *path = g_strndup (raw, len);
      if (job->use_locate && !locate_accepts (job, path))
        {
          g_free (path);
          continue;
        }
      g_ptr_array_add (paths, path);
      job->count++;
    }

  g_byte_array_remove_range (job->partial, 0, (guint) start);
  dispatch_paths (job, paths);

  if (job->count >= MAX_RESULTS)
    {
      set_capped (job->search, TRUE);
      job_stop_process (job);
      g_byte_array_set_size (job->partial, 0);
      job->reading = FALSE;
    }
}

static void read_next (Job *job);

static void
on_read (GObject *source, GAsyncResult *result, gpointer user_data)
{
  Job *job = user_data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GBytes) bytes = g_input_stream_read_bytes_finish (G_INPUT_STREAM (source), result, &error);

  if (job_is_abandoned (job))
    {
      job_unref (job);
      return;
    }

  if (bytes == NULL || g_bytes_get_size (bytes) == 0)
    {
      if (error != NULL)
        g_warning ("Search: reading results failed: %s", error->message);
      process_output (job, TRUE);
      job->reading = FALSE;
    }
  else
    {
      gsize size = 0;
      const guint8 *data = g_bytes_get_data (bytes, &size);
      g_byte_array_append (job->partial, data, (guint) size);
      process_output (job, FALSE);
      if (job->reading)
        read_next (job);
    }

  job_check_done (job);
  job_unref (job);
}

static void
read_next (Job *job)
{
  g_input_stream_read_bytes_async (job->stdout_pipe, READ_SIZE, G_PRIORITY_DEFAULT,
                                   job->cancellable, on_read, job_ref (job));
}

static char *
find_fd (void)
{
  char *program = g_find_program_in_path ("fd");
  if (program == NULL)
    program = g_find_program_in_path ("fdfind");
  return program;
}

static void
cancel_current (DorySearch *self)
{
  if (self->job != NULL)
    {
      Job *job = g_steal_pointer (&self->job);
      job_abandon (job);
    }
  set_running (self, FALSE);
}

static void
dory_search_dispose (GObject *object)
{
  DorySearch *self = DORY_SEARCH (object);

  if (self->job != NULL)
    job_abandon (g_steal_pointer (&self->job));
  g_clear_object (&self->store);

  G_OBJECT_CLASS (dory_search_parent_class)->dispose (object);
}

static void
dory_search_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
  DorySearch *self = DORY_SEARCH (object);

  switch (prop_id)
    {
    case PROP_RUNNING:
      g_value_set_boolean (value, self->running);
      break;
    case PROP_CAPPED:
      g_value_set_boolean (value, self->capped);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
dory_search_class_init (DorySearchClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = dory_search_dispose;
  object_class->get_property = dory_search_get_property;

  search_props[PROP_RUNNING] =
    g_param_spec_boolean ("running", NULL, NULL, FALSE,
                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
  /* TRUE when the current search stopped at the result limit. */
  search_props[PROP_CAPPED] =
    g_param_spec_boolean ("capped", NULL, NULL, FALSE,
                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
  g_object_class_install_properties (object_class, N_PROPS, search_props);
}

static void
dory_search_init (DorySearch *self)
{
}

DorySearch *
dory_search_new (void)
{
  return g_object_new (DORY_TYPE_SEARCH, NULL);
}

GListModel *
dory_search_start (DorySearch *self, GFile *root, const char *query, gboolean hidden)
{
  g_return_val_if_fail (DORY_IS_SEARCH (self), NULL);
  g_return_val_if_fail (root == NULL || G_IS_FILE (root), NULL);

  cancel_current (self);
  set_capped (self, FALSE);
  g_clear_object (&self->store);
  self->store = g_list_store_new (G_TYPE_FILE_INFO);

  if (query == NULL || query[0] == '\0' || root == NULL)
    return G_LIST_MODEL (self->store);

  g_autofree char *root_path = g_file_get_path (root);
  if (root_path == NULL)
    return G_LIST_MODEL (self->store);   /* fd and locate only see local files */

  g_autofree char *fd = find_fd ();
  gboolean full_path = strchr (query, '/') != NULL;
  g_autoptr (GStrvBuilder) builder = g_strv_builder_new ();

  if (fd != NULL)
    {
      g_strv_builder_add_many (builder, fd, "-0", "--absolute-path", "--color", "never",
                               "--no-ignore", "--fixed-strings",
                               "--ignore-case", NULL);
      if (hidden)
        g_strv_builder_add (builder, "--hidden");
      if (full_path)
        g_strv_builder_add (builder, "--full-path");
      g_strv_builder_add_many (builder, "--", query, root_path, NULL);
    }
  else
    {
      g_autofree char *locate = g_find_program_in_path ("locate");
      g_autofree char *find = locate == NULL ? g_find_program_in_path ("find") : NULL;
      if (locate != NULL)
        {
          /* locate reads *, ? and [ as a glob over the whole path; a regex
           * with everything escaped finds the literal text, like fd
           * --fixed-strings. */
          g_autofree char *pattern = ere_escape (query);
          g_strv_builder_add_many (builder, locate, "-0", "-i", "--regex", "--", pattern, NULL);
        }
      else if (find != NULL)
        {
          /* -iname/-ipath only narrow the output; locate_accepts() has the
           * final say, with Unicode case folding.  find folds non-ASCII
           * case only in a UTF-8 locale, so such queries are not narrowed.
           * root_path is absolute, so find never reads it as an option or
           * expression. */
          g_strv_builder_add_many (builder, find, root_path, "-mindepth", "1", NULL);
          if (!hidden)
            g_strv_builder_add_many (builder, "-name", ".*", "-prune", "-o", NULL);
          if (g_str_is_ascii (query))
            {
              g_autofree char *escaped = glob_escape (query);
              g_autofree char *pattern = g_strconcat ("*", escaped, "*", NULL);
              g_strv_builder_add_many (builder, full_path ? "-ipath" : "-iname", pattern, NULL);
            }
          g_strv_builder_add (builder, "-print0");
        }
      else
        {
          g_warning ("Search: none of fd, locate and find is installed");
          return G_LIST_MODEL (self->store);
        }
    }

  g_auto (GStrv) argv = g_strv_builder_end (builder);
  g_autoptr (GError) error = NULL;
  g_autoptr (GSubprocess) process =
    g_subprocess_newv ((const char * const *) argv,
                       G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                       &error);
  if (process == NULL)
    {
      g_warning ("Search: could not run %s: %s", argv[0], error->message);
      return G_LIST_MODEL (self->store);
    }

  Job *job = g_rc_box_new0 (Job);
  job->search = self;
  job->cancellable = g_cancellable_new ();
  job->process = g_steal_pointer (&process);
  job->stdout_pipe = g_object_ref (g_subprocess_get_stdout_pipe (job->process));
  job->store = g_object_ref (self->store);
  job->partial = g_byte_array_new ();
  job->pending = g_ptr_array_new_with_free_func (g_object_unref);
  job->reading = TRUE;
  job->use_locate = fd == NULL;   /* locate or find: filter in Dory */
  job->hidden = hidden;
  job->full_path = full_path;
  job->root_prefix = g_str_has_suffix (root_path, "/")
                     ? g_strdup (root_path) : g_strconcat (root_path, "/", NULL);
  g_autofree char *valid_query = g_utf8_make_valid (query, -1);
  job->query_folded = g_utf8_casefold (valid_query, -1);

  self->job = job;   /* the search's reference */
  set_running (self, TRUE);
  read_next (job);

  return G_LIST_MODEL (self->store);
}

void
dory_search_cancel (DorySearch *self)
{
  g_return_if_fail (DORY_IS_SEARCH (self));
  cancel_current (self);
}

gboolean
dory_search_is_running (DorySearch *self)
{
  g_return_val_if_fail (DORY_IS_SEARCH (self), FALSE);
  return self->running;
}

/* --- Search bar ------------------------------------------------------------ */

struct _DorySearchBar
{
  GtkWidget parent_instance;

  GtkWidget *box;
  GtkWidget *entry;
  GtkWidget *spinner;
  GtkWidget *count_label;

  DorySearch *search;
  GListModel *model;       /* current results, for the count */
  GFile *root;
  gboolean show_hidden;
  gboolean active;
};

G_DEFINE_FINAL_TYPE (DorySearchBar, dory_search_bar, GTK_TYPE_WIDGET)

enum
{
  SIGNAL_RESULTS,
  SIGNAL_STOPPED,
  N_SIGNALS
};

static guint bar_signals[N_SIGNALS];

static void
update_count (DorySearchBar *self)
{
  const char *text = gtk_editable_get_text (GTK_EDITABLE (self->entry));

  if (self->model == NULL || text[0] == '\0')
    {
      gtk_widget_set_visible (self->count_label, FALSE);
      return;
    }

  guint n = g_list_model_get_n_items (self->model);
  gboolean capped = FALSE;
  g_object_get (self->search, "capped", &capped, NULL);

  g_autofree char *label = NULL;
  if (capped)
    label = g_strdup_printf ("%u+ results", n);
  else if (n == 1)
    label = g_strdup ("1 result");
  else
    label = g_strdup_printf ("%u results", n);

  gtk_label_set_text (GTK_LABEL (self->count_label), label);
  gtk_widget_set_visible (self->count_label, TRUE);
}

static void
on_items_changed (GListModel *model, guint position, guint removed, guint added,
                  DorySearchBar *self)
{
  update_count (self);
}

static void
on_capped_changed (DorySearch *search, GParamSpec *pspec, DorySearchBar *self)
{
  update_count (self);
}

static void
on_running_changed (DorySearch *search, GParamSpec *pspec, DorySearchBar *self)
{
  gboolean running = dory_search_is_running (search);

  gtk_spinner_set_spinning (GTK_SPINNER (self->spinner), running);
  gtk_widget_set_visible (self->spinner, running);
}

static void
set_model (DorySearchBar *self, GListModel *model)
{
  if (self->model != NULL)
    g_signal_handlers_disconnect_by_func (self->model, on_items_changed, self);
  g_set_object (&self->model, model);
  if (model != NULL)
    g_signal_connect (model, "items-changed", G_CALLBACK (on_items_changed), self);
}

static void
run_search (DorySearchBar *self)
{
  const char *text = gtk_editable_get_text (GTK_EDITABLE (self->entry));
  GListModel *model = dory_search_start (self->search, self->root, text, self->show_hidden);

  set_model (self, model);
  update_count (self);
  g_signal_emit (self, bar_signals[SIGNAL_RESULTS], 0, model);
}

static void
on_search_changed (GtkSearchEntry *entry, DorySearchBar *self)
{
  if (self->active)
    run_search (self);
}

static void
on_entry_activate (GtkSearchEntry *entry, DorySearchBar *self)
{
  /* Enter skips the typing delay. */
  if (self->active)
    run_search (self);
}

static void
on_stop_search (GtkSearchEntry *entry, DorySearchBar *self)
{
  dory_search_bar_stop (self);
}

static void
on_close_clicked (GtkButton *button, DorySearchBar *self)
{
  dory_search_bar_stop (self);
}

static void
dory_search_bar_dispose (GObject *object)
{
  DorySearchBar *self = DORY_SEARCH_BAR (object);

  if (self->search != NULL)
    {
      g_signal_handlers_disconnect_by_data (self->search, self);
      dory_search_cancel (self->search);
      g_clear_object (&self->search);
    }
  set_model (self, NULL);
  g_clear_object (&self->root);
  g_clear_pointer (&self->box, gtk_widget_unparent);
  self->entry = NULL;
  self->spinner = NULL;
  self->count_label = NULL;

  G_OBJECT_CLASS (dory_search_bar_parent_class)->dispose (object);
}

static void
dory_search_bar_class_init (DorySearchBarClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->dispose = dory_search_bar_dispose;

  gtk_widget_class_set_layout_manager_type (widget_class, GTK_TYPE_BIN_LAYOUT);
  gtk_widget_class_set_css_name (widget_class, "dory-search-bar");

  bar_signals[SIGNAL_RESULTS] =
    g_signal_new ("results", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                  NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_LIST_MODEL);
  bar_signals[SIGNAL_STOPPED] =
    g_signal_new ("stopped", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                  NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
dory_search_bar_init (DorySearchBar *self)
{
  gtk_widget_set_visible (GTK_WIDGET (self), FALSE);

  self->search = dory_search_new ();
  g_signal_connect (self->search, "notify::running", G_CALLBACK (on_running_changed), self);
  g_signal_connect (self->search, "notify::capped", G_CALLBACK (on_capped_changed), self);

  self->box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_margin_start (self->box, 6);
  gtk_widget_set_margin_end (self->box, 6);
  gtk_widget_set_margin_top (self->box, 4);
  gtk_widget_set_margin_bottom (self->box, 4);
  gtk_widget_set_parent (self->box, GTK_WIDGET (self));

  self->entry = gtk_search_entry_new ();
  gtk_widget_set_hexpand (self->entry, TRUE);
  gtk_search_entry_set_search_delay (GTK_SEARCH_ENTRY (self->entry), 300);
  gtk_search_entry_set_placeholder_text (GTK_SEARCH_ENTRY (self->entry), "Search files and folders");
  g_signal_connect (self->entry, "search-changed", G_CALLBACK (on_search_changed), self);
  g_signal_connect (self->entry, "activate", G_CALLBACK (on_entry_activate), self);
  g_signal_connect (self->entry, "stop-search", G_CALLBACK (on_stop_search), self);
  gtk_box_append (GTK_BOX (self->box), self->entry);

  self->spinner = gtk_spinner_new ();
  gtk_widget_set_visible (self->spinner, FALSE);
  gtk_box_append (GTK_BOX (self->box), self->spinner);

  self->count_label = gtk_label_new (NULL);
  gtk_widget_add_css_class (self->count_label, "dim-label");
  gtk_widget_add_css_class (self->count_label, "numeric");
  gtk_widget_set_visible (self->count_label, FALSE);
  gtk_box_append (GTK_BOX (self->box), self->count_label);

  GtkWidget *close = gtk_button_new_from_icon_name ("window-close-symbolic");
  gtk_widget_add_css_class (close, "flat");
  gtk_widget_set_tooltip_text (close, "Close search");
  gtk_widget_set_valign (close, GTK_ALIGN_CENTER);
  g_signal_connect (close, "clicked", G_CALLBACK (on_close_clicked), self);
  gtk_box_append (GTK_BOX (self->box), close);
}

DorySearchBar *
dory_search_bar_new (void)
{
  return g_object_new (DORY_TYPE_SEARCH_BAR, NULL);
}

void
dory_search_bar_start (DorySearchBar *self, GFile *root, gboolean show_hidden)
{
  g_return_if_fail (DORY_IS_SEARCH_BAR (self));
  g_return_if_fail (G_IS_FILE (root));

  gboolean changed = !self->active
                     || self->root == NULL
                     || !g_file_equal (self->root, root)
                     || self->show_hidden != show_hidden;

  g_set_object (&self->root, root);
  self->show_hidden = show_hidden;
  self->active = TRUE;

  gtk_widget_set_visible (GTK_WIDGET (self), TRUE);
  gtk_widget_grab_focus (self->entry);
  gtk_editable_select_region (GTK_EDITABLE (self->entry), 0, -1);

  /* Reopening with text left from last time searches it again. */
  const char *text = gtk_editable_get_text (GTK_EDITABLE (self->entry));
  if (changed && text[0] != '\0')
    run_search (self);
}

void
dory_search_bar_stop (DorySearchBar *self)
{
  g_return_if_fail (DORY_IS_SEARCH_BAR (self));

  gboolean was_active = self->active;

  self->active = FALSE;
  dory_search_cancel (self->search);
  gtk_widget_set_visible (GTK_WIDGET (self), FALSE);

  if (was_active)
    g_signal_emit (self, bar_signals[SIGNAL_STOPPED], 0);
}

gboolean
dory_search_bar_is_active (DorySearchBar *self)
{
  g_return_val_if_fail (DORY_IS_SEARCH_BAR (self), FALSE);
  return self->active;
}

GFile *
dory_search_bar_get_root (DorySearchBar *self)
{
  g_return_val_if_fail (DORY_IS_SEARCH_BAR (self), NULL);
  return self->root;
}

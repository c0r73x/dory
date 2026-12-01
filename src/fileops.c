/* fileops.c: GTK-free file operations engine.  STUB: implemented in step 2. */
#include "fileops.h"
#include "util.h"

void
dory_conflict_free (DoryConflict *conflict)
{
  if (conflict == NULL)
    return;
  g_clear_object (&conflict->source);
  g_clear_object (&conflict->dest);
  g_free (conflict);
}

GPtrArray *
dory_fileops_find_conflicts (GList *sources, GFile *dest_dir)
{
  return g_ptr_array_new_with_free_func ((GDestroyNotify) dory_conflict_free);
}

GFile *
dory_fileops_unique_name (GFile *dir, const char *basename)
{
  return g_file_get_child (dir, basename);
}

gboolean
dory_fileops_same_filesystem (GFile *a, GFile *b)
{
  return FALSE;
}

struct _DoryJob
{
  GObject parent_instance;
  DoryJobKind kind;
};

G_DEFINE_FINAL_TYPE (DoryJob, dory_job, G_TYPE_OBJECT)

static void dory_job_class_init (DoryJobClass *klass) {}
static void dory_job_init (DoryJob *self) {}

DoryJob *
dory_job_new (DoryJobKind kind, GList *sources, GFile *dest_dir)
{
  DoryJob *job = g_object_new (DORY_TYPE_JOB, NULL);
  job->kind = kind;
  return job;
}

DoryJobKind dory_job_get_kind (DoryJob *job) { return job->kind; }
void dory_job_set_conflict_action (DoryJob *job, GFile *source, DoryConflictAction action) {}
void dory_job_set_default_conflict_action (DoryJob *job, DoryConflictAction action) {}
void dory_job_set_force_rsync (DoryJob *job, gboolean force) {}

void
dory_job_run_async (DoryJob *job, GCancellable *cancellable,
                    GAsyncReadyCallback callback, gpointer user_data)
{
  g_task_report_new_error (job, callback, user_data, dory_job_run_async,
                           G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Not implemented");
}

gboolean
dory_job_run_finish (DoryJob *job, GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean (G_TASK (result), error);
}

GList *dory_job_get_results (DoryJob *job) { return NULL; }
double dory_job_get_fraction (DoryJob *job) { return -1; }
const char *dory_job_get_status_text (DoryJob *job) { return ""; }
const char *dory_job_get_title (DoryJob *job) { return ""; }
gboolean dory_job_get_running (DoryJob *job) { return FALSE; }

gboolean
dory_fileops_new_folder (GFile *dir, const char *name, GFile **out_file, GError **error)
{
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Not implemented");
  return FALSE;
}

gboolean
dory_fileops_rename (GFile *file, const char *new_name, GFile **out_file, GError **error)
{
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Not implemented");
  return FALSE;
}

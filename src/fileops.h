/* fileops.h: GTK-free file operations engine.
 *
 * Copies and moves across filesystems run `rsync -a --info=progress2`;
 * moves within one filesystem, trashing and folder creation use one GIO call
 * each; permanent deletion runs `rm -rf --`.  Every external command gets
 * absolute paths after `--`.
 *
 * This file is linked into the GTK-free core library (libdory-core) that the
 * tests use.  The dialogs live in fileops-ui.h.
 */
#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

typedef enum
{
  DORY_JOB_COPY,     /* sources -> dest_dir/<basename> */
  DORY_JOB_MOVE,     /* sources -> dest_dir/<basename>, sources disappear */
  DORY_JOB_TRASH,    /* g_file_trash() each source; dest_dir must be NULL */
  DORY_JOB_DELETE,   /* rm -rf -- each source;     dest_dir must be NULL */
} DoryJobKind;

typedef enum
{
  DORY_CONFLICT_SKIP,       /* leave the existing destination alone, do not copy this source */
  DORY_CONFLICT_REPLACE,    /* overwrite files; directories are merged (rsync semantics) */
  DORY_CONFLICT_KEEP_BOTH,  /* copy to dory_fileops_unique_name (dest_dir, basename) */
} DoryConflictAction;

/* A destination path that already exists. */
typedef struct
{
  GFile *source;  /* owned */
  GFile *dest;    /* owned: dest_dir/<basename of source> */
  gboolean source_is_dir;
  gboolean dest_is_dir;
} DoryConflict;

void dory_conflict_free (DoryConflict *conflict);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (DoryConflict, dory_conflict_free)

/* Returns a GPtrArray of DoryConflict* (free func set) for each source whose
 * dest_dir/<basename> exists (lstat semantics: a dangling symlink counts).
 * Sources whose destination is the source itself (copying into the same
 * directory) are NOT reported: the job always keeps both for those.
 * Never NULL. */
GPtrArray *dory_fileops_find_conflicts (GList *sources, GFile *dest_dir);

/* A child of @dir named after @basename that does not exist yet:
 *   "a.txt" -> "a (2).txt", "a (3).txt", ...
 *   "dir"   -> "dir (2)"
 *   "a.tar.gz" -> "a (2).tar.gz"   (multi-part extensions .tar.*)
 *   ".bashrc" -> ".bashrc (2)"    (leading dot is not an extension)
 *   "a (2).txt" -> "a (3).txt"    (an existing " (N)" suffix is bumped)
 * Returns a new GFile; never NULL. */
GFile *dory_fileops_unique_name (GFile *dir, const char *basename);

/* TRUE when @a and @b live on the same filesystem (st_dev comparison; for a
 * path that does not exist yet its nearest existing ancestor is used). */
gboolean dory_fileops_same_filesystem (GFile *a, GFile *b);

#define DORY_TYPE_JOB (dory_job_get_type ())
G_DECLARE_FINAL_TYPE (DoryJob, dory_job, DORY, JOB, GObject)

/* @sources: GList of GFile* (local files only; not consumed, copied).
 * @dest_dir: destination directory for COPY/MOVE, NULL for TRASH/DELETE. */
DoryJob *dory_job_new (DoryJobKind kind, GList *sources, GFile *dest_dir);

DoryJobKind dory_job_get_kind (DoryJob *job);

/* Conflict resolution for one source (matched with g_file_equal) and the
 * default for every source without an explicit action.  Default: SKIP.
 * Must be called before dory_job_run_async(). */
void dory_job_set_conflict_action         (DoryJob *job, GFile *source, DoryConflictAction action);
void dory_job_set_default_conflict_action (DoryJob *job, DoryConflictAction action);

/* Always use rsync for MOVE even inside one filesystem (tests). */
void dory_job_set_force_rsync (DoryJob *job, gboolean force);

/* Runs the job.  Rules:
 *  - copying or moving a directory into itself or a descendant fails with
 *    G_IO_ERROR_INVALID_ARGUMENT before anything is touched;
 *  - moving a source onto itself (dest_dir is its parent) is a no-op for that
 *    source;
 *  - copying a source into its own parent always keeps both;
 *  - REPLACE of a file by a directory or a directory by a file removes the
 *    existing destination first;
 *  - cross-filesystem moves delete the sources only after rsync succeeded;
 *  - g_cancellable_cancel() kills a running rsync/rm and the task finishes
 *    with G_IO_ERROR_CANCELLED; files already transferred stay.
 * Failure of one source does not stop the others; the first error is
 * reported. */
void     dory_job_run_async  (DoryJob             *job,
                              GCancellable        *cancellable,
                              GAsyncReadyCallback  callback,
                              gpointer             user_data);
gboolean dory_job_run_finish (DoryJob *job, GAsyncResult *result, GError **error);

/* After the job finished (also on error): GList of GFile* that now exist in
 * dest_dir as a result of this job (COPY/MOVE).  Transfer none. */
GList *dory_job_get_results (DoryJob *job);

/* Properties (notify:: emitted on the main context while running):
 *   "fraction"     double 0..1 (-1 when unknown)
 *   "status-text"  string, e.g. "1.2 GB of 4.0 GB, 45 MB/s"
 *   "title"        string, e.g. "Copying 3 items to Pictures"
 *   "running"      boolean */
double      dory_job_get_fraction    (DoryJob *job);
const char *dory_job_get_status_text (DoryJob *job);
const char *dory_job_get_title       (DoryJob *job);
gboolean    dory_job_get_running     (DoryJob *job);

/* Create a folder: g_file_make_directory.  Synchronous, it is one syscall. */
gboolean dory_fileops_new_folder (GFile *dir, const char *name, GFile **out_file, GError **error);

/* Rename inside the same directory: g_file_set_display_name.  Fails with
 * G_IO_ERROR_EXISTS when the new name is taken, G_IO_ERROR_INVALID_FILENAME
 * when it contains '/' or is "", "." or "..". */
gboolean dory_fileops_rename (GFile *file, const char *new_name, GFile **out_file, GError **error);

G_END_DECLS

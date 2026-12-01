/* fileops-ui.c: dialogs around the fileops engine.
 *
 * COPY/MOVE: scan for conflicts (worker thread), ask about each one, then
 * run the job.  DELETE: confirm first.  TRASH: run right away.  A job that
 * is still running after 500 ms gets a small progress window; any error is
 * shown with the job title as heading.
 */
#include "fileops-ui.h"
#include "fileops.h"
#include "gtk-util.h"
#include "util.h"

#define PROGRESS_DELAY_MS 500
#define PULSE_INTERVAL_MS 100

#define CONFLICT_INFO_ATTRS                                             \
  G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE "," \
  G_FILE_ATTRIBUTE_STANDARD_ICON "," G_FILE_ATTRIBUTE_TIME_MODIFIED "," \
  G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC

/* Weak reference to the parent window: it may close while a job runs. */
static void
set_parent (GtkWindow **slot, GtkWindow *parent)
{
  *slot = parent;
  if (parent != NULL)
    g_object_add_weak_pointer (G_OBJECT (parent), (gpointer *) slot);
}

static void
clear_parent (GtkWindow **slot)
{
  if (*slot != NULL)
    g_object_remove_weak_pointer (G_OBJECT (*slot), (gpointer *) slot);
  *slot = NULL;
}

/* ------------------------------------------------------------------ */
/* Running a job                                                       */
/* ------------------------------------------------------------------ */

typedef struct
{
  DoryJob *job;
  GtkWindow *parent;            /* weak */
  GCancellable *cancellable;
  DoryFileopsDoneFunc done;
  gpointer user_data;
  guint show_id;                /* progress window delay */
  guint pulse_id;
  GtkWindow *window;            /* progress window, or NULL */
  GtkProgressBar *bar;
  GtkLabel *status;
} RunningJob;

static void
running_job_free (RunningJob *rj)
{
  g_clear_handle_id (&rj->show_id, g_source_remove);
  g_clear_handle_id (&rj->pulse_id, g_source_remove);
  if (rj->window != NULL)
    gtk_window_destroy (rj->window);
  clear_parent (&rj->parent);
  g_clear_object (&rj->cancellable);
  g_clear_object (&rj->job);
  g_free (rj);
}

static gboolean
pulse_cb (gpointer user_data)
{
  gtk_progress_bar_pulse (user_data);
  return G_SOURCE_CONTINUE;
}

static void
update_fraction (RunningJob *rj)
{
  double fraction = dory_job_get_fraction (rj->job);

  if (rj->bar == NULL)
    return;
  if (fraction < 0 || dory_job_get_kind (rj->job) == DORY_JOB_DELETE)
    {
      /* No usable progress (rm reports none): keep the bar moving. */
      if (rj->pulse_id == 0)
        rj->pulse_id = g_timeout_add (PULSE_INTERVAL_MS, pulse_cb, rj->bar);
      return;
    }

  g_clear_handle_id (&rj->pulse_id, g_source_remove);
  gtk_progress_bar_set_fraction (rj->bar, fraction);
}

static void
on_job_fraction (DoryJob *job, GParamSpec *pspec, gpointer user_data)
{
  update_fraction (user_data);
}

static void
on_job_status (DoryJob *job, GParamSpec *pspec, gpointer user_data)
{
  RunningJob *rj = user_data;

  if (rj->status != NULL)
    gtk_label_set_text (rj->status, dory_job_get_status_text (job));
}

static void
on_progress_cancel (GtkButton *button, gpointer user_data)
{
  RunningJob *rj = user_data;

  gtk_widget_set_sensitive (GTK_WIDGET (button), FALSE);
  g_cancellable_cancel (rj->cancellable);
}

static gboolean
on_progress_close_request (GtkWindow *window, gpointer user_data)
{
  RunningJob *rj = user_data;

  /* Closing the window cancels the job; the window goes away once the job
   * has actually stopped. */
  g_cancellable_cancel (rj->cancellable);
  return TRUE;
}

static gboolean
show_progress_window (gpointer user_data)
{
  RunningJob *rj = user_data;
  const char *title = dory_job_get_title (rj->job);

  rj->show_id = 0;

  GtkWidget *window = gtk_window_new ();
  gtk_window_set_title (GTK_WINDOW (window), title);
  gtk_window_set_resizable (GTK_WINDOW (window), FALSE);
  gtk_window_set_default_size (GTK_WINDOW (window), 420, -1);
  if (rj->parent != NULL)
    gtk_window_set_transient_for (GTK_WINDOW (window), rj->parent);
  gtk_widget_add_css_class (window, "dory-progress");

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_set_margin_top (box, 18);
  gtk_widget_set_margin_bottom (box, 18);
  gtk_widget_set_margin_start (box, 18);
  gtk_widget_set_margin_end (box, 18);
  gtk_window_set_child (GTK_WINDOW (window), box);

  GtkWidget *heading = gtk_label_new (title);
  gtk_label_set_xalign (GTK_LABEL (heading), 0);
  gtk_label_set_ellipsize (GTK_LABEL (heading), PANGO_ELLIPSIZE_MIDDLE);
  gtk_label_set_max_width_chars (GTK_LABEL (heading), 50);
  gtk_widget_add_css_class (heading, "heading");
  gtk_box_append (GTK_BOX (box), heading);

  GtkWidget *bar = gtk_progress_bar_new ();
  gtk_progress_bar_set_pulse_step (GTK_PROGRESS_BAR (bar), 0.1);
  gtk_box_append (GTK_BOX (box), bar);

  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_box_append (GTK_BOX (box), row);

  GtkWidget *status = gtk_label_new (dory_job_get_status_text (rj->job));
  gtk_label_set_xalign (GTK_LABEL (status), 0);
  gtk_label_set_ellipsize (GTK_LABEL (status), PANGO_ELLIPSIZE_END);
  gtk_widget_set_hexpand (status, TRUE);
  gtk_widget_add_css_class (status, "dim-label");
  gtk_widget_add_css_class (status, "caption");
  gtk_box_append (GTK_BOX (row), status);

  GtkWidget *cancel = gtk_button_new_with_mnemonic ("_Cancel");
  gtk_widget_set_valign (cancel, GTK_ALIGN_CENTER);
  g_signal_connect (cancel, "clicked", G_CALLBACK (on_progress_cancel), rj);
  gtk_box_append (GTK_BOX (row), cancel);

  g_signal_connect (window, "close-request", G_CALLBACK (on_progress_close_request), rj);

  rj->window = GTK_WINDOW (window);
  rj->bar = GTK_PROGRESS_BAR (bar);
  rj->status = GTK_LABEL (status);
  update_fraction (rj);

  gtk_window_present (rj->window);
  return G_SOURCE_REMOVE;
}

static void
on_job_finished (GObject *source, GAsyncResult *result, gpointer user_data)
{
  RunningJob *rj = user_data;
  g_autoptr (GError) error = NULL;
  gboolean success = dory_job_run_finish (rj->job, result, &error);
  GApplication *app = g_application_get_default ();

  g_signal_handlers_disconnect_by_data (rj->job, rj);
  g_clear_handle_id (&rj->show_id, g_source_remove);
  g_clear_handle_id (&rj->pulse_id, g_source_remove);
  if (rj->window != NULL)
    {
      gtk_window_destroy (rj->window);
      rj->window = NULL;
      rj->bar = NULL;
      rj->status = NULL;
    }

  if (!success && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    dory_show_error (rj->parent, dory_job_get_title (rj->job), error);

  if (rj->done != NULL)
    rj->done (dory_job_get_results (rj->job), success, rj->user_data);

  running_job_free (rj);
  if (app != NULL)
    g_application_release (app);
}

/* Runs @job (consumed) with progress window, error dialog and @done. */
static void
run_job (DoryJob *job, GtkWindow *parent, DoryFileopsDoneFunc done, gpointer user_data)
{
  RunningJob *rj = g_new0 (RunningJob, 1);
  GApplication *app = g_application_get_default ();

  rj->job = job;
  set_parent (&rj->parent, parent);
  rj->cancellable = g_cancellable_new ();
  rj->done = done;
  rj->user_data = user_data;

  /* Keep the application alive until the job is done, even when its last
   * window closes. */
  if (app != NULL)
    g_application_hold (app);

  g_signal_connect (job, "notify::fraction", G_CALLBACK (on_job_fraction), rj);
  g_signal_connect (job, "notify::status-text", G_CALLBACK (on_job_status), rj);
  rj->show_id = g_timeout_add (PROGRESS_DELAY_MS, show_progress_window, rj);

  dory_job_run_async (job, rj->cancellable, on_job_finished, rj);
}

/* ------------------------------------------------------------------ */
/* Conflicts                                                           */
/* ------------------------------------------------------------------ */

typedef struct
{
  DoryConflict *conflict;       /* owned by TransferOp::conflicts */
  GFileInfo *source_info;
  GFileInfo *dest_info;
} ConflictInfo;

typedef struct
{
  DoryJobKind kind;
  GtkWindow *parent;            /* weak */
  GList *files;
  GFile *dest_dir;
  DoryFileopsDoneFunc done;
  gpointer user_data;

  GPtrArray *conflicts;         /* DoryConflict* */
  GArray *infos;                /* ConflictInfo */
  guint current;
  /* "Apply to all" answers, kept apart for folder merges and the rest:
   * agreeing to merge folders must not replace a folder with a file. */
  int all_merge;                /* DoryConflictAction, or -1 */
  int all_other;
  DoryJob *job;
} TransferOp;

static gboolean
conflict_is_merge (const DoryConflict *conflict)
{
  return conflict->source_is_dir && conflict->dest_is_dir;
}

/* Conflicts from op->current on that are of the same kind as @conflict. */
static guint
count_same_kind (TransferOp *op, const DoryConflict *conflict)
{
  guint n = 0;

  for (guint i = op->current; i < op->conflicts->len; i++)
    if (conflict_is_merge (g_ptr_array_index (op->conflicts, i)) == conflict_is_merge (conflict))
      n++;
  return n;
}

static void
conflict_info_clear (ConflictInfo *info)
{
  g_clear_object (&info->source_info);
  g_clear_object (&info->dest_info);
}

static void
transfer_op_free (TransferOp *op)
{
  GApplication *app = g_application_get_default ();

  if (app != NULL)
    g_application_release (app);
  clear_parent (&op->parent);
  dory_file_list_free (op->files);
  g_clear_object (&op->dest_dir);
  g_clear_pointer (&op->infos, g_array_unref);
  g_clear_pointer (&op->conflicts, g_ptr_array_unref);
  g_clear_object (&op->job);
  g_free (op);
}

static void
transfer_op_run (TransferOp *op)
{
  run_job (g_steal_pointer (&op->job), op->parent, op->done, op->user_data);
  transfer_op_free (op);
}

static void
transfer_op_abort (TransferOp *op)
{
  if (op->done != NULL)
    op->done (NULL, FALSE, op->user_data);
  transfer_op_free (op);
}

/* Worker thread: conflicts plus what the dialog shows about both items. */
static void
scan_conflicts_thread (GTask *task, gpointer source_object, gpointer task_data,
                       GCancellable *cancellable)
{
  TransferOp *op = task_data;

  op->conflicts = dory_fileops_find_conflicts (op->files, op->dest_dir);
  op->infos = g_array_sized_new (FALSE, TRUE, sizeof (ConflictInfo), op->conflicts->len);
  g_array_set_clear_func (op->infos, (GDestroyNotify) conflict_info_clear);

  for (guint i = 0; i < op->conflicts->len; i++)
    {
      ConflictInfo info = { g_ptr_array_index (op->conflicts, i), NULL, NULL };

      info.source_info = g_file_query_info (info.conflict->source, CONFLICT_INFO_ATTRS,
                                            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                            cancellable, NULL);
      info.dest_info = g_file_query_info (info.conflict->dest, CONFLICT_INFO_ATTRS,
                                          G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                          cancellable, NULL);
      g_array_append_val (op->infos, info);
    }

  g_task_return_boolean (task, TRUE);
}

static void show_next_conflict (TransferOp *op);

typedef struct
{
  TransferOp *op;
  GtkWindow *window;
  GtkCheckButton *apply_all;    /* NULL with a single conflict */
  gboolean answered;
} ConflictDialog;

static void
conflict_answer (ConflictDialog *cd, int response)
{
  TransferOp *op = cd->op;
  gboolean apply_all = cd->apply_all != NULL && gtk_check_button_get_active (cd->apply_all);

  if (cd->answered)
    return;
  cd->answered = TRUE;
  gtk_window_destroy (cd->window);

  if (response < 0)
    {
      transfer_op_abort (op);
      return;
    }

  DoryConflict *conflict = g_ptr_array_index (op->conflicts, op->current);
  dory_job_set_conflict_action (op->job, conflict->source, (DoryConflictAction) response);
  op->current++;
  if (apply_all)
    {
      if (conflict_is_merge (conflict))
        op->all_merge = response;
      else
        op->all_other = response;
    }

  show_next_conflict (op);
}

static void
on_conflict_button (GtkButton *button, gpointer user_data)
{
  int response = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (button), "dory-response"));
  conflict_answer (user_data, response);
}

static gboolean
on_conflict_close_request (GtkWindow *window, gpointer user_data)
{
  conflict_answer (user_data, -1);
  return TRUE;
}

static char *
describe_item (GFileInfo *info, gboolean is_dir)
{
  g_autoptr (GDateTime) modified = info != NULL ? dory_info_get_modified (info) : NULL;
  g_autofree char *date = modified != NULL ? dory_format_date (modified) : NULL;
  g_autofree char *size = NULL;

  if (is_dir)
    size = g_strdup ("Folder");
  else if (info != NULL && g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_SIZE))
    size = g_format_size ((guint64) MAX (g_file_info_get_size (info), 0));
  else
    size = g_strdup ("Unknown size");

  if (date != NULL)
    return g_strdup_printf ("%s, modified %s", size, date);
  return g_steal_pointer (&size);
}

static void
add_item_row (GtkGrid *grid, int row, const char *caption, GFileInfo *info, gboolean is_dir)
{
  GIcon *gicon = info != NULL ? g_file_info_get_icon (info) : NULL;
  GtkWidget *icon = gicon != NULL ? gtk_image_new_from_gicon (gicon)
                                  : gtk_image_new_from_icon_name (is_dir ? "folder"
                                                                         : "text-x-generic");
  gtk_image_set_icon_size (GTK_IMAGE (icon), GTK_ICON_SIZE_LARGE);
  gtk_grid_attach (grid, icon, 0, row, 1, 2);

  GtkWidget *label = gtk_label_new (caption);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_widget_add_css_class (label, "heading");
  gtk_grid_attach (grid, label, 1, row, 1, 1);

  g_autofree char *text = describe_item (info, is_dir);
  GtkWidget *detail = gtk_label_new (text);
  gtk_label_set_xalign (GTK_LABEL (detail), 0);
  gtk_widget_add_css_class (detail, "dim-label");
  gtk_grid_attach (grid, detail, 1, row + 1, 1, 1);
}

static GtkWidget *
add_button (ConflictDialog *cd, GtkBox *box, const char *label, int response)
{
  GtkWidget *button = gtk_button_new_with_mnemonic (label);

  g_object_set_data (G_OBJECT (button), "dory-response", GINT_TO_POINTER (response));
  g_signal_connect (button, "clicked", G_CALLBACK (on_conflict_button), cd);
  gtk_box_append (box, button);
  return button;
}

static void
show_conflict_dialog (TransferOp *op)
{
  ConflictInfo *info = &g_array_index (op->infos, ConflictInfo, op->current);
  DoryConflict *conflict = info->conflict;
  gboolean merge = conflict->source_is_dir && conflict->dest_is_dir;
  guint remaining = count_same_kind (op, conflict);
  ConflictDialog *cd = g_new0 (ConflictDialog, 1);

  g_autofree char *basename = g_file_get_basename (conflict->dest);
  g_autofree char *name = g_filename_display_name (basename);
  g_autofree char *dest_name = NULL;
  {
    g_autofree char *dest_base = g_file_get_basename (op->dest_dir);
    dest_name = g_filename_display_name (dest_base);
  }
  g_autofree char *title = g_strdup_printf ("Replace “%s”?", name);

  cd->op = op;

  GtkWidget *window = gtk_window_new ();
  cd->window = GTK_WINDOW (window);
  g_object_set_data_full (G_OBJECT (window), "dory-conflict-dialog", cd, g_free);
  gtk_window_set_title (cd->window, title);
  gtk_window_set_modal (cd->window, TRUE);
  gtk_window_set_resizable (cd->window, FALSE);
  if (op->parent != NULL)
    gtk_window_set_transient_for (cd->window, op->parent);
  gtk_widget_add_css_class (window, "dory-conflict");
  g_signal_connect (window, "close-request", G_CALLBACK (on_conflict_close_request), cd);

  /* Escape cancels, like a dialog. */
  GtkEventController *shortcuts = gtk_shortcut_controller_new ();
  gtk_shortcut_controller_add_shortcut (GTK_SHORTCUT_CONTROLLER (shortcuts),
                                        gtk_shortcut_new (gtk_keyval_trigger_new (GDK_KEY_Escape, 0),
                                                          gtk_named_action_new ("window.close")));
  gtk_widget_add_controller (window, shortcuts);

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_top (box, 24);
  gtk_widget_set_margin_bottom (box, 18);
  gtk_widget_set_margin_start (box, 24);
  gtk_widget_set_margin_end (box, 24);
  gtk_window_set_child (cd->window, box);

  GtkWidget *heading = gtk_label_new (title);
  gtk_label_set_xalign (GTK_LABEL (heading), 0);
  gtk_label_set_wrap (GTK_LABEL (heading), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (heading), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_max_width_chars (GTK_LABEL (heading), 40);
  gtk_widget_add_css_class (heading, "title-2");
  gtk_box_append (GTK_BOX (box), heading);

  g_autofree char *body = NULL;
  if (merge)
    body = g_strdup_printf ("A folder with this name already exists in “%s”. Merging "
                            "adds the new folder's contents to it and replaces files "
                            "with the same name.", dest_name);
  else
    body = g_strdup_printf ("An item with this name already exists in “%s”.", dest_name);
  GtkWidget *body_label = gtk_label_new (body);
  gtk_label_set_xalign (GTK_LABEL (body_label), 0);
  gtk_label_set_wrap (GTK_LABEL (body_label), TRUE);
  gtk_label_set_max_width_chars (GTK_LABEL (body_label), 50);
  gtk_box_append (GTK_BOX (box), body_label);

  GtkWidget *grid = gtk_grid_new ();
  gtk_grid_set_column_spacing (GTK_GRID (grid), 12);
  gtk_grid_set_row_spacing (GTK_GRID (grid), 2);
  gtk_widget_set_margin_top (grid, 6);
  gtk_widget_set_margin_bottom (grid, 6);
  add_item_row (GTK_GRID (grid), 0, "Existing item", info->dest_info, conflict->dest_is_dir);
  GtkWidget *spacer = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_size_request (spacer, -1, 8);
  gtk_grid_attach (GTK_GRID (grid), spacer, 0, 2, 2, 1);
  add_item_row (GTK_GRID (grid), 3, merge ? "Folder to merge" : "Replace with",
                info->source_info, conflict->source_is_dir);
  gtk_box_append (GTK_BOX (box), grid);

  if (remaining > 1)
    {
      g_autofree char *label =
        g_strdup_printf (merge ? "_Apply to all folders (%u remaining)"
                               : "_Apply to all (%u remaining)", remaining);
      GtkWidget *check = gtk_check_button_new_with_mnemonic (label);
      cd->apply_all = GTK_CHECK_BUTTON (check);
      gtk_box_append (GTK_BOX (box), check);
    }

  GtkWidget *buttons = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_margin_top (buttons, 6);
  gtk_box_append (GTK_BOX (box), buttons);

  GtkWidget *cancel = add_button (cd, GTK_BOX (buttons), "_Cancel", -1);
  gtk_widget_set_hexpand (cancel, TRUE);
  gtk_widget_set_halign (cancel, GTK_ALIGN_START);
  add_button (cd, GTK_BOX (buttons), "_Skip", DORY_CONFLICT_SKIP);
  add_button (cd, GTK_BOX (buttons), "_Keep Both", DORY_CONFLICT_KEEP_BOTH);
  GtkWidget *replace = add_button (cd, GTK_BOX (buttons), merge ? "_Merge" : "_Replace",
                                   DORY_CONFLICT_REPLACE);
  gtk_widget_add_css_class (replace, merge ? "suggested-action" : "destructive-action");

  gtk_window_present (cd->window);
  gtk_widget_grab_focus (replace);
}

static void
show_next_conflict (TransferOp *op)
{
  /* Answer what "Apply to all" already covers. */
  while (op->current < op->conflicts->len)
    {
      DoryConflict *conflict = g_ptr_array_index (op->conflicts, op->current);
      int action = conflict_is_merge (conflict) ? op->all_merge : op->all_other;

      if (action < 0)
        break;
      dory_job_set_conflict_action (op->job, conflict->source, (DoryConflictAction) action);
      op->current++;
    }

  if (op->current >= op->conflicts->len)
    transfer_op_run (op);
  else
    show_conflict_dialog (op);
}

static void
on_conflicts_scanned (GObject *source, GAsyncResult *result, gpointer user_data)
{
  TransferOp *op = g_task_get_task_data (G_TASK (result));

  /* The task data is not freed with the task: the op lives on. */
  g_task_propagate_boolean (G_TASK (result), NULL);
  show_next_conflict (op);
}

static void
start_transfer (DoryJobKind kind, GtkWindow *parent, GList *files, GFile *dest_dir,
                DoryFileopsDoneFunc done, gpointer user_data)
{
  g_return_if_fail (G_IS_FILE (dest_dir));

  if (files == NULL)
    {
      if (done != NULL)
        done (NULL, TRUE, user_data);
      return;
    }

  TransferOp *op = g_new0 (TransferOp, 1);
  op->kind = kind;
  op->all_merge = -1;
  op->all_other = -1;
  /* Held while conflicts are scanned and asked about; run_job() takes over. */
  if (g_application_get_default () != NULL)
    g_application_hold (g_application_get_default ());
  set_parent (&op->parent, parent);
  op->files = dory_file_list_copy (files);
  op->dest_dir = g_object_ref (dest_dir);
  op->done = done;
  op->user_data = user_data;
  op->job = dory_job_new (kind, files, dest_dir);

  /* Copying a folder into itself fails right away; no point in asking
   * about conflicts first. */
  for (GList *l = files; l != NULL; l = l->next)
    {
      if (dory_file_is_inside (dest_dir, l->data))
        {
          transfer_op_run (op);
          return;
        }
    }

  g_autoptr (GTask) task = g_task_new (NULL, NULL, on_conflicts_scanned, NULL);
  g_task_set_source_tag (task, start_transfer);
  g_task_set_task_data (task, op, NULL);
  g_task_run_in_thread (task, scan_conflicts_thread);
}

void
dory_fileops_copy (GtkWindow *parent, GList *files, GFile *dest_dir,
                   DoryFileopsDoneFunc done, gpointer user_data)
{
  start_transfer (DORY_JOB_COPY, parent, files, dest_dir, done, user_data);
}

void
dory_fileops_move (GtkWindow *parent, GList *files, GFile *dest_dir,
                   DoryFileopsDoneFunc done, gpointer user_data)
{
  start_transfer (DORY_JOB_MOVE, parent, files, dest_dir, done, user_data);
}

/* ------------------------------------------------------------------ */
/* Trash and delete                                                    */
/* ------------------------------------------------------------------ */

void
dory_fileops_trash (GtkWindow *parent, GList *files,
                    DoryFileopsDoneFunc done, gpointer user_data)
{
  if (files == NULL)
    {
      if (done != NULL)
        done (NULL, TRUE, user_data);
      return;
    }

  run_job (dory_job_new (DORY_JOB_TRASH, files, NULL), parent, done, user_data);
}

typedef struct
{
  GtkWindow *parent;            /* weak */
  GList *files;
  DoryFileopsDoneFunc done;
  gpointer user_data;
} DeleteOp;

static void
delete_op_free (DeleteOp *op)
{
  clear_parent (&op->parent);
  dory_file_list_free (op->files);
  g_free (op);
}

static void
on_delete_confirmed (GObject *source, GAsyncResult *result, gpointer user_data)
{
  DeleteOp *op = user_data;
  int button = gtk_alert_dialog_choose_finish (GTK_ALERT_DIALOG (source), result, NULL);

  if (button == 1)
    run_job (dory_job_new (DORY_JOB_DELETE, op->files, NULL), op->parent, op->done,
             op->user_data);
  else if (op->done != NULL)
    op->done (NULL, FALSE, op->user_data);

  delete_op_free (op);
}

void
dory_fileops_delete (GtkWindow *parent, GList *files,
                     DoryFileopsDoneFunc done, gpointer user_data)
{
  if (files == NULL)
    {
      if (done != NULL)
        done (NULL, TRUE, user_data);
      return;
    }

  DeleteOp *op = g_new0 (DeleteOp, 1);
  set_parent (&op->parent, parent);
  op->files = dory_file_list_copy (files);
  op->done = done;
  op->user_data = user_data;

  g_autoptr (GtkAlertDialog) dialog = NULL;
  guint n = g_list_length (files);
  if (n == 1)
    {
      g_autofree char *basename = g_file_get_basename (files->data);
      g_autofree char *name = basename != NULL ? g_filename_display_name (basename)
                                               : g_file_get_uri (files->data);
      dialog = gtk_alert_dialog_new ("Permanently delete “%s”?", name);
    }
  else
    dialog = gtk_alert_dialog_new ("Permanently delete %u items?", n);

  const char *buttons[] = { "_Cancel", "_Delete", NULL };
  gtk_alert_dialog_set_detail (dialog, "Deleted items cannot be restored.");
  gtk_alert_dialog_set_buttons (dialog, buttons);
  gtk_alert_dialog_set_cancel_button (dialog, 0);
  gtk_alert_dialog_set_default_button (dialog, 0);
  gtk_alert_dialog_set_modal (dialog, TRUE);
  gtk_alert_dialog_choose (dialog, parent, NULL, on_delete_confirmed, op);
}

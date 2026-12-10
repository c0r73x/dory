/* dory-frame.c: the UI shared by the file manager window and the picker.
 *
 *   toolbar:  back forward up | path bar | search  list grid  menu
 *   message bar (transient)
 *   sidebar | search bar / browser (+ status bar) | preview
 *
 * The frame owns the "frame.*" actions and their keyboard shortcuts, the
 * navigation history and the right-click menu. */
#include "config.h"

#include "dory-frame.h"

#include "clipboard.h"
#include "context-menu.h"
#include "fileops-ui.h"
#include "gtk-util.h"
#include "pathbar.h"
#include "preview.h"
#include "search.h"
#include "settings.h"
#include "sidebar.h"
#include "trash.h"
#include "util.h"

enum
{
  SIG_LOCATION_CHANGED,
  SIG_SELECTION_CHANGED,
  SIG_FILE_ACTIVATED,
  N_SIGNALS
};
static guint signals[N_SIGNALS];

/* A history entry: a folder, or the trash when dir is NULL. */
typedef struct
{
  GFile *dir;
} Place;

static Place *
place_new (GFile *dir)
{
  Place *place = g_new0 (Place, 1);
  place->dir = dir ? g_object_ref (dir) : NULL;
  return place;
}

static void
place_free (gpointer data)
{
  Place *place = data;

  if (!place)
    return;
  g_clear_object (&place->dir);
  g_free (place);
}

static gboolean
place_equal (const Place *a, const Place *b)
{
  if (!a || !b)
    return FALSE;
  if (!a->dir || !b->dir)
    return a->dir == b->dir;
  return g_file_equal (a->dir, b->dir);
}

#define HISTORY_MAX 100

struct _DoryFrame
{
  GtkWidget parent_instance;

  DoryFrameMode mode;

  GtkWidget *box;
  GtkWidget *message_revealer;
  GtkWidget *message_label;
  guint message_timeout;
  GtkWidget *outer_paned;
  GtkWidget *inner_paned;
  GtkWidget *search_button;
  DorySidebar *sidebar;
  DoryPathbar *pathbar;
  DorySearchBar *search_bar;
  DoryBrowser *browser;
  DoryPreview *preview;
  GtkWidget *popover;           /* current right-click menu */

  GSimpleActionGroup *actions;

  /* History */
  Place *current;
  GQueue back;                  /* Place*, most recent first */
  GQueue forward;               /* Place*, next first */
  gboolean searching;           /* browser shows search results */
  gboolean stopping_search;

  /* Current folder state */
  gboolean dir_writable;
  GCancellable *writable_cancel;
  GCancellable *location_cancel;  /* dory_frame_set_location type query */

  gboolean preview_width_ready;
  guint preview_idle;
  GdkClipboard *clipboard;
  gulong clipboard_handler;
};

G_DEFINE_FINAL_TYPE (DoryFrame, dory_frame, GTK_TYPE_WIDGET)

/* ------------------------------------------------------------------ */
/* Keyboard shortcuts                                                   */
/* ------------------------------------------------------------------ */

typedef struct
{
  const char *action;    /* action name without "frame." */
  const char *target;    /* string parameter or NULL */
  const char *accels[4]; /* the first one is shown in menus */
} FrameAccel;

static const FrameAccel frame_accels[] = {
  { "rename", NULL, { "F2" } },
  { "new-folder", NULL, { "<Control><Shift>n" } },
  { "copy", NULL, { "<Control>c" } },
  { "cut", NULL, { "<Control>x" } },
  { "paste", NULL, { "<Control>v" } },
  { "trash", NULL, { "Delete", "KP_Delete" } },
  { "delete", NULL, { "<Shift>Delete", "<Shift>KP_Delete" } },
  { "select-all", NULL, { "<Control>a" } },
  { "show-hidden", NULL, { "<Control>h" } },
  { "bookmark", NULL, { "<Control>d" } },
  { "reload", NULL, { "F5", "<Control>r" } },
  { "back", NULL, { "<Alt>Left", "XF86Back", "BackSpace" } },
  { "forward", NULL, { "<Alt>Right", "XF86Forward" } },
  { "up", NULL, { "<Alt>Up" } },
  { "home", NULL, { "<Alt>Home" } },
  { "location", NULL, { "<Control>l" } },
  { "search", NULL, { "<Control>f" } },
  { "view-mode", "list", { "<Control>1" } },
  { "view-mode", "grid", { "<Control>2" } },
  { "zoom-in", NULL, { "<Control>plus", "<Control>equal", "<Control>KP_Add" } },
  { "zoom-out", NULL, { "<Control>minus", "<Control>KP_Subtract" } },
  { "zoom-reset", NULL, { "<Control>0", "<Control>KP_0" } },
  { "preview", NULL, { "F3" } },
  { "sidebar", NULL, { "F9" } },
  { "properties-toggle", NULL, { "<Alt>Return", "<Alt>KP_Enter" } },
  { "open-terminal", NULL, { "F4" } },
};

const char *
dory_frame_get_accel (const char *detailed_action)
{
  g_autofree char *name = NULL;
  g_autoptr (GVariant) target = NULL;

  if (!detailed_action
      || !g_action_parse_detailed_name (detailed_action, &name, &target, NULL)
      || !g_str_has_prefix (name, "frame."))
    return NULL;

  const char *action = name + strlen ("frame.");
  const char *target_str = target && g_variant_is_of_type (target, G_VARIANT_TYPE_STRING)
                           ? g_variant_get_string (target, NULL) : NULL;

  for (gsize i = 0; i < G_N_ELEMENTS (frame_accels); i++)
    if (strcmp (frame_accels[i].action, action) == 0
        && g_strcmp0 (frame_accels[i].target, target_str) == 0)
      return frame_accels[i].accels[0];
  return NULL;
}

static void
add_shortcuts (DoryFrame *self)
{
  GtkEventController *controller = gtk_shortcut_controller_new ();

  for (gsize i = 0; i < G_N_ELEMENTS (frame_accels); i++)
    {
      const FrameAccel *fa = &frame_accels[i];
      g_autofree char *name = g_strconcat ("frame.", fa->action, NULL);

      for (gsize j = 0; j < G_N_ELEMENTS (fa->accels) && fa->accels[j]; j++)
        {
          GtkShortcutTrigger *trigger = gtk_shortcut_trigger_parse_string (fa->accels[j]);
          if (!trigger)
            {
              g_warning ("Invalid accelerator %s", fa->accels[j]);
              continue;
            }
          GtkShortcut *shortcut = gtk_shortcut_new (trigger, gtk_named_action_new (name));
          if (fa->target)
            gtk_shortcut_set_arguments (shortcut, g_variant_new_string (fa->target));
          gtk_shortcut_controller_add_shortcut (GTK_SHORTCUT_CONTROLLER (controller), shortcut);
        }
    }
  gtk_widget_add_controller (GTK_WIDGET (self), controller);
}

/* ------------------------------------------------------------------ */
/* Helpers                                                              */
/* ------------------------------------------------------------------ */

static GtkWindow *
frame_window (DoryFrame *self)
{
  return dory_widget_get_window (GTK_WIDGET (self));
}

static void
set_enabled (DoryFrame *self, const char *name, gboolean enabled)
{
  GAction *action = g_action_map_lookup_action (G_ACTION_MAP (self->actions), name);

  if (action)
    g_simple_action_set_enabled (G_SIMPLE_ACTION (action), enabled);
}

static gboolean
in_trash (DoryFrame *self)
{
  return self->current && !self->current->dir && !self->searching;
}

/* The selected folder when exactly one folder is selected.  Transfer full. */
static GFile *
selected_single_dir (DoryFrame *self)
{
  GList *infos = dory_browser_get_selected_infos (self->browser);
  GFile *dir = NULL;

  if (infos && !infos->next && dory_info_is_dir (infos->data))
    {
      GFile *file = dory_info_get_file (infos->data);
      dir = file ? g_object_ref (file) : NULL;
    }
  g_list_free_full (infos, g_object_unref);
  return dir;
}

static void
select_created (DoryFrame *self, GList *created)
{
  GFile *target = dory_frame_get_location (self);
  GList *mine = NULL;

  if (!target)
    return;
  for (GList *l = created; l; l = l->next)
    {
      g_autoptr (GFile) parent = g_file_get_parent (l->data);
      if (parent && g_file_equal (parent, target))
        mine = g_list_prepend (mine, l->data);
    }
  mine = g_list_reverse (mine);
  if (mine)
    dory_browser_select_files (self->browser, mine);
  g_list_free (mine);
}

/* ------------------------------------------------------------------ */
/* Action state                                                         */
/* ------------------------------------------------------------------ */

static void
update_actions (DoryFrame *self)
{
  DoryBrowserKind kind = dory_browser_get_kind (self->browser);
  guint n = dory_browser_get_n_selected (self->browser);
  gboolean trash = kind == DORY_BROWSER_TRASH;
  gboolean dir_view = kind == DORY_BROWSER_DIRECTORY;
  GFile *location = dory_frame_get_location (self);
  g_autoptr (GFile) parent = location ? g_file_get_parent (location) : NULL;
  g_autoptr (GFile) single_dir = n == 1 ? selected_single_dir (self) : NULL;
  gboolean can_write = dir_view && self->dir_writable;

  set_enabled (self, "open", n > 0 && !trash);
  set_enabled (self, "open-with", n > 0 && !trash);
  set_enabled (self, "open-with-app", n > 0 && !trash);
  set_enabled (self, "custom-action", n > 0 && !trash);
  set_enabled (self, "rename", n == 1 && !trash);
  set_enabled (self, "new-folder", can_write);
  set_enabled (self, "copy", n > 0 && !trash);
  set_enabled (self, "cut", n > 0 && !trash);
  set_enabled (self, "paste", can_write && dory_clipboard_has_files (GTK_WIDGET (self)));
  set_enabled (self, "paste-into", single_dir != NULL && !trash
                                   && dory_clipboard_has_files (GTK_WIDGET (self)));
  set_enabled (self, "trash", n > 0 && !trash);
  set_enabled (self, "delete", n > 0);
  set_enabled (self, "restore", n > 0 && trash);
  set_enabled (self, "empty-trash", trash && !dory_trash_is_empty ());
  set_enabled (self, "bookmark", location != NULL || single_dir != NULL);
  set_enabled (self, "back", !g_queue_is_empty (&self->back));
  set_enabled (self, "forward", !g_queue_is_empty (&self->forward));
  set_enabled (self, "up", parent != NULL || self->searching);
  set_enabled (self, "reload", dir_view);
  set_enabled (self, "open-terminal", location != NULL || single_dir != NULL
                                      || dory_frame_get_target_dir (self) != NULL);
  set_enabled (self, "search", !trash);
}

static void
writable_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GFileInfo) info = g_file_query_info_finish (G_FILE (source), result, &error);

  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;

  DoryFrame *self = user_data;
  self->dir_writable = !info
                       || !g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE)
                       || g_file_info_get_attribute_boolean (info, G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE);
  update_actions (self);
}

static void
query_writable (DoryFrame *self)
{
  GFile *dir = dory_frame_get_location (self);

  g_cancellable_cancel (self->writable_cancel);
  g_clear_object (&self->writable_cancel);
  self->dir_writable = TRUE;
  if (!dir)
    return;
  self->writable_cancel = g_cancellable_new ();
  g_file_query_info_async (dir, G_FILE_ATTRIBUTE_ACCESS_CAN_WRITE, G_FILE_QUERY_INFO_NONE,
                           G_PRIORITY_DEFAULT, self->writable_cancel, writable_ready, self);
}

/* ------------------------------------------------------------------ */
/* Preview                                                              */
/* ------------------------------------------------------------------ */

static gboolean
preview_visible (DoryFrame *self)
{
  return gtk_widget_get_visible (GTK_WIDGET (self->preview));
}

static gboolean
preview_idle_cb (gpointer user_data)
{
  DoryFrame *self = user_data;

  self->preview_idle = 0;
  if (!preview_visible (self))
    return G_SOURCE_REMOVE;

  GList *files = dory_browser_get_selection (self->browser);
  dory_preview_set_files (self->preview, files, dory_frame_get_location (self));
  dory_file_list_free (files);
  return G_SOURCE_REMOVE;
}

static void
schedule_preview (DoryFrame *self)
{
  if (!self->preview_idle)
    self->preview_idle = g_timeout_add (80, preview_idle_cb, self);
}

static void
apply_preview_width (DoryFrame *self)
{
  int max = 0;

  g_object_get (self->inner_paned, "max-position", &max, NULL);
  if (max <= 0)
    return;
  int width = CLAMP (dory_settings_get_int (DORY_SETTING_PREVIEW_WIDTH), 220, MAX (220, max / 2));
  gtk_paned_set_position (GTK_PANED (self->inner_paned), MAX (0, max - width));
  self->preview_width_ready = TRUE;
}

static void
on_inner_max_position (GObject *paned, GParamSpec *pspec, gpointer user_data)
{
  DoryFrame *self = user_data;

  if (!self->preview_width_ready && preview_visible (self))
    apply_preview_width (self);
}

static void
on_inner_position (GObject *paned, GParamSpec *pspec, gpointer user_data)
{
  DoryFrame *self = user_data;
  int max = 0;

  if (!self->preview_width_ready || !preview_visible (self))
    return;
  g_object_get (self->inner_paned, "max-position", &max, NULL);
  int width = max - gtk_paned_get_position (GTK_PANED (self->inner_paned));
  if (width >= 100)
    dory_settings_set_int (DORY_SETTING_PREVIEW_WIDTH, width);
}

static void
on_outer_position (GObject *paned, GParamSpec *pspec, gpointer user_data)
{
  int pos = gtk_paned_get_position (GTK_PANED (paned));

  if (pos >= 80)
    dory_settings_set_int (DORY_SETTING_SIDEBAR_WIDTH, pos);
}

static void
set_sidebar_visible (DoryFrame *self, gboolean visible)
{
  gtk_widget_set_visible (GTK_WIDGET (self->sidebar), visible);
  dory_settings_set_bool (DORY_SETTING_SIDEBAR_VISIBLE, visible);
  /* Hiding it moves the divider to 0 (not saved, see on_outer_position);
   * bring the remembered width back. */
  if (visible)
    gtk_paned_set_position (GTK_PANED (self->outer_paned),
                            CLAMP (dory_settings_get_int (DORY_SETTING_SIDEBAR_WIDTH), 80, 600));
}

static void
set_preview_visible (DoryFrame *self, gboolean visible)
{
  gtk_widget_set_visible (GTK_WIDGET (self->preview), visible);
  dory_settings_set_bool (DORY_SETTING_PREVIEW_VISIBLE, visible);
  if (visible)
    {
      self->preview_width_ready = FALSE;
      apply_preview_width (self);
      schedule_preview (self);
    }
  else
    dory_preview_set_files (self->preview, NULL, NULL);
}

/* ------------------------------------------------------------------ */
/* Navigation                                                           */
/* ------------------------------------------------------------------ */

static void stop_search_silently (DoryFrame *self);

/* Show @place without touching the history. */
static void
show_place (DoryFrame *self, Place *place, GFile *select)
{
  stop_search_silently (self);

  if (place->dir)
    {
      dory_browser_set_directory (self->browser, place->dir);
      dory_pathbar_set_location (self->pathbar, place->dir);
      dory_sidebar_set_location (self->sidebar, place->dir);
    }
  else
    {
      dory_browser_set_items (self->browser, dory_trash_get_model (), DORY_BROWSER_TRASH);
      dory_pathbar_set_label (self->pathbar, "Trash");
      dory_sidebar_set_trash_selected (self->sidebar);
    }

  if (select)
    {
      GList one = { .data = select };
      dory_browser_select_files (self->browser, &one);
    }

  query_writable (self);
  update_actions (self);
  schedule_preview (self);
  g_signal_emit (self, signals[SIG_LOCATION_CHANGED], 0);
}

static void
history_push (GQueue *queue, Place *place)
{
  g_queue_push_head (queue, place);
  while (g_queue_get_length (queue) > HISTORY_MAX)
    place_free (g_queue_pop_tail (queue));
}

static void
clear_queue (GQueue *queue)
{
  g_queue_clear_full (queue, place_free);
}

/* Go to @place (takes ownership), recording history. */
static void
navigate (DoryFrame *self, Place *place, GFile *select)
{
  if (self->current && place_equal (self->current, place))
    {
      place_free (place);
      if (self->searching)
        {
          /* Back to the folder being searched: no new history entry. */
          stop_search_silently (self);
          show_place (self, self->current, select);
          return;
        }
      if (select)
        {
          GList one = { .data = select };
          dory_browser_select_files (self->browser, &one);
        }
      return;
    }

  if (self->current)
    history_push (&self->back, self->current);
  self->current = place;
  clear_queue (&self->forward);
  show_place (self, place, select);
}

static void
on_location_type (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (DoryFrame) self = user_data;
  GFile *location = G_FILE (source);
  g_autoptr (GError) error = NULL;
  g_autoptr (GFileInfo) info = g_file_query_info_finish (location, result, &error);

  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;
  g_clear_object (&self->location_cancel);

  GFileType type = info ? g_file_info_get_file_type (info) : G_FILE_TYPE_UNKNOWN;
  if (type != G_FILE_TYPE_DIRECTORY && type != G_FILE_TYPE_UNKNOWN)
    {
      g_autoptr (GFile) parent = g_file_get_parent (location);
      if (parent)
        {
          navigate (self, place_new (parent), location);
          return;
        }
    }
  /* Folders, and anything unreadable: the listing reports the error. */
  navigate (self, place_new (location), NULL);
}

void
dory_frame_set_location (DoryFrame *self, GFile *location)
{
  g_return_if_fail (DORY_IS_FRAME (self));
  g_return_if_fail (G_IS_FILE (location));

  /* Asynchronous: a stat on a hung network mount must not freeze the UI. */
  if (self->location_cancel)
    g_cancellable_cancel (self->location_cancel);
  g_clear_object (&self->location_cancel);
  self->location_cancel = g_cancellable_new ();
  g_file_query_info_async (location, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE,
                           G_PRIORITY_DEFAULT, self->location_cancel,
                           on_location_type, g_object_ref (self));
}

void
dory_frame_set_folder (DoryFrame *self, GFile *dir)
{
  g_return_if_fail (DORY_IS_FRAME (self));
  g_return_if_fail (G_IS_FILE (dir));

  if (self->location_cancel)
    g_cancellable_cancel (self->location_cancel);
  g_clear_object (&self->location_cancel);
  navigate (self, place_new (dir), NULL);
}

/* Worker thread: the nearest ancestor of the task data that is still a
 * folder (the root at worst). */
static void
existing_ancestor_thread (GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable)
{
  g_autoptr (GFile) dir = g_file_get_parent (task_data);

  while (dir != NULL
         && g_file_query_file_type (dir, G_FILE_QUERY_INFO_NONE, cancellable) != G_FILE_TYPE_DIRECTORY
         && !g_cancellable_is_cancelled (cancellable))
    {
      GFile *parent = g_file_get_parent (dir);
      if (parent == NULL)
        break;      /* the root of a gone mount: keep it, the listing says why */
      g_object_unref (dir);
      dir = parent;
    }
  if (dir == NULL)
    dir = g_object_ref (task_data);
  g_task_return_pointer (task, g_steal_pointer (&dir), g_object_unref);
}

static void
on_existing_ancestor (GObject *source, GAsyncResult *result, gpointer user_data)
{
  DoryFrame *self = DORY_FRAME (source);
  GFile *gone = g_task_get_task_data (G_TASK (result));
  g_autoptr (GFile) dir = g_task_propagate_pointer (G_TASK (result), NULL);

  if (dir == NULL)
    return;     /* cancelled: the user went somewhere else first */
  g_clear_object (&self->location_cancel);
  /* Only if still showing the gone folder (not after Back, say). */
  if (!self->searching && self->current && g_file_equal (self->current->dir, gone))
    navigate (self, place_new (dir), NULL);
}

/* The folder on show was deleted or unmounted: go up to one that exists. */
static void
on_browser_location_gone (DoryBrowser *browser, gpointer user_data)
{
  DoryFrame *self = user_data;

  if (self->searching || !self->current)
    return;
  if (self->location_cancel)
    g_cancellable_cancel (self->location_cancel);
  g_clear_object (&self->location_cancel);
  self->location_cancel = g_cancellable_new ();

  g_autoptr (GTask) task = g_task_new (self, self->location_cancel, on_existing_ancestor, NULL);
  g_task_set_task_data (task, g_object_ref (self->current->dir), g_object_unref);
  g_task_set_return_on_cancel (task, TRUE);
  g_task_run_in_thread (task, existing_ancestor_thread);
}

GFile *
dory_frame_get_location (DoryFrame *self)
{
  g_return_val_if_fail (DORY_IS_FRAME (self), NULL);

  if (self->searching || !self->current)
    return NULL;
  return self->current->dir;
}

GFile *
dory_frame_get_target_dir (DoryFrame *self)
{
  g_return_val_if_fail (DORY_IS_FRAME (self), NULL);

  if (self->searching)
    return dory_search_bar_get_root (self->search_bar);
  return self->current ? self->current->dir : NULL;
}

void
dory_frame_show_trash (DoryFrame *self)
{
  g_return_if_fail (DORY_IS_FRAME (self));
  navigate (self, place_new (NULL), NULL);
}

static void
go_back (DoryFrame *self)
{
  Place *place = g_queue_pop_head (&self->back);

  if (!place)
    return;
  if (self->current)
    history_push (&self->forward, self->current);
  self->current = place;
  show_place (self, place, NULL);
}

static void
go_forward (DoryFrame *self)
{
  Place *place = g_queue_pop_head (&self->forward);

  if (!place)
    return;
  if (self->current)
    history_push (&self->back, self->current);
  self->current = place;
  show_place (self, place, NULL);
}

static void
go_up (DoryFrame *self)
{
  if (self->searching)
    {
      /* Leaving the results goes back to the searched folder. */
      dory_search_bar_stop (self->search_bar);
      return;
    }

  GFile *location = dory_frame_get_location (self);
  g_autoptr (GFile) parent = location ? g_file_get_parent (location) : NULL;

  if (parent)
    navigate (self, place_new (parent), location);
}

/* ------------------------------------------------------------------ */
/* Search                                                               */
/* ------------------------------------------------------------------ */

static void
on_search_results (DorySearchBar *bar, GListModel *results, gpointer user_data)
{
  DoryFrame *self = user_data;
  GFile *root = dory_search_bar_get_root (bar);
  g_autofree char *root_name = root ? dory_file_get_display_path (root) : g_strdup ("");
  g_autofree char *label = g_strdup_printf ("Search in %s", root_name);

  self->searching = TRUE;
  dory_browser_set_items (self->browser, results, DORY_BROWSER_SEARCH);
  dory_pathbar_set_label (self->pathbar, label);
  query_writable (self);
  update_actions (self);
  schedule_preview (self);
  g_signal_emit (self, signals[SIG_LOCATION_CHANGED], 0);
}

static void
on_search_stopped (DorySearchBar *bar, gpointer user_data)
{
  DoryFrame *self = user_data;
  gboolean was_searching = self->searching;

  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (self->search_button), FALSE);
  if (self->stopping_search)
    return;

  self->searching = FALSE;
  if (was_searching && self->current)
    show_place (self, self->current, NULL);
  dory_browser_focus_view (self->browser);
}

static void
stop_search_silently (DoryFrame *self)
{
  self->searching = FALSE;
  if (!dory_search_bar_is_active (self->search_bar))
    return;
  self->stopping_search = TRUE;
  dory_search_bar_stop (self->search_bar);
  self->stopping_search = FALSE;
}

static void
on_search_toggled (GtkToggleButton *button, gpointer user_data)
{
  DoryFrame *self = user_data;
  gboolean active = gtk_toggle_button_get_active (button);

  if (active && !dory_search_bar_is_active (self->search_bar))
    {
      GFile *root = dory_frame_get_target_dir (self);
      if (!root)
        {
          gtk_toggle_button_set_active (button, FALSE);
          return;
        }
      dory_search_bar_start (self->search_bar, root, dory_browser_get_show_hidden (self->browser));
    }
  else if (!active && dory_search_bar_is_active (self->search_bar))
    dory_search_bar_stop (self->search_bar);
}

/* ------------------------------------------------------------------ */
/* Messages                                                             */
/* ------------------------------------------------------------------ */

static void
hide_message (DoryFrame *self)
{
  g_clear_handle_id (&self->message_timeout, g_source_remove);
  gtk_revealer_set_reveal_child (GTK_REVEALER (self->message_revealer), FALSE);
}

static gboolean
message_timeout_cb (gpointer user_data)
{
  DoryFrame *self = user_data;

  self->message_timeout = 0;
  hide_message (self);
  return G_SOURCE_REMOVE;
}

void
dory_frame_show_message (DoryFrame *self, const char *message)
{
  g_return_if_fail (DORY_IS_FRAME (self));

  gtk_label_set_text (GTK_LABEL (self->message_label), message ? message : "");
  gtk_revealer_set_reveal_child (GTK_REVEALER (self->message_revealer), TRUE);
  g_clear_handle_id (&self->message_timeout, g_source_remove);
  self->message_timeout = g_timeout_add_seconds (8, message_timeout_cb, self);
}

/* ------------------------------------------------------------------ */
/* Opening files                                                        */
/* ------------------------------------------------------------------ */

static void
activate_info (DoryFrame *self, GFileInfo *info)
{
  GFile *file = dory_info_get_file (info);

  if (!file || in_trash (self))
    return;

  if (dory_info_is_dir (info))
    {
      navigate (self, place_new (file), NULL);
      return;
    }

  g_signal_emit (self, signals[SIG_FILE_ACTIVATED], 0, file);
  if (self->mode == DORY_FRAME_MANAGER)
    {
      GList one = { .data = file };
      dory_open_files (frame_window (self), &one);
    }
}

static void
on_browser_file_activated (DoryBrowser *browser, GFileInfo *info, gpointer user_data)
{
  activate_info (DORY_FRAME (user_data), info);
}

static void
action_open (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  GList *infos = dory_browser_get_selected_infos (self->browser);
  GList *dirs = NULL, *files = NULL;

  if (!infos || in_trash (self))
    goto out;

  /* A single item behaves like a double click. */
  if (!infos->next)
    {
      activate_info (self, infos->data);
      goto out;
    }

  for (GList *l = infos; l; l = l->next)
    {
      GFile *file = dory_info_get_file (l->data);
      if (!file)
        continue;
      if (dory_info_is_dir (l->data))
        dirs = g_list_prepend (dirs, g_object_ref (file));
      else
        files = g_list_prepend (files, g_object_ref (file));
    }
  dirs = g_list_reverse (dirs);
  files = g_list_reverse (files);

  if (self->mode == DORY_FRAME_PICKER)
    {
      /* The picker accepts files; several folders cannot be entered.  One
       * emission is enough: the picker reads the whole selection and may
       * destroy this frame's window while handling it. */
      if (files)
        g_signal_emit (self, signals[SIG_FILE_ACTIVATED], 0, files->data);
      goto out;
    }

  if (files)
    dory_open_files (frame_window (self), files);
  if (dirs)
    {
      /* Several folders open in new windows (the app handles "open"). */
      GApplication *app = g_application_get_default ();
      guint n = g_list_length (dirs);
      g_autofree GFile **array = g_new0 (GFile *, n);
      guint i = 0;
      for (GList *l = dirs; l; l = l->next)
        array[i++] = l->data;
      if (app)
        g_application_open (app, array, (int) n, "");
    }

out:
  dory_file_list_free (dirs);
  dory_file_list_free (files);
  g_list_free_full (infos, g_object_unref);
}

static void
action_open_with (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  GList *files = dory_browser_get_selection (self->browser);

  if (files)
    dory_open_with_dialog (frame_window (self), files);
  dory_file_list_free (files);
}

static void
action_open_with_app (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  GList *files = dory_browser_get_selection (self->browser);

  if (files)
    dory_open_with_app (frame_window (self), files, g_variant_get_string (param, NULL));
  dory_file_list_free (files);
}

static void
action_custom_action (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  GList *files = dory_browser_get_selection (self->browser);

  if (files)
    dory_custom_action_run (frame_window (self), g_variant_get_string (param, NULL), files);
  dory_file_list_free (files);
}

static void
action_open_terminal (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  g_autoptr (GFile) dir = selected_single_dir (self);
  g_auto (GStrv) terminal = dory_find_terminal ();
  g_autoptr (GError) error = NULL;

  if (!dir)
    {
      GFile *target = dory_frame_get_target_dir (self);
      dir = target ? g_object_ref (target) : NULL;
    }
  if (!dir)
    return;

  g_autofree char *path = g_file_get_path (dir);
  if (!path)
    return;
  if (!terminal)
    {
      dory_frame_show_message (self, "No terminal found. Set $TERMINAL.");
      return;
    }

  g_autoptr (GSubprocessLauncher) launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_NONE);
  g_subprocess_launcher_set_cwd (launcher, path);
  g_subprocess_launcher_unsetenv (launcher, "DESKTOP_STARTUP_ID");
  g_autoptr (GSubprocess) proc = g_subprocess_launcher_spawnv (launcher, (const char * const *) terminal,
                                                                &error);
  if (!proc)
    dory_show_error (frame_window (self), "Could not open a terminal", error);
}

/* ------------------------------------------------------------------ */
/* File actions                                                         */
/* ------------------------------------------------------------------ */

static void
renamed_cb (GFile *file, gpointer user_data)
{
  DoryFrame *self = user_data;

  if (file)
    {
      GList one = { .data = file };
      select_created (self, &one);
    }
  g_object_unref (self);
}

static void
action_rename (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  GList *files = dory_browser_get_selection (self->browser);

  if (files && !files->next)
    dory_rename_dialog (frame_window (self), files->data, renamed_cb, g_object_ref (self));
  dory_file_list_free (files);
}

static void
action_new_folder (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  GFile *dir = dory_frame_get_location (self);

  if (dir)
    dory_new_folder_dialog (frame_window (self), dir, renamed_cb, g_object_ref (self));
}

static void
action_copy (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  GList *files = dory_browser_get_selection (self->browser);

  if (files)
    dory_clipboard_copy (GTK_WIDGET (self), files);
  dory_file_list_free (files);
}

static void
action_cut (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  GList *files = dory_browser_get_selection (self->browser);

  if (files)
    dory_clipboard_cut (GTK_WIDGET (self), files);
  dory_file_list_free (files);
}

static void
paste_done (GList *created, gpointer user_data)
{
  DoryFrame *self = user_data;

  select_created (self, created);
  g_object_unref (self);
}

static void
action_paste (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  GFile *dir = dory_frame_get_location (self);

  if (dir)
    dory_clipboard_paste (GTK_WIDGET (self), dir, paste_done, g_object_ref (self));
}

static void
action_paste_into (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  g_autoptr (GFile) dir = selected_single_dir (self);

  if (dir)
    dory_clipboard_paste (GTK_WIDGET (self), dir, paste_done, g_object_ref (self));
}

static void
fileops_done (GList *created, gboolean success, gpointer user_data)
{
  DoryFrame *self = user_data;

  update_actions (self);
  g_object_unref (self);
}

static void
action_trash (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  GList *files = dory_browser_get_selection (self->browser);

  if (files && !in_trash (self))
    dory_fileops_trash (frame_window (self), files, fileops_done, g_object_ref (self));
  dory_file_list_free (files);
}

/* Trash view operations ------------------------------------------- */

/* The trash finish functions are called through a wrapper so one callback
 * serves restore, delete and empty. */
typedef gboolean (*TrashFinish) (GAsyncResult *, GError **);

typedef struct
{
  DoryFrame *frame;
  TrashFinish finish;
  const char *error_text;
} TrashOp;

static void
trash_op_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
  TrashOp *op = user_data;
  g_autoptr (GError) error = NULL;

  if (!op->finish (result, &error) && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    dory_show_error (frame_window (op->frame), op->error_text, error);
  update_actions (op->frame);
  g_object_unref (op->frame);
  g_free (op);
}

static TrashOp *
trash_op_new (DoryFrame *self, TrashFinish finish, const char *error_text)
{
  TrashOp *op = g_new0 (TrashOp, 1);

  op->frame = g_object_ref (self);
  op->finish = finish;
  op->error_text = error_text;
  return op;
}

typedef struct
{
  DoryFrame *frame;
  GList *infos;      /* GFileInfo full; NULL = empty the trash */
  GList *files;      /* GFile full, for permanent delete outside the trash */
} ConfirmData;

static void
confirm_data_free (ConfirmData *data)
{
  g_object_unref (data->frame);
  g_list_free_full (data->infos, g_object_unref);
  dory_file_list_free (data->files);
  g_free (data);
}

static void
trash_confirm_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
  ConfirmData *data = user_data;
  g_autoptr (GError) error = NULL;
  int button = gtk_alert_dialog_choose_finish (GTK_ALERT_DIALOG (source), result, &error);

  if (button == 1)
    {
      DoryFrame *self = data->frame;
      if (data->infos)
        dory_trash_delete_async (data->infos, NULL, trash_op_ready,
                                 trash_op_new (self, dory_trash_delete_finish,
                                               "Could not delete from the trash"));
      else
        dory_trash_empty_async (NULL, trash_op_ready,
                                trash_op_new (self, dory_trash_empty_finish,
                                              "Could not empty the trash"));
    }
  confirm_data_free (data);
}

static void
confirm_trash_delete (DoryFrame *self, GList *infos)
{
  guint n = g_list_length (infos);
  g_autofree char *message = NULL;
  ConfirmData *data = g_new0 (ConfirmData, 1);

  if (!infos)
    message = g_strdup ("Empty the trash?");
  else if (n == 1)
    message = g_strdup_printf ("Permanently delete “%s”?",
                               g_file_info_get_display_name (infos->data));
  else
    message = g_strdup_printf ("Permanently delete %u items?", n);

  g_autoptr (GtkAlertDialog) dialog = gtk_alert_dialog_new ("%s", message);
  gtk_alert_dialog_set_detail (dialog, "This cannot be undone.");
  const char *buttons[] = { "Cancel", infos ? "Delete" : "Empty Trash", NULL };
  gtk_alert_dialog_set_buttons (dialog, buttons);
  gtk_alert_dialog_set_cancel_button (dialog, 0);
  gtk_alert_dialog_set_default_button (dialog, 0);

  data->frame = g_object_ref (self);
  data->infos = g_list_copy_deep (infos, (GCopyFunc) (void (*) (void)) g_object_ref, NULL);
  gtk_alert_dialog_choose (dialog, frame_window (self), NULL, trash_confirm_ready, data);
}

static void
action_delete (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;

  if (in_trash (self))
    {
      GList *infos = dory_browser_get_selected_infos (self->browser);
      if (infos)
        confirm_trash_delete (self, infos);
      g_list_free_full (infos, g_object_unref);
      return;
    }

  GList *files = dory_browser_get_selection (self->browser);
  if (files)
    dory_fileops_delete (frame_window (self), files, fileops_done, g_object_ref (self));
  dory_file_list_free (files);
}

static void
action_restore (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  GList *infos = dory_browser_get_selected_infos (self->browser);

  if (infos && in_trash (self))
    dory_trash_restore_async (infos, NULL, trash_op_ready,
                              trash_op_new (self, dory_trash_restore_finish,
                                            "Could not restore from the trash"));
  g_list_free_full (infos, g_object_unref);
}

static void
action_empty_trash (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;

  if (!dory_trash_is_empty ())
    confirm_trash_delete (self, NULL);
}

static void
action_select_all (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  dory_browser_select_all (DORY_FRAME (user_data)->browser);
}

static void
action_bookmark (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  g_autoptr (GFile) dir = selected_single_dir (self);
  g_autoptr (GError) error = NULL;

  if (!dir)
    {
      GFile *location = dory_frame_get_location (self);
      dir = location ? g_object_ref (location) : NULL;
    }
  if (!dir)
    return;

  g_autofree char *name = g_file_get_basename (dir);
  g_autofree char *message = NULL;
  gboolean ok;

  if (dory_bookmarks_contains (dir))
    {
      ok = dory_bookmarks_remove (dir, &error);
      message = g_strdup_printf ("Removed “%s” from bookmarks", name);
    }
  else
    {
      ok = dory_bookmarks_add (dir, &error);
      message = g_strdup_printf ("Bookmarked “%s”", name);
    }
  if (ok)
    dory_frame_show_message (self, message);
  else
    dory_show_error (frame_window (self), "Could not change the bookmarks", error);
}

/* ------------------------------------------------------------------ */
/* View actions                                                         */
/* ------------------------------------------------------------------ */

static void
action_show_hidden (GSimpleAction *action, GVariant *value, gpointer user_data)
{
  DoryFrame *self = user_data;
  gboolean show = g_variant_get_boolean (value);

  g_simple_action_set_state (action, value);
  dory_browser_set_show_hidden (self->browser, show);
}

static const struct
{
  const char *action;
  DoryBadge badge;
} badge_actions[] = {
  { "git-status",   DORY_BADGE_GIT_STATUS },
  { "git-repos",    DORY_BADGE_GIT_REPOS },
  { "mount-points", DORY_BADGE_MOUNTS },
};

static void
action_show_badge (GSimpleAction *action, GVariant *value, gpointer user_data)
{
  DoryFrame *self = user_data;
  const char *name = g_action_get_name (G_ACTION (action));

  g_simple_action_set_state (action, value);
  for (gsize i = 0; i < G_N_ELEMENTS (badge_actions); i++)
    if (strcmp (name, badge_actions[i].action) == 0)
      dory_browser_set_show_badge (self->browser, badge_actions[i].badge,
                                   g_variant_get_boolean (value));
}

static void
action_view_mode (GSimpleAction *action, GVariant *value, gpointer user_data)
{
  DoryFrame *self = user_data;
  const char *mode = g_variant_get_string (value, NULL);

  if (strcmp (mode, "list") != 0 && strcmp (mode, "grid") != 0)
    return;
  g_simple_action_set_state (action, value);
  dory_browser_set_view_mode (self->browser,
                              strcmp (mode, "grid") == 0 ? DORY_VIEW_GRID : DORY_VIEW_LIST);
}

static void
action_sort_by (GSimpleAction *action, GVariant *value, gpointer user_data)
{
  DoryFrame *self = user_data;

  dory_browser_set_sort (self->browser, g_variant_get_string (value, NULL),
                         dory_browser_get_sort_descending (self->browser));
}

static void
action_sort_descending (GSimpleAction *action, GVariant *value, gpointer user_data)
{
  DoryFrame *self = user_data;

  dory_browser_set_sort (self->browser, dory_browser_get_sort_column (self->browser),
                         g_variant_get_boolean (value));
}

static void
on_browser_sort_changed (GObject *browser, GParamSpec *pspec, gpointer user_data)
{
  DoryFrame *self = user_data;
  GAction *by = g_action_map_lookup_action (G_ACTION_MAP (self->actions), "sort-by");
  GAction *desc = g_action_map_lookup_action (G_ACTION_MAP (self->actions), "sort-descending");

  g_simple_action_set_state (G_SIMPLE_ACTION (by),
                             g_variant_new_string (dory_browser_get_sort_column (self->browser)));
  g_simple_action_set_state (G_SIMPLE_ACTION (desc),
                             g_variant_new_boolean (dory_browser_get_sort_descending (self->browser)));
}

static void
action_preview (GSimpleAction *action, GVariant *value, gpointer user_data)
{
  DoryFrame *self = user_data;

  g_simple_action_set_state (action, value);
  set_preview_visible (self, g_variant_get_boolean (value));
}

static void
action_sidebar (GSimpleAction *action, GVariant *value, gpointer user_data)
{
  g_simple_action_set_state (action, value);
  set_sidebar_visible (DORY_FRAME (user_data), g_variant_get_boolean (value));
}

static void
action_properties_toggle (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  GAction *preview = g_action_map_lookup_action (G_ACTION_MAP (self->actions), "preview");
  g_autoptr (GVariant) state = g_action_get_state (preview);

  g_action_change_state (preview, g_variant_new_boolean (!g_variant_get_boolean (state)));
}

static void
action_zoom_in (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  dory_browser_zoom_in (DORY_FRAME (user_data)->browser);
}

static void
action_zoom_out (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  dory_browser_zoom_out (DORY_FRAME (user_data)->browser);
}

static void
action_zoom_reset (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  dory_browser_zoom_reset (DORY_FRAME (user_data)->browser);
}

static void
action_reload (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;

  dory_browser_reload (self->browser);
  query_writable (self);
}

static void
action_back (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  go_back (DORY_FRAME (user_data));
}

static void
action_forward (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  go_forward (DORY_FRAME (user_data));
}

static void
action_up (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  go_up (DORY_FRAME (user_data));
}

static void
action_home (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  g_autoptr (GFile) home = g_file_new_for_path (g_get_home_dir ());

  navigate (self, place_new (home), NULL);
}

static void
action_location (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;

  dory_pathbar_start_editing (self->pathbar, NULL);
}

static void
action_search (GSimpleAction *action, GVariant *param, gpointer user_data)
{
  DoryFrame *self = user_data;
  GFile *root = dory_frame_get_target_dir (self);

  if (!root)
    return;
  /* Restarting focuses the entry again when the bar is already open. */
  dory_search_bar_start (self->search_bar, root, dory_browser_get_show_hidden (self->browser));
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (self->search_button), TRUE);
}

static const GActionEntry action_entries[] = {
  { .name = "open", .activate = action_open },
  { .name = "open-with", .activate = action_open_with },
  { .name = "open-with-app", .activate = action_open_with_app, .parameter_type = "s" },
  { .name = "custom-action", .activate = action_custom_action, .parameter_type = "s" },
  { .name = "rename", .activate = action_rename },
  { .name = "new-folder", .activate = action_new_folder },
  { .name = "copy", .activate = action_copy },
  { .name = "cut", .activate = action_cut },
  { .name = "paste", .activate = action_paste },
  { .name = "paste-into", .activate = action_paste_into },
  { .name = "trash", .activate = action_trash },
  { .name = "delete", .activate = action_delete },
  { .name = "restore", .activate = action_restore },
  { .name = "empty-trash", .activate = action_empty_trash },
  { .name = "select-all", .activate = action_select_all },
  { .name = "properties-toggle", .activate = action_properties_toggle },
  { .name = "show-hidden", .state = "false", .change_state = action_show_hidden },
  { .name = "git-status", .state = "false", .change_state = action_show_badge },
  { .name = "git-repos", .state = "false", .change_state = action_show_badge },
  { .name = "mount-points", .state = "false", .change_state = action_show_badge },
  { .name = "bookmark", .activate = action_bookmark },
  { .name = "reload", .activate = action_reload },
  { .name = "back", .activate = action_back },
  { .name = "forward", .activate = action_forward },
  { .name = "up", .activate = action_up },
  { .name = "home", .activate = action_home },
  { .name = "location", .activate = action_location },
  { .name = "search", .activate = action_search },
  { .name = "view-mode", .parameter_type = "s", .state = "'list'", .change_state = action_view_mode },
  { .name = "sort-by", .parameter_type = "s", .state = "'name'", .change_state = action_sort_by },
  { .name = "sort-descending", .state = "false", .change_state = action_sort_descending },
  { .name = "zoom-in", .activate = action_zoom_in },
  { .name = "zoom-out", .activate = action_zoom_out },
  { .name = "zoom-reset", .activate = action_zoom_reset },
  { .name = "preview", .state = "false", .change_state = action_preview },
  { .name = "sidebar", .state = "true", .change_state = action_sidebar },
  { .name = "open-terminal", .activate = action_open_terminal },
};

/* ------------------------------------------------------------------ */
/* Right-click menu                                                     */
/* ------------------------------------------------------------------ */

static void
on_popover_closed (GtkPopover *popover, gpointer user_data)
{
  DoryFrame *self = user_data;

  /* Unparent after the menu item's action ran. */
  if (self->popover == GTK_WIDGET (popover))
    self->popover = NULL;
  g_idle_add_once ((GSourceOnceFunc) (void (*) (void)) gtk_widget_unparent, popover);
}

static void
on_browser_popup (DoryBrowser *browser, double x, double y, gpointer user_data)
{
  DoryFrame *self = user_data;
  GList *infos = dory_browser_get_selected_infos (browser);
  GList *files = dory_browser_get_selection (browser);

  update_actions (self);
  g_autoptr (GMenuModel) model = dory_context_menu_build (dory_browser_get_kind (browser), files, infos,
                                                          self->current ? self->current->dir : NULL,
                                                          self->mode == DORY_FRAME_PICKER);
  g_list_free_full (infos, g_object_unref);
  dory_file_list_free (files);
  if (!model)
    return;

  if (self->popover)
    {
      gtk_popover_popdown (GTK_POPOVER (self->popover));
      self->popover = NULL;
    }

  GtkWidget *popover = gtk_popover_menu_new_from_model (model);
  self->popover = popover;
  gtk_widget_set_parent (popover, GTK_WIDGET (browser));
  gtk_popover_set_has_arrow (GTK_POPOVER (popover), FALSE);
  gtk_popover_set_position (GTK_POPOVER (popover), GTK_POS_BOTTOM);
  gtk_widget_set_halign (popover, GTK_ALIGN_START);
  gtk_popover_set_pointing_to (GTK_POPOVER (popover),
                               &(GdkRectangle) { .x = (int) x, .y = (int) y, .width = 1, .height = 1 });
  g_signal_connect (popover, "closed", G_CALLBACK (on_popover_closed), self);
  gtk_popover_popup (GTK_POPOVER (popover));
}

/* ------------------------------------------------------------------ */
/* Signal handlers                                                      */
/* ------------------------------------------------------------------ */

static void
on_browser_selection_changed (DoryBrowser *browser, gpointer user_data)
{
  DoryFrame *self = user_data;

  update_actions (self);
  schedule_preview (self);
  g_signal_emit (self, signals[SIG_SELECTION_CHANGED], 0);
}

static void
on_browser_items_changed (DoryBrowser *browser, gpointer user_data)
{
  DoryFrame *self = user_data;

  if (in_trash (self))
    update_actions (self);
}

static void
on_open_location (GObject *source, GFile *location, gpointer user_data)
{
  DoryFrame *self = user_data;

  dory_frame_set_location (self, location);
  dory_browser_focus_view (self->browser);
}

static void
on_open_trash (DorySidebar *sidebar, gpointer user_data)
{
  dory_frame_show_trash (DORY_FRAME (user_data));
}

static void
on_clipboard_changed (GdkClipboard *clipboard, gpointer user_data)
{
  update_actions (DORY_FRAME (user_data));
}

/* Mouse back/forward buttons. */
static void
on_extra_button (GtkGestureClick *gesture, int n_press, double x, double y, gpointer user_data)
{
  DoryFrame *self = user_data;
  guint button = gtk_gesture_single_get_current_button (GTK_GESTURE_SINGLE (gesture));

  if (button == 8)
    go_back (self);
  else if (button == 9)
    go_forward (self);
  else
    return;
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

/* Ctrl+scroll zooms. */
static gboolean
on_scroll (GtkEventControllerScroll *controller, double dx, double dy, gpointer user_data)
{
  DoryFrame *self = user_data;
  GdkModifierType state = gtk_event_controller_get_current_event_state (GTK_EVENT_CONTROLLER (controller));

  if (!(state & GDK_CONTROL_MASK) || dy == 0)
    return GDK_EVENT_PROPAGATE;
  if (dy < 0)
    dory_browser_zoom_in (self->browser);
  else
    dory_browser_zoom_out (self->browser);
  return GDK_EVENT_STOP;
}

/* "/" and "~" typed in the view open the location entry. */
static gboolean
on_key_pressed (GtkEventControllerKey *controller, guint keyval, guint keycode,
                GdkModifierType state, gpointer user_data)
{
  DoryFrame *self = user_data;
  GdkModifierType mods = state & gtk_accelerator_get_default_mod_mask ();

  if (mods & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK))
    return GDK_EVENT_PROPAGATE;

  gunichar c = gdk_keyval_to_unicode (keyval);
  if (c == '/')
    dory_pathbar_start_editing (self->pathbar, "/");
  else if (c == '~')
    dory_pathbar_start_editing (self->pathbar, "~/");
  else
    return GDK_EVENT_PROPAGATE;
  return GDK_EVENT_STOP;
}

/* ------------------------------------------------------------------ */
/* Construction                                                         */
/* ------------------------------------------------------------------ */

static GtkWidget *
action_button (const char *icon, const char *action, const char *tooltip)
{
  GtkWidget *button = gtk_button_new_from_icon_name (icon);

  gtk_actionable_set_action_name (GTK_ACTIONABLE (button), action);
  gtk_widget_set_tooltip_text (button, tooltip);
  gtk_widget_set_focus_on_click (button, FALSE);
  gtk_widget_add_css_class (button, "flat");
  return button;
}

static GtkWidget *
view_toggle (const char *icon, const char *mode, const char *tooltip)
{
  GtkWidget *button = gtk_toggle_button_new ();

  gtk_button_set_icon_name (GTK_BUTTON (button), icon);
  gtk_actionable_set_detailed_action_name (GTK_ACTIONABLE (button), mode);
  gtk_widget_set_tooltip_text (button, tooltip);
  gtk_widget_set_focus_on_click (button, FALSE);
  return button;
}

static void
menu_append (GMenu *menu, const char *label, const char *detailed_action)
{
  g_autoptr (GMenuItem) item = g_menu_item_new (label, detailed_action);
  const char *accel = dory_frame_get_accel (detailed_action);

  if (accel)
    g_menu_item_set_attribute (item, "accel", "s", accel);
  g_menu_append_item (menu, item);
}

static GMenuModel *
build_main_menu (DoryFrame *self)
{
  GMenu *menu = g_menu_new ();
  g_autoptr (GMenu) s1 = g_menu_new ();
  g_autoptr (GMenu) s2 = g_menu_new ();
  g_autoptr (GMenu) zoom = g_menu_new ();
  g_autoptr (GMenu) sort = g_menu_new ();
  g_autoptr (GMenu) sort_cols = g_menu_new ();
  g_autoptr (GMenu) sort_order = g_menu_new ();
  g_autoptr (GMenu) s3 = g_menu_new ();
  g_autoptr (GMenu) badges = g_menu_new ();

  if (self->mode == DORY_FRAME_MANAGER)
    {
      g_autoptr (GMenuItem) item = g_menu_item_new ("New Window", "app.new-window");
      g_menu_item_set_attribute (item, "accel", "s", "<Control>n");
      g_menu_append_item (s1, item);
    }
  menu_append (s1, "New Folder", "frame.new-folder");
  menu_append (s1, "Open Terminal Here", "frame.open-terminal");
  g_menu_append_section (menu, NULL, G_MENU_MODEL (s1));

  menu_append (s2, "Show Hidden Files", "frame.show-hidden");
  menu_append (s2, "Show Sidebar", "frame.sidebar");
  menu_append (s2, "Show Preview", "frame.preview");
  menu_append (badges, "Git Status", "frame.git-status");
  menu_append (badges, "Git Repositories", "frame.git-repos");
  menu_append (badges, "Mount Points", "frame.mount-points");
  g_menu_append_submenu (s2, "Badges", G_MENU_MODEL (badges));
  g_menu_append_section (menu, NULL, G_MENU_MODEL (s2));

  menu_append (sort_cols, "Name", "frame.sort-by::name");
  menu_append (sort_cols, "Size", "frame.sort-by::size");
  menu_append (sort_cols, "Type", "frame.sort-by::type");
  menu_append (sort_cols, "Modified", "frame.sort-by::modified");
  menu_append (sort_order, "Descending", "frame.sort-descending");
  g_menu_append_section (sort, NULL, G_MENU_MODEL (sort_cols));
  g_menu_append_section (sort, NULL, G_MENU_MODEL (sort_order));
  g_menu_append_submenu (menu, "Sort By", G_MENU_MODEL (sort));

  /* Zoom as one row of buttons. */
  g_autoptr (GMenuItem) zoom_out = g_menu_item_new ("Zoom Out", "frame.zoom-out");
  g_menu_item_set_attribute (zoom_out, "verb-icon", "s", "zoom-out-symbolic");
  g_menu_append_item (zoom, zoom_out);
  g_autoptr (GMenuItem) zoom_reset = g_menu_item_new ("Normal Size", "frame.zoom-reset");
  g_menu_item_set_attribute (zoom_reset, "verb-icon", "s", "zoom-original-symbolic");
  g_menu_append_item (zoom, zoom_reset);
  g_autoptr (GMenuItem) zoom_in = g_menu_item_new ("Zoom In", "frame.zoom-in");
  g_menu_item_set_attribute (zoom_in, "verb-icon", "s", "zoom-in-symbolic");
  g_menu_append_item (zoom, zoom_in);
  g_autoptr (GMenuItem) zoom_row = g_menu_item_new_section (NULL, G_MENU_MODEL (zoom));
  g_menu_item_set_attribute (zoom_row, "display-hint", "s", "horizontal-buttons");
  g_menu_append_item (menu, zoom_row);

  menu_append (s3, "Reload", "frame.reload");
  if (self->mode == DORY_FRAME_MANAGER)
    {
      g_autoptr (GMenuItem) quit = g_menu_item_new ("Quit", "app.quit");
      g_menu_item_set_attribute (quit, "accel", "s", "<Control>q");
      g_menu_append_item (s3, quit);
    }
  g_menu_append_section (menu, NULL, G_MENU_MODEL (s3));

  return G_MENU_MODEL (menu);
}

static GtkWidget *
build_toolbar (DoryFrame *self)
{
  GtkWidget *bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  GtkWidget *nav = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  GtkWidget *views = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);

  gtk_widget_add_css_class (bar, "toolbar");
  gtk_widget_add_css_class (bar, "dory-toolbar");

  gtk_box_append (GTK_BOX (nav), action_button ("go-previous-symbolic", "frame.back", "Back"));
  gtk_box_append (GTK_BOX (nav), action_button ("go-next-symbolic", "frame.forward", "Forward"));
  gtk_box_append (GTK_BOX (nav), action_button ("go-up-symbolic", "frame.up", "Parent Folder"));
  gtk_box_append (GTK_BOX (bar), nav);

  gtk_widget_set_hexpand (GTK_WIDGET (self->pathbar), TRUE);
  gtk_widget_set_valign (GTK_WIDGET (self->pathbar), GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (bar), GTK_WIDGET (self->pathbar));

  self->search_button = gtk_toggle_button_new ();
  gtk_button_set_icon_name (GTK_BUTTON (self->search_button), "edit-find-symbolic");
  gtk_widget_set_tooltip_text (self->search_button, "Search (Ctrl+F)");
  gtk_widget_set_focus_on_click (self->search_button, FALSE);
  gtk_widget_add_css_class (self->search_button, "flat");
  g_signal_connect (self->search_button, "toggled", G_CALLBACK (on_search_toggled), self);
  gtk_box_append (GTK_BOX (bar), self->search_button);

  gtk_widget_add_css_class (views, "linked");
  gtk_box_append (GTK_BOX (views), view_toggle ("view-list-symbolic", "frame.view-mode::list", "List View"));
  gtk_box_append (GTK_BOX (views), view_toggle ("view-grid-symbolic", "frame.view-mode::grid", "Grid View"));
  gtk_box_append (GTK_BOX (bar), views);

  g_autoptr (GMenuModel) menu = build_main_menu (self);
  GtkWidget *menu_button = gtk_menu_button_new ();
  gtk_menu_button_set_icon_name (GTK_MENU_BUTTON (menu_button), "open-menu-symbolic");
  gtk_menu_button_set_menu_model (GTK_MENU_BUTTON (menu_button), menu);
  gtk_widget_set_tooltip_text (menu_button, "Menu");
  gtk_widget_add_css_class (menu_button, "flat");
  gtk_box_append (GTK_BOX (bar), menu_button);

  gtk_widget_set_margin_start (bar, 4);
  gtk_widget_set_margin_end (bar, 4);
  gtk_widget_set_margin_top (bar, 4);
  gtk_widget_set_margin_bottom (bar, 4);
  return bar;
}

static GtkWidget *
build_message_bar (DoryFrame *self)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  GtkWidget *close = gtk_button_new_from_icon_name ("window-close-symbolic");

  gtk_widget_add_css_class (box, "dory-message");
  self->message_label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (self->message_label), 0.0f);
  gtk_label_set_wrap (GTK_LABEL (self->message_label), TRUE);
  gtk_widget_set_hexpand (self->message_label, TRUE);
  gtk_widget_add_css_class (close, "flat");
  gtk_widget_set_tooltip_text (close, "Close");
  g_signal_connect_swapped (close, "clicked", G_CALLBACK (hide_message), self);
  gtk_box_append (GTK_BOX (box), self->message_label);
  gtk_box_append (GTK_BOX (box), close);

  self->message_revealer = gtk_revealer_new ();
  gtk_revealer_set_child (GTK_REVEALER (self->message_revealer), box);
  return self->message_revealer;
}

static void
dory_frame_dispose (GObject *object)
{
  DoryFrame *self = DORY_FRAME (object);

  g_clear_handle_id (&self->message_timeout, g_source_remove);
  g_clear_handle_id (&self->preview_idle, g_source_remove);
  if (self->writable_cancel)
    g_cancellable_cancel (self->writable_cancel);
  g_clear_object (&self->writable_cancel);
  if (self->location_cancel)
    g_cancellable_cancel (self->location_cancel);
  g_clear_object (&self->location_cancel);
  if (self->clipboard_handler)
    {
      g_signal_handler_disconnect (self->clipboard, self->clipboard_handler);
      self->clipboard_handler = 0;
    }
  g_clear_object (&self->clipboard);

  if (self->popover)
    {
      g_signal_handlers_disconnect_by_data (self->popover, self);
      self->popover = NULL;
    }
  if (self->search_bar)
    g_signal_handlers_disconnect_by_data (self->search_bar, self);
  if (self->search_button)
    g_signal_handlers_disconnect_by_data (self->search_button, self);

  g_clear_pointer (&self->box, gtk_widget_unparent);
  self->browser = NULL;
  self->search_bar = NULL;
  self->search_button = NULL;

  place_free (self->current);
  self->current = NULL;
  clear_queue (&self->back);
  clear_queue (&self->forward);
  g_clear_object (&self->actions);

  G_OBJECT_CLASS (dory_frame_parent_class)->dispose (object);
}

static void
dory_frame_class_init (DoryFrameClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->dispose = dory_frame_dispose;

  gtk_widget_class_set_layout_manager_type (widget_class, GTK_TYPE_BIN_LAYOUT);
  gtk_widget_class_set_css_name (widget_class, "dory-frame");

  signals[SIG_LOCATION_CHANGED] =
    g_signal_new ("location-changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                  NULL, NULL, NULL, G_TYPE_NONE, 0);
  signals[SIG_SELECTION_CHANGED] =
    g_signal_new ("selection-changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                  NULL, NULL, NULL, G_TYPE_NONE, 0);
  signals[SIG_FILE_ACTIVATED] =
    g_signal_new ("file-activated", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                  NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_FILE);
}

static void
dory_frame_init (DoryFrame *self)
{
  GtkWidget *widget = GTK_WIDGET (self);

  dory_settings_init ();
  g_queue_init (&self->back);
  g_queue_init (&self->forward);
  self->dir_writable = TRUE;

  self->sidebar = dory_sidebar_new ();
  self->pathbar = dory_pathbar_new ();
  self->search_bar = dory_search_bar_new ();
  self->browser = dory_browser_new ();
  self->preview = dory_preview_new ();

  /* Actions first: the toolbar buttons bind to them. */
  self->actions = g_simple_action_group_new ();
  g_action_map_add_action_entries (G_ACTION_MAP (self->actions), action_entries,
                                   G_N_ELEMENTS (action_entries), self);
  gtk_widget_insert_action_group (widget, "frame", G_ACTION_GROUP (self->actions));

  GAction *a;
  a = g_action_map_lookup_action (G_ACTION_MAP (self->actions), "show-hidden");
  g_simple_action_set_state (G_SIMPLE_ACTION (a),
                             g_variant_new_boolean (dory_browser_get_show_hidden (self->browser)));
  for (gsize i = 0; i < G_N_ELEMENTS (badge_actions); i++)
    {
      a = g_action_map_lookup_action (G_ACTION_MAP (self->actions), badge_actions[i].action);
      g_simple_action_set_state (G_SIMPLE_ACTION (a),
                                 g_variant_new_boolean (dory_browser_get_show_badge (self->browser,
                                                                                     badge_actions[i].badge)));
    }
  a = g_action_map_lookup_action (G_ACTION_MAP (self->actions), "view-mode");
  g_simple_action_set_state (G_SIMPLE_ACTION (a),
                             g_variant_new_string (dory_browser_get_view_mode (self->browser) == DORY_VIEW_GRID
                                                   ? "grid" : "list"));
  gboolean preview_on = dory_settings_get_bool (DORY_SETTING_PREVIEW_VISIBLE);
  a = g_action_map_lookup_action (G_ACTION_MAP (self->actions), "preview");
  g_simple_action_set_state (G_SIMPLE_ACTION (a), g_variant_new_boolean (preview_on));
  gboolean sidebar_on = dory_settings_get_bool (DORY_SETTING_SIDEBAR_VISIBLE);
  a = g_action_map_lookup_action (G_ACTION_MAP (self->actions), "sidebar");
  g_simple_action_set_state (G_SIMPLE_ACTION (a), g_variant_new_boolean (sidebar_on));
  on_browser_sort_changed (G_OBJECT (self->browser), NULL, self);

  /* Layout */
  self->box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_parent (self->box, widget);
  gtk_box_append (GTK_BOX (self->box), build_toolbar (self));
  GtkWidget *sep = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_add_css_class (sep, "dory-toolbar-separator");
  gtk_box_append (GTK_BOX (self->box), sep);
  gtk_box_append (GTK_BOX (self->box), build_message_bar (self));

  GtkWidget *center = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_append (GTK_BOX (center), GTK_WIDGET (self->search_bar));
  gtk_box_append (GTK_BOX (center), GTK_WIDGET (self->browser));

  self->inner_paned = gtk_paned_new (GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_add_css_class (self->inner_paned, "dory-preview-paned");
  gtk_paned_set_start_child (GTK_PANED (self->inner_paned), center);
  gtk_paned_set_end_child (GTK_PANED (self->inner_paned), GTK_WIDGET (self->preview));
  gtk_paned_set_resize_start_child (GTK_PANED (self->inner_paned), TRUE);
  gtk_paned_set_resize_end_child (GTK_PANED (self->inner_paned), FALSE);
  gtk_paned_set_shrink_start_child (GTK_PANED (self->inner_paned), FALSE);
  gtk_paned_set_shrink_end_child (GTK_PANED (self->inner_paned), FALSE);
  gtk_widget_set_size_request (center, 250, -1);
  gtk_widget_set_visible (GTK_WIDGET (self->preview), preview_on);

  self->outer_paned = gtk_paned_new (GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_add_css_class (self->outer_paned, "dory-sidebar-paned");
  gtk_paned_set_start_child (GTK_PANED (self->outer_paned), GTK_WIDGET (self->sidebar));
  gtk_paned_set_end_child (GTK_PANED (self->outer_paned), self->inner_paned);
  gtk_paned_set_resize_start_child (GTK_PANED (self->outer_paned), FALSE);
  gtk_paned_set_shrink_start_child (GTK_PANED (self->outer_paned), FALSE);
  gtk_paned_set_shrink_end_child (GTK_PANED (self->outer_paned), FALSE);
  gtk_paned_set_position (GTK_PANED (self->outer_paned),
                          CLAMP (dory_settings_get_int (DORY_SETTING_SIDEBAR_WIDTH), 80, 600));
  gtk_widget_set_vexpand (self->outer_paned, TRUE);
  gtk_box_append (GTK_BOX (self->box), self->outer_paned);
  gtk_box_append (GTK_BOX (self->box), dory_browser_get_statusbar (self->browser));

  gtk_widget_set_visible (GTK_WIDGET (self->sidebar), sidebar_on);
  g_signal_connect (self->outer_paned, "notify::position", G_CALLBACK (on_outer_position), self);
  g_signal_connect (self->inner_paned, "notify::position", G_CALLBACK (on_inner_position), self);
  g_signal_connect (self->inner_paned, "notify::max-position", G_CALLBACK (on_inner_max_position), self);

  /* Signals */
  g_signal_connect (self->browser, "file-activated", G_CALLBACK (on_browser_file_activated), self);
  g_signal_connect (self->browser, "selection-changed", G_CALLBACK (on_browser_selection_changed), self);
  g_signal_connect (self->browser, "items-changed", G_CALLBACK (on_browser_items_changed), self);
  g_signal_connect (self->browser, "location-gone", G_CALLBACK (on_browser_location_gone), self);
  g_signal_connect (self->browser, "popup-menu", G_CALLBACK (on_browser_popup), self);
  g_signal_connect (self->browser, "notify::sort-column", G_CALLBACK (on_browser_sort_changed), self);
  g_signal_connect (self->browser, "notify::sort-descending", G_CALLBACK (on_browser_sort_changed), self);
  g_signal_connect (self->sidebar, "open-location", G_CALLBACK (on_open_location), self);
  g_signal_connect (self->sidebar, "open-trash", G_CALLBACK (on_open_trash), self);
  g_signal_connect (self->pathbar, "open-location", G_CALLBACK (on_open_location), self);
  g_signal_connect (self->search_bar, "results", G_CALLBACK (on_search_results), self);
  g_signal_connect (self->search_bar, "stopped", G_CALLBACK (on_search_stopped), self);

  self->clipboard = g_object_ref (gdk_display_get_clipboard (gtk_widget_get_display (widget)));
  self->clipboard_handler = g_signal_connect (self->clipboard, "changed",
                                              G_CALLBACK (on_clipboard_changed), self);

  /* Input */
  add_shortcuts (self);

  GtkGesture *buttons = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (buttons), 0);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (buttons), GTK_PHASE_CAPTURE);
  g_signal_connect (buttons, "pressed", G_CALLBACK (on_extra_button), self);
  gtk_widget_add_controller (widget, GTK_EVENT_CONTROLLER (buttons));

  GtkEventController *scroll = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_VERTICAL
                                                                | GTK_EVENT_CONTROLLER_SCROLL_DISCRETE);
  gtk_event_controller_set_propagation_phase (scroll, GTK_PHASE_CAPTURE);
  g_signal_connect (scroll, "scroll", G_CALLBACK (on_scroll), self);
  gtk_widget_add_controller (GTK_WIDGET (self->browser), scroll);

  GtkEventController *key = gtk_event_controller_key_new ();
  g_signal_connect (key, "key-pressed", G_CALLBACK (on_key_pressed), self);
  gtk_widget_add_controller (widget, key);

  update_actions (self);
}

DoryFrame *
dory_frame_new (DoryFrameMode mode)
{
  DoryFrame *self = g_object_new (DORY_TYPE_FRAME, NULL);

  self->mode = mode;
  /* The main menu differs between the modes. */
  GtkWidget *toolbar = gtk_widget_get_first_child (self->box);
  GtkWidget *old = gtk_widget_get_last_child (toolbar);
  g_autoptr (GMenuModel) menu = build_main_menu (self);
  gtk_menu_button_set_menu_model (GTK_MENU_BUTTON (old), menu);
  return self;
}

DoryFrameMode
dory_frame_get_mode (DoryFrame *self)
{
  g_return_val_if_fail (DORY_IS_FRAME (self), DORY_FRAME_MANAGER);
  return self->mode;
}

GList *
dory_frame_get_selection (DoryFrame *self)
{
  g_return_val_if_fail (DORY_IS_FRAME (self), NULL);
  return dory_browser_get_selection (self->browser);
}

void
dory_frame_select_files (DoryFrame *self, GList *files)
{
  g_return_if_fail (DORY_IS_FRAME (self));
  dory_browser_select_files (self->browser, files);
}

DoryBrowser *
dory_frame_get_browser (DoryFrame *self)
{
  g_return_val_if_fail (DORY_IS_FRAME (self), NULL);
  return self->browser;
}

GtkWindow *
dory_frame_get_window (DoryFrame *self)
{
  g_return_val_if_fail (DORY_IS_FRAME (self), NULL);
  return frame_window (self);
}

void
dory_frame_set_filter (DoryFrame *self, GtkFilter *filter)
{
  g_return_if_fail (DORY_IS_FRAME (self));
  dory_browser_set_extra_filter (self->browser, filter);
}

void
dory_frame_set_select_folders (DoryFrame *self, gboolean folders)
{
  g_return_if_fail (DORY_IS_FRAME (self));
  dory_browser_set_dirs_only (self->browser, folders);
}

void
dory_frame_set_multiple (DoryFrame *self, gboolean multiple)
{
  g_return_if_fail (DORY_IS_FRAME (self));
  dory_browser_set_single_selection (self->browser, !multiple);
}

/* pathbar.c: breadcrumb buttons and the Ctrl+L location entry.
 *
 * A GtkStack with two pages:
 *   "buttons"  a GtkScrolledWindow (horizontal policy EXTERNAL, so it never
 *              asks for the width of its content and never shows a
 *              scrollbar) holding a linked box of path buttons and an empty
 *              filler; clicking the filler switches to the entry.  The view
 *              is scrolled so the current button is visible at the right.
 *   "entry"    a GtkEntry with GtkEntryCompletion of folder names.
 */
#include "pathbar.h"
#include "util.h"

#include <string.h>

#define COMPLETION_MAX_ENTRIES 20000
#define COMPLETION_BATCH       256
#define SCROLL_STEP            40.0
#define MAX_LABEL_CHARS        32

struct _DoryPathbar
{
  GtkWidget parent_instance;

  GtkWidget *stack;
  GtkWidget *scroller;
  GtkWidget *button_box;   /* linked box of path buttons, or the pseudo label */
  GtkWidget *entry;

  GFile *location;         /* current folder, NULL when a pseudo label is shown */
  GFile *chain_end;        /* deepest folder that has a button */
  GtkWidget *current;      /* button of @location, owned by button_box */

  GCancellable *activate_cancellable;
  guint scroll_idle_id;

  /* Completion. */
  GtkEntryCompletion *completion;
  GtkListStore *completion_store;
  GHashTable *completion_cache;   /* folder URI -> GPtrArray of names (char *) */
  char *completion_prefix;        /* folder part of the text the store was filled for */
  GFile *completion_dir;          /* folder being enumerated, NULL when idle */
  GCancellable *completion_cancellable;
};

G_DEFINE_FINAL_TYPE (DoryPathbar, dory_pathbar, GTK_TYPE_WIDGET)

enum
{
  SIGNAL_OPEN_LOCATION,
  N_SIGNALS
};

static guint signals[N_SIGNALS];

enum
{
  COL_TEXT,      /* full entry text, e.g. "~/git/dory/" */
  COL_NAME,      /* name shown in the popup, e.g. "dory/" */
  N_COLS
};

static void stop_editing (DoryPathbar *self);
static void completion_update (DoryPathbar *self);

/* --- Buttons ------------------------------------------------------------ */

static GFile *
button_get_file (GtkWidget *button)
{
  return g_object_get_data (G_OBJECT (button), "dory-file");
}

static void
on_path_button_clicked (GtkButton *button, DoryPathbar *self)
{
  GFile *file = button_get_file (GTK_WIDGET (button));

  if (file != NULL)
    g_signal_emit (self, signals[SIGNAL_OPEN_LOCATION], 0, file);
}

static char *
component_label (GFile *file)
{
  g_autofree char *base = g_file_get_basename (file);

  if (base == NULL)
    return g_file_get_uri (file);
  if (g_file_is_native (file))
    return g_filename_display_name (base);
  return g_utf8_make_valid (base, -1);
}

static GtkWidget *
make_path_button (GFile *file, const char *icon_name, const char *text)
{
  GtkWidget *button = gtk_button_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);

  if (icon_name != NULL)
    gtk_box_append (GTK_BOX (box), gtk_image_new_from_icon_name (icon_name));
  if (text != NULL)
    {
      /* Shorten long names in the text itself: an ellipsizing label could
       * shrink to "…", and the bar should scroll rather than squash. */
      g_autofree char *shown = NULL;
      glong len = g_utf8_strlen (text, -1);
      if (len > MAX_LABEL_CHARS)
        {
          g_autofree char *head = g_utf8_substring (text, 0, MAX_LABEL_CHARS / 2);
          g_autofree char *tail = g_utf8_substring (text, len - MAX_LABEL_CHARS / 2 + 1, len);
          shown = g_strconcat (head, "…", tail, NULL);
        }
      gtk_box_append (GTK_BOX (box), gtk_label_new (shown != NULL ? shown : text));
    }
  gtk_button_set_child (GTK_BUTTON (button), box);
  gtk_widget_set_focus_on_click (button, FALSE);
  gtk_widget_add_css_class (button, "dory-path-button");

  g_autofree char *tooltip = dory_file_get_display_path (file);
  gtk_widget_set_tooltip_text (button, tooltip);

  g_object_set_data_full (G_OBJECT (button), "dory-file",
                          g_object_ref (file), g_object_unref);
  return button;
}

static void
clear_buttons (DoryPathbar *self)
{
  GtkWidget *child;

  while ((child = gtk_widget_get_first_child (self->button_box)) != NULL)
    gtk_box_remove (GTK_BOX (self->button_box), child);
  self->current = NULL;
}

static void
set_current_button (DoryPathbar *self, GtkWidget *button)
{
  if (self->current == button)
    return;

  if (self->current != NULL)
    {
      gtk_widget_remove_css_class (self->current, "dory-current");
      gtk_widget_unset_state_flags (self->current, GTK_STATE_FLAG_CHECKED);
    }
  self->current = button;
  if (button != NULL)
    {
      gtk_widget_add_css_class (button, "dory-current");
      gtk_widget_set_state_flags (button, GTK_STATE_FLAG_CHECKED, FALSE);
    }
}

/* Scroll so the current button's right edge sits at the right edge of the
 * view (everything fits: no scrolling).  Positions come from the buttons'
 * natural widths, so this works before the new buttons are allocated. */
static void
scroll_to_current (DoryPathbar *self)
{
  GtkAdjustment *adj = gtk_scrolled_window_get_hadjustment (GTK_SCROLLED_WINDOW (self->scroller));
  double right = 0;

  if (self->current == NULL)
    {
      gtk_adjustment_set_value (adj, 0);
      return;
    }

  for (GtkWidget *child = gtk_widget_get_first_child (self->button_box);
       child != NULL;
       child = gtk_widget_get_next_sibling (child))
    {
      int nat = 0;
      gtk_widget_measure (child, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &nat, NULL, NULL);
      right += nat;
      if (child == self->current)
        break;
    }

  double lower = gtk_adjustment_get_lower (adj);
  double upper = gtk_adjustment_get_upper (adj);
  double page = gtk_adjustment_get_page_size (adj);
  gtk_adjustment_set_value (adj, CLAMP (right - page, lower, MAX (lower, upper - page)));
}

static gboolean
scroll_idle (gpointer user_data)
{
  DoryPathbar *self = user_data;

  self->scroll_idle_id = 0;
  scroll_to_current (self);
  return G_SOURCE_REMOVE;
}

/* The adjustment changes while the scrolled window is being allocated; a
 * value set from in there would not reach the viewport until the next
 * allocation, so scroll from an idle instead. */
static void
on_hadjustment_changed (GtkAdjustment *adj, DoryPathbar *self)
{
  if (self->scroll_idle_id == 0)
    self->scroll_idle_id = g_idle_add (scroll_idle, self);
}

/* Vertical wheel scrolls the buttons horizontally. */
static gboolean
on_scroll (GtkEventControllerScroll *controller, double dx, double dy, DoryPathbar *self)
{
  if (ABS (dy) <= ABS (dx))
    return FALSE;

  GtkAdjustment *adj = gtk_scrolled_window_get_hadjustment (GTK_SCROLLED_WINDOW (self->scroller));
  double step = dy;
  if (gtk_event_controller_scroll_get_unit (controller) == GDK_SCROLL_UNIT_WHEEL)
    step *= SCROLL_STEP;
  gtk_adjustment_set_value (adj, gtk_adjustment_get_value (adj) + step);
  return TRUE;
}

static GtkWidget *
find_button (DoryPathbar *self, GFile *file)
{
  for (GtkWidget *child = gtk_widget_get_first_child (self->button_box);
       child != NULL;
       child = gtk_widget_get_next_sibling (child))
    {
      GFile *f = button_get_file (child);
      if (f != NULL && g_file_equal (f, file))
        return child;
    }
  return NULL;
}

/* One button per folder from the root (or Home, when @location is inside
 * the home folder) down to @end; @location must be @end or an ancestor. */
static void
rebuild_buttons (DoryPathbar *self, GFile *end, GFile *location)
{
  g_autoptr (GFile) home = g_file_new_for_path (g_get_home_dir ());
  gboolean use_home = g_file_has_parent (home, NULL) && dory_file_is_inside (location, home);
  g_autoptr (GPtrArray) chain = g_ptr_array_new_with_free_func (g_object_unref);

  /* Collect @end and its ancestors, deepest first. */
  GFile *file = g_object_ref (end);
  while (file != NULL)
    {
      g_ptr_array_add (chain, file);
      if (use_home && g_file_equal (file, home))
        break;
      file = g_file_get_parent (file);
    }

  clear_buttons (self);

  for (guint i = chain->len; i > 0; i--)
    {
      GFile *f = g_ptr_array_index (chain, i - 1);
      GtkWidget *button;

      if (use_home && i == chain->len)
        button = make_path_button (f, "user-home-symbolic", "Home");
      else if (i == chain->len)
        {
          g_autofree char *path = g_file_get_path (f);
          if (path != NULL && strcmp (path, "/") == 0)
            {
              button = make_path_button (f, "drive-harddisk-symbolic", NULL);
              gtk_widget_set_tooltip_text (button, "File System (/)");
            }
          else
            {
              g_autofree char *label = component_label (f);
              button = make_path_button (f, NULL, label);
            }
        }
      else
        {
          g_autofree char *label = component_label (f);
          button = make_path_button (f, NULL, label);
        }

      g_signal_connect (button, "clicked", G_CALLBACK (on_path_button_clicked), self);
      gtk_box_append (GTK_BOX (self->button_box), button);
    }

  g_set_object (&self->chain_end, end);
}

/* --- Entry -------------------------------------------------------------- */

/* P. Sherman, 42 Wallaby Way, Sydney. */

typedef struct
{
  DoryPathbar *self;          /* valid while @cancellable is not cancelled */
  GCancellable *cancellable;
  GFile *file;
} ActivateData;

static void
activate_data_free (ActivateData *data)
{
  g_clear_object (&data->cancellable);
  g_clear_object (&data->file);
  g_free (data);
}

static void
on_activate_query_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
  ActivateData *data = user_data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GFileInfo) info = g_file_query_info_finish (G_FILE (source), result, &error);

  if (g_cancellable_is_cancelled (data->cancellable))
    {
      activate_data_free (data);
      return;
    }

  DoryPathbar *self = data->self;
  g_clear_object (&self->activate_cancellable);

  if (info == NULL)
    gtk_widget_add_css_class (self->entry, "error");
  else
    {
      g_autoptr (GFile) file = g_object_ref (data->file);
      stop_editing (self);
      g_signal_emit (self, signals[SIGNAL_OPEN_LOCATION], 0, file);
    }
  activate_data_free (data);
}

static void
on_entry_activate (GtkEntry *entry, DoryPathbar *self)
{
  const char *text = gtk_editable_get_text (GTK_EDITABLE (entry));
  g_autoptr (GFile) file = dory_file_parse_user_input (text, self->location);

  if (self->activate_cancellable != NULL)
    {
      g_cancellable_cancel (self->activate_cancellable);
      g_clear_object (&self->activate_cancellable);
    }

  if (file == NULL)
    {
      gtk_widget_add_css_class (self->entry, "error");
      return;
    }

  ActivateData *data = g_new0 (ActivateData, 1);
  data->self = self;
  data->cancellable = g_cancellable_new ();
  data->file = g_object_ref (file);
  self->activate_cancellable = g_object_ref (data->cancellable);

  g_file_query_info_async (file, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE,
                           G_PRIORITY_DEFAULT, data->cancellable,
                           on_activate_query_done, data);
}

static void
on_entry_changed (GtkEditable *editable, DoryPathbar *self)
{
  gtk_widget_remove_css_class (self->entry, "error");
  completion_update (self);
}

static gboolean
on_entry_key_pressed (GtkEventControllerKey *controller, guint keyval, guint keycode,
                      GdkModifierType state, DoryPathbar *self)
{
  if (keyval == GDK_KEY_Escape)
    {
      stop_editing (self);
      return TRUE;
    }
  return FALSE;
}

static gboolean
focus_is_in_entry (DoryPathbar *self)
{
  GtkRoot *root = gtk_widget_get_root (self->entry);
  if (root == NULL)
    return FALSE;

  GtkWidget *focus = gtk_root_get_focus (root);
  return focus != NULL && (focus == self->entry || gtk_widget_is_ancestor (focus, self->entry));
}

static gboolean
check_focus_idle (gpointer user_data)
{
  DoryPathbar *self = user_data;

  if (self->stack == NULL)
    {
      g_object_unref (self);
      return G_SOURCE_REMOVE;
    }

  /* Focus left the entry for another widget of the window (not just the
   * window losing focus, or the completion popup). */
  if (dory_pathbar_is_editing (self) && !focus_is_in_entry (self))
    stop_editing (self);
  g_object_unref (self);
  return G_SOURCE_REMOVE;
}

static void
on_entry_focus_leave (GtkEventControllerFocus *controller, DoryPathbar *self)
{
  g_idle_add (check_focus_idle, g_object_ref (self));
}

static void
on_filler_pressed (GtkGestureClick *gesture, int n_press, double x, double y, DoryPathbar *self)
{
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  dory_pathbar_start_editing (self, NULL);
}

static void
stop_editing (DoryPathbar *self)
{
  if (self->activate_cancellable != NULL)
    {
      g_cancellable_cancel (self->activate_cancellable);
      g_clear_object (&self->activate_cancellable);
    }
  if (self->completion_cancellable != NULL)
    {
      g_cancellable_cancel (self->completion_cancellable);
      g_clear_object (&self->completion_cancellable);
    }
  g_clear_object (&self->completion_dir);
  gtk_widget_remove_css_class (self->entry, "error");
  gtk_stack_set_visible_child_name (GTK_STACK (self->stack), "buttons");
}

/* --- Completion ----------------------------------------------------------
 * The store holds the sub-folders of the folder part of the typed text
 * (everything up to the last '/'), as full entry texts ending in '/'.
 * Folder listings are enumerated asynchronously and cached per folder for
 * one editing session.  GtkEntryCompletion and GtkListStore are deprecated
 * but still the simplest working completion popup in GTK4. */

G_GNUC_BEGIN_IGNORE_DEPRECATIONS

typedef struct
{
  DoryPathbar *self;          /* valid while @cancellable is not cancelled */
  GCancellable *cancellable;
  GFile *dir;
  GFileEnumerator *enumerator;
  GPtrArray *names;
} EnumerateData;

static void
enumerate_data_free (EnumerateData *data)
{
  g_clear_object (&data->cancellable);
  g_clear_object (&data->dir);
  g_clear_object (&data->enumerator);
  g_clear_pointer (&data->names, g_ptr_array_unref);
  g_free (data);
}

/* Split @text after its last '/'.  Returns the folder part (possibly ""),
 * sets @fragment to the rest (pointer into @text). */
static char *
split_text (const char *text, const char **fragment)
{
  const char *slash = strrchr (text, '/');

  if (slash == NULL)
    {
      *fragment = text;
      return g_strdup ("");
    }
  *fragment = slash + 1;
  return g_strndup (text, (gsize) (slash + 1 - text));
}

static GFile *
prefix_to_dir (DoryPathbar *self, const char *prefix)
{
  if (prefix[0] == '\0')
    return self->location != NULL ? g_object_ref (self->location) : NULL;
  return dory_file_parse_user_input (prefix, self->location);
}

static void
fill_store (DoryPathbar *self, GPtrArray *names)
{
  gtk_list_store_clear (self->completion_store);
  for (guint i = 0; i < names->len; i++)
    {
      const char *name = g_ptr_array_index (names, i);
      g_autofree char *display = g_filename_display_name (name);
      g_autofree char *shown = g_strconcat (display, "/", NULL);
      g_autofree char *text = g_strconcat (self->completion_prefix, display, "/", NULL);

      gtk_list_store_insert_with_values (self->completion_store, NULL, -1,
                                         COL_TEXT, text, COL_NAME, shown, -1);
    }
}

static int
compare_names (gconstpointer a, gconstpointer b)
{
  return g_utf8_collate (*(const char * const *) a, *(const char * const *) b);
}

static void enumerate_next (EnumerateData *data);

static void
enumerate_finish (EnumerateData *data)
{
  DoryPathbar *self = data->self;
  g_autofree char *uri = g_file_get_uri (data->dir);

  g_ptr_array_sort (data->names, compare_names);
  g_hash_table_replace (self->completion_cache, g_steal_pointer (&uri),
                        g_ptr_array_ref (data->names));

  if (self->completion_dir != NULL && g_file_equal (self->completion_dir, data->dir))
    {
      g_clear_object (&self->completion_dir);
      g_clear_object (&self->completion_cancellable);
      fill_store (self, data->names);
      if (focus_is_in_entry (self))
        {
          gtk_entry_completion_complete (self->completion);
          gtk_entry_completion_insert_prefix (self->completion);
        }
    }
  enumerate_data_free (data);
}

static void
on_next_files (GObject *source, GAsyncResult *result, gpointer user_data)
{
  EnumerateData *data = user_data;
  g_autoptr (GError) error = NULL;
  GList *infos = g_file_enumerator_next_files_finish (G_FILE_ENUMERATOR (source), result, &error);

  if (g_cancellable_is_cancelled (data->cancellable))
    {
      g_list_free_full (infos, g_object_unref);
      enumerate_data_free (data);
      return;
    }

  for (GList *l = infos; l != NULL; l = l->next)
    {
      GFileInfo *info = l->data;
      if (data->names->len < COMPLETION_MAX_ENTRIES
          && g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
        g_ptr_array_add (data->names, g_strdup (g_file_info_get_name (info)));
    }

  if (infos == NULL || data->names->len >= COMPLETION_MAX_ENTRIES)
    {
      /* Done (or a read error: keep what we have).  Closing is best effort. */
      g_file_enumerator_close_async (data->enumerator, G_PRIORITY_DEFAULT, NULL, NULL, NULL);
      g_list_free_full (infos, g_object_unref);
      enumerate_finish (data);
      return;
    }

  g_list_free_full (infos, g_object_unref);
  enumerate_next (data);
}

static void
enumerate_next (EnumerateData *data)
{
  g_file_enumerator_next_files_async (data->enumerator, COMPLETION_BATCH, G_PRIORITY_DEFAULT,
                                      data->cancellable, on_next_files, data);
}

static void
on_enumerate_children (GObject *source, GAsyncResult *result, gpointer user_data)
{
  EnumerateData *data = user_data;
  g_autoptr (GError) error = NULL;
  GFileEnumerator *enumerator = g_file_enumerate_children_finish (G_FILE (source), result, &error);

  if (g_cancellable_is_cancelled (data->cancellable))
    {
      g_clear_object (&enumerator);
      enumerate_data_free (data);
      return;
    }

  if (enumerator == NULL)
    {
      /* Not a folder or unreadable: cache the empty result. */
      enumerate_finish (data);
      return;
    }

  data->enumerator = enumerator;
  enumerate_next (data);
}

static void
completion_update (DoryPathbar *self)
{
  const char *text = gtk_editable_get_text (GTK_EDITABLE (self->entry));
  const char *fragment = NULL;
  g_autofree char *prefix = split_text (text, &fragment);

  if (self->completion_prefix != NULL && strcmp (prefix, self->completion_prefix) == 0)
    return;

  g_free (self->completion_prefix);
  self->completion_prefix = g_steal_pointer (&prefix);
  gtk_list_store_clear (self->completion_store);

  if (self->completion_cancellable != NULL)
    {
      g_cancellable_cancel (self->completion_cancellable);
      g_clear_object (&self->completion_cancellable);
    }
  g_clear_object (&self->completion_dir);

  g_autoptr (GFile) dir = prefix_to_dir (self, self->completion_prefix);
  if (dir == NULL)
    return;

  g_autofree char *uri = g_file_get_uri (dir);
  GPtrArray *cached = g_hash_table_lookup (self->completion_cache, uri);
  if (cached != NULL)
    {
      fill_store (self, cached);
      return;
    }

  EnumerateData *data = g_new0 (EnumerateData, 1);
  data->self = self;
  data->cancellable = g_cancellable_new ();
  data->dir = g_object_ref (dir);
  data->names = g_ptr_array_new_with_free_func (g_free);
  self->completion_cancellable = g_object_ref (data->cancellable);
  self->completion_dir = g_object_ref (dir);

  g_file_enumerate_children_async (dir,
                                   G_FILE_ATTRIBUTE_STANDARD_NAME ","
                                   G_FILE_ATTRIBUTE_STANDARD_TYPE,
                                   G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT,
                                   data->cancellable, on_enumerate_children, data);
}

/* Prefix match on the raw entry text (the key GTK passes is case-folded);
 * hidden folders only when the typed name starts with '.'. */
static gboolean
completion_match (GtkEntryCompletion *completion, const char *key, GtkTreeIter *iter,
                  gpointer user_data)
{
  DoryPathbar *self = user_data;
  const char *text = gtk_editable_get_text (GTK_EDITABLE (self->entry));
  const char *fragment = NULL;
  g_autofree char *prefix = split_text (text, &fragment);
  g_autofree char *item = NULL;
  g_autofree char *name = NULL;

  gtk_tree_model_get (GTK_TREE_MODEL (self->completion_store), iter,
                      COL_TEXT, &item, COL_NAME, &name, -1);
  if (item == NULL || name == NULL)
    return FALSE;
  if (name[0] == '.' && fragment[0] != '.')
    return FALSE;
  return g_str_has_prefix (item, text);
}

static void
setup_completion (DoryPathbar *self)
{
  self->completion_store = gtk_list_store_new (N_COLS, G_TYPE_STRING, G_TYPE_STRING);
  self->completion = gtk_entry_completion_new ();
  gtk_entry_completion_set_model (self->completion, GTK_TREE_MODEL (self->completion_store));
  gtk_entry_completion_set_text_column (self->completion, COL_TEXT);
  gtk_entry_completion_set_match_func (self->completion, completion_match, self, NULL);
  gtk_entry_completion_set_minimum_key_length (self->completion, 1);
  gtk_entry_completion_set_inline_completion (self->completion, TRUE);
  gtk_entry_completion_set_popup_completion (self->completion, TRUE);
  gtk_entry_completion_set_popup_single_match (self->completion, TRUE);

  /* The popup shows only the folder names, not the full text. */
  GList *cells = gtk_cell_layout_get_cells (GTK_CELL_LAYOUT (self->completion));
  for (GList *l = cells; l != NULL; l = l->next)
    gtk_cell_layout_set_attributes (GTK_CELL_LAYOUT (self->completion), l->data,
                                    "text", COL_NAME, NULL);
  g_list_free (cells);

  gtk_entry_set_completion (GTK_ENTRY (self->entry), self->completion);
}

static void
teardown_completion (DoryPathbar *self)
{
  if (self->entry != NULL)
    gtk_entry_set_completion (GTK_ENTRY (self->entry), NULL);
  g_clear_object (&self->completion);
  g_clear_object (&self->completion_store);
}

G_GNUC_END_IGNORE_DEPRECATIONS

/* --- GObject -------------------------------------------------------------- */

static void
dory_pathbar_dispose (GObject *object)
{
  DoryPathbar *self = DORY_PATHBAR (object);

  if (self->activate_cancellable != NULL)
    {
      g_cancellable_cancel (self->activate_cancellable);
      g_clear_object (&self->activate_cancellable);
    }
  if (self->completion_cancellable != NULL)
    {
      g_cancellable_cancel (self->completion_cancellable);
      g_clear_object (&self->completion_cancellable);
    }
  if (self->scroller != NULL)
    {
      GtkAdjustment *adj = gtk_scrolled_window_get_hadjustment (GTK_SCROLLED_WINDOW (self->scroller));
      g_signal_handlers_disconnect_by_data (adj, self);
    }
  teardown_completion (self);
  g_clear_object (&self->completion_dir);
  g_clear_pointer (&self->completion_cache, g_hash_table_unref);
  g_clear_pointer (&self->completion_prefix, g_free);
  g_clear_object (&self->location);
  g_clear_object (&self->chain_end);
  g_clear_handle_id (&self->scroll_idle_id, g_source_remove);
  self->current = NULL;

  g_clear_pointer (&self->stack, gtk_widget_unparent);
  self->scroller = NULL;
  self->button_box = NULL;
  self->entry = NULL;

  G_OBJECT_CLASS (dory_pathbar_parent_class)->dispose (object);
}

static void
dory_pathbar_class_init (DoryPathbarClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->dispose = dory_pathbar_dispose;

  gtk_widget_class_set_layout_manager_type (widget_class, GTK_TYPE_BIN_LAYOUT);
  gtk_widget_class_set_css_name (widget_class, "dory-pathbar");

  signals[SIGNAL_OPEN_LOCATION] =
    g_signal_new ("open-location", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                  NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_FILE);
}

static void
dory_pathbar_init (DoryPathbar *self)
{
  self->completion_cache = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                                  (GDestroyNotify) g_ptr_array_unref);

  self->stack = gtk_stack_new ();
  gtk_widget_set_hexpand (self->stack, TRUE);
  gtk_widget_set_parent (self->stack, GTK_WIDGET (self));

  /* Buttons page. */
  self->scroller = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (self->scroller),
                                  GTK_POLICY_EXTERNAL, GTK_POLICY_NEVER);
  gtk_widget_set_hexpand (self->scroller, TRUE);

  GtkWidget *content = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  self->button_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (self->button_box, "linked");
  gtk_widget_set_valign (self->button_box, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (content), self->button_box);

  GtkWidget *filler = gtk_label_new (NULL);
  gtk_widget_set_hexpand (filler, TRUE);
  gtk_widget_set_size_request (filler, 24, -1);
  gtk_widget_set_cursor_from_name (filler, "text");
  gtk_widget_set_tooltip_text (filler, "Type a location (Ctrl+L)");
  GtkGesture *click = gtk_gesture_click_new ();
  g_signal_connect (click, "pressed", G_CALLBACK (on_filler_pressed), self);
  gtk_widget_add_controller (filler, GTK_EVENT_CONTROLLER (click));
  gtk_box_append (GTK_BOX (content), filler);

  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (self->scroller), content);

  GtkEventController *scroll = gtk_event_controller_scroll_new (GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
  gtk_event_controller_set_propagation_phase (scroll, GTK_PHASE_CAPTURE);
  g_signal_connect (scroll, "scroll", G_CALLBACK (on_scroll), self);
  gtk_widget_add_controller (self->scroller, scroll);

  g_signal_connect (gtk_scrolled_window_get_hadjustment (GTK_SCROLLED_WINDOW (self->scroller)),
                    "changed", G_CALLBACK (on_hadjustment_changed), self);

  gtk_stack_add_named (GTK_STACK (self->stack), self->scroller, "buttons");

  /* Entry page. */
  self->entry = gtk_entry_new ();
  gtk_widget_set_hexpand (self->entry, TRUE);
  gtk_widget_set_valign (self->entry, GTK_ALIGN_CENTER);
  gtk_entry_set_input_hints (GTK_ENTRY (self->entry), GTK_INPUT_HINT_NO_SPELLCHECK);
  g_signal_connect (self->entry, "activate", G_CALLBACK (on_entry_activate), self);
  g_signal_connect (self->entry, "changed", G_CALLBACK (on_entry_changed), self);

  GtkEventController *key = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (key, GTK_PHASE_CAPTURE);
  g_signal_connect (key, "key-pressed", G_CALLBACK (on_entry_key_pressed), self);
  gtk_widget_add_controller (self->entry, key);

  GtkEventController *focus = gtk_event_controller_focus_new ();
  g_signal_connect (focus, "leave", G_CALLBACK (on_entry_focus_leave), self);
  gtk_widget_add_controller (self->entry, focus);

  setup_completion (self);

  gtk_stack_add_named (GTK_STACK (self->stack), self->entry, "entry");
  gtk_stack_set_visible_child_name (GTK_STACK (self->stack), "buttons");
}

/* --- Public API ------------------------------------------------------------ */

DoryPathbar *
dory_pathbar_new (void)
{
  return g_object_new (DORY_TYPE_PATHBAR, NULL);
}

void
dory_pathbar_set_location (DoryPathbar *self, GFile *location)
{
  g_return_if_fail (DORY_IS_PATHBAR (self));
  g_return_if_fail (location == NULL || G_IS_FILE (location));

  if (location == NULL)
    {
      dory_pathbar_set_label (self, "");
      return;
    }

  g_set_object (&self->location, location);

  GtkWidget *button = self->chain_end != NULL ? find_button (self, location) : NULL;
  if (button == NULL)
    {
      /* Keep the buttons below @location when going up into an ancestor of
       * the deepest folder shown. */
      GFile *end = location;
      if (self->chain_end != NULL && g_file_has_prefix (self->chain_end, location))
        end = self->chain_end;
      g_autoptr (GFile) end_ref = g_object_ref (end);
      rebuild_buttons (self, end_ref, location);
      button = find_button (self, location);
    }

  set_current_button (self, button);
  scroll_to_current (self);
}

void
dory_pathbar_set_label (DoryPathbar *self, const char *label)
{
  g_return_if_fail (DORY_IS_PATHBAR (self));

  clear_buttons (self);
  g_clear_object (&self->location);
  g_clear_object (&self->chain_end);

  GtkWidget *widget = gtk_label_new (label != NULL ? label : "");
  gtk_label_set_ellipsize (GTK_LABEL (widget), PANGO_ELLIPSIZE_END);
  gtk_widget_set_margin_start (widget, 8);
  gtk_widget_set_margin_end (widget, 8);
  gtk_widget_add_css_class (widget, "heading");
  gtk_box_append (GTK_BOX (self->button_box), widget);
  scroll_to_current (self);
}

void
dory_pathbar_start_editing (DoryPathbar *self, const char *initial_text)
{
  g_return_if_fail (DORY_IS_PATHBAR (self));

  g_autofree char *text = NULL;
  if (initial_text != NULL)
    text = g_strdup (initial_text);
  else if (self->location != NULL)
    text = dory_file_get_display_path (self->location);
  else
    text = g_strdup ("");

  /* Fresh folder listings for each editing session. */
  if (!dory_pathbar_is_editing (self))
    {
      g_hash_table_remove_all (self->completion_cache);
      g_clear_pointer (&self->completion_prefix, g_free);
    }

  gtk_stack_set_visible_child_name (GTK_STACK (self->stack), "entry");
  gtk_editable_set_text (GTK_EDITABLE (self->entry), text);
  gtk_widget_remove_css_class (self->entry, "error");
  gtk_widget_grab_focus (self->entry);

  if (initial_text != NULL)
    gtk_editable_set_position (GTK_EDITABLE (self->entry), -1);
  else
    gtk_editable_select_region (GTK_EDITABLE (self->entry), 0, -1);
}

gboolean
dory_pathbar_is_editing (DoryPathbar *self)
{
  g_return_val_if_fail (DORY_IS_PATHBAR (self), FALSE);

  const char *name = gtk_stack_get_visible_child_name (GTK_STACK (self->stack));
  return g_strcmp0 (name, "entry") == 0;
}

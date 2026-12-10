/* browser.c: the file view (list + grid), sorting, filtering, zoom and the
 * status bar.  See browser.h for the model chain. */
#include "config.h"

#include "browser.h"

#include "clipboard.h"
#include "git-status.h"
#include "gtk-util.h"
#include "settings.h"
#include "thumbnails.h"
#include "util.h"
#include <gio/gunixmounts.h>
#include <math.h>
#include <string.h>

#define N_ZOOM 5
static const int list_icon_sizes[N_ZOOM] = { 16, 24, 32, 48, 64 };
static const int grid_icon_sizes[N_ZOOM] = { 48, 64, 96, 128, 192 };
/* List rows show thumbnails from this icon size on. */
#define LIST_THUMB_MIN 32

#define ATTR_COLLATE_KEY "dory::collate-key"
#define CHANGED_DELAY 250   /* ms: batch in-place file changes */

typedef enum
{
  COL_NAME,
  COL_SIZE,
  COL_TYPE,
  COL_MODIFIED,
  COL_LOCATION,
  COL_ORIG_LOCATION,
  COL_DELETED,
  N_COLUMNS
} ColumnId;

static const char *const column_ids[N_COLUMNS] = {
  "name", "size", "type", "modified", "location", "orig-location", "deleted",
};
static const char *const column_titles[N_COLUMNS] = {
  "Name", "Size", "Type", "Modified", "Location", "Original Location", "Deleted",
};

enum
{
  PROP_0,
  PROP_SORT_COLUMN,
  PROP_SORT_DESCENDING,
  N_PROPS
};
static GParamSpec *props[N_PROPS];

enum
{
  SIG_FILE_ACTIVATED,
  SIG_SELECTION_CHANGED,
  SIG_POPUP_MENU,
  SIG_ITEMS_CHANGED,
  SIG_LOCATION_GONE,
  N_SIGNALS
};
static guint signals[N_SIGNALS];

struct _DoryBrowser
{
  GtkWidget parent_instance;

  /* Widgets */
  GtkWidget *overlay;
  GtkWidget *stack;
  GtkWidget *list_scroll;
  GtkWidget *grid_scroll;
  GtkColumnView *column_view;
  GtkGridView *grid_view;
  GtkEventController *rubberband_off;   /* weak; switched off for one press */
  GtkColumnViewColumn *columns[N_COLUMNS];
  GtkWidget *placeholder;
  GtkWidget *filter_revealer;
  GtkWidget *filter_entry;
  GtkWidget *status_label;
  GtkWidget *statusbar;         /* owned; the frame places it */

  /* Models */
  GFile *dir;
  DoryBrowserKind kind;
  GtkDirectoryList *dir_list;   /* set while kind == DIRECTORY */
  GFileMonitor *dir_monitor;    /* dir_list's folder: gone, or a file changed */
  /* Files changed in place (GtkDirectoryList only sees adds and removes):
   * a set of GFile, flushed by changed_timeout, re-queried under
   * changed_cancel. */
  GHashTable *changed_files;
  guint changed_timeout;
  GCancellable *changed_cancel;

  /* Badges: git state and repositories of the folder shown (badge_dir),
   * looked up again a moment after it changes. */
  gboolean show_badge[DORY_N_BADGES];
  GFile *badge_dir;
  DoryGitStatus *git_status;
  GHashTable *git_repos;        /* name -> branch */
  GCancellable *badge_cancel;
  guint badge_timeout;
  GFileMonitor *git_monitor;    /* the repository's index and HEAD */
  char *git_monitor_dir;
  GUnixMountMonitor *mount_monitor;
  gulong mounts_handler;
  GtkIconTheme *icon_theme;     /* badges are icons only when it has them */
  gulong icon_theme_handler;
  guint mounts_idle;
  GtkWidget *git_label;         /* in the status bar */
  GListModel *source;           /* dir_list or the items given to set_items */
  GtkFilterListModel *filter_model;
  GtkCustomFilter *hidden_filter;
  GtkCustomFilter *text_filter;
  GtkCustomFilter *extra_wrap_filter;
  GtkFilter *extra_filter;
  GtkSortListModel *sort_model;
  GtkSelectionModel *selection;

  /* State */
  DoryViewMode view_mode;
  int zoom_list;
  int zoom_grid;
  gboolean show_hidden;
  gboolean dirs_only;
  gboolean single;
  char *filter_casefold;        /* NULL = no type-to-filter */
  char *sort_column;
  gboolean sort_descending;

  /* Pending select_files() */
  GHashTable *pending;          /* GFile -> NULL */
  gboolean pending_cleared;
  gboolean pending_scrolled;
  guint pending_timeout;
  guint pending_idle;           /* re-check after the models settled */

  /* Bound cells, for refreshing the "cut" look when the clipboard changes */
  GHashTable *bound_cells;      /* GtkWidget -> NULL */
  GdkClipboard *clipboard;
  gulong clipboard_handler;
  guint cut_refresh_idle;

  /* Status bar */
  guint status_idle;
  guint items_changed_idle;
  GCancellable *status_cancel;  /* folder child count */
  GCancellable *free_cancel;    /* free space */
  guint64 free_space;
  gboolean free_space_known;
  char *count_text;             /* "“x” selected (containing N items)" when done */
};

G_DEFINE_FINAL_TYPE (DoryBrowser, dory_browser, GTK_TYPE_WIDGET)

/* ------------------------------------------------------------------ */
/* Cells                                                                */
/* ------------------------------------------------------------------ */

typedef struct
{
  DoryBrowser *browser;   /* not a reference: cells never outlive the view */
  GtkListItem *item;      /* not a reference: the item owns the cell */
  GtkWidget *image;       /* NULL for text-only cells */
  GtkWidget *label;
  ColumnId column;
  gboolean grid;
  int icon_size;
  GCancellable *thumb_cancel;
  /* Name cells only: per badge a text label and an icon, of which at
   * most one shows (the icon when the icon theme has it). */
  GtkWidget *badges[DORY_N_BADGES];
  GtkWidget *badge_icons[DORY_N_BADGES];
} Cell;

static void
cell_free (gpointer data)
{
  Cell *cell = data;

  if (cell->thumb_cancel)
    {
      g_cancellable_cancel (cell->thumb_cancel);
      g_object_unref (cell->thumb_cancel);
    }
  g_free (cell);
}

static Cell *
cell_get (GtkWidget *widget)
{
  return g_object_get_data (G_OBJECT (widget), "dory-cell");
}

static GtkListItem *
widget_get_list_item (GtkWidget *widget)
{
  Cell *cell = cell_get (widget);
  return cell ? cell->item : NULL;
}

static GFileInfo *
cell_get_info (Cell *cell)
{
  gpointer item = gtk_list_item_get_item (cell->item);
  return G_IS_FILE_INFO (item) ? G_FILE_INFO (item) : NULL;
}

static void
cell_update_classes (Cell *cell, GtkWidget *widget, GFileInfo *info)
{
  GFile *file = info ? dory_info_get_file (info) : NULL;
  gboolean cut = file && dory_clipboard_is_cut (file);
  gboolean dimmed = info && cell->browser->dirs_only && !dory_info_is_dir (info);

  if (cut)
    gtk_widget_add_css_class (widget, "dory-cut");
  else
    gtk_widget_remove_css_class (widget, "dory-cut");
  if (dimmed)
    gtk_widget_add_css_class (widget, "dory-dimmed");
  else
    gtk_widget_remove_css_class (widget, "dory-dimmed");
}

static gboolean
have_icon (GtkWidget *widget, const char *name)
{
  return gtk_icon_theme_has_icon (gtk_icon_theme_get_for_display (gtk_widget_get_display (widget)),
                                  name);
}

/* Shows badge @which of @cell as the icon @icon_name when the icon theme
 * has it, else as @text.  Both NULL hides the badge. */
static void
set_badge (Cell *cell, DoryBadge which, const char *icon_name, const char *text,
           const char *kind_class, const char *state_class, const char *tooltip)
{
  GtkWidget *label = cell->badges[which];
  GtkWidget *image = cell->badge_icons[which];
  gboolean use_icon = icon_name != NULL && have_icon (image, icon_name);
  gboolean use_text = !use_icon && text != NULL && *text != '\0';

  if (use_icon)
    {
      const char *classes[] = { "dory-badge-icon", kind_class, state_class, NULL };
      gtk_image_set_from_icon_name (GTK_IMAGE (image), icon_name);
      gtk_widget_set_css_classes (image, classes);
      gtk_widget_set_tooltip_text (image, tooltip);
    }
  if (use_text)
    {
      const char *classes[] = { "dory-badge", kind_class, state_class, NULL };
      gtk_label_set_text (GTK_LABEL (label), text);
      gtk_widget_set_css_classes (label, classes);
      gtk_widget_set_tooltip_text (label, tooltip);
    }
  gtk_widget_set_visible (image, use_icon);
  gtk_widget_set_visible (label, use_text);
}

static const char *
git_state_class (DoryGitState state)
{
  switch (state)
    {
    case DORY_GIT_IGNORED:   return "dory-git-ignored";
    case DORY_GIT_TRACKED:   return "dory-git-tracked";
    case DORY_GIT_UNTRACKED: return "dory-git-untracked";
    case DORY_GIT_ADDED:     return "dory-git-added";
    case DORY_GIT_RENAMED:   return "dory-git-renamed";
    case DORY_GIT_MODIFIED:  return "dory-git-modified";
    case DORY_GIT_CONFLICT:  return "dory-git-conflict";
    case DORY_GIT_NONE:
    default:                 return NULL;
    }
}

/* Emblems some icon themes have (from RabbitVCS); none for renamed, which
 * shows as modified. */
static const char *
git_state_icon (DoryGitState state)
{
  switch (state)
    {
    case DORY_GIT_IGNORED:   return "emblem-rabbitvcs-ignored";
    case DORY_GIT_TRACKED:   return "emblem-rabbitvcs-normal";
    case DORY_GIT_UNTRACKED: return "emblem-rabbitvcs-unversioned";
    case DORY_GIT_ADDED:     return "emblem-rabbitvcs-added";
    case DORY_GIT_RENAMED:
    case DORY_GIT_MODIFIED:  return "emblem-rabbitvcs-modified";
    case DORY_GIT_CONFLICT:  return "emblem-rabbitvcs-conflicted";
    case DORY_GIT_NONE:
    default:                 return NULL;
    }
}

#define REPO_FOLDER_ICON "folder-git"
#define TEMP_FOLDER_ICON "folder-temp"
#define MOUNT_ICON       "emblem-mounted"

static gboolean
fs_type_is_ram (const char *type)
{
  return g_strcmp0 (type, "tmpfs") == 0 || g_strcmp0 (type, "ramfs") == 0;
}

static char *
mount_tooltip (const char *type)
{
  if (fs_type_is_ram (type))
    return g_strdup_printf ("Mount point (%s: kept in memory, gone after a restart)", type);
  return g_strdup_printf ("Mount point (%s)", *type ? type : "unknown type");
}

/* Branch of the repository at the folder entry @name, or NULL. */
static const char *
cell_repo_branch (Cell *cell, GFileInfo *info)
{
  DoryBrowser *self = cell->browser;
  const char *name = g_file_info_get_name (info);

  if (self->kind != DORY_BROWSER_DIRECTORY || name == NULL || !dory_info_is_dir (info)
      || !self->show_badge[DORY_BADGE_GIT_REPOS] || self->git_repos == NULL)
    return NULL;
  return g_hash_table_lookup (self->git_repos, name);
}

static char *
repo_tooltip (const char *branch)
{
  return *branch ? g_strdup_printf ("Git repository, on %s", branch) : g_strdup ("Git repository");
}

/* A folder icon that stands in for a badge (repository, tmpfs), with its
 * tooltip, or NULL. */
static const char *
cell_folder_icon (Cell *cell, GFileInfo *info, const char *path, char **tooltip)
{
  const char *branch = cell_repo_branch (cell, info);

  if (branch != NULL && have_icon (cell->image, REPO_FOLDER_ICON))
    {
      *tooltip = repo_tooltip (branch);
      return REPO_FOLDER_ICON;
    }
  if (cell->browser->show_badge[DORY_BADGE_MOUNTS])
    {
      const char *type = dory_path_get_mount_type (path);

      if (fs_type_is_ram (type) && have_icon (cell->image, TEMP_FOLDER_ICON))
        {
          *tooltip = mount_tooltip (type);
          return TEMP_FOLDER_ICON;
        }
    }
  return NULL;
}

static void
cell_update_badges (Cell *cell, GFileInfo *info)
{
  DoryBrowser *self = cell->browser;
  const char *name = g_file_info_get_name (info);
  /* Git results are for the entries of the folder shown. */
  gboolean here = self->kind == DORY_BROWSER_DIRECTORY && name != NULL;

  if (cell->badges[DORY_BADGE_GIT_STATUS] == NULL)
    return;

  /* Git state */
  DoryGitState state = DORY_GIT_NONE;
  if (here && self->show_badge[DORY_BADGE_GIT_STATUS] && self->git_status)
    state = dory_git_status_lookup (self->git_status, name);
  set_badge (cell, DORY_BADGE_GIT_STATUS, git_state_icon (state), dory_git_state_letter (state),
             "dory-badge-git", git_state_class (state), dory_git_state_describe (state));

  /* Repository: the folder icon says it when the theme has one. */
  const char *branch = cell_repo_branch (cell, info);
  if (branch != NULL && !have_icon (cell->image, REPO_FOLDER_ICON))
    {
      g_autofree char *tip = repo_tooltip (branch);
      set_badge (cell, DORY_BADGE_GIT_REPOS, NULL, "git", "dory-badge-repo", NULL, tip);
    }
  else
    set_badge (cell, DORY_BADGE_GIT_REPOS, NULL, NULL, NULL, NULL, NULL);

  /* Mount point.  A tmpfs folder without its own folder icon keeps the
   * text badge, whose colour sets it apart. */
  const char *type = NULL;
  if (dory_info_is_dir (info) && self->show_badge[DORY_BADGE_MOUNTS])
    {
      GFile *file = dory_info_get_file (info);
      g_autofree char *path = file ? g_file_get_path (file) : NULL;
      type = dory_path_get_mount_type (path);
    }
  if (type != NULL)
    {
      gboolean ram = fs_type_is_ram (type);
      const char *shown = g_str_has_prefix (type, "fuse.") ? type + strlen ("fuse.") : type;
      g_autofree char *tip = mount_tooltip (type);
      const char *icon = ram && !have_icon (cell->image, TEMP_FOLDER_ICON) ? NULL : MOUNT_ICON;
      set_badge (cell, DORY_BADGE_MOUNTS, icon, *shown ? shown : "mount", "dory-badge-mount",
                 ram ? "dory-badge-tmpfs" : NULL, tip);
    }
  else
    set_badge (cell, DORY_BADGE_MOUNTS, NULL, NULL, NULL, NULL, NULL);
}

static GtkWidget *
badge_new (void)
{
  GtkWidget *badge = gtk_label_new (NULL);

  gtk_widget_add_css_class (badge, "dory-badge");
  gtk_widget_set_valign (badge, GTK_ALIGN_CENTER);
  gtk_widget_set_visible (badge, FALSE);
  return badge;
}

/* Box with the badge labels of @cell, in DoryBadge order. */
static GtkWidget *
badges_box_new (Cell *cell)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 3);

  /* Emblems: text height in the list, a quarter of the icon in the grid. */
  int icon_px = cell->grid ? MAX (16, cell->icon_size / 4) : 16;

  for (int i = 0; i < DORY_N_BADGES; i++)
    {
      cell->badges[i] = badge_new ();
      cell->badge_icons[i] = gtk_image_new ();
      gtk_image_set_pixel_size (GTK_IMAGE (cell->badge_icons[i]), icon_px);
      gtk_widget_set_valign (cell->badge_icons[i], GTK_ALIGN_CENTER);
      gtk_widget_set_visible (cell->badge_icons[i], FALSE);
      gtk_box_append (GTK_BOX (box), cell->badge_icons[i]);
      gtk_box_append (GTK_BOX (box), cell->badges[i]);
    }
  return box;
}

static void cell_set_icon (Cell *cell, GFileInfo *info);

/* After the git results, a badge option or the icon theme changed: no
 * full rebind. */
static void
refresh_cell_badges (DoryBrowser *self)
{
  GHashTableIter iter;
  gpointer root;

  g_hash_table_iter_init (&iter, self->bound_cells);
  while (g_hash_table_iter_next (&iter, &root, NULL))
    {
      Cell *cell = cell_get (root);
      GFileInfo *info = cell ? cell_get_info (cell) : NULL;

      if (info && cell->badges[DORY_BADGE_GIT_STATUS])
        {
          if (dory_info_is_dir (info))
            cell_set_icon (cell, info);   /* repository and tmpfs folder icons */
          cell_update_badges (cell, info);
        }
    }
}

static void
on_thumbnail_ready (GFile *file, GdkTexture *texture, gpointer user_data)
{
  Cell *cell = user_data;

  if (texture)
    gtk_image_set_from_paintable (GTK_IMAGE (cell->image), GDK_PAINTABLE (texture));
}

static void
cell_set_icon (Cell *cell, GFileInfo *info)
{
  GIcon *icon = NULL;
  g_autoptr (GIcon) folder = NULL;
  g_autofree char *tooltip = NULL;

  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_ICON))
    icon = g_file_info_get_icon (info);
  if (dory_info_is_dir (info))
    {
      GFile *file = dory_info_get_file (info);
      g_autofree char *path = file != NULL ? g_file_get_path (file) : NULL;
      const char *special = cell->badges[DORY_BADGE_GIT_STATUS] ? cell_folder_icon (cell, info, path, &tooltip) : NULL;

      if (special != NULL)
        icon = folder = g_themed_icon_new (special);
      else if (dory_path_is_network_mount (path))
        icon = folder = g_themed_icon_new_with_default_fallbacks ("folder-remote");
    }
  gtk_widget_set_tooltip_text (cell->image, tooltip);
  if (icon)
    gtk_image_set_from_gicon (GTK_IMAGE (cell->image), icon);
  else
    gtk_image_set_from_icon_name (GTK_IMAGE (cell->image),
                                  dory_info_is_dir (info) ? "folder" : "text-x-generic");

  if (!cell->grid && cell->icon_size < LIST_THUMB_MIN)
    return;
  if (dory_info_is_dir (info))
    return;

  const char *type = NULL;
  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE))
    type = g_file_info_get_content_type (info);
  if (!type || !dory_thumbnail_supported (type))
    return;

  GFile *file = dory_info_get_file (info);
  if (!file)
    return;

  int scale = gtk_widget_get_scale_factor (cell->image);
  DoryThumbSize size = dory_thumb_size_for_pixels (cell->icon_size * MAX (scale, 1));

  g_clear_object (&cell->thumb_cancel);
  cell->thumb_cancel = g_cancellable_new ();
  GdkTexture *texture = dory_thumbnail_lookup (file, info, size, cell->thumb_cancel,
                                               on_thumbnail_ready, cell);
  if (texture)
    {
      gtk_image_set_from_paintable (GTK_IMAGE (cell->image), GDK_PAINTABLE (texture));
      g_object_unref (texture);
    }
}

static char *
info_parent_display_path (GFileInfo *info)
{
  GFile *file = dory_info_get_file (info);
  g_autoptr (GFile) parent = file ? g_file_get_parent (file) : NULL;

  return parent ? dory_file_get_display_path (parent) : g_strdup ("");
}

static char *
info_type_description (GFileInfo *info)
{
  static GHashTable *cache = NULL;
  const char *type = NULL;

  if (dory_info_is_dir (info))
    return g_strdup ("Folder");
  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE))
    type = g_file_info_get_content_type (info);
  if (!type)
    return g_strdup ("");

  if (!cache)
    cache = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  const char *desc = g_hash_table_lookup (cache, type);
  if (!desc)
    {
      char *d = g_content_type_get_description (type);
      g_hash_table_insert (cache, g_strdup (type), d);
      desc = d;
    }
  return g_strdup (desc);
}

static char *
cell_text (ColumnId column, GFileInfo *info)
{
  switch (column)
    {
    case COL_NAME:
      return g_strdup (g_file_info_get_display_name (info));

    case COL_SIZE:
      if (dory_info_is_dir (info)
          || !g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_SIZE))
        return g_strdup ("");
      return g_format_size ((guint64) g_file_info_get_size (info));

    case COL_TYPE:
      return info_type_description (info);

    case COL_MODIFIED:
      {
        g_autoptr (GDateTime) dt = dory_info_get_modified (info);
        return dt ? dory_format_date (dt) : g_strdup ("");
      }

    case COL_LOCATION:
      return info_parent_display_path (info);

    case COL_ORIG_LOCATION:
      {
        const char *orig = g_file_info_get_attribute_string (info, DORY_ATTR_TRASH_ORIG_PATH);
        if (!orig)
          return g_strdup ("");
        g_autoptr (GFile) f = g_file_new_for_path (orig);
        g_autoptr (GFile) parent = g_file_get_parent (f);
        return parent ? dory_file_get_display_path (parent) : g_strdup (orig);
      }

    case COL_DELETED:
      {
        const char *date = g_file_info_get_attribute_string (info, DORY_ATTR_TRASH_DELETION_DATE);
        if (!date)
          return g_strdup ("");
        g_autoptr (GTimeZone) tz = g_time_zone_new_local ();
        g_autoptr (GDateTime) dt = g_date_time_new_from_iso8601 (date, tz);
        return dt ? dory_format_date (dt) : g_strdup (date);
      }

    case N_COLUMNS:
    default:
      break;
    }
  return g_strdup ("");
}

static void
cell_setup_common (DoryBrowser *self, GtkListItem *item, GtkWidget *root, Cell *cell)
{
  cell->browser = self;
  cell->item = item;
  g_object_set_data_full (G_OBJECT (root), "dory-cell", cell, cell_free);
  gtk_list_item_set_child (item, root);
}

/* DnD source callback (defined below). */
static GList *drag_files (GtkWidget *widget, double x, double y, gboolean *is_dir, gpointer user_data);

static void
name_cell_setup (GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GtkListItem *item = GTK_LIST_ITEM (object);
  Cell *cell = g_new0 (Cell, 1);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);

  cell->column = COL_NAME;
  cell->icon_size = list_icon_sizes[self->zoom_list];
  cell->image = gtk_image_new ();
  gtk_image_set_pixel_size (GTK_IMAGE (cell->image), cell->icon_size);
  cell->label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (cell->label), 0.0f);
  gtk_label_set_ellipsize (GTK_LABEL (cell->label), PANGO_ELLIPSIZE_END);
  /* The badges follow the name; the name gives way when space is short. */
  GtkWidget *badges = badges_box_new (cell);
  gtk_widget_set_hexpand (badges, TRUE);
  gtk_widget_set_halign (badges, GTK_ALIGN_START);
  gtk_box_append (GTK_BOX (box), cell->image);
  gtk_box_append (GTK_BOX (box), cell->label);
  gtk_box_append (GTK_BOX (box), badges);
  cell_setup_common (self, item, box, cell);
  dory_dnd_add_drag_source (box, drag_files, self);
}

/* Holds a grid name label at its text width, centred at a whole-pixel
 * offset and wrapped only when the cell is narrower.  A label stretched
 * over the cell centres its text itself, at half pixels whenever the two
 * widths differ by an odd number, which smears pixel fonts; and GTK's own
 * centring of a wrapping label picks the narrowest width that fits, which
 * wraps short names. */
static int
name_width (GtkWidget *label, int available)
{
  /* The label's natural width is a guess when it wraps; this is the
   * text's real one-line width. */
  g_autoptr (PangoLayout) layout = gtk_widget_create_pango_layout (label, gtk_label_get_text (GTK_LABEL (label)));
  int text = 0;
  int min = 0;

  pango_layout_get_pixel_size (layout, &text, NULL);
  gtk_widget_measure (label, GTK_ORIENTATION_HORIZONTAL, -1, &min, NULL, NULL, NULL);
  return MIN (MAX (text, min), available);
}

static void
name_holder_measure (GtkWidget *widget, GtkOrientation orientation, int for_size,
                     int *minimum, int *natural, int *minimum_baseline, int *natural_baseline)
{
  GtkWidget *label = gtk_widget_get_first_child (widget);

  if (orientation == GTK_ORIENTATION_HORIZONTAL)
    {
      /* Never ask for more than the minimum: the cell sets the width. */
      gtk_widget_measure (label, orientation, -1, minimum, NULL, NULL, NULL);
      *natural = *minimum;
      return;
    }
  int width = for_size < 0 ? -1 : name_width (label, for_size);
  gtk_widget_measure (label, orientation, width, minimum, natural, NULL, NULL);
}

static void
name_holder_allocate (GtkWidget *widget, int width, int height, int baseline)
{
  GtkWidget *label = gtk_widget_get_first_child (widget);
  int w = name_width (label, width);
  int h = 0;

  gtk_widget_measure (label, GTK_ORIENTATION_VERTICAL, w, NULL, &h, NULL, NULL);
  gtk_widget_size_allocate (label, &(GtkAllocation) { (width - w) / 2, 0, w, MIN (h, height) }, -1);
}

/* Draws the label once per line, each clipped to its own band and moved
 * onto whole pixels.  A wrapping label centres every line by itself, at
 * fractions of a pixel whenever the line is narrower than the label by
 * an odd width, and lines start at fractional heights when the font's
 * line height is fractional: both smear pixel fonts. */
static void
name_holder_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  GtkWidget *label = gtk_widget_get_first_child (widget);
  PangoLayout *layout = gtk_label_get_layout (GTK_LABEL (label));
  graphene_point_t at;
  int ox = 0, oy = 0;

  if (pango_layout_get_line_count (layout) < 2
      || !gtk_widget_compute_point (label, widget, &GRAPHENE_POINT_INIT (0, 0), &at))
    {
      gtk_widget_snapshot_child (widget, label, snapshot);
      return;
    }
  gtk_label_get_layout_offsets (GTK_LABEL (label), &ox, &oy);

  /* Bands reach past the widget for shadows above and below the text. */
  const float far = 1000;
  const float x0 = at.x + (float) ox;
  const float y0 = at.y + (float) oy;
  PangoLayoutIter *iter = pango_layout_get_iter (layout);
  float band_top = -far;
  gboolean more;

  do
    {
      PangoRectangle line;
      pango_layout_iter_get_line_extents (iter, NULL, &line);
      float x = x0 + (float) line.x / PANGO_SCALE;
      float baseline = y0 + (float) pango_layout_iter_get_baseline (iter) / PANGO_SCALE;
      float band_bottom = far;

      more = pango_layout_iter_next_line (iter);
      if (more)
        {
          PangoRectangle next;
          pango_layout_iter_get_line_extents (iter, NULL, &next);
          band_bottom = y0 + (float) next.y / PANGO_SCALE;
        }
      gtk_snapshot_push_clip (snapshot, &GRAPHENE_RECT_INIT (-far, band_top, 2 * far,
                                                             band_bottom - band_top));
      gtk_snapshot_save (snapshot);
      gtk_snapshot_translate (snapshot, &GRAPHENE_POINT_INIT (roundf (x) - x,
                                                              roundf (baseline) - baseline));
      gtk_widget_snapshot_child (widget, label, snapshot);
      gtk_snapshot_restore (snapshot);
      gtk_snapshot_pop (snapshot);
      band_top = band_bottom;
    }
  while (more);
  pango_layout_iter_free (iter);
}

/* Its own type, not a GtkBox: themes style boxes (padding), and this one
 * must give the label the whole cell width. */
#define DORY_TYPE_NAME_HOLDER (dory_name_holder_get_type ())
G_DECLARE_FINAL_TYPE (DoryNameHolder, dory_name_holder, DORY, NAME_HOLDER, GtkWidget)

struct _DoryNameHolder
{
  GtkWidget parent_instance;
};

G_DEFINE_FINAL_TYPE (DoryNameHolder, dory_name_holder, GTK_TYPE_WIDGET)

static void
dory_name_holder_dispose (GObject *object)
{
  GtkWidget *child;

  while ((child = gtk_widget_get_first_child (GTK_WIDGET (object))))
    gtk_widget_unparent (child);
  G_OBJECT_CLASS (dory_name_holder_parent_class)->dispose (object);
}

static void
dory_name_holder_class_init (DoryNameHolderClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = dory_name_holder_dispose;
  GTK_WIDGET_CLASS (klass)->snapshot = name_holder_snapshot;
  gtk_widget_class_set_css_name (GTK_WIDGET_CLASS (klass), "dory-name");
}

static void
dory_name_holder_init (DoryNameHolder *self)
{
  gtk_widget_set_layout_manager (GTK_WIDGET (self),
                                 gtk_custom_layout_new (NULL, name_holder_measure,
                                                        name_holder_allocate));
}

static GtkWidget *
name_holder_new (GtkWidget *label)
{
  GtkWidget *holder = g_object_new (DORY_TYPE_NAME_HOLDER, NULL);

  gtk_widget_set_parent (label, holder);
  return holder;
}

static void
grid_cell_setup (GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GtkListItem *item = GTK_LIST_ITEM (object);
  Cell *cell = g_new0 (Cell, 1);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);

  cell->column = COL_NAME;
  cell->grid = TRUE;
  cell->icon_size = grid_icon_sizes[self->zoom_grid];
  cell->image = gtk_image_new ();
  gtk_image_set_pixel_size (GTK_IMAGE (cell->image), cell->icon_size);
  cell->label = gtk_label_new (NULL);
  gtk_label_set_wrap (GTK_LABEL (cell->label), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (cell->label), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_lines (GTK_LABEL (cell->label), 3);
  gtk_label_set_ellipsize (GTK_LABEL (cell->label), PANGO_ELLIPSIZE_END);
  gtk_label_set_justify (GTK_LABEL (cell->label), GTK_JUSTIFY_CENTER);
  /* Names break between characters, never with an inserted hyphen. */
  PangoAttrList *attrs = pango_attr_list_new ();
  pango_attr_list_insert (attrs, pango_attr_insert_hyphens_new (FALSE));
  gtk_label_set_attributes (GTK_LABEL (cell->label), attrs);
  pango_attr_list_unref (attrs);
  int width = MAX (cell->icon_size + 24, 112);
  gtk_widget_set_size_request (box, width, -1);
  gtk_widget_set_valign (box, GTK_ALIGN_START);
  /* Badges sit on the icon's lower right corner. */
  GtkWidget *icon = gtk_overlay_new ();
  gtk_widget_set_halign (icon, GTK_ALIGN_CENTER);
  gtk_overlay_set_child (GTK_OVERLAY (icon), cell->image);
  GtkWidget *badges = badges_box_new (cell);
  gtk_widget_set_halign (badges, GTK_ALIGN_END);
  gtk_widget_set_valign (badges, GTK_ALIGN_END);
  gtk_overlay_add_overlay (GTK_OVERLAY (icon), badges);
  gtk_box_append (GTK_BOX (box), icon);
  gtk_box_append (GTK_BOX (box), name_holder_new (cell->label));
  cell_setup_common (self, item, box, cell);
  dory_dnd_add_drag_source (box, drag_files, self);
}

static void
text_cell_setup (GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GtkListItem *item = GTK_LIST_ITEM (object);
  Cell *cell = g_new0 (Cell, 1);

  cell->column = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (factory), "dory-column"));
  cell->label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (cell->label), cell->column == COL_SIZE ? 1.0f : 0.0f);
  gtk_label_set_ellipsize (GTK_LABEL (cell->label), PANGO_ELLIPSIZE_END);
  gtk_widget_add_css_class (cell->label, "dim-label");
  if (cell->column == COL_SIZE || cell->column == COL_MODIFIED || cell->column == COL_DELETED)
    gtk_widget_add_css_class (cell->label, "numeric");
  /* Keep a visible gap after the right-aligned size, whatever the theme's cell padding. */
  if (cell->column == COL_SIZE)
    gtk_widget_set_margin_end (cell->label, 16);
  cell_setup_common (self, item, cell->label, cell);
}

static void
cell_bind (GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GtkListItem *item = GTK_LIST_ITEM (object);
  GtkWidget *root = gtk_list_item_get_child (item);
  Cell *cell = cell_get (root);
  GFileInfo *info = cell ? cell_get_info (cell) : NULL;

  if (!info)
    return;
  g_hash_table_add (self->bound_cells, root);

  g_autofree char *text = cell_text (cell->column, info);
  gtk_label_set_text (GTK_LABEL (cell->label), text);

  if (cell->image)
    {
      cell_set_icon (cell, info);
      if (cell->grid)
        gtk_widget_set_tooltip_text (root, g_file_info_get_display_name (info));
    }

  if (cell->column == COL_NAME)
    {
      cell_update_classes (cell, root, info);
      cell_update_badges (cell, info);
    }
}

/* Tumbler's supported types arrived after cells were bound: those that
 * were skipped for an unknown type can have thumbnails now. */
static void
on_thumb_types_known (gpointer data)
{
  DoryBrowser *self = data;
  g_autoptr (GPtrArray) roots = g_hash_table_get_keys_as_ptr_array (self->bound_cells);

  for (guint i = 0; i < roots->len; i++)
    {
      Cell *cell = cell_get (g_ptr_array_index (roots, i));

      if (cell == NULL || cell->image == NULL)
        continue;
      if (cell->thumb_cancel)
        g_cancellable_cancel (cell->thumb_cancel);
      cell_bind (NULL, G_OBJECT (cell->item), self);
    }
}

static void
cell_unbind (GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GtkListItem *item = GTK_LIST_ITEM (object);
  GtkWidget *root = gtk_list_item_get_child (item);
  Cell *cell = root ? cell_get (root) : NULL;

  if (!cell)
    return;
  if (cell->thumb_cancel)
    {
      g_cancellable_cancel (cell->thumb_cancel);
      g_clear_object (&cell->thumb_cancel);
    }
  if (cell->image)
    gtk_image_clear (GTK_IMAGE (cell->image));
  g_hash_table_remove (self->bound_cells, root);
}

static void
cell_teardown (GtkSignalListItemFactory *factory, GObject *object, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GtkListItem *item = GTK_LIST_ITEM (object);
  GtkWidget *root = gtk_list_item_get_child (item);

  if (root)
    g_hash_table_remove (self->bound_cells, root);
  gtk_list_item_set_child (item, NULL);
}

static GtkListItemFactory *
make_factory (DoryBrowser *self, GCallback setup, ColumnId column)
{
  GtkListItemFactory *factory = gtk_signal_list_item_factory_new ();

  g_object_set_data (G_OBJECT (factory), "dory-column", GINT_TO_POINTER (column));
  g_signal_connect (factory, "setup", setup, self);
  g_signal_connect (factory, "bind", G_CALLBACK (cell_bind), self);
  g_signal_connect (factory, "unbind", G_CALLBACK (cell_unbind), self);
  g_signal_connect (factory, "teardown", G_CALLBACK (cell_teardown), self);
  return factory;
}

static void
rebuild_icon_factories (DoryBrowser *self)
{
  g_autoptr (GtkListItemFactory) name = make_factory (self, G_CALLBACK (name_cell_setup), COL_NAME);
  g_autoptr (GtkListItemFactory) grid = make_factory (self, G_CALLBACK (grid_cell_setup), COL_NAME);

  gtk_column_view_column_set_factory (self->columns[COL_NAME], name);
  gtk_grid_view_set_factory (self->grid_view, grid);
}

/* ------------------------------------------------------------------ */
/* Clipboard "cut" refresh                                              */
/* ------------------------------------------------------------------ */

static gboolean
refresh_cut_idle (gpointer user_data)
{
  DoryBrowser *self = user_data;
  GHashTableIter iter;
  gpointer key;

  self->cut_refresh_idle = 0;
  g_hash_table_iter_init (&iter, self->bound_cells);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    {
      GtkWidget *root = key;
      Cell *cell = cell_get (root);
      if (cell && cell->column == COL_NAME)
        cell_update_classes (cell, root, cell_get_info (cell));
    }
  return G_SOURCE_REMOVE;
}

static void
schedule_cut_refresh (DoryBrowser *self)
{
  if (!self->cut_refresh_idle)
    self->cut_refresh_idle = g_idle_add (refresh_cut_idle, self);
}

static void
on_clipboard_changed (GdkClipboard *clipboard, gpointer user_data)
{
  schedule_cut_refresh (DORY_BROWSER (user_data));
}

/* ------------------------------------------------------------------ */
/* Sorting                                                              */
/* ------------------------------------------------------------------ */

static const char *
info_collate_key (GFileInfo *info)
{
  const char *key = g_file_info_get_attribute_string (info, ATTR_COLLATE_KEY);

  if (!key)
    {
      g_autofree char *k = g_utf8_collate_key_for_filename (g_file_info_get_display_name (info), -1);
      g_file_info_set_attribute_string (info, ATTR_COLLATE_KEY, k);
      key = g_file_info_get_attribute_string (info, ATTR_COLLATE_KEY);
    }
  return key;
}

static int
compare_names (GFileInfo *a, GFileInfo *b)
{
  return strcmp (info_collate_key (a), info_collate_key (b));
}

static int
compare_strings_then_name (const char *sa, const char *sb, GFileInfo *a, GFileInfo *b)
{
  int r = g_strcmp0 (sa, sb);
  return r != 0 ? r : compare_names (a, b);
}

static int
sort_dirs_first (gconstpointer pa, gconstpointer pb, gpointer user_data)
{
  gboolean da = dory_info_is_dir (G_FILE_INFO ((gpointer) pa));
  gboolean db = dory_info_is_dir (G_FILE_INFO ((gpointer) pb));

  return (int) db - (int) da;
}

static int
sort_column (gconstpointer pa, gconstpointer pb, gpointer user_data)
{
  GFileInfo *a = G_FILE_INFO ((gpointer) pa);
  GFileInfo *b = G_FILE_INFO ((gpointer) pb);
  ColumnId column = GPOINTER_TO_INT (user_data);

  switch (column)
    {
    case COL_SIZE:
      {
        gint64 sa = dory_info_is_dir (a) ? -1 : (gint64) g_file_info_get_attribute_uint64 (a, G_FILE_ATTRIBUTE_STANDARD_SIZE);
        gint64 sb = dory_info_is_dir (b) ? -1 : (gint64) g_file_info_get_attribute_uint64 (b, G_FILE_ATTRIBUTE_STANDARD_SIZE);
        if (sa != sb)
          return sa < sb ? -1 : 1;
        return compare_names (a, b);
      }

    case COL_TYPE:
      {
        const char *ta = g_file_info_get_attribute_string (a, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
        const char *tb = g_file_info_get_attribute_string (b, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
        return compare_strings_then_name (ta, tb, a, b);
      }

    case COL_MODIFIED:
      {
        guint64 ma = g_file_info_get_attribute_uint64 (a, G_FILE_ATTRIBUTE_TIME_MODIFIED);
        guint64 mb = g_file_info_get_attribute_uint64 (b, G_FILE_ATTRIBUTE_TIME_MODIFIED);
        if (ma == mb)
          {
            ma = g_file_info_get_attribute_uint32 (a, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC);
            mb = g_file_info_get_attribute_uint32 (b, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC);
          }
        if (ma != mb)
          return ma < mb ? -1 : 1;
        return compare_names (a, b);
      }

    case COL_LOCATION:
      {
        g_autofree char *la = info_parent_display_path (a);
        g_autofree char *lb = info_parent_display_path (b);
        return compare_strings_then_name (la, lb, a, b);
      }

    case COL_ORIG_LOCATION:
      return compare_strings_then_name (g_file_info_get_attribute_string (a, DORY_ATTR_TRASH_ORIG_PATH),
                                        g_file_info_get_attribute_string (b, DORY_ATTR_TRASH_ORIG_PATH),
                                        a, b);

    case COL_DELETED:
      /* ISO 8601 strings sort chronologically. */
      return compare_strings_then_name (g_file_info_get_attribute_string (a, DORY_ATTR_TRASH_DELETION_DATE),
                                        g_file_info_get_attribute_string (b, DORY_ATTR_TRASH_DELETION_DATE),
                                        a, b);

    case COL_NAME:
    case N_COLUMNS:
    default:
      return compare_names (a, b);
    }
}

static ColumnId
column_from_id (const char *id)
{
  for (int i = 0; i < N_COLUMNS; i++)
    if (g_strcmp0 (column_ids[i], id) == 0)
      return (ColumnId) i;
  return COL_NAME;
}

static gboolean
column_is_common (ColumnId column)
{
  return column <= COL_MODIFIED;
}

static void
on_sorter_changed (GtkSorter *sorter, GtkSorterChange change, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GtkColumnViewSorter *cvs = GTK_COLUMN_VIEW_SORTER (sorter);
  GtkColumnViewColumn *col = gtk_column_view_sorter_get_primary_sort_column (cvs);
  const char *id = col ? gtk_column_view_column_get_id (col) : "name";
  gboolean desc = col && gtk_column_view_sorter_get_primary_sort_order (cvs) == GTK_SORT_DESCENDING;

  if (g_strcmp0 (id, self->sort_column) != 0)
    {
      g_free (self->sort_column);
      self->sort_column = g_strdup (id ? id : "name");
      g_object_notify_by_pspec (G_OBJECT (self), props[PROP_SORT_COLUMN]);
    }
  if (desc != self->sort_descending)
    {
      self->sort_descending = desc;
      g_object_notify_by_pspec (G_OBJECT (self), props[PROP_SORT_DESCENDING]);
    }

  if (column_is_common (column_from_id (self->sort_column)))
    {
      dory_settings_set_string (DORY_SETTING_SORT_COLUMN, self->sort_column);
      dory_settings_set_bool (DORY_SETTING_SORT_DESCENDING, self->sort_descending);
    }
}

void
dory_browser_set_sort (DoryBrowser *self, const char *column, gboolean descending)
{
  g_return_if_fail (DORY_IS_BROWSER (self));

  ColumnId id = column_from_id (column);
  gtk_column_view_sort_by_column (self->column_view, self->columns[id],
                                  descending ? GTK_SORT_DESCENDING : GTK_SORT_ASCENDING);
}

const char *
dory_browser_get_sort_column (DoryBrowser *self)
{
  g_return_val_if_fail (DORY_IS_BROWSER (self), "name");
  return self->sort_column;
}

gboolean
dory_browser_get_sort_descending (DoryBrowser *self)
{
  g_return_val_if_fail (DORY_IS_BROWSER (self), FALSE);
  return self->sort_descending;
}

/* ------------------------------------------------------------------ */
/* Filters                                                              */
/* ------------------------------------------------------------------ */

static gboolean
filter_hidden (gpointer item, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GFileInfo *info = G_FILE_INFO (item);

  if (self->show_hidden || self->kind != DORY_BROWSER_DIRECTORY)
    return TRUE;
  return !g_file_info_get_attribute_boolean (info, G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN)
         && !g_file_info_get_attribute_boolean (info, G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP);
}

static gboolean
filter_text (gpointer item, gpointer user_data)
{
  DoryBrowser *self = user_data;

  if (!self->filter_casefold)
    return TRUE;
  g_autofree char *name = g_utf8_casefold (g_file_info_get_display_name (G_FILE_INFO (item)), -1);
  return strstr (name, self->filter_casefold) != NULL;
}

static gboolean
filter_extra (gpointer item, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GFileInfo *info = G_FILE_INFO (item);

  if (!self->extra_filter || dory_info_is_dir (info))
    return TRUE;
  return gtk_filter_match (self->extra_filter, item);
}

/* ------------------------------------------------------------------ */
/* Selection helpers                                                    */
/* ------------------------------------------------------------------ */

static GFileInfo *
info_at (DoryBrowser *self, guint position)
{
  gpointer item = g_list_model_get_item (G_LIST_MODEL (self->sort_model), position);
  return item ? G_FILE_INFO (item) : NULL; /* transfer full */
}

/* Whether the keyboard focus is @widget or inside it. */
static gboolean
focus_is_inside (DoryBrowser *self, GtkWidget *widget)
{
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  GtkWidget *focus = root ? gtk_root_get_focus (root) : NULL;

  return focus && (focus == widget || gtk_widget_is_ancestor (focus, widget));
}

static GtkWidget *
active_view (DoryBrowser *self)
{
  return self->view_mode == DORY_VIEW_GRID ? GTK_WIDGET (self->grid_view)
                                           : GTK_WIDGET (self->column_view);
}

static void
scroll_to (DoryBrowser *self, guint position, gboolean select, gboolean focus)
{
  GtkListScrollFlags flags = GTK_LIST_SCROLL_NONE;

  if (focus)
    flags |= GTK_LIST_SCROLL_FOCUS;
  if (select)
    flags |= GTK_LIST_SCROLL_SELECT;
  if (self->view_mode == DORY_VIEW_GRID)
    gtk_grid_view_scroll_to (self->grid_view, position, flags, NULL);
  else
    gtk_column_view_scroll_to (self->column_view, position, NULL, flags, NULL);
}

/* Find the item under (x, y) of @view.  Returns its position or
 * GTK_INVALID_LIST_POSITION; *on_header is set when the point is on the
 * column view header. */
static guint
position_at (DoryBrowser *self, GtkWidget *view, double x, double y, gboolean *on_header)
{
  GtkWidget *w = gtk_widget_pick (view, x, y, GTK_PICK_DEFAULT);

  if (on_header)
    *on_header = FALSE;
  for (; w && w != view; w = gtk_widget_get_parent (w))
    {
      GtkListItem *item = widget_get_list_item (w);
      if (item)
        return gtk_list_item_get_position (item);
      if (on_header && g_strcmp0 (gtk_widget_get_css_name (w), "header") == 0)
        *on_header = TRUE;
    }
  return GTK_INVALID_LIST_POSITION;
}

/* ------------------------------------------------------------------ */
/* Status bar                                                           */
/* ------------------------------------------------------------------ */

typedef struct
{
  DoryBrowser *self;     /* valid while the cancellable is not cancelled */
  GCancellable *cancel;
  GFileEnumerator *enumerator;
  char *name;
  gboolean show_hidden;
  guint64 count;
} CountData;

static void
count_data_free (CountData *data)
{
  g_clear_object (&data->cancel);
  g_clear_object (&data->enumerator);
  g_free (data->name);
  g_free (data);
}

static void update_status_now (DoryBrowser *self);

static void
count_next_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
  CountData *data = user_data;
  g_autoptr (GError) error = NULL;
  GList *infos = g_file_enumerator_next_files_finish (G_FILE_ENUMERATOR (source), result, &error);

  if (g_cancellable_is_cancelled (data->cancel))
    {
      g_list_free_full (infos, g_object_unref);
      count_data_free (data);
      return;
    }

  if (infos)
    {
      for (GList *l = infos; l; l = l->next)
        {
          GFileInfo *info = l->data;
          if (data->show_hidden
              || (!g_file_info_get_is_hidden (info) && !g_file_info_get_is_backup (info)))
            data->count++;
        }
      g_list_free_full (infos, g_object_unref);
      g_file_enumerator_next_files_async (data->enumerator, 256, G_PRIORITY_LOW,
                                          data->cancel, count_next_ready, data);
      return;
    }

  DoryBrowser *self = data->self;
  g_autofree char *items = dory_format_item_count (data->count);
  g_free (self->count_text);
  if (error)
    self->count_text = g_strdup_printf ("“%s” selected", data->name);
  else
    self->count_text = g_strdup_printf ("“%s” selected (containing %s)", data->name, items);
  gtk_label_set_text (GTK_LABEL (self->status_label), self->count_text);
  count_data_free (data);
}

static void
count_enumerate_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
  CountData *data = user_data;
  g_autoptr (GError) error = NULL;
  GFileEnumerator *enumerator = g_file_enumerate_children_finish (G_FILE (source), result, &error);

  if (g_cancellable_is_cancelled (data->cancel))
    {
      g_clear_object (&enumerator);
      count_data_free (data);
      return;
    }
  if (!enumerator)
    {
      DoryBrowser *self = data->self;
      g_free (self->count_text);
      self->count_text = g_strdup_printf ("“%s” selected", data->name);
      gtk_label_set_text (GTK_LABEL (self->status_label), self->count_text);
      count_data_free (data);
      return;
    }
  data->enumerator = enumerator;
  g_file_enumerator_next_files_async (enumerator, 256, G_PRIORITY_LOW, data->cancel,
                                      count_next_ready, data);
}

static void
start_folder_count (DoryBrowser *self, GFileInfo *info)
{
  GFile *file = dory_info_get_file (info);
  CountData *data;

  if (!file)
    return;
  data = g_new0 (CountData, 1);
  data->self = self;
  data->cancel = g_object_ref (self->status_cancel);
  data->name = g_strdup (g_file_info_get_display_name (info));
  data->show_hidden = self->show_hidden;
  g_file_enumerate_children_async (file,
                                   G_FILE_ATTRIBUTE_STANDARD_NAME ","
                                   G_FILE_ATTRIBUTE_STANDARD_IS_HIDDEN ","
                                   G_FILE_ATTRIBUTE_STANDARD_IS_BACKUP,
                                   G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, G_PRIORITY_LOW,
                                   data->cancel, count_enumerate_ready, data);
}

static void
update_status_now (DoryBrowser *self)
{
  GListModel *model = G_LIST_MODEL (self->sort_model);
  guint n_items = g_list_model_get_n_items (model);
  g_autoptr (GtkBitset) selected = gtk_selection_model_get_selection (self->selection);
  guint64 n_selected = gtk_bitset_get_size (selected);
  g_autoptr (GString) text = g_string_new (NULL);

  g_cancellable_cancel (self->status_cancel);
  g_clear_object (&self->status_cancel);
  self->status_cancel = g_cancellable_new ();
  g_clear_pointer (&self->count_text, g_free);

  if (n_selected == 0)
    {
      g_autofree char *items = dory_format_item_count (n_items);
      g_string_append (text, items);
      if (self->kind == DORY_BROWSER_DIRECTORY && self->free_space_known)
        {
          g_autofree char *free_str = g_format_size (self->free_space);
          g_string_append_printf (text, ", Free space: %s", free_str);
        }
      if (self->dir_list && gtk_directory_list_is_loading (self->dir_list))
        g_string_append (text, " (loading…)");
    }
  else if (n_selected == 1)
    {
      guint pos = gtk_bitset_get_nth (selected, 0);
      g_autoptr (GFileInfo) info = info_at (self, pos);

      if (info && dory_info_is_dir (info))
        {
          g_string_append_printf (text, "“%s” selected", g_file_info_get_display_name (info));
          start_folder_count (self, info);
        }
      else if (info)
        {
          g_autofree char *size = g_format_size ((guint64) g_file_info_get_size (info));
          g_string_append_printf (text, "“%s” selected (%s)",
                                  g_file_info_get_display_name (info), size);
        }
    }
  else
    {
      GtkBitsetIter iter;
      guint pos;
      guint64 total = 0, n_files = 0, n_dirs = 0;

      for (gboolean ok = gtk_bitset_iter_init_first (&iter, selected, &pos); ok;
           ok = gtk_bitset_iter_next (&iter, &pos))
        {
          g_autoptr (GFileInfo) info = info_at (self, pos);
          if (!info)
            continue;
          if (dory_info_is_dir (info))
            n_dirs++;
          else
            {
              n_files++;
              total += (guint64) g_file_info_get_size (info);
            }
        }
      g_autofree char *items = dory_format_item_count (n_selected);
      g_string_append_printf (text, "%s selected", items);
      if (n_files > 0)
        {
          g_autofree char *size = g_format_size (total);
          if (n_dirs > 0)
            g_string_append_printf (text, " (%s in %" G_GUINT64_FORMAT " %s)", size, n_files,
                                    n_files == 1 ? "file" : "files");
          else
            g_string_append_printf (text, " (%s)", size);
        }
    }

  gtk_label_set_text (GTK_LABEL (self->status_label), text->str);
}

static gboolean
status_idle_cb (gpointer user_data)
{
  DoryBrowser *self = user_data;

  self->status_idle = 0;
  update_status_now (self);
  return G_SOURCE_REMOVE;
}

static void
schedule_status (DoryBrowser *self)
{
  if (!self->status_idle)
    self->status_idle = g_idle_add_full (G_PRIORITY_LOW, status_idle_cb, self, NULL);
}

static void
free_space_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GFileInfo) info = g_file_query_filesystem_info_finish (G_FILE (source), result, &error);

  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;

  DoryBrowser *self = user_data;
  if (info && g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE))
    {
      self->free_space = g_file_info_get_attribute_uint64 (info, G_FILE_ATTRIBUTE_FILESYSTEM_FREE);
      self->free_space_known = TRUE;
    }
  else
    self->free_space_known = FALSE;
  schedule_status (self);
}

static void
refresh_free_space (DoryBrowser *self)
{
  g_cancellable_cancel (self->free_cancel);
  g_clear_object (&self->free_cancel);
  if (!self->dir)
    {
      self->free_space_known = FALSE;
      return;
    }
  self->free_cancel = g_cancellable_new ();
  g_file_query_filesystem_info_async (self->dir, G_FILE_ATTRIBUTE_FILESYSTEM_FREE,
                                      G_PRIORITY_LOW, self->free_cancel,
                                      free_space_ready, self);
}

/* ------------------------------------------------------------------ */
/* Placeholder ("Folder is empty", errors)                              */
/* ------------------------------------------------------------------ */

static void
update_placeholder (DoryBrowser *self)
{
  guint n = g_list_model_get_n_items (G_LIST_MODEL (self->sort_model));
  const GError *error = self->dir_list ? gtk_directory_list_get_error (self->dir_list) : NULL;
  gboolean loading = self->dir_list && gtk_directory_list_is_loading (self->dir_list);
  const char *text = NULL;
  g_autofree char *owned = NULL;

  if (error && n == 0)
    text = owned = g_strdup_printf ("Could not read this folder: %s", error->message);
  else if (n == 0 && !loading)
    {
      if (self->filter_casefold)
        text = "No matching items";
      else if (self->kind == DORY_BROWSER_TRASH)
        text = "Trash is empty";
      else if (self->kind == DORY_BROWSER_SEARCH)
        text = "No results";
      else
        text = "Folder is empty";
    }

  gtk_label_set_text (GTK_LABEL (self->placeholder), text ? text : "");
  gtk_widget_set_visible (self->placeholder, text != NULL);
}

/* ------------------------------------------------------------------ */
/* Pending selection                                                    */
/* ------------------------------------------------------------------ */

static void
clear_pending (DoryBrowser *self)
{
  g_hash_table_remove_all (self->pending);
  g_clear_handle_id (&self->pending_timeout, g_source_remove);
  g_clear_handle_id (&self->pending_idle, g_source_remove);
}

static void
check_pending (DoryBrowser *self, guint position, guint n_added)
{
  if (g_hash_table_size (self->pending) == 0)
    return;

  for (guint i = position; i < position + n_added; i++)
    {
      g_autoptr (GFileInfo) info = info_at (self, i);
      GFile *file = info ? dory_info_get_file (info) : NULL;

      if (!file || !g_hash_table_remove (self->pending, file))
        continue;

      gtk_selection_model_select_item (self->selection, i, !self->pending_cleared);
      self->pending_cleared = TRUE;
      if (!self->pending_scrolled)
        {
          self->pending_scrolled = TRUE;
          scroll_to (self, i, FALSE, TRUE);
        }
      if (g_hash_table_size (self->pending) == 0)
        {
          clear_pending (self);
          return;
        }
    }
}

/* Selecting from inside an items-changed emission is unsafe: the selection
 * model and the views may not have seen the change yet.  Look again from
 * an idle instead. */
static gboolean
pending_idle_cb (gpointer user_data)
{
  DoryBrowser *self = user_data;

  self->pending_idle = 0;
  check_pending (self, 0, g_list_model_get_n_items (G_LIST_MODEL (self->sort_model)));
  return G_SOURCE_REMOVE;
}

static gboolean
pending_timeout_cb (gpointer user_data)
{
  DoryBrowser *self = user_data;

  self->pending_timeout = 0;
  g_hash_table_remove_all (self->pending);
  return G_SOURCE_REMOVE;
}

void
dory_browser_select_files (DoryBrowser *self, GList *files)
{
  g_return_if_fail (DORY_IS_BROWSER (self));

  clear_pending (self);
  for (GList *l = files; l; l = l->next)
    if (G_IS_FILE (l->data))
      g_hash_table_add (self->pending, g_object_ref (l->data));
  if (g_hash_table_size (self->pending) == 0)
    return;

  self->pending_cleared = FALSE;
  self->pending_scrolled = FALSE;
  /* Files may appear a little later (directory monitor). */
  self->pending_timeout = g_timeout_add_seconds (5, pending_timeout_cb, self);
  check_pending (self, 0, g_list_model_get_n_items (G_LIST_MODEL (self->sort_model)));
}

/* ------------------------------------------------------------------ */
/* Model change handlers                                                */
/* ------------------------------------------------------------------ */

static gboolean
items_changed_idle_cb (gpointer user_data)
{
  DoryBrowser *self = user_data;

  self->items_changed_idle = 0;
  update_placeholder (self);
  g_signal_emit (self, signals[SIG_ITEMS_CHANGED], 0);
  return G_SOURCE_REMOVE;
}

static void
on_sorted_items_changed (GListModel *model, guint position, guint removed, guint added,
                         gpointer user_data)
{
  DoryBrowser *self = user_data;

  if (added > 0 && g_hash_table_size (self->pending) > 0 && !self->pending_idle)
    self->pending_idle = g_idle_add (pending_idle_cb, self);
  schedule_status (self);
  if (!self->items_changed_idle)
    self->items_changed_idle = g_idle_add_full (G_PRIORITY_LOW, items_changed_idle_cb, self, NULL);
}

static void
on_loading_changed (GtkDirectoryList *list, GParamSpec *pspec, gpointer user_data)
{
  DoryBrowser *self = user_data;

  if (!gtk_directory_list_is_loading (list))
    refresh_free_space (self);
  schedule_status (self);
  if (!self->items_changed_idle)
    self->items_changed_idle = g_idle_add_full (G_PRIORITY_LOW, items_changed_idle_cb, self, NULL);
}

static void
enforce_dirs_only (DoryBrowser *self)
{
  g_autoptr (GtkBitset) selected = gtk_selection_model_get_selection (self->selection);
  GtkBitsetIter iter;
  guint pos;
  g_autoptr (GArray) drop = g_array_new (FALSE, FALSE, sizeof (guint));

  for (gboolean ok = gtk_bitset_iter_init_first (&iter, selected, &pos); ok;
       ok = gtk_bitset_iter_next (&iter, &pos))
    {
      g_autoptr (GFileInfo) info = info_at (self, pos);
      if (info && !dory_info_is_dir (info))
        g_array_append_val (drop, pos);
    }
  for (guint i = 0; i < drop->len; i++)
    gtk_selection_model_unselect_item (self->selection, g_array_index (drop, guint, i));
}

static void
on_selection_changed (GtkSelectionModel *model, guint position, guint n_items, gpointer user_data)
{
  DoryBrowser *self = user_data;

  if (self->dirs_only)
    enforce_dirs_only (self);
  schedule_status (self);
  g_signal_emit (self, signals[SIG_SELECTION_CHANGED], 0);
}

static void
build_selection_model (DoryBrowser *self)
{
  if (self->selection)
    {
      g_signal_handlers_disconnect_by_data (self->selection, self);
      g_clear_object (&self->selection);
    }

  if (self->single)
    {
      GtkSingleSelection *single = gtk_single_selection_new (g_object_ref (G_LIST_MODEL (self->sort_model)));
      gtk_single_selection_set_autoselect (single, FALSE);
      gtk_single_selection_set_can_unselect (single, TRUE);
      self->selection = GTK_SELECTION_MODEL (single);
    }
  else
    self->selection = GTK_SELECTION_MODEL (gtk_multi_selection_new (g_object_ref (G_LIST_MODEL (self->sort_model))));

  g_signal_connect (self->selection, "selection-changed", G_CALLBACK (on_selection_changed), self);
  gtk_column_view_set_model (self->column_view, self->selection);
  gtk_grid_view_set_model (self->grid_view, self->selection);
}

static void
clear_dir_monitor (DoryBrowser *self)
{
  if (self->dir_monitor)
    {
      g_signal_handlers_disconnect_by_data (self->dir_monitor, self);
      g_file_monitor_cancel (self->dir_monitor);
      g_clear_object (&self->dir_monitor);
    }
  g_clear_handle_id (&self->changed_timeout, g_source_remove);
  if (self->changed_cancel)
    g_cancellable_cancel (self->changed_cancel);
  g_clear_object (&self->changed_cancel);
  if (self->changed_files)
    g_hash_table_remove_all (self->changed_files);
}

typedef struct
{
  DoryBrowser *self;          /* not a ref: valid while cancellable is not cancelled */
  GCancellable *cancellable;
  GFileInfo *info;            /* the listed item, updated in place */
} Refresh;

static void
refresh_free (Refresh *r)
{
  g_object_unref (r->cancellable);
  g_object_unref (r->info);
  g_free (r);
}

static void
on_changed_info (GObject *source, GAsyncResult *result, gpointer user_data)
{
  Refresh *r = user_data;
  g_autoptr (GFileInfo) fresh = g_file_query_info_finish (G_FILE (source), result, NULL);
  DoryBrowser *self = r->self;

  /* NULL: gone again, and the listing removes it itself. */
  if (fresh == NULL || g_cancellable_is_cancelled (r->cancellable))
    {
      refresh_free (r);
      return;
    }

  /* copy_into() clears the target first: keep the item's GFile, which
   * GtkDirectoryList set; the cached collate key is rebuilt on demand. */
  g_autoptr (GFile) file = g_object_ref (dory_info_get_file (r->info));
  g_file_info_copy_into (fresh, r->info);
  dory_info_set_file (r->info, file);

  /* Rebind the visible cells that show it (GtkDirectoryList cannot say
   * an item changed). */
  gboolean selected = FALSE;
  g_autoptr (GPtrArray) roots = g_hash_table_get_keys_as_ptr_array (self->bound_cells);
  for (guint i = 0; i < roots->len; i++)
    {
      Cell *cell = cell_get (g_ptr_array_index (roots, i));
      if (!cell || cell_get_info (cell) != r->info)
        continue;
      if (cell->thumb_cancel)
        g_cancellable_cancel (cell->thumb_cancel);
      cell_bind (NULL, G_OBJECT (cell->item), self);
      selected |= gtk_list_item_get_selected (cell->item);
    }

  if (g_strcmp0 (self->sort_column, "name") != 0)
    {
      GtkSorter *sorter = gtk_sort_list_model_get_sorter (self->sort_model);
      if (sorter)
        gtk_sorter_changed (sorter, GTK_SORTER_CHANGE_DIFFERENT);
    }
  schedule_status (self);
  if (selected)
    g_signal_emit (self, signals[SIG_SELECTION_CHANGED], 0);   /* the preview */
  refresh_free (r);
}

static gboolean
flush_changed_cb (gpointer user_data)
{
  DoryBrowser *self = user_data;

  self->changed_timeout = 0;
  if (!self->dir_list)
    return G_SOURCE_REMOVE;
  if (!self->changed_cancel)
    self->changed_cancel = g_cancellable_new ();

  /* One pass over the listing for the whole batch. */
  GListModel *model = G_LIST_MODEL (self->dir_list);
  guint n = g_list_model_get_n_items (model);
  for (guint i = 0; i < n && g_hash_table_size (self->changed_files) > 0; i++)
    {
      g_autoptr (GFileInfo) info = g_list_model_get_item (model, i);
      GFile *file = dory_info_get_file (info);
      if (!file || !g_hash_table_remove (self->changed_files, file))
        continue;

      Refresh *r = g_new0 (Refresh, 1);
      r->self = self;
      r->cancellable = g_object_ref (self->changed_cancel);
      r->info = g_object_ref (info);
      g_file_query_info_async (file, DORY_FILE_ATTRIBUTES, G_FILE_QUERY_INFO_NONE,
                               G_PRIORITY_LOW, r->cancellable, on_changed_info, r);
    }
  /* Not listed (yet): the listing adds those with fresh info itself. */
  g_hash_table_remove_all (self->changed_files);
  return G_SOURCE_REMOVE;
}

static void
set_source (DoryBrowser *self, GListModel *source)
{
  clear_dir_monitor (self);
  if (self->dir_list)
    {
      g_signal_handlers_disconnect_by_data (self->dir_list, self);
      g_clear_object (&self->dir_list);
    }
  g_set_object (&self->source, source);
  gtk_filter_list_model_set_model (self->filter_model, source);
}

static void
update_columns (DoryBrowser *self)
{
  gtk_column_view_column_set_visible (self->columns[COL_LOCATION], self->kind == DORY_BROWSER_SEARCH);
  gtk_column_view_column_set_visible (self->columns[COL_ORIG_LOCATION], self->kind == DORY_BROWSER_TRASH);
  gtk_column_view_column_set_visible (self->columns[COL_DELETED], self->kind == DORY_BROWSER_TRASH);
  gtk_column_view_column_set_visible (self->columns[COL_MODIFIED], self->kind != DORY_BROWSER_TRASH);

  /* A sort on a column that is not shown falls back to the saved one. */
  ColumnId sorted = column_from_id (self->sort_column);
  if (!gtk_column_view_column_get_visible (self->columns[sorted]))
    dory_browser_set_sort (self,
                           dory_settings_get_string (DORY_SETTING_SORT_COLUMN),
                           dory_settings_get_bool (DORY_SETTING_SORT_DESCENDING));
}

static void
scroll_to_top (DoryBrowser *self)
{
  GtkAdjustment *adj;

  adj = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->list_scroll));
  gtk_adjustment_set_value (adj, gtk_adjustment_get_lower (adj));
  adj = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (self->grid_scroll));
  gtk_adjustment_set_value (adj, gtk_adjustment_get_lower (adj));
}

/* ------------------------------------------------------------------ */
/* Badges                                                               */
/* ------------------------------------------------------------------ */

#define BADGE_DELAY 700   /* ms after a change before git is asked again */

static const char *const badge_settings[DORY_N_BADGES] = {
  [DORY_BADGE_GIT_STATUS] = DORY_SETTING_SHOW_GIT_STATUS,
  [DORY_BADGE_GIT_REPOS]  = DORY_SETTING_SHOW_GIT_REPOS,
  [DORY_BADGE_MOUNTS]     = DORY_SETTING_SHOW_MOUNTS,
};

static void schedule_badges (DoryBrowser *self);

static void
update_git_label (DoryBrowser *self)
{
  DoryGitStatus *status = self->git_status;

  if (self->git_label == NULL)
    return;
  if (status == NULL || self->kind != DORY_BROWSER_DIRECTORY
      || !self->show_badge[DORY_BADGE_GIT_STATUS])
    {
      gtk_widget_set_visible (self->git_label, FALSE);
      return;
    }

  GString *text = g_string_new ("Git: ");
  const char *branch = dory_git_status_get_branch (status);
  guint changed = dory_git_status_get_n_changed (status);
  int ahead, behind;

  g_string_append (text, *branch ? branch : "no branch");
  if (changed > 0)
    g_string_append_printf (text, ", %u changed", changed);
  dory_git_status_get_ahead_behind (status, &ahead, &behind);
  if (ahead > 0)
    g_string_append_printf (text, " ↑%d", ahead);
  if (behind > 0)
    g_string_append_printf (text, " ↓%d", behind);
  gtk_label_set_text (GTK_LABEL (self->git_label), text->str);
  gtk_widget_set_visible (self->git_label, TRUE);
  g_string_free (text, TRUE);
}

static void
clear_git_monitor (DoryBrowser *self)
{
  if (self->git_monitor)
    {
      g_signal_handlers_disconnect_by_data (self->git_monitor, self);
      g_file_monitor_cancel (self->git_monitor);
      g_clear_object (&self->git_monitor);
    }
  g_clear_pointer (&self->git_monitor_dir, g_free);
}

static gboolean
is_git_state_file (GFile *file)
{
  g_autofree char *name = file ? g_file_get_basename (file) : NULL;

  return g_strcmp0 (name, "index") == 0 || g_strcmp0 (name, "HEAD") == 0;
}

/* Staging, committing and switching branches change these, not the
 * folder shown. */
static void
on_git_dir_changed (GFileMonitor      *monitor,
                    GFile             *file,
                    GFile             *other,
                    GFileMonitorEvent  event,
                    gpointer           user_data)
{
  if (is_git_state_file (file) || is_git_state_file (other))
    schedule_badges (user_data);
}

static void
watch_git_dir (DoryBrowser *self, const char *git_dir)
{
  if (g_strcmp0 (git_dir, self->git_monitor_dir) == 0)
    return;
  clear_git_monitor (self);
  if (git_dir == NULL)
    return;

  g_autoptr (GFile) dir = g_file_new_for_path (git_dir);
  self->git_monitor = g_file_monitor_directory (dir, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
  if (self->git_monitor)
    g_signal_connect (self->git_monitor, "changed", G_CALLBACK (on_git_dir_changed), self);
  self->git_monitor_dir = g_strdup (git_dir);
}

static void
on_git_status_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GError) error = NULL;
  DoryGitStatus *status = dory_git_status_finish (result, &error);

  /* Cancelled: the browser may be gone. */
  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;

  DoryBrowser *self = user_data;
  g_clear_pointer (&self->git_status, dory_git_status_free);
  self->git_status = status;
  watch_git_dir (self, status ? dory_git_status_get_git_dir (status) : NULL);
  refresh_cell_badges (self);
  update_git_label (self);
}

static void
on_git_repos_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GError) error = NULL;
  GHashTable *repos = dory_git_find_repos_finish (result, &error);

  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;

  DoryBrowser *self = user_data;
  g_clear_pointer (&self->git_repos, g_hash_table_unref);
  self->git_repos = repos;   /* NULL when the folder cannot be read */
  refresh_cell_badges (self);
}

/* Asks git about the folder shown; the results of a folder shown before
 * are dropped at once, those of this one stay until the new ones come. */
static void
refresh_badges (DoryBrowser *self)
{
  GFile *dir = self->kind == DORY_BROWSER_DIRECTORY ? self->dir : NULL;
  gboolean want_status = dir && self->show_badge[DORY_BADGE_GIT_STATUS];
  gboolean want_repos = dir && self->show_badge[DORY_BADGE_GIT_REPOS];

  g_clear_handle_id (&self->badge_timeout, g_source_remove);
  if (self->badge_cancel)
    {
      g_cancellable_cancel (self->badge_cancel);
      g_clear_object (&self->badge_cancel);
    }

  if (dir == NULL || self->badge_dir == NULL || !g_file_equal (dir, self->badge_dir))
    {
      g_clear_pointer (&self->git_status, dory_git_status_free);
      g_clear_pointer (&self->git_repos, g_hash_table_unref);
      clear_git_monitor (self);
      g_set_object (&self->badge_dir, dir);
    }
  if (!want_status)
    {
      g_clear_pointer (&self->git_status, dory_git_status_free);
      clear_git_monitor (self);
    }
  if (!want_repos)
    g_clear_pointer (&self->git_repos, g_hash_table_unref);
  refresh_cell_badges (self);
  update_git_label (self);

  if (!want_status && !want_repos)
    return;
  self->badge_cancel = g_cancellable_new ();
  if (want_status)
    dory_git_status_async (dir, self->badge_cancel, on_git_status_done, self);
  if (want_repos)
    dory_git_find_repos_async (dir, self->badge_cancel, on_git_repos_done, self);
}

static gboolean
badge_timeout_cb (gpointer data)
{
  DoryBrowser *self = data;

  self->badge_timeout = 0;
  refresh_badges (self);
  return G_SOURCE_REMOVE;
}

/* After a change in the folder or the repository: not at once, as one
 * change tends to come with more. */
static void
schedule_badges (DoryBrowser *self)
{
  if (!self->show_badge[DORY_BADGE_GIT_STATUS] && !self->show_badge[DORY_BADGE_GIT_REPOS])
    return;
  if (self->badge_timeout == 0)
    self->badge_timeout = g_timeout_add (BADGE_DELAY, badge_timeout_cb, self);
}

static gboolean
mounts_idle_cb (gpointer data)
{
  DoryBrowser *self = data;

  self->mounts_idle = 0;
  refresh_cell_badges (self);
  return G_SOURCE_REMOVE;
}

/* In an idle: the mount table in util.c is dropped by a handler of the
 * same signal, which may run after this one. */
static void
on_mounts_changed (GUnixMountMonitor *monitor, gpointer user_data)
{
  DoryBrowser *self = user_data;

  if (self->mounts_idle == 0)
    self->mounts_idle = g_idle_add (mounts_idle_cb, self);
}

static void
on_icon_theme_changed (GtkIconTheme *theme, gpointer user_data)
{
  refresh_cell_badges (DORY_BROWSER (user_data));
}

void
dory_browser_set_show_badge (DoryBrowser *self, DoryBadge badge, gboolean show)
{
  g_return_if_fail (DORY_IS_BROWSER (self));
  g_return_if_fail (badge < DORY_N_BADGES);

  show = !!show;
  if (show == self->show_badge[badge])
    return;
  self->show_badge[badge] = show;
  dory_settings_set_bool (badge_settings[badge], show);
  if (badge == DORY_BADGE_MOUNTS)
    refresh_cell_badges (self);
  else
    refresh_badges (self);
}

gboolean
dory_browser_get_show_badge (DoryBrowser *self, DoryBadge badge)
{
  g_return_val_if_fail (DORY_IS_BROWSER (self), FALSE);
  g_return_val_if_fail (badge < DORY_N_BADGES, FALSE);
  return self->show_badge[badge];
}

/* The listing follows its folder's entries; this catches the folder
 * itself going away (deleted, or its file system unmounted). */
static void
on_dir_monitor_changed (GFileMonitor      *monitor,
                        GFile             *file,
                        GFile             *other,
                        GFileMonitorEvent  event,
                        gpointer           user_data)
{
  DoryBrowser *self = user_data;
  GFile *dir = self->dir_list ? gtk_directory_list_get_file (self->dir_list) : NULL;

  if (!dir)
    return;
  if (g_file_equal (file, dir))
    {
      if (event != G_FILE_MONITOR_EVENT_DELETED && event != G_FILE_MONITOR_EVENT_UNMOUNTED)
        return;
      clear_dir_monitor (self);   /* once is enough */
      g_signal_emit (self, signals[SIG_LOCATION_GONE], 0);
      return;
    }

  schedule_badges (self);
  switch (event)
    {
    case G_FILE_MONITOR_EVENT_CHANGED:
    case G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT:
    case G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED:
      g_hash_table_add (self->changed_files, g_object_ref (file));
      if (!self->changed_timeout)
        self->changed_timeout = g_timeout_add (CHANGED_DELAY, flush_changed_cb, self);
      break;
    default:
      break;
    }
}

static void
load_directory (DoryBrowser *self, GFile *dir)
{
  GtkDirectoryList *list = gtk_directory_list_new (DORY_FILE_ATTRIBUTES, dir);

  gtk_directory_list_set_monitored (list, TRUE);
  set_source (self, G_LIST_MODEL (list));
  self->dir_list = list; /* takes the reference */
  /* No error check: a folder that cannot be watched still lists. */
  self->dir_monitor = g_file_monitor_directory (dir, G_FILE_MONITOR_NONE, NULL, NULL);
  if (self->dir_monitor)
    g_signal_connect (self->dir_monitor, "changed", G_CALLBACK (on_dir_monitor_changed), self);
  g_signal_connect (list, "notify::loading", G_CALLBACK (on_loading_changed), self);
  g_signal_connect (list, "notify::error", G_CALLBACK (on_loading_changed), self);
  refresh_free_space (self);
  refresh_badges (self);
  update_placeholder (self);
  schedule_status (self);
}

static void
reset_filter_text (DoryBrowser *self)
{
  if (!self->filter_casefold)
    return;
  /* Clearing the entry calls back into start_filter (""), which resets. */
  gtk_editable_set_text (GTK_EDITABLE (self->filter_entry), "");
  g_clear_pointer (&self->filter_casefold, g_free);
  gtk_revealer_set_reveal_child (GTK_REVEALER (self->filter_revealer), FALSE);
  gtk_filter_changed (GTK_FILTER (self->text_filter), GTK_FILTER_CHANGE_LESS_STRICT);
}

void
dory_browser_set_directory (DoryBrowser *self, GFile *dir)
{
  g_return_if_fail (DORY_IS_BROWSER (self));
  g_return_if_fail (G_IS_FILE (dir));

  clear_pending (self);
  reset_filter_text (self);
  g_set_object (&self->dir, dir);
  self->kind = DORY_BROWSER_DIRECTORY;
  update_columns (self);
  load_directory (self, dir);
  scroll_to_top (self);
}

GFile *
dory_browser_get_directory (DoryBrowser *self)
{
  g_return_val_if_fail (DORY_IS_BROWSER (self), NULL);
  return self->kind == DORY_BROWSER_DIRECTORY ? self->dir : NULL;
}

void
dory_browser_set_items (DoryBrowser *self, GListModel *items, DoryBrowserKind kind)
{
  g_return_if_fail (DORY_IS_BROWSER (self));
  g_return_if_fail (G_IS_LIST_MODEL (items));

  gboolean same = items == self->source && kind == self->kind;

  if (!same)
    {
      clear_pending (self);
      reset_filter_text (self);
    }
  g_clear_object (&self->dir);
  g_cancellable_cancel (self->free_cancel);
  self->free_space_known = FALSE;
  self->kind = kind;
  update_columns (self);
  set_source (self, items);
  refresh_badges (self);
  gtk_filter_changed (GTK_FILTER (self->hidden_filter), GTK_FILTER_CHANGE_DIFFERENT);
  if (!same)
    scroll_to_top (self);
  update_placeholder (self);
  schedule_status (self);
}

DoryBrowserKind
dory_browser_get_kind (DoryBrowser *self)
{
  g_return_val_if_fail (DORY_IS_BROWSER (self), DORY_BROWSER_DIRECTORY);
  return self->kind;
}

void
dory_browser_reload (DoryBrowser *self)
{
  g_return_if_fail (DORY_IS_BROWSER (self));

  if (self->kind != DORY_BROWSER_DIRECTORY || !self->dir)
    return;

  /* Keep the selection across the reload. */
  GList *selected = dory_browser_get_selection (self);
  load_directory (self, self->dir);
  dory_browser_select_files (self, selected);
  dory_file_list_free (selected);
}

/* ------------------------------------------------------------------ */
/* Selection API                                                        */
/* ------------------------------------------------------------------ */

GList *
dory_browser_get_selected_infos (DoryBrowser *self)
{
  g_return_val_if_fail (DORY_IS_BROWSER (self), NULL);

  g_autoptr (GtkBitset) selected = gtk_selection_model_get_selection (self->selection);
  GtkBitsetIter iter;
  guint pos;
  GList *list = NULL;

  for (gboolean ok = gtk_bitset_iter_init_first (&iter, selected, &pos); ok;
       ok = gtk_bitset_iter_next (&iter, &pos))
    {
      GFileInfo *info = info_at (self, pos);
      if (info)
        list = g_list_prepend (list, info);
    }
  return g_list_reverse (list);
}

GList *
dory_browser_get_selection (DoryBrowser *self)
{
  g_return_val_if_fail (DORY_IS_BROWSER (self), NULL);

  GList *infos = dory_browser_get_selected_infos (self);
  GList *files = NULL;

  for (GList *l = infos; l; l = l->next)
    {
      GFile *file = dory_info_get_file (l->data);
      if (file)
        files = g_list_prepend (files, g_object_ref (file));
    }
  g_list_free_full (infos, g_object_unref);
  return g_list_reverse (files);
}

guint
dory_browser_get_n_selected (DoryBrowser *self)
{
  g_return_val_if_fail (DORY_IS_BROWSER (self), 0);

  g_autoptr (GtkBitset) selected = gtk_selection_model_get_selection (self->selection);
  guint64 n = gtk_bitset_get_size (selected);
  return n > G_MAXUINT ? G_MAXUINT : (guint) n;
}

void
dory_browser_select_all (DoryBrowser *self)
{
  g_return_if_fail (DORY_IS_BROWSER (self));
  if (!self->single)
    gtk_selection_model_select_all (self->selection);
}

void
dory_browser_unselect_all (DoryBrowser *self)
{
  g_return_if_fail (DORY_IS_BROWSER (self));
  gtk_selection_model_unselect_all (self->selection);
}

/* ------------------------------------------------------------------ */
/* View mode and zoom                                                   */
/* ------------------------------------------------------------------ */

/* The list item of @widget or of a descendant up to @depth levels down. */
static GtkListItem *
find_list_item (GtkWidget *widget, int depth)
{
  GtkListItem *item = widget_get_list_item (widget);

  if (item || depth == 0)
    return item;
  for (GtkWidget *c = gtk_widget_get_first_child (widget); c; c = gtk_widget_get_next_sibling (c))
    if ((item = find_list_item (c, depth - 1)))
      return item;
  return NULL;
}

/* Position of the item that has the keyboard focus (the focus sits on the
 * row or grid child, our cell widget is inside it). */
static guint
focused_position (DoryBrowser *self)
{
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  GtkWidget *view = active_view (self);
  GtkWidget *focus = root ? gtk_root_get_focus (root) : NULL;

  for (GtkWidget *w = focus; w && w != view; w = gtk_widget_get_parent (w))
    {
      GtkListItem *item = find_list_item (w, 2);
      if (item)
        return gtk_list_item_get_position (item);
    }
  return GTK_INVALID_LIST_POSITION;
}

void
dory_browser_set_view_mode (DoryBrowser *self, DoryViewMode mode)
{
  g_return_if_fail (DORY_IS_BROWSER (self));

  if (mode == self->view_mode)
    return;

  gboolean had_focus = focus_is_inside (self, active_view (self));
  self->view_mode = mode;
  gtk_stack_set_visible_child (GTK_STACK (self->stack),
                               mode == DORY_VIEW_GRID ? self->grid_scroll : self->list_scroll);
  dory_settings_set_string (DORY_SETTING_VIEW_MODE, mode == DORY_VIEW_GRID ? "grid" : "list");

  /* Keep the first selected item in view. */
  g_autoptr (GtkBitset) selected = gtk_selection_model_get_selection (self->selection);
  if (!gtk_bitset_is_empty (selected))
    scroll_to (self, gtk_bitset_get_minimum (selected), FALSE, had_focus);
  else if (had_focus)
    gtk_widget_grab_focus (active_view (self));
}

DoryViewMode
dory_browser_get_view_mode (DoryBrowser *self)
{
  g_return_val_if_fail (DORY_IS_BROWSER (self), DORY_VIEW_LIST);
  return self->view_mode;
}

static void
set_zoom (DoryBrowser *self, int level)
{
  level = CLAMP (level, 0, N_ZOOM - 1);

  if (self->view_mode == DORY_VIEW_GRID)
    {
      if (level == self->zoom_grid)
        return;
      self->zoom_grid = level;
      dory_settings_set_int (DORY_SETTING_ZOOM_GRID, level);
    }
  else
    {
      if (level == self->zoom_list)
        return;
      self->zoom_list = level;
      dory_settings_set_int (DORY_SETTING_ZOOM_LIST, level);
    }
  rebuild_icon_factories (self);
}

void
dory_browser_zoom_in (DoryBrowser *self)
{
  g_return_if_fail (DORY_IS_BROWSER (self));
  set_zoom (self, (self->view_mode == DORY_VIEW_GRID ? self->zoom_grid : self->zoom_list) + 1);
}

void
dory_browser_zoom_out (DoryBrowser *self)
{
  g_return_if_fail (DORY_IS_BROWSER (self));
  set_zoom (self, (self->view_mode == DORY_VIEW_GRID ? self->zoom_grid : self->zoom_list) - 1);
}

void
dory_browser_zoom_reset (DoryBrowser *self)
{
  g_return_if_fail (DORY_IS_BROWSER (self));
  set_zoom (self, self->view_mode == DORY_VIEW_GRID ? 2 : 1);
}

/* ------------------------------------------------------------------ */
/* Filters API                                                          */
/* ------------------------------------------------------------------ */

void
dory_browser_set_show_hidden (DoryBrowser *self, gboolean show)
{
  g_return_if_fail (DORY_IS_BROWSER (self));

  show = !!show;
  if (show == self->show_hidden)
    return;
  self->show_hidden = show;
  dory_settings_set_bool (DORY_SETTING_SHOW_HIDDEN, show);
  gtk_filter_changed (GTK_FILTER (self->hidden_filter),
                      show ? GTK_FILTER_CHANGE_LESS_STRICT : GTK_FILTER_CHANGE_MORE_STRICT);
}

gboolean
dory_browser_get_show_hidden (DoryBrowser *self)
{
  g_return_val_if_fail (DORY_IS_BROWSER (self), FALSE);
  return self->show_hidden;
}

static void
on_extra_filter_changed (GtkFilter *filter, GtkFilterChange change, gpointer user_data)
{
  DoryBrowser *self = user_data;
  gtk_filter_changed (GTK_FILTER (self->extra_wrap_filter), change);
}

void
dory_browser_set_extra_filter (DoryBrowser *self, GtkFilter *filter)
{
  g_return_if_fail (DORY_IS_BROWSER (self));

  if (self->extra_filter)
    g_signal_handlers_disconnect_by_data (self->extra_filter, self);
  g_set_object (&self->extra_filter, filter);
  if (filter)
    g_signal_connect (filter, "changed", G_CALLBACK (on_extra_filter_changed), self);
  gtk_filter_changed (GTK_FILTER (self->extra_wrap_filter), GTK_FILTER_CHANGE_DIFFERENT);
}

void
dory_browser_set_dirs_only (DoryBrowser *self, gboolean dirs_only)
{
  g_return_if_fail (DORY_IS_BROWSER (self));

  self->dirs_only = !!dirs_only;
  if (self->dirs_only)
    enforce_dirs_only (self);
  schedule_cut_refresh (self);
}

void
dory_browser_set_single_selection (DoryBrowser *self, gboolean single)
{
  g_return_if_fail (DORY_IS_BROWSER (self));

  single = !!single;
  if (single == self->single)
    return;
  self->single = single;
  build_selection_model (self);
  gtk_column_view_set_enable_rubberband (self->column_view, !single);
  gtk_grid_view_set_enable_rubberband (self->grid_view, !single);
}

void
dory_browser_start_filter (DoryBrowser *self, const char *text)
{
  g_return_if_fail (DORY_IS_BROWSER (self));

  if (!text || !*text)
    {
      gboolean had = self->filter_casefold != NULL;
      gboolean focus_in_entry = focus_is_inside (self, self->filter_entry);
      g_clear_pointer (&self->filter_casefold, g_free);
      if (*gtk_editable_get_text (GTK_EDITABLE (self->filter_entry)) != '\0')
        gtk_editable_set_text (GTK_EDITABLE (self->filter_entry), "");
      gtk_revealer_set_reveal_child (GTK_REVEALER (self->filter_revealer), FALSE);
      if (had)
        {
          gtk_filter_changed (GTK_FILTER (self->text_filter), GTK_FILTER_CHANGE_LESS_STRICT);
          update_placeholder (self);
        }
      if (focus_in_entry)
        dory_browser_focus_view (self);
      return;
    }

  g_autofree char *old = g_steal_pointer (&self->filter_casefold);
  self->filter_casefold = g_utf8_casefold (text, -1);
  gtk_revealer_set_reveal_child (GTK_REVEALER (self->filter_revealer), TRUE);
  if (g_strcmp0 (gtk_editable_get_text (GTK_EDITABLE (self->filter_entry)), text) != 0)
    gtk_editable_set_text (GTK_EDITABLE (self->filter_entry), text);
  if (!focus_is_inside (self, self->filter_entry))
    {
      gtk_widget_grab_focus (self->filter_entry);
      gtk_editable_set_position (GTK_EDITABLE (self->filter_entry), -1);
    }

  GtkFilterChange change = GTK_FILTER_CHANGE_DIFFERENT;
  if (old && strstr (self->filter_casefold, old))
    change = GTK_FILTER_CHANGE_MORE_STRICT;
  else if (old && strstr (old, self->filter_casefold))
    change = GTK_FILTER_CHANGE_LESS_STRICT;
  gtk_filter_changed (GTK_FILTER (self->text_filter), change);
  update_placeholder (self);

  /* Select the first match so Enter opens it. */
  if (g_list_model_get_n_items (G_LIST_MODEL (self->sort_model)) > 0)
    gtk_selection_model_select_item (self->selection, 0, TRUE);
}

void
dory_browser_focus_view (DoryBrowser *self)
{
  g_return_if_fail (DORY_IS_BROWSER (self));

  g_autoptr (GtkBitset) selected = gtk_selection_model_get_selection (self->selection);
  if (!gtk_bitset_is_empty (selected))
    scroll_to (self, gtk_bitset_get_minimum (selected), FALSE, TRUE);
  else
    gtk_widget_grab_focus (active_view (self));
}

/* ------------------------------------------------------------------ */
/* Input                                                                */
/* ------------------------------------------------------------------ */

static void
emit_activated (DoryBrowser *self, guint position)
{
  g_autoptr (GFileInfo) info = info_at (self, position);

  if (!info)
    return;
  if (self->dirs_only && !dory_info_is_dir (info))
    return;
  g_signal_emit (self, signals[SIG_FILE_ACTIVATED], 0, info);
}

static void
on_column_view_activate (GtkColumnView *view, guint position, gpointer user_data)
{
  emit_activated (DORY_BROWSER (user_data), position);
}

static void
on_grid_view_activate (GtkGridView *view, guint position, gpointer user_data)
{
  emit_activated (DORY_BROWSER (user_data), position);
}

static void
emit_popup (DoryBrowser *self, GtkWidget *view, double x, double y)
{
  graphene_point_t in = GRAPHENE_POINT_INIT ((float) x, (float) y), out;

  if (!gtk_widget_compute_point (view, GTK_WIDGET (self), &in, &out))
    out = in;
  g_signal_emit (self, signals[SIG_POPUP_MENU], 0, (double) out.x, (double) out.y);
}

static void
on_secondary_pressed (GtkGestureClick *gesture, int n_press, double x, double y, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GtkWidget *view = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture));
  gboolean on_header = FALSE;
  guint pos = position_at (self, view, x, y, &on_header);

  if (on_header)
    return;
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);

  if (pos == GTK_INVALID_LIST_POSITION)
    gtk_selection_model_unselect_all (self->selection);
  else if (!gtk_selection_model_is_selected (self->selection, pos))
    {
      gtk_selection_model_select_item (self->selection, pos, TRUE);
      scroll_to (self, pos, FALSE, TRUE);
    }
  emit_popup (self, view, x, y);
}

/* A press on a draggable item drags it.  GtkDragSource may only start
 * 100 ms after the press, but the view's rubberband gesture starts at the
 * drag threshold, so a quick drag would select instead.  For such a press
 * the rubberband gesture is switched off until the next press.  This runs
 * in the capture phase, before the gesture sees the press. */
static void
rubberband_for_press (DoryBrowser *self, GtkWidget *view, double x, double y)
{
  if (self->rubberband_off != NULL)
    {
      gtk_event_controller_set_propagation_phase (self->rubberband_off, GTK_PHASE_BUBBLE);
      g_clear_weak_pointer (&self->rubberband_off);
    }

  gboolean on_source = FALSE;
  GtkWidget *list = NULL;
  for (GtkWidget *w = gtk_widget_pick (view, x, y, GTK_PICK_DEFAULT); w != NULL;
       w = gtk_widget_get_parent (w))
    {
      if (g_object_get_data (G_OBJECT (w), "dory-drag-source") != NULL)
        on_source = TRUE;
      if (GTK_IS_LIST_VIEW (w) || GTK_IS_GRID_VIEW (w))
        {
          list = w;
          break;
        }
      if (w == view)
        break;
    }
  if (!on_source || list == NULL)
    return;

  /* The list's own plain GtkGestureDrag is its rubberband. */
  g_autoptr (GListModel) controllers = gtk_widget_observe_controllers (list);
  for (guint i = 0; i < g_list_model_get_n_items (controllers); i++)
    {
      g_autoptr (GtkEventController) controller = g_list_model_get_item (controllers, i);

      if (G_OBJECT_TYPE (controller) == GTK_TYPE_GESTURE_DRAG
          && gtk_event_controller_get_propagation_phase (controller) == GTK_PHASE_BUBBLE)
        {
          gtk_event_controller_set_propagation_phase (controller, GTK_PHASE_NONE);
          g_set_weak_pointer (&self->rubberband_off, controller);
          break;
        }
    }
}

static void
on_primary_pressed (GtkGestureClick *gesture, int n_press, double x, double y, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GtkWidget *view = gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture));
  gboolean on_header = FALSE;
  guint pos = position_at (self, view, x, y, &on_header);
  GdkModifierType mods = gtk_event_controller_get_current_event_state (GTK_EVENT_CONTROLLER (gesture));

  rubberband_for_press (self, view, x, y);

  /* A click on empty space clears the selection (rubberband still works). */
  if (pos == GTK_INVALID_LIST_POSITION && !on_header
      && !(mods & (GDK_CONTROL_MASK | GDK_SHIFT_MASK)))
    {
      gtk_selection_model_unselect_all (self->selection);
      gtk_widget_grab_focus (view);
    }
}

static gboolean
on_key_pressed (GtkEventControllerKey *controller, guint keyval, guint keycode,
                GdkModifierType state, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GdkModifierType mods = state & gtk_accelerator_get_default_mod_mask ();

  /* Menu key and Shift+F10 open the context menu at the focused item. */
  if ((keyval == GDK_KEY_Menu && mods == 0)
      || (keyval == GDK_KEY_F10 && mods == GDK_SHIFT_MASK))
    {
      GtkWidget *view = active_view (self);
      guint pos = focused_position (self);
      double x = 32, y = 32;

      if (pos != GTK_INVALID_LIST_POSITION)
        {
          if (!gtk_selection_model_is_selected (self->selection, pos))
            gtk_selection_model_select_item (self->selection, pos, TRUE);
          GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
          GtkWidget *focus = root ? gtk_root_get_focus (root) : NULL;
          graphene_rect_t bounds;
          if (focus && gtk_widget_compute_bounds (focus, view, &bounds))
            {
              x = bounds.origin.x + MIN (bounds.size.width / 2, 48);
              y = bounds.origin.y + bounds.size.height / 2;
            }
        }
      emit_popup (self, view, x, y);
      return GDK_EVENT_STOP;
    }

  if (mods & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK))
    return GDK_EVENT_PROPAGATE;

  /* The filter entry handles its own keys. */
  if (focus_is_inside (self, self->filter_entry))
    return GDK_EVENT_PROPAGATE;

  gunichar c = gdk_keyval_to_unicode (keyval);
  if (c == 0 || !g_unichar_isprint (c) || c == ' ')
    return GDK_EVENT_PROPAGATE;
  /* '/' and '~' start the location entry (handled by the frame). */
  if (!self->filter_casefold && (c == '/' || c == '~'))
    return GDK_EVENT_PROPAGATE;

  char buf[8] = { 0 };
  g_unichar_to_utf8 (c, buf);
  g_autofree char *text = g_strconcat (gtk_editable_get_text (GTK_EDITABLE (self->filter_entry)), buf, NULL);
  dory_browser_start_filter (self, text);
  return GDK_EVENT_STOP;
}

static void
on_filter_search_changed (GtkSearchEntry *entry, gpointer user_data)
{
  DoryBrowser *self = user_data;
  const char *text = gtk_editable_get_text (GTK_EDITABLE (entry));

  if (!*text && !self->filter_casefold)
    return;
  dory_browser_start_filter (self, text);
}

static void
on_filter_stop (GtkSearchEntry *entry, gpointer user_data)
{
  dory_browser_start_filter (DORY_BROWSER (user_data), "");
}

static void
on_filter_activate (GtkSearchEntry *entry, gpointer user_data)
{
  DoryBrowser *self = user_data;
  g_autoptr (GtkBitset) selected = gtk_selection_model_get_selection (self->selection);

  if (gtk_bitset_get_size (selected) == 1)
    emit_activated (self, gtk_bitset_get_minimum (selected));
}

static gboolean
on_filter_key (GtkEventControllerKey *controller, guint keyval, guint keycode,
               GdkModifierType state, gpointer user_data)
{
  DoryBrowser *self = user_data;

  if (keyval == GDK_KEY_Down || keyval == GDK_KEY_KP_Down
      || keyval == GDK_KEY_Up || keyval == GDK_KEY_KP_Up
      || keyval == GDK_KEY_Page_Down || keyval == GDK_KEY_Page_Up)
    {
      dory_browser_focus_view (self);
      return GDK_EVENT_STOP;
    }
  return GDK_EVENT_PROPAGATE;
}

/* ------------------------------------------------------------------ */
/* Drag and drop                                                        */
/* ------------------------------------------------------------------ */

static GList *
drag_files (GtkWidget *widget, double x, double y, gboolean *is_dir, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GtkListItem *item = widget_get_list_item (widget);
  guint pos = item ? gtk_list_item_get_position (item) : GTK_INVALID_LIST_POSITION;

  if (pos == GTK_INVALID_LIST_POSITION)
    return NULL;
  if (!gtk_selection_model_is_selected (self->selection, pos))
    gtk_selection_model_select_item (self->selection, pos, TRUE);
  if (self->kind == DORY_BROWSER_TRASH)
    return NULL; /* restore is the way out of the trash */

  g_autoptr (GFileInfo) info = info_at (self, pos);
  *is_dir = info != NULL && dory_info_is_dir (info);
  return dory_browser_get_selection (self);
}

static GFile *
drop_dest (GtkWidget *widget, double x, double y, gpointer user_data)
{
  DoryBrowser *self = user_data;
  guint pos = position_at (self, widget, x, y, NULL);

  if (pos != GTK_INVALID_LIST_POSITION && self->kind != DORY_BROWSER_TRASH)
    {
      g_autoptr (GFileInfo) info = info_at (self, pos);
      GFile *file = info ? dory_info_get_file (info) : NULL;
      if (file && dory_info_is_dir (info))
        return g_object_ref (file);
    }
  if (self->kind == DORY_BROWSER_DIRECTORY && self->dir)
    return g_object_ref (self->dir);
  return NULL;
}

static void
drop_done (GList *created, gpointer user_data)
{
  DoryBrowser *self = user_data;
  GList *mine = NULL;

  /* Only select what landed in the shown folder. */
  for (GList *l = created; l; l = l->next)
    {
      g_autoptr (GFile) parent = g_file_get_parent (l->data);
      if (self->dir && parent && g_file_equal (parent, self->dir))
        mine = g_list_prepend (mine, l->data);
    }
  mine = g_list_reverse (mine);
  if (mine)
    dory_browser_select_files (self, mine);
  g_list_free (mine);
}

GtkWidget *
dory_browser_get_statusbar (DoryBrowser *self)
{
  g_return_val_if_fail (DORY_IS_BROWSER (self), NULL);
  return self->statusbar;
}

/* ------------------------------------------------------------------ */
/* GObject                                                              */
/* ------------------------------------------------------------------ */

static void
add_view_controllers (DoryBrowser *self, GtkWidget *view)
{
  GtkGesture *gesture;

  gesture = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (gesture), GDK_BUTTON_SECONDARY);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (gesture), GTK_PHASE_CAPTURE);
  g_signal_connect (gesture, "pressed", G_CALLBACK (on_secondary_pressed), self);
  gtk_widget_add_controller (view, GTK_EVENT_CONTROLLER (gesture));

  gesture = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (gesture), GDK_BUTTON_PRIMARY);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (gesture), GTK_PHASE_CAPTURE);
  g_signal_connect (gesture, "pressed", G_CALLBACK (on_primary_pressed), self);
  gtk_widget_add_controller (view, GTK_EVENT_CONTROLLER (gesture));

  dory_dnd_add_drop_target (view, drop_dest, drop_done, self);
}

#define COLUMN_PAD 32 /* cell padding on both sides plus a gap */

static int
text_width (GtkWidget *widget, const char *text)
{
  g_autoptr (PangoLayout) layout = gtk_widget_create_pango_layout (widget, text);
  int width = 0;

  pango_layout_get_pixel_size (layout, &width, NULL);
  return width;
}

static GtkColumnViewColumn *
add_column (DoryBrowser *self, ColumnId id, gboolean expand, int width)
{
  g_autoptr (GtkListItemFactory) factory =
    make_factory (self, id == COL_NAME ? G_CALLBACK (name_cell_setup) : G_CALLBACK (text_cell_setup), id);
  g_autoptr (GtkSorter) sorter =
    GTK_SORTER (gtk_custom_sorter_new (sort_column, GINT_TO_POINTER (id), NULL));
  GtkColumnViewColumn *column = gtk_column_view_column_new (column_titles[id], g_object_ref (factory));

  gtk_column_view_column_set_id (column, column_ids[id]);
  gtk_column_view_column_set_sorter (column, sorter);
  gtk_column_view_column_set_resizable (column, TRUE);
  gtk_column_view_column_set_expand (column, expand);
  if (width > 0)
    gtk_column_view_column_set_fixed_width (column, width);
  gtk_column_view_append_column (self->column_view, column);
  self->columns[id] = column;
  g_object_unref (column); /* the view keeps it */
  return column;
}

static void
dory_browser_get_property (GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
  DoryBrowser *self = DORY_BROWSER (object);

  switch (prop_id)
    {
    case PROP_SORT_COLUMN:
      g_value_set_string (value, self->sort_column);
      break;
    case PROP_SORT_DESCENDING:
      g_value_set_boolean (value, self->sort_descending);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
dory_browser_set_property (GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec)
{
  DoryBrowser *self = DORY_BROWSER (object);

  switch (prop_id)
    {
    case PROP_SORT_COLUMN:
      dory_browser_set_sort (self, g_value_get_string (value), self->sort_descending);
      break;
    case PROP_SORT_DESCENDING:
      dory_browser_set_sort (self, self->sort_column, g_value_get_boolean (value));
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
dory_browser_dispose (GObject *object)
{
  DoryBrowser *self = DORY_BROWSER (object);

  clear_pending (self);
  dory_thumbnail_unwatch_supported (self);
  g_clear_weak_pointer (&self->rubberband_off);
  g_clear_handle_id (&self->status_idle, g_source_remove);
  g_clear_handle_id (&self->items_changed_idle, g_source_remove);
  g_clear_handle_id (&self->cut_refresh_idle, g_source_remove);
  if (self->status_cancel)
    g_cancellable_cancel (self->status_cancel);
  g_clear_object (&self->status_cancel);
  if (self->free_cancel)
    g_cancellable_cancel (self->free_cancel);
  g_clear_object (&self->free_cancel);
  g_clear_handle_id (&self->badge_timeout, g_source_remove);
  g_clear_handle_id (&self->mounts_idle, g_source_remove);
  if (self->badge_cancel)
    g_cancellable_cancel (self->badge_cancel);
  g_clear_object (&self->badge_cancel);
  clear_git_monitor (self);
  if (self->mounts_handler)
    {
      g_signal_handler_disconnect (self->mount_monitor, self->mounts_handler);
      self->mounts_handler = 0;
    }
  g_clear_object (&self->mount_monitor);
  if (self->icon_theme_handler)
    {
      g_signal_handler_disconnect (self->icon_theme, self->icon_theme_handler);
      self->icon_theme_handler = 0;
    }
  g_clear_object (&self->icon_theme);
  g_clear_pointer (&self->git_status, dory_git_status_free);
  g_clear_pointer (&self->git_repos, g_hash_table_unref);
  g_clear_object (&self->badge_dir);
  if (self->clipboard_handler)
    {
      g_signal_handler_disconnect (self->clipboard, self->clipboard_handler);
      self->clipboard_handler = 0;
    }
  g_clear_object (&self->clipboard);

  if (self->selection)
    g_signal_handlers_disconnect_by_data (self->selection, self);
  if (self->sort_model)
    g_signal_handlers_disconnect_by_data (self->sort_model, self);
  if (self->dir_list)
    g_signal_handlers_disconnect_by_data (self->dir_list, self);
  clear_dir_monitor (self);
  if (self->extra_filter)
    g_signal_handlers_disconnect_by_data (self->extra_filter, self);
  if (self->column_view)
    {
      GtkSorter *sorter = gtk_column_view_get_sorter (self->column_view);
      if (sorter)
        g_signal_handlers_disconnect_by_data (sorter, self);
    }

  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (GTK_WIDGET (self))))
    gtk_widget_unparent (child);
  g_clear_object (&self->statusbar);
  self->git_label = NULL;
  self->column_view = NULL;
  self->grid_view = NULL;

  g_clear_object (&self->selection);
  g_clear_object (&self->sort_model);
  g_clear_object (&self->filter_model);
  g_clear_object (&self->dir_list);
  g_clear_object (&self->source);
  g_clear_object (&self->extra_filter);
  g_clear_object (&self->dir);
  g_clear_pointer (&self->bound_cells, g_hash_table_unref);
  g_clear_pointer (&self->changed_files, g_hash_table_unref);

  G_OBJECT_CLASS (dory_browser_parent_class)->dispose (object);
}

static void
dory_browser_finalize (GObject *object)
{
  DoryBrowser *self = DORY_BROWSER (object);

  g_clear_pointer (&self->pending, g_hash_table_unref);
  g_free (self->filter_casefold);
  g_free (self->sort_column);
  g_free (self->count_text);
  G_OBJECT_CLASS (dory_browser_parent_class)->finalize (object);
}

static void
dory_browser_class_init (DoryBrowserClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->get_property = dory_browser_get_property;
  object_class->set_property = dory_browser_set_property;
  object_class->dispose = dory_browser_dispose;
  object_class->finalize = dory_browser_finalize;

  props[PROP_SORT_COLUMN] =
    g_param_spec_string ("sort-column", NULL, NULL, "name",
                         G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_SORT_DESCENDING] =
    g_param_spec_boolean ("sort-descending", NULL, NULL, FALSE,
                          G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  g_object_class_install_properties (object_class, N_PROPS, props);

  signals[SIG_FILE_ACTIVATED] =
    g_signal_new ("file-activated", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                  NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_FILE_INFO);
  signals[SIG_SELECTION_CHANGED] =
    g_signal_new ("selection-changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                  NULL, NULL, NULL, G_TYPE_NONE, 0);
  signals[SIG_POPUP_MENU] =
    g_signal_new ("popup-menu", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                  NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_DOUBLE, G_TYPE_DOUBLE);
  signals[SIG_ITEMS_CHANGED] =
    g_signal_new ("items-changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                  NULL, NULL, NULL, G_TYPE_NONE, 0);
  /* The listed folder was deleted or unmounted. */
  signals[SIG_LOCATION_GONE] =
    g_signal_new ("location-gone", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                  NULL, NULL, NULL, G_TYPE_NONE, 0);

  gtk_widget_class_set_layout_manager_type (widget_class, GTK_TYPE_BOX_LAYOUT);
  gtk_widget_class_set_css_name (widget_class, "dory-browser");
}

static void
dory_browser_init (DoryBrowser *self)
{
  GtkWidget *widget = GTK_WIDGET (self);

  gtk_orientable_set_orientation (GTK_ORIENTABLE (gtk_widget_get_layout_manager (widget)),
                                  GTK_ORIENTATION_VERTICAL);
  gtk_widget_set_hexpand (widget, TRUE);
  gtk_widget_set_vexpand (widget, TRUE);

  self->pending = g_hash_table_new_full (g_file_hash, (GEqualFunc) g_file_equal, g_object_unref, NULL);
  self->bound_cells = g_hash_table_new (NULL, NULL);
  dory_thumbnail_watch_supported (on_thumb_types_known, self);
  self->changed_files = g_hash_table_new_full (g_file_hash, (GEqualFunc) g_file_equal,
                                               g_object_unref, NULL);
  self->kind = DORY_BROWSER_DIRECTORY;
  self->sort_column = g_strdup ("name");

  dory_settings_init ();
  self->show_hidden = dory_settings_get_bool (DORY_SETTING_SHOW_HIDDEN);
  for (int i = 0; i < DORY_N_BADGES; i++)
    self->show_badge[i] = dory_settings_get_bool (badge_settings[i]);
  self->mount_monitor = g_unix_mount_monitor_get ();
  self->mounts_handler = g_signal_connect (self->mount_monitor, "mounts-changed",
                                           G_CALLBACK (on_mounts_changed), self);
  GdkDisplay *display = gdk_display_get_default ();
  if (display != NULL)
    {
      self->icon_theme = g_object_ref (gtk_icon_theme_get_for_display (display));
      self->icon_theme_handler = g_signal_connect (self->icon_theme, "changed",
                                                   G_CALLBACK (on_icon_theme_changed), self);
    }
  self->zoom_list = CLAMP (dory_settings_get_int (DORY_SETTING_ZOOM_LIST), 0, N_ZOOM - 1);
  self->zoom_grid = CLAMP (dory_settings_get_int (DORY_SETTING_ZOOM_GRID), 0, N_ZOOM - 1);
  self->view_mode = g_strcmp0 (dory_settings_get_string (DORY_SETTING_VIEW_MODE), "grid") == 0
                    ? DORY_VIEW_GRID : DORY_VIEW_LIST;

  /* Views */
  self->column_view = GTK_COLUMN_VIEW (gtk_column_view_new (NULL));
  gtk_column_view_set_enable_rubberband (self->column_view, TRUE);
  gtk_column_view_set_reorderable (self->column_view, FALSE);
  gtk_column_view_set_tab_behavior (self->column_view, GTK_LIST_TAB_ITEM);
  {
    /* Widths follow the theme font so values never spill into the next column. */
    int size_w = text_width (GTK_WIDGET (self->column_view), "1023.9 bytes") + COLUMN_PAD;
    int date_w = text_width (GTK_WIDGET (self->column_view), "0000-00-00 00:00") + COLUMN_PAD;
    int char_w = text_width (GTK_WIDGET (self->column_view), "0");

    add_column (self, COL_NAME, TRUE, -1);
    add_column (self, COL_SIZE, FALSE, size_w);
    add_column (self, COL_TYPE, FALSE, 18 * char_w + COLUMN_PAD);
    add_column (self, COL_MODIFIED, FALSE, date_w);
    add_column (self, COL_LOCATION, FALSE, 28 * char_w + COLUMN_PAD);
    add_column (self, COL_ORIG_LOCATION, FALSE, 28 * char_w + COLUMN_PAD);
    add_column (self, COL_DELETED, FALSE, date_w);
  }
  g_signal_connect (self->column_view, "activate", G_CALLBACK (on_column_view_activate), self);

  self->grid_view = GTK_GRID_VIEW (gtk_grid_view_new (NULL, NULL));
  gtk_grid_view_set_enable_rubberband (self->grid_view, TRUE);
  gtk_grid_view_set_max_columns (self->grid_view, 64);
  gtk_grid_view_set_tab_behavior (self->grid_view, GTK_LIST_TAB_ITEM);
  g_signal_connect (self->grid_view, "activate", G_CALLBACK (on_grid_view_activate), self);
  rebuild_icon_factories (self);

  /* Models: filter -> sort (folders first, then the column sorter) */
  GtkEveryFilter *every = gtk_every_filter_new ();
  self->hidden_filter = gtk_custom_filter_new (filter_hidden, self, NULL);
  self->text_filter = gtk_custom_filter_new (filter_text, self, NULL);
  self->extra_wrap_filter = gtk_custom_filter_new (filter_extra, self, NULL);
  gtk_multi_filter_append (GTK_MULTI_FILTER (every), GTK_FILTER (self->hidden_filter));
  gtk_multi_filter_append (GTK_MULTI_FILTER (every), GTK_FILTER (self->text_filter));
  gtk_multi_filter_append (GTK_MULTI_FILTER (every), GTK_FILTER (self->extra_wrap_filter));
  self->filter_model = gtk_filter_list_model_new (NULL, GTK_FILTER (every));

  GtkMultiSorter *sorter = gtk_multi_sorter_new ();
  gtk_multi_sorter_append (sorter, GTK_SORTER (gtk_custom_sorter_new (sort_dirs_first, NULL, NULL)));
  gtk_multi_sorter_append (sorter, g_object_ref (gtk_column_view_get_sorter (self->column_view)));
  self->sort_model = gtk_sort_list_model_new (g_object_ref (G_LIST_MODEL (self->filter_model)),
                                              GTK_SORTER (sorter));
  g_signal_connect (self->sort_model, "items-changed", G_CALLBACK (on_sorted_items_changed), self);
  g_signal_connect (gtk_column_view_get_sorter (self->column_view), "changed",
                    G_CALLBACK (on_sorter_changed), self);
  build_selection_model (self);

  /* Layout */
  self->list_scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (self->list_scroll), GTK_WIDGET (self->column_view));
  self->grid_scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (self->grid_scroll),
                                  GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (self->grid_scroll), GTK_WIDGET (self->grid_view));

  self->stack = gtk_stack_new ();
  gtk_stack_add_child (GTK_STACK (self->stack), self->list_scroll);
  gtk_stack_add_child (GTK_STACK (self->stack), self->grid_scroll);
  gtk_stack_set_visible_child (GTK_STACK (self->stack),
                               self->view_mode == DORY_VIEW_GRID ? self->grid_scroll : self->list_scroll);

  self->placeholder = gtk_label_new (NULL);
  gtk_widget_add_css_class (self->placeholder, "dim-label");
  gtk_widget_set_can_target (self->placeholder, FALSE);
  gtk_widget_set_halign (self->placeholder, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (self->placeholder, GTK_ALIGN_CENTER);
  gtk_label_set_wrap (GTK_LABEL (self->placeholder), TRUE);
  gtk_widget_set_visible (self->placeholder, FALSE);

  self->overlay = gtk_overlay_new ();
  gtk_widget_set_vexpand (self->overlay, TRUE);
  gtk_overlay_set_child (GTK_OVERLAY (self->overlay), self->stack);
  gtk_overlay_add_overlay (GTK_OVERLAY (self->overlay), self->placeholder);
  gtk_widget_set_parent (self->overlay, widget);

  self->filter_entry = gtk_search_entry_new ();
  gtk_search_entry_set_search_delay (GTK_SEARCH_ENTRY (self->filter_entry), 50);
  g_object_set (self->filter_entry, "placeholder-text", "Filter this folder", NULL);
  gtk_widget_set_hexpand (self->filter_entry, TRUE);
  g_signal_connect (self->filter_entry, "search-changed", G_CALLBACK (on_filter_search_changed), self);
  g_signal_connect (self->filter_entry, "stop-search", G_CALLBACK (on_filter_stop), self);
  g_signal_connect (self->filter_entry, "activate", G_CALLBACK (on_filter_activate), self);
  GtkEventController *fkey = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (fkey, GTK_PHASE_CAPTURE);
  g_signal_connect (fkey, "key-pressed", G_CALLBACK (on_filter_key), self);
  gtk_widget_add_controller (self->filter_entry, fkey);
  GtkWidget *filter_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_margin_start (filter_box, 6);
  gtk_widget_set_margin_end (filter_box, 6);
  gtk_widget_set_margin_top (filter_box, 4);
  gtk_widget_set_margin_bottom (filter_box, 4);
  gtk_box_append (GTK_BOX (filter_box), self->filter_entry);
  self->filter_revealer = gtk_revealer_new ();
  gtk_revealer_set_transition_type (GTK_REVEALER (self->filter_revealer),
                                    GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP);
  gtk_revealer_set_child (GTK_REVEALER (self->filter_revealer), filter_box);
  gtk_widget_set_parent (self->filter_revealer, widget);

  GtkWidget *status = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_add_css_class (status, "dory-statusbar");
  self->status_label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (self->status_label), 0.0f);
  gtk_label_set_ellipsize (GTK_LABEL (self->status_label), PANGO_ELLIPSIZE_MIDDLE);
  gtk_widget_set_hexpand (self->status_label, TRUE);
  gtk_box_append (GTK_BOX (status), self->status_label);
  self->git_label = gtk_label_new (NULL);
  gtk_widget_add_css_class (self->git_label, "dory-git-summary");
  gtk_widget_set_visible (self->git_label, FALSE);
  gtk_box_append (GTK_BOX (status), self->git_label);
  /* Not ours to place: it spans the whole window, under the panes. */
  self->statusbar = g_object_ref_sink (status);

  add_view_controllers (self, GTK_WIDGET (self->column_view));
  add_view_controllers (self, GTK_WIDGET (self->grid_view));

  GtkEventController *key = gtk_event_controller_key_new ();
  g_signal_connect (key, "key-pressed", G_CALLBACK (on_key_pressed), self);
  gtk_widget_add_controller (widget, key);

  self->clipboard = g_object_ref (gdk_display_get_clipboard (gtk_widget_get_display (widget)));
  self->clipboard_handler = g_signal_connect (self->clipboard, "changed",
                                              G_CALLBACK (on_clipboard_changed), self);

  /* Initial sort from settings. */
  dory_browser_set_sort (self, dory_settings_get_string (DORY_SETTING_SORT_COLUMN),
                         dory_settings_get_bool (DORY_SETTING_SORT_DESCENDING));
  update_columns (self);
  update_placeholder (self);
}

DoryBrowser *
dory_browser_new (void)
{
  return g_object_new (DORY_TYPE_BROWSER, NULL);
}

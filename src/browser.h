/* browser.h: the file view (list + grid), sorting, filtering, zoom, status bar.
 *
 * Model chain:
 *   source (GtkDirectoryList | search results | trash model)
 *   -> GtkFilterListModel (hidden files, type-to-filter, extra filter)
 *   -> GtkSortListModel (column view sorter, folders first)
 *   -> GtkMultiSelection
 *   -> GtkColumnView (list) or GtkGridView (grid)
 * Every item is a GFileInfo carrying DORY_FILE_ATTRIBUTES and
 * "standard::file" (see util.h).
 */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

typedef enum
{
  DORY_BROWSER_DIRECTORY,  /* a real folder */
  DORY_BROWSER_SEARCH,     /* search results: extra "Location" column */
  DORY_BROWSER_TRASH,      /* trash: "Original location" + "Deleted" columns */
} DoryBrowserKind;

typedef enum
{
  DORY_VIEW_LIST,
  DORY_VIEW_GRID,
} DoryViewMode;

/* Small labels shown after a name (list) or on the icon (grid). */
typedef enum
{
  DORY_BADGE_GIT_STATUS,   /* "M", "U", ...: the entry's git state */
  DORY_BADGE_GIT_REPOS,    /* a folder that is a git repository */
  DORY_BADGE_MOUNTS,       /* a folder something is mounted on, with its type */
  DORY_N_BADGES
} DoryBadge;

#define DORY_TYPE_BROWSER (dory_browser_get_type ())
G_DECLARE_FINAL_TYPE (DoryBrowser, dory_browser, DORY, BROWSER, GtkWidget)

DoryBrowser *dory_browser_new (void);

/* Show a folder (kind becomes DIRECTORY). */
void   dory_browser_set_directory (DoryBrowser *self, GFile *dir);
/* The folder shown, NULL for SEARCH/TRASH.  Transfer none. */
GFile *dory_browser_get_directory (DoryBrowser *self);

/* Show an arbitrary model of GFileInfo (SEARCH or TRASH). */
void dory_browser_set_items (DoryBrowser *self, GListModel *items, DoryBrowserKind kind);
DoryBrowserKind dory_browser_get_kind (DoryBrowser *self);

/* Selected files: GList of GFile*, transfer full (dory_file_list_free). */
GList *dory_browser_get_selection (DoryBrowser *self);
/* Selected infos: GList of GFileInfo*, transfer full. */
GList *dory_browser_get_selected_infos (DoryBrowser *self);
guint  dory_browser_get_n_selected (DoryBrowser *self);

/* Select these files once they appear in the model (works for files that
 * the directory monitor has not reported yet, e.g. right after a paste or
 * new folder).  The first one is scrolled to and focused. */
void dory_browser_select_files (DoryBrowser *self, GList *files);
void dory_browser_select_all   (DoryBrowser *self);
void dory_browser_unselect_all (DoryBrowser *self);

void         dory_browser_set_view_mode (DoryBrowser *self, DoryViewMode mode);
DoryViewMode dory_browser_get_view_mode (DoryBrowser *self);

void dory_browser_zoom_in    (DoryBrowser *self);
void dory_browser_zoom_out   (DoryBrowser *self);
void dory_browser_zoom_reset (DoryBrowser *self);

void     dory_browser_set_show_hidden (DoryBrowser *self, gboolean show);
gboolean dory_browser_get_show_hidden (DoryBrowser *self);

/* Which badges show; saved in the settings. */
void     dory_browser_set_show_badge (DoryBrowser *self, DoryBadge badge, gboolean show);
gboolean dory_browser_get_show_badge (DoryBrowser *self, DoryBadge badge);

/* Additional filter (picker file type filter).  Directories always pass.
 * NULL removes it. */
void dory_browser_set_extra_filter (DoryBrowser *self, GtkFilter *filter);

/* Picker in folder mode: dim non-directories and make them unselectable. */
void dory_browser_set_dirs_only (DoryBrowser *self, gboolean dirs_only);
/* Single selection instead of multi (picker without "multiple"). */
void dory_browser_set_single_selection (DoryBrowser *self, gboolean single);

/* Type-to-filter: shows the filter entry with @text (empty string hides it). */
void dory_browser_start_filter (DoryBrowser *self, const char *text);

/* Sorting.  @column: "name", "size", "type", "modified" (plus "location" in
 * search, "orig-location"/"deleted" in trash).  Saved in settings for the
 * four common columns.  Properties "sort-column" (string) and
 * "sort-descending" (bool) notify when the user clicks a column header. */
void        dory_browser_set_sort (DoryBrowser *self, const char *column, gboolean descending);
const char *dory_browser_get_sort_column (DoryBrowser *self);
gboolean    dory_browser_get_sort_descending (DoryBrowser *self);

/* Re-read the current folder. */
void dory_browser_reload (DoryBrowser *self);

/* Give keyboard focus to the view. */
void dory_browser_focus_view (DoryBrowser *self);

/* The item count / selection line.  The browser keeps it up to date but
 * does not place it: the caller packs it (it is not a child until then). */
GtkWidget *dory_browser_get_statusbar (DoryBrowser *self);

/* Signals:
 *   "file-activated"   (GFileInfo *info)  double click / Enter on one item
 *   "selection-changed" ()
 *   "popup-menu"       (double x, double y) in browser coordinates;
 *                      the selection was already adjusted (a right click on an
 *                      unselected item selects only it; on empty space clears it)
 *   "items-changed"    ()  after the folder finished loading or changed
 */

G_END_DECLS

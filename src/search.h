/* search.h: recursive file search with `fd -0` (fallback `locate -0`).
 *
 * The search bar sits above the browser.  Typing starts a search below the
 * folder that was open when search began (debounced 300 ms); results stream
 * into a GListStore of GFileInfo (DORY_FILE_ATTRIBUTES + standard::file).
 * Hidden files follow the show-hidden setting (fd --hidden).
 */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define DORY_TYPE_SEARCH_BAR (dory_search_bar_get_type ())
G_DECLARE_FINAL_TYPE (DorySearchBar, dory_search_bar, DORY, SEARCH_BAR, GtkWidget)

DorySearchBar *dory_search_bar_new (void);

/* Show the bar and focus its entry; searches below @root. */
void dory_search_bar_start (DorySearchBar *self, GFile *root, gboolean show_hidden);
/* Hide the bar and kill a running search. */
void dory_search_bar_stop  (DorySearchBar *self);
gboolean dory_search_bar_is_active (DorySearchBar *self);
GFile *dory_search_bar_get_root (DorySearchBar *self); /* transfer none */

/* Signals:
 *   "results" (GListModel *results)  a new search started; @results fills up
 *                                     while it runs.  The browser shows it.
 *   "stopped" ()                      the bar was closed (Escape or stop()).
 */

/* Engine, usable without the widget.  Kills the previous process when
 * restarted; results is a GListStore of GFileInfo. */
#define DORY_TYPE_SEARCH (dory_search_get_type ())
G_DECLARE_FINAL_TYPE (DorySearch, dory_search, DORY, SEARCH, GObject)

DorySearch *dory_search_new (void);
/* Starts a new search and returns its result model (transfer none, valid
 * until the next start). An empty @query yields an empty model. */
GListModel *dory_search_start (DorySearch *self, GFile *root, const char *query, gboolean hidden);
void        dory_search_cancel (DorySearch *self);
gboolean    dory_search_is_running (DorySearch *self);
/* notify::running when the process exits */

G_END_DECLS

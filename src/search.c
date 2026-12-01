/* search.c: fd/locate search.  STUB. */
#include "search.h"

struct _DorySearchBar { GtkWidget parent_instance; };
G_DEFINE_FINAL_TYPE (DorySearchBar, dory_search_bar, GTK_TYPE_WIDGET)

static void
dory_search_bar_class_init (DorySearchBarClass *klass)
{
  gtk_widget_class_set_layout_manager_type (GTK_WIDGET_CLASS (klass), GTK_TYPE_BIN_LAYOUT);
  gtk_widget_class_set_css_name (GTK_WIDGET_CLASS (klass), "dory-search-bar");
  g_signal_new ("results", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_LIST_MODEL);
  g_signal_new ("stopped", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void dory_search_bar_init (DorySearchBar *self) { gtk_widget_set_visible (GTK_WIDGET (self), FALSE); }

DorySearchBar *dory_search_bar_new (void) { return g_object_new (DORY_TYPE_SEARCH_BAR, NULL); }
void dory_search_bar_start (DorySearchBar *self, GFile *root, gboolean show_hidden) {}
void dory_search_bar_stop (DorySearchBar *self) {}
gboolean dory_search_bar_is_active (DorySearchBar *self) { return FALSE; }
GFile *dory_search_bar_get_root (DorySearchBar *self) { return NULL; }

struct _DorySearch { GObject parent_instance; GListStore *store; };
G_DEFINE_FINAL_TYPE (DorySearch, dory_search, G_TYPE_OBJECT)

static void
dory_search_finalize (GObject *object)
{
  g_clear_object (&DORY_SEARCH (object)->store);
  G_OBJECT_CLASS (dory_search_parent_class)->finalize (object);
}

static void dory_search_class_init (DorySearchClass *klass) { G_OBJECT_CLASS (klass)->finalize = dory_search_finalize; }
static void dory_search_init (DorySearch *self) {}

DorySearch *dory_search_new (void) { return g_object_new (DORY_TYPE_SEARCH, NULL); }

GListModel *
dory_search_start (DorySearch *self, GFile *root, const char *query, gboolean hidden)
{
  g_clear_object (&self->store);
  self->store = g_list_store_new (G_TYPE_FILE_INFO);
  return G_LIST_MODEL (self->store);
}

void dory_search_cancel (DorySearch *self) {}
gboolean dory_search_is_running (DorySearch *self) { return FALSE; }

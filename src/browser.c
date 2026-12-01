/* browser.c: file view.  STUB (replaced in step 2). */
#include "browser.h"
#include "util.h"

struct _DoryBrowser
{
  GtkWidget parent_instance;
  GtkWidget *label;
  GFile *dir;
};
G_DEFINE_FINAL_TYPE (DoryBrowser, dory_browser, GTK_TYPE_WIDGET)

static void
dory_browser_dispose (GObject *object)
{
  DoryBrowser *self = DORY_BROWSER (object);
  g_clear_object (&self->dir);
  g_clear_pointer (&self->label, gtk_widget_unparent);
  G_OBJECT_CLASS (dory_browser_parent_class)->dispose (object);
}

static void
dory_browser_class_init (DoryBrowserClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = dory_browser_dispose;
  gtk_widget_class_set_layout_manager_type (GTK_WIDGET_CLASS (klass), GTK_TYPE_BIN_LAYOUT);
  gtk_widget_class_set_css_name (GTK_WIDGET_CLASS (klass), "dory-browser");
  g_signal_new ("file-activated", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_FILE_INFO);
  g_signal_new ("selection-changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                NULL, NULL, NULL, G_TYPE_NONE, 0);
  g_signal_new ("popup-menu", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_DOUBLE, G_TYPE_DOUBLE);
  g_signal_new ("items-changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
dory_browser_init (DoryBrowser *self)
{
  self->label = gtk_label_new ("");
  gtk_widget_set_hexpand (GTK_WIDGET (self), TRUE);
  gtk_widget_set_vexpand (GTK_WIDGET (self), TRUE);
  gtk_widget_set_parent (self->label, GTK_WIDGET (self));
}

DoryBrowser *dory_browser_new (void) { return g_object_new (DORY_TYPE_BROWSER, NULL); }

void
dory_browser_set_directory (DoryBrowser *self, GFile *dir)
{
  g_set_object (&self->dir, dir);
  g_autofree char *path = dory_file_get_display_path (dir);
  gtk_label_set_text (GTK_LABEL (self->label), path);
}

GFile *dory_browser_get_directory (DoryBrowser *self) { return self->dir; }
void dory_browser_set_items (DoryBrowser *self, GListModel *items, DoryBrowserKind kind) { g_clear_object (&self->dir); }
DoryBrowserKind dory_browser_get_kind (DoryBrowser *self) { return DORY_BROWSER_DIRECTORY; }
GList *dory_browser_get_selection (DoryBrowser *self) { return NULL; }
GList *dory_browser_get_selected_infos (DoryBrowser *self) { return NULL; }
guint dory_browser_get_n_selected (DoryBrowser *self) { return 0; }
void dory_browser_select_files (DoryBrowser *self, GList *files) {}
void dory_browser_select_all (DoryBrowser *self) {}
void dory_browser_unselect_all (DoryBrowser *self) {}
void dory_browser_set_view_mode (DoryBrowser *self, DoryViewMode mode) {}
DoryViewMode dory_browser_get_view_mode (DoryBrowser *self) { return DORY_VIEW_LIST; }
void dory_browser_zoom_in (DoryBrowser *self) {}
void dory_browser_zoom_out (DoryBrowser *self) {}
void dory_browser_zoom_reset (DoryBrowser *self) {}
void dory_browser_set_show_hidden (DoryBrowser *self, gboolean show) {}
gboolean dory_browser_get_show_hidden (DoryBrowser *self) { return FALSE; }
void dory_browser_set_extra_filter (DoryBrowser *self, GtkFilter *filter) {}
void dory_browser_set_dirs_only (DoryBrowser *self, gboolean dirs_only) {}
void dory_browser_set_single_selection (DoryBrowser *self, gboolean single) {}
void dory_browser_start_filter (DoryBrowser *self, const char *text) {}
void dory_browser_reload (DoryBrowser *self) {}
void dory_browser_focus_view (DoryBrowser *self) {}

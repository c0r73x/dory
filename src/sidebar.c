/* sidebar.c: places, bookmarks and drives.  STUB. */
#include "sidebar.h"

struct _DorySidebar { GtkWidget parent_instance; };
G_DEFINE_FINAL_TYPE (DorySidebar, dory_sidebar, GTK_TYPE_WIDGET)

static void
dory_sidebar_dispose (GObject *object)
{
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (GTK_WIDGET (object))) != NULL)
    gtk_widget_unparent (child);
  G_OBJECT_CLASS (dory_sidebar_parent_class)->dispose (object);
}

static void
dory_sidebar_class_init (DorySidebarClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = dory_sidebar_dispose;
  gtk_widget_class_set_layout_manager_type (GTK_WIDGET_CLASS (klass), GTK_TYPE_BIN_LAYOUT);
  gtk_widget_class_set_css_name (GTK_WIDGET_CLASS (klass), "dory-sidebar");
  g_signal_new ("open-location", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_FILE);
  g_signal_new ("open-trash", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
dory_sidebar_init (DorySidebar *self)
{
  gtk_widget_set_parent (gtk_label_new ("Sidebar"), GTK_WIDGET (self));
}

DorySidebar *dory_sidebar_new (void) { return g_object_new (DORY_TYPE_SIDEBAR, NULL); }
void dory_sidebar_set_location (DorySidebar *self, GFile *location) {}
void dory_sidebar_set_trash_selected (DorySidebar *self) {}

gboolean dory_bookmarks_add (GFile *dir, GError **error)
{ g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Not implemented"); return FALSE; }
gboolean dory_bookmarks_remove (GFile *dir, GError **error)
{ g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Not implemented"); return FALSE; }
gboolean dory_bookmarks_contains (GFile *dir) { return FALSE; }

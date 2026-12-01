/* pathbar.c: breadcrumbs and location entry.  STUB. */
#include "pathbar.h"
#include "util.h"

struct _DoryPathbar { GtkWidget parent_instance; GtkWidget *label; };
G_DEFINE_FINAL_TYPE (DoryPathbar, dory_pathbar, GTK_TYPE_WIDGET)

static void
dory_pathbar_dispose (GObject *object)
{
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (GTK_WIDGET (object))) != NULL)
    gtk_widget_unparent (child);
  G_OBJECT_CLASS (dory_pathbar_parent_class)->dispose (object);
}

static void
dory_pathbar_class_init (DoryPathbarClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = dory_pathbar_dispose;
  gtk_widget_class_set_layout_manager_type (GTK_WIDGET_CLASS (klass), GTK_TYPE_BIN_LAYOUT);
  gtk_widget_class_set_css_name (GTK_WIDGET_CLASS (klass), "dory-pathbar");
  g_signal_new ("open-location", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_FILE);
}

static void
dory_pathbar_init (DoryPathbar *self)
{
  self->label = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (self->label), 0);
  gtk_label_set_ellipsize (GTK_LABEL (self->label), PANGO_ELLIPSIZE_START);
  gtk_widget_set_parent (self->label, GTK_WIDGET (self));
}

DoryPathbar *dory_pathbar_new (void) { return g_object_new (DORY_TYPE_PATHBAR, NULL); }

void
dory_pathbar_set_location (DoryPathbar *self, GFile *location)
{
  g_autofree char *path = dory_file_get_display_path (location);
  gtk_label_set_text (GTK_LABEL (self->label), path);
}

void dory_pathbar_set_label (DoryPathbar *self, const char *label) { gtk_label_set_text (GTK_LABEL (self->label), label); }
void dory_pathbar_start_editing (DoryPathbar *self, const char *initial_text) {}
gboolean dory_pathbar_is_editing (DoryPathbar *self) { return FALSE; }

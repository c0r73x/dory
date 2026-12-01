/* preview.c: preview pane.  STUB. */
#include "preview.h"
#include "util.h"

struct _DoryPreview { GtkWidget parent_instance; GtkWidget *label; };
G_DEFINE_FINAL_TYPE (DoryPreview, dory_preview, GTK_TYPE_WIDGET)

static void
dory_preview_dispose (GObject *object)
{
  GtkWidget *child;
  while ((child = gtk_widget_get_first_child (GTK_WIDGET (object))) != NULL)
    gtk_widget_unparent (child);
  G_OBJECT_CLASS (dory_preview_parent_class)->dispose (object);
}

static void
dory_preview_class_init (DoryPreviewClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = dory_preview_dispose;
  gtk_widget_class_set_layout_manager_type (GTK_WIDGET_CLASS (klass), GTK_TYPE_BIN_LAYOUT);
  gtk_widget_class_set_css_name (GTK_WIDGET_CLASS (klass), "dory-preview");
}

static void
dory_preview_init (DoryPreview *self)
{
  self->label = gtk_label_new ("");
  gtk_label_set_wrap (GTK_LABEL (self->label), TRUE);
  gtk_widget_set_parent (self->label, GTK_WIDGET (self));
}

DoryPreview *dory_preview_new (void) { return g_object_new (DORY_TYPE_PREVIEW, NULL); }

void
dory_preview_set_files (DoryPreview *self, GList *files, GFile *fallback)
{
  GFile *file = files != NULL ? files->data : fallback;
  g_autofree char *name = file != NULL ? g_file_get_basename (file) : NULL;
  gtk_label_set_text (GTK_LABEL (self->label), name != NULL ? name : "");
}

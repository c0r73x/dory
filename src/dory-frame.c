/* dory-frame.c: shared file manager / picker UI.  STUB (replaced in step 2). */
#include "dory-frame.h"
#include "gtk-util.h"
#include "pathbar.h"
#include "preview.h"
#include "sidebar.h"
#include "util.h"

struct _DoryFrame
{
  GtkWidget parent_instance;
  DoryFrameMode mode;
  GtkWidget *box;
  DorySidebar *sidebar;
  DoryPathbar *pathbar;
  DoryBrowser *browser;
  DoryPreview *preview;
};
G_DEFINE_FINAL_TYPE (DoryFrame, dory_frame, GTK_TYPE_WIDGET)

static void
dory_frame_dispose (GObject *object)
{
  DoryFrame *self = DORY_FRAME (object);
  g_clear_pointer (&self->box, gtk_widget_unparent);
  G_OBJECT_CLASS (dory_frame_parent_class)->dispose (object);
}

static void
dory_frame_class_init (DoryFrameClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = dory_frame_dispose;
  gtk_widget_class_set_layout_manager_type (GTK_WIDGET_CLASS (klass), GTK_TYPE_BIN_LAYOUT);
  gtk_widget_class_set_css_name (GTK_WIDGET_CLASS (klass), "dory-frame");
  g_signal_new ("location-changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                NULL, NULL, NULL, G_TYPE_NONE, 0);
  g_signal_new ("selection-changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                NULL, NULL, NULL, G_TYPE_NONE, 0);
  g_signal_new ("file-activated", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0,
                NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_FILE);
}

static void
dory_frame_init (DoryFrame *self)
{
  self->box = gtk_paned_new (GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_set_parent (self->box, GTK_WIDGET (self));

  self->sidebar = dory_sidebar_new ();
  self->pathbar = dory_pathbar_new ();
  self->browser = dory_browser_new ();
  self->preview = dory_preview_new ();

  GtkWidget *center = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_append (GTK_BOX (center), GTK_WIDGET (self->pathbar));
  gtk_box_append (GTK_BOX (center), GTK_WIDGET (self->browser));

  gtk_paned_set_start_child (GTK_PANED (self->box), GTK_WIDGET (self->sidebar));
  gtk_paned_set_end_child (GTK_PANED (self->box), center);
}

DoryFrame *
dory_frame_new (DoryFrameMode mode)
{
  DoryFrame *self = g_object_new (DORY_TYPE_FRAME, NULL);
  self->mode = mode;
  return self;
}

DoryFrameMode dory_frame_get_mode (DoryFrame *self) { return self->mode; }

void
dory_frame_set_location (DoryFrame *self, GFile *location)
{
  dory_browser_set_directory (self->browser, location);
  dory_pathbar_set_location (self->pathbar, location);
  dory_sidebar_set_location (self->sidebar, location);
  g_signal_emit_by_name (self, "location-changed");
}

GFile *dory_frame_get_location (DoryFrame *self) { return dory_browser_get_directory (self->browser); }
GFile *dory_frame_get_target_dir (DoryFrame *self) { return dory_browser_get_directory (self->browser); }
void dory_frame_show_trash (DoryFrame *self) {}
GList *dory_frame_get_selection (DoryFrame *self) { return dory_browser_get_selection (self->browser); }
void dory_frame_select_files (DoryFrame *self, GList *files) { dory_browser_select_files (self->browser, files); }
DoryBrowser *dory_frame_get_browser (DoryFrame *self) { return self->browser; }
GtkWindow *dory_frame_get_window (DoryFrame *self) { return dory_widget_get_window (GTK_WIDGET (self)); }
void dory_frame_set_filter (DoryFrame *self, GtkFilter *filter) { dory_browser_set_extra_filter (self->browser, filter); }
void dory_frame_set_select_folders (DoryFrame *self, gboolean folders) { dory_browser_set_dirs_only (self->browser, folders); }
void dory_frame_set_multiple (DoryFrame *self, gboolean multiple) { dory_browser_set_single_selection (self->browser, !multiple); }
void dory_frame_show_message (DoryFrame *self, const char *message) { g_message ("%s", message); }

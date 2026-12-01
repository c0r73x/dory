/* context-menu.c: right-click menu and dialogs.  STUB. */
#include "context-menu.h"

GMenuModel *
dory_context_menu_build (DoryBrowserKind kind, GList *files, GList *infos, gboolean in_picker)
{
  GMenu *menu = g_menu_new ();
  if (files != NULL)
    {
      g_menu_append (menu, "Open", "frame.open");
      g_menu_append (menu, "Copy", "frame.copy");
      g_menu_append (menu, "Cut", "frame.cut");
      g_menu_append (menu, "Rename…", "frame.rename");
      g_menu_append (menu, "Move to Trash", "frame.trash");
    }
  else
    {
      g_menu_append (menu, "New Folder…", "frame.new-folder");
      g_menu_append (menu, "Paste", "frame.paste");
      g_menu_append (menu, "Show Hidden Files", "frame.show-hidden");
    }
  return G_MENU_MODEL (menu);
}

void
dory_open_files (GtkWindow *parent, GList *files)
{
  for (GList *l = files; l != NULL; l = l->next)
    {
      g_autoptr (GtkFileLauncher) launcher = gtk_file_launcher_new (l->data);
      gtk_file_launcher_launch (launcher, parent, NULL, NULL, NULL);
    }
}

void dory_open_with_app (GtkWindow *parent, GList *files, const char *desktop_id) {}
void dory_open_with_dialog (GtkWindow *parent, GList *files) {}
void dory_rename_dialog (GtkWindow *parent, GFile *file, DoryFileFunc done, gpointer user_data) {}
void dory_new_folder_dialog (GtkWindow *parent, GFile *dir, DoryFileFunc done, gpointer user_data) {}
GList *dory_custom_actions_for (GList *infos) { return NULL; }
void dory_custom_action_run (GtkWindow *parent, const char *id, GList *files) {}

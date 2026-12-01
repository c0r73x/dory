/* dory-frame.h: the shared UI used by both the file manager window and the
 * picker: toolbar (back/forward/up, path bar, search, view toggles), sidebar,
 * browser with status bar, preview pane, right-click menu, clipboard, DnD.
 *
 * The frame installs an action group named "frame" on itself, so menus and
 * buttons anywhere inside it (or in the picker window around it) can use
 * "frame.<action>":
 *   open, open-with, open-with-app(s: desktop id), custom-action(s: action id),
 *   rename, new-folder, copy, cut, paste, paste-into, trash, delete, restore,
 *   empty-trash, select-all, properties-toggle, show-hidden (bool state),
 *   bookmark, reload, back, forward, up, home, location, search,
 *   view-mode (s state "list"|"grid"), zoom-in, zoom-out, zoom-reset,
 *   preview (bool state), open-terminal
 * Actions that modify files are disabled when they cannot apply (nothing
 * selected, read-only folder, trash view...).
 */
#pragma once

#include <gtk/gtk.h>
#include "browser.h"

G_BEGIN_DECLS

typedef enum
{
  DORY_FRAME_MANAGER,
  DORY_FRAME_PICKER,
} DoryFrameMode;

#define DORY_TYPE_FRAME (dory_frame_get_type ())
G_DECLARE_FINAL_TYPE (DoryFrame, dory_frame, DORY, FRAME, GtkWidget)

DoryFrame    *dory_frame_new      (DoryFrameMode mode);
DoryFrameMode dory_frame_get_mode (DoryFrame *self);

/* Navigate (adds to history).  Non-directories open their parent and select
 * the file. */
void   dory_frame_set_location (DoryFrame *self, GFile *location);
/* Navigate to @dir, known to be a folder.  Synchronous: no file I/O. */
void   dory_frame_set_folder   (DoryFrame *self, GFile *dir);
/* Current folder; NULL while showing search results or trash.  Transfer none. */
GFile *dory_frame_get_location (DoryFrame *self);
/* The folder new files would go to: the current folder, or for search the
 * searched folder.  NULL in trash.  Transfer none. */
GFile *dory_frame_get_target_dir (DoryFrame *self);

void dory_frame_show_trash (DoryFrame *self);

/* GList of GFile*, transfer full. */
GList *dory_frame_get_selection (DoryFrame *self);
void   dory_frame_select_files  (DoryFrame *self, GList *files);

DoryBrowser *dory_frame_get_browser (DoryFrame *self);
GtkWindow   *dory_frame_get_window  (DoryFrame *self);

/* Picker settings. */
void dory_frame_set_filter         (DoryFrame *self, GtkFilter *filter); /* NULL = none */
void dory_frame_set_select_folders (DoryFrame *self, gboolean folders);
void dory_frame_set_multiple       (DoryFrame *self, gboolean multiple);

/* Show a transient message in the status area (errors from background work). */
void dory_frame_show_message (DoryFrame *self, const char *message);

/* The keyboard shortcut of a frame action, in gtk_accelerator_parse()
 * format, for the "accel" attribute of menu items.  @detailed_action is like
 * "frame.copy" or "frame.view-mode::grid".  NULL when it has none. */
const char *dory_frame_get_accel (const char *detailed_action);

/* Signals:
 *   "location-changed"  ()
 *   "selection-changed" ()
 *   "file-activated"    (GFile *file) a non-directory was activated.  In
 *                       manager mode the frame opens it itself after the
 *                       signal; the picker connects and accepts the dialog.
 */

G_END_DECLS

/* pathbar.h: breadcrumb buttons and the Ctrl+L location entry.
 *
 * Normal mode: one button per path component, home shown as "Home", the
 * current folder's button looks pressed; buttons to the right of the current
 * folder stay while you go up (like Nautilus/Nemo) until you leave that path.
 * Edit mode: a GtkEntry with completion of folder names; Enter opens,
 * Escape or focus loss returns to the buttons.
 */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define DORY_TYPE_PATHBAR (dory_pathbar_get_type ())
G_DECLARE_FINAL_TYPE (DoryPathbar, dory_pathbar, DORY, PATHBAR, GtkWidget)

DoryPathbar *dory_pathbar_new (void);

void dory_pathbar_set_location (DoryPathbar *self, GFile *location);
/* Pseudo location such as "Trash" or "Search results": one label, no buttons. */
void dory_pathbar_set_label    (DoryPathbar *self, const char *label);

/* Switch to the entry.  @initial_text NULL: current path, all selected.
 * Otherwise the entry gets exactly that text with the cursor at the end
 * (used when the user types "/" or "~" in the view). */
void dory_pathbar_start_editing (DoryPathbar *self, const char *initial_text);
gboolean dory_pathbar_is_editing (DoryPathbar *self);

/* Signals:
 *   "open-location" (GFile *location)  a button was clicked or the entry
 *                    was activated with a path that exists.  Entry text
 *                    that does not exist shows an error style instead.
 */

G_END_DECLS

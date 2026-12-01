/* desktop-settings.h: desktop appearance without the Settings portal.
 *
 * Dory runs with portals disabled (it may be the FileChooser portal itself,
 * and asking xdg-desktop-portal for settings while it waits for us would
 * deadlock).  GTK then never learns the desktop theme, fonts or colour
 * scheme, so they are copied from GSettings org.gnome.desktop.* into
 * GtkSettings here and kept in sync.
 */
#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* Call once after GTK is initialised (application startup). */
void dory_desktop_settings_init (void);

G_END_DECLS

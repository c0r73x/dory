/* picker.h: org.freedesktop.impl.portal.FileChooser backend.
 *
 * The Dory instance that owns org.freedesktop.impl.portal.desktop.dory exports
 * the FileChooser interface at /org/freedesktop/portal/desktop.  Every
 * OpenFile / SaveFile / SaveFiles call opens a picker window built around a
 * DoryFrame in picker mode, parented to the calling app's window through
 * xdg-foreign (Wayland handle "wayland:<handle>").  A Request object at
 * @handle supports Close.
 */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

/* Export the interface on @connection.  Call once from the bus-acquired
 * handler.  Returns FALSE with @error set when export fails. */
gboolean dory_picker_export (GtkApplication *app, GDBusConnection *connection, GError **error);

G_END_DECLS

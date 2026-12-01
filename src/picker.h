/* picker.h: org.freedesktop.impl.portal.FileChooser backend.
 *
 * `dory --portal` owns org.freedesktop.impl.portal.desktop.dory and exports
 * the FileChooser interface at /org/freedesktop/portal/desktop.  Every
 * OpenFile / SaveFile / SaveFiles call opens a picker window built around a
 * DoryFrame in picker mode, parented to the calling app's window through
 * xdg-foreign (Wayland handle "wayland:<handle>").  A Request object at
 * @handle supports Close.
 *
 * Option parsing adapted from xdg-desktop-portal-gtk's filechooser.c
 * (LGPL-2.1-or-later).
 */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

/* Export the interface on @connection.  Call once from the bus-acquired
 * handler.  Returns FALSE with @error set when export fails. */
gboolean dory_picker_export (GtkApplication *app, GDBusConnection *connection, GError **error);

G_END_DECLS

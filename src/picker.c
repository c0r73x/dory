/* picker.c: org.freedesktop.impl.portal.FileChooser backend.  STUB. */
#include "picker.h"

gboolean
dory_picker_export (GtkApplication *app, GDBusConnection *connection, GError **error)
{
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Not implemented");
  return FALSE;
}

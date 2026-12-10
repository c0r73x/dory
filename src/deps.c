/* deps.c: tells on stderr which optional helper programs are missing. */
#include "config.h"
#include "deps.h"

#include "util.h"

#define TUMBLER_NAME "org.freedesktop.thumbnails.Thumbnailer1"

static gboolean
have (const char *program)
{
  g_autofree char *path = g_find_program_in_path (program);
  return path != NULL;
}

static void
print_missing (GPtrArray *lines)
{
  if (lines->len == 0)
    return;
  g_printerr ("dory: some optional programs are missing:\n");
  for (guint i = 0; i < lines->len; i++)
    g_printerr ("  %s\n", (const char *) g_ptr_array_index (lines, i));
}

static gboolean
names_contain (GVariant *reply, const char *name)
{
  g_autofree const char **names = NULL;

  if (reply == NULL)
    return FALSE;
  g_variant_get (reply, "(^a&s)", &names);
  return names != NULL && g_strv_contains (names, name);
}

static void
on_running_names (GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr (GPtrArray) lines = user_data;
  g_autoptr (GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, NULL);

  if (reply != NULL && !names_contain (reply, TUMBLER_NAME))
    g_ptr_array_add (lines, g_strdup ("tumbler: no thumbnails (nothing provides " TUMBLER_NAME ")"));
  print_missing (lines);
}

static void
on_activatable_names (GObject *source, GAsyncResult *result, gpointer user_data)
{
  GDBusConnection *connection = G_DBUS_CONNECTION (source);
  g_autoptr (GPtrArray) lines = user_data;
  g_autoptr (GVariant) reply = g_dbus_connection_call_finish (connection, result, NULL);

  if (reply == NULL || names_contain (reply, TUMBLER_NAME))
    {
      print_missing (lines);
      return;
    }
  /* Not D-Bus activatable; it may still be running (started by hand). */
  g_dbus_connection_call (connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                          "org.freedesktop.DBus", "ListNames", NULL, G_VARIANT_TYPE ("(as)"),
                          G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_running_names,
                          g_steal_pointer (&lines));
}

void
dory_deps_check (GDBusConnection *session_bus)
{
  GPtrArray *lines = g_ptr_array_new_with_free_func (g_free);
  gboolean fd = have ("fd") || have ("fdfind");
  gboolean locate = have ("locate");

  if (!have ("rsync"))
    g_ptr_array_add (lines, g_strdup ("rsync: copying, and moving to another file system, will fail"));
  if (!have ("lsblk"))
    g_ptr_array_add (lines, g_strdup ("lsblk: drives are not listed in the sidebar"));
  if (!have ("udisksctl"))
    g_ptr_array_add (lines, g_strdup ("udisksctl: drives cannot be mounted, unmounted or ejected"));
  if (!fd && locate)
    g_ptr_array_add (lines, g_strdup ("fd (or fdfind): search uses the locate database, which can be out of date"));
  else if (!fd && have ("find"))
    g_ptr_array_add (lines, g_strdup ("fd (or fdfind) and locate: search uses find, which is slower"));
  else if (!fd)
    g_ptr_array_add (lines, g_strdup ("fd (or fdfind), locate and find: search finds nothing"));
  if (!have ("exiv2"))
    g_ptr_array_add (lines, g_strdup ("exiv2: no photo details (EXIF) in the preview"));
  if (!have ("ffprobe"))
    g_ptr_array_add (lines, g_strdup ("ffprobe: no audio and video details in the preview"));
  if (!have ("git"))
    g_ptr_array_add (lines, g_strdup ("git: no git status badges"));

  g_auto (GStrv) terminal = dory_find_terminal ();
  if (terminal == NULL)
    g_ptr_array_add (lines, g_strdup ("a terminal ($TERMINAL, foot, kitty, ...): \"Open in Terminal\" does nothing"));

  if (session_bus == NULL)
    {
      print_missing (lines);
      g_ptr_array_unref (lines);
      return;
    }
  g_dbus_connection_call (session_bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                          "org.freedesktop.DBus", "ListActivatableNames", NULL, G_VARIANT_TYPE ("(as)"),
                          G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_activatable_names, lines);
}

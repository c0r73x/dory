/* main.c: entry point.  `dory [DIR|FILE...]` or `dory --portal`. */
#include "config.h"
#include "dory-app.h"

#include <signal.h>

int
main (int argc, char **argv)
{
  /* Any Dory process may serve the FileChooser portal, and a portal backend
   * must not call portals itself: GTK would ask xdg-desktop-portal for
   * settings while the frontend waits for us (xdg-desktop-portal-gtk does
   * the same).  Settings then come from GSettings directly. */
  const char *debug = g_getenv ("GDK_DEBUG");
  g_autofree char *value = debug && *debug ? g_strconcat (debug, ",no-portals", NULL)
                                           : g_strdup ("no-portals");
  g_setenv ("GDK_DEBUG", value, TRUE);
  g_setenv ("GTK_USE_PORTAL", "0", TRUE);

  /* Writes to a helper that died (dory-player) must fail, not kill us. */
  signal (SIGPIPE, SIG_IGN);

  g_set_prgname ("dory");
  g_set_application_name ("Dory");

  g_autoptr (DoryApp) app = dory_app_new ();
  return g_application_run (G_APPLICATION (app), argc, argv);
}

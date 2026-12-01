/* main.c: entry point.  `dory [DIR|FILE...]` or `dory --portal`. */
#include "config.h"
#include "dory-app.h"

#include <string.h>

int
main (int argc, char **argv)
{
  gboolean portal = FALSE;

  /* --portal is handled before the application exists because it changes
   * the application id and flags. */
  for (int i = 1; i < argc; i++)
    if (strcmp (argv[i], "--portal") == 0)
      {
        portal = TRUE;
        memmove (&argv[i], &argv[i + 1], (size_t) (argc - i) * sizeof *argv);
        argc--;
        i--;
      }
    else if (strcmp (argv[i], "--version") == 0)
      {
        g_print ("dory %s\n", DORY_VERSION);
        return 0;
      }

  if (portal)
    {
      /* A portal backend must not call portals itself: GTK would ask
       * xdg-desktop-portal for settings while the frontend waits for us
       * (xdg-desktop-portal-gtk does the same). */
      const char *debug = g_getenv ("GDK_DEBUG");
      g_autofree char *value = debug && *debug ? g_strconcat (debug, ",no-portals", NULL)
                                               : g_strdup ("no-portals");
      g_setenv ("GDK_DEBUG", value, TRUE);
      g_setenv ("GTK_USE_PORTAL", "0", TRUE);
    }

  g_set_prgname ("dory");
  g_set_application_name ("Dory");

  g_autoptr (DoryApp) app = dory_app_new (portal);
  return g_application_run (G_APPLICATION (app), argc, argv);
}

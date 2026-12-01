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

  g_set_prgname ("dory");
  g_set_application_name ("Dory");

  g_autoptr (DoryApp) app = dory_app_new (portal);
  return g_application_run (G_APPLICATION (app), argc, argv);
}

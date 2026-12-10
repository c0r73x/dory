/* settings.c: persistent preferences in $XDG_CONFIG_HOME/dory/dory.ini. */
#include "settings.h"
#include "util.h"

#include <string.h>

#define GROUP "dory"
#define SAVE_DELAY_MS 500

typedef enum { TYPE_BOOL, TYPE_INT, TYPE_STRING } SettingType;

typedef struct
{
  const char *key;
  SettingType type;
  const char *def;      /* default, as it would appear in the key file */
  int min, max;         /* clamp for TYPE_INT */
} SettingSpec;

static const SettingSpec specs[] = {
  { DORY_SETTING_SHOW_HIDDEN,     TYPE_BOOL,   "false" },
  { DORY_SETTING_VIEW_MODE,       TYPE_STRING, "list" },
  { DORY_SETTING_ZOOM_LIST,       TYPE_INT,    "1",    0, 4 },
  { DORY_SETTING_ZOOM_GRID,       TYPE_INT,    "2",    0, 4 },
  { DORY_SETTING_SORT_COLUMN,     TYPE_STRING, "name" },
  { DORY_SETTING_SORT_DESCENDING, TYPE_BOOL,   "false" },
  { DORY_SETTING_WINDOW_WIDTH,    TYPE_INT,    "1000", 300, 10000 },
  { DORY_SETTING_WINDOW_HEIGHT,   TYPE_INT,    "650",  200, 10000 },
  { DORY_SETTING_PICKER_WIDTH,    TYPE_INT,    "900",  300, 10000 },
  { DORY_SETTING_PICKER_HEIGHT,   TYPE_INT,    "600",  200, 10000 },
  { DORY_SETTING_SIDEBAR_WIDTH,   TYPE_INT,    "200",  80,  1000 },
  { DORY_SETTING_PREVIEW_VISIBLE, TYPE_BOOL,   "false" },
  { DORY_SETTING_SIDEBAR_VISIBLE, TYPE_BOOL,   "true" },
  { DORY_SETTING_PREVIEW_WIDTH,   TYPE_INT,    "280",  120, 2000 },
  { DORY_SETTING_SINGLE_INSTANCE, TYPE_BOOL,  "true" },
  { DORY_SETTING_SHOW_GIT_STATUS, TYPE_BOOL,   "true" },
  { DORY_SETTING_SHOW_GIT_REPOS,  TYPE_BOOL,   "true" },
  { DORY_SETTING_SHOW_MOUNTS,     TYPE_BOOL,   "true" },
};

static GKeyFile *keyfile;
static char *filename;
static guint save_source;

static const SettingSpec *
find_spec (const char *key)
{
  for (size_t i = 0; i < G_N_ELEMENTS (specs); i++)
    if (strcmp (specs[i].key, key) == 0)
      return &specs[i];

  g_critical ("Unknown setting '%s'", key);
  return NULL;
}

void
dory_settings_init (void)
{
  if (keyfile != NULL)
    return;

  keyfile = g_key_file_new ();
  filename = g_build_filename (dory_config_dir (), "dory.ini", NULL);

  g_autoptr (GError) error = NULL;
  if (!g_key_file_load_from_file (keyfile, filename, G_KEY_FILE_KEEP_COMMENTS, &error)
      && !g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
    g_warning ("Could not read %s: %s", filename, error->message);
}

void
dory_settings_flush (void)
{
  g_clear_handle_id (&save_source, g_source_remove);
  if (keyfile == NULL)
    return;

  g_autoptr (GError) error = NULL;
  if (!g_key_file_save_to_file (keyfile, filename, &error))
    g_warning ("Could not save %s: %s", filename, error->message);
}

static gboolean
save_timeout (gpointer data)
{
  save_source = 0;
  dory_settings_flush ();
  return G_SOURCE_REMOVE;
}

static void
schedule_save (void)
{
  if (save_source == 0)
    save_source = g_timeout_add (SAVE_DELAY_MS, save_timeout, NULL);
}

gboolean
dory_settings_get_bool (const char *key)
{
  dory_settings_init ();
  const SettingSpec *spec = find_spec (key);
  g_return_val_if_fail (spec != NULL && spec->type == TYPE_BOOL, FALSE);

  g_autoptr (GError) error = NULL;
  gboolean value = g_key_file_get_boolean (keyfile, GROUP, key, &error);
  if (error != NULL)
    return strcmp (spec->def, "true") == 0;
  return value;
}

int
dory_settings_get_int (const char *key)
{
  dory_settings_init ();
  const SettingSpec *spec = find_spec (key);
  g_return_val_if_fail (spec != NULL && spec->type == TYPE_INT, 0);

  g_autoptr (GError) error = NULL;
  int value = g_key_file_get_integer (keyfile, GROUP, key, &error);
  if (error != NULL)
    value = (int) g_ascii_strtoll (spec->def, NULL, 10);
  return CLAMP (value, spec->min, spec->max);
}

const char *
dory_settings_get_string (const char *key)
{
  dory_settings_init ();
  const SettingSpec *spec = find_spec (key);
  g_return_val_if_fail (spec != NULL && spec->type == TYPE_STRING, "");

  /* Return a pointer that stays valid until the value changes: keep the
   * interned copy so callers need not free. */
  g_autofree char *value = g_key_file_get_string (keyfile, GROUP, key, NULL);
  if (value == NULL || value[0] == '\0')
    return spec->def;
  return g_intern_string (value);
}

void
dory_settings_set_bool (const char *key, gboolean value)
{
  dory_settings_init ();
  const SettingSpec *spec = find_spec (key);
  g_return_if_fail (spec != NULL && spec->type == TYPE_BOOL);

  g_key_file_set_boolean (keyfile, GROUP, key, value);
  schedule_save ();
}

void
dory_settings_set_int (const char *key, int value)
{
  dory_settings_init ();
  const SettingSpec *spec = find_spec (key);
  g_return_if_fail (spec != NULL && spec->type == TYPE_INT);

  g_key_file_set_integer (keyfile, GROUP, key, CLAMP (value, spec->min, spec->max));
  schedule_save ();
}

void
dory_settings_set_string (const char *key, const char *value)
{
  dory_settings_init ();
  const SettingSpec *spec = find_spec (key);
  g_return_if_fail (spec != NULL && spec->type == TYPE_STRING);
  g_return_if_fail (value != NULL);

  g_key_file_set_string (keyfile, GROUP, key, value);
  schedule_save ();
}

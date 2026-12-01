/* desktop-settings.c: GSettings org.gnome.desktop.* → GtkSettings. */
#include "desktop-settings.h"

#include <gtk/gtk.h>
#include <string.h>

typedef enum
{
  MAP_STRING,      /* string key → string property */
  MAP_INT,         /* int key → int property */
  MAP_BOOL,        /* boolean key → boolean property */
  MAP_COLOR_SCHEME,
  MAP_FONT_AA,     /* font-antialiasing → gtk-xft-antialias + gtk-xft-rgba */
  MAP_FONT_RGBA,   /* font-rgba-order → gtk-xft-rgba */
  MAP_FONT_HINT,   /* font-hinting → gtk-xft-hinting + gtk-xft-hintstyle */
  MAP_TEXT_SCALE,  /* text-scaling-factor → gtk-xft-dpi */
  MAP_CONTRAST,    /* high-contrast → gtk-interface-contrast */
} MapKind;

typedef struct
{
  const char *schema;
  const char *key;
  const char *property;
  MapKind kind;
} Mapping;

static const Mapping mappings[] = {
  { "org.gnome.desktop.interface", "gtk-theme", "gtk-theme-name", MAP_STRING },
  { "org.gnome.desktop.interface", "icon-theme", "gtk-icon-theme-name", MAP_STRING },
  { "org.gnome.desktop.interface", "font-name", "gtk-font-name", MAP_STRING },
  { "org.gnome.desktop.interface", "cursor-theme", "gtk-cursor-theme-name", MAP_STRING },
  { "org.gnome.desktop.interface", "cursor-size", "gtk-cursor-theme-size", MAP_INT },
  { "org.gnome.desktop.interface", "cursor-blink", "gtk-cursor-blink", MAP_BOOL },
  { "org.gnome.desktop.interface", "cursor-blink-time", "gtk-cursor-blink-time", MAP_INT },
  { "org.gnome.desktop.interface", "cursor-blink-timeout", "gtk-cursor-blink-timeout", MAP_INT },
  { "org.gnome.desktop.interface", "enable-animations", "gtk-enable-animations", MAP_BOOL },
  { "org.gnome.desktop.interface", "overlay-scrolling", "gtk-overlay-scrolling", MAP_BOOL },
  { "org.gnome.desktop.interface", "color-scheme", "gtk-interface-color-scheme", MAP_COLOR_SCHEME },
  { "org.gnome.desktop.interface", "font-antialiasing", NULL, MAP_FONT_AA },
  { "org.gnome.desktop.interface", "font-rgba-order", NULL, MAP_FONT_RGBA },
  { "org.gnome.desktop.interface", "font-hinting", NULL, MAP_FONT_HINT },
  { "org.gnome.desktop.interface", "text-scaling-factor", NULL, MAP_TEXT_SCALE },
  { "org.gnome.desktop.wm.preferences", "button-layout", "gtk-decoration-layout", MAP_STRING },
  { "org.gnome.desktop.a11y.interface", "high-contrast", NULL, MAP_CONTRAST },
};

/* One GSettings per schema; NULL when the schema is not installed. */
static GHashTable *schemas;

static GSettings *
get_schema (const char *id)
{
  return g_hash_table_lookup (schemas, id);
}

static gboolean
has_key (GSettings *settings, const char *key)
{
  g_autoptr (GSettingsSchema) schema = NULL;
  g_object_get (settings, "settings-schema", &schema, NULL);
  return schema != NULL && g_settings_schema_has_key (schema, key);
}

/* Sub-pixel order for gtk-xft-rgba: only meaningful with rgba antialiasing. */
static void
apply_rgba (GtkSettings *gtk)
{
  GSettings *s = get_schema ("org.gnome.desktop.interface");
  if (s == NULL || !has_key (s, "font-antialiasing") || !has_key (s, "font-rgba-order"))
    return;

  g_autofree char *aa = g_settings_get_string (s, "font-antialiasing");
  g_autofree char *order = g_settings_get_string (s, "font-rgba-order");
  const char *rgba = "none";
  if (g_strcmp0 (aa, "rgba") == 0 && order != NULL)
    rgba = order; /* "rgb", "bgr", "vrgb", "vbgr" are GTK's names too */
  g_object_set (gtk, "gtk-xft-rgba", rgba, NULL);
}

static void
apply (const Mapping *m)
{
  GtkSettings *gtk = gtk_settings_get_default ();
  GSettings *s = get_schema (m->schema);
  if (gtk == NULL || s == NULL || !has_key (s, m->key))
    return;

  switch (m->kind)
    {
    case MAP_STRING:
      {
        g_autofree char *value = g_settings_get_string (s, m->key);
        g_object_set (gtk, m->property, value, NULL);
      }
      break;

    case MAP_INT:
      g_object_set (gtk, m->property, g_settings_get_int (s, m->key), NULL);
      break;

    case MAP_BOOL:
      g_object_set (gtk, m->property, g_settings_get_boolean (s, m->key), NULL);
      break;

    case MAP_COLOR_SCHEME:
      {
        g_autofree char *value = g_settings_get_string (s, m->key);
#if GTK_CHECK_VERSION (4, 20, 0)
        GtkInterfaceColorScheme scheme = GTK_INTERFACE_COLOR_SCHEME_DEFAULT;
        if (g_strcmp0 (value, "prefer-dark") == 0)
          scheme = GTK_INTERFACE_COLOR_SCHEME_DARK;
        else if (g_strcmp0 (value, "prefer-light") == 0)
          scheme = GTK_INTERFACE_COLOR_SCHEME_LIGHT;
        g_object_set (gtk, m->property, scheme, NULL);
#else
        /* Before GTK 4.20 the theme only knows "prefer dark". */
        g_object_set (gtk, "gtk-application-prefer-dark-theme",
                      g_strcmp0 (value, "prefer-dark") == 0, NULL);
#endif
      }
      break;

    case MAP_FONT_AA:
      {
        g_autofree char *value = g_settings_get_string (s, m->key);
        g_object_set (gtk, "gtk-xft-antialias", g_strcmp0 (value, "none") == 0 ? 0 : 1, NULL);
        apply_rgba (gtk);
      }
      break;

    case MAP_FONT_RGBA:
      apply_rgba (gtk);
      break;

    case MAP_FONT_HINT:
      {
        g_autofree char *value = g_settings_get_string (s, m->key);
        const char *style = "hintslight";
        if (g_strcmp0 (value, "none") == 0)
          style = "hintnone";
        else if (g_strcmp0 (value, "medium") == 0)
          style = "hintmedium";
        else if (g_strcmp0 (value, "full") == 0)
          style = "hintfull";
        g_object_set (gtk,
                      "gtk-xft-hinting", g_strcmp0 (value, "none") == 0 ? 0 : 1,
                      "gtk-xft-hintstyle", style,
                      NULL);
      }
      break;

    case MAP_TEXT_SCALE:
      {
        double factor = g_settings_get_double (s, m->key);
        if (factor < 0.5 || factor > 3.0)
          factor = 1.0;
        /* gtk-xft-dpi is dots per inch × 1024. */
        g_object_set (gtk, "gtk-xft-dpi", (int) (96.0 * factor * 1024.0 + 0.5), NULL);
      }
      break;

    case MAP_CONTRAST:
#if GTK_CHECK_VERSION (4, 20, 0)
      g_object_set (gtk, "gtk-interface-contrast",
                    g_settings_get_boolean (s, m->key) ? GTK_INTERFACE_CONTRAST_MORE
                                                       : GTK_INTERFACE_CONTRAST_NO_PREFERENCE,
                    NULL);
#endif
      break;
    }
}

static void
on_changed (GSettings *settings, const char *key, gpointer user_data)
{
  g_autofree char *id = NULL;
  g_object_get (settings, "schema-id", &id, NULL);

  for (gsize i = 0; i < G_N_ELEMENTS (mappings); i++)
    if (strcmp (mappings[i].key, key) == 0 && g_strcmp0 (mappings[i].schema, id) == 0)
      apply (&mappings[i]);
}

void
dory_desktop_settings_init (void)
{
  if (schemas != NULL)
    return;

  schemas = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, g_object_unref);
  GSettingsSchemaSource *source = g_settings_schema_source_get_default ();

  for (gsize i = 0; i < G_N_ELEMENTS (mappings); i++)
    {
      const char *id = mappings[i].schema;
      if (g_hash_table_contains (schemas, id) || source == NULL)
        continue;

      /* g_settings_new() aborts on a missing schema, so look it up first. */
      g_autoptr (GSettingsSchema) schema = g_settings_schema_source_lookup (source, id, TRUE);
      if (schema == NULL)
        continue;

      GSettings *settings = g_settings_new_full (schema, NULL, NULL);
      g_signal_connect (settings, "changed", G_CALLBACK (on_changed), NULL);
      g_hash_table_insert (schemas, (gpointer) id, settings);
    }

  for (gsize i = 0; i < G_N_ELEMENTS (mappings); i++)
    apply (&mappings[i]);
}

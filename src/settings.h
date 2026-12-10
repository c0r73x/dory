/* settings.h: persistent preferences in $XDG_CONFIG_HOME/dory/dory.ini.
 *
 * Values are read once at startup; every setter schedules a debounced save.
 * Both the file manager and the picker share this file (show-hidden is
 * remembered in both modes).
 */
#pragma once

#include <glib.h>

G_BEGIN_DECLS

#define DORY_SETTING_SHOW_HIDDEN     "show-hidden"     /* bool,   default FALSE  */
#define DORY_SETTING_VIEW_MODE       "view-mode"       /* string, "list"|"grid", default "list" */
#define DORY_SETTING_ZOOM_LIST       "zoom-list"       /* int,    0..4, default 1 */
#define DORY_SETTING_ZOOM_GRID       "zoom-grid"       /* int,    0..4, default 2 */
#define DORY_SETTING_SORT_COLUMN     "sort-column"     /* string, "name"|"size"|"type"|"modified", default "name" */
#define DORY_SETTING_SORT_DESCENDING "sort-descending" /* bool,   default FALSE  */
#define DORY_SETTING_WINDOW_WIDTH    "window-width"    /* int,    default 1000 */
#define DORY_SETTING_WINDOW_HEIGHT   "window-height"   /* int,    default 650  */
#define DORY_SETTING_PICKER_WIDTH    "picker-width"    /* int,    default 900  */
#define DORY_SETTING_PICKER_HEIGHT   "picker-height"   /* int,    default 600  */
#define DORY_SETTING_SIDEBAR_WIDTH   "sidebar-width"   /* int,    default 200  */
#define DORY_SETTING_SIDEBAR_VISIBLE "sidebar-visible" /* bool,   default TRUE   */
#define DORY_SETTING_PREVIEW_VISIBLE "preview-visible" /* bool,   default FALSE  */
#define DORY_SETTING_PREVIEW_WIDTH   "preview-width"   /* int,    default 280  */
#define DORY_SETTING_SINGLE_INSTANCE "single-instance" /* bool,   default TRUE: `dory` reuses the running process */
#define DORY_SETTING_SHOW_GIT_STATUS "show-git-status"   /* bool, default TRUE: git state of each entry */
#define DORY_SETTING_SHOW_GIT_REPOS  "show-git-repos"    /* bool, default TRUE: mark folders that are git repositories */
#define DORY_SETTING_SHOW_MOUNTS     "show-mount-points" /* bool, default TRUE: mark folders something is mounted on */

/* Load the file (missing file = defaults).  Safe to call more than once. */
void dory_settings_init (void);

/* Write pending changes now (called on shutdown). */
void dory_settings_flush (void);

gboolean    dory_settings_get_bool   (const char *key);
int         dory_settings_get_int    (const char *key);
const char *dory_settings_get_string (const char *key); /* transfer none, never NULL */

void dory_settings_set_bool   (const char *key, gboolean value);
void dory_settings_set_int    (const char *key, int value);
void dory_settings_set_string (const char *key, const char *value);

G_END_DECLS

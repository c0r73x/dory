/* preview.h: the preview pane.
 *
 * Shows for one selected file: a large thumbnail (images, PDF, video) or the
 * first lines of text files; name, type, size, modified date; image
 * dimensions and EXIF (exiv2 -pa) when available; video/audio details
 * (ffprobe -v error -of flat -show_format -show_streams); permissions and
 * owner (read-only).  For folders: item count.  Nothing selected: the current
 * folder.  Multiple selected: count and total size.
 * External tools run asynchronously; a newer selection cancels them.
 */
#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define DORY_TYPE_PREVIEW (dory_preview_get_type ())
G_DECLARE_FINAL_TYPE (DoryPreview, dory_preview, DORY, PREVIEW, GtkWidget)

DoryPreview *dory_preview_new (void);

/* @files: GList of GFile* (not consumed).  NULL/empty: show @fallback (the
 * current folder) or nothing when that is NULL too. */
void dory_preview_set_files (DoryPreview *self, GList *files, GFile *fallback);

G_END_DECLS

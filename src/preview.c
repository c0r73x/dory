/* preview.c: the preview pane.
 *
 * Every dory_preview_set_files() call cancels the previous update's
 * GCancellable and clears the pane, so no stale data is ever shown.  All
 * disk access and external tools (ffprobe, exiv2) run asynchronously; their
 * callbacks check the update's cancellable before touching the widget.
 */
#include "config.h"

#include "preview.h"

#include "gtk-util.h"
#include "thumbnails.h"
#include "util.h"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PICTURE_MAX_HEIGHT 256
#define ICON_SIZE 128
#define IMAGE_MAX_BYTES (20 * 1024 * 1024)
#define IMAGE_BOX 512
#define TEXT_MAX_FILE (1024 * 1024)
#define TEXT_READ_BYTES 4096
#define TEXT_MAX_LINES 20
#define TOOL_TIMEOUT_S 15
#define TOOL_MAX_OUTPUT (4 * 1024 * 1024)
#define TOOL_READ_CHUNK 65536
#define FFPROBE_MAX_STREAMS 64
#define SCRIPT_DIR "preview.d"
#define SCRIPT_MAX_OUTPUT (64 * 1024)
#define SCRIPT_MAX_ROWS 32
#define SCRIPT_MAX_VALUE 4096

/* ------------------------------------------------------------------ */
/* dory-player's video frames: largest side asked for, and accepted. */
#define PLAYER_FRAME_MAX 1280
#define PLAYER_MAX_SIDE 4096

/* Height clamp for the picture (GtkPicture is final and has no max)    */
/* ------------------------------------------------------------------ */

#define DORY_TYPE_PREVIEW_CLAMP (dory_preview_clamp_get_type ())
G_DECLARE_FINAL_TYPE (DoryPreviewClamp, dory_preview_clamp,
                      DORY, PREVIEW_CLAMP, GtkWidget)

struct _DoryPreviewClamp
{
  GtkWidget parent_instance;
  GtkWidget *child;
  int max_height;
};

G_DEFINE_FINAL_TYPE (DoryPreviewClamp, dory_preview_clamp, GTK_TYPE_WIDGET)

static void
dory_preview_clamp_measure (GtkWidget      *widget,
                            GtkOrientation  orientation,
                            int             for_size,
                            int            *minimum,
                            int            *natural,
                            int            *minimum_baseline,
                            int            *natural_baseline)
{
  DoryPreviewClamp *self = DORY_PREVIEW_CLAMP (widget);
  int child_for = for_size;

  *minimum = 0;
  *natural = 0;
  if (self->child == NULL || !gtk_widget_should_layout (self->child))
    return;

  if (orientation == GTK_ORIENTATION_HORIZONTAL && for_size >= 0)
    child_for = MIN (for_size, self->max_height);
  gtk_widget_measure (self->child, orientation, child_for, minimum, natural,
                      NULL, NULL);
  if (orientation == GTK_ORIENTATION_VERTICAL)
    {
      *minimum = MIN (*minimum, self->max_height);
      *natural = MIN (*natural, self->max_height);
    }
}

static void
dory_preview_clamp_size_allocate (GtkWidget *widget,
                                  int        width,
                                  int        height,
                                  int        baseline)
{
  DoryPreviewClamp *self = DORY_PREVIEW_CLAMP (widget);

  if (self->child != NULL && gtk_widget_should_layout (self->child))
    gtk_widget_allocate (self->child, width, height, -1, NULL);
}

static GtkSizeRequestMode
dory_preview_clamp_get_request_mode (GtkWidget *widget)
{
  return GTK_SIZE_REQUEST_HEIGHT_FOR_WIDTH;
}

static void
dory_preview_clamp_dispose (GObject *object)
{
  DoryPreviewClamp *self = DORY_PREVIEW_CLAMP (object);

  g_clear_pointer (&self->child, gtk_widget_unparent);
  G_OBJECT_CLASS (dory_preview_clamp_parent_class)->dispose (object);
}

static void
dory_preview_clamp_class_init (DoryPreviewClampClass *klass)
{
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  G_OBJECT_CLASS (klass)->dispose = dory_preview_clamp_dispose;
  widget_class->measure = dory_preview_clamp_measure;
  widget_class->size_allocate = dory_preview_clamp_size_allocate;
  widget_class->get_request_mode = dory_preview_clamp_get_request_mode;
}

static void
dory_preview_clamp_init (DoryPreviewClamp *self)
{
  self->max_height = PICTURE_MAX_HEIGHT;
}

static void
clamp_set_child (DoryPreviewClamp *self, GtkWidget *child)
{
  self->child = child;
  gtk_widget_set_parent (child, GTK_WIDGET (self));
}

static void
clamp_set_max_height (DoryPreviewClamp *self, int max_height)
{
  max_height = CLAMP (max_height, 1, PICTURE_MAX_HEIGHT);
  if (self->max_height == max_height)
    return;
  self->max_height = max_height;
  gtk_widget_queue_resize (GTK_WIDGET (self));
}

/* ------------------------------------------------------------------ */
/* Widget                                                               */
/* ------------------------------------------------------------------ */

typedef enum
{
  ROW_TYPE,
  ROW_SIZE,
  ROW_CONTENTS,
  ROW_DIMENSIONS,
  ROW_CAMERA,
  ROW_LENS,
  ROW_DATE_TAKEN,
  ROW_EXPOSURE,
  ROW_FNUMBER,
  ROW_ISO,
  ROW_FOCAL,
  ROW_GPS,
  ROW_TITLE,
  ROW_ARTIST,
  ROW_ALBUM,
  ROW_TRACK,
  ROW_YEAR,
  ROW_GENRE,
  ROW_DURATION,
  ROW_VIDEO,
  ROW_AUDIO,
  ROW_BITRATE,
  ROW_MODIFIED,
  ROW_PERMISSIONS,
  ROW_OWNER,
  ROW_LOCATION,
  ROW_LINK,
  N_ROWS
} Row;

static const char *const row_keys[N_ROWS] = {
  [ROW_TYPE] = "Type",
  [ROW_SIZE] = "Size",
  [ROW_CONTENTS] = "Contents",
  [ROW_DIMENSIONS] = "Dimensions",
  [ROW_CAMERA] = "Camera",
  [ROW_LENS] = "Lens",
  [ROW_DATE_TAKEN] = "Date taken",
  [ROW_EXPOSURE] = "Exposure",
  [ROW_FNUMBER] = "F-number",
  [ROW_ISO] = "ISO",
  [ROW_FOCAL] = "Focal length",
  [ROW_GPS] = "GPS",
  [ROW_TITLE] = "Title",
  [ROW_ARTIST] = "Artist",
  [ROW_ALBUM] = "Album",
  [ROW_TRACK] = "Track",
  [ROW_YEAR] = "Year",
  [ROW_GENRE] = "Genre",
  [ROW_DURATION] = "Duration",
  [ROW_VIDEO] = "Video",
  [ROW_AUDIO] = "Audio",
  [ROW_BITRATE] = "Bitrate",
  [ROW_MODIFIED] = "Modified",
  [ROW_PERMISSIONS] = "Permissions",
  [ROW_OWNER] = "Owner",
  [ROW_LOCATION] = "Location",
  [ROW_LINK] = "Link target",
};

struct _DoryPreview
{
  GtkWidget parent_instance;

  GtkWidget *scroller;
  DoryPreviewClamp *clamp;
  GtkWidget *picture;
  GtkWidget *icon;
  GtkWidget *text_frame;
  GtkWidget *text_label;
  /* Playback runs in dory-player; nothing autoplays.  Video frames
   * replace the thumbnail in the picture above the controls. */
  GtkWidget *media_box;      /* play button, position, time */
  GtkWidget *play_button;
  GtkWidget *media_scale;
  GtkWidget *media_time;
  GtkWidget *media_error;
  gboolean media_video;
  GSubprocess *player;       /* dory-player, while it runs */
  GDataInputStream *player_out;
  GCancellable *player_cancel;
  gboolean player_playing;
  GtkWidget *name_label;
  GtkWidget *grid;
  GtkWidget *keys[N_ROWS];
  GtkWidget *values[N_ROWS];
  GPtrArray *extra;     /* labels of rows from preview.d scripts */
  int extra_rows;
  /* One slot per preview.d script of the current update, in name order:
   * its rows as a GStrv of key, value, key, value, ..., or NULL while it
   * runs or after it failed. */
  GPtrArray *script_rows;

  /* State of the current update; reset by every set_files call. */
  GCancellable *cancellable;
  GFile *file;
  GFileInfo *info;
};

G_DEFINE_FINAL_TYPE (DoryPreview, dory_preview, GTK_TYPE_WIDGET)

static void
row_set_key (DoryPreview *self, Row row, const char *key, const char *value)
{
  gboolean visible = value != NULL && *value != '\0';

  gtk_label_set_text (GTK_LABEL (self->keys[row]),
                      key != NULL ? key : row_keys[row]);
  gtk_label_set_text (GTK_LABEL (self->values[row]), visible ? value : "");
  gtk_widget_set_visible (self->keys[row], visible);
  gtk_widget_set_visible (self->values[row], visible);
}

static void
row_set (DoryPreview *self, Row row, const char *value)
{
  row_set_key (self, row, NULL, value);
}

static void
set_name (DoryPreview *self, const char *name)
{
  gtk_label_set_text (GTK_LABEL (self->name_label), name != NULL ? name : "");
  gtk_widget_set_visible (self->name_label, name != NULL && *name != '\0');
}

static void
show_icon (DoryPreview *self, GIcon *icon)
{
  if (icon == NULL)
    return;
  gtk_image_set_from_gicon (GTK_IMAGE (self->icon), icon);
  gtk_widget_set_visible (self->icon,
                          !gtk_widget_get_visible (GTK_WIDGET (self->clamp)));
}

static void
show_texture (DoryPreview *self, GdkTexture *texture)
{
  int scale = MAX (1, gtk_widget_get_scale_factor (GTK_WIDGET (self)));
  int height = gdk_texture_get_height (texture);

  gtk_picture_set_paintable (GTK_PICTURE (self->picture),
                             GDK_PAINTABLE (texture));
  clamp_set_max_height (self->clamp, (height + scale - 1) / scale);
  gtk_widget_set_visible (GTK_WIDGET (self->clamp), TRUE);
  gtk_widget_set_visible (self->icon, FALSE);
}

/* ------------------------------------------------------------------ */
/* Audio and video playback                                             */
/* ------------------------------------------------------------------ */

/* dory-player in the build tree next to this binary, then relative to
 * it (relocated installs such as an AppImage), then where meson put it. */
static char *
player_path (void)
{
  static char *path;
  static gboolean looked;

  if (looked)
    return path;
  looked = TRUE;

  g_autofree char *exe = g_file_read_link ("/proc/self/exe", NULL);
  g_autofree char *dir = exe ? g_path_get_dirname (exe) : NULL;
  char *candidates[] = {
    dir ? g_build_filename (dir, "dory-player", NULL) : NULL,
    dir ? g_build_filename (dir, "..", "libexec", "dory-player", NULL) : NULL,
    g_build_filename (DORY_LIBEXECDIR, "dory-player", NULL),
  };
  for (gsize i = 0; i < G_N_ELEMENTS (candidates); i++)
    {
      if (path == NULL && candidates[i] != NULL
          && g_file_test (candidates[i], G_FILE_TEST_IS_EXECUTABLE))
        path = g_steal_pointer (&candidates[i]);
      g_free (candidates[i]);
    }
  return path;
}

static void
media_show_error (DoryPreview *self, const char *message)
{
  gtk_label_set_text (GTK_LABEL (self->media_error), message);
  gtk_widget_set_visible (self->media_error, TRUE);
}

static void
media_set_playing (DoryPreview *self, gboolean playing)
{
  self->player_playing = playing;
  gtk_button_set_icon_name (GTK_BUTTON (self->play_button),
                            playing ? "media-playback-pause-symbolic"
                                    : "media-playback-start-symbolic");
  gtk_widget_set_tooltip_text (self->play_button, playing ? "Pause" : "Play");
}

static char *
format_time (gint64 usec)
{
  gint64 s = MAX (usec, 0) / G_USEC_PER_SEC;

  if (s >= 3600)
    return g_strdup_printf ("%" G_GINT64_FORMAT ":%02d:%02d", s / 3600,
                            (int) (s / 60 % 60), (int) (s % 60));
  return g_strdup_printf ("%d:%02d", (int) (s / 60), (int) (s % 60));
}

/* Stops the player, if one runs.  Killing is fine: it holds no
 * state worth keeping. */
static void
player_stop (DoryPreview *self)
{
  if (self->player_cancel != NULL)
    g_cancellable_cancel (self->player_cancel);
  g_clear_object (&self->player_cancel);
  g_clear_object (&self->player_out);
  if (self->player != NULL)
    g_subprocess_force_exit (self->player);
  g_clear_object (&self->player);
}

static void
player_send (DoryPreview *self, const char *command)
{
  if (self->player == NULL)
    return;
  GOutputStream *in = g_subprocess_get_stdin_pipe (self->player);
  g_autofree char *line = g_strconcat (command, "\n", NULL);
  /* A short write to a pipe that poll says is writable does not block.
   * When the player is gone the write fails (SIGPIPE is ignored, see
   * main.c) and its closed stdout ends playback anyway. */
  if (g_pollable_output_stream_is_writable (G_POLLABLE_OUTPUT_STREAM (in)))
    g_output_stream_write_all (in, line, strlen (line), NULL, NULL, NULL);
}

typedef struct
{
  DoryPreview *self;
  GCancellable *cancel;
  /* A frame being read: its pixels follow its "frame" line. */
  guint8 *pixels;
  gsize size;
  int width, height;
  gsize stride;
} PlayerRead;

static void player_read_next (DoryPreview *self);

static void
player_read_free (PlayerRead *pr)
{
  g_object_unref (pr->cancel);
  g_object_unref (pr->self);
  g_free (pr->pixels);
  g_free (pr);
}

static void
player_waited_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  PlayerRead *pr = data;
  GSubprocess *proc = G_SUBPROCESS (source);

  if (g_subprocess_wait_finish (proc, res, NULL)
      && !g_cancellable_is_cancelled (pr->cancel)
      && !g_subprocess_get_successful (proc))
    {
      /* Not cancelled, so this is still the current player's run (a new
       * one cancels the old run first). */
      media_show_error (pr->self, "The player stopped unexpectedly.");
    }
  player_read_free (pr);
}

/* The player's stdout ended: it exited, find out how. */
static void
player_exited (DoryPreview *self, PlayerRead *pr)
{
  GSubprocess *proc = self->player;

  g_clear_object (&self->player_out);
  self->player = NULL;
  media_set_playing (self, FALSE);
  g_subprocess_wait_async (proc, pr->cancel, player_waited_cb, pr);
  g_object_unref (proc);
}

static void
player_frame_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  PlayerRead *pr = data;
  DoryPreview *self = pr->self;
  gsize got = 0;
  gboolean ok = g_input_stream_read_all_finish (G_INPUT_STREAM (source), res, &got, NULL);

  if (g_cancellable_is_cancelled (pr->cancel))
    {
      player_read_free (pr);
      return;
    }
  if (!ok || got != pr->size)
    {
      player_exited (self, pr);
      return;
    }

  g_autoptr (GBytes) bytes = g_bytes_new_take (g_steal_pointer (&pr->pixels), pr->size);
  g_autoptr (GdkTexture) texture =
    gdk_memory_texture_new (pr->width, pr->height, GDK_MEMORY_R8G8B8A8, bytes, pr->stride);
  show_texture (self, texture);
  player_read_free (pr);
  player_read_next (self);
}

/* Starts reading the pixels after a "frame <width> <height> <stride>"
 * line.  FALSE if the header makes no sense; the stream cannot be read
 * on after that. */
static gboolean
player_read_frame (DoryPreview *self, PlayerRead *pr, const char *header)
{
  char *end = NULL;
  gint64 width = g_ascii_strtoll (header, &end, 10);
  gint64 height = g_ascii_strtoll (end, &end, 10);
  gint64 stride = g_ascii_strtoll (end, &end, 10);

  if (*end != '\0' || width < 1 || height < 1 || width > PLAYER_MAX_SIDE
      || height > PLAYER_MAX_SIDE || stride < width * 4 || stride > width * 4 + 64)
    return FALSE;
  pr->width = (int) width;
  pr->height = (int) height;
  pr->stride = (gsize) stride;
  pr->size = pr->stride * (gsize) height;
  pr->pixels = g_malloc (pr->size);
  /* player_out is buffered: whatever it holds already is read first. */
  g_input_stream_read_all_async (G_INPUT_STREAM (self->player_out), pr->pixels, pr->size,
                                 G_PRIORITY_DEFAULT, pr->cancel, player_frame_cb, pr);
  return TRUE;
}

static void
player_line (DoryPreview *self, const char *line)
{
  if (g_str_has_prefix (line, "pos "))
    {
      char *end = NULL;
      gint64 ts = g_ascii_strtoll (line + 4, &end, 10);
      gint64 duration = g_ascii_strtoll (end, &end, 10);
      gboolean playing = g_ascii_strtoll (end, NULL, 10) != 0;
      g_autofree char *now = format_time (ts);
      g_autofree char *total = format_time (duration);
      g_autofree char *text = g_strdup_printf ("%s / %s", now, total);

      if (duration > 0)
        {
          gtk_range_set_range (GTK_RANGE (self->media_scale), 0, (double) duration);
          gtk_range_set_value (GTK_RANGE (self->media_scale), (double) ts);
          gtk_widget_set_sensitive (self->media_scale, TRUE);
        }
      gtk_label_set_text (GTK_LABEL (self->media_time), text);
      media_set_playing (self, playing);
    }
  else if (strcmp (line, "ended") == 0)
    media_set_playing (self, FALSE);
  else if (g_str_has_prefix (line, "error "))
    {
      g_autofree char *text = g_strdup_printf ("Cannot play: %s", line + 6);
      media_show_error (self, text);
    }
}

static void
player_read_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  PlayerRead *pr = data;
  g_autofree char *line = g_data_input_stream_read_line_finish (G_DATA_INPUT_STREAM (source),
                                                                res, NULL, NULL);
  DoryPreview *self = pr->self;

  if (g_cancellable_is_cancelled (pr->cancel))
    {
      player_read_free (pr);
      return;
    }
  if (line == NULL)
    {
      player_exited (self, pr);
      return;
    }
  if (g_str_has_prefix (line, "frame "))
    {
      if (player_read_frame (self, pr, line + 6))
        return;
      /* Out of step with the player: stop it, as if it had crashed. */
      g_subprocess_force_exit (self->player);
      player_exited (self, pr);
      return;
    }
  player_line (self, line);
  player_read_free (pr);
  player_read_next (self);
}

static void
player_read_next (DoryPreview *self)
{
  PlayerRead *pr = g_new0 (PlayerRead, 1);

  pr->self = g_object_ref (self);
  pr->cancel = g_object_ref (self->player_cancel);
  g_data_input_stream_read_line_async (self->player_out, G_PRIORITY_DEFAULT,
                                       pr->cancel, player_read_cb, pr);
}

/* Video frames come at the picture's width in pixels, no larger than
 * PLAYER_FRAME_MAX: the picture shows them without scaling up. */
static GSubprocess *
player_spawn (DoryPreview *self)
{
  const char *player = player_path ();
  g_autofree char *path = g_file_get_path (self->file);
  g_autoptr (GError) error = NULL;
  g_autoptr (GStrvBuilder) argv = g_strv_builder_new ();
  g_auto (GStrv) args = NULL;
  GSubprocess *proc;

  if (player == NULL || path == NULL)
    return NULL;
  g_strv_builder_add (argv, player);
  if (self->media_video)
    {
      int scale = MAX (1, gtk_widget_get_scale_factor (GTK_WIDGET (self)));
      int side = CLAMP (gtk_widget_get_width (GTK_WIDGET (self)) * scale, 320, PLAYER_FRAME_MAX);

      g_strv_builder_add (argv, "--size");
      g_strv_builder_take (argv, g_strdup_printf ("%dx%d", side, side));
    }
  g_strv_builder_add_many (argv, "--", path, NULL);
  args = g_strv_builder_end (argv);
  proc = g_subprocess_newv ((const char *const *) args,
                            G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE,
                            &error);
  if (proc == NULL)
    {
      g_autofree char *text = g_strdup_printf ("Cannot play: %s", error->message);
      media_show_error (self, text);
    }
  return proc;
}

static void
on_play_clicked (GtkButton *button, gpointer data)
{
  DoryPreview *self = data;

  if (self->file == NULL)
    return;
  gtk_widget_set_visible (self->media_error, FALSE);

  if (self->player != NULL)
    {
      player_send (self, self->player_playing ? "pause" : "play");
      return;
    }
  player_stop (self);   /* a finished run's leftovers */
  self->player = player_spawn (self);
  if (self->player == NULL)
    return;
  self->player_cancel = g_cancellable_new ();
  self->player_out = g_data_input_stream_new (g_subprocess_get_stdout_pipe (self->player));
  player_read_next (self);
  media_set_playing (self, TRUE);
}

static gboolean
on_scale_change_value (GtkRange *range, GtkScrollType scroll, double value, gpointer data)
{
  DoryPreview *self = data;
  g_autofree char *command = NULL;

  if (self->player == NULL)
    return TRUE;
  command = g_strdup_printf ("seek %" G_GINT64_FORMAT, (gint64) value);
  player_send (self, command);
  return FALSE;
}

static void
media_offer (DoryPreview *self, gboolean video)
{
  if (player_path () == NULL)
    return;
  self->media_video = video;
  media_set_playing (self, FALSE);
  gtk_widget_set_sensitive (self->media_scale, FALSE);
  gtk_range_set_value (GTK_RANGE (self->media_scale), 0);
  gtk_label_set_text (GTK_LABEL (self->media_time), "");
  gtk_widget_set_visible (self->media_box, TRUE);
}

static void
media_reset (DoryPreview *self)
{
  player_stop (self);
  self->player_playing = FALSE;
  gtk_widget_set_visible (self->media_box, FALSE);
  gtk_widget_set_visible (self->media_error, FALSE);
}

/* Hidden pane, closed window: stop the sound. */
static void
on_preview_unmap (GtkWidget *widget, gpointer data)
{
  DoryPreview *self = DORY_PREVIEW (widget);

  if (self->player_playing)
    player_send (self, "pause");
}

static void
preview_reset (DoryPreview *self)
{
  media_reset (self);
  if (self->cancellable != NULL)
    g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
  g_clear_object (&self->file);
  g_clear_object (&self->info);

  gtk_picture_set_paintable (GTK_PICTURE (self->picture), NULL);
  gtk_widget_set_visible (GTK_WIDGET (self->clamp), FALSE);
  gtk_image_clear (GTK_IMAGE (self->icon));
  gtk_widget_set_visible (self->icon, FALSE);
  gtk_label_set_text (GTK_LABEL (self->text_label), "");
  gtk_widget_set_visible (self->text_frame, FALSE);
  set_name (self, NULL);
  for (int i = 0; i < N_ROWS; i++)
    row_set (self, i, NULL);
  if (self->extra != NULL)
    {
      for (guint i = 0; i < self->extra->len; i++)
        gtk_grid_remove (GTK_GRID (self->grid), g_ptr_array_index (self->extra, i));
      g_ptr_array_set_size (self->extra, 0);
    }
  self->extra_rows = 0;
  if (self->script_rows != NULL)
    g_ptr_array_set_size (self->script_rows, 0);
}

/* ------------------------------------------------------------------ */
/* Async operation context                                              */
/* ------------------------------------------------------------------ */

typedef void (*ToolParseFunc) (DoryPreview *self, const char *output);

static GtkWidget *key_label_new (void);
static GtkWidget *value_label_new (void);

/* Holds the update's cancellable; @self is only valid while that is not
 * cancelled (dispose and every new update cancel it). */
typedef struct
{
  DoryPreview *self;
  GCancellable *cancellable;
  GFile *file;
  GFileEnumerator *enumerator;
  guint64 count;
  GSubprocess *proc;
  GCancellable *io_cancel;  /* the reads and the wait of a tool */
  GByteArray *output;
  gsize max_output;
  char *name;               /* a preview.d script's file name, else NULL */
  pid_t pgid;               /* a script's process group (its pid), else 0 */
  gboolean truncated;       /* stopped at max_output */
  gboolean timed_out;
  gulong cancel_id;
  guint timeout_id;
  ToolParseFunc parse;
  int slot;                 /* a script's index in script_rows, else -1 */
} Op;

static Op *
op_new (DoryPreview *self, GFile *file)
{
  Op *op = g_new0 (Op, 1);

  op->self = self;
  op->cancellable = g_object_ref (self->cancellable);
  op->file = file != NULL ? g_object_ref (file) : NULL;
  op->slot = -1;
  return op;
}

static void
op_free (Op *op)
{
  if (op->cancel_id != 0)
    g_cancellable_disconnect (op->cancellable, op->cancel_id);
  g_clear_handle_id (&op->timeout_id, g_source_remove);
  g_clear_object (&op->proc);
  g_clear_object (&op->io_cancel);
  g_clear_pointer (&op->output, g_byte_array_unref);
  g_free (op->name);
  if (op->enumerator != NULL)
    g_file_enumerator_close_async (op->enumerator, G_PRIORITY_LOW, NULL,
                                   NULL, NULL);
  g_clear_object (&op->enumerator);
  g_clear_object (&op->file);
  g_clear_object (&op->cancellable);
  g_free (op);
}

static gboolean
op_dead (Op *op)
{
  return g_cancellable_is_cancelled (op->cancellable);
}

/* ------------------------------------------------------------------ */
/* Formatting helpers                                                   */
/* ------------------------------------------------------------------ */

static char *
content_type_mime (const char *content_type)
{
  char *mime;

  if (content_type == NULL)
    return NULL;
  mime = g_content_type_get_mime_type (content_type);
  return mime != NULL ? mime : g_strdup (content_type);
}

static gboolean
mime_has_prefix (const char *content_type, const char *prefix)
{
  g_autofree char *mime = content_type_mime (content_type);

  return mime != NULL && g_str_has_prefix (mime, prefix);
}

static char *
format_permissions (guint32 mode)
{
  char s[10];

  s[0] = mode & S_IRUSR ? 'r' : '-';
  s[1] = mode & S_IWUSR ? 'w' : '-';
  if (mode & S_ISUID)
    s[2] = mode & S_IXUSR ? 's' : 'S';
  else
    s[2] = mode & S_IXUSR ? 'x' : '-';
  s[3] = mode & S_IRGRP ? 'r' : '-';
  s[4] = mode & S_IWGRP ? 'w' : '-';
  if (mode & S_ISGID)
    s[5] = mode & S_IXGRP ? 's' : 'S';
  else
    s[5] = mode & S_IXGRP ? 'x' : '-';
  s[6] = mode & S_IROTH ? 'r' : '-';
  s[7] = mode & S_IWOTH ? 'w' : '-';
  if (mode & S_ISVTX)
    s[8] = mode & S_IXOTH ? 't' : 'T';
  else
    s[8] = mode & S_IXOTH ? 'x' : '-';
  s[9] = '\0';

  if (mode & 07000)
    return g_strdup_printf ("%s (%04o)", s, mode & 07777);
  return g_strdup_printf ("%s (%03o)", s, mode & 0777);
}

static char *
format_dimensions (int width, int height)
{
  return g_strdup_printf ("%d × %d pixels", width, height);
}

/* Formats @value with up to @digits decimals, without trailing zeros. */
static char *
format_number (double value, int digits)
{
  char buf[G_ASCII_DTOSTR_BUF_SIZE];
  char format[8];
  char *dot;
  gsize len;

  g_snprintf (format, sizeof format, "%%.%df", CLAMP (digits, 0, 6));
  g_ascii_formatd (buf, sizeof buf, format, value);
  dot = strchr (buf, '.');
  if (dot != NULL)
    {
      len = strlen (buf);
      while (len > 0 && buf[len - 1] == '0')
        buf[--len] = '\0';
      if (len > 0 && buf[len - 1] == '.')
        buf[--len] = '\0';
    }
  return g_strdup (buf);
}

static char *
format_duration (double seconds)
{
  guint64 total;

  if (!(seconds >= 0) || seconds > 1e9)
    return NULL;
  total = (guint64) (seconds + 0.5);
  if (total >= 3600)
    return g_strdup_printf ("%" G_GUINT64_FORMAT ":%02u:%02u", total / 3600,
                            (guint) (total / 60 % 60), (guint) (total % 60));
  return g_strdup_printf ("%u:%02u", (guint) (total / 60),
                          (guint) (total % 60));
}

/* ------------------------------------------------------------------ */
/* Thread jobs                                                          */
/* ------------------------------------------------------------------ */

typedef struct
{
  GFile *file;
  GPtrArray *files;
  int box;
  gboolean load;
} JobData;

static void
job_data_free (gpointer data)
{
  JobData *j = data;

  g_clear_object (&j->file);
  g_clear_pointer (&j->files, g_ptr_array_unref);
  g_free (j);
}

static GTask *
job_new (Op *op, GAsyncReadyCallback callback, JobData *data)
{
  GTask *task = g_task_new (NULL, op->cancellable, callback, op);

  g_task_set_task_data (task, data, job_data_free);
  return task;
}

/* Image: dimensions and optionally a scaled texture. */

typedef struct
{
  GdkTexture *texture;
  int width;
  int height;
} ImageResult;

static void
image_result_free (gpointer data)
{
  ImageResult *r = data;

  g_clear_object (&r->texture);
  g_free (r);
}

static GdkTexture *
texture_from_pixbuf (GdkPixbuf *pixbuf)
{
  g_autoptr(GBytes) pixels = gdk_pixbuf_read_pixel_bytes (pixbuf);

  return gdk_memory_texture_new (gdk_pixbuf_get_width (pixbuf),
                                 gdk_pixbuf_get_height (pixbuf),
                                 gdk_pixbuf_get_has_alpha (pixbuf)
                                   ? GDK_MEMORY_R8G8B8A8
                                   : GDK_MEMORY_R8G8B8,
                                 pixels,
                                 (gsize) gdk_pixbuf_get_rowstride (pixbuf));
}

static void
image_thread (GTask        *task,
              gpointer      source_object,
              gpointer      task_data,
              GCancellable *cancellable)
{
  JobData *j = task_data;
  ImageResult *r = g_new0 (ImageResult, 1);
  g_autofree char *path = g_file_get_path (j->file);

  if (path != NULL)
    gdk_pixbuf_get_file_info (path, &r->width, &r->height);

  if (j->load && !g_cancellable_is_cancelled (cancellable))
    {
      g_autoptr(GdkPixbuf) pixbuf = NULL;

      if (path != NULL && r->width > 0 && r->height > 0)
        {
          if (r->width > j->box || r->height > j->box)
            pixbuf = gdk_pixbuf_new_from_file_at_scale (path, j->box, j->box,
                                                        TRUE, NULL);
          else
            pixbuf = gdk_pixbuf_new_from_file (path, NULL);
        }
      if (pixbuf != NULL)
        {
          g_autoptr(GdkPixbuf) oriented =
            gdk_pixbuf_apply_embedded_orientation (pixbuf);

          if (oriented != NULL)
            r->texture = texture_from_pixbuf (oriented);
        }
      else
        r->texture = gdk_texture_new_from_file (j->file, NULL);

      if (r->texture != NULL && (r->width <= 0 || r->height <= 0)
          && pixbuf == NULL)
        {
          r->width = gdk_texture_get_width (r->texture);
          r->height = gdk_texture_get_height (r->texture);
        }
    }

  g_task_return_pointer (task, r, image_result_free);
}

static void
image_done_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  ImageResult *r = g_task_propagate_pointer (G_TASK (res), NULL);

  if (r != NULL && !op_dead (op))
    {
      if (r->width > 0 && r->height > 0)
        {
          g_autofree char *dims = format_dimensions (r->width, r->height);

          row_set (op->self, ROW_DIMENSIONS, dims);
        }
      if (r->texture != NULL)
        show_texture (op->self, r->texture);
    }
  g_clear_pointer (&r, image_result_free);
  op_free (op);
}

static void
start_image_job (DoryPreview *self, GFile *file, gboolean load)
{
  int scale = MAX (1, gtk_widget_get_scale_factor (GTK_WIDGET (self)));
  JobData *j = g_new0 (JobData, 1);
  g_autoptr(GTask) task = NULL;

  j->file = g_object_ref (file);
  j->load = load;
  j->box = IMAGE_BOX * scale;
  task = job_new (op_new (self, file), image_done_cb, j);
  g_task_run_in_thread (task, image_thread);
}

/* Text: the first few KB of a text file. */

static void
text_thread (GTask        *task,
             gpointer      source_object,
             gpointer      task_data,
             GCancellable *cancellable)
{
  JobData *j = task_data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GFileInputStream) stream = NULL;
  g_autofree char *buf = g_malloc (TEXT_READ_BYTES + 1);
  g_autofree char *valid = NULL;
  const char *end = NULL;
  gsize n = 0;
  gsize lines = 0;

  stream = g_file_read (j->file, cancellable, &error);
  if (stream == NULL
      || !g_input_stream_read_all (G_INPUT_STREAM (stream), buf,
                                   TEXT_READ_BYTES, &n, cancellable, &error))
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  /* Do not turn a multi-byte sequence cut at the end into garbage. */
  if (n == TEXT_READ_BYTES && !g_utf8_validate_len (buf, n, &end)
      && (gsize) (end - buf) + 4 > n)
    n = (gsize) (end - buf);
  for (gsize i = 0; i < n; i++)
    if (buf[i] == '\0')
      buf[i] = ' ';

  valid = g_utf8_make_valid (buf, (gssize) n);
  for (char *p = valid; *p != '\0'; p++)
    if (*p == '\n' && ++lines >= TEXT_MAX_LINES)
      {
        *p = '\0';
        break;
      }
  g_strchomp (valid);
  g_task_return_pointer (task, g_steal_pointer (&valid), g_free);
}

static void
text_done_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  g_autofree char *text = g_task_propagate_pointer (G_TASK (res), NULL);

  if (!op_dead (op))
    {
      DoryPreview *self = op->self;

      if (text != NULL && *text != '\0')
        {
          gtk_label_set_text (GTK_LABEL (self->text_label), text);
          gtk_widget_set_visible (self->text_frame, TRUE);
          gtk_widget_set_visible (self->icon, FALSE);
        }
    }
  op_free (op);
}

static void
start_text_job (DoryPreview *self, GFile *file)
{
  JobData *j = g_new0 (JobData, 1);
  g_autoptr(GTask) task = NULL;

  j->file = g_object_ref (file);
  task = job_new (op_new (self, file), text_done_cb, j);
  g_task_run_in_thread (task, text_thread);
}

/* Multiple selection: total size of the non-directories. */

typedef struct
{
  guint64 total;
  guint files;
  guint dirs;
} SumResult;

static void
sum_thread (GTask        *task,
            gpointer      source_object,
            gpointer      task_data,
            GCancellable *cancellable)
{
  JobData *j = task_data;
  SumResult *r = g_new0 (SumResult, 1);

  for (guint i = 0; i < j->files->len; i++)
    {
      g_autoptr(GFileInfo) info = NULL;

      if (g_cancellable_is_cancelled (cancellable))
        break;
      info = g_file_query_info (g_ptr_array_index (j->files, i),
                                G_FILE_ATTRIBUTE_STANDARD_TYPE ","
                                G_FILE_ATTRIBUTE_STANDARD_SIZE,
                                G_FILE_QUERY_INFO_NONE, cancellable, NULL);
      if (info == NULL)
        continue;
      if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
        r->dirs++;
      else
        {
          goffset size = g_file_info_get_size (info);

          r->files++;
          if (size > 0 && r->total <= G_MAXUINT64 - (guint64) size)
            r->total += (guint64) size;
        }
    }
  g_task_return_pointer (task, r, g_free);
}

static void
sum_done_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  g_autofree SumResult *r = g_task_propagate_pointer (G_TASK (res), NULL);

  if (r != NULL && !op_dead (op))
    {
      g_autofree char *size = g_format_size_full (r->total,
                                                  G_FORMAT_SIZE_LONG_FORMAT);
      g_autofree char *contents = NULL;

      if (r->dirs > 0 && r->files > 0)
        contents = g_strdup_printf ("%u %s, %u %s", r->files,
                                    r->files == 1 ? "file" : "files", r->dirs,
                                    r->dirs == 1 ? "folder" : "folders");
      else if (r->dirs > 0)
        contents = g_strdup_printf ("%u %s", r->dirs,
                                    r->dirs == 1 ? "folder" : "folders");
      else
        contents = g_strdup_printf ("%u %s", r->files,
                                    r->files == 1 ? "file" : "files");
      row_set (op->self, ROW_CONTENTS, contents);
      row_set_key (op->self, ROW_SIZE, "Total size", size);
    }
  op_free (op);
}

/* ------------------------------------------------------------------ */
/* Folder item count                                                    */
/* ------------------------------------------------------------------ */

static void count_next_cb (GObject *source, GAsyncResult *res, gpointer data);

static void
count_finish (Op *op, const GError *error)
{
  if (error != NULL)
    row_set (op->self, ROW_CONTENTS, error->message);
  else
    {
      g_autofree char *count = dory_format_item_count (op->count);

      row_set (op->self, ROW_CONTENTS, count);
    }
  op_free (op);
}

static void
count_enumerate_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  g_autoptr(GError) error = NULL;

  op->enumerator = g_file_enumerate_children_finish (G_FILE (source), res,
                                                     &error);
  if (op_dead (op))
    {
      op_free (op);
      return;
    }
  if (op->enumerator == NULL)
    {
      count_finish (op, error);
      return;
    }
  g_file_enumerator_next_files_async (op->enumerator, 256, G_PRIORITY_LOW,
                                      op->cancellable, count_next_cb, op);
}

static void
count_next_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  g_autoptr(GError) error = NULL;
  GList *infos;

  infos = g_file_enumerator_next_files_finish (G_FILE_ENUMERATOR (source),
                                               res, &error);
  if (op_dead (op))
    {
      g_list_free_full (infos, g_object_unref);
      op_free (op);
      return;
    }
  if (infos == NULL)
    {
      count_finish (op, error);
      return;
    }
  op->count += g_list_length (infos);
  g_list_free_full (infos, g_object_unref);
  g_file_enumerator_next_files_async (op->enumerator, 256, G_PRIORITY_LOW,
                                      op->cancellable, count_next_cb, op);
}

static void
start_count (DoryPreview *self, GFile *file)
{
  Op *op = op_new (self, file);

  row_set (self, ROW_CONTENTS, "Counting…");
  g_file_enumerate_children_async (file, G_FILE_ATTRIBUTE_STANDARD_NAME,
                                   G_FILE_QUERY_INFO_NONE, G_PRIORITY_LOW,
                                   op->cancellable, count_enumerate_cb, op);
}

/* ------------------------------------------------------------------ */
/* External tools                                                       */
/* ------------------------------------------------------------------ */

static const char *
tool_path (const char *name)
{
  static GHashTable *paths;   /* name -> path or "" (not found) */
  const char *path;

  if (paths == NULL)
    paths = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  path = g_hash_table_lookup (paths, name);
  if (path == NULL)
    {
      char *found = g_find_program_in_path (name);

      path = found != NULL ? found : g_strdup ("");
      g_hash_table_insert (paths, g_strdup (name), (char *) path);
    }
  return *path != '\0' ? path : NULL;
}

/* Ends a tool: kills it (a preview.d script with its whole process
 * group, so a child left behind cannot hold stdout open) and stops the
 * reads; the read or wait callback then frees the op. */
static void
tool_stop (Op *op)
{
  /* By pgid, not the live pid: the script may already have exited and
   * left a child that still holds stdout. */
  if (op->pgid > 0)
    kill (-op->pgid, SIGKILL);
  g_subprocess_force_exit (op->proc);
  g_cancellable_cancel (op->io_cancel);
}

static void
tool_cancelled_cb (GCancellable *cancellable, gpointer data)
{
  tool_stop (data);
}

static gboolean
tool_timeout_cb (gpointer data)
{
  Op *op = data;

  op->timeout_id = 0;
  op->timed_out = TRUE;
  tool_stop (op);
  return G_SOURCE_REMOVE;
}

/* Frees @op after its reads or wait failed (cancelled, or stopped). */
static void
tool_abandon (Op *op, const GError *error)
{
  if (!op_dead (op))
    {
      if (op->timed_out && op->name != NULL)
        g_printerr ("dory: preview script %s took longer than %d s and was stopped\n",
                    op->name, TOOL_TIMEOUT_S);
      else if (!op->timed_out)
        g_debug ("preview tool failed: %s", error->message);
    }
  op_free (op);
}

static void script_finished (DoryPreview *self, int slot, const char *output);

/* Hands the collected output, NUL-terminated, to the parser. */
static void
tool_parse (Op *op)
{
  const char *output;

  g_byte_array_append (op->output, (const guint8 *) "", 1);
  output = (const char *) op->output->data;
  if (op->slot >= 0)
    script_finished (op->self, op->slot, output);
  else
    op->parse (op->self, output);
}

static void
tool_waited_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  g_autoptr(GError) error = NULL;

  if (!g_subprocess_wait_finish (G_SUBPROCESS (source), res, &error) || op_dead (op))
    {
      tool_abandon (op, error);
      return;
    }

  /* A script's rows count only if it ran to a clean end (or was stopped
   * for writing too much, which keeps the first part).  Dory's own tools
   * exit non-zero for mere warnings, so their output is always parsed. */
  if (op->name != NULL && !op->truncated
      && !(g_subprocess_get_if_exited (op->proc) && g_subprocess_get_exit_status (op->proc) == 0))
    {
      if (g_subprocess_get_if_signaled (op->proc))
        g_printerr ("dory: preview script %s was killed by signal %d; its rows are not shown\n",
                    op->name, g_subprocess_get_term_sig (op->proc));
      else
        g_printerr ("dory: preview script %s failed with exit status %d; its rows are not shown\n",
                    op->name, g_subprocess_get_exit_status (op->proc));
      op_free (op);
      return;
    }

  tool_parse (op);
  op_free (op);
}

static void tool_read_cb (GObject *source, GAsyncResult *res, gpointer data);

static void
tool_read_next (Op *op)
{
  g_input_stream_read_bytes_async (g_subprocess_get_stdout_pipe (op->proc), TOOL_READ_CHUNK,
                                   G_PRIORITY_LOW, op->io_cancel, tool_read_cb, op);
}

/* Reads stdout in chunks up to max_output, so a tool that writes without
 * end costs bounded memory; then waits for the exit status. */
static void
tool_read_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) bytes = g_input_stream_read_bytes_finish (G_INPUT_STREAM (source), res, &error);

  if (bytes == NULL)
    {
      tool_abandon (op, error);
      return;
    }

  gsize len = g_bytes_get_size (bytes);
  if (len > 0)
    {
      gsize room = op->max_output - op->output->len;
      g_byte_array_append (op->output, g_bytes_get_data (bytes, NULL), MIN (len, room));
      if (len >= room)
        {
          op->truncated = TRUE;
          tool_stop (op);   /* cancels io_cancel; wait below would fail */
          if (!op_dead (op))
            tool_parse (op);
          op_free (op);
          return;
        }
      tool_read_next (op);
      return;
    }

  /* EOF.  A process that closed stdout may still be running: the
   * timeout keeps covering the wait. */
  g_subprocess_wait_async (op->proc, op->io_cancel, tool_waited_cb, op);
}

/* A preview.d script gets a process group of its own (see tool_stop). */
static void
script_child_setup (gpointer data)
{
  setsid ();
}

/* Runs @argv; @parse gets its stdout.  Dory's own tools run in the C
 * locale with stderr silenced; a preview.d script (@content_type !=
 * NULL) keeps the user's environment and stderr, and gets
 * DORY_CONTENT_TYPE. */
static void
start_tool (DoryPreview         *self,
            GFile               *file,
            const char *const   *argv,
            const char          *content_type,
            int                  slot,
            ToolParseFunc        parse)
{
  g_autoptr(GError) error = NULL;
  gboolean script = slot >= 0;
  GSubprocess *proc;
  Op *op;

  g_autoptr(GSubprocessLauncher) launcher =
    g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE
                               | (script ? 0 : G_SUBPROCESS_FLAGS_STDERR_SILENCE));
  /* stdin at EOF instead of inheriting ours. */
  g_subprocess_launcher_set_stdin_file_path (launcher, "/dev/null");
  if (script)
    {
      g_subprocess_launcher_setenv (launcher, "DORY_CONTENT_TYPE", content_type, TRUE);
      g_subprocess_launcher_set_child_setup (launcher, script_child_setup, NULL, NULL);
    }
  else
    /* The parsers expect untranslated output with "." decimals. */
    g_subprocess_launcher_setenv (launcher, "LC_ALL", "C.UTF-8", TRUE);
  proc = g_subprocess_launcher_spawnv (launcher, argv, &error);
  if (proc == NULL)
    {
      if (script)
        g_printerr ("dory: cannot run preview script %s: %s\n", argv[0], error->message);
      else
        g_debug ("cannot run %s: %s", argv[0], error->message);
      return;
    }

  op = op_new (self, file);
  op->proc = proc;
  op->parse = parse;
  op->slot = slot;
  op->io_cancel = g_cancellable_new ();
  op->output = g_byte_array_new ();
  op->max_output = script ? SCRIPT_MAX_OUTPUT : TOOL_MAX_OUTPUT;
  op->name = script ? g_path_get_basename (argv[0]) : NULL;
  if (script)
    op->pgid = (pid_t) atoi (g_subprocess_get_identifier (proc));
  op->cancel_id = g_cancellable_connect (op->cancellable,
                                         G_CALLBACK (tool_cancelled_cb), op,
                                         NULL);
  op->timeout_id = g_timeout_add_seconds (TOOL_TIMEOUT_S, tool_timeout_cb, op);
  tool_read_next (op);
}

/* ffprobe -of flat: lines of key=value, strings quoted and backslash
 * escaped. */
static GHashTable *
parse_flat (const char *output)
{
  GHashTable *table = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                             g_free);
  g_auto(GStrv) lines = g_strsplit (output, "\n", -1);

  for (char **l = lines; *l != NULL; l++)
    {
      char *eq = strchr (*l, '=');
      char *value;
      GString *s;

      if (eq == NULL)
        continue;
      *eq = '\0';
      value = eq + 1;
      g_strchomp (value);
      s = g_string_new (NULL);
      if (*value == '"')
        {
          for (char *p = value + 1; *p != '\0' && *p != '"'; p++)
            {
              if (*p == '\\' && p[1] != '\0')
                p++;
              g_string_append_c (s, *p);
            }
        }
      else
        g_string_append (s, value);
      g_hash_table_replace (table, g_strdup (*l), g_string_free (s, FALSE));
    }
  return table;
}

static const char *
flat_get (GHashTable *table, int stream, const char *key)
{
  g_autofree char *full = NULL;
  const char *value;

  if (stream < 0)
    full = g_strdup_printf ("format.%s", key);
  else
    full = g_strdup_printf ("streams.stream.%d.%s", stream, key);
  value = g_hash_table_lookup (table, full);
  if (value == NULL || *value == '\0' || strcmp (value, "N/A") == 0
      || strcmp (value, "unknown") == 0)
    return NULL;
  return value;
}

static double
parse_rate (const char *rate)
{
  guint64 num, den;
  g_auto(GStrv) parts = NULL;

  if (rate == NULL)
    return 0;
  parts = g_strsplit (rate, "/", 2);
  if (parts[0] == NULL || parts[1] == NULL
      || !g_ascii_string_to_unsigned (parts[0], 10, 0, G_MAXUINT32, &num, NULL)
      || !g_ascii_string_to_unsigned (parts[1], 10, 0, G_MAXUINT32, &den, NULL)
      || num == 0 || den == 0)
    return 0;
  return (double) num / (double) den;
}

static char *
describe_codec (GHashTable *table, int stream)
{
  const char *codec = flat_get (table, stream, "codec_name");
  const char *profile = flat_get (table, stream, "profile");

  if (codec == NULL)
    return g_strdup ("unknown codec");
  if (profile != NULL)
    return g_strdup_printf ("%s (%s)", codec, profile);
  return g_strdup (codec);
}

/* Tags as ffprobe names them, lower-cased (ID3 and MP4 tags come out in
 * lower case, Vorbis comments as written), and the row each one fills.
 * The first one present wins. */
static const struct
{
  const char *tag;
  Row row;
} media_tags[] = {
  { "title", ROW_TITLE },
  { "artist", ROW_ARTIST },
  { "album_artist", ROW_ARTIST },
  { "albumartist", ROW_ARTIST },
  { "album", ROW_ALBUM },
  { "track", ROW_TRACK },
  { "tracknumber", ROW_TRACK },
  { "date", ROW_YEAR },
  { "year", ROW_YEAR },
  { "originaldate", ROW_YEAR },
  { "genre", ROW_GENRE },
};

/* Tags live in the container (MP3, FLAC, MP4) or, for Ogg and Opus, in
 * the audio stream. */
static void
show_media_tags (DoryPreview *self, GHashTable *table, int audio)
{
  g_autofree char *stream_prefix = audio >= 0 ? g_strdup_printf ("streams.stream.%d.tags.", audio)
                                              : NULL;
  g_autoptr (GHashTable) tags = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  GHashTableIter iter;
  const char *key;
  const char *value;

  g_hash_table_iter_init (&iter, table);
  while (g_hash_table_iter_next (&iter, (gpointer *) &key, (gpointer *) &value))
    {
      const char *name = NULL;

      if (g_str_has_prefix (key, "format.tags."))
        name = key + strlen ("format.tags.");
      else if (stream_prefix != NULL && g_str_has_prefix (key, stream_prefix))
        name = key + strlen (stream_prefix);
      if (name == NULL || value == NULL || *value == '\0')
        continue;
      /* The container's tag wins over the stream's. */
      char *lower = g_ascii_strdown (name, -1);
      if (g_str_has_prefix (key, "format.") || !g_hash_table_contains (tags, lower))
        g_hash_table_replace (tags, lower, (gpointer) value);
      else
        g_free (lower);
    }

  gboolean done[N_ROWS] = { FALSE };
  for (gsize i = 0; i < G_N_ELEMENTS (media_tags); i++)
    {
      Row row = media_tags[i].row;
      const char *text = g_hash_table_lookup (tags, media_tags[i].tag);

      if (done[row] || text == NULL)
        continue;
      g_autofree char *valid = g_utf8_make_valid (text, -1);
      g_strstrip (valid);
      if (*valid == '\0')
        continue;
      if (row == ROW_YEAR && strlen (valid) > 10)
        valid[10] = '\0';   /* a full timestamp: the date is enough */
      row_set (self, row, valid);
      done[row] = TRUE;
    }
}

static void
parse_ffprobe (DoryPreview *self, const char *output)
{
  g_autoptr(GHashTable) table = parse_flat (output);
  const char *value;
  int video = -1;
  int audio = -1;
  guint64 bitrate;

  for (int i = 0; i < FFPROBE_MAX_STREAMS; i++)
    {
      const char *type = flat_get (table, i, "codec_type");
      const char *pic = flat_get (table, i, "disposition.attached_pic");

      if (type == NULL)
        break;
      if (video < 0 && strcmp (type, "video") == 0
          && (pic == NULL || strcmp (pic, "1") != 0))
        video = i;
      else if (audio < 0 && strcmp (type, "audio") == 0)
        audio = i;
    }

  show_media_tags (self, table, audio);

  value = flat_get (table, -1, "duration");
  if (value != NULL)
    {
      g_autofree char *duration = format_duration (g_ascii_strtod (value,
                                                                   NULL));

      row_set (self, ROW_DURATION, duration);
    }

  if (video >= 0)
    {
      g_autofree char *codec = describe_codec (table, video);
      GString *s = g_string_new (codec);
      const char *w = flat_get (table, video, "width");
      const char *h = flat_get (table, video, "height");
      double fps = parse_rate (flat_get (table, video, "avg_frame_rate"));
      g_autofree char *text = NULL;

      if (fps <= 0)
        fps = parse_rate (flat_get (table, video, "r_frame_rate"));
      if (w != NULL && h != NULL)
        g_string_append_printf (s, ", %s × %s", w, h);
      if (fps > 0 && fps < 1000)
        {
          g_autofree char *rate = format_number (fps, 2);

          g_string_append_printf (s, ", %s fps", rate);
        }
      text = g_string_free (s, FALSE);
      row_set (self, ROW_VIDEO, text);
    }

  if (audio >= 0)
    {
      g_autofree char *codec = describe_codec (table, audio);
      GString *s = g_string_new (codec);
      const char *layout = flat_get (table, audio, "channel_layout");
      const char *channels = flat_get (table, audio, "channels");
      const char *rate = flat_get (table, audio, "sample_rate");
      g_autofree char *text = NULL;
      guint64 hz;

      if (layout != NULL)
        g_string_append_printf (s, ", %s", layout);
      else if (channels != NULL)
        g_string_append_printf (s, ", %s %s", channels,
                                strcmp (channels, "1") == 0 ? "channel"
                                                            : "channels");
      if (rate != NULL
          && g_ascii_string_to_unsigned (rate, 10, 1, G_MAXUINT32, &hz, NULL))
        {
          g_autofree char *khz = format_number ((double) hz / 1000.0, 3);

          g_string_append_printf (s, ", %s kHz", khz);
        }
      text = g_string_free (s, FALSE);
      row_set (self, ROW_AUDIO, text);
    }

  value = flat_get (table, -1, "bit_rate");
  if (value != NULL
      && g_ascii_string_to_unsigned (value, 10, 1, G_MAXUINT64, &bitrate,
                                     NULL))
    {
      g_autofree char *text = g_strdup_printf ("%" G_GUINT64_FORMAT " kb/s",
                                               (bitrate + 500) / 1000);

      row_set (self, ROW_BITRATE, text);
    }
}

/* exiv2 -pa: "key  type  count  value" with the value translated to a
 * readable form; the value may contain spaces. */
static GHashTable *
parse_exiv2_lines (const char *output)
{
  GHashTable *table = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                             g_free);
  g_auto(GStrv) lines = g_strsplit (output, "\n", -1);

  for (char **l = lines; *l != NULL; l++)
    {
      char *p = *l;
      char *key = p;
      char *key_end;

      while (*p != '\0' && !g_ascii_isspace (*p))
        p++;
      key_end = p;
      /* Skip the type and count columns. */
      for (int col = 0; col < 2; col++)
        {
          while (*p != '\0' && g_ascii_isspace (*p))
            p++;
          while (*p != '\0' && !g_ascii_isspace (*p))
            p++;
        }
      while (*p != '\0' && g_ascii_isspace (*p))
        p++;
      if (key_end == key || *p == '\0')
        continue;
      *key_end = '\0';
      g_strchomp (p);
      if (*p != '\0' && !g_hash_table_contains (table, key))
        g_hash_table_insert (table, g_strdup (key), g_strdup (p));
    }
  return table;
}

static void
parse_exiv2 (DoryPreview *self, const char *output)
{
  g_autoptr(GHashTable) t = parse_exiv2_lines (output);
  const char *make = g_hash_table_lookup (t, "Exif.Image.Make");
  const char *model = g_hash_table_lookup (t, "Exif.Image.Model");
  const char *lens = g_hash_table_lookup (t, "Exif.Photo.LensModel");
  const char *date = g_hash_table_lookup (t, "Exif.Photo.DateTimeOriginal");
  const char *iso = g_hash_table_lookup (t, "Exif.Photo.ISOSpeedRatings");
  const char *lat = g_hash_table_lookup (t, "Exif.GPSInfo.GPSLatitude");
  const char *lat_ref = g_hash_table_lookup (t, "Exif.GPSInfo.GPSLatitudeRef");
  const char *lon = g_hash_table_lookup (t, "Exif.GPSInfo.GPSLongitude");
  const char *lon_ref = g_hash_table_lookup (t,
                                             "Exif.GPSInfo.GPSLongitudeRef");

  if (make != NULL || model != NULL)
    {
      g_autofree char *camera = NULL;

      if (make != NULL && model != NULL
          && !g_str_has_prefix (model, make))
        camera = g_strdup_printf ("%s %s", make, model);
      else
        camera = g_strdup (model != NULL ? model : make);
      row_set (self, ROW_CAMERA, camera);
    }

  if (lens == NULL)
    lens = g_hash_table_lookup (t, "Exif.Photo.LensSpecification");
  row_set (self, ROW_LENS, lens);

  if (date == NULL)
    date = g_hash_table_lookup (t, "Exif.Image.DateTime");
  if (date != NULL)
    {
      g_autofree char *pretty = g_strdup (date);

      /* "YYYY:MM:DD HH:MM:SS" -> "YYYY-MM-DD HH:MM:SS" */
      if (strlen (pretty) >= 10 && pretty[4] == ':' && pretty[7] == ':')
        pretty[4] = pretty[7] = '-';
      row_set (self, ROW_DATE_TAKEN, pretty);
    }

  row_set (self, ROW_EXPOSURE,
           g_hash_table_lookup (t, "Exif.Photo.ExposureTime"));
  row_set (self, ROW_FNUMBER, g_hash_table_lookup (t, "Exif.Photo.FNumber"));
  if (iso == NULL)
    iso = g_hash_table_lookup (t, "Exif.Photo.PhotographicSensitivity");
  row_set (self, ROW_ISO, iso);
  row_set (self, ROW_FOCAL,
           g_hash_table_lookup (t, "Exif.Photo.FocalLength"));

  if (lat != NULL && lon != NULL)
    {
      g_autofree char *gps = g_strdup_printf ("%s %s, %s %s", lat,
                                              lat_ref != NULL ? lat_ref : "",
                                              lon,
                                              lon_ref != NULL ? lon_ref : "");

      row_set (self, ROW_GPS, gps);
    }
}

static void
start_ffprobe (DoryPreview *self, GFile *file, const char *path)
{
  const char *ffprobe = tool_path ("ffprobe");
  g_autofree char *input = NULL;

  if (ffprobe == NULL)
    return;
  /* "file:" stops ffprobe from parsing "proto:" in names; "--" ends option
   * parsing so the operand is never read as an option. */
  input = g_strconcat ("file:", path, NULL);
  {
    const char *const argv[] = {
      ffprobe, "-v", "error", "-of", "flat", "-show_format", "-show_streams",
      "--", input, NULL
    };

    start_tool (self, file, argv, NULL, -1, parse_ffprobe);
  }
}

/* ------------------------------------------------------------------ */
/* preview.d scripts                                                    */
/* ------------------------------------------------------------------ */

/* Executables in preview.d (see list_scripts_thread) run for every
 * previewed local file: argv[1] is its absolute path, $DORY_CONTENT_TYPE its MIME
 * type.  Each stdout line "Key<TAB>Value" adds a row under Dory's own;
 * other lines are ignored.  Same 15 s timeout as Dory's own tools. */

static void
add_extra_row (DoryPreview *self, const char *key, const char *value)
{
  GtkWidget *k = key_label_new ();
  GtkWidget *v = value_label_new ();
  int row = N_ROWS + self->extra_rows++;

  gtk_label_set_text (GTK_LABEL (k), key);
  gtk_label_set_text (GTK_LABEL (v), value);
  gtk_grid_attach (GTK_GRID (self->grid), k, 0, row, 1, 1);
  gtk_grid_attach (GTK_GRID (self->grid), v, 1, row, 1, 1);
  g_ptr_array_add (self->extra, k);
  g_ptr_array_add (self->extra, v);
}

/* Rebuilds the script rows from all finished scripts, in script name
 * order, whatever order they finished in.  A key that an earlier script
 * already gave is left out, so with two scripts for the same type the
 * first one by name wins. */
static void
render_script_rows (DoryPreview *self)
{
  g_autoptr (GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);

  for (guint i = 0; i < self->extra->len; i++)
    gtk_grid_remove (GTK_GRID (self->grid), g_ptr_array_index (self->extra, i));
  g_ptr_array_set_size (self->extra, 0);
  self->extra_rows = 0;

  for (guint s = 0; s < self->script_rows->len; s++)
    {
      char **rows = g_ptr_array_index (self->script_rows, s);

      for (int i = 0; rows != NULL && rows[i] != NULL && rows[i + 1] != NULL; i += 2)
        {
          if (self->extra_rows >= SCRIPT_MAX_ROWS)
            return;
          if (g_hash_table_add (seen, rows[i]))
            add_extra_row (self, rows[i], rows[i + 1]);
        }
    }
}

/* Parses a script's "Key<TAB>Value" lines into its slot. */
static void
script_finished (DoryPreview *self, int slot, const char *output)
{
  g_autofree char *text = g_utf8_make_valid (output, MIN (strlen (output), SCRIPT_MAX_OUTPUT));
  g_auto (GStrv) lines = g_strsplit (text, "\n", -1);
  g_autoptr (GStrvBuilder) rows = g_strv_builder_new ();

  if ((guint) slot >= self->script_rows->len)
    return;
  for (int i = 0, n = 0; lines[i] != NULL && n < SCRIPT_MAX_ROWS; i++)
    {
      char *tab = strchr (lines[i], '\t');

      if (tab == NULL)
        continue;
      *tab = '\0';
      char *key = g_strstrip (lines[i]);
      char *value = g_strstrip (tab + 1);
      if (*key == '\0' || *value == '\0')
        continue;
      if (strlen (value) > SCRIPT_MAX_VALUE)
        *g_utf8_find_prev_char (value, value + SCRIPT_MAX_VALUE + 1) = '\0';
      g_strv_builder_add_many (rows, key, value, NULL);
      n++;
    }
  g_ptr_array_index (self->script_rows, slot) = g_strv_builder_end (rows);
  render_script_rows (self);
}

typedef struct
{
  DoryPreview *self;   /* not a ref: the callback only runs if not cancelled */
  GFile *file;
  char *path;
  char *content_type;
} ScriptRun;

static void
script_run_free (ScriptRun *run)
{
  g_object_unref (run->file);
  g_free (run->path);
  g_free (run->content_type);
  g_free (run);
}

/* Adds dir's scripts to @scripts, except names an earlier directory
 * already had (@seen): a file there, executable or not, decides. */
static void
add_scripts_from (const char *dir_path, GHashTable *seen, GPtrArray *scripts)
{
  g_autoptr (GDir) dir = g_dir_open (dir_path, 0, NULL);
  const char *name;

  while (dir != NULL && (name = g_dir_read_name (dir)) != NULL)
    {
      if (name[0] == '.' || g_str_has_suffix (name, "~") || g_hash_table_contains (seen, name))
        continue;
      g_hash_table_add (seen, g_strdup (name));
      char *path = g_build_filename (dir_path, name, NULL);
      if (g_file_test (path, G_FILE_TEST_IS_REGULAR) && g_file_test (path, G_FILE_TEST_IS_EXECUTABLE))
        g_ptr_array_add (scripts, path);
      else
        g_free (path);
    }
}

static int
compare_basenames (gconstpointer a, gconstpointer b)
{
  const char *pa = *(const char *const *) a;
  const char *pb = *(const char *const *) b;

  return strcmp (strrchr (pa, '/') + 1, strrchr (pb, '/') + 1);
}

/* Worker thread: the paths of the preview.d scripts, sorted by name.
 * $XDG_CONFIG_HOME/dory/preview.d comes first, then dory/preview.d in
 * each $XDG_DATA_DIRS and in Dory's own datadir, where Dory installs
 * its scripts.  A user's file with an installed script's name replaces
 * it; one that is not executable (an empty file) turns it off. */
static void
list_scripts_thread (GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable)
{
  g_autoptr (GHashTable) seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GPtrArray) dirs = g_ptr_array_new_with_free_func (g_free);
  GPtrArray *scripts = g_ptr_array_new_with_free_func (g_free);
  const char *const *data_dirs = g_get_system_data_dirs ();

  g_ptr_array_add (dirs, g_build_filename (g_get_user_config_dir (), "dory", SCRIPT_DIR, NULL));
  for (int i = 0; data_dirs[i] != NULL; i++)
    g_ptr_array_add (dirs, g_build_filename (data_dirs[i], "dory", SCRIPT_DIR, NULL));
  g_ptr_array_add (dirs, g_build_filename (DORY_DATADIR, "dory", SCRIPT_DIR, NULL));

  for (guint i = 0; i < dirs->len; i++)
    {
      const char *dir = g_ptr_array_index (dirs, i);
      gboolean repeated = FALSE;

      /* $XDG_DATA_DIRS usually holds DORY_DATADIR already. */
      for (guint j = 0; j < i && !repeated; j++)
        repeated = strcmp (dir, g_ptr_array_index (dirs, j)) == 0;
      if (!repeated)
        add_scripts_from (dir, seen, scripts);
    }
  g_ptr_array_sort (scripts, compare_basenames);
  g_task_return_pointer (task, scripts, (GDestroyNotify) g_ptr_array_unref);
}

static void
on_scripts_listed (GObject *source, GAsyncResult *result, gpointer user_data)
{
  ScriptRun *run = g_task_get_task_data (G_TASK (result));
  g_autoptr (GPtrArray) scripts = g_task_propagate_pointer (G_TASK (result), NULL);

  /* NULL when the preview moved on (the update's cancellable fired). */
  if (scripts == NULL)
    return;
  g_ptr_array_set_size (run->self->script_rows, scripts->len);
  for (guint i = 0; i < scripts->len; i++)
    {
      const char *const argv[] = { g_ptr_array_index (scripts, i), run->path, NULL };

      start_tool (run->self, run->file, argv, run->content_type, (int) i, NULL);
    }
}

static void
start_scripts (DoryPreview *self, GFile *file, const char *path, const char *content_type)
{
  ScriptRun *run = g_new0 (ScriptRun, 1);
  g_autoptr (GTask) task = g_task_new (NULL, self->cancellable, on_scripts_listed, NULL);

  run->self = self;
  run->file = g_object_ref (file);
  run->path = g_strdup (path);
  run->content_type = g_strdup (content_type);
  g_task_set_task_data (task, run, (GDestroyNotify) script_run_free);
  g_task_set_return_on_cancel (task, TRUE);
  g_task_run_in_thread (task, list_scripts_thread);
}

static void
start_exiv2 (DoryPreview *self, GFile *file, const char *path)
{
  const char *exiv2 = tool_path ("exiv2");

  if (exiv2 == NULL || path[0] != '/')
    return;
  /* exiv2 has no "--"; an absolute path can never be read as an option or
   * as an action name. */
  {
    const char *const argv[] = { exiv2, "-q", "-pa", path, NULL };

    start_tool (self, file, argv, NULL, -1, parse_exiv2);
  }
}

/* ------------------------------------------------------------------ */
/* Updates                                                              */
/* ------------------------------------------------------------------ */

static gboolean
info_is_image (GFileInfo *info)
{
  const char *ct = g_file_info_get_content_type (info);

  return ct != NULL && mime_has_prefix (ct, "image/");
}

static goffset
info_size (GFileInfo *info)
{
  if (!g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_SIZE))
    return -1;
  return g_file_info_get_size (info);
}

static void
maybe_load_image (DoryPreview *self)
{
  goffset size = info_size (self->info);

  if (info_is_image (self->info) && size > 0 && size < IMAGE_MAX_BYTES)
    start_image_job (self, self->file, TRUE);
}

/* Shows a thumbnail; an image whose thumbnail is clearly smaller than the
 * picture area (only a smaller flavour was cached) is loaded as well. */
static void
show_thumbnail (DoryPreview *self, GdkTexture *texture)
{
  int scale = MAX (1, gtk_widget_get_scale_factor (GTK_WIDGET (self)));
  int target = PICTURE_MAX_HEIGHT * scale;

  show_texture (self, texture);
  if (MAX (gdk_texture_get_width (texture), gdk_texture_get_height (texture))
      < target * 3 / 4)
    maybe_load_image (self);
}

static void
thumbnail_cb (GFile *file, GdkTexture *texture, gpointer user_data)
{
  DoryPreview *self = user_data;

  /* Only called while the update that asked is current. */
  if (texture != NULL)
    show_thumbnail (self, texture);
  else
    maybe_load_image (self);
}

static void
show_info (DoryPreview *self, GFile *file, GFileInfo *info)
{
  const char *ct = NULL;
  gboolean is_dir = dory_info_is_dir (info);
  goffset size = info_size (info);
  g_autofree char *path = g_file_get_path (file);
  g_autoptr(GDateTime) modified = NULL;
  g_autoptr(GFile) parent = NULL;
  int scale = MAX (1, gtk_widget_get_scale_factor (GTK_WIDGET (self)));

  g_set_object (&self->file, file);
  g_set_object (&self->info, info);

  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE))
    ct = g_file_info_get_content_type (info);
  else if (g_file_info_has_attribute (info,
                                      G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE))
    ct = g_file_info_get_attribute_string (
      info, G_FILE_ATTRIBUTE_STANDARD_FAST_CONTENT_TYPE);

  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME))
    set_name (self, g_file_info_get_display_name (info));

  g_autofree char *local = g_file_get_path (self->file);
  if (dory_info_is_dir (info) && dory_path_is_network_mount (local))
    {
      g_autoptr (GIcon) remote = g_themed_icon_new_with_default_fallbacks ("folder-remote");
      show_icon (self, remote);
    }
  else if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_STANDARD_ICON))
    show_icon (self, g_file_info_get_icon (info));

  if (ct != NULL)
    {
      g_autofree char *desc = g_content_type_get_description (ct);
      g_autofree char *mime = content_type_mime (ct);
      g_autofree char *type = NULL;

      if (mime != NULL && desc != NULL && strcmp (desc, mime) != 0)
        type = g_strdup_printf ("%s (%s)", desc, mime);
      else
        type = g_strdup (desc != NULL ? desc : mime);
      row_set (self, ROW_TYPE, type);
    }

  if (is_dir)
    start_count (self, file);
  else if (size >= 0)
    {
      g_autofree char *text = g_format_size_full ((guint64) size,
                                                  G_FORMAT_SIZE_LONG_FORMAT);

      row_set (self, ROW_SIZE, text);
    }

  modified = dory_info_get_modified (info);
  if (modified != NULL)
    {
      g_autofree char *text = dory_format_date (modified);

      row_set (self, ROW_MODIFIED, text);
    }

  if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_UNIX_MODE))
    {
      g_autofree char *text = format_permissions (
        g_file_info_get_attribute_uint32 (info, G_FILE_ATTRIBUTE_UNIX_MODE));

      row_set (self, ROW_PERMISSIONS, text);
    }

  {
    const char *user = g_file_info_get_attribute_string (
      info, G_FILE_ATTRIBUTE_OWNER_USER);
    const char *group = g_file_info_get_attribute_string (
      info, G_FILE_ATTRIBUTE_OWNER_GROUP);
    g_autofree char *owner = NULL;

    if (user != NULL && group != NULL)
      owner = g_strdup_printf ("%s:%s", user, group);
    else if (user != NULL)
      owner = g_strdup (user);
    else if (g_file_info_has_attribute (info, G_FILE_ATTRIBUTE_UNIX_UID))
      owner = g_strdup_printf ("%u", g_file_info_get_attribute_uint32 (
                                       info, G_FILE_ATTRIBUTE_UNIX_UID));
    row_set (self, ROW_OWNER, owner);
  }

  parent = g_file_get_parent (file);
  if (parent != NULL)
    {
      g_autofree char *location = dory_file_get_display_path (parent);

      row_set (self, ROW_LOCATION, location);
    }

  if (g_file_info_get_attribute_boolean (info,
                                         G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK))
    row_set (self, ROW_LINK,
             g_file_info_get_attribute_byte_string (
               info, G_FILE_ATTRIBUTE_STANDARD_SYMLINK_TARGET));

  if (is_dir)
    return;

  if (ct != NULL && size > 0 && size < TEXT_MAX_FILE
      && (mime_has_prefix (ct, "text/") || g_content_type_is_a (ct, "text/plain")))
    start_text_job (self, file);
  else if (ct != NULL && dory_thumbnail_supported (ct))
    {
      g_autoptr(GdkTexture) texture = NULL;

      texture = dory_thumbnail_lookup (
        file, info, dory_thumb_size_for_pixels (PICTURE_MAX_HEIGHT * scale),
        self->cancellable, thumbnail_cb, self);
      if (texture != NULL)
        show_thumbnail (self, texture);
    }
  else
    maybe_load_image (self);

  if (path == NULL || ct == NULL)
    return;
  if (mime_has_prefix (ct, "image/"))
    {
      start_image_job (self, file, FALSE);
      start_exiv2 (self, file, path);
    }
  else if (mime_has_prefix (ct, "video/") || mime_has_prefix (ct, "audio/"))
    {
      start_ffprobe (self, file, path);
      media_offer (self, mime_has_prefix (ct, "video/"));
    }
  if (path[0] == '/')
    start_scripts (self, file, path, ct);
}

static void
info_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  Op *op = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GFileInfo) info = NULL;

  info = g_file_query_info_finish (G_FILE (source), res, &error);
  if (op_dead (op))
    {
      op_free (op);
      return;
    }
  if (info == NULL)
    row_set_key (op->self, ROW_TYPE, "Error", error->message);
  else
    show_info (op->self, op->file, info);
  op_free (op);
}

static void
show_file (DoryPreview *self, GFile *file)
{
  g_autofree char *basename = g_file_get_basename (file);
  g_autofree char *display = NULL;
  Op *op;

  if (basename != NULL)
    display = g_filename_display_name (basename);
  set_name (self, display);

  op = op_new (self, file);
  g_file_query_info_async (file, DORY_FILE_ATTRIBUTES, G_FILE_QUERY_INFO_NONE,
                           G_PRIORITY_DEFAULT, op->cancellable, info_cb, op);
}

static void
show_multiple (DoryPreview *self, GList *files, guint n)
{
  g_autofree char *title = g_strdup_printf ("%u items selected", n);
  g_autoptr(GTask) task = NULL;
  JobData *j = g_new0 (JobData, 1);

  set_name (self, title);
  row_set_key (self, ROW_SIZE, "Total size", "Calculating…");

  j->files = g_ptr_array_new_with_free_func (g_object_unref);
  for (GList *l = files; l != NULL; l = l->next)
    g_ptr_array_add (j->files, g_object_ref (l->data));
  task = job_new (op_new (self, NULL), sum_done_cb, j);
  g_task_run_in_thread (task, sum_thread);
}

void
dory_preview_set_files (DoryPreview *self, GList *files, GFile *fallback)
{
  guint n;

  g_return_if_fail (DORY_IS_PREVIEW (self));

  preview_reset (self);
  self->cancellable = g_cancellable_new ();

  n = g_list_length (files);
  if (n == 1)
    show_file (self, files->data);
  else if (n > 1)
    show_multiple (self, files, n);
  else if (fallback != NULL)
    show_file (self, fallback);
}

/* ------------------------------------------------------------------ */
/* Construction                                                         */
/* ------------------------------------------------------------------ */

static void
dory_preview_dispose (GObject *object)
{
  DoryPreview *self = DORY_PREVIEW (object);

  player_stop (self);
  if (self->cancellable != NULL)
    g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
  g_clear_object (&self->file);
  g_clear_object (&self->info);
  g_clear_pointer (&self->extra, g_ptr_array_unref);   /* the grid owns the labels */
  g_clear_pointer (&self->script_rows, g_ptr_array_unref);
  g_clear_pointer (&self->scroller, gtk_widget_unparent);
  G_OBJECT_CLASS (dory_preview_parent_class)->dispose (object);
}

static void
dory_preview_class_init (DoryPreviewClass *klass)
{
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  G_OBJECT_CLASS (klass)->dispose = dory_preview_dispose;
  gtk_widget_class_set_layout_manager_type (widget_class,
                                            GTK_TYPE_BIN_LAYOUT);
  gtk_widget_class_set_css_name (widget_class, "dory-preview");
}

static GtkWidget *
new_label (gboolean wrap, gboolean selectable)
{
  GtkWidget *label = gtk_label_new (NULL);

  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_yalign (GTK_LABEL (label), 0);
  gtk_label_set_selectable (GTK_LABEL (label), selectable);
  /* Selectable labels must not take keyboard focus: GTK selects their whole
   * text on focus, and the pane should not steal focus from the view.
   * Mouse selection keeps working. */
  gtk_widget_set_focusable (label, FALSE);
  if (wrap)
    {
      gtk_label_set_wrap (GTK_LABEL (label), TRUE);
      gtk_label_set_wrap_mode (GTK_LABEL (label), PANGO_WRAP_WORD_CHAR);
    }
  return label;
}

static GtkWidget *
key_label_new (void)
{
  GtkWidget *label = new_label (FALSE, FALSE);

  gtk_label_set_xalign (GTK_LABEL (label), 1);
  gtk_widget_set_valign (label, GTK_ALIGN_START);
  gtk_widget_add_css_class (label, "dory-preview-key");
  return label;
}

static GtkWidget *
value_label_new (void)
{
  GtkWidget *label = new_label (TRUE, TRUE);

  /* A wrapping label's minimum is one character; without this a narrow
   * pane breaks every value after each letter. */
  gtk_label_set_width_chars (GTK_LABEL (label), 14);
  gtk_widget_set_hexpand (label, TRUE);
  return label;
}

static void
dory_preview_init (DoryPreview *self)
{
  GtkWidget *box;
  PangoAttrList *attrs;

  self->scroller = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (self->scroller),
                                  GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_widget_set_parent (self->scroller, GTK_WIDGET (self));

  box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (self->scroller), box);

  self->clamp = g_object_new (DORY_TYPE_PREVIEW_CLAMP, NULL);
  self->picture = gtk_picture_new ();
  gtk_picture_set_content_fit (GTK_PICTURE (self->picture),
                               GTK_CONTENT_FIT_CONTAIN);
  gtk_picture_set_can_shrink (GTK_PICTURE (self->picture), TRUE);
  clamp_set_child (self->clamp, self->picture);
  gtk_widget_set_visible (GTK_WIDGET (self->clamp), FALSE);
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (self->clamp));

  self->icon = gtk_image_new ();
  gtk_image_set_pixel_size (GTK_IMAGE (self->icon), ICON_SIZE);
  gtk_widget_set_halign (self->icon, GTK_ALIGN_CENTER);
  gtk_widget_set_visible (self->icon, FALSE);
  gtk_box_append (GTK_BOX (box), self->icon);

  self->media_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_add_css_class (self->media_box, "dory-media");
  self->play_button = gtk_button_new_from_icon_name ("media-playback-start-symbolic");
  gtk_widget_add_css_class (self->play_button, "flat");
  g_signal_connect (self->play_button, "clicked", G_CALLBACK (on_play_clicked), self);
  gtk_box_append (GTK_BOX (self->media_box), self->play_button);
  self->media_scale = gtk_scale_new (GTK_ORIENTATION_HORIZONTAL, NULL);
  gtk_scale_set_draw_value (GTK_SCALE (self->media_scale), FALSE);
  gtk_widget_set_hexpand (self->media_scale, TRUE);
  gtk_widget_set_valign (self->media_scale, GTK_ALIGN_CENTER);
  g_signal_connect (self->media_scale, "change-value", G_CALLBACK (on_scale_change_value), self);
  gtk_box_append (GTK_BOX (self->media_box), self->media_scale);
  self->media_time = gtk_label_new ("");
  gtk_widget_add_css_class (self->media_time, "numeric");
  gtk_widget_add_css_class (self->media_time, "dim-label");
  gtk_box_append (GTK_BOX (self->media_box), self->media_time);
  gtk_widget_set_visible (self->media_box, FALSE);
  gtk_box_append (GTK_BOX (box), self->media_box);
  self->media_error = new_label (TRUE, TRUE);
  gtk_widget_add_css_class (self->media_error, "dim-label");
  gtk_widget_set_visible (self->media_error, FALSE);
  gtk_box_append (GTK_BOX (box), self->media_error);
  g_signal_connect (self, "unmap", G_CALLBACK (on_preview_unmap), NULL);

  self->text_label = new_label (TRUE, TRUE);
  gtk_widget_add_css_class (self->text_label, "monospace");
  gtk_widget_set_margin_start (self->text_label, 6);
  gtk_widget_set_margin_end (self->text_label, 6);
  gtk_widget_set_margin_top (self->text_label, 6);
  gtk_widget_set_margin_bottom (self->text_label, 6);
  self->text_frame = gtk_frame_new (NULL);
  gtk_frame_set_child (GTK_FRAME (self->text_frame), self->text_label);
  gtk_widget_set_visible (self->text_frame, FALSE);
  gtk_box_append (GTK_BOX (box), self->text_frame);

  self->name_label = new_label (TRUE, TRUE);
  attrs = pango_attr_list_new ();
  pango_attr_list_insert (attrs, pango_attr_weight_new (PANGO_WEIGHT_BOLD));
  pango_attr_list_insert (attrs, pango_attr_scale_new (1.2));
  gtk_label_set_attributes (GTK_LABEL (self->name_label), attrs);
  pango_attr_list_unref (attrs);
  gtk_widget_add_css_class (self->name_label, "dory-preview-name");
  gtk_widget_set_visible (self->name_label, FALSE);
  gtk_box_append (GTK_BOX (box), self->name_label);

  self->grid = gtk_grid_new ();
  self->extra = g_ptr_array_new ();
  self->script_rows = g_ptr_array_new_with_free_func ((GDestroyNotify) g_strfreev);
  gtk_grid_set_column_spacing (GTK_GRID (self->grid), 12);
  gtk_grid_set_row_spacing (GTK_GRID (self->grid), 6);
  gtk_box_append (GTK_BOX (box), self->grid);

  for (int i = 0; i < N_ROWS; i++)
    {
      self->keys[i] = key_label_new ();
      gtk_widget_set_visible (self->keys[i], FALSE);
      self->values[i] = value_label_new ();
      gtk_widget_set_visible (self->values[i], FALSE);

      gtk_grid_attach (GTK_GRID (self->grid), self->keys[i], 0, i, 1, 1);
      gtk_grid_attach (GTK_GRID (self->grid), self->values[i], 1, i, 1, 1);
    }
}

DoryPreview *
dory_preview_new (void)
{
  return g_object_new (DORY_TYPE_PREVIEW, NULL);
}

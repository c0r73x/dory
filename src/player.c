/* player.c: dory-player, plays one audio or video file for the preview.
 *
 * Playback runs in this separate process because media decoders do crash
 * (a GStreamer decodebin3 assertion on some MP3s, the GL driver on video
 * frames), and Dory also serves the file chooser portal.  A crash here
 * only ends playback.  Video is decoded in software and handed to Dory as
 * plain RGBA frames, so no GL is used for it here.
 *
 *   dory-player [--size WxH] [--] FILE
 *
 * Driven over stdin/stdout:
 *   in:  "play", "pause", "seek <µs>", "quit"
 *   out: "pos <µs> <duration µs> <playing 0|1>"   four times a second
 *        "frame <width> <height> <stride>" and then stride × height
 *              bytes of RGBA, when the file has video
 *        "ended", "error <message>"
 * --size is the largest frame Dory wants; frames are scaled down to fit,
 * keeping the aspect ratio.  Without it there are no frames (audio only).
 */

#include "config.h"

#include <gio/gio.h>
#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define REPORT_INTERVAL_MS 250
#define MAX_FRAME_SIDE 4096
/* playbin's GstPlayFlags.  Not text: subtitles would be drawn into the
 * frames. */
#define PLAY_FLAG_VIDEO (1 << 0)
#define PLAY_FLAG_AUDIO (1 << 1)
#define PLAY_FLAG_SOFT_VOLUME (1 << 4)

static GstElement *playbin;
static gboolean playing;
static gboolean ended;
/* Frames come from a streaming thread, reports from the main loop. */
static GMutex out_lock;

/* Dory has gone away when its end of the pipe is closed: stop then. */
static void
write_all (const void *data, size_t size)
{
  if (fwrite (data, 1, size, stdout) != size)
    _exit (0);
}

static void
report (const char *line)
{
  g_mutex_lock (&out_lock);
  write_all (line, strlen (line));
  write_all ("\n", 1);
  if (fflush (stdout) != 0)
    _exit (0);
  g_mutex_unlock (&out_lock);
}

static gboolean
report_position (gpointer data)
{
  gint64 pos = 0, dur = 0;

  gst_element_query_position (playbin, GST_FORMAT_TIME, &pos);
  gst_element_query_duration (playbin, GST_FORMAT_TIME, &dur);
  g_autofree char *line = g_strdup_printf ("pos %" G_GINT64_FORMAT " %" G_GINT64_FORMAT " %d",
                                           MAX (pos, 0) / 1000, MAX (dur, 0) / 1000, playing);
  report (line);
  return G_SOURCE_CONTINUE;
}

static void
send_sample (GstSample *sample)
{
  GstCaps *caps = gst_sample_get_caps (sample);
  GstBuffer *buffer = gst_sample_get_buffer (sample);
  GstStructure *s = caps != NULL ? gst_caps_get_structure (caps, 0) : NULL;
  int width = 0, height = 0;
  GstMapInfo map;

  if (s == NULL || buffer == NULL
      || !gst_structure_get_int (s, "width", &width)
      || !gst_structure_get_int (s, "height", &height)
      || width <= 0 || height <= 0 || width > MAX_FRAME_SIDE || height > MAX_FRAME_SIDE)
    return;
  if (!gst_buffer_map (buffer, &map, GST_MAP_READ))
    return;
  /* RGBA rows need no padding, so the buffer is rows of width × 4 bytes;
   * take the stride from the size all the same. */
  gsize stride = map.size / (gsize) height;
  if (stride >= (gsize) width * 4)
    {
      char header[64];
      int n = g_snprintf (header, sizeof header, "frame %d %d %" G_GSIZE_FORMAT "\n",
                          width, height, stride);

      g_mutex_lock (&out_lock);
      write_all (header, (size_t) n);
      write_all (map.data, stride * (gsize) height);
      if (fflush (stdout) != 0)
        _exit (0);
      g_mutex_unlock (&out_lock);
    }
  gst_buffer_unmap (buffer, &map);
}

static GstFlowReturn
on_new_sample (GstAppSink *sink, gpointer data)
{
  GstSample *sample = gst_app_sink_pull_sample (sink);

  if (sample != NULL)
    {
      send_sample (sample);
      gst_sample_unref (sample);
    }
  return GST_FLOW_OK;
}

/* The frame shown while paused: the first one, or the one after a seek. */
static GstFlowReturn
on_new_preroll (GstAppSink *sink, gpointer data)
{
  GstSample *sample = gst_app_sink_pull_preroll (sink);

  if (sample != NULL)
    {
      send_sample (sample);
      gst_sample_unref (sample);
    }
  return GST_FLOW_OK;
}

static void
set_playing (gboolean play)
{
  playing = play;
  gst_element_set_state (playbin, play ? GST_STATE_PLAYING : GST_STATE_PAUSED);
}

static gboolean
on_bus (GstBus *bus, GstMessage *msg, gpointer data)
{
  switch (GST_MESSAGE_TYPE (msg))
    {
    case GST_MESSAGE_EOS:
      set_playing (FALSE);
      ended = TRUE;
      report_position (NULL);
      report ("ended");
      break;
    case GST_MESSAGE_ERROR:
      {
        /* The first error says what went wrong; any after it are
         * vaguer consequences ("state change failed"). */
        static gboolean failed;
        g_autoptr (GError) error = NULL;

        if (failed)
          break;
        failed = TRUE;
        gst_message_parse_error (msg, &error, NULL);
        g_autofree char *line = g_strdup_printf ("error %s", error->message);
        g_strdelimit (line, "\n", ' ');
        report (line);
        set_playing (FALSE);
      }
      break;
    default:
      break;
    }
  return G_SOURCE_CONTINUE;
}

/* Runs one command on the main loop. */
static gboolean
run_command (gpointer data)
{
  const char *line = data;

  if (strcmp (line, "play") == 0)
    {
      if (ended)
        gst_element_seek_simple (playbin, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH, 0);
      ended = FALSE;
      set_playing (TRUE);
    }
  else if (strcmp (line, "pause") == 0)
    set_playing (FALSE);
  else if (g_str_has_prefix (line, "seek "))
    {
      gint64 us = g_ascii_strtoll (line + 5, NULL, 10);
      ended = FALSE;
      /* Accurate: short clips may have a single keyframe, at 0. */
      gst_element_seek_simple (playbin, GST_FORMAT_TIME,
                               GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE,
                               MAX (us, 0) * 1000);
    }
  report_position (NULL);
  return G_SOURCE_REMOVE;
}

/* Reads commands on a thread of its own, so that "quit" and Dory going
 * away end the process even while the main loop or a streaming thread
 * is stuck writing to a full pipe.  There is nothing to save: _exit. */
static gpointer
command_thread (gpointer data)
{
  char *line = NULL;
  size_t size = 0;
  ssize_t len;

  while ((len = getline (&line, &size, stdin)) > 0)
    {
      if (line[len - 1] == '\n')
        line[len - 1] = '\0';
      if (strcmp (line, "quit") == 0)
        break;
      g_main_context_invoke_full (NULL, G_PRIORITY_DEFAULT, run_command,
                                  g_strdup (line), g_free);
    }
  _exit (0);
}

/* videoconvert ! videoscale ! RGBA no larger than width × height ! appsink */
static GstElement *
make_video_sink (int width, int height)
{
  g_autoptr (GError) error = NULL;
  GstElement *bin = gst_parse_bin_from_description (
    "videoconvert ! videoscale add-borders=false ! capsfilter name=fit ! appsink name=sink",
    TRUE, &error);

  if (bin == NULL)
    {
      g_printerr ("dory-player: %s\n", error->message);
      return NULL;
    }

  g_autoptr (GstElement) fit = gst_bin_get_by_name (GST_BIN (bin), "fit");
  g_autoptr (GstElement) sink = gst_bin_get_by_name (GST_BIN (bin), "sink");
  g_autoptr (GstCaps) caps =
    gst_caps_new_simple ("video/x-raw",
                         "format", G_TYPE_STRING, "RGBA",
                         "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
                         "width", GST_TYPE_INT_RANGE, 1, width,
                         "height", GST_TYPE_INT_RANGE, 1, height,
                         NULL);
  GstAppSinkCallbacks callbacks = {
    .new_preroll = on_new_preroll,
    .new_sample = on_new_sample,
  };

  g_object_set (fit, "caps", caps, NULL);
  /* Keep to the clock and never queue: a late frame is dropped. */
  g_object_set (sink, "sync", TRUE, "max-buffers", 1, "drop", TRUE, NULL);
  gst_app_sink_set_callbacks (GST_APP_SINK (sink), &callbacks, NULL, NULL);
  return bin;
}

static gboolean
parse_size (const char *text, int *width, int *height)
{
  char *end = NULL;
  gint64 w = g_ascii_strtoll (text, &end, 10);

  if (end == NULL || *end != 'x')
    return FALSE;
  gint64 h = g_ascii_strtoll (end + 1, &end, 10);
  if (*end != '\0' || w < 16 || h < 16 || w > MAX_FRAME_SIDE || h > MAX_FRAME_SIDE)
    return FALSE;
  *width = (int) w;
  *height = (int) h;
  return TRUE;
}

int
main (int argc, char **argv)
{
  int arg = 1;
  int width = 0, height = 0;

  if (arg + 1 < argc && strcmp (argv[arg], "--size") == 0)
    {
      if (!parse_size (argv[arg + 1], &width, &height))
        {
          fprintf (stderr, "dory-player: bad --size %s\n", argv[arg + 1]);
          return 2;
        }
      arg += 2;
    }
  if (arg < argc && strcmp (argv[arg], "--") == 0)
    arg++;
  if (arg != argc - 1)
    {
      fprintf (stderr, "usage: dory-player [--size WxH] [--] FILE\n");
      return 2;
    }

  gst_init (NULL, NULL);

  g_autoptr (GFile) file = g_file_new_for_commandline_arg (argv[arg]);
  g_autofree char *uri = g_file_get_uri (file);
  g_autoptr (GstBus) bus = NULL;
  guint flags = PLAY_FLAG_AUDIO | PLAY_FLAG_SOFT_VOLUME;

  playbin = gst_element_factory_make ("playbin", NULL);
  if (playbin == NULL)
    {
      report ("error GStreamer's playbin element is missing");
      return 1;
    }
  /* Without the video flag, album art and video tracks open no window. */
  if (width > 0)
    {
      GstElement *video_sink = make_video_sink (width, height);

      if (video_sink != NULL)
        {
          g_object_set (playbin, "video-sink", video_sink, NULL);
          flags |= PLAY_FLAG_VIDEO;
        }
    }
  g_object_set (playbin, "uri", uri, "flags", flags, NULL);
  bus = gst_element_get_bus (playbin);
  gst_bus_add_watch (bus, on_bus, NULL);

  g_autoptr (GMainLoop) loop = g_main_loop_new (NULL, FALSE);
  g_thread_unref (g_thread_new ("commands", command_thread, NULL));
  g_timeout_add (REPORT_INTERVAL_MS, report_position, NULL);
  set_playing (TRUE);
  g_main_loop_run (loop);
  return 0;
}

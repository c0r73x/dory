/* player.c: dory-player, plays one audio or video file for the preview.
 *
 * Playback runs in this separate process because media decoders and GL
 * drivers do crash (a GStreamer assertion on some MP3s, Mesa on video
 * frames), and Dory also serves the file chooser portal.  A crash here
 * only ends playback.
 *
 *   dory-player [--] FILE     a window with the video and its controls
 *   dory-player --audio [--] FILE  no window, GStreamer's playbin (GTK's media
 *                             backend trips an assertion on some MP3s);
 *                             driven over stdin/stdout:
 *     in:  "play", "pause", "seek <µs>", "quit"
 *     out: "pos <µs> <duration µs> <playing 0|1>" four times a second,
 *          "ended", "error <message>"
 */

#include "config.h"

#include <gio/gunixinputstream.h>
#include <gst/gst.h>
#include <gtk/gtk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PLAYER_APP_ID DORY_APP_ID ".Player"
#define REPORT_INTERVAL_MS 250
/* playbin's GstPlayFlags: audio only (album art would open a window),
 * with software volume. */
#define PLAY_FLAGS_AUDIO ((1 << 1) | (1 << 4))

static gboolean audio_mode;
static GFile *media_file;
static GstElement *playbin;      /* audio mode */
static gboolean playing;
static gboolean ended;
static GDataInputStream *commands;

static void
report (const char *line)
{
  /* Dory has gone away when stdout is closed: stop playing then. */
  if (fputs (line, stdout) < 0 || fputc ('\n', stdout) < 0 || fflush (stdout) != 0)
    _exit (0);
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
        g_autoptr (GError) error = NULL;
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

static void read_command (GMainLoop *loop);

static void
command_cb (GObject *source, GAsyncResult *res, gpointer data)
{
  GMainLoop *loop = data;
  g_autofree char *line = g_data_input_stream_read_line_finish (commands, res, NULL, NULL);

  if (line == NULL || strcmp (line, "quit") == 0)
    {
      /* Dory closed the pipe or asked: either way, done. */
      gst_element_set_state (playbin, GST_STATE_NULL);
      g_main_loop_quit (loop);
      return;
    }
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
      gst_element_seek_simple (playbin, GST_FORMAT_TIME,
                               GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT,
                               MAX (us, 0) * 1000);
    }
  report_position (NULL);
  read_command (loop);
}

static void
read_command (GMainLoop *loop)
{
  g_data_input_stream_read_line_async (commands, G_PRIORITY_DEFAULT, NULL, command_cb, loop);
}

static int
run_audio (void)
{
  g_autoptr (GMainLoop) loop = NULL;
  g_autofree char *uri = g_file_get_uri (media_file);
  g_autoptr (GInputStream) in = g_unix_input_stream_new (STDIN_FILENO, FALSE);
  g_autoptr (GstBus) bus = NULL;

  playbin = gst_element_factory_make ("playbin", NULL);
  if (playbin == NULL)
    {
      report ("error GStreamer's playbin element is missing");
      return 1;
    }
  g_object_set (playbin, "uri", uri, "flags", PLAY_FLAGS_AUDIO, NULL);
  bus = gst_element_get_bus (playbin);
  gst_bus_add_watch (bus, on_bus, NULL);

  loop = g_main_loop_new (NULL, FALSE);
  commands = g_data_input_stream_new (in);
  read_command (loop);
  g_timeout_add (REPORT_INTERVAL_MS, report_position, NULL);
  set_playing (TRUE);
  g_main_loop_run (loop);
  gst_element_set_state (playbin, GST_STATE_NULL);
  return 0;
}

static gboolean
on_key (GtkEventControllerKey *controller, guint keyval, guint keycode,
        GdkModifierType state, gpointer data)
{
  if (keyval == GDK_KEY_Escape || ((state & GDK_CONTROL_MASK) && keyval == GDK_KEY_w))
    {
      gtk_window_close (GTK_WINDOW (data));
      return TRUE;
    }
  return FALSE;
}

/* Video: GTK's own player.  Some drivers crash while tearing down its GL
 * state, so the window's close ends the process at once; nothing is
 * left to save. */
static gboolean
on_close (GtkWindow *window, gpointer data)
{
  _exit (0);
}

static void
activate (GApplication *app, gpointer data)
{
  GtkWidget *window = gtk_application_window_new (GTK_APPLICATION (app));
  GtkWidget *video = gtk_video_new_for_file (media_file);
  g_autofree char *name = g_file_get_basename (media_file);
  g_autofree char *title = name ? g_filename_display_name (name) : g_strdup ("Dory");
  GtkEventController *keys = gtk_event_controller_key_new ();

  gtk_window_set_title (GTK_WINDOW (window), title);
  gtk_window_set_default_size (GTK_WINDOW (window), 854, 480);
  gtk_video_set_autoplay (GTK_VIDEO (video), TRUE);
  gtk_window_set_child (GTK_WINDOW (window), video);
  g_signal_connect (keys, "key-pressed", G_CALLBACK (on_key), window);
  g_signal_connect (window, "close-request", G_CALLBACK (on_close), NULL);
  gtk_widget_add_controller (window, keys);
  gtk_window_present (GTK_WINDOW (window));
}

int
main (int argc, char **argv)
{
  int arg = 1;

  if (arg < argc && strcmp (argv[arg], "--audio") == 0)
    {
      audio_mode = TRUE;
      arg++;
    }
  if (arg < argc && strcmp (argv[arg], "--") == 0)
    arg++;
  if (arg != argc - 1)
    {
      fprintf (stderr, "usage: dory-player [--audio] [--] FILE\n");
      return 2;
    }
  media_file = g_file_new_for_commandline_arg (argv[arg]);
  if (audio_mode)
    {
      gst_init (NULL, NULL);
      return run_audio ();
    }

  /* Several players may run at once: no single-instance handover. */
  g_autoptr (GtkApplication) app = gtk_application_new (PLAYER_APP_ID, G_APPLICATION_NON_UNIQUE);
  g_signal_connect (app, "activate", G_CALLBACK (activate), NULL);
  return g_application_run (G_APPLICATION (app), 1, argv);
}

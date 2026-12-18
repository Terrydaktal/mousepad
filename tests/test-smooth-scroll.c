/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "mousepad/mousepad-application.h"
#include "mousepad/mousepad-document.h"
#include "mousepad/mousepad-settings.h"

#include <glib/gstdio.h>


static gboolean
finish_wait (gpointer data)
{
  g_main_loop_quit (data);
  return G_SOURCE_REMOVE;
}


static void
run_frames (guint milliseconds)
{
  GMainLoop *loop = g_main_loop_new (NULL, FALSE);

  g_timeout_add (milliseconds, finish_wait, loop);
  g_main_loop_run (loop);
  g_main_loop_unref (loop);
}


static gboolean
send_scroll (GtkWidget *widget,
             GdkScrollDirection direction,
             GdkModifierType state,
             gdouble delta,
             gboolean mouse)
{
  GdkEvent *event = gdk_event_new (GDK_SCROLL);
  GdkSeat *seat = gdk_display_get_default_seat (gtk_widget_get_display (widget));
  gboolean handled;

  event->scroll.window = g_object_ref (gtk_widget_get_window (widget));
  event->scroll.direction = direction;
  event->scroll.state = state;
  event->scroll.delta_y = delta;
  event->scroll.is_stop = direction == GDK_SCROLL_SMOOTH && delta == 0.;
  if (mouse)
    gdk_event_set_device (event, gdk_seat_get_pointer (seat));
  g_signal_emit_by_name (widget, "scroll-event", event, &handled);
  gdk_event_free (event);
  return handled;
}


static void
count_changes (GtkAdjustment *adjustment,
               guint *changes)
{
  (*changes)++;
}


static void
test_scroll (void)
{
  GApplication *app;
  MousepadDocument *document;
  GtkWidget *window, *widget;
  GtkAdjustment *adj;
  GtkTextIter start, end;
  GdkRectangle row;
  GString *text = g_string_new (NULL);
  guint changes = 0;
  gdouble value, bottom;

  g_assert_cmpstr (g_getenv ("GSETTINGS_BACKEND"), ==, "memory");
  g_object_set (gtk_settings_get_default (), "gtk-enable-animations", TRUE, NULL);
  app = g_object_new (MOUSEPAD_TYPE_APPLICATION, "application-id", "org.test.MousepadScroll",
                      "flags", G_APPLICATION_NON_UNIQUE, NULL);
  g_application_set_default (app);
  window = gtk_window_new (GTK_WINDOW_TOPLEVEL);
  gtk_window_set_default_size (GTK_WINDOW (window), 500, 360);
  document = mousepad_document_new ();
  widget = GTK_WIDGET (document);
  gtk_container_add (GTK_CONTAINER (window), widget);
  for (guint i = 0; i < 500; i++)
    g_string_append (text, "Synthetic text\n");
  gtk_text_buffer_set_text (document->buffer, text->str, -1);
  g_string_free (text, TRUE);
  gtk_text_buffer_get_start_iter (document->buffer, &start);
  end = start;
  gtk_text_iter_forward_word_end (&end);
  gtk_text_buffer_select_range (document->buffer, &start, &end);
  gtk_widget_show_all (window);
  run_frames (150);
  gtk_text_view_get_iter_location (GTK_TEXT_VIEW (document->textview), &start, &row);
  adj = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (widget));
  gtk_adjustment_set_value (adj, 0.);
  g_signal_connect (adj, "value-changed", G_CALLBACK (count_changes), &changes);

  /* A notch must animate over multiple frames and preserve the text selection. */
  g_assert_true (MOUSEPAD_SETTING_GET_BOOLEAN (SMOOTH_SCROLLING));
  g_assert_cmpuint (MOUSEPAD_SETTING_GET_UINT (SMOOTH_SCROLL_WHEEL_DURATION), ==, 155);
  g_assert_cmpuint (MOUSEPAD_SETTING_GET_UINT (SMOOTH_SCROLL_TRACKPAD_SETTLE), ==, 200);
  g_assert_true (send_scroll (widget, GDK_SCROLL_DOWN, 0, 0, TRUE));
  g_assert_cmpuint (changes, ==, 0);
  run_frames (350);
  g_assert_cmpuint (changes, >, 1);
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), ==, 4 * row.height);
  g_assert_true (gtk_text_buffer_get_has_selection (document->buffer));

  /* Rapid and fractional wheel reports accumulate against the pending target. */
  MOUSEPAD_SETTING_SET (SMOOTH_SCROLL_WHEEL_LINES, "d", 2.5);
  send_scroll (widget, GDK_SCROLL_DOWN, 0, 0, TRUE);
  run_frames (50);
  send_scroll (widget, GDK_SCROLL_SMOOTH, 0, 0.5, TRUE);
  send_scroll (widget, GDK_SCROLL_SMOOTH, 0, 0.5, TRUE);
  run_frames (350);
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), ==, 9 * row.height);

  /* Reversing in flight should return to the original target without drift. */
  send_scroll (widget, GDK_SCROLL_UP, 0, 0, TRUE);
  run_frames (60);
  send_scroll (widget, GDK_SCROLL_DOWN, 0, 0, TRUE);
  run_frames (350);
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), ==, 9 * row.height);

  /* Ctrl+wheel travels up to the window's zoom handler. */
  g_assert_false (send_scroll (widget, GDK_SCROLL_UP, GDK_CONTROL_MASK, 0, TRUE));
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), ==, 9 * row.height);

  /* An external change and a hidden tab must each interrupt queued motion. */
  send_scroll (widget, GDK_SCROLL_DOWN, 0, 0, TRUE);
  gtk_adjustment_set_value (adj, 42.);
  run_frames (250);
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), ==, 42.);
  send_scroll (widget, GDK_SCROLL_DOWN, 0, 0, TRUE);
  gtk_widget_hide (widget);
  gtk_widget_show (widget);
  run_frames (250);
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), ==, 42.);

  /* Both an explicit precision stop and a missing one must settle to a row. */
  for (guint stop = 0; stop < 2; stop++)
    {
      gtk_adjustment_set_value (adj, 10 * row.height);
      send_scroll (widget, GDK_SCROLL_SMOOTH, 0, 0.1, FALSE);
      value = gtk_adjustment_get_value (adj);
      g_assert_cmpfloat (value, >, 10 * row.height);
      if (stop)
        send_scroll (widget, GDK_SCROLL_SMOOTH, 0, 0., FALSE);
      run_frames (450);
      g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_value (adj), 10 * row.height, 1.);
    }

  bottom = gtk_adjustment_get_upper (adj) - gtk_adjustment_get_page_size (adj);
  gtk_adjustment_set_value (adj, bottom - 2.);
  send_scroll (widget, GDK_SCROLL_DOWN, 0, 0, TRUE);
  run_frames (250);
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), ==, bottom);

  /* Turning smoothing off cancels the animation and restores GTK's immediate step. */
  send_scroll (widget, GDK_SCROLL_UP, 0, 0, TRUE);
  MOUSEPAD_SETTING_SET_BOOLEAN (SMOOTH_SCROLLING, FALSE);
  run_frames (250);
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), ==, bottom);
  send_scroll (widget, GDK_SCROLL_UP, 0, 0, TRUE);
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), <, bottom);
  MOUSEPAD_SETTING_SET_BOOLEAN (SMOOTH_SCROLLING, TRUE);
  g_object_set (gtk_settings_get_default (), "gtk-enable-animations", FALSE, NULL);
  value = gtk_adjustment_get_value (adj);
  send_scroll (widget, GDK_SCROLL_UP, 0, 0, TRUE);
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), <, value);

  /* Destroying the widget during a scroll must also remove its tick callback. */
  g_object_set (gtk_settings_get_default (), "gtk-enable-animations", TRUE, NULL);
  send_scroll (widget, GDK_SCROLL_UP, 0, 0, TRUE);
  gtk_widget_destroy (window);
  run_frames (200);
  g_object_unref (app);
}


int
main (int argc,
      char **argv)
{
  gchar *directory = g_dir_make_tmp ("mousepad-scroll-XXXXXX", NULL);
  gchar *config, *settings;

  g_assert_nonnull (directory);
  g_assert_true (g_setenv ("XDG_CONFIG_HOME", directory, TRUE));
  gtk_init (&argc, &argv);
  test_scroll ();

  /* A keyfile build can create settings even with the memory backend. */
  config = g_build_filename (directory, "Mousepad", NULL);
  settings = g_build_filename (config, "settings.conf", NULL);
  g_unlink (settings);
  g_rmdir (config);
  g_assert_cmpint (g_rmdir (directory), ==, 0);
  g_free (settings);
  g_free (config);
  g_free (directory);
  return 0;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "mousepad-private.h"
#include "mousepad-settings.h"
#include "mousepad-smooth-scroll.h"

#include <math.h>

typedef struct
{
  guint tick_id;
  gint64 start_time, duration, settle_time;
  gdouble start, target, tangent, velocity;
  gdouble last_value, page_size;
  gboolean wheel;

  /* Some GTK backends emit a discrete hint followed by a smooth mouse event. */
  GdkDevice *device;
  guint32 hint_time;
  gint hint_direction;
  gdouble notch_units;
} MousepadScroll;



static void
mousepad_scroll_cancel (MousepadDocument *document)
{
  MousepadScroll *scroll = g_object_get_data (G_OBJECT (document), "mousepad-scroll");

  if (scroll->tick_id != 0)
    gtk_widget_remove_tick_callback (GTK_WIDGET (document), scroll->tick_id);
  scroll->tick_id = 0;
  scroll->settle_time = 0;
  scroll->hint_direction = 0;
}



static gboolean
mousepad_scroll_interrupt (MousepadDocument *document)
{
  mousepad_scroll_cancel (document);
  return GDK_EVENT_PROPAGATE;
}



static gdouble
mousepad_scroll_clamp (GtkAdjustment *adjustment,
                       gdouble value)
{
  gdouble lower = gtk_adjustment_get_lower (adjustment);
  gdouble upper = gtk_adjustment_get_upper (adjustment) - gtk_adjustment_get_page_size (adjustment);

  return CLAMP (value, lower, MAX (lower, upper));
}



/* Use the height of a displayed row, even if a logical line wraps many times.
 * Buffer coordinates can differ from the adjustment due to the top margin. */
static gint
mousepad_scroll_row (MousepadDocument *document,
                     gint *offset)
{
  GtkTextView *view = GTK_TEXT_VIEW (document->textview);
  GtkTextIter iter;
  GdkRectangle visible, row;

  gtk_text_view_get_visible_rect (view, &visible);
  gtk_text_view_get_iter_at_location (view, &iter, 0, visible.y);
  gtk_text_view_get_iter_location (view, &iter, &row);
  if (offset != NULL)
    *offset = visible.y - row.y;
  return MAX (1, row.height);
}



/* A scrollbar drag, search result, cursor move or a resize takes precedence
 * over any pending frames. Never write an old target back over that change. */
static gboolean
mousepad_scroll_interrupted (MousepadScroll *scroll,
                             GtkAdjustment *adjustment)
{
  return gtk_adjustment_get_value (adjustment) != scroll->last_value
         || gtk_adjustment_get_page_size (adjustment) != scroll->page_size;
}



static gboolean
mousepad_scroll_tick (GtkWidget *widget,
                      GdkFrameClock *clock,
                      gpointer data)
{
  MousepadScroll *scroll = data;
  GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (widget));
  gint64 now = gdk_frame_clock_get_frame_time (clock);
  gdouble progress, remaining, distance, offset;

  if (mousepad_scroll_interrupted (scroll, adjustment))
    {
      scroll->tick_id = 0;
      return G_SOURCE_REMOVE;
    }

  if (scroll->settle_time != 0)
    {
      gint y, height;

      if (now < scroll->settle_time)
        return G_SOURCE_CONTINUE;

      height = mousepad_scroll_row (MOUSEPAD_DOCUMENT (widget), &y);
      scroll->settle_time = 0;
      scroll->start_time = now;
      scroll->start = scroll->last_value;
      scroll->target = round (scroll->start) + round ((gdouble) y / height) * height - y;
    }

  scroll->target = mousepad_scroll_clamp (adjustment, scroll->target);
  if (now - scroll->start_time >= scroll->duration || scroll->target == scroll->start)
    {
      scroll->tick_id = 0;
      gtk_adjustment_set_value (adjustment, scroll->target);
      return G_SOURCE_REMOVE;
    }

  /* SilkVTE's cubic Hermite curve. Its derivative gives the velocity to
   * carry forward if another wheel event arrives before the last frame. */
  progress = MAX (0., (gdouble) (now - scroll->start_time) / scroll->duration);
  remaining = 1. - progress;
  distance = scroll->target - scroll->start;
  offset = distance * progress * progress * (3. - 2. * progress)
           + scroll->tangent * progress * remaining * remaining;
  scroll->velocity = (distance * 6. * progress * remaining
                      + scroll->tangent * remaining * (1. - 3. * progress)) / scroll->duration;
  scroll->last_value = mousepad_scroll_clamp (adjustment, scroll->start + offset);
  gtk_adjustment_set_value (adjustment, scroll->last_value);
  return G_SOURCE_CONTINUE;
}



/* GTK 3 can report a 15-degree wheel notch as 1.5 units on Wayland.
 * Use the paired hint to learn the device scale without counting it twice. */
static gdouble
mousepad_scroll_wheel_delta (MousepadScroll *scroll,
                             GdkEventScroll *event,
                             GdkDevice *device)
{
  gint hint = scroll->hint_direction;
  gdouble delta;

  scroll->hint_direction = 0;
  if (event->direction != GDK_SCROLL_SMOOTH)
    {
      gint direction = event->direction == GDK_SCROLL_UP ? -1 : 1;

      if (!gdk_event_get_pointer_emulated ((GdkEvent *) event))
        return direction;

      if (g_set_object (&scroll->device, device))
        scroll->notch_units = 1.;
      scroll->hint_time = event->time;
      scroll->hint_direction = direction;
      return 0.;
    }

  delta = event->delta_y;
  if (device == scroll->device && event->time == scroll->hint_time && delta * hint >= 1.)
    {
      gdouble steps;

      if (delta * hint < 2.)
        scroll->notch_units = fabs (delta);
      steps = delta / scroll->notch_units;
      if (fabs (steps - round (steps)) < 1e-6)
        return round (steps);
    }

  return delta;
}



static gboolean
mousepad_scroll_event (MousepadDocument *document,
                       GdkEventScroll *event,
                       MousepadScroll *scroll)
{
  GtkWidget *widget = GTK_WIDGET (document);
  GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (widget));
  GdkDevice *device = gdk_event_get_source_device ((GdkEvent *) event);
  gboolean smooth = event->direction == GDK_SCROLL_SMOOTH;
  gboolean animations;
  gint64 now = g_get_monotonic_time ();
  gdouble current, page_size;

  /* Keep zoom, horizontal scrolling and selection drags on the normal GTK path. */
  g_object_get (gtk_widget_get_settings (widget), "gtk-enable-animations", &animations, NULL);
  if (!animations || !MOUSEPAD_SETTING_GET_BOOLEAN (SMOOTH_SCROLLING)
      || !gtk_widget_get_mapped (widget)
      || (event->state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_BUTTON1_MASK))
      || event->direction == GDK_SCROLL_LEFT || event->direction == GDK_SCROLL_RIGHT
      || (smooth && (event->delta_x != 0. || !isfinite (event->delta_y))))
    return mousepad_scroll_interrupt (document);

  if (scroll->tick_id && mousepad_scroll_interrupted (scroll, adjustment))
    mousepad_scroll_cancel (document);

  if (smooth && gdk_event_is_scroll_stop_event ((GdkEvent *) event))
    {
      if (!scroll->tick_id || !scroll->settle_time)
        return GDK_EVENT_PROPAGATE;
      scroll->settle_time = now;
      return GDK_EVENT_STOP;
    }

  current = gtk_adjustment_get_value (adjustment);
  page_size = gtk_adjustment_get_page_size (adjustment);
  if (smooth && (!device || gdk_device_get_source (device) != GDK_SOURCE_MOUSE))
    {
      /* Follow precision gestures directly at GTK's page-relative speed.
       * Some backends omit the stop event, so settle after 100 ms of idle. */
      gdouble value = mousepad_scroll_clamp (adjustment, current + event->delta_y * pow (page_size, 2. / 3.));

      if (event->delta_y == 0.)
        return GDK_EVENT_STOP;

      gtk_adjustment_set_value (adjustment, value);
      if (value == current || value == gtk_adjustment_get_lower (adjustment)
          || value >= gtk_adjustment_get_upper (adjustment) - page_size)
        {
          mousepad_scroll_cancel (document);
          return GDK_EVENT_STOP;
        }
      scroll->last_value = value;
      scroll->wheel = FALSE;
      scroll->settle_time = now + 100 * G_TIME_SPAN_MILLISECOND;
      scroll->duration = MOUSEPAD_SETTING_GET_UINT (SMOOTH_SCROLL_TRACKPAD_SETTLE) * G_TIME_SPAN_MILLISECOND;
      scroll->tangent = 0.;
    }
  else
    {
      gboolean continuing = scroll->tick_id && scroll->wheel;
      gdouble base = continuing ? scroll->target : current;
      gdouble delta = mousepad_scroll_wheel_delta (scroll, event, device);
      gdouble lines = 0., target, distance;
      gint height;

      if (delta == 0.)
        return GDK_EVENT_STOP;

      MOUSEPAD_SETTING_GET (SMOOTH_SCROLL_WHEEL_LINES, "d", &lines);
      height = mousepad_scroll_row (document, NULL);
      target = mousepad_scroll_clamp (adjustment, base + delta * lines * height);
      if (target == base && continuing)
        return GDK_EVENT_STOP;
      if (target == current)
        {
          mousepad_scroll_cancel (document);
          return GDK_EVENT_STOP;
        }

      scroll->duration = MOUSEPAD_SETTING_GET_UINT (SMOOTH_SCROLL_WHEEL_DURATION) * G_TIME_SPAN_MILLISECOND;
      distance = target - current;
      /* Carry momentum in the direction of travel without overshooting on reversal. */
      scroll->tangent = continuing ? distance * CLAMP (scroll->velocity * scroll->duration / distance, 0., 1.5) : 0.;
      scroll->velocity = scroll->tangent / scroll->duration;
      scroll->start = scroll->last_value = current;
      scroll->target = target;
      scroll->wheel = TRUE;
      scroll->start_time = now;
      scroll->settle_time = 0;
    }

  scroll->page_size = page_size;
  if (!scroll->tick_id)
    scroll->tick_id = gtk_widget_add_tick_callback (widget, mousepad_scroll_tick, scroll, NULL);
  return GDK_EVENT_STOP;
}



static void
mousepad_scroll_free (gpointer data)
{
  MousepadScroll *scroll = data;

  g_clear_object (&scroll->device);
  g_free (scroll);
}



void
mousepad_smooth_scroll_attach (MousepadDocument *document)
{
  MousepadScroll *scroll = g_new0 (MousepadScroll, 1);

  g_object_set_data_full (G_OBJECT (document), "mousepad-scroll", scroll, mousepad_scroll_free);
  g_signal_connect (document, "scroll-event", G_CALLBACK (mousepad_scroll_event), scroll);
  g_signal_connect (document, "unmap", G_CALLBACK (mousepad_scroll_cancel), NULL);
  g_signal_connect_object (document->textview, "key-press-event",
                           G_CALLBACK (mousepad_scroll_interrupt), document, G_CONNECT_SWAPPED);
  g_signal_connect_object (document->textview, "button-press-event",
                           G_CALLBACK (mousepad_scroll_interrupt), document, G_CONNECT_SWAPPED);
  MOUSEPAD_SETTING_CONNECT_OBJECT (SMOOTH_SCROLLING, mousepad_scroll_cancel, document, G_CONNECT_SWAPPED);
}

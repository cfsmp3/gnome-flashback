/*
 * Copyright (C) 2015 Alberts Muktupāvels
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Based on code in gnome-screenshot:
 * https://git.gnome.org/browse/gnome-screenshot/tree/src/screenshot-area-selection.c
 * Copyright (C) 2001 - 2006 Jonathan Blandford, 2008 Cosimo Cecchi
 */

#include "config.h"

#include <gdk/gdkx.h>
#include <gtk/gtk.h>

#include "gf-select-area.h"

/* Time a compositor gets to redraw the screen without the selection
 * overlay before the selection is reported.
 */
#define REDRAW_TIMEOUT 200

struct _GfSelectArea
{
  GObject           parent;

  GtkWidget        *window;
  gboolean          composited;
  gboolean          overlay_shown;

  GC                gc;
  GdkRectangle      rubberband;

  GfSelectAreaMode  modes;
  GTask            *task;
  gulong            cancelled_id;
  GdkSeat          *seat;

  gboolean          selecting;
  gboolean          dragging;
  gint              start_x;
  gint              start_y;

  GfSelectAreaMode  mode;
  GdkRectangle      rect;
};

G_DEFINE_TYPE (GfSelectArea, gf_select_area, G_TYPE_OBJECT)

static gulong
get_xor_pixel (GdkVisual *visual)
{
  guint32 mask;
  gint shift;
  gint precision;
  gulong pixel;

  pixel = 0;

  /* Flipping the most significant bit of every channel changes each
   * channel by half of its range, so the outline is visible on any
   * color, including mid-gray.
   */
  gdk_visual_get_red_pixel_details (visual, &mask, &shift, &precision);
  if (precision > 0)
    pixel |= 1UL << (shift + precision - 1);

  gdk_visual_get_green_pixel_details (visual, &mask, &shift, &precision);
  if (precision > 0)
    pixel |= 1UL << (shift + precision - 1);

  gdk_visual_get_blue_pixel_details (visual, &mask, &shift, &precision);
  if (precision > 0)
    pixel |= 1UL << (shift + precision - 1);

  return pixel;
}

static void
toggle_rubberband (GfSelectArea *select_area)
{
  GdkRectangle *rect;

  rect = &select_area->rubberband;

  if (rect->width <= 0 || rect->height <= 0)
    return;

  XDrawRectangle (gdk_x11_get_default_xdisplay (),
                  gdk_x11_get_default_root_xwindow (),
                  select_area->gc,
                  rect->x, rect->y,
                  rect->width - 1, rect->height - 1);
}

static void
erase_rubberband (GfSelectArea *select_area)
{
  toggle_rubberband (select_area);

  select_area->rubberband.width = 0;
  select_area->rubberband.height = 0;
}

static void
update_rubberband (GfSelectArea *select_area,
                   gint          x,
                   gint          y,
                   gint          width,
                   gint          height)
{
  gint scale;

  if (select_area->composited)
    {
      GtkWindow *window;

      window = GTK_WINDOW (select_area->window);

      if (width <= 0 || height <= 0)
        {
          gtk_window_move (window, -100, -100);
          gtk_window_resize (window, 10, 10);

          return;
        }

      gtk_window_move (window, x, y);
      gtk_window_resize (window, width, height);

      select_area->overlay_shown = TRUE;

      return;
    }

  /* Without a compositor, a window over the selection would expose, and
   * make other clients redraw, everything it passes over. Draw the
   * outline straight onto the screen instead: drawing it a second time
   * with XOR restores the pixels below exactly.
   */
  erase_rubberband (select_area);

  scale = gtk_widget_get_scale_factor (select_area->window);

  select_area->rubberband.x = x * scale;
  select_area->rubberband.y = y * scale;
  select_area->rubberband.width = width * scale;
  select_area->rubberband.height = height * scale;

  toggle_rubberband (select_area);
  gdk_display_flush (gdk_display_get_default ());
}

static void
stop_selection (GfSelectArea *select_area)
{
  GdkDisplay *display;

  display = gdk_display_get_default ();

  if (select_area->cancelled_id != 0)
    {
      GCancellable *cancellable;

      cancellable = g_task_get_cancellable (select_area->task);
      g_signal_handler_disconnect (cancellable, select_area->cancelled_id);
      select_area->cancelled_id = 0;
    }

  if (select_area->gc != NULL)
    {
      erase_rubberband (select_area);

      XFreeGC (gdk_x11_display_get_xdisplay (display), select_area->gc);
      select_area->gc = NULL;
    }

  if (select_area->seat != NULL)
    {
      gdk_seat_ungrab (select_area->seat);
      g_clear_object (&select_area->seat);
    }

  g_clear_pointer (&select_area->window, gtk_widget_destroy);

  /* Make sure that the X server is done with all of the above before
   * the result is reported, so that what follows (a capture or another
   * selection) sees the screen without this selection.
   */
  gdk_display_sync (display);
}

static gboolean
return_selection_cb (gpointer user_data)
{
  g_task_return_boolean (G_TASK (user_data), TRUE);

  return G_SOURCE_REMOVE;
}

static void
finish_selection (GfSelectArea     *select_area,
                  GfSelectAreaMode  mode,
                  gint              x,
                  gint              y,
                  gint              width,
                  gint              height)
{
  GTask *task;

  stop_selection (select_area);

  select_area->mode = mode;
  select_area->rect.x = x;
  select_area->rect.y = y;
  select_area->rect.width = width;
  select_area->rect.height = height;

  task = g_steal_pointer (&select_area->task);

  if (select_area->overlay_shown)
    {
      /* Allow the compositor to finish redrawing the selected area
       * without the selection overlay.
       */
      g_timeout_add_full (G_PRIORITY_DEFAULT, REDRAW_TIMEOUT,
                          return_selection_cb, task, g_object_unref);

      return;
    }

  g_task_return_boolean (task, TRUE);
  g_object_unref (task);
}

static void
cancel_selection (GfSelectArea *select_area)
{
  GTask *task;

  stop_selection (select_area);

  task = g_steal_pointer (&select_area->task);

  g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                           "Operation was cancelled");
  g_object_unref (task);
}

static void
cancelled_cb (GCancellable *cancellable,
              GfSelectArea *select_area)
{
  cancel_selection (select_area);
}

static gboolean
draw_cb (GtkWidget *widget,
         cairo_t   *cr,
         gpointer   user_data)
{
  GfSelectArea *select_area;
  GtkStyleContext *context;
  gint width;
  gint height;

  select_area = GF_SELECT_AREA (user_data);

  if (select_area->composited == FALSE)
    return TRUE;

  cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba (cr, 0, 0, 0, 0);
  cairo_paint (cr);

  context = gtk_widget_get_style_context (widget);
  width = gtk_widget_get_allocated_width (widget);
  height = gtk_widget_get_allocated_height (widget);

  gtk_render_background (context, cr, 0, 0, width, height);
  gtk_render_frame (context, cr, 0, 0, width, height);

  return TRUE;
}

static gboolean
key_press_event_cb (GtkWidget   *widget,
                    GdkEventKey *event,
                    gpointer     user_data)
{
  GfSelectArea *select_area;

  select_area = GF_SELECT_AREA (user_data);

  switch (event->keyval)
    {
      case GDK_KEY_Escape:
        cancel_selection (select_area);
        break;

      case GDK_KEY_Return:
      case GDK_KEY_KP_Enter:
      case GDK_KEY_ISO_Enter:
        if (select_area->modes & GF_SELECT_AREA_MODE_SCREEN)
          finish_selection (select_area, GF_SELECT_AREA_MODE_SCREEN,
                            0, 0, 0, 0);
        break;

      default:
        break;
    }

  return TRUE;
}

static gboolean
button_press_event_cb (GtkWidget      *widget,
                       GdkEventButton *event,
                       gpointer        user_data)
{
  GfSelectArea *select_area;

  select_area = GF_SELECT_AREA (user_data);

  if (select_area->selecting)
    return TRUE;

  select_area->selecting = TRUE;
  select_area->start_x = event->x_root;
  select_area->start_y = event->y_root;

  return TRUE;
}

static gboolean
button_release_event_cb (GtkWidget      *widget,
                         GdkEventButton *event,
                         gpointer        user_data)
{
  GfSelectArea *select_area;
  gint x;
  gint y;
  gint width;
  gint height;

  select_area = GF_SELECT_AREA (user_data);

  if (select_area->selecting == FALSE)
    return TRUE;

  width = ABS (select_area->start_x - (gint) event->x_root);
  height = ABS (select_area->start_y - (gint) event->y_root);
  x = MIN (select_area->start_x, (gint) event->x_root);
  y = MIN (select_area->start_y, (gint) event->y_root);

  if ((select_area->modes & GF_SELECT_AREA_MODE_AREA) &&
      select_area->dragging && width != 0 && height != 0)
    {
      finish_selection (select_area, GF_SELECT_AREA_MODE_AREA,
                        x, y, width, height);
    }
  else if (select_area->modes & GF_SELECT_AREA_MODE_POINT)
    {
      finish_selection (select_area, GF_SELECT_AREA_MODE_POINT,
                        event->x_root, event->y_root, 0, 0);
    }
  else
    {
      cancel_selection (select_area);
    }

  return TRUE;
}

static gboolean
motion_notify_event_cb (GtkWidget      *widget,
                        GdkEventMotion *event,
                        gpointer        user_data)
{
  GfSelectArea *select_area;
  gint x;
  gint y;
  gint width;
  gint height;

  select_area = GF_SELECT_AREA (user_data);

  if (select_area->selecting == FALSE ||
      (select_area->modes & GF_SELECT_AREA_MODE_AREA) == 0)
    return TRUE;

  /* When a click selects a point, small movements are still a click. */
  if (select_area->dragging == FALSE &&
      (select_area->modes & GF_SELECT_AREA_MODE_POINT) &&
      !gtk_drag_check_threshold (widget,
                                 select_area->start_x,
                                 select_area->start_y,
                                 event->x_root,
                                 event->y_root))
    return TRUE;

  select_area->dragging = TRUE;

  x = MIN (select_area->start_x, (gint) event->x_root);
  y = MIN (select_area->start_y, (gint) event->y_root);
  width = ABS (select_area->start_x - (gint) event->x_root);
  height = ABS (select_area->start_y - (gint) event->y_root);

  update_rubberband (select_area, x, y, width, height);

  return TRUE;
}

static void
setup_window (GfSelectArea *select_area)
{
  GdkScreen *screen;
  GdkVisual *visual;
  GtkWindow *window;

  select_area->window = gtk_window_new (GTK_WINDOW_POPUP);

  screen = gdk_screen_get_default ();
  visual = gdk_screen_get_rgba_visual (screen);

  if (gdk_screen_is_composited (screen) && visual != NULL)
    {
      GtkStyleContext *context;

      gtk_widget_set_visual (select_area->window, visual);
      select_area->composited = TRUE;

      context = gtk_widget_get_style_context (select_area->window);
      gtk_style_context_add_class (context, GTK_STYLE_CLASS_RUBBERBAND);
    }
  else
    {
      Display *xdisplay;
      XGCValues values;

      xdisplay = gdk_x11_get_default_xdisplay ();

      values.function = GXxor;
      values.foreground = get_xor_pixel (gdk_screen_get_system_visual (screen));
      values.subwindow_mode = IncludeInferiors;

      select_area->gc = XCreateGC (xdisplay,
                                   gdk_x11_get_default_root_xwindow (),
                                   GCFunction | GCForeground | GCSubwindowMode,
                                   &values);
    }

  g_signal_connect (select_area->window, "draw",
                    G_CALLBACK (draw_cb), select_area);
  g_signal_connect (select_area->window, "key-press-event",
                    G_CALLBACK (key_press_event_cb), select_area);
  g_signal_connect (select_area->window, "button-press-event",
                    G_CALLBACK (button_press_event_cb), select_area);
  g_signal_connect (select_area->window, "button-release-event",
                    G_CALLBACK (button_release_event_cb), select_area);
  g_signal_connect (select_area->window, "motion-notify-event",
                    G_CALLBACK (motion_notify_event_cb), select_area);

  window = GTK_WINDOW (select_area->window);

  gtk_window_move (window, -100, -100);
  gtk_window_resize (window, 10, 10);
  gtk_widget_show (select_area->window);
}

static void
gf_select_area_class_init (GfSelectAreaClass *select_area_class)
{
}

static void
gf_select_area_init (GfSelectArea *select_area)
{
}

GfSelectArea *
gf_select_area_new (void)
{
  return g_object_new (GF_TYPE_SELECT_AREA, NULL);
}

/**
 * gf_select_area_select_async:
 * @select_area: a #GfSelectArea
 * @modes: what the user may select
 * @cancellable: (nullable): a #GCancellable
 * @callback: a #GAsyncReadyCallback
 * @user_data: user data for @callback
 *
 * Grabs the pointer and the keyboard and lets the user select an area, a
 * point or the whole screen, as allowed by @modes. Escape cancels. Once
 * the selection ends, the grab is released and the selection overlay is
 * gone from the screen before @callback is called.
 *
 * A #GfSelectArea can only be used for one selection.
 */
void
gf_select_area_select_async (GfSelectArea        *select_area,
                             GfSelectAreaMode     modes,
                             GCancellable        *cancellable,
                             GAsyncReadyCallback  callback,
                             gpointer             user_data)
{
  GTask *task;
  GdkDisplay *display;
  GdkCursor *cursor;
  GdkSeat *seat;
  GdkWindow *window;
  GdkSeatCapabilities capabilities;
  GdkGrabStatus status;

  g_return_if_fail (GF_IS_SELECT_AREA (select_area));
  g_return_if_fail (select_area->modes == 0);
  g_return_if_fail (modes != 0);

  task = g_task_new (select_area, cancellable, callback, user_data);
  g_task_set_source_tag (task, gf_select_area_select_async);

  if (g_task_return_error_if_cancelled (task))
    {
      g_object_unref (task);
      return;
    }

  select_area->modes = modes;
  setup_window (select_area);

  display = gdk_display_get_default ();
  cursor = gdk_cursor_new_for_display (display, GDK_CROSSHAIR);
  seat = gdk_display_get_default_seat (display);
  window = gtk_widget_get_window (select_area->window);

  capabilities = GDK_SEAT_CAPABILITY_POINTER |
                 GDK_SEAT_CAPABILITY_KEYBOARD;

  status = gdk_seat_grab (seat, window, capabilities, FALSE, cursor,
                          NULL, NULL, NULL);
  g_object_unref (cursor);

  if (status != GDK_GRAB_SUCCESS)
    {
      stop_selection (select_area);

      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED,
                               "Failed to grab pointer and keyboard");
      g_object_unref (task);

      return;
    }

  select_area->seat = g_object_ref (seat);
  select_area->task = task;

  if (cancellable != NULL)
    {
      select_area->cancelled_id = g_signal_connect (cancellable, "cancelled",
                                                    G_CALLBACK (cancelled_cb),
                                                    select_area);
    }
}

/**
 * gf_select_area_select_finish:
 * @select_area: a #GfSelectArea
 * @result: the #GAsyncResult passed to the callback
 * @mode: (out) (optional): what the user selected
 * @rect: (out) (optional): the selection
 * @error: return location for a #GError
 *
 * Finishes a selection started with gf_select_area_select_async(). For
 * %GF_SELECT_AREA_MODE_AREA @rect is the selected area, for
 * %GF_SELECT_AREA_MODE_POINT its position is the selected point and its
 * size is zero, and for %GF_SELECT_AREA_MODE_SCREEN it is empty.
 *
 * Returns: %TRUE if the user made a selection, %FALSE with @error set
 *     (%G_IO_ERROR_CANCELLED if the user cancelled) otherwise.
 */
gboolean
gf_select_area_select_finish (GfSelectArea      *select_area,
                              GAsyncResult      *result,
                              GfSelectAreaMode  *mode,
                              GdkRectangle      *rect,
                              GError           **error)
{
  g_return_val_if_fail (g_task_is_valid (result, select_area), FALSE);

  if (!g_task_propagate_boolean (G_TASK (result), error))
    return FALSE;

  if (mode != NULL)
    *mode = select_area->mode;

  if (rect != NULL)
    *rect = select_area->rect;

  return TRUE;
}

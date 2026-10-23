/*
 * Copyright (C) 2014 Red Hat, Inc.
 * Copyright (C) 2016-2019 Alberts Muktupāvels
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
 */

#include "config.h"

#include <gio/gio.h>
#include <gdk/gdk.h>
#include <gdk/gdkx.h>
#include <gdesktop-enums.h>
#include <gtk/gtk.h>
#include <string.h>
#include <X11/extensions/XInput.h>
#include <X11/extensions/XInput2.h>
#include <X11/Xatom.h>
#include <X11/XKBlib.h>

#include "backends/gf-logical-monitor-private.h"
#include "backends/gf-monitor-manager-private.h"
#include "backends/gf-monitor-private.h"
#include "gf-input-settings.h"

typedef void (* ConfigBoolFunc)   (GfInputSettings *settings,
                                   GdkDevice       *device,
                                   gboolean         value);

typedef void (* ConfigDoubleFunc) (GfInputSettings *settings,
                                   GdkDevice       *device,
                                   gdouble          value);

typedef void (* ConfigUintFunc)   (GfInputSettings *settings,
                                   GdkDevice       *device,
                                   guint            value);

/* xf86-input-wacom button action codes, see Xwacom.h */
#define WACOM_AC_KEY         0x00010000
#define WACOM_AC_KEYBTNPRESS 0x00100000

/* Up to four modifiers and a key, each pressed and released */
#define WACOM_MAX_KEY_ACTIONS 10

#define WACOM_ROTATE_NONE 0
#define WACOM_ROTATE_HALF 3

typedef struct
{
  GfInputSettings *settings;
  GdkDevice       *device;

  GSettings       *gsettings;
  gulong           changed_id;

  /* We only reset the matrix if we changed it before, so that mappings
   * set by other means (e.g. xsetwacom) are kept when GNOME settings
   * don't ask for one.
   */
  gboolean         matrix_set;

  /* Tablet tools */
  gulong           tool_changed_id;
  guint64          tool_serial;
  GSettings       *tool_settings;
  gulong           tool_settings_changed_id;

  /* Tablet pads */
  GPtrArray       *pad_buttons;

  /* Wacom button actions (X button numbers) that we have set */
  guint64          button_actions_set;
} DeviceMappingInfo;

typedef struct
{
  DeviceMappingInfo *info;
  guint              button;
  GSettings         *gsettings;
  gulong             changed_id;
} PadButtonInfo;

struct _GfInputSettings
{
  GObject           parent;

  Display          *xdisplay;

  int               xkb_event_base;
  int               xkb_error_base;

  GdkSeat          *seat;

  GfMonitorManager *monitor_manager;
  gulong            monitors_changed_id;

  GSettings        *mouse;
  GSettings        *touchpad;
  GSettings        *trackball;
  GSettings        *keyboard;

  GHashTable       *mappable_devices;
};

G_DEFINE_TYPE (GfInputSettings, gf_input_settings, G_TYPE_OBJECT)

enum
{
  SCROLL_METHOD_FIELD_2FG,
  SCROLL_METHOD_FIELD_EDGE,
  SCROLL_METHOD_FIELD_BUTTON,

  SCROLL_METHOD_NUM_FIELDS
};

static void *
get_property (GfInputSettings *settings,
              GdkDevice       *device,
              const gchar     *property,
              Atom             type,
              gint             format,
              gulong           nitems)
{
  Atom property_atom;
  gint device_id;
  GdkDisplay *display;
  gint rc;
  Atom type_ret;
  gint format_ret;
  gulong nitems_ret;
  gulong bytes_after_ret;
  guchar *data_ret;

  property_atom = XInternAtom (settings->xdisplay, property, True);
  if (!property_atom)
    return NULL;

  device_id = gdk_x11_device_get_id (device);
  data_ret = NULL;

  display = gdk_display_get_default ();
  gdk_x11_display_error_trap_push (display);

  rc = XIGetProperty (settings->xdisplay, device_id, property_atom,
                      0, 10, False, type, &type_ret, &format_ret,
                      &nitems_ret, &bytes_after_ret, &data_ret);

  gdk_x11_display_error_trap_pop_ignored (display);

  if (rc == Success && type_ret == type && format_ret == format && nitems_ret >= nitems)
    return data_ret;

  if (data_ret)
    XFree (data_ret);

  return NULL;
}

static void
change_property (GfInputSettings *settings,
                 GdkDevice       *device,
                 const gchar     *property,
                 Atom             type,
                 gint             format,
                 void            *data,
                 gulong           nitems)
{
  Atom property_atom;
  gint device_id;
  guchar *data_ret;

  property_atom = XInternAtom (settings->xdisplay, property, True);
  if (!property_atom)
    return;

  device_id = gdk_x11_device_get_id (device);
  data_ret = NULL;

  data_ret = get_property (settings, device, property, type, format, nitems);
  if (!data_ret)
    return;

  XIChangeProperty (settings->xdisplay, device_id, property_atom, type,
                    format, XIPropModeReplace, data, nitems);
  XFree (data_ret);
}

static GList *
get_devices (GfInputSettings *settings,
             GdkInputSource   source)
{
  const GList *devices;
  const GList *l;
  GList *list;

  devices = gdk_seat_get_slaves (settings->seat, GDK_SEAT_CAPABILITY_ALL);
  list = NULL;

  for (l = devices; l; l = l->next)
    {
      GdkDevice *device;

      device = GDK_DEVICE (l->data);

      if (gdk_device_get_source (device) != source ||
          gdk_device_get_device_type (device) == GDK_DEVICE_TYPE_MASTER)
        continue;

      list = g_list_prepend (list, device);
    }

  return list;
}

static void
device_set_bool_setting (GfInputSettings *settings,
                         GdkDevice       *device,
                         ConfigBoolFunc   func,
                         gboolean         value)
{
  func (settings, device, value);
}

static void
set_bool_setting (GfInputSettings *settings,
                  GdkInputSource   source,
                  ConfigBoolFunc   func,
                  gboolean         value)
{
  GList *devices;
  GList *d;

  devices = get_devices (settings, source);

  for (d = devices; d; d = d->next)
    device_set_bool_setting (settings, d->data, func, value);

  g_list_free (devices);
}

static void
device_set_double_setting (GfInputSettings  *settings,
                           GdkDevice        *device,
                           ConfigDoubleFunc  func,
                           gdouble           value)
{
  func (settings, device, value);
}

static void
set_double_setting (GfInputSettings  *settings,
                    GdkInputSource    source,
                    ConfigDoubleFunc  func,
                    gdouble           value)
{
  GList *devices;
  GList *d;

  devices = get_devices (settings, source);

  for (d = devices; d; d = d->next)
    device_set_double_setting (settings, d->data, func, value);

  g_list_free (devices);
}

static void
device_set_uint_setting (GfInputSettings *settings,
                         GdkDevice       *device,
                         ConfigUintFunc   func,
                         guint            value)
{
  func (settings, device, value);
}

static void
set_uint_setting (GfInputSettings *settings,
                  GdkInputSource   source,
                  ConfigUintFunc   func,
                  guint            value)
{
  GList *devices;
  GList *d;

  devices = get_devices (settings, source);

  for (d = devices; d; d = d->next)
    device_set_uint_setting (settings, d->data, func, value);

  g_list_free (devices);
}

static void
set_speed (GfInputSettings *settings,
           GdkDevice       *device,
           gdouble          speed)
{
  gfloat value = speed;

  change_property (settings, device, "libinput Accel Speed",
                   XInternAtom (settings->xdisplay, "FLOAT", False),
                   32, &value, 1);
}

static void
set_left_handed (GfInputSettings *settings,
                 GdkDevice       *device,
                 gboolean         enabled)
{
  guchar value = (enabled) ? 1 : 0;

  change_property (settings, device, "libinput Left Handed Enabled",
                   XA_INTEGER, 8, &value, 1);
}

static void
set_invert_scroll (GfInputSettings *settings,
                   GdkDevice       *device,
                   gboolean         inverted)
{
  guchar value = (inverted) ? 1 : 0;

  change_property (settings, device, "libinput Natural Scrolling Enabled",
                   XA_INTEGER, 8, &value, 1);
}

static void
set_accel_profile (GfInputSettings             *settings,
                   GdkDevice                   *device,
                   GDesktopPointerAccelProfile  profile)
{
  guchar *available;
  guchar *defaults;
  guchar values[2] = { 0 }; /* adaptive, flat */

  available = get_property (settings, device,
                            "libinput Accel Profiles Available",
                            XA_INTEGER, 8, 2);

  defaults = get_property (settings, device,
                           "libinput Accel Profile Enabled Default",
                           XA_INTEGER, 8, 2);

  if (!available || !defaults)
    {
      if (available)
        XFree (available);

      if (defaults)
        XFree (defaults);

      return;
    }

  memcpy (values, defaults, 2);

  switch (profile)
    {
      case G_DESKTOP_POINTER_ACCEL_PROFILE_FLAT:
        values[0] = 0;
        values[1] = 1;
        break;
      case G_DESKTOP_POINTER_ACCEL_PROFILE_ADAPTIVE:
        values[0] = 1;
        values[1] = 0;
        break;
      case G_DESKTOP_POINTER_ACCEL_PROFILE_DEFAULT:
        break;
#ifdef HAVE_GDESKTOP_POINTER_ACCEL_PROFILE_CUSTOM
      case G_DESKTOP_POINTER_ACCEL_PROFILE_CUSTOM:
        /* custom acceleration curves are not supported, use default */
        break;
#endif
      default:
        g_warn_if_reached ();
        break;
    }

  change_property (settings, device, "libinput Accel Profile Enabled",
                   XA_INTEGER, 8, &values, 2);

  if (available)
    XFree (available);

  if (defaults)
    XFree (defaults);
}

static void
set_tap_enabled (GfInputSettings *settings,
                 GdkDevice       *device,
                 gboolean         enabled)
{
  guchar value = (enabled) ? 1 : 0;

  change_property (settings, device, "libinput Tapping Enabled",
                   XA_INTEGER, 8, &value, 1);
}

static void
set_disable_while_typing (GfInputSettings *settings,
                          GdkDevice       *device,
                          gboolean         enabled)
{
  guchar value = (enabled) ? 1 : 0;

  change_property (settings, device, "libinput Disable While Typing Enabled",
                   XA_INTEGER, 8, &value, 1);
}

static void
set_send_events (GfInputSettings          *settings,
                 GdkDevice                *device,
                 GDesktopDeviceSendEvents  mode)
{
  guchar *available;
  guchar values[2] = { 0 }; /* disabled, disabled-on-external-mouse */

  available = get_property (settings, device,
                            "libinput Send Events Modes Available",
                            XA_INTEGER, 8, 2);

  if (!available)
    return;

  switch (mode)
    {
      case G_DESKTOP_DEVICE_SEND_EVENTS_DISABLED:
        values[0] = 1;
        break;
      case G_DESKTOP_DEVICE_SEND_EVENTS_DISABLED_ON_EXTERNAL_MOUSE:
        values[1] = 1;
        break;
      case G_DESKTOP_DEVICE_SEND_EVENTS_ENABLED:
      default:
        break;
    }

  if ((values[0] && !available[0]) || (values[1] && !available[1]))
    g_warning ("Device '%s' does not support sendevents mode %d",
               gdk_device_get_name (device), mode);
  else
    change_property (settings, device, "libinput Send Events Mode Enabled",
                     XA_INTEGER, 8, &values, 2);

  XFree (available);
}

static void
set_edge_scroll (GfInputSettings *settings,
                 GdkDevice       *device,
                 gboolean         edge_scroll_enabled)
{
  guchar values[SCROLL_METHOD_NUM_FIELDS] = { 0 }; /* 2fg, edge, button. The last value is unused */
  guchar *available = NULL;
  guchar *current = NULL;

  available = get_property (settings, device,
                            "libinput Scroll Methods Available",
                            XA_INTEGER, 8, SCROLL_METHOD_NUM_FIELDS);

  if (!available || !available[SCROLL_METHOD_FIELD_EDGE])
    {
      if (available)
        XFree (available);

      return;
    }

  current = get_property (settings, device,
                          "libinput Scroll Method Enabled",
                          XA_INTEGER, 8, SCROLL_METHOD_NUM_FIELDS);

  if (!current)
    {
      XFree (available);

      return;
    }

  memcpy (values, current, SCROLL_METHOD_NUM_FIELDS);

  values[SCROLL_METHOD_FIELD_EDGE] = !!edge_scroll_enabled;
  change_property (settings, device, "libinput Scroll Method Enabled",
                   XA_INTEGER, 8, &values, SCROLL_METHOD_NUM_FIELDS);

  XFree (available);
  XFree (current);
}

static void
set_two_finger_scroll (GfInputSettings *settings,
                       GdkDevice       *device,
                       gboolean         two_finger_scroll_enabled)
{
  guchar values[SCROLL_METHOD_NUM_FIELDS] = { 0 }; /* 2fg, edge, button. The last value is unused */
  guchar *available = NULL;
  guchar *current = NULL;

  available = get_property (settings, device,
                            "libinput Scroll Methods Available",
                            XA_INTEGER, 8, SCROLL_METHOD_NUM_FIELDS);

  if (!available || !available[SCROLL_METHOD_FIELD_2FG])
    {
      if (available)
        XFree (available);

      return;
    }

  current = get_property (settings, device,
                          "libinput Scroll Method Enabled",
                          XA_INTEGER, 8, SCROLL_METHOD_NUM_FIELDS);

  if (!current)
    {
      XFree (available);

      return;
    }

  memcpy (values, current, SCROLL_METHOD_NUM_FIELDS);

  values[SCROLL_METHOD_FIELD_2FG] = !!two_finger_scroll_enabled;
  change_property (settings, device, "libinput Scroll Method Enabled",
                   XA_INTEGER, 8, &values, SCROLL_METHOD_NUM_FIELDS);

  XFree (available);
  XFree (current);
}

static void
set_click_method (GfInputSettings             *settings,
                  GdkDevice                   *device,
                  GDesktopTouchpadClickMethod  mode)
{
  guchar *available;
  guchar *defaults;
  guchar values[2] = { 0 }; /* buttonareas, clickfinger */

  available = get_property (settings, device,
                            "libinput Click Methods Available",
                            XA_INTEGER, 8, 2);

  if (!available)
    return;

  switch (mode)
    {
      case G_DESKTOP_TOUCHPAD_CLICK_METHOD_DEFAULT:
        defaults = get_property (settings, device,
                                 "libinput Click Method Enabled Default",
                                 XA_INTEGER, 8, 2);

        if (!defaults)
          break;

        memcpy (values, defaults, 2);
        XFree (defaults);
        break;
      case G_DESKTOP_TOUCHPAD_CLICK_METHOD_NONE:
        break;
      case G_DESKTOP_TOUCHPAD_CLICK_METHOD_AREAS:
        values[0] = 1;
        break;
      case G_DESKTOP_TOUCHPAD_CLICK_METHOD_FINGERS:
        values[1] = 1;
        break;
      default:
        g_assert_not_reached ();
        return;
  }

  if ((values[0] && !available[0]) || (values[1] && !available[1]))
    g_warning ("Device '%s' does not support click method %d",
               gdk_device_get_name (device), mode);
  else
    change_property (settings, device, "libinput Click Method Enabled",
                     XA_INTEGER, 8, &values, 2);

  XFree (available);
}

static void
set_scroll_button (GfInputSettings *settings,
                   GdkDevice       *device,
                   guint            button)
{
  change_property (settings, device, "libinput Button Scrolling Button",
                   XA_INTEGER, 32, &button, 1);
}

static gboolean
device_is_trackball (GdkDevice *device)
{
  gboolean is_trackball;
  gchar *name;

  if (gdk_device_get_device_type (device) == GDK_DEVICE_TYPE_MASTER)
    return FALSE;

  name = g_ascii_strdown (gdk_device_get_name (device), -1);
  is_trackball = strstr (name, "trackball") != NULL;
  g_free (name);

  return is_trackball;
}

static void
update_touchpad_left_handed (GfInputSettings *settings,
                             GdkDevice       *device)
{
  GDesktopTouchpadHandedness handedness;
  gboolean enabled;

  if (device && gdk_device_get_source (device) != GDK_SOURCE_TOUCHPAD)
    return;

  handedness = g_settings_get_enum (settings->touchpad, "left-handed");
  enabled = FALSE;

  switch (handedness)
    {
      case G_DESKTOP_TOUCHPAD_HANDEDNESS_RIGHT:
        enabled = FALSE;
        break;
      case G_DESKTOP_TOUCHPAD_HANDEDNESS_LEFT:
        enabled = TRUE;
        break;
      case G_DESKTOP_TOUCHPAD_HANDEDNESS_MOUSE:
        enabled = g_settings_get_boolean (settings->mouse, "left-handed");
        break;
      default:
        g_assert_not_reached ();
        break;
    }

  if (device)
    {
      device_set_bool_setting (settings, device,
                               set_left_handed, enabled);
    }
  else
    {
      set_bool_setting (settings, GDK_SOURCE_TOUCHPAD,
                        set_left_handed, enabled);
    }
}

static void
update_mouse_left_handed (GfInputSettings *settings,
                          GdkDevice       *device)
{
  gboolean enabled;

  if (device && gdk_device_get_source (device) != GDK_SOURCE_MOUSE)
    return;

  enabled = g_settings_get_boolean (settings->mouse, "left-handed");

  if (device)
    {
      device_set_bool_setting (settings, device, set_left_handed, enabled);
    }
  else
    {
      GDesktopTouchpadHandedness handedness;

      set_bool_setting (settings, GDK_SOURCE_MOUSE, set_left_handed, enabled);

      handedness = g_settings_get_enum (settings->touchpad, "left-handed");

      /* Also update touchpads if they're following mouse settings */
      if (handedness == G_DESKTOP_TOUCHPAD_HANDEDNESS_MOUSE)
        update_touchpad_left_handed (settings, NULL);
    }
}

static void
update_mouse_speed (GfInputSettings *settings,
                    GdkDevice       *device)
{
  gdouble value;

  if (device &&
      gdk_device_get_source (device) != GDK_SOURCE_MOUSE &&
      gdk_device_get_source (device) != GDK_SOURCE_TRACKPOINT)
    return;

  value = g_settings_get_double (settings->mouse, "speed");

  if (device)
    {
      device_set_double_setting (settings, device, set_speed, value);
    }
  else
    {
      set_double_setting (settings, GDK_SOURCE_MOUSE, set_speed, value);
      set_double_setting (settings, GDK_SOURCE_TRACKPOINT, set_speed, value);
    }
}

static void
update_mouse_natural_scroll (GfInputSettings *settings,
                             GdkDevice       *device)
{
  gboolean value;

  if (device &&
      gdk_device_get_source (device) != GDK_SOURCE_MOUSE &&
      gdk_device_get_source (device) != GDK_SOURCE_TRACKPOINT)
    return;

  value = g_settings_get_boolean (settings->mouse, "natural-scroll");

  if (device)
    {
      device_set_bool_setting (settings, device, set_invert_scroll, value);
    }
  else
    {
      set_bool_setting (settings, GDK_SOURCE_MOUSE,
                        set_invert_scroll, value);
      set_bool_setting (settings, GDK_SOURCE_TRACKPOINT,
                        set_invert_scroll, value);
    }
}

static void
update_mouse_accel_profile (GfInputSettings *settings,
                            GdkDevice       *device)
{
  GDesktopPointerAccelProfile profile;

  if (device && gdk_device_get_source (device) != GDK_SOURCE_MOUSE)
    return;

  profile = g_settings_get_enum (settings->mouse, "accel-profile");

  if (device)
    {
      device_set_uint_setting (settings, device, set_accel_profile, profile);
    }
  else
    {
      set_uint_setting (settings, GDK_SOURCE_MOUSE, set_accel_profile, profile);
    }
}

static void
update_touchpad_speed (GfInputSettings *settings,
                       GdkDevice       *device)
{
  gdouble value;

  if (device && gdk_device_get_source (device) != GDK_SOURCE_TOUCHPAD)
    return;

  value = g_settings_get_double (settings->touchpad, "speed");

  if (device)
    {
      device_set_double_setting (settings, device, set_speed, value);
    }
  else
    {
      set_double_setting (settings, GDK_SOURCE_TOUCHPAD, set_speed, value);
    }
}

static void
update_touchpad_natural_scroll (GfInputSettings *settings,
                                GdkDevice       *device)
{
  gboolean value;

  if (device && gdk_device_get_source (device) != GDK_SOURCE_TOUCHPAD)
    return;

  value = g_settings_get_boolean (settings->touchpad, "natural-scroll");

  if (device)
    {
      device_set_bool_setting (settings, device, set_invert_scroll, value);
    }
  else
    {
      set_bool_setting (settings, GDK_SOURCE_TOUCHPAD,
                        set_invert_scroll, value);
    }
}

static void
update_touchpad_tap_enabled (GfInputSettings *settings,
                             GdkDevice       *device)
{
  gboolean enabled;

  if (device && gdk_device_get_source (device) != GDK_SOURCE_TOUCHPAD)
    return;

  enabled = g_settings_get_boolean (settings->touchpad, "tap-to-click");

  if (device)
    {
      device_set_bool_setting (settings, device,
                               set_tap_enabled, enabled);
    }
  else
    {
      set_bool_setting (settings, GDK_SOURCE_TOUCHPAD,
                        set_tap_enabled, enabled);
    }
}

static void
update_touchpad_disable_while_typing (GfInputSettings *settings,
                                      GdkDevice       *device)
{
  gboolean enabled;

  if (device && gdk_device_get_source (device) != GDK_SOURCE_TOUCHPAD)
    return;

  enabled = g_settings_get_boolean (settings->touchpad, "disable-while-typing");

  if (device)
    {
      device_set_bool_setting (settings, device,
                               set_disable_while_typing, enabled);
    }
  else
    {
      set_bool_setting (settings, GDK_SOURCE_TOUCHPAD,
                        set_disable_while_typing, enabled);
    }
}

static void
update_touchpad_send_events (GfInputSettings *settings,
                             GdkDevice       *device)
{
  GDesktopDeviceSendEvents mode;

  if (device && gdk_device_get_source (device) != GDK_SOURCE_TOUCHPAD)
    return;

  mode = g_settings_get_enum (settings->touchpad, "send-events");

  if (device)
    {
      device_set_uint_setting (settings, device,
                               set_send_events, mode);
    }
  else
    {
      set_uint_setting (settings, GDK_SOURCE_TOUCHPAD,
                        set_send_events, mode);
    }
}

static void
update_touchpad_edge_scroll (GfInputSettings *settings,
                             GdkDevice       *device)
{
  gboolean edge_scroll_enabled;
  gboolean two_finger_scroll_enabled;

  if (device && gdk_device_get_source (device) != GDK_SOURCE_TOUCHPAD)
    return;

  edge_scroll_enabled = g_settings_get_boolean (settings->touchpad,
                                                "edge-scrolling-enabled");

  two_finger_scroll_enabled = g_settings_get_boolean (settings->touchpad,
                                                      "two-finger-scrolling-enabled");

  /* If both are enabled we prefer two finger. */
  if (edge_scroll_enabled && two_finger_scroll_enabled)
    edge_scroll_enabled = FALSE;

  if (device)
    {
      device_set_bool_setting (settings, device,
                               set_edge_scroll, edge_scroll_enabled);
    }
  else
    {
      set_bool_setting (settings, GDK_SOURCE_TOUCHPAD,
                        set_edge_scroll, edge_scroll_enabled);
    }
}

static void
update_touchpad_two_finger_scroll (GfInputSettings *settings,
                                   GdkDevice       *device)
{
  gboolean two_finger_scroll_enabled;

  if (device && gdk_device_get_source (device) != GDK_SOURCE_TOUCHPAD)
    return;

  two_finger_scroll_enabled = g_settings_get_boolean (settings->touchpad,
                                                      "two-finger-scrolling-enabled");

  /* Disable edge since they can't both be set. */
  if (two_finger_scroll_enabled)
    update_touchpad_edge_scroll (settings, device);

  if (device)
    {
      device_set_bool_setting (settings, device,
                               set_two_finger_scroll, two_finger_scroll_enabled);
    }
  else
    {
      set_bool_setting (settings, GDK_SOURCE_TOUCHPAD,
                        set_two_finger_scroll, two_finger_scroll_enabled);
    }

  /* Edge might have been disabled because two finger was on. */
  if (!two_finger_scroll_enabled)
    update_touchpad_edge_scroll (settings, device);
}

static void
update_touchpad_click_method (GfInputSettings *settings,
                              GdkDevice       *device)
{
  GDesktopTouchpadClickMethod method;

  if (device && gdk_device_get_source (device) != GDK_SOURCE_TOUCHPAD)
    return;

  method = g_settings_get_enum (settings->touchpad, "click-method");

  if (device)
    {
      device_set_uint_setting (settings, device,
                               set_click_method, method);
    }
  else
    {
      set_uint_setting (settings, GDK_SOURCE_TOUCHPAD,
                        set_click_method, method);
    }
}

static void
update_trackball_scroll_button (GfInputSettings *settings,
                                GdkDevice       *device)
{
  guint button;

  if (device && !device_is_trackball (device))
    return;

  /* This key is 'i' in the schema but it also specifies a minimum
   * range of 0 so the cast here is safe.
   */
  button = (guint) g_settings_get_int (settings->trackball,
                                       "scroll-wheel-emulation-button");

  if (device)
    {
      device_set_uint_setting (settings, device, set_scroll_button, button);
    }
  else
    {
      const GList *devices;
      const GList *l;

      devices = gdk_seat_get_slaves (settings->seat, GDK_SEAT_CAPABILITY_ALL);

      for (l = devices; l; l = l->next)
        {
          device = GDK_DEVICE (l->data);

          if (!device_is_trackball (device))
            continue;

          device_set_uint_setting (settings, device, set_scroll_button, button);
        }
    }
}

static void
update_trackball_accel_profile (GfInputSettings *settings,
                                GdkDevice       *device)
{
  GDesktopPointerAccelProfile profile;

  if (device && !device_is_trackball (device))
    return;

  profile = g_settings_get_enum (settings->trackball, "accel-profile");

  if (device)
    {
      device_set_uint_setting (settings, device, set_accel_profile, profile);
    }
  else
    {
      const GList *devices;
      const GList *l;

      devices = gdk_seat_get_slaves (settings->seat, GDK_SEAT_CAPABILITY_ALL);

      for (l = devices; l; l = l->next)
        {
          device = GDK_DEVICE (l->data);

          if (!device_is_trackball (device))
            continue;

          device_set_uint_setting (settings, device, set_accel_profile, profile);
        }
    }
}

static void
update_keyboard_repeat (GfInputSettings *settings)
{
  gboolean repeat;
  guint delay;
  guint interval;

  repeat = g_settings_get_boolean (settings->keyboard, "repeat");
  delay = g_settings_get_uint (settings->keyboard, "delay");
  interval = g_settings_get_uint (settings->keyboard, "repeat-interval");

  if (repeat)
    {
      XAutoRepeatOn (settings->xdisplay);
      XkbSetAutoRepeatRate (settings->xdisplay, XkbUseCoreKbd, delay, interval);
    }
  else
    {
      XAutoRepeatOff (settings->xdisplay);
    }
}

static void
maybe_save_numlock_state (GfInputSettings *self,
                          gboolean         numlock_state)
{
  if (!g_settings_get_boolean (self->keyboard, "remember-numlock-state"))
    return;

  if (g_settings_get_boolean (self->keyboard, "numlock-state") == numlock_state)
    return;

  g_settings_set_boolean (self->keyboard, "numlock-state", numlock_state);
}

static void
maybe_restore_numlock_state (GfInputSettings *self)
{
  unsigned int numlock_mask;
  unsigned int affect;
  unsigned int values;

  if (self->xkb_event_base == -1)
    return;

  if (!g_settings_get_boolean (self->keyboard, "remember-numlock-state"))
    return;

  numlock_mask = XkbKeysymToModifiers (self->xdisplay, XK_Num_Lock);
  affect = values = 0;

  affect = numlock_mask;
  if (g_settings_get_boolean (self->keyboard, "numlock-state"))
    values |= numlock_mask;

  XkbLockModifiers (self->xdisplay, XkbUseCoreKbd, affect, values);
}

static GdkFilterReturn
xkb_event_filter_cb (GdkXEvent *gdk_x_event,
                     GdkEvent  *gdk_event,
                     void      *user_data)
{
  GfInputSettings *self;
  XEvent *x_event;
  XkbEvent *xkb_event;

  self = GF_INPUT_SETTINGS (user_data);
  x_event = (XEvent *) gdk_x_event;

  if (x_event->type != self->xkb_event_base)
    return GDK_FILTER_CONTINUE;

  xkb_event = (XkbEvent *) gdk_x_event;

  if (xkb_event->any.xkb_type != XkbStateNotify)
    return GDK_FILTER_CONTINUE;

  if (xkb_event->state.changed & XkbModifierLockMask)
    {
      unsigned int numlock_mask;
      gboolean numlock_state;

      numlock_mask = XkbKeysymToModifiers (self->xdisplay, XK_Num_Lock);
      numlock_state = (xkb_event->state.locked_mods & numlock_mask) == numlock_mask;

      maybe_save_numlock_state (self, numlock_state);
    }

  return GDK_FILTER_CONTINUE;
}

static void
settings_changed_cb (GSettings       *gsettings,
                     const gchar     *key,
                     GfInputSettings *settings)
{
  if (gsettings == settings->mouse)
    {
      if (strcmp (key, "left-handed") == 0)
        update_mouse_left_handed (settings, NULL);
      else if (strcmp (key, "speed") == 0)
        update_mouse_speed (settings, NULL);
      else if (strcmp (key, "natural-scroll") == 0)
        update_mouse_natural_scroll (settings, NULL);
      else if (strcmp (key, "accel-profile") == 0)
        update_mouse_accel_profile (settings, NULL);
    }
  else if (gsettings == settings->touchpad)
    {
      if (strcmp (key, "left-handed") == 0)
        update_touchpad_left_handed (settings, NULL);
      else if (strcmp (key, "speed") == 0)
        update_touchpad_speed (settings, NULL);
      else if (strcmp (key, "natural-scroll") == 0)
        update_touchpad_natural_scroll (settings, NULL);
      else if (strcmp (key, "tap-to-click") == 0)
        update_touchpad_tap_enabled (settings, NULL);
      else if (strcmp (key, "disable-while-typing") == 0)
        update_touchpad_disable_while_typing (settings, NULL);
      else if (strcmp (key, "send-events") == 0)
        update_touchpad_send_events (settings, NULL);
      else if (strcmp (key, "edge-scrolling-enabled") == 0)
        update_touchpad_edge_scroll (settings, NULL);
      else if (strcmp (key, "two-finger-scrolling-enabled") == 0)
        update_touchpad_two_finger_scroll (settings, NULL);
      else if (strcmp (key, "click-method") == 0)
        update_touchpad_click_method (settings, NULL);
    }
  else if (gsettings == settings->trackball)
    {
      if (strcmp (key, "scroll-wheel-emulation-button") == 0)
        update_trackball_scroll_button (settings, NULL);
      else if (strcmp (key, "accel-profile") == 0)
        update_trackball_accel_profile (settings, NULL);
    }
  else if (gsettings == settings->keyboard)
    {
      if (strcmp (key, "repeat") == 0 ||
          strcmp (key, "repeat-interval") == 0 ||
          strcmp (key, "delay") == 0)
        update_keyboard_repeat (settings);
    }
}

static gboolean
device_is_tablet_tool (GdkDevice *device)
{
  GdkInputSource source;

  source = gdk_device_get_source (device);

  return source == GDK_SOURCE_PEN ||
         source == GDK_SOURCE_ERASER ||
         source == GDK_SOURCE_CURSOR;
}

static gboolean
device_is_stylus (GdkDevice *device)
{
  GdkInputSource source;

  source = gdk_device_get_source (device);

  return source == GDK_SOURCE_PEN || source == GDK_SOURCE_ERASER;
}

static gboolean
settings_has_key (GSettings   *gsettings,
                  const gchar *key)
{
  GSettingsSchema *schema;
  gboolean has_key;

  g_object_get (gsettings, "settings-schema", &schema, NULL);
  has_key = g_settings_schema_has_key (schema, key);
  g_settings_schema_unref (schema);

  return has_key;
}

static void *
get_property_items (GfInputSettings *settings,
                    GdkDevice       *device,
                    const gchar     *property,
                    Atom             type,
                    gint             format,
                    gulong          *nitems)
{
  Atom property_atom;
  GdkDisplay *display;
  gint rc;
  Atom type_ret;
  gint format_ret;
  gulong bytes_after_ret;
  guchar *data_ret;

  *nitems = 0;

  property_atom = XInternAtom (settings->xdisplay, property, True);
  if (!property_atom)
    return NULL;

  data_ret = NULL;

  display = gdk_display_get_default ();
  gdk_x11_display_error_trap_push (display);

  rc = XIGetProperty (settings->xdisplay, gdk_x11_device_get_id (device),
                      property_atom, 0, 256, False, type, &type_ret,
                      &format_ret, nitems, &bytes_after_ret, &data_ret);

  gdk_x11_display_error_trap_pop_ignored (display);

  if (rc == Success && type_ret == type && format_ret == format && *nitems > 0)
    return data_ret;

  if (data_ret)
    XFree (data_ret);

  *nitems = 0;

  return NULL;
}

static gboolean
monitor_has_twin (GfMonitor *monitor,
                  GList     *monitors)
{
  GList *l;

  for (l = monitors; l; l = l->next)
    {
      if (l->data == monitor)
        continue;

      if (g_strcmp0 (gf_monitor_get_vendor (monitor),
                     gf_monitor_get_vendor (l->data)) == 0 &&
          g_strcmp0 (gf_monitor_get_product (monitor),
                     gf_monitor_get_product (l->data)) == 0 &&
          g_strcmp0 (gf_monitor_get_serial (monitor),
                     gf_monitor_get_serial (l->data)) == 0)
        return TRUE;
    }

  return FALSE;
}

static void
find_monitor (GfInputSettings   *settings,
              GSettings         *gsettings,
              GdkDevice         *device,
              GfMonitor        **out_monitor,
              GfLogicalMonitor **out_logical_monitor)
{
  gchar **edid;
  guint n_values;
  GList *monitors;
  GList *l;

  if (!settings->monitor_manager)
    return;

  edid = g_settings_get_strv (gsettings, "output");
  n_values = g_strv_length (edid);

  if (n_values < 3)
    {
      g_warning ("EDID configuration for device '%s' is incorrect, "
                 "must have at least 3 values", gdk_device_get_name (device));

      g_strfreev (edid);
      return;
    }

  if (!*edid[0] && !*edid[1] && !*edid[2])
    {
      g_strfreev (edid);
      return;
    }

  monitors = gf_monitor_manager_get_monitors (settings->monitor_manager);

  for (l = monitors; l; l = l->next)
    {
      GfMonitor *monitor;
      GfLogicalMonitor *logical_monitor;

      monitor = l->data;
      logical_monitor = gf_monitor_get_logical_monitor (monitor);

      if (!logical_monitor)
        continue;

      if (g_strcmp0 (gf_monitor_get_vendor (monitor), edid[0]) != 0 ||
          g_strcmp0 (gf_monitor_get_product (monitor), edid[1]) != 0 ||
          g_strcmp0 (gf_monitor_get_serial (monitor), edid[2]) != 0)
        continue;

      /* The 4th value if set contains the connector (e.g. HDMI-1), use
       * it for disambiguation if multiple monitors with the same EDID
       * data are found.
       */
      if (n_values >= 4 &&
          monitor_has_twin (monitor, monitors) &&
          g_strcmp0 (gf_monitor_get_connector (monitor), edid[3]) != 0)
        continue;

      if (out_monitor)
        *out_monitor = monitor;

      if (out_logical_monitor)
        *out_logical_monitor = logical_monitor;

      break;
    }

  g_strfreev (edid);
}

static gboolean
device_is_absolute (DeviceMappingInfo *info)
{
  if (gdk_device_get_source (info->device) == GDK_SOURCE_TOUCHSCREEN)
    return TRUE;

  return g_settings_get_enum (info->gsettings, "mapping") ==
         G_DESKTOP_TABLET_MAPPING_ABSOLUTE;
}

static void
update_device_display (GfInputSettings   *settings,
                       DeviceMappingInfo *info)
{
  GdkInputSource source;
  GfMonitor *monitor;
  GfLogicalMonitor *logical_monitor;
  gfloat matrix[6] = { 1, 0, 0, 0, 1, 0 };
  gfloat full_matrix[9];

  source = gdk_device_get_source (info->device);

  if (source != GDK_SOURCE_PEN &&
      source != GDK_SOURCE_ERASER &&
      source != GDK_SOURCE_CURSOR &&
      source != GDK_SOURCE_TOUCHSCREEN)
    return;

  monitor = NULL;
  logical_monitor = NULL;

  /* If mapping is relative, the device can move on all displays */
  if (device_is_absolute (info))
    find_monitor (settings, info->gsettings, info->device,
                  &monitor, &logical_monitor);

  if (monitor)
    {
      gf_monitor_manager_get_monitor_matrix (settings->monitor_manager,
                                             monitor, logical_monitor, matrix);
    }
  else if (!info->matrix_set)
    {
      return;
    }

  full_matrix[0] = matrix[0];
  full_matrix[1] = matrix[1];
  full_matrix[2] = matrix[2];
  full_matrix[3] = matrix[3];
  full_matrix[4] = matrix[4];
  full_matrix[5] = matrix[5];
  full_matrix[6] = 0;
  full_matrix[7] = 0;
  full_matrix[8] = 1;

  change_property (settings, info->device, "Coordinate Transformation Matrix",
                   XInternAtom (settings->xdisplay, "FLOAT", False),
                   32, &full_matrix, 9);

  info->matrix_set = monitor != NULL;
}

static void
set_tablet_mapping (GfInputSettings       *settings,
                    GdkDevice             *device,
                    GDesktopTabletMapping  mapping)
{
  GdkDisplay *display;
  XDevice *xdevice;

  display = gdk_display_get_default ();
  gdk_x11_display_error_trap_push (display);

  xdevice = XOpenDevice (settings->xdisplay, gdk_x11_device_get_id (device));

  if (xdevice)
    {
      XSetDeviceMode (settings->xdisplay, xdevice,
                      mapping == G_DESKTOP_TABLET_MAPPING_ABSOLUTE ?
                      Absolute : Relative);

      XCloseDevice (settings->xdisplay, xdevice);
    }

  gdk_x11_display_error_trap_pop_ignored (display);
}

static void
update_tablet_mapping (GfInputSettings   *settings,
                       DeviceMappingInfo *info)
{
  GDesktopTabletMapping mapping;

  if (!device_is_tablet_tool (info->device))
    return;

  mapping = g_settings_get_enum (info->gsettings, "mapping");
  set_tablet_mapping (settings, info->device, mapping);
}

static gboolean
get_device_area (GfInputSettings *settings,
                 GdkDevice       *device,
                 gint            *x,
                 gint            *y,
                 gint            *width,
                 gint            *height)
{
  GdkDisplay *display;
  XIDeviceInfo *device_info;
  gint n_devices;
  Atom abs_x;
  Atom abs_y;
  gint i;

  *x = *y = *width = *height = 0;

  display = gdk_display_get_default ();
  gdk_x11_display_error_trap_push (display);

  device_info = XIQueryDevice (settings->xdisplay,
                               gdk_x11_device_get_id (device),
                               &n_devices);

  gdk_x11_display_error_trap_pop_ignored (display);

  if (n_devices <= 0 || !device_info)
    return FALSE;

  abs_x = XInternAtom (settings->xdisplay, "Abs X", True);
  abs_y = XInternAtom (settings->xdisplay, "Abs Y", True);

  for (i = 0; i < device_info->num_classes; i++)
    {
      XIValuatorClassInfo *valuator;

      valuator = (XIValuatorClassInfo *) device_info->classes[i];

      if (valuator->type != XIValuatorClass)
        continue;

      if (valuator->label == abs_x)
        {
          *x = (gint) valuator->min;
          *width = (gint) (valuator->max - valuator->min);
        }
      else if (valuator->label == abs_y)
        {
          *y = (gint) valuator->min;
          *height = (gint) (valuator->max - valuator->min);
        }
    }

  XIFreeDeviceInfo (device_info);

  return *width > 0 && *height > 0;
}

static gdouble
get_output_aspect_ratio (GfInputSettings   *settings,
                         DeviceMappingInfo *info)
{
  GfMonitorManager *monitor_manager;
  GfLogicalMonitor *logical_monitor;
  gint width;
  gint height;

  monitor_manager = settings->monitor_manager;

  if (!monitor_manager)
    return 0;

  logical_monitor = NULL;

  if (device_is_absolute (info))
    find_monitor (settings, info->gsettings, info->device,
                  NULL, &logical_monitor);

  if (logical_monitor)
    {
      GfRectangle layout;

      layout = gf_logical_monitor_get_layout (logical_monitor);
      width = layout.width;
      height = layout.height;
    }
  else
    {
      width = monitor_manager->screen_width;
      height = monitor_manager->screen_height;
    }

  if (width <= 0 || height <= 0)
    return 0;

  return (gdouble) width / height;
}

static void
set_wacom_tablet_area (GfInputSettings *settings,
                       GdkDevice       *device,
                       const gdouble    padding[4],
                       gdouble          aspect_ratio)
{
  gint x, y, width, height;
  gdouble area_x, area_y, area_width, area_height;
  gint32 area[4];

  if (!get_device_area (settings, device, &x, &y, &width, &height))
    return;

  area_x = x + width * padding[0];
  area_y = y + height * padding[2];
  area_width = width * (1 - padding[0] - padding[1]);
  area_height = height * (1 - padding[2] - padding[3]);

  if (aspect_ratio > 0)
    {
      gdouble device_aspect;

      device_aspect = area_width / area_height;

      if (device_aspect > aspect_ratio)
        area_width = area_height * aspect_ratio;
      else if (device_aspect < aspect_ratio)
        area_height = area_width / aspect_ratio;
    }

  area[0] = (gint32) area_x;
  area[1] = (gint32) area_y;
  area[2] = (gint32) (area_x + area_width);
  area[3] = (gint32) (area_y + area_height);

  change_property (settings, device, "Wacom Tablet Area",
                   XA_INTEGER, 32, &area, 4);
}

static gchar *
get_device_node (GfInputSettings *settings,
                 GdkDevice       *device)
{
  gchar *data;
  gulong nitems;
  gchar *node;

  data = get_property_items (settings, device, "Device Node",
                             XA_STRING, 8, &nitems);

  if (!data)
    return NULL;

  node = g_strndup (data, nitems);
  XFree (data);

  return node;
}

static gboolean
device_has_property (GfInputSettings *settings,
                     GdkDevice       *device,
                     const gchar     *property,
                     Atom             type,
                     gint             format)
{
  void *data;

  data = get_property (settings, device, property, type, format, 1);

  if (!data)
    return FALSE;

  XFree (data);

  return TRUE;
}

static GdkDevice *
find_calibration_device (GfInputSettings *settings,
                         GdkDevice       *device)
{
  Atom float_atom;
  gchar *node;
  GList *devices;
  GList *l;
  GdkDevice *calibration_device;

  float_atom = XInternAtom (settings->xdisplay, "FLOAT", False);

  if (device_has_property (settings, device, "libinput Calibration Matrix",
                           float_atom, 32))
    return device;

  /* xf86-input-libinput only has the calibration matrix on the device of
   * the tablet, not on the devices it adds for each tool. They share the
   * device node.
   */
  if (!device_has_property (settings, device, "libinput Tablet Tool Serial",
                            XA_CARDINAL, 32))
    return NULL;

  node = get_device_node (settings, device);

  if (!node)
    return NULL;

  devices = gdk_seat_get_slaves (settings->seat, GDK_SEAT_CAPABILITY_ALL);
  calibration_device = NULL;

  for (l = devices; l; l = l->next)
    {
      gchar *other_node;

      if (l->data == device)
        continue;

      other_node = get_device_node (settings, l->data);

      if (g_strcmp0 (node, other_node) == 0 &&
          device_has_property (settings, l->data,
                               "libinput Calibration Matrix",
                               float_atom, 32))
        calibration_device = l->data;

      g_free (other_node);

      if (calibration_device)
        break;
    }

  g_list_free (devices);
  g_free (node);

  return calibration_device;
}

static void
set_libinput_tablet_area (GfInputSettings *settings,
                          GdkDevice       *device,
                          const gdouble    padding[4],
                          gdouble          aspect_ratio)
{
  Atom float_atom;
  GdkDevice *calibration_device;
  gfloat *defaults;
  guint32 ratio[2] = { 0, 0 };

  float_atom = XInternAtom (settings->xdisplay, "FLOAT", False);

  /* Screen tablets have a calibration matrix, use it for the area. */
  calibration_device = find_calibration_device (settings, device);
  defaults = NULL;

  if (calibration_device)
    defaults = get_property (settings, calibration_device,
                             "libinput Calibration Matrix Default",
                             float_atom, 32, 9);

  if (defaults)
    {
      gdouble scale_x;
      gdouble scale_y;
      gfloat area[9] = { 0 };
      gfloat matrix[9];
      gint i, j, k;

      scale_x = 1 / (1 - padding[0] - padding[1]);
      scale_y = 1 / (1 - padding[2] - padding[3]);

      area[0] = (gfloat) scale_x;
      area[2] = (gfloat) (-padding[0] * scale_x);
      area[4] = (gfloat) scale_y;
      area[5] = (gfloat) (-padding[2] * scale_y);
      area[8] = 1;

      for (i = 0; i < 3; i++)
        {
          for (j = 0; j < 3; j++)
            {
              matrix[i * 3 + j] = 0;

              for (k = 0; k < 3; k++)
                matrix[i * 3 + j] += area[i * 3 + k] * defaults[k * 3 + j];
            }
        }

      change_property (settings, calibration_device,
                       "libinput Calibration Matrix",
                       float_atom, 32, &matrix, 9);

      XFree (defaults);
    }

  /* External tablets have an area ratio instead */
  if (aspect_ratio > 0)
    {
      ratio[0] = (guint32) (aspect_ratio * 1000);
      ratio[1] = 1000;
    }

  change_property (settings, device, "libinput Tablet Tool Area Ratio",
                   XA_CARDINAL, 32, &ratio, 2);
}

static void
update_tablet_area (GfInputSettings   *settings,
                    DeviceMappingInfo *info)
{
  GVariant *variant;
  const gdouble *area;
  gsize n_elems;
  gdouble padding[4] = { 0 };
  gdouble aspect_ratio;

  if (!device_is_tablet_tool (info->device))
    return;

  variant = g_settings_get_value (info->gsettings, "area");
  area = g_variant_get_fixed_array (variant, &n_elems, sizeof (gdouble));

  if (n_elems == 4 &&
      area[0] >= 0 && area[1] >= 0 && area[2] >= 0 && area[3] >= 0 &&
      area[0] + area[1] < 1 && area[2] + area[3] < 1)
    memcpy (padding, area, sizeof (padding));

  g_variant_unref (variant);

  aspect_ratio = 0;
  if (g_settings_get_boolean (info->gsettings, "keep-aspect"))
    aspect_ratio = get_output_aspect_ratio (settings, info);

  set_wacom_tablet_area (settings, info->device, padding, aspect_ratio);
  set_libinput_tablet_area (settings, info->device, padding, aspect_ratio);
}

static void
update_tablet_left_handed (GfInputSettings   *settings,
                           DeviceMappingInfo *info)
{
  gboolean enabled;
  guchar rotation;

  if (!device_is_tablet_tool (info->device) &&
      gdk_device_get_source (info->device) != GDK_SOURCE_TABLET_PAD)
    return;

  enabled = g_settings_get_boolean (info->gsettings, "left-handed");
  rotation = enabled ? WACOM_ROTATE_HALF : WACOM_ROTATE_NONE;

  change_property (settings, info->device, "Wacom Rotation",
                   XA_INTEGER, 8, &rotation, 1);

  set_left_handed (settings, info->device, enabled);
}

static gboolean
keybinding_to_wacom_action (GfInputSettings *settings,
                            const gchar     *keybinding,
                            guint32         *action,
                            gulong          *n_action)
{
  static const struct
  {
    GdkModifierType mask;
    KeySym          keysym;
  } modifiers[] = {
    { GDK_SHIFT_MASK, XK_Shift_L },
    { GDK_CONTROL_MASK, XK_Control_L },
    { GDK_MOD1_MASK, XK_Alt_L },
    { GDK_SUPER_MASK, XK_Super_L }
  };

  guint keyval;
  GdkModifierType mods;
  KeyCode keycode;
  KeyCode modifier_keycodes[G_N_ELEMENTS (modifiers)];
  guint n_modifiers;
  guint i;
  gulong n;

  if (!keybinding || !*keybinding)
    return FALSE;

  gtk_accelerator_parse (keybinding, &keyval, &mods);
  if (keyval == 0)
    return FALSE;

  keycode = XKeysymToKeycode (settings->xdisplay, keyval);
  if (keycode == 0)
    return FALSE;

  n_modifiers = 0;
  for (i = 0; i < G_N_ELEMENTS (modifiers); i++)
    {
      KeyCode modifier_keycode;

      if ((mods & modifiers[i].mask) == 0)
        continue;

      modifier_keycode = XKeysymToKeycode (settings->xdisplay,
                                           modifiers[i].keysym);

      if (modifier_keycode != 0)
        modifier_keycodes[n_modifiers++] = modifier_keycode;
    }

  n = 0;

  for (i = 0; i < n_modifiers; i++)
    action[n++] = WACOM_AC_KEY | WACOM_AC_KEYBTNPRESS | modifier_keycodes[i];

  action[n++] = WACOM_AC_KEY | WACOM_AC_KEYBTNPRESS | keycode;
  action[n++] = WACOM_AC_KEY | keycode;

  for (i = n_modifiers; i > 0; i--)
    action[n++] = WACOM_AC_KEY | modifier_keycodes[i - 1];

  *n_action = n;

  return TRUE;
}

/* Makes the xf86-input-wacom driver send a key combination when a
 * button is pressed. If keybinding is NULL, the button gets its default
 * action back, but only if we changed it before.
 */
static void
set_wacom_button_action (GfInputSettings   *settings,
                         DeviceMappingInfo *info,
                         guint              button,
                         const gchar       *keybinding)
{
  guint32 *actions;
  gulong n_actions;
  guint32 action[WACOM_MAX_KEY_ACTIONS];
  gulong n_action;
  guint64 mask;
  GdkDisplay *display;
  Atom actions_atom;

  if (button == 0 || button > 64)
    return;

  mask = G_GUINT64_CONSTANT (1) << (button - 1);

  if (!keybinding_to_wacom_action (settings, keybinding, action, &n_action))
    {
      n_action = 0;

      if ((info->button_actions_set & mask) == 0)
        return;
    }

  actions = get_property_items (settings, info->device, "Wacom Button Actions",
                                XA_ATOM, 32, &n_actions);

  if (!actions)
    return;

  if (button > n_actions || actions[button - 1] == None)
    {
      XFree (actions);
      return;
    }

  display = gdk_display_get_default ();
  gdk_x11_display_error_trap_push (display);

  /* XI properties are packed, the atoms are 32 bit. Setting an action
   * to None resets it to the default.
   */
  if (n_action > 0)
    {
      XIChangeProperty (settings->xdisplay,
                        gdk_x11_device_get_id (info->device),
                        (Atom) actions[button - 1], XA_INTEGER, 32,
                        XIPropModeReplace, (guchar *) action, n_action);

      info->button_actions_set |= mask;
    }
  else
    {
      actions[button - 1] = None;
      info->button_actions_set &= ~mask;
    }

  actions_atom = XInternAtom (settings->xdisplay, "Wacom Button Actions", True);
  XIChangeProperty (settings->xdisplay, gdk_x11_device_get_id (info->device),
                    actions_atom, XA_ATOM, 32, XIPropModeReplace,
                    (guchar *) actions, n_actions);

  gdk_x11_display_error_trap_pop_ignored (display);

  XFree (actions);
}

static guint
action_to_button (GDesktopStylusButtonAction action,
                  guint                      button)
{
  /* Other actions (keybinding, switch-monitor) keep the button as is */
  if (action == G_DESKTOP_STYLUS_BUTTON_ACTION_MIDDLE)
    return 2;
  else if (action == G_DESKTOP_STYLUS_BUTTON_ACTION_RIGHT)
    return 3;
  else if (action == G_DESKTOP_STYLUS_BUTTON_ACTION_BACK)
    return 8;
  else if (action == G_DESKTOP_STYLUS_BUTTON_ACTION_FORWARD)
    return 9;

  return button;
}

static void
set_stylus_button_map (GfInputSettings            *settings,
                       GdkDevice                  *device,
                       GDesktopStylusButtonAction  primary,
                       GDesktopStylusButtonAction  secondary,
                       GDesktopStylusButtonAction  tertiary)
{
  GdkDisplay *display;
  XDevice *xdevice;

  display = gdk_display_get_default ();
  gdk_x11_display_error_trap_push (display);

  xdevice = XOpenDevice (settings->xdisplay, gdk_x11_device_get_id (device));

  if (xdevice)
    {
      guchar map[256];
      gint n_buttons;

      n_buttons = XGetDeviceButtonMapping (settings->xdisplay, xdevice,
                                           map, sizeof (map));

      /* Button 2 is BTN_STYLUS, 3 is BTN_STYLUS2 and 8 is BTN_STYLUS3 */
      if (n_buttons >= 3)
        {
          map[1] = action_to_button (primary, 2);
          map[2] = action_to_button (secondary, 3);

          if (n_buttons >= 8)
            map[7] = action_to_button (tertiary, 8);

          XSetDeviceButtonMapping (settings->xdisplay, xdevice, map, n_buttons);
        }

      XCloseDevice (settings->xdisplay, xdevice);
    }

  gdk_x11_display_error_trap_pop_ignored (display);
}

static void
update_stylus_buttons (GfInputSettings   *settings,
                       DeviceMappingInfo *info)
{
  static const struct
  {
    const gchar *prefix;
    guint        button;
  } buttons[] = {
    { "button", 2 },
    { "secondary-button", 3 },
    { "tertiary-button", 8 }
  };

  GDesktopStylusButtonAction primary;
  GDesktopStylusButtonAction secondary;
  GDesktopStylusButtonAction tertiary;
  guint i;

  primary = g_settings_get_enum (info->tool_settings, "button-action");
  secondary = g_settings_get_enum (info->tool_settings, "secondary-button-action");
  tertiary = g_settings_get_enum (info->tool_settings, "tertiary-button-action");

  set_stylus_button_map (settings, info->device, primary, secondary, tertiary);

  for (i = 0; i < G_N_ELEMENTS (buttons); i++)
    {
      gchar *key;
      gchar *action;
      gchar *keybinding;

      key = g_strdup_printf ("%s-action", buttons[i].prefix);
      action = g_settings_get_string (info->tool_settings, key);
      g_free (key);

      keybinding = NULL;
      key = g_strdup_printf ("%s-keybinding", buttons[i].prefix);

      if (g_strcmp0 (action, "keybinding") == 0 &&
          settings_has_key (info->tool_settings, key))
        keybinding = g_settings_get_string (info->tool_settings, key);

      set_wacom_button_action (settings, info, buttons[i].button, keybinding);

      g_free (keybinding);
      g_free (action);
      g_free (key);
    }
}

static void
set_stylus_pressure (GfInputSettings *settings,
                     GdkDevice       *device,
                     const gint32     curve[4],
                     const gdouble    range[2])
{
  gint32 wacom_curve[4] = { curve[0], curve[1], curve[2], curve[3] };
  gint32 threshold;
  Atom float_atom;
  gfloat libinput_curve[8];
  gfloat libinput_range[2];

  change_property (settings, device, "Wacom Pressurecurve",
                   XA_INTEGER, 32, &wacom_curve, 4);

  /* The wacom driver doesn't have a full equivalent to the pressure range.
   * Threshold only applies to the tip down event but that's better than
   * nothing. -1 restores the driver default.
   */
  threshold = range[0] > 0 ? (gint32) MAX (2048 * range[0], 1.0) : -1;
  change_property (settings, device, "Wacom Pressure Threshold",
                   XA_INTEGER, 32, &threshold, 1);

  float_atom = XInternAtom (settings->xdisplay, "FLOAT", False);

  libinput_curve[0] = 0;
  libinput_curve[1] = 0;
  libinput_curve[2] = curve[0] / 100.0;
  libinput_curve[3] = curve[1] / 100.0;
  libinput_curve[4] = curve[2] / 100.0;
  libinput_curve[5] = curve[3] / 100.0;
  libinput_curve[6] = 1;
  libinput_curve[7] = 1;

  change_property (settings, device, "libinput Tablet Tool Pressurecurve",
                   float_atom, 32, &libinput_curve, 8);

  libinput_range[0] = range[0];
  libinput_range[1] = range[1];

  change_property (settings, device, "libinput Tablet Tool Pressure Range",
                   float_atom, 32, &libinput_range, 2);
}

static void
update_stylus_pressure (GfInputSettings   *settings,
                        DeviceMappingInfo *info)
{
  const gchar *curve_key;
  const gchar *range_key;
  GVariant *variant;
  const gint32 *curve;
  gint32 curve_values[4];
  gsize n_elems;
  gdouble range[2] = { 0, 1 };

  curve_key = "pressure-curve";
  range_key = "pressure-range";

  if (gdk_device_get_source (info->device) == GDK_SOURCE_ERASER &&
      settings_has_key (info->tool_settings, "eraser-pressure-curve"))
    {
      curve_key = "eraser-pressure-curve";
      range_key = "eraser-pressure-range";
    }

  variant = g_settings_get_value (info->tool_settings, curve_key);
  curve = g_variant_get_fixed_array (variant, &n_elems, sizeof (gint32));

  if (n_elems != 4)
    {
      g_variant_unref (variant);
      return;
    }

  memcpy (curve_values, curve, sizeof (curve_values));
  g_variant_unref (variant);

  if (settings_has_key (info->tool_settings, range_key))
    {
      const gint32 *percent;

      variant = g_settings_get_value (info->tool_settings, range_key);
      percent = g_variant_get_fixed_array (variant, &n_elems, sizeof (gint32));

      if (n_elems == 2)
        {
          range[0] = CLAMP (percent[0] / 100.0, 0.0, 1.0);
          range[1] = CLAMP (percent[1] / 100.0, 0.0, 1.0);
        }

      g_variant_unref (variant);

      if (range[0] >= range[1])
        return;
    }

  set_stylus_pressure (settings, info->device, curve_values, range);
}

static void
apply_stylus_settings (GfInputSettings   *settings,
                       DeviceMappingInfo *info)
{
  update_stylus_pressure (settings, info);
  update_stylus_buttons (settings, info);
}

static void
tool_settings_changed_cb (GSettings         *gsettings,
                          const gchar       *key,
                          DeviceMappingInfo *info)
{
  apply_stylus_settings (info->settings, info);
}

static guint64
get_tool_serial (GfInputSettings *settings,
                 GdkDevice       *device)
{
  guint32 *data;
  guint64 serial;

  /* xf86-input-libinput creates a device for each tool */
  data = get_property (settings, device, "libinput Tablet Tool Serial",
                       XA_CARDINAL, 32, 1);

  if (data)
    {
      serial = data[0];
      XFree (data);

      return serial;
    }

  /* xf86-input-wacom: the tool in proximity, or the last one that was */
  data = get_property (settings, device, "Wacom Serial IDs",
                       XA_INTEGER, 32, 5);

  if (data)
    {
      serial = data[3] != 0 ? data[3] : data[1];
      XFree (data);

      return serial;
    }

  return 0;
}

static GSettings *
lookup_tool_settings (GdkDevice *device,
                      guint64    serial)
{
  gchar *path;
  GSettings *gsettings;

  /* The Wacom driver uses serial 1 for serial-less devices but 1 is not a
   * real serial, so let's custom-case this
   */
  if (serial == 0 || serial == 1)
    {
      path = g_strdup_printf ("/org/gnome/desktop/peripherals/stylus/default-%s:%s/",
                              gdk_device_get_vendor_id (device),
                              gdk_device_get_product_id (device));
    }
  else
    {
      path = g_strdup_printf ("/org/gnome/desktop/peripherals/stylus/%" G_GINT64_MODIFIER "x/",
                              serial);
    }

  gsettings = g_settings_new_with_path ("org.gnome.desktop.peripherals.tablet.stylus",
                                        path);
  g_free (path);

  return gsettings;
}

static void
update_device_tool (GfInputSettings   *settings,
                    DeviceMappingInfo *info,
                    guint64            serial)
{
  if (!device_is_stylus (info->device))
    return;

  if (!info->tool_settings || info->tool_serial != serial)
    {
      if (info->tool_settings)
        {
          g_clear_signal_handler (&info->tool_settings_changed_id,
                                  info->tool_settings);
          g_clear_object (&info->tool_settings);
        }

      info->tool_serial = serial;
      info->tool_settings = lookup_tool_settings (info->device, serial);
      info->tool_settings_changed_id =
        g_signal_connect (info->tool_settings, "changed",
                          G_CALLBACK (tool_settings_changed_cb), info);
    }

  apply_stylus_settings (settings, info);
}

static void
tool_changed_cb (GdkDevice         *device,
                 GdkDeviceTool     *tool,
                 DeviceMappingInfo *info)
{
  /* Keep the settings of the last tool when it leaves proximity */
  if (!tool)
    return;

  update_device_tool (info->settings, info, gdk_device_tool_get_serial (tool));
}

static void
update_pad_button (GfInputSettings *settings,
                   PadButtonInfo   *button_info)
{
  gchar *action;
  gchar *keybinding;
  guint button;

  action = g_settings_get_string (button_info->gsettings, "action");
  keybinding = NULL;

  /* Other actions need the compositor, which X11 doesn't have */
  if (g_strcmp0 (action, "keybinding") == 0)
    keybinding = g_settings_get_string (button_info->gsettings, "keybinding");

  /* X buttons 4 to 7 are reserved for scrolling */
  button = button_info->button < 3 ?
           button_info->button + 1 :
           button_info->button + 5;

  set_wacom_button_action (settings, button_info->info, button, keybinding);

  g_free (keybinding);
  g_free (action);
}

static void
pad_button_changed_cb (GSettings     *gsettings,
                       const gchar   *key,
                       PadButtonInfo *button_info)
{
  update_pad_button (button_info->info->settings, button_info);
}

static void
pad_button_info_free (gpointer data)
{
  PadButtonInfo *button_info;

  button_info = data;

  g_clear_signal_handler (&button_info->changed_id, button_info->gsettings);
  g_object_unref (button_info->gsettings);
  g_free (button_info);
}

static void
add_pad_buttons (GfInputSettings   *settings,
                 DeviceMappingInfo *info)
{
  guint32 *actions;
  gulong n_actions;
  guint n_buttons;
  guint i;

  if (gdk_device_get_source (info->device) != GDK_SOURCE_TABLET_PAD)
    return;

  /* Only xf86-input-wacom can map pad buttons to key combinations */
  actions = get_property_items (settings, info->device, "Wacom Button Actions",
                                XA_ATOM, 32, &n_actions);

  if (!actions)
    return;

  XFree (actions);

  n_buttons = n_actions > 7 ? n_actions - 4 : MIN (n_actions, 3);
  n_buttons = MIN (n_buttons, 26);

  info->pad_buttons = g_ptr_array_new_with_free_func (pad_button_info_free);

  for (i = 0; i < n_buttons; i++)
    {
      PadButtonInfo *button_info;
      gchar *path;

      path = g_strdup_printf ("/org/gnome/desktop/peripherals/tablets/%s:%s/button%c/",
                              gdk_device_get_vendor_id (info->device),
                              gdk_device_get_product_id (info->device),
                              'A' + i);

      button_info = g_new0 (PadButtonInfo, 1);
      button_info->info = info;
      button_info->button = i;
      button_info->gsettings =
        g_settings_new_with_path ("org.gnome.desktop.peripherals.tablet.pad-button",
                                  path);

      button_info->changed_id =
        g_signal_connect (button_info->gsettings, "changed",
                          G_CALLBACK (pad_button_changed_cb), button_info);

      g_ptr_array_add (info->pad_buttons, button_info);
      g_free (path);

      update_pad_button (settings, button_info);
    }
}

static void
monitors_changed_cb (GfMonitorManager *monitor_manager,
                     GfInputSettings  *settings)
{
  GHashTableIter iter;
  gpointer value;

  g_hash_table_iter_init (&iter, settings->mappable_devices);

  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      DeviceMappingInfo *info;

      info = value;

      update_device_display (settings, info);
      update_tablet_area (settings, info);
    }
}

static GSettings *
lookup_device_settings (GdkDevice *device)
{
  GdkInputSource source;
  const gchar *group;
  const gchar *schema;
  const gchar *vendor;
  const gchar *product;
  gchar *path;
  GSettings *gsettings;

  source = gdk_device_get_source (device);

  if (source == GDK_SOURCE_TOUCHSCREEN)
    {
      group = "touchscreens";
      schema = "org.gnome.desktop.peripherals.touchscreen";
    }
  else if (device_is_tablet_tool (device) ||
           source == GDK_SOURCE_TABLET_PAD)
    {
      group = "tablets";
      schema = "org.gnome.desktop.peripherals.tablet";
    }
  else
    {
      return NULL;
    }

  vendor = gdk_device_get_vendor_id (device);
  product = gdk_device_get_product_id (device);

  if (!vendor || !product)
    return NULL;

  path = g_strdup_printf ("/org/gnome/desktop/peripherals/%s/%s:%s/",
                          group, vendor, product);

  gsettings = g_settings_new_with_path (schema, path);
  g_free (path);

  return gsettings;
}

static void
mapped_device_changed_cb (GSettings         *gsettings,
                          const gchar       *key,
                          DeviceMappingInfo *info)
{
  GfInputSettings *settings;

  settings = info->settings;

  if (strcmp (key, "output") == 0)
    {
      update_device_display (settings, info);
      update_tablet_area (settings, info);
    }
  else if (strcmp (key, "mapping") == 0)
    {
      update_tablet_mapping (settings, info);
      update_device_display (settings, info);
      update_tablet_area (settings, info);
    }
  else if (strcmp (key, "area") == 0 ||
           strcmp (key, "keep-aspect") == 0)
    {
      update_tablet_area (settings, info);
    }
  else if (strcmp (key, "left-handed") == 0)
    {
      update_tablet_left_handed (settings, info);
    }
}

static void
device_mapping_info_free (gpointer data)
{
  DeviceMappingInfo *info;

  info = data;

  g_clear_signal_handler (&info->changed_id, info->gsettings);
  g_clear_signal_handler (&info->tool_changed_id, info->device);

  if (info->tool_settings)
    {
      g_clear_signal_handler (&info->tool_settings_changed_id,
                              info->tool_settings);
      g_clear_object (&info->tool_settings);
    }

  g_clear_pointer (&info->pad_buttons, g_ptr_array_unref);
  g_object_unref (info->gsettings);
  g_free (info);
}

static void
check_add_mappable_device (GfInputSettings *settings,
                           GdkDevice       *device)
{
  GSettings *gsettings;
  DeviceMappingInfo *info;

  gsettings = lookup_device_settings (device);

  if (!gsettings)
    return;

  info = g_new0 (DeviceMappingInfo, 1);

  info->settings = settings;
  info->device = device;
  info->gsettings = gsettings;

  info->changed_id = g_signal_connect (gsettings, "changed",
                                       G_CALLBACK (mapped_device_changed_cb),
                                       info);

  g_hash_table_insert (settings->mappable_devices, device, info);

  update_tablet_mapping (settings, info);
  update_tablet_left_handed (settings, info);
  update_tablet_area (settings, info);
  update_device_display (settings, info);

  if (device_is_stylus (device))
    {
      /* GDK tracks the tool in proximity for xf86-input-wacom devices */
      info->tool_changed_id = g_signal_connect (device, "tool-changed",
                                                G_CALLBACK (tool_changed_cb),
                                                info);

      update_device_tool (settings, info, get_tool_serial (settings, device));
    }

  add_pad_buttons (settings, info);
}

static void
apply_device_settings (GfInputSettings *settings,
                       GdkDevice       *device)
{
  update_mouse_left_handed (settings, device);
  update_mouse_speed (settings, device);
  update_mouse_natural_scroll (settings, device);
  update_mouse_accel_profile (settings, device);

  update_touchpad_left_handed (settings, device);
  update_touchpad_speed (settings, device);
  update_touchpad_natural_scroll (settings, device);
  update_touchpad_tap_enabled (settings, device);
  update_touchpad_disable_while_typing (settings, device);
  update_touchpad_send_events (settings, device);
  update_touchpad_two_finger_scroll (settings, device);
  update_touchpad_edge_scroll (settings, device);
  update_touchpad_click_method (settings, device);

  update_trackball_scroll_button (settings, device);
  update_trackball_accel_profile (settings, device);
}

static void
device_added_cb (GdkSeat         *seat,
                 GdkDevice       *device,
                 GfInputSettings *settings)
{
  if (gdk_device_get_device_type (device) == GDK_DEVICE_TYPE_MASTER)
    return;

  apply_device_settings (settings, device);
  check_add_mappable_device (settings, device);
}

static void
device_removed_cb (GdkSeat         *seat,
                   GdkDevice       *device,
                   GfInputSettings *settings)
{
  g_hash_table_remove (settings->mappable_devices, device);
}

static void
check_mappable_devices (GfInputSettings *settings)
{
  const GList *devices;
  const GList *l;

  devices = gdk_seat_get_slaves (settings->seat, GDK_SEAT_CAPABILITY_ALL);

  for (l = devices; l; l = l->next)
    {
      GdkDevice *device;

      device = GDK_DEVICE (l->data);

      if (gdk_device_get_device_type (device) == GDK_DEVICE_TYPE_MASTER)
        continue;

      check_add_mappable_device (settings, device);
    }
}

static gboolean
check_xkb_extension (GfInputSettings *self)
{
  int xkb_opcode;
  int xkb_major;
  int xkb_minor;

  xkb_major = XkbMajorVersion;
  xkb_minor = XkbMinorVersion;

  if (!XkbQueryExtension (self->xdisplay,
                          &xkb_opcode,
                          &self->xkb_event_base,
                          &self->xkb_error_base,
                          &xkb_major,
                          &xkb_minor))
    {
      self->xkb_event_base = -1;
      self->xkb_error_base = -1;

      g_warning ("X server doesn't have the XKB extension, version %d.%d or "
                 "newer", XkbMajorVersion, XkbMinorVersion);

      return FALSE;
    }

  return TRUE;
}

static void
gf_input_settings_constructed (GObject *object)
{
  GfInputSettings *settings;

  settings = GF_INPUT_SETTINGS (object);

  G_OBJECT_CLASS (gf_input_settings_parent_class)->constructed (object);

  apply_device_settings (settings, NULL);
  update_keyboard_repeat (settings);
  maybe_restore_numlock_state (settings);
  check_mappable_devices (settings);
}

static void
gf_input_settings_dispose (GObject *object)
{
  GfInputSettings *settings;

  settings = GF_INPUT_SETTINGS (object);

  if (settings->monitors_changed_id != 0 && settings->monitor_manager)
    {
      g_signal_handler_disconnect (settings->monitor_manager, settings->monitors_changed_id);
      settings->monitors_changed_id = 0;
    }

  g_clear_object (&settings->mouse);
  g_clear_object (&settings->touchpad);
  g_clear_object (&settings->trackball);
  g_clear_object (&settings->keyboard);

  g_clear_pointer (&settings->mappable_devices, g_hash_table_destroy);

  G_OBJECT_CLASS (gf_input_settings_parent_class)->dispose (object);
}

static void
gf_input_settings_finalize (GObject *object)
{
  GfInputSettings *self;

  self = GF_INPUT_SETTINGS (object);

  gdk_window_remove_filter (NULL, xkb_event_filter_cb, self);

  G_OBJECT_CLASS (gf_input_settings_parent_class)->finalize (object);
}

static void
gf_input_settings_class_init (GfInputSettingsClass *settings_class)
{
  GObjectClass *object_class;

  object_class = G_OBJECT_CLASS (settings_class);

  object_class->constructed = gf_input_settings_constructed;
  object_class->dispose = gf_input_settings_dispose;
  object_class->finalize = gf_input_settings_finalize;
}

static void
gf_input_settings_init (GfInputSettings *settings)
{
  GdkDisplay *display;

  display = gdk_display_get_default ();

  settings->xdisplay = gdk_x11_display_get_xdisplay (display);

  if (check_xkb_extension (settings))
    {
      XkbSelectEventDetails (settings->xdisplay,
                             XkbUseCoreKbd,
                             XkbStateNotify,
                             XkbModifierLockMask,
                             XkbModifierLockMask);
    }

  settings->seat = gdk_display_get_default_seat (display);
  g_signal_connect (settings->seat, "device-added",
                    G_CALLBACK (device_added_cb), settings);
  g_signal_connect (settings->seat, "device-removed",
                    G_CALLBACK (device_removed_cb), settings);

  settings->mouse = g_settings_new ("org.gnome.desktop.peripherals.mouse");
  g_signal_connect (settings->mouse, "changed",
                    G_CALLBACK (settings_changed_cb), settings);

  settings->touchpad = g_settings_new ("org.gnome.desktop.peripherals.touchpad");
  g_signal_connect (settings->touchpad, "changed",
                    G_CALLBACK (settings_changed_cb), settings);

  settings->trackball = g_settings_new ("org.gnome.desktop.peripherals.trackball");
  g_signal_connect (settings->trackball, "changed",
                    G_CALLBACK (settings_changed_cb), settings);

  settings->keyboard = g_settings_new ("org.gnome.desktop.peripherals.keyboard");
  g_signal_connect (settings->keyboard, "changed",
                    G_CALLBACK (settings_changed_cb), settings);

  settings->mappable_devices = g_hash_table_new_full (NULL, NULL, NULL,
                                                      device_mapping_info_free);

  gdk_window_add_filter (NULL, xkb_event_filter_cb, settings);
}

GfInputSettings *
gf_input_settings_new (void)
{
  return g_object_new (GF_TYPE_INPUT_SETTINGS, NULL);
}

void
gf_input_settings_set_monitor_manager (GfInputSettings  *settings,
                                       GfMonitorManager *monitor_manager)
{
  if (settings->monitors_changed_id != 0 && settings->monitor_manager)
    {
      g_signal_handler_disconnect (settings->monitor_manager, settings->monitors_changed_id);
      settings->monitors_changed_id = 0;
    }

  settings->monitor_manager = monitor_manager;

  settings->monitors_changed_id =
    g_signal_connect (settings->monitor_manager, "monitors-changed",
                      G_CALLBACK (monitors_changed_cb), settings);

  monitors_changed_cb (monitor_manager, settings);
}

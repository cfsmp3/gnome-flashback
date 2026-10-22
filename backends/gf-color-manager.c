/*
 * Copyright (C) 2021 Jeremy Cline
 * Copyright (C) 2021 Red Hat Inc.
 * Copyright (C) 2026 Regolith Linux contributors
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
 * Adapted from mutter:
 * - src/backends/meta-color-manager.c
 * - src/backends/meta-color-device.c
 * - src/backends/meta-color-profile.c
 */

/*
 * Since GNOME 43 the color plugin of gnome-settings-daemon only computes the
 * Night Light color temperature and publishes it as the Temperature property
 * of org.gnome.SettingsDaemon.Color; applying it is left to the compositor.
 * GfColorManager does that part: it follows the property and programs the
 * gamma ramp of every CRTC with the black-body white point of the current
 * temperature, like mutter does for monitors without a color profile.
 */

#include "config.h"
#include "gf-color-manager-private.h"

#include <colord.h>
#include <gio/gio.h>

#include "gf-backend-private.h"
#include "gf-crtc-private.h"
#include "gf-gpu-private.h"
#include "gf-monitor-manager-private.h"

#define GSD_COLOR_DBUS_NAME "org.gnome.SettingsDaemon.Color"
#define GSD_COLOR_DBUS_PATH "/org/gnome/SettingsDaemon/Color"
#define GSD_COLOR_DBUS_INTERFACE "org.gnome.SettingsDaemon.Color"

/* Temperatures in Kelvin */
#define DEFAULT_TEMPERATURE 6500
#define MIN_TEMPERATURE 1000
#define MAX_TEMPERATURE 10000

struct _GfColorManager
{
  GObject       parent;

  GfBackend    *backend;

  GCancellable *cancellable;

  guint         gsd_color_watch_id;
  GDBusProxy   *gsd_color;

  /* The temperature (in Kelvin) to apply to the gamma ramps. */
  guint         temperature;

  /* Whether the gamma ramps currently hold a non-neutral white point that
   * was set by us and has to be cleared once Night Light turns off.
   */
  gboolean      has_white_point;
};

enum
{
  PROP_0,

  PROP_BACKEND,

  LAST_PROP
};

static GParamSpec *manager_properties[LAST_PROP] = { NULL };

G_DEFINE_TYPE (GfColorManager, gf_color_manager, G_TYPE_OBJECT)

static gboolean
is_neutral_temperature (guint temperature)
{
  /* Night Light only ever warms the screen. */
  return temperature >= DEFAULT_TEMPERATURE;
}

static void
get_white_point (guint       temperature,
                 CdColorRGB *white_point)
{
  if (is_neutral_temperature (temperature))
    {
      cd_color_rgb_set (white_point, 1.0, 1.0, 1.0);
      return;
    }

  if (!cd_color_get_blackbody_rgb_full (temperature,
                                        white_point,
                                        CD_COLOR_BLACKBODY_FLAG_USE_PLANCKIAN))
    {
      g_warning ("Failed to get blackbody color for %u K", temperature);
      cd_color_rgb_set (white_point, 1.0, 1.0, 1.0);
    }
}

static void
set_crtc_white_point (GfMonitorManager *monitor_manager,
                      GfCrtc           *crtc,
                      const CdColorRGB *white_point)
{
  gsize size;
  gushort *red;
  gushort *green;
  gushort *blue;
  gsize i;

  gf_monitor_manager_get_crtc_gamma (monitor_manager,
                                     crtc,
                                     &size,
                                     NULL,
                                     NULL,
                                     NULL);

  if (size < 2)
    return;

  red = g_new (gushort, size);
  green = g_new (gushort, size);
  blue = g_new (gushort, size);

  for (i = 0; i < size; i++)
    {
      guint value;

      value = (i * 0xffff) / (size - 1);

      red[i] = (gushort) (value * white_point->R);
      green[i] = (gushort) (value * white_point->G);
      blue[i] = (gushort) (value * white_point->B);
    }

  gf_monitor_manager_set_crtc_gamma (monitor_manager,
                                     crtc,
                                     size,
                                     red,
                                     green,
                                     blue);

  g_free (red);
  g_free (green);
  g_free (blue);
}

static void
update_gamma (GfColorManager *self)
{
  gboolean is_neutral;
  CdColorRGB white_point;
  GfMonitorManager *monitor_manager;
  GList *l;

  is_neutral = is_neutral_temperature (self->temperature);

  /* Only touch the gamma ramps when there is a white point to set or to
   * clear, so that other gamma tools keep working while Night Light is off.
   */
  if (is_neutral && !self->has_white_point)
    return;

  self->has_white_point = !is_neutral;

  g_debug ("Setting CRTC gamma for color temperature %u K",
           self->temperature);

  get_white_point (self->temperature, &white_point);
  monitor_manager = gf_backend_get_monitor_manager (self->backend);

  for (l = gf_backend_get_gpus (self->backend); l; l = l->next)
    {
      GfGpu *gpu;
      GList *l_crtc;

      gpu = l->data;

      /* Inactive CRTCs are updated too, so that they don't light up later
       * with a stale white point.
       */
      for (l_crtc = gf_gpu_get_crtcs (gpu); l_crtc; l_crtc = l_crtc->next)
        {
          GfCrtc *crtc;

          crtc = l_crtc->data;

          set_crtc_white_point (monitor_manager, crtc, &white_point);
        }
    }
}

static void
set_temperature (GfColorManager *self,
                 guint           temperature)
{
  if (self->temperature == temperature)
    return;

  self->temperature = temperature;
  update_gamma (self);
}

static void
update_temperature (GfColorManager *self)
{
  GVariant *variant;
  guint temperature;

  variant = g_dbus_proxy_get_cached_property (self->gsd_color, "Temperature");

  if (variant == NULL)
    return;

  if (!g_variant_is_of_type (variant, G_VARIANT_TYPE_UINT32))
    {
      g_variant_unref (variant);
      return;
    }

  temperature = g_variant_get_uint32 (variant);
  g_variant_unref (variant);

  if (temperature < MIN_TEMPERATURE || temperature > MAX_TEMPERATURE)
    {
      g_warning ("Invalid temperature from gsd-color: %u K", temperature);
      return;
    }

  set_temperature (self, temperature);
}

static void
gsd_color_properties_changed_cb (GDBusProxy     *proxy,
                                 GVariant       *changed_properties,
                                 GStrv           invalidated_properties,
                                 GfColorManager *self)
{
  update_temperature (self);
}

static void
gsd_color_ready_cb (GObject      *source_object,
                    GAsyncResult *res,
                    gpointer      user_data)
{
  GError *error;
  GDBusProxy *proxy;
  GfColorManager *self;

  error = NULL;
  proxy = g_dbus_proxy_new_finish (res, &error);

  if (proxy == NULL)
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning ("Failed to create gsd-color proxy: %s", error->message);

      g_error_free (error);
      return;
    }

  self = GF_COLOR_MANAGER (user_data);

  g_clear_object (&self->gsd_color);
  self->gsd_color = proxy;

  g_signal_connect (self->gsd_color,
                    "g-properties-changed",
                    G_CALLBACK (gsd_color_properties_changed_cb),
                    self);

  update_temperature (self);
}

static void
gsd_color_appeared_cb (GDBusConnection *connection,
                       const char      *name,
                       const char      *name_owner,
                       gpointer         user_data)
{
  GfColorManager *self;

  self = GF_COLOR_MANAGER (user_data);

  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
  self->cancellable = g_cancellable_new ();

  g_dbus_proxy_new (connection,
                    G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
                    NULL,
                    GSD_COLOR_DBUS_NAME,
                    GSD_COLOR_DBUS_PATH,
                    GSD_COLOR_DBUS_INTERFACE,
                    self->cancellable,
                    gsd_color_ready_cb,
                    self);
}

static void
gsd_color_vanished_cb (GDBusConnection *connection,
                       const char      *name,
                       gpointer         user_data)
{
  GfColorManager *self;

  self = GF_COLOR_MANAGER (user_data);

  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);

  g_clear_object (&self->gsd_color);

  /* Nothing controls Night Light any more, don't leave the screen tinted.
   * This is a no-op if no white point was set.
   */
  set_temperature (self, DEFAULT_TEMPERATURE);
}

static void
monitors_changed_cb (GfMonitorManager *monitor_manager,
                     GfColorManager   *self)
{
  /* New and reconfigured CRTCs may have been reset by the driver. */
  if (self->has_white_point)
    update_gamma (self);
}

static void
gf_color_manager_constructed (GObject *object)
{
  GfColorManager *self;
  GfMonitorManager *monitor_manager;

  self = GF_COLOR_MANAGER (object);

  G_OBJECT_CLASS (gf_color_manager_parent_class)->constructed (object);

  monitor_manager = gf_backend_get_monitor_manager (self->backend);

  g_signal_connect_object (monitor_manager,
                           "monitors-changed",
                           G_CALLBACK (monitors_changed_cb),
                           self,
                           0);

  self->gsd_color_watch_id = g_bus_watch_name (G_BUS_TYPE_SESSION,
                                               GSD_COLOR_DBUS_NAME,
                                               G_BUS_NAME_WATCHER_FLAGS_NONE,
                                               gsd_color_appeared_cb,
                                               gsd_color_vanished_cb,
                                               self,
                                               NULL);
}

static void
gf_color_manager_dispose (GObject *object)
{
  GfColorManager *self;

  self = GF_COLOR_MANAGER (object);

  if (self->gsd_color_watch_id != 0)
    {
      g_bus_unwatch_name (self->gsd_color_watch_id);
      self->gsd_color_watch_id = 0;
    }

  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);

  g_clear_object (&self->gsd_color);

  G_OBJECT_CLASS (gf_color_manager_parent_class)->dispose (object);
}

static void
gf_color_manager_set_property (GObject      *object,
                               guint         property_id,
                               const GValue *value,
                               GParamSpec   *pspec)
{
  GfColorManager *self;

  self = GF_COLOR_MANAGER (object);

  switch (property_id)
    {
      case PROP_BACKEND:
        self->backend = g_value_get_object (value);
        break;

      default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, pspec);
        break;
    }
}

static void
gf_color_manager_install_properties (GObjectClass *object_class)
{
  manager_properties[PROP_BACKEND] =
    g_param_spec_object ("backend",
                         "GfBackend",
                         "GfBackend",
                         GF_TYPE_BACKEND,
                         G_PARAM_WRITABLE |
                         G_PARAM_CONSTRUCT_ONLY |
                         G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class,
                                     LAST_PROP,
                                     manager_properties);
}

static void
gf_color_manager_class_init (GfColorManagerClass *self_class)
{
  GObjectClass *object_class;

  object_class = G_OBJECT_CLASS (self_class);

  object_class->constructed = gf_color_manager_constructed;
  object_class->dispose = gf_color_manager_dispose;
  object_class->set_property = gf_color_manager_set_property;

  gf_color_manager_install_properties (object_class);
}

static void
gf_color_manager_init (GfColorManager *self)
{
  self->temperature = DEFAULT_TEMPERATURE;
}

GfColorManager *
gf_color_manager_new (GfBackend *backend)
{
  return g_object_new (GF_TYPE_COLOR_MANAGER,
                       "backend", backend,
                       NULL);
}

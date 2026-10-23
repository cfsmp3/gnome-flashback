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
 */

#ifndef GF_SELECT_AREA_H
#define GF_SELECT_AREA_H

#include <gdk/gdk.h>
#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * GfSelectAreaMode:
 * @GF_SELECT_AREA_MODE_AREA: dragging selects a rectangle
 * @GF_SELECT_AREA_MODE_POINT: clicking selects a point
 * @GF_SELECT_AREA_MODE_SCREEN: Enter selects the whole screen
 */
typedef enum
{
  GF_SELECT_AREA_MODE_AREA = 1 << 0,
  GF_SELECT_AREA_MODE_POINT = 1 << 1,
  GF_SELECT_AREA_MODE_SCREEN = 1 << 2
} GfSelectAreaMode;

#define GF_TYPE_SELECT_AREA gf_select_area_get_type ()
G_DECLARE_FINAL_TYPE (GfSelectArea, gf_select_area, GF, SELECT_AREA, GObject)

GfSelectArea *gf_select_area_new           (void);

void          gf_select_area_select_async  (GfSelectArea         *select_area,
                                            GfSelectAreaMode      modes,
                                            GCancellable         *cancellable,
                                            GAsyncReadyCallback   callback,
                                            gpointer              user_data);

gboolean      gf_select_area_select_finish (GfSelectArea         *select_area,
                                            GAsyncResult         *result,
                                            GfSelectAreaMode     *mode,
                                            GdkRectangle         *rect,
                                            GError              **error);

G_END_DECLS

#endif

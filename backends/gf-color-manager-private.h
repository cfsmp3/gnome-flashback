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
 * - src/backends/meta-color-manager-private.h
 */

#ifndef GF_COLOR_MANAGER_PRIVATE_H
#define GF_COLOR_MANAGER_PRIVATE_H

#include "gf-backend.h"

G_BEGIN_DECLS

#define GF_TYPE_COLOR_MANAGER (gf_color_manager_get_type ())
G_DECLARE_FINAL_TYPE (GfColorManager, gf_color_manager,
                      GF, COLOR_MANAGER, GObject)

GfColorManager *gf_color_manager_new (GfBackend *backend);

G_END_DECLS

#endif

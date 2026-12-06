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

#ifndef FLASHBACK_SHELL_H
#define FLASHBACK_SHELL_H

#include <gtk/gtk.h>
#include "backends/gf-monitor-manager.h"

G_BEGIN_DECLS

/* The values of the modeFlags argument of GrabAccelerator, the same as
 * ShellActionMode in GNOME Shell.
 */
typedef enum
{
  FLASHBACK_ACTION_MODE_NORMAL        = 1 << 0,
  FLASHBACK_ACTION_MODE_LOCK_SCREEN   = 1 << 2,
  FLASHBACK_ACTION_MODE_UNLOCK_SCREEN = 1 << 3
} FlashbackActionMode;

#define FLASHBACK_TYPE_SHELL flashback_shell_get_type ()
G_DECLARE_FINAL_TYPE (FlashbackShell, flashback_shell, FLASHBACK, SHELL, GObject)

FlashbackShell *flashback_shell_new                 (void);

void            flashback_shell_set_monitor_manager (FlashbackShell   *shell,
                                                     GfMonitorManager *monitor_manager);

gboolean        flashback_shell_handle_key_event    (FlashbackShell      *shell,
                                                     GdkEventKey         *event,
                                                     FlashbackActionMode  action_mode);

G_END_DECLS

#endif

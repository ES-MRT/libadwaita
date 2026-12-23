/*
 * Copyright (C) 2026 Malaysia contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#if !defined(_ADWAITA_INSIDE) && !defined(ADWAITA_COMPILATION)
#error "Only <adwaita.h> can be included directly."
#endif

#include <gtk/gtk.h>

#include "adw-toolbar-view.h"

G_BEGIN_DECLS

void adw_focus_mode_add_view    (AdwToolbarView *view);
void adw_focus_mode_remove_view (AdwToolbarView *view);
void adw_focus_mode_place_bar   (AdwToolbarView *view,
                                 int             top);
gboolean adw_focus_mode_close_window (GtkWindow *window);
gboolean adw_focus_mode_is_active    (GtkWindow *window);

/* Tests: act as if the compositor offered the global (@active), the window
 * were fullscreen and the bar were down, then apply at once. */
void adw_focus_mode_set_state_for_testing (GtkWindow *window,
                                           gboolean   active,
                                           gboolean   fullscreen,
                                           gboolean   bar_revealed);

/* Tests: act as if the compositor took the overlaid titlebar, with the bar
 * this high (-1: version 1, no overlay). Applies on the next state. */
void adw_focus_mode_set_overlay_for_testing (GtkWindow *window,
                                             int        offset);

G_END_DECLS

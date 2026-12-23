/*
 * Copyright (C) 2026 Malaysia contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

/*
 * Focus mode for compositors that offer `limitless_focus_manager_v1`.
 *
 * In MalaysiaDreams, maximizing a window gives it a space of its own and the
 * xdg fullscreen state (focus mode). Moving the pointer to the top edge
 * brings the bar down and the compositor moves a client-decorated window
 * down by the bar's height; `limitless_focus_surface_v1.bar` tells the client
 * when the bar comes down (1) and goes up (0).
 *
 * With that global, a fullscreen window behaves like a fullscreen macOS
 * window: its `AdwToolbarView`s hide their top bars and show them only while
 * the bar is down. Leaving fullscreen shows them again.
 *
 * With version 2 of the global the window asks for an overlaid titlebar
 * (`set_overlay`, MalaysiaDreams ADR 0054): the compositor no longer moves
 * the window for the bar. The taken views then extend their content to the
 * top edge for the whole fullscreen, and their top bars come in over the
 * content, opaque, right below the bar (`bar_height`). With version 1 the
 * window is moved down and the bars push the content as usual.
 *
 * With version 8 every frame that moves the overlaid top bars says where they
 * are (`set_bar_top`), and the compositor keeps its bar right above them, so
 * both move as one piece.
 *
 * Wallpaper tinting (version 3 of the global): the compositor sends the
 * average colour of the wallpaper behind the window. The window sets it as
 * the CSS variable `--malaysia-behind`, which the Malaysia portal's live
 * stylesheet turns into the tinted backgrounds, as BarrierKit windows do. A
 * new colour fades in over BEHIND_FADE_US, unless animations are off.
 *
 * Without the global, or with ADW_DISABLE_FOCUS_MODE set, nothing changes.
 *
 * Which toolbar views: every `AdwToolbarView` rooted in the window, in the
 * window's own surface (not in a popover), outside an `AdwDialog`, that has
 * visible top bars and no ancestor toolbar view with visible top bars. So
 * the outer header bar goes, and with split views both panes' header bars,
 * but not the bars of a toolbar view nested inside another one's content.
 *
 * Apps that manage `reveal-top-bars` themselves are left alone:
 *
 * - The views are taken when the window becomes fullscreen, from an idle
 *   callback, so a handler or binding on `GtkWindow:fullscreened` has run
 *   already. A view whose top bars are already hidden then belongs to the
 *   app until fullscreen ends.
 * - If `reveal-top-bars` changes on a taken view and the change isn't ours,
 *   the app took it over: we no longer show or hide its bars, nor restore
 *   them when fullscreen ends.
 * - With the overlay, the top bars the app shows still come and go together
 *   with the bar, right below it: the window doesn't move, so they would be
 *   covered. If the app shows them because the pointer is at the top edge,
 *   which brings the bar too, they wait for it; otherwise they show alone.
 *
 * Only taken views are restored (to visible, which they were) when
 * fullscreen ends, when the global goes away, or when they leave the window.
 */

#include "config.h"

#include "adw-focus-mode-private.h"

#include <math.h>
#include <string.h>

#include "adw-animation-util.h"
#include "adw-dialog.h"
#include "adw-toolbar-view-private.h"

#ifdef HAVE_LIMITLESS_FOCUS
#include <gdk/wayland/gdkwayland.h>

#include "limitless-focus-v1-client-protocol.h"
#endif

#define WINDOW_KEY "adw-focus-mode-window"
#define DISPLAY_KEY "adw-focus-mode-display"
/* The bar comes from the first 4 pixels; apps such as Text Editor show their
 * own bars from the first 5 */
#define TOP_EDGE 8
#define BEHIND_FADE_US (220 * G_TIME_SPAN_MILLISECOND)

typedef struct {
  AdwToolbarView *view;
  gulong notify_id;
  /* We drive reveal-top-bars during this fullscreen */
  gboolean taken;
  /* The app drives it during this fullscreen */
  gboolean app_owned;
  /* The app shows its bars, which wait for the bar to come down */
  gboolean held;
} ViewRecord;

typedef struct _DisplayState DisplayState;

typedef struct {
  GtkWindow *window;
  GPtrArray *views;

  /* The compositor sends notices for this window */
  gboolean active;
  gboolean fullscreen;
  gboolean bar_revealed;
  /* The top bars go over the content, this far down; -1 without overlay */
  int overlay_offset;

  gboolean applying;
  guint idle_id;

#ifdef HAVE_LIMITLESS_FOCUS
  DisplayState *display;
  struct limitless_focus_surface_v1 *notice;

  /* The wallpaper behind the window: shown now, fading from and to */
  GtkCssProvider *behind;
  gboolean has_behind;
  float behind_now[3];
  float behind_from[3];
  float behind_to[3];
  gint64 fade_start;
  guint fade_id;
#endif
} WindowState;

static gboolean
view_is_eligible (WindowState    *state,
                  AdwToolbarView *view)
{
  GtkWidget *widget = GTK_WIDGET (view);
  GtkWidget *parent;

  if (gtk_widget_get_native (widget) != GTK_NATIVE (state->window))
    return FALSE;

  if (gtk_widget_get_ancestor (widget, ADW_TYPE_DIALOG))
    return FALSE;

  if (!adw_toolbar_view_has_top_bars (view))
    return FALSE;

  for (parent = gtk_widget_get_parent (widget);
       parent;
       parent = gtk_widget_get_parent (parent)) {
    if (ADW_IS_TOOLBAR_VIEW (parent) &&
        adw_toolbar_view_has_top_bars (ADW_TOOLBAR_VIEW (parent)))
      return FALSE;
  }

  return TRUE;
}

static void
set_reveal (WindowState    *state,
            AdwToolbarView *view,
            gboolean        reveal)
{
  gboolean applying = state->applying;

  state->applying = TRUE;
  adw_toolbar_view_set_reveal_top_bars (view, reveal);
  state->applying = applying;
}

#ifdef HAVE_LIMITLESS_FOCUS
static void
send_bar_top (WindowState *state,
              int          top)
{
  if (state->notice &&
      limitless_focus_surface_v1_get_version (state->notice) >=
      LIMITLESS_FOCUS_SURFACE_V1_SET_BAR_TOP_SINCE_VERSION)
    limitless_focus_surface_v1_set_bar_top (state->notice, top);
}
#endif

static void
place_app_bars (WindowState *state,
                ViewRecord  *record)
{
  gboolean reveal = adw_toolbar_view_get_reveal_top_bars (record->view);
  /* The app hid them as the bar goes: they leave with it */
  gboolean leaving = !reveal &&
                     adw_toolbar_view_get_focus_overlay (record->view) >= 0;

  if (state->bar_revealed || !reveal)
    record->held = FALSE;

  adw_toolbar_view_set_focus_overlay (record->view,
                                      state->bar_revealed || record->held || leaving ?
                                        state->overlay_offset : -1,
                                      state->bar_revealed && reveal);
}

static gboolean
pointer_at_top_edge (AdwToolbarView *view)
{
  GtkWidget *widget = GTK_WIDGET (view);
  GtkNative *native = gtk_widget_get_native (widget);
  GdkSurface *surface = native ? gtk_native_get_surface (native) : NULL;
  GdkSeat *seat = gdk_display_get_default_seat (gtk_widget_get_display (widget));
  GdkDevice *pointer = seat ? gdk_seat_get_pointer (seat) : NULL;
  double x, y;

  return surface && pointer &&
         gdk_surface_get_device_position (surface, pointer, &x, &y, NULL) &&
         y < TOP_EDGE;
}

static void
release_view (WindowState *state,
              ViewRecord  *record)
{
  if (record->taken || record->app_owned)
    adw_toolbar_view_set_focus_overlay (record->view, -1, FALSE);

  if (record->taken)
    set_reveal (state, record->view, TRUE);

  record->taken = FALSE;
  record->app_owned = FALSE;
  record->held = FALSE;
}

static void
apply (WindowState *state)
{
  gboolean focus = state->active && state->fullscreen;
  guint i;

  g_clear_handle_id (&state->idle_id, g_source_remove);

  for (i = 0; i < state->views->len; i++) {
    ViewRecord *record = g_ptr_array_index (state->views, i);

    if (!focus) {
      release_view (state, record);
      continue;
    }

    if (record->app_owned) {
      /* They leave with the bar, even if the app still shows them */
      if (!state->bar_revealed &&
          adw_toolbar_view_get_focus_overlay (record->view) >= 0)
        record->held = TRUE;

      place_app_bars (state, record);
      continue;
    }

    if (!record->taken) {
      if (!view_is_eligible (state, record->view))
        continue;

      if (!adw_toolbar_view_get_reveal_top_bars (record->view)) {
        record->app_owned = TRUE;
#ifdef HAVE_LIMITLESS_FOCUS
        /* These have no place of ours yet, and the bar waits for one */
        send_bar_top (state, 0);
#endif
        place_app_bars (state, record);
        continue;
      }

      record->taken = TRUE;
    }

    adw_toolbar_view_set_focus_overlay (record->view, state->overlay_offset,
                                        state->bar_revealed);
    set_reveal (state, record->view, state->bar_revealed);
  }
}

static gboolean
apply_idle_cb (gpointer data)
{
  WindowState *state = data;

  state->idle_id = 0;
  apply (state);

  return G_SOURCE_REMOVE;
}

static void
queue_apply (WindowState *state)
{
  if (state->idle_id)
    return;

  state->idle_id = g_idle_add (apply_idle_cb, state);
}

static ViewRecord *
find_record (WindowState    *state,
             AdwToolbarView *view,
             guint          *index)
{
  guint i;

  for (i = 0; i < state->views->len; i++) {
    ViewRecord *record = g_ptr_array_index (state->views, i);

    if (record->view == view) {
      if (index)
        *index = i;

      return record;
    }
  }

  return NULL;
}

static void
notify_reveal_top_bars_cb (AdwToolbarView *view,
                           GParamSpec     *pspec,
                           WindowState    *state)
{
  ViewRecord *record;

  if (state->applying)
    return;

  record = find_record (state, view, NULL);

  if (!record || !(record->taken || record->app_owned))
    return;

  /* Not our change: the app drives this view now */
  record->taken = FALSE;
  record->app_owned = TRUE;
  record->held = pointer_at_top_edge (view);
  place_app_bars (state, record);
}

#ifdef HAVE_LIMITLESS_FOCUS

static void
show_behind (WindowState *state)
{
  char *css;

  if (!state->behind) {
    state->behind = gtk_css_provider_new ();
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    gtk_style_context_add_provider (gtk_widget_get_style_context (GTK_WIDGET (state->window)),
                                    GTK_STYLE_PROVIDER (state->behind),
                                    GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
G_GNUC_END_IGNORE_DEPRECATIONS
  }

  /* Only the window's own node: the variable reaches its children by
   * inheritance */
  css = g_strdup_printf ("* { --malaysia-behind: rgb(%d, %d, %d); }",
                         (int) roundf (state->behind_now[0] * 255),
                         (int) roundf (state->behind_now[1] * 255),
                         (int) roundf (state->behind_now[2] * 255));
  gtk_css_provider_load_from_string (state->behind, css);
  g_free (css);
}

static gboolean
fade_behind_cb (GtkWidget     *widget,
                GdkFrameClock *clock,
                gpointer       data)
{
  WindowState *state = data;
  float t = (float) (gdk_frame_clock_get_frame_time (clock) - state->fade_start) /
            BEHIND_FADE_US;
  float eased;
  int i;

  t = CLAMP (t, 0, 1);
  eased = t * t * (3 - 2 * t);

  for (i = 0; i < 3; i++)
    state->behind_now[i] = state->behind_from[i] +
                           (state->behind_to[i] - state->behind_from[i]) * eased;

  show_behind (state);

  if (t < 1)
    return G_SOURCE_CONTINUE;

  state->fade_id = 0;
  return G_SOURCE_REMOVE;
}

static void
set_behind (WindowState *state,
            uint32_t     rgb)
{
  GtkWidget *widget = GTK_WIDGET (state->window);

  state->behind_to[0] = ((rgb >> 16) & 0xff) / 255.f;
  state->behind_to[1] = ((rgb >> 8) & 0xff) / 255.f;
  state->behind_to[2] = (rgb & 0xff) / 255.f;

  if (!state->has_behind || !adw_get_enable_animations (widget) ||
      !gtk_widget_get_mapped (widget)) {
    if (state->fade_id)
      gtk_widget_remove_tick_callback (widget, state->fade_id);
    state->fade_id = 0;
    state->has_behind = TRUE;
    memcpy (state->behind_now, state->behind_to, sizeof state->behind_now);
    show_behind (state);
    return;
  }

  memcpy (state->behind_from, state->behind_now, sizeof state->behind_from);
  state->fade_start = gdk_frame_clock_get_frame_time (gtk_widget_get_frame_clock (widget));

  if (!state->fade_id)
    state->fade_id = gtk_widget_add_tick_callback (widget, fade_behind_cb, state, NULL);
}

static void
clear_behind (WindowState *state)
{
  if (state->fade_id)
    gtk_widget_remove_tick_callback (GTK_WIDGET (state->window), state->fade_id);
  state->fade_id = 0;
  state->has_behind = FALSE;

  if (state->behind) {
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    gtk_style_context_remove_provider (gtk_widget_get_style_context (GTK_WIDGET (state->window)),
                                       GTK_STYLE_PROVIDER (state->behind));
G_GNUC_END_IGNORE_DEPRECATIONS
    g_clear_object (&state->behind);
  }
}

struct _DisplayState {
  struct wl_registry *registry;
  struct limitless_focus_manager_v1 *manager;
  guint32 manager_name;
  GList *windows;
};

static void
notice_bar_cb (void                             *data,
               struct limitless_focus_surface_v1 *notice,
               uint32_t                          revealed)
{
  WindowState *state = data;

  state->bar_revealed = !!revealed;

  /* In an idle, so leaving fullscreen in the same batch doesn't hide the
   * bars only to show them again */
  queue_apply (state);
}

static void
notice_bar_height_cb (void                             *data,
                      struct limitless_focus_surface_v1 *notice,
                      uint32_t                          height)
{
  WindowState *state = data;

  /* Comes right before bar(1), which queues the update */
  state->overlay_offset = (int) MIN (height, G_MAXINT);
}

static void
notice_wallpaper_cb (void                             *data,
                     struct limitless_focus_surface_v1 *notice,
                     uint32_t                          rgb)
{
  set_behind (data, rgb);
}

static void
notice_uint_cb (void                             *data,
                struct limitless_focus_surface_v1 *notice,
                uint32_t                          value)
{
}

static const struct limitless_focus_surface_v1_listener notice_listener = {
  .bar = notice_bar_cb,
  .bar_height = notice_bar_height_cb,
  .wallpaper = notice_wallpaper_cb,
  .desktop = notice_uint_cb,
  .glass = notice_uint_cb,
};

static void
attach_notice (WindowState *state)
{
  GdkSurface *surface;
  struct wl_surface *wl_surface;

  if (state->notice || !state->display || !state->display->manager)
    return;

  if (!gtk_widget_get_realized (GTK_WIDGET (state->window)))
    return;

  surface = gtk_native_get_surface (GTK_NATIVE (state->window));
  if (!GDK_IS_WAYLAND_SURFACE (surface))
    return;

  wl_surface = gdk_wayland_surface_get_wl_surface (surface);
  if (!wl_surface)
    return;

  state->notice =
    limitless_focus_manager_v1_get_focus_surface (state->display->manager,
                                                 wl_surface);
  limitless_focus_surface_v1_add_listener (state->notice, &notice_listener,
                                          state);

  /* Version 2: the window stays put and the bars go over the content */
  if (limitless_focus_surface_v1_get_version (state->notice) >=
      LIMITLESS_FOCUS_SURFACE_V1_SET_OVERLAY_SINCE_VERSION) {
    limitless_focus_surface_v1_set_overlay (state->notice);
    state->overlay_offset = 0;
  }

  state->active = TRUE;
  state->bar_revealed = FALSE;
  state->fullscreen = gtk_window_is_fullscreen (state->window);

  queue_apply (state);
}

static void
detach_notice (WindowState *state,
               gboolean     restore)
{
  g_clear_pointer (&state->notice, limitless_focus_surface_v1_destroy);
  clear_behind (state);

  state->active = FALSE;
  state->bar_revealed = FALSE;
  state->overlay_offset = -1;

  if (restore)
    apply (state);
}

static void
registry_global_cb (void               *data,
                    struct wl_registry *registry,
                    uint32_t            name,
                    const char         *interface,
                    uint32_t            version)
{
  DisplayState *display = data;
  GList *l;

  if (display->manager ||
      strcmp (interface, limitless_focus_manager_v1_interface.name) != 0)
    return;

  display->manager =
    wl_registry_bind (registry, name, &limitless_focus_manager_v1_interface,
                      MIN (version, LIMITLESS_FOCUS_SURFACE_V1_CLOSE_WINDOW_SINCE_VERSION));
  display->manager_name = name;

  for (l = display->windows; l; l = l->next)
    attach_notice (l->data);
}

static void
registry_global_remove_cb (void               *data,
                           struct wl_registry *registry,
                           uint32_t            name)
{
  DisplayState *display = data;
  GList *l;

  if (!display->manager || name != display->manager_name)
    return;

  for (l = display->windows; l; l = l->next)
    detach_notice (l->data, TRUE);

  g_clear_pointer (&display->manager, limitless_focus_manager_v1_destroy);
}

static const struct wl_registry_listener registry_listener = {
  registry_global_cb,
  registry_global_remove_cb,
};

static void
display_closed_cb (GdkDisplay   *gdk_display,
                   gboolean      is_error,
                   DisplayState *display)
{
  GList *l;

  for (l = display->windows; l; l = l->next) {
    WindowState *state = l->data;

    detach_notice (state, TRUE);
    state->display = NULL;
  }

  g_clear_pointer (&display->windows, g_list_free);
  g_clear_pointer (&display->manager, limitless_focus_manager_v1_destroy);
  g_clear_pointer (&display->registry, wl_registry_destroy);
}

static void
display_state_free (gpointer data)
{
  DisplayState *display = data;

  g_list_free (display->windows);
  g_free (display);
}

static DisplayState *
get_display_state (GdkDisplay *gdk_display)
{
  DisplayState *display;
  struct wl_display *wl_display;

  if (!GDK_IS_WAYLAND_DISPLAY (gdk_display))
    return NULL;

  display = g_object_get_data (G_OBJECT (gdk_display), DISPLAY_KEY);
  if (display)
    return display->registry ? display : NULL;

  wl_display = gdk_wayland_display_get_wl_display (gdk_display);
  if (!wl_display)
    return NULL;

  display = g_new0 (DisplayState, 1);
  g_object_set_data_full (G_OBJECT (gdk_display), DISPLAY_KEY, display,
                          display_state_free);

  /* The globals arrive when GDK next dispatches; windows realized before
   * that get their notice object then */
  display->registry = wl_display_get_registry (wl_display);
  wl_registry_add_listener (display->registry, &registry_listener, display);

  g_signal_connect (gdk_display, "closed",
                    G_CALLBACK (display_closed_cb), display);

  return display;
}

static void
set_display (WindowState  *state,
             DisplayState *display)
{
  if (state->display == display)
    return;

  if (state->display)
    state->display->windows = g_list_remove (state->display->windows, state);

  state->display = display;

  if (display)
    display->windows = g_list_prepend (display->windows, state);
}

static void
window_realize_cb (GtkWindow   *window,
                   WindowState *state)
{
  set_display (state, get_display_state (gtk_widget_get_display (GTK_WIDGET (window))));
  attach_notice (state);
}

static void
window_unrealize_cb (GtkWindow   *window,
                     WindowState *state)
{
  detach_notice (state, TRUE);
}

#endif /* HAVE_LIMITLESS_FOCUS */

static void
window_notify_fullscreened_cb (GtkWindow   *window,
                               GParamSpec  *pspec,
                               WindowState *state)
{
  state->fullscreen = gtk_window_is_fullscreen (window);

  /* Let the app react to fullscreen first, see the top comment */
  queue_apply (state);
}

static void
window_state_free (gpointer data)
{
  WindowState *state = data;

  g_clear_handle_id (&state->idle_id, g_source_remove);

#ifdef HAVE_LIMITLESS_FOCUS
  detach_notice (state, FALSE);
  set_display (state, NULL);
#endif

  /* Views leave on unroot, before the window goes */
  g_ptr_array_unref (state->views);
  g_free (state);
}

static WindowState *
get_window_state (GtkWindow *window)
{
  WindowState *state = g_object_get_data (G_OBJECT (window), WINDOW_KEY);

  if (state)
    return state;

  state = g_new0 (WindowState, 1);
  state->window = window;
  state->views = g_ptr_array_new_with_free_func (g_free);
  state->fullscreen = gtk_window_is_fullscreen (window);
  state->overlay_offset = -1;

  g_object_set_data_full (G_OBJECT (window), WINDOW_KEY, state,
                          window_state_free);

  g_signal_connect (window, "notify::fullscreened",
                    G_CALLBACK (window_notify_fullscreened_cb), state);

#ifdef HAVE_LIMITLESS_FOCUS
  g_signal_connect (window, "realize",
                    G_CALLBACK (window_realize_cb), state);
  g_signal_connect (window, "unrealize",
                    G_CALLBACK (window_unrealize_cb), state);

  if (gtk_widget_get_realized (GTK_WIDGET (window)))
    window_realize_cb (window, state);
#endif

  return state;
}

/*
 * Called when @view is rooted.
 */
void
adw_focus_mode_add_view (AdwToolbarView *view)
{
  GtkRoot *root;
  WindowState *state;
  ViewRecord *record;

  g_return_if_fail (ADW_IS_TOOLBAR_VIEW (view));

  if (g_getenv ("ADW_DISABLE_FOCUS_MODE"))
    return;

  root = gtk_widget_get_root (GTK_WIDGET (view));
  if (!GTK_IS_WINDOW (root))
    return;

  state = get_window_state (GTK_WINDOW (root));

  if (find_record (state, view, NULL))
    return;

  record = g_new0 (ViewRecord, 1);
  record->view = view;
  record->notify_id =
    g_signal_connect (view, "notify::reveal-top-bars",
                      G_CALLBACK (notify_reveal_top_bars_cb), state);

  g_ptr_array_add (state->views, record);

  if (state->active && state->fullscreen)
    queue_apply (state);
}

/*
 * Called when @view is unrooted, while it still has its root.
 */
void
adw_focus_mode_remove_view (AdwToolbarView *view)
{
  GtkRoot *root;
  WindowState *state;
  ViewRecord *record;
  guint index;

  g_return_if_fail (ADW_IS_TOOLBAR_VIEW (view));

  root = gtk_widget_get_root (GTK_WIDGET (view));
  if (!GTK_IS_WINDOW (root))
    return;

  state = g_object_get_data (G_OBJECT (root), WINDOW_KEY);
  if (!state)
    return;

  record = find_record (state, view, &index);
  if (!record)
    return;

  release_view (state, record);
  g_clear_signal_handler (&record->notify_id, view);
  g_ptr_array_remove_index (state->views, index);
}

/*
 * Called when the overlaid top bars of @view get the place @top, in the
 * coordinates of the window's surface: the next commit draws them there.
 */
void
adw_focus_mode_place_bar (AdwToolbarView *view,
                          int             top)
{
#ifdef HAVE_LIMITLESS_FOCUS
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (view));
  WindowState *state = root ? g_object_get_data (G_OBJECT (root), WINDOW_KEY) : NULL;

  if (state)
    send_bar_top (state, top);
#endif
}

/*
 * Called when the close button of @window is pressed. Returns whether the
 * compositor takes it: with version 9 it either keeps the app running without
 * the window or sends a normal close request back.
 */
gboolean
adw_focus_mode_close_window (GtkWindow *window)
{
#ifdef HAVE_LIMITLESS_FOCUS
  WindowState *state = g_object_get_data (G_OBJECT (window), WINDOW_KEY);

  if (state && state->notice &&
      limitless_focus_surface_v1_get_version (state->notice) >=
      LIMITLESS_FOCUS_SURFACE_V1_CLOSE_WINDOW_SINCE_VERSION) {
    limitless_focus_surface_v1_close_window (state->notice);
    return TRUE;
  }
#endif

  return FALSE;
}

/*
 * Whether the compositor of @window is Malaysia, which offers the global.
 */
gboolean
adw_focus_mode_is_active (GtkWindow *window)
{
  WindowState *state = g_object_get_data (G_OBJECT (window), WINDOW_KEY);

  return state && state->active;
}

void
adw_focus_mode_set_state_for_testing (GtkWindow *window,
                                      gboolean   active,
                                      gboolean   fullscreen,
                                      gboolean   bar_revealed)
{
  WindowState *state;

  g_return_if_fail (GTK_IS_WINDOW (window));

  state = get_window_state (window);
  state->active = !!active;
  state->fullscreen = !!fullscreen;
  state->bar_revealed = !!bar_revealed;

  apply (state);
}

void
adw_focus_mode_set_overlay_for_testing (GtkWindow *window,
                                        int        offset)
{
  g_return_if_fail (GTK_IS_WINDOW (window));

  get_window_state (window)->overlay_offset = MAX (offset, -1);
}

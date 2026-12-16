/*
 * Copyright (C) 2026 Malaysia contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

/*
 * Global menu export for compositors that draw the menu bar themselves.
 *
 * When the compositor advertises `gtk-shell-shows-menubar` (gtk_shell1
 * `global_menu_bar`), libadwaita windows have no menubar to give it: their
 * menu lives in the header bar, in the `GtkMenuButton` marked as primary.
 * This module publishes that menu as the application menubar so the
 * compositor can read it over `org.gtk.Menus`.
 *
 * GTK sends the menubar path through gtk_shell1 only when a window is
 * realized, so the exported model is created once per application, before
 * the first window realizes, and its contents are swapped afterwards. It
 * holds one submenu, labelled with the application name and marked with
 * `x-adw-app-menu`, whose link points at the primary menu of the most
 * recently active window.
 *
 * Actions the window's widgets install, such as class actions, are not part
 * of any exported action group. Each action of the menu that is neither an
 * application action nor a window action is mirrored into a group exported
 * at the menubar path under its full name. A hidden actionable for each one,
 * parented to the menu button, follows its enabled state from the button's
 * action muxer, and activating the mirror activates the action from the
 * button.
 *
 * Nothing is exported when the compositor doesn't show the menubar, when
 * the application set its own menubar, or when ADW_DISABLE_GLOBAL_MENU is
 * set.
 */

#include "config.h"

#include "adw-global-menu-private.h"

#define STATE_KEY "adw-global-menu-state"
#define WINDOW_KEY "adw-global-menu-attached"

typedef struct {
  GMenu *menubar;
  GMenuModel *current;

  GtkWindow *window;
  GtkMenuButton *button;

  GSimpleActionGroup *actions;
  GDBusConnection *connection;
  guint actions_id;
  GtkWidget *tracker;
  GPtrArray *watched;
  gboolean mirror_stale;

  guint idle_id;
} State;

static void update (State *state);
static void queue_update (State *state);

static void
clear_mirror (State *state)
{
  char **names;
  guint i;

  for (i = 0; i < state->watched->len; i++)
    g_signal_handlers_disconnect_by_data (g_ptr_array_index (state->watched, i), state);
  g_ptr_array_set_size (state->watched, 0);

  if (state->tracker) {
    gtk_widget_unparent (state->tracker);
    state->tracker = NULL;
  }

  names = g_action_group_list_actions (G_ACTION_GROUP (state->actions));
  for (i = 0; names[i]; i++)
    g_action_map_remove_action (G_ACTION_MAP (state->actions), names[i]);
  g_strfreev (names);
}

static void
set_button (State         *state,
            GtkMenuButton *button)
{
  if (state->button == button)
    return;

  if (state->button)
    g_signal_handlers_disconnect_by_data (state->button, state);

  g_set_weak_pointer (&state->button, button);

  if (button) {
    g_signal_connect_swapped (button, "notify::menu-model",
                              G_CALLBACK (update), state);
    g_signal_connect_swapped (button, "destroy",
                              G_CALLBACK (clear_mirror), state);
  }
}

static void
state_free (gpointer data)
{
  State *state = data;

  g_clear_handle_id (&state->idle_id, g_source_remove);
  clear_mirror (state);
  set_button (state, NULL);
  if (state->actions_id)
    g_dbus_connection_unexport_action_group (state->connection, state->actions_id);
  g_clear_object (&state->connection);
  g_clear_object (&state->actions);
  g_ptr_array_unref (state->watched);
  g_clear_weak_pointer (&state->window);
  g_clear_object (&state->current);
  g_clear_object (&state->menubar);
  g_free (state);
}

static void
activate_cb (GSimpleAction *action,
             GVariant      *parameter,
             State         *state)
{
  if (state->button)
    gtk_widget_activate_action_variant (GTK_WIDGET (state->button),
                                        g_action_get_name (G_ACTION (action)),
                                        parameter);
}

static void
tracker_sensitive_cb (GtkWidget     *tracker,
                      GParamSpec    *pspec,
                      GSimpleAction *action)
{
  g_simple_action_set_enabled (action, gtk_widget_get_sensitive (tracker));
}

static gboolean
is_exported (State      *state,
             const char *name)
{
  GtkApplication *app = gtk_window_get_application (state->window);

  if (g_str_has_prefix (name, "app."))
    return app && g_action_group_has_action (G_ACTION_GROUP (app), name + 4);

  if (g_str_has_prefix (name, "win.") && GTK_IS_APPLICATION_WINDOW (state->window))
    return g_action_group_has_action (G_ACTION_GROUP (state->window), name + 4);

  return FALSE;
}

static void
mirror_action (State      *state,
               const char *name,
               GVariant   *target)
{
  GSimpleAction *action;
  GtkWidget *tracker;

  if (!g_action_name_is_valid (name) ||
      g_action_map_lookup_action (G_ACTION_MAP (state->actions), name) ||
      is_exported (state, name))
    return;

  action = g_simple_action_new (name, target ? g_variant_get_type (target) : NULL);
  g_signal_connect (action, "activate", G_CALLBACK (activate_cb), state);

  tracker = gtk_button_new ();
  gtk_box_append (GTK_BOX (state->tracker), tracker);
  g_signal_connect_object (tracker, "notify::sensitive",
                           G_CALLBACK (tracker_sensitive_cb), action, 0);
  gtk_actionable_set_action_target_value (GTK_ACTIONABLE (tracker), target);
  gtk_actionable_set_action_name (GTK_ACTIONABLE (tracker), name);
  g_simple_action_set_enabled (action, gtk_widget_get_sensitive (tracker));

  g_action_map_add_action (G_ACTION_MAP (state->actions), G_ACTION (action));
  g_object_unref (action);
}

static void
mark_mirror_stale (State *state)
{
  state->mirror_stale = TRUE;
  queue_update (state);
}

static void
mirror_model (State      *state,
              GMenuModel *model)
{
  int i, n = g_menu_model_get_n_items (model);

  g_ptr_array_add (state->watched, g_object_ref (model));
  g_signal_connect_swapped (model, "items-changed",
                            G_CALLBACK (mark_mirror_stale), state);

  for (i = 0; i < n; i++) {
    g_autofree char *name = NULL;
    GMenuLinkIter *links;
    GMenuModel *child;

    if (g_menu_model_get_item_attribute (model, i, G_MENU_ATTRIBUTE_ACTION, "s", &name)) {
      g_autoptr (GVariant) target =
        g_menu_model_get_item_attribute_value (model, i, G_MENU_ATTRIBUTE_TARGET, NULL);

      mirror_action (state, name, target);
    }

    links = g_menu_model_iterate_item_links (model, i);
    while (g_menu_link_iter_get_next (links, NULL, &child)) {
      mirror_model (state, child);
      g_object_unref (child);
    }
    g_object_unref (links);
  }
}

static void
mirror_actions (State *state)
{
  clear_mirror (state);
  state->mirror_stale = FALSE;

  if (!state->button || !state->current)
    return;

  state->tracker = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_visible (state->tracker, FALSE);
  gtk_widget_set_parent (state->tracker, GTK_WIDGET (state->button));

  mirror_model (state, state->current);
}

static GtkMenuButton *
find_primary (GtkWidget      *widget,
              GtkMenuButton **fallback)
{
  GtkWidget *child;

  if (GTK_IS_MENU_BUTTON (widget)) {
    GtkMenuButton *button = GTK_MENU_BUTTON (widget);

    if ((gtk_menu_button_get_primary (button) ||
         !g_strcmp0 (gtk_menu_button_get_icon_name (button), "open-menu-symbolic")) &&
        gtk_menu_button_get_menu_model (button)) {
      if (gtk_widget_get_mapped (widget))
        return button;

      if (!*fallback)
        *fallback = button;
    }
  }

  for (child = gtk_widget_get_first_child (widget);
       child;
       child = gtk_widget_get_next_sibling (child)) {
    GtkMenuButton *found = find_primary (child, fallback);

    if (found)
      return found;
  }

  return NULL;
}

static const char *
app_label (void)
{
  const char *name = g_get_application_name ();

  return name ? name : "";
}

static void
update (State *state)
{
  GtkMenuButton *button = NULL;
  GMenuModel *model = NULL;

  if (state->window) {
    GtkMenuButton *fallback = NULL;

    button = find_primary (GTK_WIDGET (state->window), &fallback);
    if (!button)
      button = fallback;
  }

  if (button)
    model = gtk_menu_button_get_menu_model (button);

  if (button == state->button && model == state->current && !state->mirror_stale)
    return;

  set_button (state, button);

  if (model != state->current) {
    g_set_object (&state->current, model);

    g_menu_remove_all (state->menubar);

    if (model) {
      GMenuItem *item = g_menu_item_new_submenu (app_label (), model);

      g_menu_item_set_attribute (item, ADW_GLOBAL_MENU_APP_MENU_ATTRIBUTE,
                                 "b", TRUE);
      g_menu_append_item (state->menubar, item);
      g_object_unref (item);
    }
  }

  mirror_actions (state);
}

static gboolean
update_idle_cb (gpointer data)
{
  State *state = data;

  state->idle_id = 0;
  update (state);

  return G_SOURCE_REMOVE;
}

static void
queue_update (State *state)
{
  if (state->idle_id)
    return;

  state->idle_id = g_idle_add (update_idle_cb, state);
}

static State *
get_state (GtkWindow *window)
{
  GtkApplication *app = gtk_window_get_application (window);

  if (!app)
    return NULL;

  return g_object_get_data (G_OBJECT (app), STATE_KEY);
}

static void
notify_is_active_cb (GtkWindow *window)
{
  State *state = get_state (window);

  if (!state || !gtk_window_is_active (window))
    return;

  if (state->window != window)
    g_set_weak_pointer (&state->window, window);

  queue_update (state);
}

static void
notify_focus_widget_cb (GtkWindow *window)
{
  State *state = get_state (window);

  if (state && state->window == window)
    queue_update (state);
}

static void
export_actions (State          *state,
                GtkApplication *app)
{
  GDBusConnection *connection = g_application_get_dbus_connection (G_APPLICATION (app));
  const char *object_path = g_application_get_dbus_object_path (G_APPLICATION (app));
  g_autofree char *path = NULL;

  if (!connection || !object_path)
    return;

  path = g_strconcat (object_path, "/menus/menubar", NULL);
  state->actions_id = g_dbus_connection_export_action_group (connection, path,
                                                              G_ACTION_GROUP (state->actions),
                                                              NULL);
  if (state->actions_id)
    state->connection = g_object_ref (connection);
}

static gboolean
shell_shows_menubar (GtkWindow *window)
{
  gboolean shows = FALSE;

  g_object_get (gtk_widget_get_settings (GTK_WIDGET (window)),
                "gtk-shell-shows-menubar", &shows,
                NULL);

  return shows;
}

/*
 * Called from the window's realize, before chaining up: GTK reads the
 * application menubar path while realizing.
 */
void
adw_global_menu_attach (GtkWindow *window)
{
  GtkApplication *app;
  State *state;

  g_return_if_fail (GTK_IS_WINDOW (window));

  app = gtk_window_get_application (window);
  if (!app)
    return;

  if (g_getenv ("ADW_DISABLE_GLOBAL_MENU"))
    return;

  if (!shell_shows_menubar (window))
    return;

  state = g_object_get_data (G_OBJECT (app), STATE_KEY);

  if (!state) {
    if (gtk_application_get_menubar (app))
      return;

    state = g_new0 (State, 1);
    state->menubar = g_menu_new ();
    state->actions = g_simple_action_group_new ();
    state->watched = g_ptr_array_new_with_free_func (g_object_unref);
    g_object_set_data_full (G_OBJECT (app), STATE_KEY, state, state_free);

    gtk_application_set_menubar (app, G_MENU_MODEL (state->menubar));
    export_actions (state, app);
  }

  if (g_object_get_data (G_OBJECT (window), WINDOW_KEY))
    return;

  g_object_set_data (G_OBJECT (window), WINDOW_KEY, GINT_TO_POINTER (TRUE));

  g_signal_connect (window, "notify::is-active",
                    G_CALLBACK (notify_is_active_cb), NULL);
  g_signal_connect (window, "notify::focus-widget",
                    G_CALLBACK (notify_focus_widget_cb), NULL);

  if (!state->window || gtk_window_is_active (window)) {
    g_set_weak_pointer (&state->window, window);
    queue_update (state);
  }
}

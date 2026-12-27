/* SPDX-License-Identifier: GPL-2.0-or-later */
/* thunar-peek - path bars for Thunar's split view (F3)
 *
 * Thunar splits the window itself but shows only one shared path. This gives
 * each pane its own bar by creating Thunar's own path buttons
 * (ThunarLocationButtons) once more, so looks, dropping files on a folder and
 * the context menu are the original ones.
 *
 * Only signals and properties are used, no internal functions. If something is
 * missing in another Thunar version, the split view simply stays as it is. */
#include "split.h"
#include <thunarx/thunarx.h>

#define INACTIVE "split-view-inactive-pane"      /* set by Thunar on the inactive pane */

typedef struct
{
  GtkWidget *box, *bar, *notebook;
  GBinding  *binding;              /* folder of the current tab -> bar */
} Pane;

static GQuark
pane_quark (void)
{
  return g_quark_from_static_string ("thunar-peek-pane");
}

static GtkWidget *
thunar_window_of (GtkWidget *w)
{
  GType t = g_type_from_name ("ThunarWindow");
  return t ? gtk_widget_get_ancestor (w, t) : NULL;
}

/* ---------- active pane ---------- */

static GtkWidget *
focused_notebook (GtkWindow *win)
{
  GtkWidget *focus = gtk_window_get_focus (win);
  return !focus ? NULL : GTK_IS_NOTEBOOK (focus) ? focus : gtk_widget_get_ancestor (focus, GTK_TYPE_NOTEBOOK);
}

static GtkWidget *
other_notebook (GtkWidget *notebook)
{
  GtkWidget *box = gtk_widget_get_parent (notebook);
  GtkWidget *paned = box ? gtk_widget_get_parent (box) : NULL;
  GtkWidget *other;
  Pane      *p;

  if (!paned || !GTK_IS_PANED (paned))
    return NULL;
  other = gtk_paned_get_child1 (GTK_PANED (paned));
  if (other == box)
    other = gtk_paned_get_child2 (GTK_PANED (paned));
  p = other ? g_object_get_qdata (G_OBJECT (other), pane_quark ()) : NULL;
  return p ? p->notebook : NULL;
}

/* Thunar 4.20 puts a style class on the inactive pane. 4.18 has no reliable
 * marker, so the pane that had the keyboard focus last counts as active. */
static gboolean
is_active (GtkWidget *notebook)
{
  GtkWidget *other = other_notebook (notebook);
  GtkWidget *win = gtk_widget_get_toplevel (notebook);
  GtkWidget *last;

  if (gtk_style_context_has_class (gtk_widget_get_style_context (notebook), INACTIVE))
    return FALSE;
  if (!other || gtk_style_context_has_class (gtk_widget_get_style_context (other), INACTIVE))
    return TRUE;
  last = g_object_get_data (G_OBJECT (win), "thunar-peek-last");      /* only compared, never used */
  return last ? last == notebook : notebook == focused_notebook (GTK_WINDOW (win));
}

static void
send_press (GtkWidget *w, guint button)
{
  gboolean  handled;
  GdkEvent *ev;

  if (!w || !gtk_widget_get_window (w))
    return;
  ev = gdk_event_new (GDK_BUTTON_PRESS);
  ev->button.window = g_object_ref (GTK_IS_TREE_VIEW (w) ? gtk_tree_view_get_bin_window (GTK_TREE_VIEW (w))
                                                         : gtk_widget_get_window (w));
  ev->button.button = button;
  ev->button.x = ev->button.y = -1;
  ev->button.time = gtk_get_current_event_time ();
  gdk_event_set_device (ev, gdk_seat_get_pointer (gdk_display_get_default_seat (gtk_widget_get_display (w))));
  g_signal_emit_by_name (w, "button-press-event", ev, &handled);
  gdk_event_free (ev);
}

/* Thunar has no public call for this, but switches on a mouse press: 4.20 on
 * the tab bar, 4.18 only inside the file view. The latter gets a button that
 * does not exist, so nothing else reacts to it. */
static void
activate_pane (GtkWidget *notebook)
{
  GtkNotebook *nb = GTK_NOTEBOOK (notebook);
  GtkWidget   *page;

  if (is_active (notebook))
    return;
  send_press (notebook, 1);
  if (is_active (notebook))
    return;
  page = gtk_notebook_get_nth_page (nb, gtk_notebook_get_current_page (nb));
  if (!page || !GTK_IS_BIN (page))
    return;
  page = gtk_bin_get_child (GTK_BIN (page));
  send_press (page, 99);
  gtk_widget_grab_focus (page);
}

static void
show_active (Pane *p)
{
  gtk_widget_set_opacity (p->bar, is_active (p->notebook) ? 1.0 : 0.5);
}

/* Trigger a Thunar action through its shortcut, whatever that is set to */
gboolean
split_activate_action (GtkWidget *view, const char *accel_path)
{
  GtkAccelKey key;

  return gtk_accel_map_lookup_entry (accel_path, &key) && key.accel_key
         && gtk_accel_groups_activate (G_OBJECT (gtk_widget_get_toplevel (view)), key.accel_key, key.accel_mods);
}

/* ---------- bar ---------- */

static GtkWidget *
current_page (Pane *p)
{
  GtkNotebook *nb = GTK_NOTEBOOK (p->notebook);
  return gtk_notebook_get_nth_page (nb, gtk_notebook_get_current_page (nb));
}

static void
bar_change_directory (GtkWidget *bar, GObject *directory, Pane *p)
{
  GtkWidget *page;

  if (!directory)
    return;
  g_object_ref (directory);
  activate_pane (p->notebook);
  if ((page = current_page (p)))
    g_signal_emit_by_name (page, "change-directory", directory);
  g_object_unref (directory);
}

static void
bar_open_new_tab (GtkWidget *bar, GObject *directory, Pane *p)
{
  GtkWidget *page;

  activate_pane (p->notebook);
  if (directory && (page = current_page (p)))
    g_signal_emit_by_name (page, "open-new-tab", directory);
}

/* Click on the empty area: type a path in the toolbar (like Ctrl+L) */
static void
bar_entry_requested (GtkWidget *bar, const char *text, Pane *p)
{
  activate_pane (p->notebook);
  split_activate_action (bar, "<Actions>/ThunarWindow/open-location");
}

static void
follow_page (Pane *p, GtkWidget *page)
{
  if (p->binding)
    {
      g_binding_unbind (p->binding);
      g_clear_object (&p->binding);
    }
  if (page && g_object_class_find_property (G_OBJECT_GET_CLASS (page), "current-directory"))
    p->binding = g_object_ref (g_object_bind_property (page, "current-directory", p->bar, "current-directory",
                                                       G_BINDING_SYNC_CREATE));
}

static void
pane_switch_page (GtkNotebook *nb, GtkWidget *page, guint n, Pane *p)
{
  follow_page (p, page);
}

static void
pane_free (Pane *p)
{
  g_clear_object (&p->binding);
  g_free (p);
}

/* ---------- setup ---------- */

static void
focus_changed (GtkWindow *win, GtkWidget *focus, GtkWidget *box)
{
  GtkWidget *nb = focused_notebook (win);
  if (nb)
    g_object_set_data (G_OBJECT (win), "thunar-peek-last", nb);
  show_active (g_object_get_qdata (G_OBJECT (box), pane_quark ()));
}

static void
show_bars (GtkPaned *paned)
{
  GtkWidget *c[2] = { gtk_paned_get_child1 (paned), gtk_paned_get_child2 (paned) };

  for (int i = 0; i < 2; i++)
    {
      Pane *p = c[i] ? g_object_get_qdata (G_OBJECT (c[i]), pane_quark ()) : NULL;
      if (p)
        gtk_widget_set_visible (p->bar, c[0] && c[1]);
    }
}

/* Thunar closes a pane by destroying its notebook. The empty box has to go at
 * once, otherwise its place is taken the next time the view is split. */
static void
box_removed (GtkContainer *box, GtkWidget *child, Pane *p)
{
  GtkWidget *paned;

  if (child != p->notebook)
    return;
  g_signal_handlers_disconnect_by_data (p->notebook, p);
  g_signal_handlers_disconnect_by_func (box, box_removed, p);
  if (gtk_widget_in_destruction (GTK_WIDGET (box)))
    return;
  paned = gtk_widget_get_parent (GTK_WIDGET (box));
  gtk_widget_destroy (GTK_WIDGET (box));
  if (GTK_IS_PANED (paned) && !gtk_widget_in_destruction (paned))
    show_bars (GTK_PANED (paned));
}

static void
wrap (GtkPaned *paned, GtkWidget *notebook, gboolean first)
{
  Pane *p = g_new0 (Pane, 1);

  p->notebook = notebook;
  p->bar = g_object_new (g_type_from_name ("ThunarLocationButtons"), NULL);
  gtk_widget_set_hexpand (p->bar, TRUE);
  gtk_widget_set_margin_start (p->bar, 4);
  gtk_widget_set_margin_end (p->bar, 4);
  gtk_widget_set_margin_top (p->bar, 3);
  gtk_widget_set_margin_bottom (p->bar, 3);
  p->box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  g_object_set_qdata_full (G_OBJECT (p->box), pane_quark (), p, (GDestroyNotify) pane_free);
  gtk_box_pack_start (GTK_BOX (p->box), p->bar, FALSE, FALSE, 0);

  g_object_ref (notebook);
  gtk_container_remove (GTK_CONTAINER (paned), notebook);
  gtk_box_pack_start (GTK_BOX (p->box), notebook, TRUE, TRUE, 0);
  g_object_unref (notebook);
  if (first)
    gtk_paned_pack1 (paned, p->box, TRUE, FALSE);
  else
    gtk_paned_pack2 (paned, p->box, TRUE, FALSE);
  gtk_widget_show (p->box);

  follow_page (p, current_page (p));
  show_active (p);
  g_signal_connect (p->bar, "change-directory", G_CALLBACK (bar_change_directory), p);
  g_signal_connect (p->bar, "open-new-tab", G_CALLBACK (bar_open_new_tab), p);
  g_signal_connect (notebook, "switch-page", G_CALLBACK (pane_switch_page), p);
  g_signal_connect (p->bar, "entry-requested", G_CALLBACK (bar_entry_requested), p);
  /* Thunar always moves the focus when switching panes */
  g_signal_connect_object (thunar_window_of (notebook), "set-focus", G_CALLBACK (focus_changed), p->box, G_CONNECT_AFTER);
  g_signal_connect (p->box, "remove", G_CALLBACK (box_removed), p);
}

static gboolean
setup (gpointer data)
{
  GWeakRef  *ref = data;
  GtkWidget *notebook = g_weak_ref_get (ref);
  GtkWidget *win, *paned, *focus;
  GType      bar = g_type_from_name ("ThunarLocationButtons");
  int        pos;

  if (!notebook)
    return G_SOURCE_REMOVE;
  paned = gtk_widget_get_parent (notebook);
  if (paned && GTK_IS_BOX (paned))
    paned = gtk_widget_get_parent (paned);
  win = thunar_window_of (notebook);
  if (bar)
    g_type_class_ref (bar);        /* signals and properties are not registered before that */
  if (win && !gtk_widget_in_destruction (win) && paned && GTK_IS_PANED (paned) && bar
      && g_signal_lookup ("change-directory", bar) && g_signal_lookup ("entry-requested", bar)
      && g_object_class_find_property (g_type_class_peek (bar), "current-directory")
      && gtk_paned_get_child1 (GTK_PANED (paned)) && gtk_paned_get_child2 (GTK_PANED (paned)))
    {
      focus = gtk_window_get_focus (GTK_WINDOW (win));
      pos = gtk_paned_get_position (GTK_PANED (paned));
      for (int first = 1; first >= 0; first--)
        {
          GtkWidget *c = first ? gtk_paned_get_child1 (GTK_PANED (paned)) : gtk_paned_get_child2 (GTK_PANED (paned));
          if (GTK_IS_NOTEBOOK (c))
            wrap (GTK_PANED (paned), c, first);
        }
      show_bars (GTK_PANED (paned));
      gtk_paned_set_position (GTK_PANED (paned), pos);
      if (focus && gtk_window_get_focus (GTK_WINDOW (win)) != focus)
        gtk_widget_grab_focus (focus);
    }
  g_object_unref (notebook);
  return G_SOURCE_REMOVE;
}

static void
weak_free (gpointer ref)
{
  g_weak_ref_clear (ref);
  g_free (ref);
}

/* Every inserted tab emits "switch-page", and so does a new pane */
static gboolean
notebook_hook (GSignalInvocationHint *hint, guint n, const GValue *values, gpointer data)
{
  GtkWidget *nb = g_value_get_object (&values[0]);
  GtkWidget *parent = gtk_widget_get_parent (nb);

  if (parent && GTK_IS_PANED (parent) && thunar_window_of (nb))
    {
      GWeakRef *ref = g_new0 (GWeakRef, 1);
      g_weak_ref_init (ref, nb);
      g_idle_add_full (G_PRIORITY_HIGH, setup, ref, weak_free);   /* before the first draw */
    }
  return TRUE;
}

void
split_init (void)
{
  g_type_class_unref (g_type_class_ref (GTK_TYPE_NOTEBOOK));
  g_signal_add_emission_hook (g_signal_lookup ("switch-page", GTK_TYPE_NOTEBOOK), 0, notebook_hook, NULL, NULL);
}

static Pane *
other_pane (GtkWidget *view)
{
  GtkWidget *nb = gtk_widget_get_ancestor (view, GTK_TYPE_NOTEBOOK);
  GtkWidget *box = nb ? gtk_widget_get_parent (nb) : NULL;
  GtkWidget *paned = box ? gtk_widget_get_parent (box) : NULL;
  GtkWidget *other;

  if (!paned || !GTK_IS_PANED (paned))
    return NULL;
  other = gtk_paned_get_child1 (GTK_PANED (paned));
  if (other == box)
    other = gtk_paned_get_child2 (GTK_PANED (paned));
  return other ? g_object_get_qdata (G_OBJECT (other), pane_quark ()) : NULL;
}

/* Tab: switch to the other pane. FALSE if the window is not split. */
gboolean
split_switch (GtkWidget *view)
{
  Pane *p = other_pane (view);

  if (p)
    activate_pane (p->notebook);
  return p != NULL;
}

GFile *
split_other_directory (GtkWidget *view)
{
  Pane      *p = other_pane (view);
  GtkWidget *page = p ? current_page (p) : NULL;
  GObject   *dir = NULL;
  GFile     *file = NULL;

  if (page)
    g_object_get (page, "current-directory", &dir, NULL);
  if (dir)
    {
      file = thunarx_file_info_get_location (THUNARX_FILE_INFO (dir));
      g_object_unref (dir);
    }
  return file;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/* thunar-peek - Thunar plugin
 *
 * Runs inside Thunar and does only three things for the preview
 * (the path bars of the split view are in split.c):
 *   - catch the space bar in the file view,
 *   - tell the preview process which file is selected,
 *   - close the preview when Thunar loses the focus.
 * Everything that reads files happens in the separate process "thunar-peek".
 * If that one crashes on a broken file, Thunar keeps running.
 */
#define _GNU_SOURCE
#include "jump.h"
#include "split.h"
#include <gtk/gtk.h>
#include <glib-unix.h>
#include <gmodule.h>
#include <thunarx/thunarx.h>
#include <sys/socket.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#ifndef PEEK_BIN
#define PEEK_BIN "/usr/bin/thunar-peek"
#endif
#define TICK_MS 50

static int        sock = -1;      /* connection to the preview process */
static guint      sock_watch;
static gboolean   is_open;
static GtkWindow *peek_window;    /* Thunar window the preview belongs to */
static char      *shown_uri;
static guint      tick_id;
static int        inactive_ticks, empty_ticks;
static gboolean   space_down;
static guint      fkey_down;      /* held F key: do not copy repeatedly */
static guint32    fkey_time;
static gint64     child_started;

G_MODULE_EXPORT void thunar_extension_initialize (ThunarxProviderPlugin *plugin);
G_MODULE_EXPORT void thunar_extension_shutdown (void);
G_MODULE_EXPORT void thunar_extension_list_types (const GType **types, gint *n_types);

/* ---------- reading the selection ---------- */

static GtkWidget *
focused_file_view (GtkWindow *win)
{
  GtkWidget *w = gtk_window_get_focus (win);
  GType      standard = g_type_from_name ("ThunarStandardView");

  /* leave the side pane, location entry, renaming etc. alone */
  if (!w || !standard || GTK_IS_EDITABLE (w) || !gtk_widget_get_ancestor (w, standard))
    return NULL;
  return g_object_class_find_property (G_OBJECT_GET_CLASS (w), "model") ? w : NULL;
}

static GList *
selected_paths (GtkWidget *view)
{
  typedef GList *(*GetSelected) (gpointer);
  static GModule *self;
  const char *symbols[] = { "exo_icon_view_get_selected_items", "xfce_icon_view_get_selected_items" };
  const char *types[] = { "ExoIconView", "XfceIconView" };

  if (GTK_IS_TREE_VIEW (view))
    return gtk_tree_selection_get_selected_rows (gtk_tree_view_get_selection (GTK_TREE_VIEW (view)), NULL);
  if (!self)
    self = g_module_open (NULL, 0);
  for (guint i = 0; i < G_N_ELEMENTS (types); i++)
    {
      GType       t = g_type_from_name (types[i]);
      gpointer    get = NULL;
      if (t && g_type_is_a (G_OBJECT_TYPE (view), t) && g_module_symbol (self, symbols[i], &get) && get)
        return ((GetSelected) get) (view);
    }
  return NULL;
}

/* file in a row of the model (or NULL) */
static GObject *
file_at (GtkTreeModel *model, GtkTreePath *path)
{
  GObject    *file = NULL;
  GtkTreeIter iter;

  if (gtk_tree_model_get_iter (model, &iter, path))
    for (int c = 0; c < gtk_tree_model_get_n_columns (model) && !file; c++)
      if (g_type_is_a (gtk_tree_model_get_column_type (model, c), THUNARX_TYPE_FILE_INFO))
        gtk_tree_model_get (model, &iter, c, &file, -1);
  return file;
}

/* URI of the first selected file (or NULL) */
static char *
selected_uri (GtkWidget *view, guint *count)
{
  GtkTreeModel *model = NULL;
  GList        *paths = g_list_sort (selected_paths (view), (GCompareFunc) gtk_tree_path_compare);
  GObject      *file = NULL;
  char         *uri = NULL;

  *count = g_list_length (paths);
  g_object_get (view, "model", &model, NULL);
  if (model && paths)
    file = file_at (model, paths->data);
  if (file)
    uri = thunarx_file_info_get_uri (THUNARX_FILE_INFO (file));
  g_clear_object (&file);
  g_clear_object (&model);
  g_list_free_full (paths, (GDestroyNotify) gtk_tree_path_free);
  return uri;
}

/* all selected files as GFile */
static GList *
selected_files (GtkWidget *view)
{
  GtkTreeModel *model = NULL;
  GList        *paths = g_list_sort (selected_paths (view), (GCompareFunc) gtk_tree_path_compare);
  GList        *files = NULL;

  g_object_get (view, "model", &model, NULL);
  for (GList *l = paths; model && l; l = l->next)
    {
      GObject *file = file_at (model, l->data);
      if (file)
        {
          files = g_list_prepend (files, thunarx_file_info_get_location (THUNARX_FILE_INFO (file)));
          g_object_unref (file);
        }
    }
  g_clear_object (&model);
  g_list_free_full (paths, (GDestroyNotify) gtk_tree_path_free);
  return g_list_reverse (files);
}

/* ---------- F5 / F6: copy / move to the other pane ---------- */

static void
show_error (GtkWindow *win, const char *text)
{
  GtkWidget *d = gtk_message_dialog_new (win, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_INFO,
                                         GTK_BUTTONS_CLOSE, "%s", text);
  g_signal_connect (d, "response", G_CALLBACK (gtk_widget_destroy), NULL);
  gtk_widget_show (d);
}

static void
dbus_transfer_done (GObject *src, GAsyncResult *res, gpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) v = g_dbus_connection_call_finish (G_DBUS_CONNECTION (src), res, &error);
  if (!v)
    show_error (NULL, error->message);
}

static void
transfer (GtkWindow *win, GList *files, GFile *target, gboolean move)
{
  /* Thunar's public interface: with progress dialog and a question when names
   * collide, but without an entry in the undo list. The internal function that
   * could do that is not available to plugins. */
  g_autoptr (GDBusConnection) bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
  g_autofree char *to = g_file_get_uri (target);
  GVariantBuilder  from;
  if (!bus)
    return;
  g_variant_builder_init (&from, G_VARIANT_TYPE ("as"));
  for (GList *l = files; l; l = l->next)
    g_variant_builder_add_value (&from, g_variant_new_take_string (g_file_get_uri (l->data)));
  g_dbus_connection_call (bus, "org.xfce.FileManager", "/org/xfce/FileManager", "org.xfce.FileManager",
                          move ? "MoveInto" : "CopyInto", g_variant_new ("(sassss)", "", &from, to, "", ""),
                          NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, dbus_transfer_done, NULL);
}

/* FALSE: the window is not split, let Thunar handle the key itself */
static gboolean
transfer_selection (GtkWindow *win, GtkWidget *view, gboolean move)
{
  g_autoptr (GFile) target = split_other_directory (view);
  GList *files;

  if (!target)
    return FALSE;
  files = selected_files (view);
  if (!files)
    gtk_widget_error_bell (view);
  else
    {
      g_autoptr (GFile) parent = g_file_get_parent (files->data);
      if (parent && g_file_equal (parent, target))
        show_error (win, g_str_has_prefix (g_get_language_names ()[0], "de")
                           ? "Beide Hälften zeigen denselben Ordner." : "Both panes show the same folder.");
      else
        transfer (win, files, target, move);
    }
  g_list_free_full (files, g_object_unref);
  return TRUE;
}

/* ---------- preview process ---------- */

static void
forget_open (void)
{
  is_open = FALSE;
  g_clear_handle_id (&tick_id, g_source_remove);
  g_clear_pointer (&shown_uri, g_free);
  if (peek_window)
    g_object_remove_weak_pointer (G_OBJECT (peek_window), (gpointer *) &peek_window);
  peek_window = NULL;
}

static void
drop_child (void)
{
  g_clear_handle_id (&sock_watch, g_source_remove);
  if (sock >= 0)
    close (sock);
  sock = -1;
  forget_open ();
}

static gboolean prewarm (gpointer data);

static gboolean
child_event (gint fd, GIOCondition cond, gpointer data)
{
  char    buf[64];
  ssize_t n = recv (fd, buf, sizeof buf, MSG_DONTWAIT);

  if (n > 0)               /* the only message: "closed" (Close/Open was clicked) */
    forget_open ();
  else if (n == 0 || (errno != EAGAIN && errno != EINTR))
    {
      sock_watch = 0;
      drop_child ();
      if (g_get_monotonic_time () - child_started > 30 * G_USEC_PER_SEC)
        g_timeout_add_full (G_PRIORITY_LOW, 1000, prewarm, NULL, NULL);
      return G_SOURCE_REMOVE;
    }
  return G_SOURCE_CONTINUE;
}

static gboolean
ensure_child (void)
{
  const char *bin = g_getenv ("THUNAR_PEEK_BIN");
  int         sv[2];

  if (sock >= 0)
    return TRUE;
  if (socketpair (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0)
    return FALSE;

  GError *error = NULL;
  g_autoptr (GSubprocessLauncher) l = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_NONE);
  g_subprocess_launcher_take_stdin_fd (l, sv[1]);
  g_autoptr (GSubprocess) p = g_subprocess_launcher_spawn (l, &error, bin ? bin : PEEK_BIN, "--server", NULL);
  if (!p)
    {
      g_warning ("thunar-peek: %s", error->message);
      g_error_free (error);
      close (sv[0]);
      return FALSE;
    }
  sock = sv[0];
  child_started = g_get_monotonic_time ();
  sock_watch = g_unix_fd_add (sock, G_IO_IN | G_IO_HUP | G_IO_ERR, child_event, NULL);
  return TRUE;
}

static gboolean
send_line (const char *line)
{
  size_t len = strlen (line);
  /* MSG_NOSIGNAL: a dead preview process must not take Thunar down */
  if (sock >= 0 && send (sock, line, len, MSG_NOSIGNAL | MSG_DONTWAIT) == (ssize_t) len)
    return TRUE;
  drop_child ();
  return FALSE;
}

static gboolean
send_show (GtkWindow *win, const char *uri, guint count)
{
  GdkRectangle g = { 0, 0, 0, 0 };
  GdkWindow   *gw = gtk_widget_get_window (GTK_WIDGET (win));
  GdkMonitor  *m = gw ? gdk_display_get_monitor_at_window (gdk_window_get_display (gw), gw) : NULL;

  if (m)
    gdk_monitor_get_geometry (m, &g);
  g_autofree char *line = g_strdup_printf ("show %d %d %u %s\n", g.x, g.y, count, uri);
  return send_line (line);
}

/* ---------- open, close, follow ---------- */

static void
peek_hide (void)
{
  send_line ("hide\n");
  forget_open ();
}

static gboolean
tick (gpointer data)
{
  GtkWidget *view;
  guint      count;

  if (!peek_window || (!gtk_window_is_active (peek_window) && ++inactive_ticks >= 3))
    {
      tick_id = 0;
      peek_hide ();
      return G_SOURCE_REMOVE;
    }
  if (!gtk_window_is_active (peek_window))
    return G_SOURCE_CONTINUE;
  inactive_ticks = 0;

  view = focused_file_view (peek_window);
  g_autofree char *uri = view ? selected_uri (view, &count) : NULL;
  if (!uri)
    {
      if (++empty_ticks < 10)   /* nothing is selected right after deleting or changing folders */
        return G_SOURCE_CONTINUE;
      tick_id = 0;
      peek_hide ();
      return G_SOURCE_REMOVE;
    }
  empty_ticks = 0;
  if (g_strcmp0 (uri, shown_uri) != 0)
    {
      g_free (shown_uri);
      shown_uri = g_strdup (uri);
      if (!send_show (peek_window, uri, count))
        return G_SOURCE_REMOVE;
    }
  return G_SOURCE_CONTINUE;
}

static gboolean
peek_show (GtkWindow *win, GtkWidget *view)
{
  guint            count;
  g_autofree char *uri = selected_uri (view, &count);

  if (!uri)
    return TRUE;       /* nothing selected: swallow the space bar anyway */
  /* second try in case the process has died in the meantime */
  if (!((ensure_child () && send_show (win, uri, count)) || (ensure_child () && send_show (win, uri, count))))
    return FALSE;
  is_open = TRUE;
  inactive_ticks = empty_ticks = 0;
  shown_uri = g_steal_pointer (&uri);
  peek_window = win;
  g_object_add_weak_pointer (G_OBJECT (win), (gpointer *) &peek_window);
  tick_id = g_timeout_add (TICK_MS, tick, NULL);
  return TRUE;
}

G_GNUC_BEGIN_IGNORE_DEPRECATIONS
/* The snooper sees keys before Thunar handles them. This is the only way to keep
 * the space bar from opening the file. */
static gint
snoop_key (GtkWidget *grab, GdkEventKey *ev, gpointer data)
{
  gboolean   space = ev->keyval == GDK_KEY_space;
  GtkWidget *view;

  if (ev->type == GDK_KEY_RELEASE)
    {
      if (space && space_down)
        {
          space_down = FALSE;
          return TRUE;
        }
      if (fkey_down && ev->keyval == fkey_down)
        {
          fkey_down = 0;
          return TRUE;
        }
      return FALSE;
    }
  if (ev->type == GDK_KEY_PRESS && jump_is_open (gtk_widget_get_toplevel (grab)))
    {
      if (!ev->is_modifier)
        jump_key (ev);
      return TRUE;
    }
  if (ev->type == GDK_KEY_PRESS && gdk_keyval_to_lower (ev->keyval) == GDK_KEY_g
      && (ev->state & gtk_accelerator_get_default_mod_mask ()) == GDK_CONTROL_MASK
      && g_strcmp0 (G_OBJECT_TYPE_NAME (grab), "ThunarWindow") == 0)
    {
      if (is_open)
        peek_hide ();
      jump_open (GTK_WINDOW (grab));
      return TRUE;
    }
  if (ev->type == GDK_KEY_PRESS && ev->keyval == GDK_KEY_Tab
      && !(ev->state & gtk_accelerator_get_default_mod_mask ())
      && g_strcmp0 (G_OBJECT_TYPE_NAME (grab), "ThunarWindow") == 0
      && (view = focused_file_view (GTK_WINDOW (grab))))
    return split_switch (view);
  if (ev->type == GDK_KEY_PRESS && ev->keyval >= GDK_KEY_F5 && ev->keyval <= GDK_KEY_F7
      && !(ev->state & gtk_accelerator_get_default_mod_mask ())
      && g_strcmp0 (G_OBJECT_TYPE_NAME (grab), "ThunarWindow") == 0
      && (view = focused_file_view (GTK_WINDOW (grab))))
    {
      if (ev->keyval == GDK_KEY_F7)
        return split_activate_action (view, "<Actions>/ThunarStandardView/create-folder");
      /* Key repeat while held; after a pause of 1 s it counts as a new press,
       * in case the release went to another window */
      if (fkey_down == ev->keyval && ev->time - fkey_time < 1000)
        {
          fkey_time = ev->time;
          return TRUE;
        }
      if (!transfer_selection (GTK_WINDOW (grab), view, ev->keyval == GDK_KEY_F6))
        return FALSE;
      fkey_down = ev->keyval;
      fkey_time = ev->time;
      return TRUE;
    }
  if (ev->type != GDK_KEY_PRESS || !(space || is_open))
    return FALSE;
  if (g_strcmp0 (G_OBJECT_TYPE_NAME (grab), "ThunarWindow") != 0)
    return FALSE;
  if (ev->state & gtk_accelerator_get_default_mod_mask ())
    return FALSE;

  if (is_open && ev->keyval == GDK_KEY_Escape)
    {
      peek_hide ();
      return TRUE;
    }
  if (is_open && (ev->keyval == GDK_KEY_Return || ev->keyval == GDK_KEY_KP_Enter))
    {
      peek_hide ();          /* Enter opens the file as usual */
      return FALSE;
    }
  if (!space || !(view = focused_file_view (GTK_WINDOW (grab))))
    return FALSE;
  if (space_down)            /* key repeat while held */
    return TRUE;
  if (is_open)
    peek_hide ();
  else if (!peek_show (GTK_WINDOW (grab), view))
    return FALSE;
  space_down = TRUE;
  return TRUE;
}

static gboolean
prewarm (gpointer data)
{
  ensure_child ();
  return G_SOURCE_REMOVE;
}

void
thunar_extension_initialize (ThunarxProviderPlugin *plugin)
{
  thunarx_provider_plugin_set_resident (plugin, TRUE);
  gtk_key_snooper_install (snoop_key, NULL);
  split_init ();
  g_timeout_add_full (G_PRIORITY_LOW, 400, prewarm, NULL, NULL);
}
G_GNUC_END_IGNORE_DEPRECATIONS

void thunar_extension_shutdown (void) {}

void
thunar_extension_list_types (const GType **types, gint *n_types)
{
  static GType none[1];
  *types = none;
  *n_types = 0;
}

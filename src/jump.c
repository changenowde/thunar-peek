/* SPDX-License-Identifier: GPL-2.0-or-later */
/* thunar-peek - jump to favorite folders with one letter (Ctrl+G)
 *
 * Shows the bookmarks of the side pane plus own folders, each with a letter.
 * Everything is kept in ~/.config/thunar-peek/folders.conf:
 *
 *   [folders]     letter=path, added with "+" or by hand
 *   [bookmarks]   letter=path, given to side pane bookmarks so they never change
 *   [hidden]      side pane bookmarks that were deleted from the list
 */
#include "jump.h"
#include "split.h"
#include <thunarx/thunarx.h>
#include <string.h>

#define T(de, en) (g_str_has_prefix (g_get_language_names ()[0], "de") ? (de) : (en))
#define KEYS "abcdefghijklmnopqrstuvwxyz0123456789"

typedef struct { char key; char *uri, *name; gboolean own; } Entry;
typedef enum { LIST, ADD, REMOVE } Mode;

static GtkWidget *popover, *list, *title;
static GtkWindow *window;
static GPtrArray *entries;
static Mode       mode;

/* ---------- file ---------- */

static void
entry_free (gpointer data)
{
  Entry *e = data;
  g_free (e->uri);
  g_free (e->name);
  g_free (e);
}

static char *
config_path (void)
{
  return g_build_filename (g_get_user_config_dir (), "thunar-peek", "folders.conf", NULL);
}

/* the file holds plain paths where possible, "~/..." and URIs work too */
static char *
to_uri (const char *text)
{
  g_autofree char  *path = NULL;
  g_autoptr (GFile) f = NULL;

  if (text[0] == '~' && (text[1] == '/' || !text[1]))
    path = g_build_filename (g_get_home_dir (), text + 1, NULL);
  f = path || text[0] == '/' ? g_file_new_for_path (path ? path : text) : g_file_new_for_uri (text);
  return g_file_get_uri (f);
}

static char *
to_text (const char *uri)
{
  g_autoptr (GFile) f = g_file_new_for_uri (uri);
  char *path = g_file_is_native (f) ? g_file_get_path (f) : NULL;
  return path && g_utf8_validate (path, -1, NULL) ? path : (g_free (path), g_strdup (uri));
}

static char *
default_name (const char *uri)
{
  g_autoptr (GFile) f = g_file_new_for_uri (uri);
  g_autofree char  *base = g_file_get_basename (f);
  return base ? g_filename_display_name (base) : g_strdup (uri);
}

static GKeyFile *
load_file (void)
{
  GKeyFile        *kf = g_key_file_new ();
  g_autofree char *path = config_path ();
  g_key_file_load_from_file (kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
  return kf;
}

static void
save_file (GKeyFile *kf)
{
  g_autofree char  *path = config_path ();
  g_autofree char  *dir = g_path_get_dirname (path);
  g_autoptr (GError) error = NULL;

  g_mkdir_with_parents (dir, 0700);
  if (!g_key_file_save_to_file (kf, path, &error))
    g_warning ("thunar-peek: %s", error->message);
}

static Entry *
find_key (char key)
{
  for (guint i = 0; i < entries->len; i++)
    if (((Entry *) entries->pdata[i])->key == key)
      return entries->pdata[i];
  return NULL;
}

static Entry *
find_uri (const char *uri)
{
  for (guint i = 0; i < entries->len; i++)
    if (!strcmp (((Entry *) entries->pdata[i])->uri, uri))
      return entries->pdata[i];
  return NULL;
}

static void
add_entry (char key, const char *uri, const char *name, gboolean own)
{
  Entry *e = g_new0 (Entry, 1);
  e->key = key;
  e->uri = g_strdup (uri);
  e->name = name && *name ? g_strdup (name) : default_name (uri);
  e->own = own;
  g_ptr_array_add (entries, e);
}

/* first free letter of the name, then any free one; 0 if all are taken */
static char
suggest_key (const char *name, const char *reserved)
{
  g_autofree char *ascii = g_str_to_ascii (name, NULL);
  g_autofree char *low = g_ascii_strdown (ascii, -1);

  for (int pass = 0; pass < 2; pass++)
    for (const char *p = pass ? KEYS : low; *p; p++)
      if (strchr (KEYS, *p) && !strchr (reserved, *p) && !find_key (*p))
        return *p;
  return 0;
}

static gboolean
in_list (char **v, const char *uri)
{
  for (; v && *v; v++)
    {
      g_autofree char *u = to_uri (*v);
      if (!strcmp (u, uri))
        return TRUE;
    }
  return FALSE;
}

static void
load_entries (void)
{
  g_autoptr (GKeyFile) kf = load_file ();
  g_auto (GStrv) own = g_key_file_get_keys (kf, "folders", NULL, NULL);
  g_auto (GStrv) given = g_key_file_get_keys (kf, "bookmarks", NULL, NULL);
  g_auto (GStrv) hidden = g_key_file_get_string_list (kf, "hidden", "folders", NULL, NULL);
  g_autoptr (GHashTable) letters = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GString) reserved = g_string_new (NULL);
  g_autofree char *marks = g_build_filename (g_get_user_config_dir (), "gtk-3.0", "bookmarks", NULL);
  g_autofree char *text = NULL;
  gboolean         changed = FALSE;

  g_ptr_array_set_size (entries, 0);
  for (char **k = own; k && *k; k++)
    {
      g_autofree char *v = g_key_file_get_string (kf, "folders", *k, NULL);
      char             key = g_ascii_tolower (**k);
      if (!v || !*v || strlen (*k) != 1 || !strchr (KEYS, key) || find_key (key))
        continue;
      g_autofree char *uri = to_uri (v);
      add_entry (key, uri, NULL, TRUE);
    }
  for (char **k = given; k && *k; k++)
    {
      g_autofree char *v = g_key_file_get_string (kf, "bookmarks", *k, NULL);
      if (!v || strlen (*k) != 1 || !strchr (KEYS, **k) || find_key (**k))
        continue;
      g_hash_table_insert (letters, to_uri (v), GINT_TO_POINTER (**k));
      g_string_append_c (reserved, **k);
    }

  if (!g_file_get_contents (marks, &text, NULL, NULL))
    {
      g_autofree char *old = g_build_filename (g_get_home_dir (), ".gtk-bookmarks", NULL);
      g_file_get_contents (old, &text, NULL, NULL);
    }
  g_auto (GStrv) lines = g_strsplit (text ? text : "", "\n", -1);
  g_autoptr (GString) used = g_string_new (NULL);
  for (char **l = lines; *l; l++)
    {
      char *name = strchr (g_strstrip (*l), ' ');
      if (name)
        *name++ = '\0';
      if (!**l)
        continue;
      g_autofree char *uri = to_uri (*l);          /* normalizes the URI */
      if (find_uri (uri) || in_list (hidden, uri))
        continue;
      g_autofree char *shown = name && *name ? g_strdup (name) : default_name (uri);
      char key = GPOINTER_TO_INT (g_hash_table_lookup (letters, uri));
      if (!key && (key = suggest_key (shown, reserved->str)))
        {
          char             k[2] = { key, 0 };
          g_autofree char *v = to_text (uri);
          g_key_file_set_string (kf, "bookmarks", k, v);
          changed = TRUE;
        }
      if (key)
        {
          add_entry (key, uri, shown, FALSE);
          g_string_append_c (used, key);
        }
    }
  /* forget letters of bookmarks that are gone from the side pane */
  for (char **k = given; k && *k; k++)
    if (strlen (*k) != 1 || !strchr (used->str, **k))
      {
        g_key_file_remove_key (kf, "bookmarks", *k, NULL);
        changed = TRUE;
      }
  if (changed)
    save_file (kf);
}

/* ---------- list ---------- */

static GtkWidget *
make_label (const char *text, const char *css_class, gboolean expand)
{
  GtkWidget *w = gtk_label_new (text);
  gtk_label_set_xalign (GTK_LABEL (w), 0);
  gtk_widget_set_hexpand (w, expand);
  if (css_class)
    gtk_style_context_add_class (gtk_widget_get_style_context (w), css_class);
  return w;
}

static void
set_title (Mode m, const char *text)
{
  mode = m;
  gtk_label_set_text (GTK_LABEL (title), text ? text : T ("Gehe zu ...", "Go to ..."));
}

static void
fill_list (void)
{
  const char *home = g_get_home_dir ();
  gsize       n = strlen (home);

  load_entries ();
  gtk_container_foreach (GTK_CONTAINER (list), (GtkCallback) gtk_widget_destroy, NULL);
  for (guint i = 0; i < entries->len; i++)
    {
      Entry           *e = entries->pdata[i];
      char             key[2] = { e->key, 0 };
      g_autofree char *full = to_text (e->uri);
      g_autofree char *path = g_str_has_prefix (full, home) && (full[n] == '/' || !full[n])
                                ? g_strconcat ("~", full + n, NULL) : g_strdup (full);
      GtkWidget       *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
      GtkWidget       *k = make_label (key, "peek-key", FALSE), *name = make_label (e->name, NULL, FALSE);
      GtkWidget       *p = make_label (path, "dim-label", TRUE);

      gtk_label_set_xalign (GTK_LABEL (k), .5);
      gtk_label_set_ellipsize (GTK_LABEL (name), PANGO_ELLIPSIZE_END);
      gtk_label_set_width_chars (GTK_LABEL (name), 16);
      gtk_label_set_max_width_chars (GTK_LABEL (name), 24);
      gtk_label_set_ellipsize (GTK_LABEL (p), PANGO_ELLIPSIZE_MIDDLE);
      gtk_label_set_max_width_chars (GTK_LABEL (p), 44);
      gtk_box_pack_start (GTK_BOX (box), k, FALSE, FALSE, 0);
      gtk_box_pack_start (GTK_BOX (box), name, FALSE, FALSE, 0);
      gtk_box_pack_start (GTK_BOX (box), p, TRUE, TRUE, 0);
      g_object_set (box, "margin", 4, NULL);
      gtk_container_add (GTK_CONTAINER (list), box);
    }
  if (!entries->len)
    {
      GtkWidget *l = make_label (T ("Noch keine Ordner. Mit + den aktuellen speichern.",
                                    "No folders yet. Press + to save the current one."), "dim-label", TRUE);
      g_object_set (l, "margin", 8, NULL);
      gtk_container_add (GTK_CONTAINER (list), l);
    }
  gtk_widget_show_all (list);
}

static void
forget (void)
{
  popover = list = title = NULL;
  window = NULL;
}

static gboolean
destroy_idle (gpointer p)
{
  gtk_widget_destroy (p);
  g_object_unref (p);
  return G_SOURCE_REMOVE;
}

static void
closed (GtkWidget *p, gpointer data)
{
  if (p == popover)
    forget ();
  g_idle_add_full (G_PRIORITY_LOW, destroy_idle, g_object_ref (p), NULL);
}

static void
gone (GtkWidget *p, gpointer data)     /* window closed while the list was open */
{
  if (p == popover)
    forget ();
}

/* forget it at once, so keys pressed while it fades out go to Thunar again */
static void
close_list (void)
{
  GtkWidget *p = popover;
  forget ();
  gtk_popover_popdown (GTK_POPOVER (p));
}

static void
go (Entry *e, gboolean other_pane)
{
  GtkWindow       *win = window;
  g_autofree char *uri = g_strdup (e->uri);
  g_autofree char *name = g_strdup (e->name);

  close_list ();
  if (!split_go (win, uri, other_pane))
    {
      GtkWidget *d = gtk_message_dialog_new (win, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_INFO,
                                             GTK_BUTTONS_CLOSE, T ("Der Ordner „%s“ ist nicht da.", "The folder “%s” is not available."), name);
      g_autofree char *path = to_text (uri);
      gtk_message_dialog_format_secondary_text (GTK_MESSAGE_DIALOG (d), "%s", path);
      g_signal_connect (d, "response", G_CALLBACK (gtk_widget_destroy), NULL);
      gtk_widget_show (d);
    }
}

static void
row_activated (GtkListBox *box, GtkListBoxRow *row, gpointer data)
{
  guint           i = gtk_list_box_row_get_index (row);
  GdkModifierType state = 0;

  gtk_get_current_event_state (&state);
  if (i < entries->len)
    go (entries->pdata[i], (state & GDK_SHIFT_MASK) != 0);
}

/* ---------- add and remove ---------- */

static void
add_current (char key)
{
  g_autofree char *uri = split_current_uri (window);
  Entry           *taken = find_key (key);
  char             k[2] = { key, 0 };

  if (!uri)
    return;
  if (taken && taken->own && strcmp (taken->uri, uri))
    {
      g_autofree char *msg = g_strdup_printf (T ("„%c“ gehört schon zu %s. Anderer Buchstabe:", "“%c” already belongs to %s. Another letter:"),
                                              key, taken->name);
      set_title (ADD, msg);
      return;
    }

  g_autoptr (GKeyFile) kf = load_file ();
  g_autofree char *path = to_text (uri);
  g_auto (GStrv) own = g_key_file_get_keys (kf, "folders", NULL, NULL);
  for (char **o = own; o && *o; o++)           /* the folder had another letter before */
    {
      g_autofree char *v = g_key_file_get_string (kf, "folders", *o, NULL);
      g_autofree char *u = v ? to_uri (v) : NULL;
      if (!g_strcmp0 (u, uri))
        g_key_file_remove_key (kf, "folders", *o, NULL);
    }
  g_key_file_remove_key (kf, "bookmarks", k, NULL);      /* that bookmark gets a new letter */
  g_key_file_set_string (kf, "folders", k, path);
  save_file (kf);
  fill_list ();
  set_title (LIST, NULL);
}

static void
remove_key (char key)
{
  Entry *e = find_key (key);
  char   k[2] = { key, 0 };

  if (!e)
    return;
  g_autoptr (GKeyFile) kf = load_file ();
  if (e->own)
    g_key_file_remove_key (kf, "folders", k, NULL);
  else
    {
      g_auto (GStrv) old = g_key_file_get_string_list (kf, "hidden", "folders", NULL, NULL);
      g_autoptr (GPtrArray) v = g_ptr_array_new ();
      g_autofree char *path = to_text (e->uri);
      for (char **o = old; o && *o; o++)
        g_ptr_array_add (v, *o);
      g_ptr_array_add (v, path);
      g_key_file_set_string_list (kf, "hidden", "folders", (const char *const *) v->pdata, v->len);
    }
  save_file (kf);
  fill_list ();
  set_title (LIST, NULL);
}

/* ---------- keys ---------- */

static void
move_selection (int by)
{
  GtkListBoxRow *row = gtk_list_box_get_selected_row (GTK_LIST_BOX (list));
  int            i = row ? gtk_list_box_row_get_index (row) + by : by > 0 ? 0 : (int) entries->len - 1;

  if (i >= 0 && i < (int) entries->len)
    {
      row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (list), i);
      gtk_list_box_select_row (GTK_LIST_BOX (list), row);
      gtk_widget_grab_focus (GTK_WIDGET (row));       /* scrolls it into view */
    }
}

/* the letter on the key without Shift or Caps Lock, so Shift+1 works on any layout */
static char
plain_key (GdkEventKey *ev)
{
  guint val = 0;
  gdk_keymap_translate_keyboard_state (gdk_keymap_get_for_display (gdk_window_get_display (ev->window)),
                                       ev->hardware_keycode, 0, ev->group, &val, NULL, NULL, NULL);
  gunichar c = g_unichar_tolower (gdk_keyval_to_unicode (val ? val : ev->keyval));
  return c && c < 128 && strchr (KEYS, c) ? (char) c : 0;
}

void
jump_key (GdkEventKey *ev)
{
  gboolean       ctrl = (ev->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK)) != 0;
  GtkListBoxRow *row;
  char           key;

  switch (ev->keyval)
    {
    case GDK_KEY_Escape:
      if (mode != LIST)
        set_title (LIST, NULL);
      else
        close_list ();
      return;
    case GDK_KEY_Down: case GDK_KEY_KP_Down: move_selection (1); return;
    case GDK_KEY_Up: case GDK_KEY_KP_Up: move_selection (-1); return;
    case GDK_KEY_Return: case GDK_KEY_KP_Enter:
      if (mode == LIST && (row = gtk_list_box_get_selected_row (GTK_LIST_BOX (list)))
          && gtk_list_box_row_get_index (row) < (int) entries->len)
        go (entries->pdata[gtk_list_box_row_get_index (row)], (ev->state & GDK_SHIFT_MASK) != 0);
      return;
    case GDK_KEY_plus: case GDK_KEY_KP_Add: case GDK_KEY_Insert:
      {
        g_autofree char *uri = split_current_uri (window);
        g_autofree char *name = uri ? default_name (uri) : NULL;
        g_autofree char *msg = name ? g_strdup_printf (T ("Buchstabe für „%s“:", "Letter for “%s”:"), name) : NULL;
        if (msg)
          set_title (ADD, msg);
      }
      return;
    case GDK_KEY_Delete: case GDK_KEY_KP_Delete:
      set_title (REMOVE, T ("Welchen Buchstaben löschen?", "Remove which letter?"));
      return;
    }

  key = plain_key (ev);
  if (ctrl)
    {
      if (key == 'g')             /* Ctrl+G again closes the list */
        close_list ();
      return;
    }
  if (!key)
    return;
  if (mode == ADD)
    add_current (key);
  else if (mode == REMOVE)
    remove_key (key);
  else if (find_key (key))
    go (find_key (key), (ev->state & GDK_SHIFT_MASK) != 0);
}

gboolean
jump_is_open (GtkWidget *toplevel)
{
  return popover && toplevel == GTK_WIDGET (window);
}

void
jump_open (GtkWindow *win)
{
  static gboolean styled;
  GtkWidget      *page = split_active_page (win);
  GdkRectangle    at = { 0, 8, 1, 1 };

  if (popover)                  /* still open in another window */
    close_list ();
  if (popover || !page)
    return;
  if (!entries)
    entries = g_ptr_array_new_with_free_func (entry_free);
  if (!styled)
    {
      GtkCssProvider *css = gtk_css_provider_new ();
      gtk_css_provider_load_from_data (css,
        ".peek-key { font-family: monospace; font-weight: bold; min-width: 1.8em; padding: 1px 0; border-radius: 5px;"
        "  background-color: alpha(currentColor, .12); }", -1, NULL);
      gtk_style_context_add_provider_for_screen (gtk_widget_get_screen (GTK_WIDGET (win)), GTK_STYLE_PROVIDER (css),
                                                 GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
      g_object_unref (css);
      styled = TRUE;
    }

  window = win;
  popover = gtk_popover_new (page);
  g_signal_connect (popover, "closed", G_CALLBACK (closed), NULL);
  g_signal_connect (popover, "destroy", G_CALLBACK (gone), NULL);

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  GtkWidget *scroll = gtk_scrolled_window_new (NULL, NULL);
  GtkWidget *hint = make_label (T ("+ aktuellen Ordner speichern   Entf löschen   Umschalt andere Hälfte",
                                   "+ save current folder   Del remove   Shift other pane"), "dim-label", TRUE);
  title = make_label ("", "title", TRUE);
  list = gtk_list_box_new ();
  g_signal_connect (list, "row-activated", G_CALLBACK (row_activated), NULL);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (scroll), TRUE);
  gtk_scrolled_window_set_max_content_height (GTK_SCROLLED_WINDOW (scroll),
                                              MAX (120, gtk_widget_get_allocated_height (page) - 110));
  gtk_container_add (GTK_CONTAINER (scroll), list);
  gtk_box_pack_start (GTK_BOX (box), title, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (box), scroll, TRUE, TRUE, 0);
  gtk_box_pack_start (GTK_BOX (box), hint, FALSE, FALSE, 0);
  g_object_set (box, "margin", 10, NULL);
  gtk_container_add (GTK_CONTAINER (popover), box);
  gtk_widget_show_all (box);

  fill_list ();
  set_title (LIST, NULL);
  at.x = gtk_widget_get_allocated_width (page) / 2;
  gtk_popover_set_pointing_to (GTK_POPOVER (popover), &at);
  gtk_popover_set_position (GTK_POPOVER (popover), GTK_POS_BOTTOM);
  gtk_popover_popup (GTK_POPOVER (popover));
}

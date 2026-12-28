/* SPDX-License-Identifier: GPL-2.0-or-later */
/* thunar-peek - preview window
 *
 *   thunar-peek FILE...    open the preview directly (Space/Esc closes it)
 *   thunar-peek --server   started by the Thunar plugin, reads commands from stdin
 */
#define _GNU_SOURCE
#include "peek.h"
#include <gtk-layer-shell.h>
#include <gtksourceview/gtksource.h>
#include <archive.h>
#include <archive_entry.h>
#include <gio/gunixinputstream.h>
#include <glib/gstdio.h>
#include <locale.h>
#include <malloc.h>
#include <math.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#ifndef DATADIR
#define DATADIR "/usr/share/thunar-peek"
#endif
#define TEXT_MAX (512 * 1024)      /* text files are read up to this size */
#define HIGHLIGHT_MAX (400 * 1024)
#define LINE_MAX_CHARS 500        /* break up minified files, they would freeze GtkTextView */
#define ARCHIVE_MAX 3000

gboolean lang_de;

typedef enum { K_INFO, K_DIR, K_IMAGE, K_PDF, K_MEDIA, K_TEXT, K_ARCHIVE } Kind;

typedef struct
{
  /* input */
  char *uri;
  int   max_w, max_h, scale;
  /* result */
  Kind                kind;
  GFile              *file;
  char               *path, *name, *ctype;
  GIcon              *icon;
  goffset             size;
  gint64              mtime;
  int                 children;
  cairo_surface_t    *surface;
  GdkPixbufAnimation *anim;
  int                 iw, ih;
  gboolean            scalable, truncated, audio;
  PdfDoc             *pdf;
  char               *text;
} Load;

static GtkWidget    *win, *title, *subtitle, *stage, *spinner;
static GtkWidget    *pending;            /* media widget that is still loading */
static GCancellable *cancel;
static char         *cur_uri;
static guint         reveal_id, recycle_id;
static gboolean      server, layered;
static GdkRectangle  mon = { 0, 0, 1280, 800 };
static char        **cli_files;
static int           cli_i, cli_n;
static gint64        t_start;             /* timing: G_MESSAGES_DEBUG=all */

static void show_uri (const char *uri, guint count);
static void close_preview (void);

/* ================= loading (worker thread) ================= */

static void
load_free (Load *l)
{
  g_free (l->uri);
  g_clear_object (&l->file);
  g_free (l->path);
  g_free (l->name);
  g_free (l->ctype);
  g_clear_object (&l->icon);
  g_clear_object (&l->anim);
  if (l->surface)
    cairo_surface_destroy (l->surface);
  pdf_unref (l->pdf);
  g_free (l->text);
  g_free (l);
}

static void
image_size (GdkPixbufLoader *loader, int w, int h, Load *l)
{
  GdkPixbufFormat *f = gdk_pixbuf_loader_get_format (loader);
  double           bw = l->max_w * l->scale, bh = l->max_h * l->scale;

  l->iw = w;
  l->ih = h;
  if (w < 1 || h < 1)
    return;
  l->scalable = f && gdk_pixbuf_format_is_scalable (f);
  /* EXIF rotation is not known yet: decode large enough for both orientations */
  double s = MAX (MIN (bw / w, bh / h), MIN (bw / h, bh / w));
  if (l->scalable)      /* enlarge small vector graphics, but not to full screen */
    s = MIN (MIN (bw / w, bh / h), MAX (1, 600. / MAX (w, h)) * l->scale);
  if (s < 1 || l->scalable)
    gdk_pixbuf_loader_set_size (loader, MAX (1, w * s), MAX (1, h * s));
}

static gboolean
load_image (Load *l, GFile *file, GCancellable *c)
{
  g_autoptr (GFileInputStream) in = g_file_read (file, c, NULL);
  if (!in)
    return FALSE;
  g_autoptr (GdkPixbufLoader) loader = gdk_pixbuf_loader_new ();
  gboolean          ok = TRUE;
  gssize            n = 0;
  const gsize       chunk = 256 * 1024;
  g_autofree guchar *buf = g_malloc (chunk);

  g_signal_connect (loader, "size-prepared", G_CALLBACK (image_size), l);
  while (ok && (n = g_input_stream_read (G_INPUT_STREAM (in), buf, chunk, c, NULL)) > 0)
    ok = gdk_pixbuf_loader_write (loader, buf, n, NULL);
  if (n < 0)
    ok = FALSE;
  /* show truncated images as far as they can be decoded */
  gdk_pixbuf_loader_close (loader, NULL);
  if (g_cancellable_is_cancelled (c))
    return FALSE;

  GdkPixbufAnimation *a = gdk_pixbuf_loader_get_animation (loader);
  if (a && !gdk_pixbuf_animation_is_static_image (a))
    {
      l->anim = g_object_ref (a);
      return TRUE;
    }
  GdkPixbuf *raw = gdk_pixbuf_loader_get_pixbuf (loader);
  if (!raw)
    return FALSE;
  g_autoptr (GdkPixbuf) pb = gdk_pixbuf_apply_embedded_orientation (raw);
  if ((gdk_pixbuf_get_width (pb) > gdk_pixbuf_get_height (pb)) != (gdk_pixbuf_get_width (raw) > gdk_pixbuf_get_height (raw)))
    {
      int t = l->iw;
      l->iw = l->ih;
      l->ih = t;
    }
  l->surface = gdk_cairo_surface_create_from_pixbuf (pb, 1, NULL);
  return TRUE;
}

/* Convert text to UTF-8; NULL if it looks like binary data */
static char *
to_text (char *data, gsize len, gboolean cut, gboolean force)
{
  const char *end;
  char       *out = NULL;

  if (len >= 2 && ((guchar) data[0] == 0xff || (guchar) data[0] == 0xfe) && (guchar) data[0] + (guchar) data[1] == 0x1fd)
    out = g_convert (data, len & ~(gsize) 1, "UTF-8", "UTF-16", NULL, NULL, NULL);
  else if (memchr (data, 0, len))
    return NULL;
  else if (g_utf8_validate (data, len, &end) || (cut && len - (end - data) < 4))
    out = g_strndup (data, end - data);
  else if (force)
    out = g_convert_with_fallback (data, len, "UTF-8", "WINDOWS-1252", "\357\277\275", NULL, NULL, NULL);
  if (!out)
    return NULL;

  GString    *s = g_string_sized_new (strlen (out) + 64);
  int         col = 0;
  for (const char *p = out; *p; p = g_utf8_next_char (p))
    {
      if (*p == '\n')
        col = 0;
      else if (++col > LINE_MAX_CHARS)
        {
          g_string_append_c (s, '\n');
          col = 1;
        }
      g_string_append_len (s, p, g_utf8_next_char (p) - p);
    }
  g_free (out);
  return g_string_free (s, FALSE);
}

static gboolean
load_text (Load *l, gboolean force, GCancellable *c)
{
  g_autoptr (GFileInputStream) in = g_file_read (l->file, c, NULL);
  if (!in)
    return FALSE;
  g_autofree char *buf = g_malloc (TEXT_MAX + 1);
  gsize            got = 0, more = 0;
  /* 4 KB first: binary files should not be read completely */
  if (!g_input_stream_read_all (G_INPUT_STREAM (in), buf, 4096, &got, c, NULL))
    return FALSE;
  if (got == 4096)
    {
      g_autofree char *probe = to_text (buf, got, TRUE, force);
      if (!probe || !g_input_stream_read_all (G_INPUT_STREAM (in), buf + got, TEXT_MAX - got, &more, c, NULL))
        return FALSE;
      got += more;
    }
  l->truncated = got == TEXT_MAX;
  l->text = to_text (buf, got, l->truncated, force);
  return l->text != NULL;
}

static gboolean
load_archive (Load *l, GCancellable *c)
{
  struct archive       *a = archive_read_new ();
  struct archive_entry *e;
  GString              *s = g_string_new (NULL);
  int                   n = 0, r;

  archive_read_support_filter_all (a);
  archive_read_support_format_all (a);
  r = archive_read_open_filename (a, l->path, 128 * 1024);
  while (r == ARCHIVE_OK && !g_cancellable_is_cancelled (c))
    {
      r = archive_read_next_header (a, &e);
      if (r != ARCHIVE_OK && r != ARCHIVE_WARN)
        break;
      if (n++ == ARCHIVE_MAX)
        {
          l->truncated = TRUE;
          break;
        }
      const char *raw = archive_entry_pathname_utf8 (e);
      if (!raw)
        raw = archive_entry_pathname (e);
      g_autofree char *name = g_utf8_make_valid (raw ? raw : "?", -1);
      g_autofree char *size = archive_entry_filetype (e) == AE_IFDIR || !archive_entry_size_is_set (e)
                                ? g_strdup ("") : g_format_size (archive_entry_size (e));
      g_strdelimit (name, "\n\r", ' ');
      g_string_append_printf (s, "%*s%s   %s\n", (int) MAX (0, 10 - g_utf8_strlen (size, -1)), "", size, name);
      r = ARCHIVE_OK;
    }
  archive_read_free (a);
  l->children = MIN (n, ARCHIVE_MAX);
  l->text = g_string_free (s, FALSE);
  return n > 0;
}

static gboolean
load_pdf (Load *l, const char *path)
{
  l->pdf = pdf_open (path, NULL);
  return l->pdf != NULL;
}

/* Office documents to PDF through LibreOffice (if installed), cached */
static gboolean
load_office (Load *l, GCancellable *c)
{
  g_autofree char *office = g_find_program_in_path ("soffice");
  if (!office)
    office = g_find_program_in_path ("libreoffice");
  if (!office)
    return FALSE;

  g_autofree char *key = g_strdup_printf ("%s %" G_GINT64_FORMAT " %" G_GINT64_FORMAT, l->uri, l->mtime, (gint64) l->size);
  g_autofree char *hash = g_compute_checksum_for_string (G_CHECKSUM_SHA1, key, -1);
  g_autofree char *cache = g_build_filename (g_get_user_cache_dir (), "thunar-peek", NULL);
  g_autofree char *pdf = g_strdup_printf ("%s/%s.pdf", cache, hash);
  if (g_file_test (pdf, G_FILE_TEST_EXISTS))
    return load_pdf (l, pdf);

  static GMutex one_at_a_time;     /* a LibreOffice profile allows only one run at a time */
  gboolean      ok = FALSE;
  g_mutex_lock (&one_at_a_time);
  if (!g_cancellable_is_cancelled (c))
    {
      g_autofree char *tmp = g_strdup_printf ("%s/%s.d", cache, hash);
      g_autofree char *profile = g_strdup_printf ("-env:UserInstallation=file://%s/office-profile", cache);
      g_mkdir_with_parents (tmp, 0700);
      g_autoptr (GSubprocess) p = g_subprocess_new (
        G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL, office, profile,
        "--headless", "--norestore", "--convert-to", "pdf", "--outdir", tmp, l->path, NULL);
      if (p && !g_subprocess_wait (p, c, NULL))
        {
          g_subprocess_send_signal (p, 15);
          g_subprocess_wait (p, NULL, NULL);
        }
      GDir       *d = g_dir_open (tmp, 0, NULL);
      const char *f;
      while (d && (f = g_dir_read_name (d)))
        {
          g_autofree char *out = g_build_filename (tmp, f, NULL);
          if (!ok && g_str_has_suffix (f, ".pdf") && !g_cancellable_is_cancelled (c))
            ok = rename (out, pdf) == 0;
          else
            unlink (out);
        }
      if (d)
        g_dir_close (d);
      rmdir (tmp);
    }
  g_mutex_unlock (&one_at_a_time);
  return ok && load_pdf (l, pdf);
}

static gboolean
is_any (const char *ct, const char *const *list)
{
  for (; *list; list++)
    if (g_str_has_prefix (ct, *list))
      return TRUE;
  return FALSE;
}

static void
load_thread (GTask *task, gpointer src, gpointer data, GCancellable *c)
{
  static const char *office[] = { "application/vnd.oasis.opendocument", "application/vnd.openxmlformats-officedocument",
                                  "application/msword", "application/vnd.ms-", "application/rtf", "text/rtf", NULL };
  static const char *packed[] = { "application/zip", "application/x-zip", "application/x-7z", "application/x-tar",
                                  "application/x-compressed-tar", "application/x-xz-compressed-tar",
                                  "application/x-bzip", "application/x-bzip2-compressed-tar",
                                  "application/x-zstd-compressed-tar", "application/x-lz", "application/vnd.rar",
                                  "application/x-rar", "application/x-cd-image", "application/vnd.efi.iso",
                                  "application/x-iso9660", "application/x-cpio", "application/x-java-archive", "application/java-archive",
                                  "application/vnd.debian.binary-package", "application/x-deb", "application/x-rpm",
                                  "application/x-xbps", "application/vnd.android.package-archive",
                                  "application/gzip", "application/zstd", "application/x-xz", NULL };
  Load *l = data;
  const char *attrs = "standard::*,time::modified,thumbnail::path";
  g_autoptr (GFile) file = g_file_new_for_uri (l->uri);
  g_autoptr (GFileInfo) info = g_file_query_info (file, attrs, 0, c, NULL);
  const char *target = info ? g_file_info_get_attribute_string (info, "standard::target-uri") : NULL;
  g_autofree char *thumb = NULL;

  if (target)                       /* trash:///, recent:/// etc. */
    {
      g_autoptr (GFile) real = g_file_new_for_uri (target);
      GFileInfo *ri = g_file_query_info (real, attrs, 0, c, NULL);
      if (ri)
        {
          g_set_object (&file, real);
          g_object_unref (info);
          info = ri;
        }
    }
  l->file = g_object_ref (file);
  l->path = g_file_get_path (file);
  l->kind = K_INFO;
  if (!info)
    goto out;

  l->name = g_strdup (g_file_info_get_display_name (info));
  l->ctype = g_strdup (g_file_info_get_content_type (info));
  l->icon = g_file_info_get_icon (info) ? g_object_ref (g_file_info_get_icon (info)) : NULL;
  l->size = g_file_info_get_size (info);
  l->mtime = g_file_info_get_attribute_uint64 (info, "time::modified");
  thumb = g_strdup (g_file_info_get_attribute_byte_string (info, "thumbnail::path"));
  const char *ct = l->ctype ? l->ctype : "";

  if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
    {
      g_autoptr (GFileEnumerator) en = g_file_enumerate_children (file, "standard::name,standard::is-hidden", 0, c, NULL);
      GFileInfo *child;
      l->kind = K_DIR;
      while (en && (child = g_file_enumerator_next_file (en, c, NULL)))
        {
          l->children += !g_file_info_get_is_hidden (child);
          g_object_unref (child);
        }
      goto out;
    }
  /* never read devices, FIFOs or sockets */
  if (g_file_info_get_file_type (info) != G_FILE_TYPE_REGULAR || l->size == 0)
    goto out;

  if (g_str_has_prefix (ct, "image/") && load_image (l, file, c))
    l->kind = K_IMAGE;
  else if (l->path && (g_content_type_is_a (ct, "application/pdf") || !strcmp (ct, "application/illustrator")) && load_pdf (l, l->path))
    l->kind = K_PDF;
  else if (l->path && (g_str_has_prefix (ct, "video/") || g_str_has_prefix (ct, "audio/")
                       || !strcmp (ct, "application/ogg") || !strcmp (ct, "application/vnd.rn-realmedia")
                       || !strcmp (ct, "application/x-matroska"))
           && media_available ())
    {
      l->kind = K_MEDIA;
      l->audio = g_str_has_prefix (ct, "audio/");
    }
  else if (l->path && is_any (ct, office) && load_office (l, c))
    l->kind = K_PDF;
  else if (l->path && !is_any (ct, office) && is_any (ct, packed) && load_archive (l, c))
    l->kind = K_ARCHIVE;
  else if (!g_str_has_prefix (ct, "image/") && !g_str_has_prefix (ct, "video/")
           && !g_str_has_prefix (ct, "audio/") && !is_any (ct, office)
           && load_text (l, g_content_type_is_a (ct, "text/plain"), c))
    l->kind = K_TEXT;
  else if (thumb && !g_cancellable_is_cancelled (c))      /* e.g. RAW photos, e-books: Tumbler thumbnail */
    {
      g_autoptr (GFile) t = g_file_new_for_path (thumb);
      if (load_image (l, t, c))
        l->kind = K_IMAGE;
    }
out:
  g_task_return_boolean (task, TRUE);
}

/* ================= views ================= */

static gboolean
draw_image (GtkWidget *w, cairo_t *cr, cairo_surface_t *s)
{
  int    aw = gtk_widget_get_allocated_width (w), ah = gtk_widget_get_allocated_height (w);
  int    iw = cairo_image_surface_get_width (s), ih = cairo_image_surface_get_height (s);
  double f = MIN ((double) aw / iw, (double) ah / ih);
  double limit = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (w), "limit")) / 1000.;

  if (limit > 0)
    f = MIN (f, limit);
  cairo_translate (cr, (aw - iw * f) / 2, (ah - ih * f) / 2);
  cairo_scale (cr, f, f);
  cairo_set_source_surface (cr, s, 0, 0);
  cairo_pattern_set_filter (cairo_get_source (cr), f < .999 ? CAIRO_FILTER_GOOD : CAIRO_FILTER_BILINEAR);
  cairo_paint (cr);
  return TRUE;
}

typedef struct { GtkWidget *w; GdkPixbufAnimationIter *it; guint id; } Anim;

static gboolean
anim_step (gpointer data)
{
  Anim *a = data;
  gdk_pixbuf_animation_iter_advance (a->it, NULL);
  gtk_widget_queue_draw (a->w);
  int d = gdk_pixbuf_animation_iter_get_delay_time (a->it);
  a->id = d < 0 ? 0 : g_timeout_add (MAX (d, 20), anim_step, a);
  return G_SOURCE_REMOVE;
}

static gboolean
anim_draw (GtkWidget *w, cairo_t *cr, Anim *a)
{
  cairo_surface_t *s = gdk_cairo_surface_create_from_pixbuf (gdk_pixbuf_animation_iter_get_pixbuf (a->it), 1, NULL);
  draw_image (w, cr, s);
  cairo_surface_destroy (s);
  return TRUE;
}

static void
anim_free (GtkWidget *w, Anim *a)
{
  g_clear_handle_id (&a->id, g_source_remove);
  g_object_unref (a->it);
  g_free (a);
}

static GtkWidget *
image_view (Load *l)
{
  GtkWidget *w = gtk_drawing_area_new ();
  if (l->anim)
    {
      Anim *a = g_new0 (Anim, 1);
      a->w = w;
      a->it = gdk_pixbuf_animation_get_iter (l->anim, NULL);
      int d = gdk_pixbuf_animation_iter_get_delay_time (a->it);
      a->id = d < 0 ? 0 : g_timeout_add (MAX (d, 20), anim_step, a);
      g_signal_connect (w, "draw", G_CALLBACK (anim_draw), a);
      g_signal_connect (w, "destroy", G_CALLBACK (anim_free), a);
    }
  else
    g_signal_connect_data (w, "draw", G_CALLBACK (draw_image), cairo_surface_reference (l->surface),
                           (GClosureNotify) cairo_surface_destroy, 0);
  /* do not blow up small images */
  g_object_set_data (G_OBJECT (w), "limit", GINT_TO_POINTER (1000));
  return w;
}

static gboolean
theme_is_dark (void)
{
  GdkRGBA c;
  gtk_style_context_get_color (gtk_widget_get_style_context (win), GTK_STATE_FLAG_NORMAL, &c);
  return c.red * .3 + c.green * .59 + c.blue * .11 > .5;
}

static GtkWidget *
text_view (Load *l, gboolean code)
{
  GtkSourceBuffer *buf = gtk_source_buffer_new (NULL);
  gsize            len = strlen (l->text);

  if (code && len < HIGHLIGHT_MAX)
    {
      GtkSourceLanguage *lang = gtk_source_language_manager_guess_language (
        gtk_source_language_manager_get_default (), l->name, l->ctype);
      if (lang)
        gtk_source_buffer_set_language (buf, lang);
    }
  gtk_source_buffer_set_highlight_matching_brackets (buf, FALSE);
  gtk_source_buffer_set_style_scheme (buf, gtk_source_style_scheme_manager_get_scheme (
    gtk_source_style_scheme_manager_get_default (), theme_is_dark () ? "thunar-peek-dark" : "thunar-peek-light"));
  gtk_text_buffer_set_text (GTK_TEXT_BUFFER (buf), l->text, len);
  if (l->truncated)
    {
      GtkTextIter end;
      gtk_text_buffer_get_end_iter (GTK_TEXT_BUFFER (buf), &end);
      gtk_text_buffer_insert (GTK_TEXT_BUFFER (buf), &end, T ("\n\n… gekürzt …", "\n\n… truncated …"), -1);
    }

  GtkWidget *tv = gtk_source_view_new_with_buffer (buf);
  g_object_unref (buf);
  gtk_text_view_set_editable (GTK_TEXT_VIEW (tv), FALSE);
  gtk_text_view_set_cursor_visible (GTK_TEXT_VIEW (tv), FALSE);
  gtk_text_view_set_monospace (GTK_TEXT_VIEW (tv), TRUE);
  gtk_text_view_set_wrap_mode (GTK_TEXT_VIEW (tv), code ? GTK_WRAP_WORD_CHAR : GTK_WRAP_NONE);
  gtk_text_view_set_left_margin (GTK_TEXT_VIEW (tv), 12);
  gtk_text_view_set_right_margin (GTK_TEXT_VIEW (tv), 12);
  gtk_text_view_set_top_margin (GTK_TEXT_VIEW (tv), 8);
  gtk_text_view_set_bottom_margin (GTK_TEXT_VIEW (tv), 8);
  gtk_source_view_set_tab_width (GTK_SOURCE_VIEW (tv), 4);

  GtkWidget *sw = gtk_scrolled_window_new (NULL, NULL);
  gtk_container_add (GTK_CONTAINER (sw), tv);
  return sw;
}

static GtkWidget *
icon_image (Load *l, int px)
{
  GtkWidget *img = l->icon ? gtk_image_new_from_gicon (l->icon, GTK_ICON_SIZE_DIALOG)
                           : gtk_image_new_from_icon_name ("text-x-generic", GTK_ICON_SIZE_DIALOG);
  gtk_image_set_pixel_size (GTK_IMAGE (img), px);
  return img;
}

static GtkWidget *
dim_label (const char *text)
{
  GtkWidget *w = gtk_label_new (text);
  gtk_label_set_xalign (GTK_LABEL (w), 0);
  gtk_label_set_ellipsize (GTK_LABEL (w), PANGO_ELLIPSIZE_END);
  gtk_style_context_add_class (gtk_widget_get_style_context (w), "peek-dim");
  return w;
}

static void
dir_measured (GObject *src, GAsyncResult *res, gpointer label)
{
  guint64 bytes = 0;
  if (g_file_measure_disk_usage_finish (G_FILE (src), res, &bytes, NULL, NULL, NULL))
    {
      g_autofree char *s = g_format_size (bytes);
      gtk_label_set_text (GTK_LABEL (label), s);
    }
  g_object_unref (label);
}

static GtkWidget *
info_view (Load *l)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 24);
  GtkWidget *col = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  GtkWidget *name = gtk_label_new (l->name ? l->name : T ("Datei nicht lesbar", "Cannot read file"));

  gtk_container_set_border_width (GTK_CONTAINER (box), 20);
  gtk_label_set_xalign (GTK_LABEL (name), 0);
  gtk_label_set_line_wrap (GTK_LABEL (name), TRUE);
  gtk_label_set_line_wrap_mode (GTK_LABEL (name), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_lines (GTK_LABEL (name), 3);
  gtk_label_set_ellipsize (GTK_LABEL (name), PANGO_ELLIPSIZE_END);
  gtk_style_context_add_class (gtk_widget_get_style_context (name), "peek-name");
  gtk_box_pack_start (GTK_BOX (col), name, FALSE, FALSE, 0);

  if (l->ctype)
    {
      g_autofree char *d = g_content_type_get_description (l->ctype);
      gtk_box_pack_start (GTK_BOX (col), dim_label (d), FALSE, FALSE, 0);
    }
  if (l->kind == K_DIR)
    {
      g_autofree char *s = g_strdup_printf (l->children == 1 ? T ("%d Element", "%d item") : T ("%d Elemente", "%d items"), l->children);
      GtkWidget       *size = dim_label (T ("Größe wird berechnet …", "Calculating size …"));
      gtk_box_pack_start (GTK_BOX (col), dim_label (s), FALSE, FALSE, 0);
      gtk_box_pack_start (GTK_BOX (col), size, FALSE, FALSE, 0);
      g_file_measure_disk_usage_async (l->file, G_FILE_MEASURE_NO_XDEV | G_FILE_MEASURE_APPARENT_SIZE, G_PRIORITY_LOW,
                                       cancel, NULL, NULL, dir_measured, g_object_ref (size));
    }
  else if (l->name)
    {
      g_autofree char *s = g_format_size (l->size);
      gtk_box_pack_start (GTK_BOX (col), dim_label (s), FALSE, FALSE, 0);
    }
  if (l->mtime)
    {
      g_autoptr (GDateTime) dt = g_date_time_new_from_unix_local (l->mtime);
      g_autofree char *s = dt ? g_date_time_format (dt, T ("Geändert am %d.%m.%Y, %H:%M", "Modified %Y-%m-%d %H:%M")) : NULL;
      if (s)
        gtk_box_pack_start (GTK_BOX (col), dim_label (s), FALSE, FALSE, 0);
    }
  gtk_widget_set_valign (col, GTK_ALIGN_CENTER);
  gtk_box_pack_start (GTK_BOX (box), icon_image (l, 128), FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (box), col, TRUE, TRUE, 0);
  return box;
}

/* ================= window ================= */

static void
max_stage (int *w, int *h)
{
  *w = MAX (360, mon.width * 80 / 100 - 16);
  *h = MAX (200, mon.height * 84 / 100 - 64);
}

static void
reveal (void)
{
  g_clear_handle_id (&reveal_id, g_source_remove);
  if (gtk_widget_get_visible (win))
    return;
  gtk_widget_show (win);
}

static void
stage_clear_old (GtkWidget *keep)
{
  GList *kids = gtk_container_get_children (GTK_CONTAINER (stage));
  for (GList *k = kids; k; k = k->next)
    if (k->data != keep && k->data != spinner)
      gtk_widget_destroy (k->data);
  g_list_free (kids);
}

static gboolean
drawn (gpointer kind)
{
  g_debug ("%s: %.0f ms", (const char *) kind, (g_get_monotonic_time () - t_start) / 1000.);
  return G_SOURCE_REMOVE;
}

/* w/h: wanted size of the content; limited to the screen */
static void
stage_set (GtkWidget *child, int w, int h)
{
  int mw, mh;
  max_stage (&mw, &mh);
  if (pending == child)
    pending = NULL;
  if (!gtk_widget_get_parent (child))
    gtk_container_add (GTK_CONTAINER (stage), child);
  gtk_widget_show_all (child);
  gtk_stack_set_visible_child (GTK_STACK (stage), child);
  stage_clear_old (child);
  gtk_spinner_stop (GTK_SPINNER (spinner));
  gtk_widget_set_size_request (stage, CLAMP (w, 360, mw), CLAMP (h, 60, mh));
  gtk_window_resize (GTK_WINDOW (win), 1, 1);
  reveal ();
  g_debug ("content ready: %.0f ms", (g_get_monotonic_time () - t_start) / 1000.);
  g_idle_add_full (GDK_PRIORITY_REDRAW + 10, drawn, "drawn", NULL);
}

static void
fit (double w, double h, gboolean upscale, int *ow, int *oh)
{
  int mw, mh;
  max_stage (&mw, &mh);
  double s = MIN (mw / w, mh / h);
  if (!upscale)
    s = MIN (s, 1);
  *ow = MAX (1, lround (w * s));
  *oh = MAX (1, lround (h * s));
}

static void
set_subtitle (Load *l, const char *extra)
{
  g_autofree char *size = l->kind == K_DIR ? NULL : g_format_size (l->size);
  g_autofree char *s = extra && size ? g_strdup_printf ("%s  ·  %s", extra, size) : g_strdup (size ? size : "");
  const char      *sel = g_object_get_data (G_OBJECT (win), "selection");
  g_autofree char *full = sel ? g_strdup_printf ("%s%s%s", s, *s ? "  ·  " : "", sel) : g_strdup (s);
  gtk_label_set_text (GTK_LABEL (subtitle), full);
}

static void
media_ready (int w, int h, gboolean failed, gpointer data)
{
  Load *l = data;
  int   ow = 460, oh = 230;

  if (!pending)
    return;
  if (failed)
    {
      pending = NULL;
      stage_set (info_view (l), 520, 200);     /* removes the media widget as well */
      return;
    }
  if (w > 0 && h > 0)
    {
      int mw, mh;
      max_stage (&mw, &mh);
      double s = MIN (MIN ((double) mw / w, (mh - 44.) / h), l->audio ? 420. / MAX (w, h) : 1);
      ow = w * s;
      oh = h * s + 44;
      if (!l->audio)
        {
          g_autofree char *dim = g_strdup_printf ("%d × %d", w, h);
          set_subtitle (l, dim);
        }
    }
  stage_set (pending, ow, oh);
}

static void
present_load (Load *l)
{
  int              w, h;
  g_autofree char *extra = NULL;

  if (l->name)
    gtk_label_set_text (GTK_LABEL (title), l->name);
  switch (l->kind)
    {
    case K_IMAGE:
      if (l->anim)
        {
          w = gdk_pixbuf_animation_get_width (l->anim);
          h = gdk_pixbuf_animation_get_height (l->anim);
        }
      else
        {
          w = cairo_image_surface_get_width (l->surface);
          h = cairo_image_surface_get_height (l->surface);
        }
      extra = g_strdup_printf ("%d × %d", l->iw, l->ih);
      set_subtitle (l, l->scalable ? NULL : extra);
      {
        GtkWidget *iv = image_view (l);
        if (l->scalable)
          fit ((double) w / l->scale, (double) h / l->scale, FALSE, &w, &h);
        else
          fit (w, h, w < l->iw, &w, &h);      /* w < iw: already scaled down while decoding */
        stage_set (iv, w, h);
      }
      break;
    case K_PDF:
      {
        double pw, ph;
        pdf_first_size (l->pdf, &pw, &ph);
        extra = g_strdup_printf (pdf_pages (l->pdf) == 1 ? T ("%d Seite", "%d page") : T ("%d Seiten", "%d pages"), pdf_pages (l->pdf));
        set_subtitle (l, extra);
        fit (pw, ph, TRUE, &w, &h);
        /* narrow portrait pages: readable rather than completely visible */
        if (w < 760)
          w = MIN (760, mon.width * 80 / 100 - 16);
        stage_set (pdf_view_new (g_steal_pointer (&l->pdf)), w, h);
      }
      break;
    case K_TEXT:
      set_subtitle (l, NULL);
      {
        int lines = 1;
        for (const char *p = l->text; *p; p++)
          lines += *p == '\n' || (p - l->text) % 110 == 109;     /* rough, including wrapping */
        stage_set (text_view (l, TRUE), 900, CLAMP (lines * 20 + 30, 180, mon.height * 78 / 100));
      }
      break;
    case K_ARCHIVE:
      extra = g_strdup_printf (l->truncated ? T ("über %d Einträge", "over %d entries") : T ("%d Einträge", "%d entries"), l->children);
      set_subtitle (l, extra);
      stage_set (text_view (l, FALSE), 760, CLAMP (l->children * 20 + 30, 160, mon.height * 70 / 100));
      break;
    default:
      set_subtitle (l, NULL);
      stage_set (info_view (l), 520, 200);
    }
}

static void
loaded (GObject *src, GAsyncResult *res, gpointer data)
{
  GTask *t = G_TASK (res);
  Load  *l = g_task_get_task_data (t);

  if (g_task_get_cancellable (t) != cancel || g_cancellable_is_cancelled (cancel))
    return;
  if (l->kind == K_MEDIA)
    {
      GtkWidget *m = media_new (l->path, l->audio, icon_image (l, 128), media_ready, l);
      if (m)
        {
          if (l->name)
            gtk_label_set_text (GTK_LABEL (title), l->name);
          set_subtitle (l, NULL);
          pending = m;
          /* l lives as long as the widget */
          g_object_set_data_full (G_OBJECT (m), "task", g_object_ref (t), g_object_unref);
          gtk_container_add (GTK_CONTAINER (stage), m);
          media_attach (m);
          return;
        }
      l->kind = K_INFO;
    }
  present_load (l);
}

static gboolean
slow_load (gpointer data)
{
  reveal_id = 0;
  if (!gtk_widget_get_visible (win))
    gtk_widget_set_size_request (stage, 480, 240);
  gtk_spinner_start (GTK_SPINNER (spinner));
  gtk_stack_set_visible_child (GTK_STACK (stage), spinner);
  stage_clear_old (pending);
  reveal ();
  return G_SOURCE_REMOVE;
}

static void
stop_loading (void)
{
  g_clear_handle_id (&reveal_id, g_source_remove);
  if (cancel)
    g_cancellable_cancel (cancel);
  g_clear_object (&cancel);
  if (pending)
    {
      GtkWidget *p = pending;
      pending = NULL;
      gtk_widget_destroy (p);
    }
}

static GdkMonitor *
monitor_at (int x, int y)
{
  GdkDisplay *d = gdk_display_get_default ();
  for (int i = 0; i < gdk_display_get_n_monitors (d); i++)
    {
      GdkRectangle g;
      GdkMonitor  *m = gdk_display_get_monitor (d, i);
      gdk_monitor_get_geometry (m, &g);
      if (g.x == x && g.y == y)
        return m;
    }
  return gdk_display_get_monitor (d, 0);
}

static void
show_uri (const char *uri, guint count)
{
  g_autoptr (GFile) f = g_file_new_for_uri (uri);
  g_autofree char *base = g_file_get_basename (f);
  g_autofree char *shown = base ? g_filename_display_name (base) : g_strdup (uri);

  t_start = g_get_monotonic_time ();
  g_clear_handle_id (&recycle_id, g_source_remove);
  stop_loading ();
  g_free (cur_uri);
  cur_uri = g_strdup (uri);
  gtk_label_set_text (GTK_LABEL (title), shown);
  gtk_label_set_text (GTK_LABEL (subtitle), "");
  g_object_set_data_full (G_OBJECT (win), "selection",
                          count > 1 ? g_strdup_printf (T ("%u ausgewählt", "%u selected"), count) : NULL, g_free);

  Load *l = g_new0 (Load, 1);
  l->uri = g_strdup (uri);
  l->scale = gtk_widget_get_scale_factor (win);
  max_stage (&l->max_w, &l->max_h);
  cancel = g_cancellable_new ();
  GTask *t = g_task_new (NULL, cancel, loaded, NULL);
  g_task_set_check_cancellable (t, FALSE);
  g_task_set_task_data (t, l, (GDestroyNotify) load_free);
  g_task_run_in_thread (t, load_thread);
  g_object_unref (t);
  /* Fast files appear at their final size at once, slow ones with a spinner */
  reveal_id = g_timeout_add (180, slow_load, NULL);
}

/* ffmpeg and Mesa keep a lot of memory after playing videos. If so, the preview
 * quits one minute after it was closed, and the plugin starts a fresh one. */
static gboolean
recycle (gpointer data)
{
  long  size = 0, resident = 0, shared = 0;
  FILE *f = fopen ("/proc/self/statm", "r");

  recycle_id = 0;
  if (f)
    {
      if (fscanf (f, "%ld %ld %ld", &size, &resident, &shared) == 3
          && (resident - shared) * sysconf (_SC_PAGESIZE) > 110L * 1024 * 1024)
        gtk_main_quit ();
      fclose (f);
    }
  return G_SOURCE_REMOVE;
}

static void
hide_preview (void)
{
  if (server && !recycle_id)
    recycle_id = g_timeout_add_seconds (60, recycle, NULL);
  stop_loading ();
  gtk_widget_hide (win);
  gtk_stack_set_visible_child (GTK_STACK (stage), spinner);
  gtk_spinner_stop (GTK_SPINNER (spinner));
  stage_clear_old (NULL);
#ifdef __GLIBC__
  malloc_trim (0);       /* give large images back at once */
#endif
}

/* closed from the preview window */
static void
close_preview (void)
{
  if (!server)
    {
      gtk_main_quit ();
      return;
    }
  hide_preview ();
  if (write (STDIN_FILENO, "closed\n", 7) < 0)      /* stdin is a socket */
    gtk_main_quit ();
}

static void
open_default (void)
{
  g_autoptr (GError) e = NULL;
  g_autoptr (GdkAppLaunchContext) ctx = gdk_display_get_app_launch_context (gdk_display_get_default ());
  if (cur_uri && !g_app_info_launch_default_for_uri (cur_uri, G_APP_LAUNCH_CONTEXT (ctx), &e))
    {
      gtk_label_set_text (GTK_LABEL (title), e->message);
      return;
    }
  close_preview ();
}

static void
cli_step (int by)
{
  int i = cli_i + by;
  if (server || i < 0 || i >= cli_n)
    return;
  cli_i = i;
  g_autoptr (GFile) f = g_file_new_for_commandline_arg (cli_files[i]);
  g_autofree char *uri = g_file_get_uri (f);
  show_uri (uri, 1);
}

static gboolean
key_pressed (GtkWidget *w, GdkEventKey *e, gpointer data)
{
  switch (e->keyval)
    {
    case GDK_KEY_space: case GDK_KEY_Escape: case GDK_KEY_q: close_preview (); return TRUE;
    case GDK_KEY_Return: case GDK_KEY_KP_Enter: open_default (); return TRUE;
    case GDK_KEY_Left: case GDK_KEY_Up: cli_step (-1); return TRUE;
    case GDK_KEY_Right: case GDK_KEY_Down: cli_step (1); return TRUE;
    }
  return FALSE;
}

static GtkWidget *
header_button (const char *icon, const char *tip, GCallback cb)
{
  GtkWidget *b = gtk_button_new_from_icon_name (icon, GTK_ICON_SIZE_BUTTON);
  gtk_button_set_relief (GTK_BUTTON (b), GTK_RELIEF_NONE);
  gtk_widget_set_tooltip_text (b, tip);
  gtk_widget_set_valign (b, GTK_ALIGN_CENTER);
  g_signal_connect (b, "clicked", cb, NULL);
  return b;
}

/* Without a compositor (X11) nothing can be transparent: rounded corners would be black */
static void
composited_changed (GdkScreen *screen, GtkWidget *frame)
{
  GtkStyleContext *sc = gtk_widget_get_style_context (frame);
  if (layered || gdk_screen_is_composited (screen))
    gtk_style_context_remove_class (sc, "peek-square");
  else
    gtk_style_context_add_class (sc, "peek-square");
}

static void
build_window (void)
{
  GdkScreen      *screen = gdk_screen_get_default ();
  GtkCssProvider *css = gtk_css_provider_new ();

  gtk_css_provider_load_from_data (css,
    "window.peek { background: transparent; box-shadow: none; }"
    ".peek-frame { background-color: @theme_bg_color; color: @theme_fg_color; border-radius: 12px;"
    "  border: 1px solid alpha(@theme_fg_color, .16); padding: 0 7px 7px 7px; }"
    ".peek-square { border-radius: 0; }"
    ".peek-title { font-weight: bold; }"
    ".peek-name { font-weight: bold; font-size: 125%; }"
    ".peek-dim { opacity: .65; }"
    ".peek-frame textview, .peek-frame textview text { background-color: @theme_base_color; color: @theme_text_color; font-size: 10.5pt; }",
    -1, NULL);
  gtk_style_context_add_provider_for_screen (screen, GTK_STYLE_PROVIDER (css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref (css);

  win = gtk_window_new (GTK_WINDOW_TOPLEVEL);
  gtk_window_set_title (GTK_WINDOW (win), "Thunar Peek");
  gtk_window_set_decorated (GTK_WINDOW (win), FALSE);
  gtk_style_context_add_class (gtk_widget_get_style_context (win), "peek");
  if (gdk_screen_get_rgba_visual (screen))
    gtk_widget_set_visual (win, gdk_screen_get_rgba_visual (screen));
  g_signal_connect (win, "key-press-event", G_CALLBACK (key_pressed), NULL);
  g_signal_connect (win, "delete-event", G_CALLBACK (gtk_true), NULL);

  layered = gtk_layer_is_supported ();
  if (layered)
    {
      gtk_layer_init_for_window (GTK_WINDOW (win));
      gtk_layer_set_namespace (GTK_WINDOW (win), "thunar-peek");
      gtk_layer_set_layer (GTK_WINDOW (win), GTK_LAYER_SHELL_LAYER_OVERLAY);
      gtk_layer_set_exclusive_zone (GTK_WINDOW (win), -1);
      /* With the plugin the focus stays in Thunar, so the arrow keys keep selecting there */
      gtk_layer_set_keyboard_mode (GTK_WINDOW (win), server ? GTK_LAYER_SHELL_KEYBOARD_MODE_NONE
                                                            : GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
    }
  else
    {
      gtk_window_set_position (GTK_WINDOW (win), GTK_WIN_POS_CENTER_ALWAYS);
      gtk_window_set_type_hint (GTK_WINDOW (win), GDK_WINDOW_TYPE_HINT_UTILITY);
      gtk_window_set_keep_above (GTK_WINDOW (win), TRUE);
      gtk_window_set_accept_focus (GTK_WINDOW (win), !server);
    }

  GtkWidget *frame = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_style_context_add_class (gtk_widget_get_style_context (frame), "peek-frame");
  composited_changed (screen, frame);
  g_signal_connect (screen, "composited-changed", G_CALLBACK (composited_changed), frame);
  GtkWidget *head = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_size_request (head, -1, 42);
  title = gtk_label_new ("");
  gtk_label_set_ellipsize (GTK_LABEL (title), PANGO_ELLIPSIZE_MIDDLE);
  gtk_label_set_xalign (GTK_LABEL (title), 0);
  gtk_style_context_add_class (gtk_widget_get_style_context (title), "peek-title");
  subtitle = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (subtitle), 1);
  gtk_style_context_add_class (gtk_widget_get_style_context (subtitle), "peek-dim");
  gtk_box_pack_start (GTK_BOX (head), header_button ("window-close-symbolic", T ("Schließen", "Close"), G_CALLBACK (close_preview)), FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (head), title, TRUE, TRUE, 0);
  gtk_box_pack_end (GTK_BOX (head), header_button ("document-open-symbolic", T ("Öffnen", "Open"), G_CALLBACK (open_default)), FALSE, FALSE, 0);
  gtk_box_pack_end (GTK_BOX (head), subtitle, FALSE, TRUE, 0);

  stage = gtk_stack_new ();
  gtk_stack_set_homogeneous (GTK_STACK (stage), FALSE);
  spinner = gtk_spinner_new ();
  gtk_widget_set_halign (spinner, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (spinner, GTK_ALIGN_CENTER);
  gtk_widget_set_size_request (spinner, 32, 32);
  gtk_container_add (GTK_CONTAINER (stage), spinner);
  gtk_box_pack_start (GTK_BOX (frame), head, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (frame), stage, TRUE, TRUE, 0);
  gtk_container_add (GTK_CONTAINER (win), frame);
  gtk_widget_show_all (frame);
  gtk_widget_realize (win);
}

static void
use_monitor (GdkMonitor *m)
{
  static GdkMonitor *last;
  if (!m)
    return;
  gdk_monitor_get_geometry (m, &mon);
  if (layered && m != last && server)
    gtk_layer_set_monitor (GTK_WINDOW (win), m);
  last = m;
}

/* ================= commands from the plugin ================= */

static void
got_line (GObject *src, GAsyncResult *res, gpointer data)
{
  g_autofree char *line = g_data_input_stream_read_line_finish (G_DATA_INPUT_STREAM (src), res, NULL, NULL);
  int              x, y, off = 0;
  guint            count;

  if (!line)                     /* Thunar has quit */
    {
      stop_loading ();
      gtk_main_quit ();
      return;
    }
  g_debug ("command: %s", line);
  if (sscanf (line, "show %d %d %u %n", &x, &y, &count, &off) == 3 && off)
    {
      use_monitor (monitor_at (x, y));
      show_uri (line + off, count);
    }
  else if (!strcmp (line, "hide"))
    hide_preview ();
  g_data_input_stream_read_line_async (G_DATA_INPUT_STREAM (src), 0, NULL, got_line, NULL);
}

/* once everything else is done: preload expensive libraries */
static gboolean
warm_up (gpointer data)
{
  media_preload ();
  gtk_source_language_manager_get_language_ids (gtk_source_language_manager_get_default ());
  g_type_ensure (GTK_SOURCE_TYPE_VIEW);

  g_autofree char *cache = g_build_filename (g_get_user_cache_dir (), "thunar-peek", NULL);
  GDir            *d = g_dir_open (cache, 0, NULL);
  const char      *f;
  GStatBuf         st;
  while (d && (f = g_dir_read_name (d)))      /* delete converted office files after 14 days */
    {
      g_autofree char *p = g_build_filename (cache, f, NULL);
      if (g_str_has_suffix (f, ".pdf") && !g_stat (p, &st) && st.st_mtime < time (NULL) - 14 * 86400)
        unlink (p);
    }
  if (d)
    g_dir_close (d);
  return G_SOURCE_REMOVE;
}

int
main (int argc, char **argv)
{
  g_set_prgname ("thunar-peek");
  if (!gtk_init_check (&argc, &argv))
    {
      g_printerr ("thunar-peek: no display\n");
      return 1;
    }
  setlocale (LC_NUMERIC, "C");        /* required by libmpv */
  lang_de = g_str_has_prefix (g_get_language_names ()[0], "de");
  /* a click on the time bar jumps right to that position */
  g_object_set (gtk_settings_get_default (), "gtk-primary-button-warps-slider", TRUE, NULL);
  server = argc > 1 && !strcmp (argv[1], "--server");
  if (!server && argc < 2)
    {
      g_printerr ("%s: thunar-peek %s\n", T ("Aufruf", "Usage"), T ("DATEI…", "FILE…"));
      return 2;
    }

  gtk_source_style_scheme_manager_append_search_path (gtk_source_style_scheme_manager_get_default (),
                                                      g_getenv ("THUNAR_PEEK_DATA") ? g_getenv ("THUNAR_PEEK_DATA") : DATADIR);
  build_window ();
  use_monitor (gdk_display_get_monitor (gdk_display_get_default (), 0));

  if (server)
    {
      GInputStream     *in = g_unix_input_stream_new (STDIN_FILENO, FALSE);
      GDataInputStream *lines = g_data_input_stream_new (in);
      signal (SIGPIPE, SIG_IGN);
      g_data_input_stream_read_line_async (lines, 0, NULL, got_line, NULL);
      g_timeout_add_full (G_PRIORITY_LOW, 300, warm_up, NULL, NULL);
    }
  else
    {
      cli_files = argv + 1;
      cli_n = argc - 1;
      cli_step (0);
    }
  gtk_main ();
  _exit (0);      /* do not wait for running readers or mpv threads */
}

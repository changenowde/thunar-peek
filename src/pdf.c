/* SPDX-License-Identifier: GPL-2.0-or-later */
/* PDF view: continuous scrolling; pages are rendered in a worker thread once
 * they become visible. */
#include "peek.h"
#include <poppler.h>

#define GAP 10

struct PdfDoc
{
  gint             ref;
  PopplerDocument *doc;
  GMutex           lock;       /* poppler: only one thread per document at a time */
  int              n;
  double          *w, *h;
};

PdfDoc *
pdf_open (const char *path, GError **error)
{
  g_autofree char *uri = g_filename_to_uri (path, NULL, error);
  PopplerDocument *pd = uri ? poppler_document_new_from_file (uri, NULL, error) : NULL;
  if (!pd)
    return NULL;
  PdfDoc *d = g_new0 (PdfDoc, 1);
  d->ref = 1;
  d->doc = pd;
  g_mutex_init (&d->lock);
  d->n = MIN (poppler_document_get_n_pages (pd), 3000);
  d->w = g_new0 (double, d->n + 1);
  d->h = g_new0 (double, d->n + 1);
  for (int i = 0; i < d->n; i++)
    {
      PopplerPage *p = poppler_document_get_page (pd, i);
      if (p)
        {
          poppler_page_get_size (p, &d->w[i], &d->h[i]);
          g_object_unref (p);
        }
      if (d->w[i] < 1 || d->h[i] < 1)
        d->w[i] = 595, d->h[i] = 842;
    }
  if (d->n == 0)
    {
      pdf_unref (d);
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "empty");
      return NULL;
    }
  return d;
}

void
pdf_unref (PdfDoc *d)
{
  if (!d || !g_atomic_int_dec_and_test (&d->ref))
    return;
  g_object_unref (d->doc);
  g_mutex_clear (&d->lock);
  g_free (d->w);
  g_free (d->h);
  g_free (d);
}

int  pdf_pages (PdfDoc *d) { return d->n; }
void pdf_first_size (PdfDoc *d, double *w, double *h) { *w = d->w[0]; *h = d->h[0]; }

/* ---------- Widget ---------- */

typedef struct
{
  GtkDrawingArea   parent;
  PdfDoc          *doc;
  GtkAdjustment   *hadj, *vadj;
  gulong           vadj_id;
  int              width;       /* width that y and the pages were computed for */
  double          *y;           /* n+1 top edges */
  cairo_surface_t **page;
  guchar          *busy;
  GCancellable    *cancel;      /* belongs to the current width */
} PdfView;
typedef GtkDrawingAreaClass PdfViewClass;

enum { P0, P_HADJ, P_VADJ, P_HPOL, P_VPOL };
static GType pdf_view_get_type (void);
G_DEFINE_TYPE_WITH_CODE (PdfView, pdf_view, GTK_TYPE_DRAWING_AREA,
                         G_IMPLEMENT_INTERFACE (GTK_TYPE_SCROLLABLE, NULL))

typedef struct { PdfDoc *doc; int i, w, h, scale; } Job;

static void
job_free (Job *j)
{
  pdf_unref (j->doc);
  g_free (j);
}

static void
render_thread (GTask *task, gpointer src, gpointer data, GCancellable *c)
{
  Job *j = data;
  g_mutex_lock (&j->doc->lock);
  if (g_cancellable_is_cancelled (c))
    {
      g_mutex_unlock (&j->doc->lock);
      g_task_return_pointer (task, NULL, NULL);
      return;
    }
  int              pw = j->w * j->scale, ph = j->h * j->scale;
  cairo_surface_t *s = cairo_image_surface_create (CAIRO_FORMAT_RGB24, pw, ph);
  cairo_t         *cr = cairo_create (s);
  PopplerPage     *p = poppler_document_get_page (j->doc->doc, j->i);
  cairo_set_source_rgb (cr, 1, 1, 1);
  cairo_paint (cr);
  if (p)
    {
      cairo_scale (cr, pw / j->doc->w[j->i], ph / j->doc->h[j->i]);
      poppler_page_render (p, cr);
      g_object_unref (p);
    }
  cairo_destroy (cr);
  cairo_surface_set_device_scale (s, j->scale, j->scale);
  g_mutex_unlock (&j->doc->lock);
  g_task_return_pointer (task, s, (GDestroyNotify) cairo_surface_destroy);
}

static void
render_done (GObject *obj, GAsyncResult *res, gpointer data)
{
  PdfView         *v = (PdfView *) obj;
  GTask           *t = G_TASK (res);
  Job             *j = g_task_get_task_data (t);
  gboolean         stale = g_task_get_cancellable (t) != v->cancel;
  cairo_surface_t *s = g_task_propagate_pointer (t, NULL);

  if (stale || !s || !v->page)
    {
      if (s)
        cairo_surface_destroy (s);
      return;
    }
  v->busy[j->i] = FALSE;
  g_clear_pointer (&v->page[j->i], cairo_surface_destroy);
  v->page[j->i] = s;
  gtk_widget_queue_draw (GTK_WIDGET (v));
}

static void
request_page (PdfView *v, int i)
{
  if (i < 0 || i >= v->doc->n || v->page[i] || v->busy[i])
    return;
  Job *j = g_new0 (Job, 1);
  g_atomic_int_inc (&v->doc->ref);
  j->doc = v->doc;
  j->i = i;
  j->w = v->width;
  j->h = MAX (1, (int) (v->width * v->doc->h[i] / v->doc->w[i]));
  j->scale = gtk_widget_get_scale_factor (GTK_WIDGET (v));
  v->busy[i] = TRUE;
  GTask *t = g_task_new (v, v->cancel, render_done, NULL);
  g_task_set_check_cancellable (t, FALSE);
  g_task_set_task_data (t, j, (GDestroyNotify) job_free);
  g_task_run_in_thread (t, render_thread);
  g_object_unref (t);
}

static void
drop_pages (PdfView *v)
{
  if (v->cancel)
    g_cancellable_cancel (v->cancel);
  g_clear_object (&v->cancel);
  for (int i = 0; v->page && i < v->doc->n; i++)
    if (v->page[i])
      cairo_surface_destroy (v->page[i]);
  g_clear_pointer (&v->page, g_free);
  g_clear_pointer (&v->busy, g_free);
}

static void
pdf_view_size_allocate (GtkWidget *w, GtkAllocation *a)
{
  PdfView *v = (PdfView *) w;
  double   pos = 0;

  GTK_WIDGET_CLASS (pdf_view_parent_class)->size_allocate (w, a);
  if (a->width < 2)
    return;
  if (a->width != v->width)
    {
      if (v->vadj && v->width)
        pos = gtk_adjustment_get_value (v->vadj) / v->y[v->doc->n];
      drop_pages (v);
      v->width = a->width;
      v->cancel = g_cancellable_new ();
      v->page = g_new0 (cairo_surface_t *, v->doc->n);
      v->busy = g_new0 (guchar, v->doc->n);
      v->y[0] = 0;
      for (int i = 0; i < v->doc->n; i++)
        v->y[i + 1] = v->y[i] + (int) (v->width * v->doc->h[i] / v->doc->w[i]) + GAP;
      pos *= v->y[v->doc->n];
    }
  else if (v->vadj)
    pos = gtk_adjustment_get_value (v->vadj);
  if (v->vadj)
    {
      double upper = MAX (a->height, v->y[v->doc->n] - GAP);
      gtk_adjustment_configure (v->vadj, CLAMP (pos, 0, upper - a->height), 0, upper,
                                a->height * .1, a->height * .9, a->height);
    }
  if (v->hadj)
    gtk_adjustment_configure (v->hadj, 0, 0, a->width, 1, a->width, a->width);
}

static gboolean
pdf_view_draw (GtkWidget *w, cairo_t *cr)
{
  PdfView *v = (PdfView *) w;
  double   top = v->vadj ? gtk_adjustment_get_value (v->vadj) : 0;
  int      height = gtk_widget_get_allocated_height (w), first = -1, last = -1;

  if (!v->page)
    return TRUE;
  for (int i = 0; i < v->doc->n; i++)
    {
      if (v->y[i + 1] <= top)
        continue;
      if (v->y[i] >= top + height)
        break;
      if (first < 0)
        first = i;
      last = i;
      double y = (int) (v->y[i] - top);
      if (v->page[i])
        {
          cairo_set_source_surface (cr, v->page[i], 0, y);
          cairo_paint (cr);
        }
      else
        {
          cairo_set_source_rgb (cr, 1, 1, 1);
          cairo_rectangle (cr, 0, y, v->width, v->y[i + 1] - v->y[i] - GAP);
          cairo_fill (cr);
          request_page (v, i);
        }
    }
  if (first >= 0)
    {
      request_page (v, last + 1);
      request_page (v, first - 1);
      for (int i = 0; i < v->doc->n; i++)      /* free pages that are far away */
        if (v->page[i] && (i < first - 3 || i > last + 3))
          g_clear_pointer (&v->page[i], cairo_surface_destroy);
    }
  return TRUE;
}

static void
set_vadj (PdfView *v, GtkAdjustment *a)
{
  if (v->vadj)
    g_signal_handler_disconnect (v->vadj, v->vadj_id);
  g_clear_object (&v->vadj);
  if (a)
    {
      v->vadj = g_object_ref_sink (a);
      v->vadj_id = g_signal_connect_swapped (a, "value-changed", G_CALLBACK (gtk_widget_queue_draw), v);
    }
}

static void
pdf_view_set_property (GObject *o, guint id, const GValue *val, GParamSpec *ps)
{
  PdfView *v = (PdfView *) o;
  if (id == P_VADJ)
    set_vadj (v, g_value_get_object (val));
  else if (id == P_HADJ)
    {
      GtkAdjustment *a = g_value_get_object (val);
      g_clear_object (&v->hadj);
      v->hadj = a ? g_object_ref_sink (a) : NULL;
    }
}

static void
pdf_view_get_property (GObject *o, guint id, GValue *val, GParamSpec *ps)
{
  PdfView *v = (PdfView *) o;
  if (id == P_VADJ)
    g_value_set_object (val, v->vadj);
  else if (id == P_HADJ)
    g_value_set_object (val, v->hadj);
  else
    g_value_set_enum (val, GTK_SCROLL_MINIMUM);
}

static void
pdf_view_dispose (GObject *o)
{
  PdfView *v = (PdfView *) o;
  if (v->doc)
    drop_pages (v);
  set_vadj (v, NULL);
  g_clear_object (&v->hadj);
  g_clear_pointer (&v->doc, pdf_unref);
  g_clear_pointer (&v->y, g_free);
  G_OBJECT_CLASS (pdf_view_parent_class)->dispose (o);
}

static void
pdf_view_class_init (PdfViewClass *k)
{
  GObjectClass *oc = G_OBJECT_CLASS (k);
  oc->set_property = pdf_view_set_property;
  oc->get_property = pdf_view_get_property;
  oc->dispose = pdf_view_dispose;
  GTK_WIDGET_CLASS (k)->draw = pdf_view_draw;
  GTK_WIDGET_CLASS (k)->size_allocate = pdf_view_size_allocate;
  g_object_class_override_property (oc, P_HADJ, "hadjustment");
  g_object_class_override_property (oc, P_VADJ, "vadjustment");
  g_object_class_override_property (oc, P_HPOL, "hscroll-policy");
  g_object_class_override_property (oc, P_VPOL, "vscroll-policy");
}

static void
pdf_view_init (PdfView *v)
{
  gtk_widget_add_events (GTK_WIDGET (v), GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK | GDK_TOUCH_MASK);
}

GtkWidget *
pdf_view_new (PdfDoc *doc)
{
  PdfView *v = g_object_new (pdf_view_get_type (), NULL);
  v->doc = doc;
  v->y = g_new0 (double, doc->n + 1);
  GtkWidget *sw = gtk_scrolled_window_new (NULL, NULL);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (sw), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_container_add (GTK_CONTAINER (sw), GTK_WIDGET (v));
  return sw;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Video and audio through libmpv.
 *
 * libmpv is loaded at run time: it costs no startup time, is optional, and
 * building does not need mpv's development package. The few parts of the
 * stable libmpv 2 API that are used are declared here. */
#include "peek.h"
#include <dlfcn.h>
#include <stdint.h>
#include <math.h>
#include <epoxy/gl.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/gdkx.h>
#endif

typedef struct mpv_handle mpv_handle;
typedef struct mpv_render_context mpv_render_context;
typedef struct { int event_id, error; uint64_t reply_userdata; void *data; } mpv_event;
typedef struct { const char *name; int format; void *data; } mpv_event_property;
typedef struct { int type; void *data; } mpv_render_param;
typedef struct { void *(*get_proc_address) (void *, const char *); void *ctx; } mpv_opengl_init_params;
typedef struct { int fbo, w, h, internal_format; } mpv_opengl_fbo;
enum { MPV_FORMAT_FLAG = 3, MPV_FORMAT_INT64 = 4, MPV_FORMAT_DOUBLE = 5 };
enum { MPV_EVENT_NONE = 0, MPV_EVENT_END_FILE = 7, MPV_EVENT_FILE_LOADED = 8,
       MPV_EVENT_VIDEO_RECONFIG = 17, MPV_EVENT_PROPERTY_CHANGE = 22 };
enum { MPV_RENDER_PARAM_API_TYPE = 1, MPV_RENDER_PARAM_OPENGL_INIT_PARAMS = 2,
       MPV_RENDER_PARAM_OPENGL_FBO = 3, MPV_RENDER_PARAM_FLIP_Y = 4,
       MPV_RENDER_PARAM_SW_SIZE = 17, MPV_RENDER_PARAM_SW_FORMAT = 18,
       MPV_RENDER_PARAM_SW_STRIDE = 19, MPV_RENDER_PARAM_SW_POINTER = 20 };

#define API(X)                                                                                  \
  X (mpv_handle *, create, (void))                                                              \
  X (int, initialize, (mpv_handle *))                                                           \
  X (void, terminate_destroy, (mpv_handle *))                                                   \
  X (int, set_option_string, (mpv_handle *, const char *, const char *))                        \
  X (int, command_async, (mpv_handle *, uint64_t, const char **))                               \
  X (int, set_property_async, (mpv_handle *, uint64_t, const char *, int, void *))              \
  X (int, get_property, (mpv_handle *, const char *, int, void *))                              \
  X (int, observe_property, (mpv_handle *, uint64_t, const char *, int))                        \
  X (mpv_event *, wait_event, (mpv_handle *, double))                                           \
  X (void, set_wakeup_callback, (mpv_handle *, void (*) (void *), void *))                      \
  X (int, render_context_create, (mpv_render_context **, mpv_handle *, mpv_render_param *))     \
  X (void, render_context_set_update_callback, (mpv_render_context *, void (*) (void *), void *)) \
  X (uint64_t, render_context_update, (mpv_render_context *))                                   \
  X (int, render_context_render, (mpv_render_context *, mpv_render_param *))                    \
  X (void, render_context_free, (mpv_render_context *))
#define DECL(ret, name, args) static ret (*m_##name) args;
API (DECL)

static gpointer
load_lib (gpointer unused)
{
  void *lib = dlopen ("libmpv.so.2", RTLD_NOW | RTLD_LOCAL);
  if (!lib)
    return GINT_TO_POINTER (0);
#define LOAD(ret, name, args)                                 \
  if (!(*(void **) &m_##name = dlsym (lib, "mpv_" #name)))    \
    return GINT_TO_POINTER (0);
  API (LOAD)
  return GINT_TO_POINTER (1);
}

static GOnce lib_once = G_ONCE_INIT;
gboolean media_available (void) { return GPOINTER_TO_INT (g_once (&lib_once, load_lib, NULL)); }
static gpointer preload_thread (gpointer d) { media_available (); return NULL; }
void media_preload (void) { g_thread_unref (g_thread_new ("mpv-load", preload_thread, NULL)); }

/* ---------- */

typedef struct
{
  guint               id;
  mpv_handle         *mpv;
  mpv_render_context *rc;
  char               *path;
  gboolean            audio, software, reported, paused, seeking;
  double              duration;
  GtkWidget          *root, *stack, *area, *cover, *button, *scale, *time;
  cairo_surface_t    *sw;
  MediaReady          ready;
  gpointer            data;
} Media;

static Media *current;          /* at most one playback */
static guint  next_id = 1;
static gint   events_queued, redraw_queued;

static void
report (Media *m, int w, int h, gboolean failed)
{
  if (m->reported)
    return;
  m->reported = TRUE;
  m->ready (w, h, failed, m->data);
}

static char *
clock_text (double t)
{
  int s = (int) t;
  return s >= 3600 ? g_strdup_printf ("%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60)
                   : g_strdup_printf ("%d:%02d", s / 60, s % 60);
}

static void
set_paused (Media *m, gboolean paused)
{
  int flag = paused;
  m_set_property_async (m->mpv, 0, "pause", MPV_FORMAT_FLAG, &flag);
}

static void
on_property (Media *m, mpv_event_property *p)
{
  if (!p->data)
    return;
  if (!strcmp (p->name, "pause"))
    {
      m->paused = *(int *) p->data;
      gtk_image_set_from_icon_name (GTK_IMAGE (gtk_button_get_image (GTK_BUTTON (m->button))),
                                    m->paused ? "media-playback-start-symbolic" : "media-playback-pause-symbolic",
                                    GTK_ICON_SIZE_BUTTON);
    }
  else if (!strcmp (p->name, "duration"))
    {
      m->duration = *(double *) p->data;
      m->seeking = TRUE;
      gtk_range_set_range (GTK_RANGE (m->scale), 0, MAX (m->duration, .1));
      m->seeking = FALSE;
    }
  else if (!strcmp (p->name, "time-pos"))
    {
      double           t = MAX (0, *(double *) p->data);
      g_autofree char *a = clock_text (t), *b = clock_text (m->duration);
      g_autofree char *s = g_strdup_printf ("%s / %s", a, b);
      gtk_label_set_text (GTK_LABEL (m->time), s);
      m->seeking = TRUE;
      gtk_range_set_value (GTK_RANGE (m->scale), t);
      m->seeking = FALSE;
    }
}

static gboolean
handle_events (gpointer data)
{
  g_atomic_int_set (&events_queued, 0);
  /* report() may replace current, so check every time */
  while (current && current->id == GPOINTER_TO_UINT (data))
    {
      Media     *m = current;
      mpv_event *e = m_wait_event (m->mpv, 0);
      if (e->event_id == MPV_EVENT_NONE)
        break;
      if (e->event_id == MPV_EVENT_PROPERTY_CHANGE)
        on_property (m, e->data);
      else if (e->event_id == MPV_EVENT_END_FILE)
        report (m, 0, 0, TRUE);
      else if (e->event_id == MPV_EVENT_VIDEO_RECONFIG || (e->event_id == MPV_EVENT_FILE_LOADED && m->audio))
        {
          int64_t w = 0, h = 0;
          m_get_property (m->mpv, "dwidth", MPV_FORMAT_INT64, &w);
          m_get_property (m->mpv, "dheight", MPV_FORMAT_INT64, &h);
          if (w > 0 && h > 0)
            {
              gtk_stack_set_visible_child (GTK_STACK (m->stack), m->area);
              report (m, w, h, FALSE);
            }
          else if (m->audio)
            report (m, 0, 0, FALSE);
        }
      else if (e->event_id == MPV_EVENT_FILE_LOADED)
        {
          int64_t id = 0;            /* .mp4/.webm without a video track */
          if (m_get_property (m->mpv, "vid", MPV_FORMAT_INT64, &id) < 0)
            report (m, 0, 0, FALSE);
        }
    }
  return G_SOURCE_REMOVE;
}

static gboolean
handle_redraw (gpointer data)
{
  g_atomic_int_set (&redraw_queued, 0);
  if (current && current->id == GPOINTER_TO_UINT (data) && current->rc)
    if (m_render_context_update (current->rc) & 1)
      {
        if (current->software)
          gtk_widget_queue_draw (current->area);
        else
          gtk_gl_area_queue_render (GTK_GL_AREA (current->area));
      }
  return G_SOURCE_REMOVE;
}

/* mpv calls these two from its own threads */
static void
wakeup (void *id)
{
  if (g_atomic_int_compare_and_exchange (&events_queued, 0, 1))
    g_idle_add_full (G_PRIORITY_DEFAULT, handle_events, id, NULL);
}

static void
rc_update (void *id)
{
  if (g_atomic_int_compare_and_exchange (&redraw_queued, 0, 1))
    g_idle_add_full (G_PRIORITY_HIGH_IDLE, handle_redraw, id, NULL);
}

static void *
gl_proc (void *ctx, const char *name)
{
  static void *(*egl) (const char *), *(*glx) (const char *);
  static gboolean init;
  if (!init)
    {
      void *l;
      init = TRUE;
#ifdef GDK_WINDOWING_X11
      if (GDK_IS_X11_DISPLAY (gdk_display_get_default ()))
        {
          if ((l = dlopen ("libGL.so.1", RTLD_LAZY)))
            *(void **) &glx = dlsym (l, "glXGetProcAddressARB");
        }
      else
#endif
      if ((l = dlopen ("libEGL.so.1", RTLD_LAZY)))
        *(void **) &egl = dlsym (l, "eglGetProcAddress");
    }
  return glx ? glx (name) : egl ? egl (name) : NULL;
}

static void
start (Media *m)
{
  const char *cmd[] = { "loadfile", m->path, NULL };
  m_render_context_set_update_callback (m->rc, rc_update, GUINT_TO_POINTER (m->id));
  m_command_async (m->mpv, 0, cmd);
  if (m->cover)
    gtk_stack_set_visible_child (GTK_STACK (m->stack), m->cover);
}

static gboolean
sw_draw (GtkWidget *w, cairo_t *cr, Media *m)
{
  int f = gtk_widget_get_scale_factor (w);
  int size[2] = { gtk_widget_get_allocated_width (w) * f, gtk_widget_get_allocated_height (w) * f };

  if (!m->rc || size[0] < 2 || size[1] < 2)
    return TRUE;
  if (!m->sw || cairo_image_surface_get_width (m->sw) != size[0] || cairo_image_surface_get_height (m->sw) != size[1])
    {
      g_clear_pointer (&m->sw, cairo_surface_destroy);
      m->sw = cairo_image_surface_create (CAIRO_FORMAT_RGB24, size[0], size[1]);
      cairo_surface_set_device_scale (m->sw, f, f);
    }
  size_t           stride = cairo_image_surface_get_stride (m->sw);
  mpv_render_param p[] = { { MPV_RENDER_PARAM_SW_SIZE, size },
                           { MPV_RENDER_PARAM_SW_FORMAT, G_BYTE_ORDER == G_LITTLE_ENDIAN ? "bgr0" : "0rgb" },
                           { MPV_RENDER_PARAM_SW_STRIDE, &stride },
                           { MPV_RENDER_PARAM_SW_POINTER, cairo_image_surface_get_data (m->sw) },
                           { 0, NULL } };
  cairo_surface_flush (m->sw);
  m_render_context_render (m->rc, p);
  cairo_surface_mark_dirty (m->sw);
  cairo_set_source_surface (cr, m->sw, 0, 0);
  cairo_paint (cr);
  return TRUE;
}

static void
use_software (Media *m)
{
  mpv_render_param p[] = { { MPV_RENDER_PARAM_API_TYPE, "sw" }, { 0, NULL } };
  GtkWidget       *old = m->area;

  m->software = TRUE;
  m->area = gtk_drawing_area_new ();
  g_signal_connect (m->area, "draw", G_CALLBACK (sw_draw), m);
  gtk_widget_show (m->area);
  gtk_container_add (GTK_CONTAINER (m->stack), m->area);
  if (old)
    {
      g_signal_handlers_disconnect_by_data (old, m);
      gtk_widget_hide (old);
    }
  gtk_stack_set_visible_child (GTK_STACK (m->stack), m->area);
  if (m_render_context_create (&m->rc, m->mpv, p) < 0)
    {
      m->rc = NULL;
      report (m, 0, 0, TRUE);
    }
  else
    start (m);
}

static gboolean
use_software_idle (gpointer id)
{
  if (current && current->id == GPOINTER_TO_UINT (id) && !current->rc)
    use_software (current);
  return G_SOURCE_REMOVE;
}

static void
gl_realize (GtkGLArea *area, Media *m)
{
  mpv_opengl_init_params init = { gl_proc, NULL };
  mpv_render_param       p[] = { { MPV_RENDER_PARAM_API_TYPE, "opengl" },
                                 { MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &init },
                                 { 0, NULL } };
  if (m->rc)
    return;
  gtk_gl_area_make_current (area);
  gboolean    bad = gtk_gl_area_get_error (area) != NULL;
  const char *gpu = bad ? NULL : (const char *) glGetString (GL_RENDERER);
  /* Without a real GPU the CPU path is faster, and mpv on llvmpipe sometimes shows only black */
  if (!gpu || strstr (gpu, "llvmpipe") || strstr (gpu, "softpipe"))
    bad = TRUE;
  if (bad || m_render_context_create (&m->rc, m->mpv, p) < 0)
    {
      m->rc = NULL;
      g_idle_add (use_software_idle, GUINT_TO_POINTER (m->id));
      return;
    }
  start (m);
}

static void
free_render (Media *m)
{
  if (!m->rc)
    return;
  if (!m->software)
    gtk_gl_area_make_current (GTK_GL_AREA (m->area));
  m_render_context_free (m->rc);
  m->rc = NULL;
}

static void gl_unrealize (GtkGLArea *area, Media *m) { free_render (m); }

static gboolean
gl_render (GtkGLArea *area, GdkGLContext *ctx, Media *m)
{
  if (!m->rc)
    return TRUE;
  int fbo = 0, flip = 1, f = gtk_widget_get_scale_factor (GTK_WIDGET (area));
  glGetIntegerv (GL_DRAW_FRAMEBUFFER_BINDING, &fbo);
  mpv_opengl_fbo target = { fbo, gtk_widget_get_allocated_width (GTK_WIDGET (area)) * f,
                            gtk_widget_get_allocated_height (GTK_WIDGET (area)) * f, 0 };
  mpv_render_param p[] = { { MPV_RENDER_PARAM_OPENGL_FBO, &target }, { MPV_RENDER_PARAM_FLIP_Y, &flip }, { 0, NULL } };
  m_render_context_render (m->rc, p);
  return TRUE;
}

static gpointer
terminate_thread (gpointer mpv)
{
  m_terminate_destroy (mpv);     /* may take a while, so not in the UI thread */
  return NULL;
}

static void
root_destroy (GtkWidget *w, Media *m)
{
  if (current == m)
    current = NULL;
  m_set_wakeup_callback (m->mpv, NULL, NULL);
  free_render (m);
  if (m->area)
    g_signal_handlers_disconnect_by_data (m->area, m);
  g_thread_unref (g_thread_new ("mpv-quit", terminate_thread, m->mpv));
  g_clear_pointer (&m->sw, cairo_surface_destroy);
  g_free (m->path);
  g_free (m);
}

static void
toggle (Media *m)
{
  gboolean eof = 0;
  int      flag = 0;
  if (m_get_property (m->mpv, "eof-reached", MPV_FORMAT_FLAG, &flag) >= 0)
    eof = flag;
  if (eof)
    {
      const char *cmd[] = { "seek", "0", "absolute", NULL };
      m_command_async (m->mpv, 0, cmd);
      set_paused (m, FALSE);
    }
  else
    set_paused (m, !m->paused);
}

static gboolean
clicked (GtkWidget *w, GdkEventButton *e, Media *m)
{
  if (e->type == GDK_BUTTON_PRESS && e->button == 1)
    toggle (m);
  return TRUE;
}

static void
seeked (GtkRange *r, Media *m)
{
  if (m->seeking)
    return;
  char        num[G_ASCII_DTOSTR_BUF_SIZE];
  const char *cmd[] = { "seek", num, "absolute", NULL };
  g_ascii_dtostr (num, sizeof num, gtk_range_get_value (r));
  m_command_async (m->mpv, 0, cmd);
}

GtkWidget *
media_new (const char *path, gboolean audio, GtkWidget *cover, MediaReady ready, gpointer data)
{
  Media *m = g_new0 (Media, 1);
  /* config=no: the user's mpv scripts and profiles must not slow the preview down */
  const char *opts[][2] = { { "config", "no" }, { "vo", "libmpv" }, { "hwdec", "auto-safe" },
                            { "keep-open", "yes" }, { "ytdl", "no" }, { "terminal", "no" },
                            { "audio-display", "embedded-first" }, { "cover-art-auto", "no" },
                            { "load-scripts", "no" }, { "osd-level", "0" }, { "audio-client-name", "thunar-peek" } };

  m->mpv = m_create ();
  if (!m->mpv)
    {
      g_free (m);
      return NULL;
    }
  for (guint i = 0; i < G_N_ELEMENTS (opts); i++)
    m_set_option_string (m->mpv, opts[i][0], opts[i][1]);
  if (g_getenv ("THUNAR_PEEK_LOG"))
    {
      m_set_option_string (m->mpv, "terminal", "yes");
      m_set_option_string (m->mpv, "msg-level", g_getenv ("THUNAR_PEEK_LOG"));
    }
  if (g_getenv ("THUNAR_PEEK_AO"))
    m_set_option_string (m->mpv, "ao", g_getenv ("THUNAR_PEEK_AO"));
  if (m_initialize (m->mpv) < 0)
    {
      m_terminate_destroy (m->mpv);
      g_free (m);
      return NULL;
    }
  m->id = next_id++;
  m->path = g_strdup (path);
  m->audio = audio;
  m->ready = ready;
  m->data = data;
  current = m;
  g_atomic_int_set (&events_queued, 0);
  g_atomic_int_set (&redraw_queued, 0);
  m_observe_property (m->mpv, 0, "pause", MPV_FORMAT_FLAG);
  m_observe_property (m->mpv, 0, "duration", MPV_FORMAT_DOUBLE);
  m_observe_property (m->mpv, 0, "time-pos", MPV_FORMAT_DOUBLE);

  m->root = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *events = gtk_event_box_new ();
  m->stack = gtk_stack_new ();
  gtk_stack_set_homogeneous (GTK_STACK (m->stack), FALSE);
  if (!g_getenv ("THUNAR_PEEK_SOFTWARE"))
    {
      m->area = gtk_gl_area_new ();
      gtk_gl_area_set_auto_render (GTK_GL_AREA (m->area), TRUE);
      g_signal_connect_after (m->area, "realize", G_CALLBACK (gl_realize), m);
      g_signal_connect (m->area, "unrealize", G_CALLBACK (gl_unrealize), m);
      g_signal_connect (m->area, "render", G_CALLBACK (gl_render), m);
      gtk_container_add (GTK_CONTAINER (m->stack), m->area);
    }
  if ((m->cover = cover))
    gtk_container_add (GTK_CONTAINER (m->stack), cover);
  gtk_container_add (GTK_CONTAINER (events), m->stack);
  g_signal_connect (events, "button-press-event", G_CALLBACK (clicked), m);
  gtk_box_pack_start (GTK_BOX (m->root), events, TRUE, TRUE, 0);

  GtkWidget *bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_margin_top (bar, 6);
  m->button = gtk_button_new_from_icon_name ("media-playback-pause-symbolic", GTK_ICON_SIZE_BUTTON);
  gtk_button_set_relief (GTK_BUTTON (m->button), GTK_RELIEF_NONE);
  g_signal_connect_swapped (m->button, "clicked", G_CALLBACK (toggle), m);
  m->scale = gtk_scale_new_with_range (GTK_ORIENTATION_HORIZONTAL, 0, 1, 1);
  gtk_scale_set_draw_value (GTK_SCALE (m->scale), FALSE);
  g_signal_connect (m->scale, "value-changed", G_CALLBACK (seeked), m);
  m->time = gtk_label_new ("0:00");
  gtk_style_context_add_class (gtk_widget_get_style_context (m->time), "peek-dim");
  gtk_box_pack_start (GTK_BOX (bar), m->button, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (bar), m->scale, TRUE, TRUE, 0);
  gtk_box_pack_start (GTK_BOX (bar), m->time, FALSE, FALSE, 4);
  gtk_box_pack_start (GTK_BOX (m->root), bar, FALSE, FALSE, 0);
  gtk_widget_show_all (m->root);

  g_signal_connect (m->root, "destroy", G_CALLBACK (root_destroy), m);
  m_set_wakeup_callback (m->mpv, wakeup, GUINT_TO_POINTER (m->id));
  if (!m->area)
    g_idle_add (use_software_idle, GUINT_TO_POINTER (m->id));
  return m->root;
}

/* Call this once the widget is inside the window: mpv only starts when its output
 * exists, even while the previous file is still being shown. */
void
media_attach (GtkWidget *root)
{
  if (current && current->root == root && current->area)
    gtk_widget_realize (current->area);
}

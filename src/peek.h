/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <gtk/gtk.h>

extern gboolean lang_de;
#define T(de, en) (lang_de ? (de) : (en))

/* pdf.c */
typedef struct PdfDoc PdfDoc;
PdfDoc    *pdf_open (const char *path, GError **error);   /* from any thread */
void       pdf_unref (PdfDoc *doc);
int        pdf_pages (PdfDoc *doc);
void       pdf_first_size (PdfDoc *doc, double *w, double *h);
GtkWidget *pdf_view_new (PdfDoc *doc);                    /* takes the reference */

/* media.c */
typedef void (*MediaReady) (int w, int h, gboolean failed, gpointer data);
gboolean   media_available (void);
void       media_preload (void);
GtkWidget *media_new (const char *path, gboolean audio, GtkWidget *cover, MediaReady ready, gpointer data);
void       media_attach (GtkWidget *media);

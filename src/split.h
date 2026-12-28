/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <gtk/gtk.h>

void     split_init (void);
gboolean split_switch (GtkWidget *view);
GFile   *split_other_directory (GtkWidget *view);   /* NULL if not split */
gboolean split_activate_action (GtkWidget *view, const char *accel_path);
GtkWidget *split_active_page (GtkWindow *win);
char      *split_current_uri (GtkWindow *win);
gboolean   split_go (GtkWindow *win, const char *uri, gboolean other_pane);

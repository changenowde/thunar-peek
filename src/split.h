/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <gtk/gtk.h>

void     split_init (void);
gboolean split_switch (GtkWidget *view);
GFile   *split_other_directory (GtkWidget *view);   /* NULL if not split */
gboolean split_activate_action (GtkWidget *view, const char *accel_path);

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <gtk/gtk.h>

void     jump_open (GtkWindow *win);
gboolean jump_is_open (GtkWidget *toplevel);
void     jump_key (GdkEventKey *ev);      /* every key press while the list is open */

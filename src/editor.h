#ifndef ROOK_EDITOR_H
#define ROOK_EDITOR_H

#include <gtk/gtk.h>

typedef struct _EditorApp EditorApp;

void rook_editor_activate(GtkApplication *application, gpointer user_data);
EditorApp *rook_editor_state_new(GtkApplication *application);
void rook_editor_state_free(EditorApp *app);

#endif

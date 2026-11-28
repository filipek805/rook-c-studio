#include "editor.h"

#include <gtksourceview/gtksource.h>

int main(int argc, char **argv)
{
    gtk_source_init();

    GtkApplication *application = gtk_application_new(
        "dev.rook.CStudio", G_APPLICATION_DEFAULT_FLAGS);
    EditorApp *state = rook_editor_state_new(application);
    g_object_set_data_full(G_OBJECT(application), "rook-editor-state", state,
                           (GDestroyNotify)rook_editor_state_free);

    g_signal_connect(application, "activate",
                     G_CALLBACK(rook_editor_activate), NULL);

    int status = g_application_run(G_APPLICATION(application), argc, argv);
    g_object_unref(application);
    gtk_source_finalize();
    return status;
}

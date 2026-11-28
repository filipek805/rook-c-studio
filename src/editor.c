#include "editor.h"
#include "file_utils.h"

#include <gtksourceview/gtksource.h>
#include <gdk/gdkkeysyms.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdlib.h>
#ifdef ROOK_HAVE_VTE
#include <vte/vte.h>
#endif

#define ROOK_APP_TITLE "Rook C Studio"
#define ROOK_APP_VERSION "0.5.0"
#define ROOK_BUILD_DIR ".rook-build"
#define ROOK_MAX_PROJECT_DEPTH 10
#define ROOK_MAX_PROJECT_FILES 3000
#define ROOK_MAX_BUILD_SOURCES 1000

typedef struct _EditorApp EditorApp;
typedef struct _EditorDoc EditorDoc;

typedef struct {
    EditorApp *app;
    gchar *binary_path;
    gboolean run_after_build;
    gboolean is_running_program;
    gboolean application_held;
    gboolean debug_after_build;
    gchar *working_directory;
    GPtrArray *next_argv;
} ProcessJob;

struct _EditorDoc {
    EditorApp *app;
    GtkWidget *page;
    GtkWidget *view;
    GtkWidget *tab_label;
    GtkSourceBuffer *buffer;
    gchar *path;
};

struct _EditorApp {
    GtkApplication *application;
    GtkWidget *window;
    GtkWidget *notebook;
    GtkWidget *file_list;
    GtkWidget *project_label;
    GtkWidget *output_view;
    GtkWidget *status_label;
    GtkWidget *position_label;
    GtkWidget *compiler_label;
    GtkWidget *build_button;
    GtkWidget *run_button;
    GtkWidget *stop_button;
    GtkWidget *clear_button;
    GtkWidget *bottom_notebook;
    GtkWidget *problems_view;
    GtkListStore *problems_store;
    GtkWidget *terminal_widget;
    GtkWidget *terminal_hint;
    GtkWidget *compiler_settings_label;
    gchar *project_dir;
    gchar *compiler;
    gchar *c_standard;
    gchar *optimization;
    gboolean warnings_enabled;
    gboolean terminal_ready;
    gchar *queued_terminal_command;
    GSubprocess *active_process;
    gboolean closing;
};

static void show_message(EditorApp *app, GtkMessageType type,
                         const gchar *title, const gchar *message);
static void append_output(EditorApp *app, const gchar *text);
static void update_document_tab(EditorDoc *doc);
static void refresh_project_files(EditorApp *app);
static void refresh_project_files_clicked(GtkButton *button, gpointer user_data);
static void set_project_directory(EditorApp *app, const gchar *folder);
static gboolean save_document(EditorDoc *doc);
static void start_build(EditorDoc *doc, gboolean run_after_build, gboolean debug_after_build);
static void open_file_path(EditorApp *app, const gchar *path);
static gboolean save_all_documents(EditorApp *app);
static void terminal_send(EditorApp *app, const gchar *command);
static void on_process_complete(GObject *source_object, GAsyncResult *result,
                                gpointer user_data);

static EditorDoc *current_document(EditorApp *app)
{
    if (app == NULL || app->notebook == NULL)
        return NULL;

    gint page_num = gtk_notebook_get_current_page(GTK_NOTEBOOK(app->notebook));
    if (page_num < 0)
        return NULL;

    GtkWidget *page = gtk_notebook_get_nth_page(GTK_NOTEBOOK(app->notebook), page_num);
    return page != NULL ? g_object_get_data(G_OBJECT(page), "rook-document") : NULL;
}

static void set_status(EditorApp *app, const gchar *message)
{
    if (app->status_label != NULL)
        gtk_label_set_text(GTK_LABEL(app->status_label), message != NULL ? message : "Ready");
}

static void append_output(EditorApp *app, const gchar *text)
{
    if (app->output_view == NULL || app->closing || text == NULL || *text == '\0')
        return;

    GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app->output_view));
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(buffer, &end);
    gtk_text_buffer_insert(buffer, &end, text, -1);
    gtk_text_buffer_get_end_iter(buffer, &end);
    GtkTextMark *mark = gtk_text_buffer_get_insert(buffer);
    gtk_text_view_scroll_to_mark(GTK_TEXT_VIEW(app->output_view), mark, 0.0, FALSE, 0.0, 1.0);
}

enum {
    PROBLEM_PATH,
    PROBLEM_LINE,
    PROBLEM_SEVERITY,
    PROBLEM_MESSAGE,
    PROBLEM_COLUMNS
};

static void clear_problems(EditorApp *app)
{
    if (app->problems_store != NULL)
        gtk_list_store_clear(app->problems_store);
}

static guint parse_diagnostics(EditorApp *app, const gchar *text)
{
    if (app->problems_store == NULL || text == NULL)
        return 0;

    GError *error = NULL;
    GRegex *regex = g_regex_new("^(.+):([0-9]+):([0-9]+): (fatal error|error|warning|note): (.*)$",
                                G_REGEX_OPTIMIZE, 0, &error);
    if (regex == NULL) {
        g_clear_error(&error);
        return 0;
    }

    guint count = 0;
    gchar **lines = g_strsplit(text, "\n", -1);
    for (guint i = 0; lines[i] != NULL; ++i) {
        GMatchInfo *match = NULL;
        if (g_regex_match(regex, lines[i], 0, &match)) {
            gchar *path = g_match_info_fetch(match, 1);
            gchar *line_text = g_match_info_fetch(match, 2);
            gchar *severity = g_match_info_fetch(match, 4);
            gchar *message = g_match_info_fetch(match, 5);
            GtkTreeIter iter;
            gtk_list_store_append(app->problems_store, &iter);
            gtk_list_store_set(app->problems_store, &iter,
                               PROBLEM_PATH, path,
                               PROBLEM_LINE, (gint)g_ascii_strtoll(line_text, NULL, 10),
                               PROBLEM_SEVERITY, severity,
                               PROBLEM_MESSAGE, message,
                               -1);
            g_free(path);
            g_free(line_text);
            g_free(severity);
            g_free(message);
            ++count;
        }
        if (match != NULL)
            g_match_info_free(match);
    }
    g_strfreev(lines);
    g_regex_unref(regex);
    return count;
}

static void problem_row_activated(GtkTreeView *tree, GtkTreePath *path,
                                  GtkTreeViewColumn *column, gpointer user_data)
{
    (void)column;
    EditorApp *app = user_data;
    GtkTreeModel *model = gtk_tree_view_get_model(tree);
    GtkTreeIter iter;
    if (!gtk_tree_model_get_iter(model, &iter, path))
        return;

    gchar *file_path = NULL;
    gint line = 1;
    gtk_tree_model_get(model, &iter, PROBLEM_PATH, &file_path,
                       PROBLEM_LINE, &line, -1);
    if (file_path != NULL) {
        gchar *fallback_root = app->project_dir != NULL ? NULL : g_get_current_dir();
        const gchar *root = app->project_dir != NULL ? app->project_dir : fallback_root;
        gchar *absolute = g_path_is_absolute(file_path) ? g_strdup(file_path) :
            g_build_filename(root, file_path, NULL);
        g_free(fallback_root);
        open_file_path(app, absolute);
        EditorDoc *doc = current_document(app);
        if (doc != NULL) {
            GtkTextIter target;
            gtk_text_buffer_get_iter_at_line(GTK_TEXT_BUFFER(doc->buffer), &target,
                                             MAX(0, line - 1));
            gtk_text_buffer_place_cursor(GTK_TEXT_BUFFER(doc->buffer), &target);
            gtk_text_view_scroll_to_iter(GTK_TEXT_VIEW(doc->view), &target,
                                         0.15, TRUE, 0.0, 0.3);
            gtk_widget_grab_focus(doc->view);
        }
        g_free(absolute);
    }
    g_free(file_path);
}

static void clear_output_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app->output_view));
    gtk_text_buffer_set_text(buffer, "", 0);
}

static void show_message(EditorApp *app, GtkMessageType type,
                         const gchar *title, const gchar *message)
{
    GtkWidget *dialog = gtk_message_dialog_new(
        app != NULL && app->window != NULL ? GTK_WINDOW(app->window) : NULL,
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        type, GTK_BUTTONS_CLOSE, "%s", message != NULL ? message : "");
    gtk_window_set_title(GTK_WINDOW(dialog), title != NULL ? title : ROOK_APP_TITLE);
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
}

static gchar *display_name_for_path(const gchar *path)
{
    if (path == NULL || *path == '\0')
        return g_strdup("Untitled.c");

    gchar *base = g_path_get_basename(path);
    return base;
}

static void update_document_tab(EditorDoc *doc)
{
    if (doc == NULL || doc->tab_label == NULL)
        return;

    gchar *name = display_name_for_path(doc->path);
    gboolean modified = gtk_text_buffer_get_modified(GTK_TEXT_BUFFER(doc->buffer));
    gchar *label = g_strdup_printf("%s%s", name, modified ? "  •" : "");
    gtk_label_set_text(GTK_LABEL(doc->tab_label), label);
    g_free(label);
    g_free(name);
}

static void update_cursor_position(EditorDoc *doc)
{
    if (doc == NULL || doc->app == NULL || doc->app->position_label == NULL)
        return;

    GtkTextIter iter;
    GtkTextBuffer *buffer = GTK_TEXT_BUFFER(doc->buffer);
    gtk_text_buffer_get_iter_at_mark(buffer, &iter, gtk_text_buffer_get_insert(buffer));

    gchar *position = g_strdup_printf("Ln %d, Col %d",
                                      gtk_text_iter_get_line(&iter) + 1,
                                      gtk_text_iter_get_line_offset(&iter) + 1);
    gtk_label_set_text(GTK_LABEL(doc->app->position_label), position);
    g_free(position);
}

static void on_document_modified(GtkTextBuffer *buffer, gpointer user_data)
{
    (void)buffer;
    EditorDoc *doc = user_data;
    update_document_tab(doc);
}

static void on_document_mark_set(GtkTextBuffer *buffer, const GtkTextIter *location,
                                 GtkTextMark *mark, gpointer user_data)
{
    (void)buffer;
    (void)location;
    if (mark == gtk_text_buffer_get_insert(buffer))
        update_cursor_position(user_data);
}

static void free_document(EditorDoc *doc)
{
    if (doc == NULL)
        return;

    if (doc->buffer != NULL)
        g_signal_handlers_disconnect_by_data(doc->buffer, doc);
    g_free(doc->path);
    g_free(doc);
}

static gboolean confirm_discard(EditorDoc *doc)
{
    if (doc == NULL || !gtk_text_buffer_get_modified(GTK_TEXT_BUFFER(doc->buffer)))
        return TRUE;

    gchar *name = display_name_for_path(doc->path);
    gchar *message = g_strdup_printf("Save changes to %s before closing?", name);
    GtkWidget *dialog = gtk_message_dialog_new(
        GTK_WINDOW(doc->app->window), GTK_DIALOG_MODAL,
        GTK_MESSAGE_WARNING, GTK_BUTTONS_NONE, "%s", message);
    gtk_dialog_add_buttons(GTK_DIALOG(dialog),
                           "Cancel", GTK_RESPONSE_CANCEL,
                           "Discard", GTK_RESPONSE_NO,
                           "Save", GTK_RESPONSE_YES,
                           NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_YES);
    gint response = gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);

    g_free(name);
    g_free(message);

    if (response == GTK_RESPONSE_YES)
        return save_document(doc);
    return response == GTK_RESPONSE_NO;
}

static void close_document(EditorDoc *doc)
{
    if (doc == NULL || !confirm_discard(doc))
        return;

    EditorApp *app = doc->app;
    gint page_num = gtk_notebook_page_num(GTK_NOTEBOOK(app->notebook), doc->page);
    g_object_set_data(G_OBJECT(doc->page), "rook-document", NULL);
    if (page_num >= 0)
        gtk_notebook_remove_page(GTK_NOTEBOOK(app->notebook), page_num);
    free_document(doc);

    if (gtk_notebook_get_n_pages(GTK_NOTEBOOK(app->notebook)) == 0)
        set_status(app, "Ready");
}

static void on_close_tab_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    close_document(user_data);
}

static void on_tab_page_switched(GtkNotebook *notebook, GtkWidget *page,
                                 guint page_num, gpointer user_data)
{
    (void)notebook;
    (void)page_num;
    EditorApp *app = user_data;
    EditorDoc *doc = g_object_get_data(G_OBJECT(page), "rook-document");
    if (doc != NULL) {
        update_cursor_position(doc);
        if (doc->path != NULL)
            set_status(app, doc->path);
        else
            set_status(app, "Unsaved file");
    }
}

static EditorDoc *create_document(EditorApp *app, const gchar *path,
                                  const gchar *contents)
{
    EditorDoc *doc = g_new0(EditorDoc, 1);
    doc->app = app;
    doc->path = path != NULL ? g_canonicalize_filename(path, NULL) : NULL;

    doc->buffer = gtk_source_buffer_new(NULL);
    GtkSourceLanguageManager *language_manager = gtk_source_language_manager_get_default();
    GtkSourceLanguage *language = path != NULL ?
        gtk_source_language_manager_guess_language(language_manager, path, NULL) :
        gtk_source_language_manager_get_language(language_manager, "c");
    if (language == NULL)
        language = gtk_source_language_manager_get_language(language_manager, "c");
    if (language != NULL)
        gtk_source_buffer_set_language(doc->buffer, language);

    GtkSourceStyleSchemeManager *scheme_manager = gtk_source_style_scheme_manager_get_default();
    GtkSourceStyleScheme *scheme = gtk_source_style_scheme_manager_get_scheme(scheme_manager, "oblivion");
    if (scheme == NULL)
        scheme = gtk_source_style_scheme_manager_get_scheme(scheme_manager, "classic");
    if (scheme != NULL)
        gtk_source_buffer_set_style_scheme(doc->buffer, scheme);
    gtk_source_buffer_set_highlight_matching_brackets(doc->buffer, TRUE);

    doc->view = gtk_source_view_new_with_buffer(doc->buffer);
    g_object_unref(doc->buffer);
    doc->buffer = GTK_SOURCE_BUFFER(gtk_text_view_get_buffer(GTK_TEXT_VIEW(doc->view)));

    gtk_source_view_set_show_line_numbers(GTK_SOURCE_VIEW(doc->view), TRUE);
    gtk_source_view_set_show_line_marks(GTK_SOURCE_VIEW(doc->view), TRUE);
    gtk_source_view_set_highlight_current_line(GTK_SOURCE_VIEW(doc->view), TRUE);
    gtk_source_view_set_auto_indent(GTK_SOURCE_VIEW(doc->view), TRUE);
    gtk_source_view_set_insert_spaces_instead_of_tabs(GTK_SOURCE_VIEW(doc->view), TRUE);
    gtk_source_view_set_tab_width(GTK_SOURCE_VIEW(doc->view), 4);
    gtk_source_view_set_indent_width(GTK_SOURCE_VIEW(doc->view), 4);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(doc->view), GTK_WRAP_NONE);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(doc->view), 8);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(doc->view), 12);
    gtk_widget_set_name(doc->view, "rook-source-view");

    doc->page = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(doc->page),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(doc->page), doc->view);

    if (contents != NULL)
        gtk_text_buffer_set_text(GTK_TEXT_BUFFER(doc->buffer), contents, -1);
    gtk_text_buffer_set_modified(GTK_TEXT_BUFFER(doc->buffer), FALSE);

    g_signal_connect(doc->buffer, "modified-changed",
                     G_CALLBACK(on_document_modified), doc);
    g_signal_connect(doc->buffer, "mark-set",
                     G_CALLBACK(on_document_mark_set), doc);

    GtkWidget *tab_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    doc->tab_label = gtk_label_new("Untitled.c");
    gtk_widget_set_halign(doc->tab_label, GTK_ALIGN_START);
    GtkWidget *close_button = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(close_button), GTK_RELIEF_NONE);
    gtk_widget_set_tooltip_text(close_button, "Close tab");
    gtk_widget_set_focus_on_click(close_button, FALSE);
    gtk_widget_set_size_request(close_button, 22, 22);
    gtk_box_pack_start(GTK_BOX(tab_box), doc->tab_label, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(tab_box), close_button, FALSE, FALSE, 0);

    g_object_set_data(G_OBJECT(doc->page), "rook-document", doc);
    g_signal_connect(close_button, "clicked", G_CALLBACK(on_close_tab_clicked), doc);

    gint page_num = gtk_notebook_append_page(GTK_NOTEBOOK(app->notebook), doc->page, tab_box);
    gtk_notebook_set_tab_reorderable(GTK_NOTEBOOK(app->notebook), doc->page, TRUE);
    gtk_widget_show_all(doc->page);
    gtk_widget_show_all(tab_box);
    gtk_notebook_set_current_page(GTK_NOTEBOOK(app->notebook), page_num);

    update_document_tab(doc);
    update_cursor_position(doc);
    gtk_widget_grab_focus(doc->view);
    return doc;
}

static gboolean save_document_to_path(EditorDoc *doc, const gchar *path)
{
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(GTK_TEXT_BUFFER(doc->buffer), &start, &end);
    gchar *contents = gtk_text_buffer_get_text(GTK_TEXT_BUFFER(doc->buffer), &start, &end, TRUE);
    GError *error = NULL;
    gboolean ok = g_file_set_contents(path, contents, -1, &error);
    g_free(contents);

    if (!ok) {
        show_message(doc->app, GTK_MESSAGE_ERROR, "Could not save file", error->message);
        g_clear_error(&error);
        return FALSE;
    }

    g_free(doc->path);
    doc->path = g_canonicalize_filename(path, NULL);
    gtk_text_buffer_set_modified(GTK_TEXT_BUFFER(doc->buffer), FALSE);
    update_document_tab(doc);
    set_status(doc->app, doc->path);
    refresh_project_files(doc->app);
    return TRUE;
}

static gboolean save_document(EditorDoc *doc)
{
    if (doc == NULL)
        return FALSE;

    if (doc->path != NULL)
        return save_document_to_path(doc, doc->path);

    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        "Save C source", GTK_WINDOW(doc->app->window), GTK_FILE_CHOOSER_ACTION_SAVE,
        "Cancel", GTK_RESPONSE_CANCEL, "Save", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), "main.c");

    gint response = gtk_dialog_run(GTK_DIALOG(dialog));
    gboolean saved = FALSE;
    if (response == GTK_RESPONSE_ACCEPT) {
        gchar *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        saved = save_document_to_path(doc, path);
        g_free(path);
    }
    gtk_widget_destroy(dialog);
    return saved;
}

static void new_file_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    create_document(user_data, NULL, "");
}

static void open_file_path(EditorApp *app, const gchar *path)
{
    if (path == NULL || !g_file_test(path, G_FILE_TEST_IS_REGULAR))
        return;

    gchar *canonical = g_canonicalize_filename(path, NULL);
    gint pages = gtk_notebook_get_n_pages(GTK_NOTEBOOK(app->notebook));
    for (gint i = 0; i < pages; ++i) {
        GtkWidget *page = gtk_notebook_get_nth_page(GTK_NOTEBOOK(app->notebook), i);
        EditorDoc *existing = g_object_get_data(G_OBJECT(page), "rook-document");
        if (existing != NULL && existing->path != NULL && g_strcmp0(existing->path, canonical) == 0) {
            gtk_notebook_set_current_page(GTK_NOTEBOOK(app->notebook), i);
            g_free(canonical);
            return;
        }
    }

    gchar *contents = NULL;
    gsize length = 0;
    GError *error = NULL;
    if (!g_file_get_contents(canonical, &contents, &length, &error)) {
        show_message(app, GTK_MESSAGE_ERROR, "Could not open file", error->message);
        g_clear_error(&error);
        g_free(canonical);
        return;
    }

    if (!g_utf8_validate(contents, (gssize)length, NULL)) {
        show_message(app, GTK_MESSAGE_ERROR, "Unsupported file",
                     "This editor expects UTF-8 text files.");
        g_free(contents);
        g_free(canonical);
        return;
    }

    create_document(app, canonical, contents);
    set_status(app, canonical);
    g_free(contents);
    g_free(canonical);
}

static void open_file_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        "Open C source", GTK_WINDOW(app->window), GTK_FILE_CHOOSER_ACTION_OPEN,
        "Cancel", GTK_RESPONSE_CANCEL, "Open", GTK_RESPONSE_ACCEPT, NULL);
    GtkFileFilter *source_filter = gtk_file_filter_new();
    gtk_file_filter_set_name(source_filter, "C source files");
    gtk_file_filter_add_pattern(source_filter, "*.c");
    gtk_file_filter_add_pattern(source_filter, "*.h");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), source_filter);
    gtk_file_chooser_set_filter(GTK_FILE_CHOOSER(dialog), source_filter);
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(dialog), TRUE);

    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        GSList *paths = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(dialog));
        for (GSList *item = paths; item != NULL; item = item->next)
            open_file_path(app, item->data);
        g_slist_free_full(paths, g_free);
    }
    gtk_widget_destroy(dialog);
}

static void save_file_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    EditorDoc *doc = current_document(app);
    if (doc != NULL)
        save_document(doc);
}

static void save_as_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    EditorDoc *doc = current_document(app);
    if (doc == NULL)
        return;

    gchar *old_path = g_strdup(doc->path);
    g_clear_pointer(&doc->path, g_free);
    gboolean saved = save_document(doc);
    if (!saved) {
        g_free(doc->path);
        doc->path = old_path;
        update_document_tab(doc);
    } else {
        g_free(old_path);
    }
}

static gboolean save_all_documents(EditorApp *app)
{
    gint pages = gtk_notebook_get_n_pages(GTK_NOTEBOOK(app->notebook));
    for (gint i = 0; i < pages; ++i) {
        GtkWidget *page = gtk_notebook_get_nth_page(GTK_NOTEBOOK(app->notebook), i);
        EditorDoc *doc = g_object_get_data(G_OBJECT(page), "rook-document");
        if (doc != NULL && gtk_text_buffer_get_modified(GTK_TEXT_BUFFER(doc->buffer))) {
            gtk_notebook_set_current_page(GTK_NOTEBOOK(app->notebook), i);
            if (!save_document(doc))
                return FALSE;
        }
    }
    return TRUE;
}

static void save_all_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    if (save_all_documents(app))
        set_status(app, "All files saved");
}

static void go_to_line_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    EditorDoc *doc = current_document(app);
    if (doc == NULL)
        return;

    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        "Go to line", GTK_WINDOW(app->window), GTK_DIALOG_MODAL,
        "Cancel", GTK_RESPONSE_CANCEL, "Go", GTK_RESPONSE_ACCEPT, NULL);
    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Line number");
    gtk_entry_set_input_purpose(GTK_ENTRY(entry), GTK_INPUT_PURPOSE_NUMBER);
    gtk_box_pack_start(GTK_BOX(content), entry, TRUE, TRUE, 12);
    gtk_widget_show_all(dialog);
    gtk_widget_grab_focus(entry);

    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        const gchar *text = gtk_entry_get_text(GTK_ENTRY(entry));
        gchar *end = NULL;
        long line = strtol(text, &end, 10);
        if (end != text && *end == '\0' && line > 0) {
            GtkTextIter iter;
            gtk_text_buffer_get_iter_at_line(GTK_TEXT_BUFFER(doc->buffer), &iter,
                                             (gint)MIN(line - 1, G_MAXINT));
            gtk_text_buffer_place_cursor(GTK_TEXT_BUFFER(doc->buffer), &iter);
            gtk_text_view_scroll_to_iter(GTK_TEXT_VIEW(doc->view), &iter,
                                         0.15, TRUE, 0.0, 0.3);
            gtk_widget_grab_focus(doc->view);
        }
    }
    gtk_widget_destroy(dialog);
}

static void format_document_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    EditorDoc *doc = current_document(app);
    if (doc == NULL)
        return;
    if (!save_document(doc))
        return;

    gchar *formatter = g_find_program_in_path("clang-format");
    if (formatter == NULL) {
        show_message(app, GTK_MESSAGE_INFO, "clang-format not found",
                     "Install clang-format to use automatic formatting.");
        return;
    }

    gchar *argv[] = { formatter, "-i", doc->path, NULL };
    gchar *stdout_text = NULL;
    gchar *stderr_text = NULL;
    gint exit_status = 0;
    GError *error = NULL;
    gboolean spawned = g_spawn_sync(NULL, argv, NULL, G_SPAWN_DEFAULT, NULL, NULL,
                                    &stdout_text, &stderr_text, &exit_status, &error);
    g_free(stdout_text);
    g_free(formatter);
    if (!spawned || exit_status != 0) {
        const gchar *message = error != NULL ? error->message :
                               (stderr_text != NULL ? stderr_text : "clang-format failed.");
        show_message(app, GTK_MESSAGE_ERROR, "Formatting failed", message);
        g_clear_error(&error);
        g_free(stderr_text);
        return;
    }
    g_free(stderr_text);

    gchar *contents = NULL;
    gsize length = 0;
    if (g_file_get_contents(doc->path, &contents, &length, &error)) {
        gtk_text_buffer_set_text(GTK_TEXT_BUFFER(doc->buffer), contents, (gint)length);
        gtk_text_buffer_set_modified(GTK_TEXT_BUFFER(doc->buffer), FALSE);
        update_document_tab(doc);
        set_status(app, "Formatted with clang-format");
        g_free(contents);
    } else {
        show_message(app, GTK_MESSAGE_ERROR, "Could not reload formatted file", error->message);
        g_clear_error(&error);
    }
}

static gint compare_names(gconstpointer a, gconstpointer b)
{
    const gchar *left = *(gchar * const *)a;
    const gchar *right = *(gchar * const *)b;
    return g_ascii_strcasecmp(left, right);
}

static void add_project_files(EditorApp *app, const gchar *directory,
                              guint depth, guint *count)
{
    if (depth > ROOK_MAX_PROJECT_DEPTH || *count >= ROOK_MAX_PROJECT_FILES)
        return;

    GDir *dir = g_dir_open(directory, 0, NULL);
    if (dir == NULL)
        return;

    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    const gchar *name;
    while ((name = g_dir_read_name(dir)) != NULL) {
        if (!rook_should_skip_entry(name))
            g_ptr_array_add(names, g_strdup(name));
    }
    g_dir_close(dir);
    g_ptr_array_sort(names, compare_names);

    for (guint i = 0; i < names->len && *count < ROOK_MAX_PROJECT_FILES; ++i) {
        const gchar *entry_name = g_ptr_array_index(names, i);
        gchar *full_path = g_build_filename(directory, entry_name, NULL);

        if (g_file_test(full_path, G_FILE_TEST_IS_DIR)) {
            add_project_files(app, full_path, depth + 1, count);
        } else if (rook_is_c_source_path(full_path)) {
            GtkWidget *row = gtk_list_box_row_new();
            GtkWidget *label = gtk_label_new(NULL);
            GFile *root_file = g_file_new_for_path(app->project_dir);
            GFile *entry_file = g_file_new_for_path(full_path);
            gchar *relative = g_file_get_relative_path(root_file, entry_file);
            if (relative == NULL)
                relative = g_path_get_basename(full_path);
            g_object_unref(root_file);
            g_object_unref(entry_file);
            gchar *markup = g_markup_printf_escaped("<span foreground='#d4d4d4'>%s</span>", relative);
            gtk_label_set_markup(GTK_LABEL(label), markup);
            gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
            gtk_widget_set_margin_start(label, 10);
            gtk_widget_set_margin_end(label, 8);
            gtk_widget_set_margin_top(label, 5);
            gtk_widget_set_margin_bottom(label, 5);
            gtk_container_add(GTK_CONTAINER(row), label);
            g_object_set_data_full(G_OBJECT(row), "rook-file-path", g_strdup(full_path), g_free);
            gtk_list_box_insert(GTK_LIST_BOX(app->file_list), row, -1);
            g_free(markup);
            g_free(relative);
            ++*count;
        }
        g_free(full_path);
    }

    g_ptr_array_free(names, TRUE);
}

static void refresh_project_files_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    refresh_project_files(user_data);
}

static void refresh_project_files(EditorApp *app)
{
    if (app->file_list == NULL)
        return;

    GList *children = gtk_container_get_children(GTK_CONTAINER(app->file_list));
    for (GList *item = children; item != NULL; item = item->next)
        gtk_widget_destroy(GTK_WIDGET(item->data));
    g_list_free(children);

    if (app->project_dir == NULL) {
        GtkWidget *label = gtk_label_new("Open a folder to browse C files");
        gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
        gtk_widget_set_margin_start(label, 12);
        gtk_widget_set_margin_end(label, 12);
        gtk_widget_set_margin_top(label, 18);
        gtk_list_box_insert(GTK_LIST_BOX(app->file_list), label, -1);
        gtk_widget_show_all(app->file_list);
        return;
    }

    guint count = 0;
    add_project_files(app, app->project_dir, 0, &count);
    if (count == 0) {
        GtkWidget *label = gtk_label_new("No C source files found");
        gtk_widget_set_margin_start(label, 12);
        gtk_widget_set_margin_top(label, 18);
        gtk_list_box_insert(GTK_LIST_BOX(app->file_list), label, -1);
    }
    gtk_widget_show_all(app->file_list);
}

static void on_project_row_activated(GtkListBox *box, GtkListBoxRow *row,
                                     gpointer user_data)
{
    (void)box;
    EditorApp *app = user_data;
    const gchar *path = g_object_get_data(G_OBJECT(row), "rook-file-path");
    if (path != NULL)
        open_file_path(app, path);
}

static void open_folder_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        "Open project folder", GTK_WINDOW(app->window), GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "Cancel", GTK_RESPONSE_CANCEL, "Open folder", GTK_RESPONSE_ACCEPT, NULL);

    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        gchar *folder = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        set_project_directory(app, folder);
        g_free(folder);
    }
    gtk_widget_destroy(dialog);
}

static void set_project_directory(EditorApp *app, const gchar *folder)
{
    if (folder == NULL || !g_file_test(folder, G_FILE_TEST_IS_DIR))
        return;
    g_free(app->project_dir);
    app->project_dir = g_canonicalize_filename(folder, NULL);
    gchar *base = g_path_get_basename(app->project_dir);
    gtk_label_set_text(GTK_LABEL(app->project_label), base);
    gtk_widget_set_tooltip_text(app->project_label, app->project_dir);
    set_status(app, app->project_dir);
    refresh_project_files(app);
    g_free(base);
#ifdef ROOK_HAVE_VTE
    if (app->terminal_ready) {
        gchar *quoted = g_shell_quote(app->project_dir);
        gchar *command = g_strdup_printf("cd %s\n", quoted);
        terminal_send(app, command);
        g_free(command);
        g_free(quoted);
    }
#endif
}

static void new_project_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        "Create C project", GTK_WINDOW(app->window), GTK_DIALOG_MODAL,
        "Cancel", GTK_RESPONSE_CANCEL, "Create", GTK_RESPONSE_ACCEPT, NULL);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 10);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 14);
    gtk_box_pack_start(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), grid, TRUE, TRUE, 0);

    GtkWidget *name_label = gtk_label_new("Project name");
    GtkWidget *name_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(name_entry), "hello-c");
    GtkWidget *location_label = gtk_label_new("Create in");
    GtkWidget *location_button = gtk_file_chooser_button_new(
        "Choose parent folder", GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(location_button), g_get_home_dir());
    gtk_grid_attach(GTK_GRID(grid), name_label, 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), name_entry, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), location_label, 0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), location_button, 1, 1, 1, 1);
    gtk_widget_show_all(dialog);

    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        const gchar *project_name = gtk_entry_get_text(GTK_ENTRY(name_entry));
        gchar *parent = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(location_button));
        gboolean valid_name = project_name != NULL && *project_name != '\0' &&
            !strchr(project_name, G_DIR_SEPARATOR) && !g_str_equal(project_name, ".") &&
            !g_str_equal(project_name, "..");
        if (parent == NULL || !valid_name) {
            show_message(app, GTK_MESSAGE_ERROR, "Invalid project name",
                         "Choose a parent folder and enter a simple project name.");
        } else {
            gchar *project = g_build_filename(parent, project_name, NULL);
            gchar *source_dir = g_build_filename(project, "src", NULL);
            gchar *cmake_path = g_build_filename(project, "CMakeLists.txt", NULL);
            gchar *main_path = g_build_filename(source_dir, "main.c", NULL);
            if (g_file_test(project, G_FILE_TEST_EXISTS) ||
                g_mkdir_with_parents(source_dir, 0755) != 0) {
                show_message(app, GTK_MESSAGE_ERROR, "Could not create project",
                             "The project folder already exists or could not be created.");
            } else {
                gchar *target_name = g_strdup(project_name);
                for (gchar *ch = target_name; *ch != '\0'; ++ch) {
                    if (!g_ascii_isalnum(*ch) && *ch != '_')
                        *ch = '_';
                }
                if (target_name[0] != '\0' && g_ascii_isdigit(target_name[0])) {
                    gchar *prefixed = g_strconcat("rook_", target_name, NULL);
                    g_free(target_name);
                    target_name = prefixed;
                }
                gchar *cmake = g_strdup_printf(
                    "cmake_minimum_required(VERSION 3.16)\n"
                    "project(%s C)\n\n"
                    "set(CMAKE_C_STANDARD 17)\n"
                    "set(CMAKE_C_STANDARD_REQUIRED ON)\n\n"
                    "add_executable(%s src/main.c)\n",
                    target_name, target_name);
                g_free(target_name);
                const gchar *main_source =
                    "#include <stdio.h>\n\n"
                    "int main(void)\n"
                    "{\n"
                    "    puts(\"Hello from Rook C Studio!\");\n"
                    "    return 0;\n"
                    "}\n";
                GError *error = NULL;
                gboolean ok = g_file_set_contents(cmake_path, cmake, -1, &error) &&
                              g_file_set_contents(main_path, main_source, -1, &error);
                g_free(cmake);
                if (!ok) {
                    show_message(app, GTK_MESSAGE_ERROR, "Could not write project files",
                                 error != NULL ? error->message : "An unknown error occurred.");
                    g_clear_error(&error);
                } else {
                    set_project_directory(app, project);
                    open_file_path(app, main_path);
                }
            }
            g_free(project);
            g_free(source_dir);
            g_free(cmake_path);
            g_free(main_path);
        }
        g_free(parent);
    }
    gtk_widget_destroy(dialog);
}

static void find_next(EditorDoc *doc, GtkEntry *search_entry)
{
    const gchar *query = gtk_entry_get_text(search_entry);
    if (query == NULL || *query == '\0')
        return;

    GtkTextBuffer *buffer = GTK_TEXT_BUFFER(doc->buffer);
    GtkTextIter start, match_start, match_end;
    gtk_text_buffer_get_iter_at_mark(buffer, &start, gtk_text_buffer_get_insert(buffer));

    gboolean found = gtk_text_iter_forward_search(&start, query,
        GTK_TEXT_SEARCH_CASE_INSENSITIVE, &match_start, &match_end, NULL);
    if (!found) {
        gtk_text_buffer_get_start_iter(buffer, &start);
        found = gtk_text_iter_forward_search(&start, query,
            GTK_TEXT_SEARCH_CASE_INSENSITIVE, &match_start, &match_end, NULL);
    }

    if (found) {
        gtk_text_buffer_select_range(buffer, &match_start, &match_end);
        gtk_text_view_scroll_to_iter(GTK_TEXT_VIEW(doc->view), &match_start,
                                     0.15, FALSE, 0.0, 0.0);
        gtk_widget_grab_focus(doc->view);
    } else {
        gtk_widget_error_bell(doc->view);
    }
}

static void free_dialog_callback_data(GtkWidget *dialog, gpointer user_data)
{
    (void)dialog;
    g_free(user_data);
}

static void find_next_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    gpointer *data = user_data;
    find_next(data[0], GTK_ENTRY(data[1]));
}

static void replace_one_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    gpointer *data = user_data;
    EditorDoc *doc = data[0];
    GtkEntry *search_entry = GTK_ENTRY(data[1]);
    GtkEntry *replace_entry = GTK_ENTRY(data[2]);
    GtkTextBuffer *buffer = GTK_TEXT_BUFFER(doc->buffer);
    GtkTextIter start, end;

    if (gtk_text_buffer_get_selection_bounds(buffer, &start, &end)) {
        gchar *selected = gtk_text_buffer_get_text(buffer, &start, &end, TRUE);
        if (g_ascii_strcasecmp(selected, gtk_entry_get_text(search_entry)) == 0) {
            gtk_text_buffer_delete(buffer, &start, &end);
            gtk_text_buffer_insert(buffer, &start, gtk_entry_get_text(replace_entry), -1);
        }
        g_free(selected);
    }
    find_next(doc, search_entry);
}

static void replace_all_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    gpointer *data = user_data;
    EditorDoc *doc = data[0];
    const gchar *query = gtk_entry_get_text(GTK_ENTRY(data[1]));
    const gchar *replacement = gtk_entry_get_text(GTK_ENTRY(data[2]));
    if (query == NULL || *query == '\0')
        return;

    GtkTextBuffer *buffer = GTK_TEXT_BUFFER(doc->buffer);
    GtkTextIter cursor, match_start, match_end;
    gtk_text_buffer_get_start_iter(buffer, &cursor);
    guint replaced = 0;
    while (gtk_text_iter_forward_search(&cursor, query, GTK_TEXT_SEARCH_CASE_INSENSITIVE,
                                        &match_start, &match_end, NULL)) {
        gtk_text_buffer_delete(buffer, &match_start, &match_end);
        gtk_text_buffer_insert(buffer, &match_start, replacement, -1);
        cursor = match_start;
        if (!gtk_text_iter_forward_char(&cursor))
            break;
        ++replaced;
    }

    gchar *message = g_strdup_printf("Replaced %u occurrence%s.", replaced,
                                      replaced == 1 ? "" : "s");
    set_status(doc->app, message);
    g_free(message);
}

static void find_replace_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    EditorDoc *doc = current_document(app);
    if (doc == NULL)
        return;

    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        "Find and replace", GTK_WINDOW(app->window), GTK_DIALOG_DESTROY_WITH_PARENT,
        "Close", GTK_RESPONSE_CLOSE, NULL);
    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 12);
    gtk_box_pack_start(GTK_BOX(content), grid, TRUE, TRUE, 0);

    GtkWidget *search_label = gtk_label_new("Find");
    GtkWidget *replace_label = gtk_label_new("Replace with");
    GtkWidget *search_entry = gtk_entry_new();
    GtkWidget *replace_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(search_entry), "Text to find");
    gtk_entry_set_placeholder_text(GTK_ENTRY(replace_entry), "Replacement text");
    gtk_grid_attach(GTK_GRID(grid), search_label, 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), search_entry, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), replace_label, 0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), replace_entry, 1, 1, 1, 1);

    gpointer *callback_data = g_new0(gpointer, 3);
    callback_data[0] = doc;
    callback_data[1] = search_entry;
    callback_data[2] = replace_entry;

    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *find_button = gtk_button_new_with_label("Find next");
    GtkWidget *replace_button = gtk_button_new_with_label("Replace");
    GtkWidget *replace_all_button = gtk_button_new_with_label("Replace all");
    gtk_box_pack_start(GTK_BOX(buttons), find_button, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(buttons), replace_button, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(buttons), replace_all_button, FALSE, FALSE, 0);
    gtk_grid_attach(GTK_GRID(grid), buttons, 1, 2, 1, 1);

    g_signal_connect(find_button, "clicked", G_CALLBACK(find_next_clicked), callback_data);
    g_signal_connect(replace_button, "clicked", G_CALLBACK(replace_one_clicked), callback_data);
    g_signal_connect(replace_all_button, "clicked", G_CALLBACK(replace_all_clicked), callback_data);
    g_signal_connect(dialog, "destroy", G_CALLBACK(free_dialog_callback_data), callback_data);

    gtk_widget_show_all(dialog);
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
}

static gchar *compiler_path(void)
{
    const gchar *candidates[] = { "cc", "gcc", "clang", NULL };
    for (guint i = 0; candidates[i] != NULL; ++i) {
        gchar *path = g_find_program_in_path(candidates[i]);
        if (path != NULL)
            return path;
    }
    return NULL;
}

static gchar *settings_file_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "rook-c-studio", "settings.ini", NULL);
}

static void load_settings(EditorApp *app)
{
    app->compiler = compiler_path();
    app->c_standard = g_strdup("c17");
    app->optimization = g_strdup("0");
    app->warnings_enabled = TRUE;

    gchar *path = settings_file_path();
    GKeyFile *key_file = g_key_file_new();
    if (g_key_file_load_from_file(key_file, path, G_KEY_FILE_NONE, NULL)) {
        gchar *compiler = g_key_file_get_string(key_file, "build", "compiler", NULL);
        gchar *standard = g_key_file_get_string(key_file, "build", "standard", NULL);
        gchar *optimization = g_key_file_get_string(key_file, "build", "optimization", NULL);
        if (compiler != NULL && *compiler != '\0') {
            g_free(app->compiler);
            app->compiler = compiler;
        } else {
            g_free(compiler);
        }
        if (standard != NULL &&
            (g_str_equal(standard, "c99") || g_str_equal(standard, "c11") ||
             g_str_equal(standard, "c17") || g_str_equal(standard, "c2x"))) {
            g_free(app->c_standard);
            app->c_standard = standard;
        } else {
            g_free(standard);
        }
        if (optimization != NULL &&
            (g_str_equal(optimization, "0") || g_str_equal(optimization, "1") ||
             g_str_equal(optimization, "2") || g_str_equal(optimization, "3"))) {
            g_free(app->optimization);
            app->optimization = optimization;
        } else {
            g_free(optimization);
        }
        GError *settings_error = NULL;
        gboolean warnings = g_key_file_get_boolean(key_file, "build", "warnings", &settings_error);
        if (settings_error == NULL)
            app->warnings_enabled = warnings;
        g_clear_error(&settings_error);
    }
    g_key_file_unref(key_file);
    g_free(path);
}

static void save_settings(EditorApp *app)
{
    gchar *path = settings_file_path();
    gchar *directory = g_path_get_dirname(path);
    g_mkdir_with_parents(directory, 0700);

    GKeyFile *key_file = g_key_file_new();
    g_key_file_set_string(key_file, "build", "compiler", app->compiler != NULL ? app->compiler : "cc");
    g_key_file_set_string(key_file, "build", "standard", app->c_standard != NULL ? app->c_standard : "c17");
    g_key_file_set_string(key_file, "build", "optimization", app->optimization != NULL ? app->optimization : "0");
    g_key_file_set_boolean(key_file, "build", "warnings", app->warnings_enabled);

    gsize length = 0;
    gchar *data = g_key_file_to_data(key_file, &length, NULL);
    g_file_set_contents(path, data, (gssize)length, NULL);
    g_free(data);
    g_key_file_unref(key_file);
    g_free(directory);
    g_free(path);
}

static void update_compiler_label(EditorApp *app)
{
    if (app->compiler_label == NULL)
        return;
    gchar *name = app->compiler != NULL ? g_path_get_basename(app->compiler) : g_strdup("not found");
    gchar *label = g_strdup_printf("%s · %s", name, app->c_standard != NULL ? app->c_standard : "c17");
    gtk_label_set_text(GTK_LABEL(app->compiler_label), label);
    g_free(label);
    g_free(name);
}

static void preferences_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        "Build preferences", GTK_WINDOW(app->window), GTK_DIALOG_MODAL,
        "Cancel", GTK_RESPONSE_CANCEL, "Save", GTK_RESPONSE_ACCEPT, NULL);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 14);
    gtk_box_pack_start(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), grid, TRUE, TRUE, 0);

    GtkWidget *compiler_label = gtk_label_new("Compiler");
    GtkWidget *compiler_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(compiler_entry), app->compiler != NULL ? app->compiler : "cc");
    gtk_entry_set_placeholder_text(GTK_ENTRY(compiler_entry), "cc, gcc, clang or an absolute path");
    gtk_widget_set_hexpand(compiler_entry, TRUE);
    gtk_grid_attach(GTK_GRID(grid), compiler_label, 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), compiler_entry, 1, 0, 1, 1);

    GtkWidget *standard_label = gtk_label_new("C standard");
    GtkWidget *standard_combo = gtk_combo_box_text_new();
    const gchar *standards[] = { "c99", "c11", "c17", "c2x", NULL };
    for (guint i = 0; standards[i] != NULL; ++i)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(standard_combo), standards[i]);
    gint standard_index = g_str_equal(app->c_standard, "c99") ? 0 :
                          g_str_equal(app->c_standard, "c11") ? 1 :
                          g_str_equal(app->c_standard, "c2x") ? 3 : 2;
    gtk_combo_box_set_active(GTK_COMBO_BOX(standard_combo), standard_index);
    gtk_grid_attach(GTK_GRID(grid), standard_label, 0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), standard_combo, 1, 1, 1, 1);

    GtkWidget *optimization_label = gtk_label_new("Optimization");
    GtkWidget *optimization_combo = gtk_combo_box_text_new();
    const gchar *levels[] = { "0", "1", "2", "3", NULL };
    for (guint i = 0; levels[i] != NULL; ++i)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(optimization_combo), levels[i]);
    gint optimization_index = (gint)g_ascii_strtoll(app->optimization, NULL, 10);
    gtk_combo_box_set_active(GTK_COMBO_BOX(optimization_combo), CLAMP(optimization_index, 0, 3));
    gtk_grid_attach(GTK_GRID(grid), optimization_label, 0, 2, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), optimization_combo, 1, 2, 1, 1);

    GtkWidget *warnings = gtk_check_button_new_with_label("Enable -Wall, -Wextra and -Wpedantic");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(warnings), app->warnings_enabled);
    gtk_grid_attach(GTK_GRID(grid), warnings, 1, 3, 1, 1);

    gtk_widget_show_all(dialog);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        const gchar *compiler_text = gtk_entry_get_text(GTK_ENTRY(compiler_entry));
        gchar *resolved = NULL;
        if (g_path_is_absolute(compiler_text) || strchr(compiler_text, G_DIR_SEPARATOR) != NULL) {
            if (g_file_test(compiler_text, G_FILE_TEST_IS_EXECUTABLE))
                resolved = g_canonicalize_filename(compiler_text, NULL);
        } else {
            resolved = g_find_program_in_path(compiler_text);
        }

        if (resolved == NULL) {
            show_message(app, GTK_MESSAGE_ERROR, "Compiler not found",
                         "Enter a compiler available on PATH or an executable file path.");
        } else {
            g_free(app->compiler);
            app->compiler = resolved;
            g_free(app->c_standard);
            app->c_standard = g_strdup(gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(standard_combo)));
            g_free(app->optimization);
            app->optimization = g_strdup(gtk_combo_box_text_get_active_text(GTK_COMBO_BOX_TEXT(optimization_combo)));
            app->warnings_enabled = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(warnings));
            save_settings(app);
            update_compiler_label(app);
            set_status(app, "Build preferences saved");
        }
    }
    gtk_widget_destroy(dialog);
}

static gboolean path_has_extension(const gchar *path, const gchar *extension)
{
    return path != NULL && extension != NULL &&
           g_ascii_strcasecmp(path + MAX(0, (gint)strlen(path) - (gint)strlen(extension)),
                              extension) == 0;
}

static void collect_project_sources(const gchar *directory, guint depth,
                                    GPtrArray *sources, GPtrArray *include_dirs)
{
    if (directory == NULL || depth > ROOK_MAX_PROJECT_DEPTH ||
        sources->len >= ROOK_MAX_BUILD_SOURCES)
        return;

    g_ptr_array_add(include_dirs, g_strdup(directory));
    GDir *dir = g_dir_open(directory, 0, NULL);
    if (dir == NULL)
        return;

    const gchar *name = NULL;
    while ((name = g_dir_read_name(dir)) != NULL && sources->len < ROOK_MAX_BUILD_SOURCES) {
        if (rook_should_skip_entry(name))
            continue;
        gchar *full_path = g_build_filename(directory, name, NULL);
        if (g_file_test(full_path, G_FILE_TEST_IS_DIR)) {
            collect_project_sources(full_path, depth + 1, sources, include_dirs);
        } else if (path_has_extension(name, ".c") && g_file_test(full_path, G_FILE_TEST_IS_REGULAR)) {
            g_ptr_array_add(sources, g_strdup(full_path));
        }
        g_free(full_path);
    }
    g_dir_close(dir);
}

static gchar *find_cmake_executable_target(const gchar *root)
{
    gchar *path = g_build_filename(root, "CMakeLists.txt", NULL);
    gchar *contents = NULL;
    if (!g_file_get_contents(path, &contents, NULL, NULL)) {
        g_free(path);
        return NULL;
    }
    g_free(path);

    GRegex *regex = g_regex_new("add_executable\\s*\\(\\s*([A-Za-z0-9_.+-]+)",
                                G_REGEX_CASELESS, 0, NULL);
    GMatchInfo *match = NULL;
    gchar *target = NULL;
    if (regex != NULL && g_regex_match(regex, contents, 0, &match))
        target = g_match_info_fetch(match, 1);
    if (match != NULL)
        g_match_info_free(match);
    if (regex != NULL)
        g_regex_unref(regex);
    g_free(contents);
    return target;
}

static gchar *find_make_output_target(const gchar *root)
{
    gchar *path = g_build_filename(root, "Makefile", NULL);
    gchar *contents = NULL;
    if (!g_file_get_contents(path, &contents, NULL, NULL)) {
        g_free(path);
        return NULL;
    }
    g_free(path);
    GRegex *regex = g_regex_new("^(?:TARGET|BIN|BINARY|PROGRAM)[[:space:]]*[:?]?=[[:space:]]*([^[:space:]#]+)",
                                G_REGEX_MULTILINE, 0, NULL);
    GMatchInfo *match = NULL;
    gchar *target = NULL;
    if (regex != NULL && g_regex_match(regex, contents, 0, &match))
        target = g_match_info_fetch(match, 1);
    if (match != NULL)
        g_match_info_free(match);
    if (regex != NULL)
        g_regex_unref(regex);
    g_free(contents);
    return target;
}

static gchar *compiler_path_for_setting(const gchar *setting)
{
    if (setting == NULL || *setting == '\0')
        return NULL;
    if (g_path_is_absolute(setting) || strchr(setting, G_DIR_SEPARATOR) != NULL) {
        if (g_file_test(setting, G_FILE_TEST_IS_EXECUTABLE))
            return g_canonicalize_filename(setting, NULL);
        return NULL;
    }
    return g_find_program_in_path(setting);
}

static void set_process_busy(EditorApp *app, gboolean busy)
{
    if (app->build_button != NULL)
        gtk_widget_set_sensitive(app->build_button, !busy);
    if (app->run_button != NULL)
        gtk_widget_set_sensitive(app->run_button, !busy);
    if (app->stop_button != NULL) {
#ifdef ROOK_HAVE_VTE
        gtk_widget_set_sensitive(app->stop_button, TRUE);
#else
        gtk_widget_set_sensitive(app->stop_button, busy);
#endif
    }
}

static void process_job_free(ProcessJob *job)
{
    if (job == NULL)
        return;
    if (job->app != NULL && job->app->application != NULL && job->application_held) {
        g_application_release(G_APPLICATION(job->app->application));
        g_object_unref(job->app->application);
    }
    g_free(job->binary_path);
    g_free(job->working_directory);
    if (job->next_argv != NULL)
        g_ptr_array_unref(job->next_argv);
    g_free(job);
}

static void clear_active_process(EditorApp *app, GSubprocess *process)
{
    if (app->active_process == process) {
        g_clear_object(&app->active_process);
        if (!app->closing)
            set_process_busy(app, FALSE);
    }
}

static void run_program(ProcessJob *job);

static GPtrArray *new_command(void)
{
    return g_ptr_array_new_with_free_func(g_free);
}

static void command_add(GPtrArray *command, const gchar *argument)
{
    g_ptr_array_add(command, g_strdup(argument));
}

static gboolean launch_process(EditorApp *app, GPtrArray *arguments,
                               ProcessJob *job, const gchar *description)
{
    if (arguments == NULL || arguments->len == 0) {
        process_job_free(job);
        return FALSE;
    }
    g_ptr_array_add(arguments, NULL);

    GError *error = NULL;
    GSubprocessLauncher *launcher = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE);
    if (job->working_directory != NULL)
        g_subprocess_launcher_set_cwd(launcher, job->working_directory);
    GSubprocess *process = g_subprocess_launcher_spawnv(
        launcher, (const gchar * const *)arguments->pdata, &error);
    g_object_unref(launcher);
    g_ptr_array_unref(arguments);

    if (process == NULL) {
        gchar *message = g_strdup_printf("\n[Could not start %s] %s\n",
                                         description, error->message);
        append_output(app, message);
        set_status(app, "Could not start process");
        g_free(message);
        g_clear_error(&error);
        process_job_free(job);
        return FALSE;
    }

    g_clear_object(&app->active_process);
    app->active_process = g_object_ref(process);
    if (!job->application_held) {
        g_application_hold(G_APPLICATION(app->application));
        g_object_ref(app->application);
        job->application_held = TRUE;
    }
    set_process_busy(app, TRUE);
    set_status(app, description);
    g_subprocess_communicate_utf8_async(process, NULL, NULL,
                                        on_process_complete, job);
    g_object_unref(process);
    return TRUE;
}

static gchar *choose_run_binary(EditorApp *app, ProcessJob *job)
{
    if (job->binary_path != NULL &&
        g_file_test(job->binary_path, G_FILE_TEST_IS_EXECUTABLE))
        return g_strdup(job->binary_path);

    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        "Choose executable to run", GTK_WINDOW(app->window), GTK_FILE_CHOOSER_ACTION_OPEN,
        "Cancel", GTK_RESPONSE_CANCEL, "Run", GTK_RESPONSE_ACCEPT, NULL);
    if (app->project_dir != NULL)
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), app->project_dir);
    else if (job->binary_path != NULL) {
        gchar *directory = g_path_get_dirname(job->binary_path);
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), directory);
        g_free(directory);
    }

    gchar *chosen = NULL;
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT)
        chosen = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
    gtk_widget_destroy(dialog);
    return chosen;
}

static void terminal_send(EditorApp *app, const gchar *command)
{
    if (app == NULL || command == NULL)
        return;
#ifdef ROOK_HAVE_VTE
    if (app->terminal_widget != NULL && app->terminal_ready) {
        vte_terminal_feed_child(VTE_TERMINAL(app->terminal_widget), command, (gssize)strlen(command));
    } else {
        g_free(app->queued_terminal_command);
        app->queued_terminal_command = g_strdup(command);
    }
#else
    append_output(app, "[Integrated terminal is unavailable in this build. Install libvte-2.91-dev and rebuild.]\n");
#endif
}

#ifdef ROOK_HAVE_VTE
static void terminal_spawn_finished(VteTerminal *terminal, GPid pid,
                                    GError *error, gpointer user_data)
{
    (void)terminal;
    EditorApp *app = user_data;
    if (error != NULL) {
        append_output(app, "[Terminal could not start] ");
        append_output(app, error->message);
        append_output(app, "\n");
        g_clear_error(&error);
        return;
    }
    app->terminal_ready = pid > 0;
    if (app->queued_terminal_command != NULL) {
        terminal_send(app, app->queued_terminal_command);
        g_clear_pointer(&app->queued_terminal_command, g_free);
    }
}

static void start_terminal_shell(EditorApp *app)
{
    if (app->terminal_widget == NULL || app->terminal_ready)
        return;
    const gchar *shell = g_getenv("SHELL");
    if (shell == NULL || !g_file_test(shell, G_FILE_TEST_IS_EXECUTABLE))
        shell = "/bin/bash";
    gchar *argv[] = { (gchar *)shell, NULL };
    const gchar *working_directory = app->project_dir != NULL ? app->project_dir : g_get_home_dir();
    vte_terminal_spawn_async(VTE_TERMINAL(app->terminal_widget), VTE_PTY_DEFAULT,
                             working_directory, argv, NULL, G_SPAWN_DEFAULT,
                             NULL, NULL, NULL, -1, NULL,
                             terminal_spawn_finished, app);
}
#endif

static void run_program(ProcessJob *job)
{
    EditorApp *app = job->app;
    gchar *binary = choose_run_binary(app, job);
    if (binary == NULL) {
        set_status(app, "Run cancelled");
        process_job_free(job);
        return;
    }

    if (job->debug_after_build) {
#ifndef ROOK_HAVE_VTE
        show_message(app, GTK_MESSAGE_INFO, "Terminal support required",
                     "Rebuild Rook with libvte-2.91-dev to use the integrated GDB terminal.");
        g_free(binary);
        process_job_free(job);
        return;
#else
        gtk_notebook_set_current_page(GTK_NOTEBOOK(app->bottom_notebook), 2);
        gchar *debugger = g_find_program_in_path("gdb");
        if (debugger == NULL) {
            show_message(app, GTK_MESSAGE_ERROR, "GDB not found",
                         "Install gdb to start a debugging session.");
            g_free(binary);
            process_job_free(job);
            return;
        }
        g_free(debugger);
        gchar *working_directory = job->working_directory != NULL ?
                                   g_strdup(job->working_directory) : g_path_get_dirname(binary);
        gchar *quoted_directory = g_shell_quote(working_directory);
        gchar *quoted_binary = g_shell_quote(binary);
        gchar *command = g_strdup_printf("cd %s && gdb --args %s\n", quoted_directory, quoted_binary);
        terminal_send(app, command);
        g_free(command);
        g_free(quoted_binary);
        g_free(quoted_directory);
        g_free(working_directory);
        set_status(app, "Debug session started in Terminal");
#endif
    } else {
        gchar *directory = job->working_directory != NULL ?
                           g_strdup(job->working_directory) : g_path_get_dirname(binary);
        gchar *quoted_directory = g_shell_quote(directory);
        gchar *quoted_binary = g_shell_quote(binary);
        gchar *command = g_strdup_printf("cd %s && %s\n", quoted_directory, quoted_binary);
#ifdef ROOK_HAVE_VTE
        gtk_notebook_set_current_page(GTK_NOTEBOOK(app->bottom_notebook), 2);
        terminal_send(app, command);
        set_status(app, "Program running in Terminal");
#else
        append_output(app, "\n> Running program\n");
        GPtrArray *arguments = new_command();
        command_add(arguments, binary);
        ProcessJob *run_job = g_new0(ProcessJob, 1);
        run_job->app = app;
        run_job->is_running_program = TRUE;
        run_job->working_directory = g_strdup(directory);
        launch_process(app, arguments, run_job, "Running");
#endif
        g_free(command);
        g_free(quoted_binary);
        g_free(quoted_directory);
        g_free(directory);
    }
    g_free(binary);
    process_job_free(job);
}

static void on_process_complete(GObject *source_object, GAsyncResult *result,
                                gpointer user_data)
{
    GSubprocess *process = G_SUBPROCESS(source_object);
    ProcessJob *job = user_data;
    EditorApp *app = job->app;
    gchar *stdout_text = NULL;
    gchar *stderr_text = NULL;
    GError *error = NULL;
    gboolean communicated = g_subprocess_communicate_utf8_finish(
        process, result, &stdout_text, &stderr_text, &error);

    clear_active_process(app, process);
    if (!communicated) {
        if (!app->closing) {
            gchar *line = g_strdup_printf("\n[Process error] %s\n", error->message);
            append_output(app, line);
            g_free(line);
        }
        g_clear_error(&error);
        g_free(stdout_text);
        g_free(stderr_text);
        process_job_free(job);
        return;
    }

    const gchar *captured = stdout_text != NULL ? stdout_text : "";
    if (!app->closing) {
        if (*captured != '\0')
            append_output(app, captured);
        if (*captured != '\0' && captured[strlen(captured) - 1] != '\n')
            append_output(app, "\n");
        guint problem_count = parse_diagnostics(app, captured);
        if (problem_count > 0)
            gtk_notebook_set_current_page(GTK_NOTEBOOK(app->bottom_notebook), 1);
    }

    gboolean successful = g_subprocess_get_successful(process);
    gboolean exited = g_subprocess_get_if_exited(process);
    if (!app->closing) {
        if (successful) {
            append_output(app, job->is_running_program ?
                          "[Program exited successfully]\n" :
                          "[Build step completed successfully]\n");
        } else if (exited) {
            gchar *line = g_strdup_printf(
                job->is_running_program ? "[Program exited with code %d]\n" :
                                          "[Build failed with exit code %d]\n",
                g_subprocess_get_exit_status(process));
            append_output(app, line);
            g_free(line);
        }
    }

    g_free(stdout_text);
    g_free(stderr_text);

    if (successful && job->next_argv != NULL && !app->closing) {
        GPtrArray *next = job->next_argv;
        job->next_argv = NULL;
        launch_process(app, next, job, "Building project");
        return;
    }

    if (successful && job->run_after_build && !app->closing) {
        run_program(job);
        return;
    }
    if (successful && job->debug_after_build && !app->closing) {
        run_program(job);
        return;
    }

    if (!app->closing)
        set_status(app, job->is_running_program ? "Program finished" :
                   (successful ? "Build finished" : "Build failed"));
    process_job_free(job);
}

static void start_build(EditorDoc *doc, gboolean run_after_build, gboolean debug_after_build)
{
    if (doc == NULL)
        return;

    EditorApp *app = doc->app;
    if (app->active_process != NULL) {
        append_output(app, "A build is already running. Stop it first.\n");
        return;
    }
    if (!save_all_documents(app))
        return;
    if (app->project_dir == NULL && doc->path == NULL && !save_document(doc))
        return;

    gchar *root = app->project_dir != NULL ? g_strdup(app->project_dir) :
                  (doc->path != NULL ? g_path_get_dirname(doc->path) : g_get_current_dir());
    gchar *build_dir = g_build_filename(root, ROOK_BUILD_DIR, NULL);
    if (g_mkdir_with_parents(build_dir, 0755) != 0) {
        show_message(app, GTK_MESSAGE_ERROR, "Build directory error",
                     "Rook could not create the .rook-build directory.");
        g_free(root);
        g_free(build_dir);
        return;
    }

    ProcessJob *job = g_new0(ProcessJob, 1);
    job->app = app;
    job->run_after_build = run_after_build;
    job->debug_after_build = debug_after_build;

    gchar *cmake_file = g_build_filename(root, "CMakeLists.txt", NULL);
    gchar *make_file = g_build_filename(root, "Makefile", NULL);
    GPtrArray *arguments = new_command();

    if (app->project_dir != NULL && g_file_test(cmake_file, G_FILE_TEST_IS_REGULAR)) {
        gchar *cmake = g_find_program_in_path("cmake");
        if (cmake == NULL) {
            show_message(app, GTK_MESSAGE_ERROR, "CMake not found",
                         "Install CMake to build this project.");
            process_job_free(job);
            g_ptr_array_unref(arguments);
            g_free(root); g_free(build_dir); g_free(cmake_file); g_free(make_file);
            return;
        }
        command_add(arguments, cmake);
        command_add(arguments, "-S");
        command_add(arguments, root);
        command_add(arguments, "-B");
        command_add(arguments, build_dir);
        job->next_argv = new_command();
        command_add(job->next_argv, cmake);
        command_add(job->next_argv, "--build");
        command_add(job->next_argv, build_dir);
        command_add(job->next_argv, "--parallel");
        gchar *target = find_cmake_executable_target(root);
        if (target != NULL)
            job->binary_path = g_build_filename(build_dir, target, NULL);
        g_free(target);
        g_free(cmake);
        append_output(app, "\n> Configuring CMake project\n");
    } else if (app->project_dir != NULL && g_file_test(make_file, G_FILE_TEST_IS_REGULAR)) {
        gchar *make = g_find_program_in_path("make");
        if (make == NULL) {
            show_message(app, GTK_MESSAGE_ERROR, "make not found",
                         "Install make to build this project.");
            process_job_free(job);
            g_ptr_array_unref(arguments);
            g_free(root); g_free(build_dir); g_free(cmake_file); g_free(make_file);
            return;
        }
        command_add(arguments, make);
        command_add(arguments, "-C");
        command_add(arguments, root);
        gchar *target = find_make_output_target(root);
        if (target != NULL) {
            job->binary_path = g_path_is_absolute(target) ? g_strdup(target) :
                               g_build_filename(root, target, NULL);
        }
        g_free(target);
        g_free(make);
        append_output(app, "\n> Building Makefile project\n");
    } else {
        if (app->compiler == NULL || !g_file_test(app->compiler, G_FILE_TEST_IS_EXECUTABLE)) {
            gchar *resolved = compiler_path_for_setting(app->compiler);
            if (resolved == NULL) {
                show_message(app, GTK_MESSAGE_ERROR, "C compiler not found",
                             "Install GCC or Clang, or choose a compiler in Build Preferences.");
                process_job_free(job);
                g_ptr_array_unref(arguments);
                g_free(root); g_free(build_dir); g_free(cmake_file); g_free(make_file);
                return;
            }
            g_free(app->compiler);
            app->compiler = resolved;
            update_compiler_label(app);
        }

        GPtrArray *sources = g_ptr_array_new_with_free_func(g_free);
        GPtrArray *include_dirs = g_ptr_array_new_with_free_func(g_free);
        if (app->project_dir != NULL) {
            collect_project_sources(root, 0, sources, include_dirs);
        } else if (doc->path != NULL) {
            g_ptr_array_add(sources, g_strdup(doc->path));
            g_ptr_array_add(include_dirs, g_strdup(root));
        }
        if (sources->len == 0 && doc->path != NULL)
            g_ptr_array_add(sources, g_strdup(doc->path));
        if (sources->len == 0) {
            show_message(app, GTK_MESSAGE_ERROR, "No C source files",
                         "Open or save at least one .c file before building.");
            process_job_free(job);
            g_ptr_array_unref(arguments);
            g_ptr_array_unref(sources);
            g_ptr_array_unref(include_dirs);
            g_free(root); g_free(build_dir); g_free(cmake_file); g_free(make_file);
            return;
        }

        command_add(arguments, app->compiler);
        gchar *standard_flag = g_strdup_printf("-std=%s", app->c_standard != NULL ? app->c_standard : "c17");
        gchar *optimization_flag = g_strdup_printf("-O%s", app->optimization != NULL ? app->optimization : "0");
        command_add(arguments, standard_flag);
        command_add(arguments, "-g");
        command_add(arguments, optimization_flag);
        if (app->warnings_enabled) {
            command_add(arguments, "-Wall");
            command_add(arguments, "-Wextra");
            command_add(arguments, "-Wpedantic");
        }
        command_add(arguments, "-fdiagnostics-color=never");
        for (guint i = 0; i < include_dirs->len; ++i) {
            gchar *include_flag = g_strdup_printf("-I%s", (gchar *)g_ptr_array_index(include_dirs, i));
            command_add(arguments, include_flag);
            g_free(include_flag);
        }
        for (guint i = 0; i < sources->len; ++i)
            command_add(arguments, g_ptr_array_index(sources, i));
        command_add(arguments, "-lm");
        job->binary_path = g_build_filename(build_dir, "rook-app", NULL);
        command_add(arguments, "-o");
        command_add(arguments, job->binary_path);
        gchar *heading = g_strdup_printf("\n> %s compiling %u C source file(s) with %s\n",
                                         g_path_get_basename(app->compiler), sources->len, standard_flag);
        append_output(app, heading);
        g_free(heading);
        g_free(standard_flag);
        g_free(optimization_flag);
        g_ptr_array_unref(sources);
        g_ptr_array_unref(include_dirs);
    }

    clear_problems(app);
    gtk_notebook_set_current_page(GTK_NOTEBOOK(app->bottom_notebook), 0);
    job->working_directory = g_strdup(root);
    launch_process(app, arguments, job, "Building");

    g_free(root);
    g_free(build_dir);
    g_free(cmake_file);
    g_free(make_file);
}

static void build_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    start_build(current_document(app), FALSE, FALSE);
}

static void run_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    start_build(current_document(app), TRUE, FALSE);
}

static void debug_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    start_build(current_document(app), FALSE, TRUE);
}

static void stop_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    if (app->active_process != NULL) {
        append_output(app, "\n> Stopping build...\n");
        g_subprocess_force_exit(app->active_process);
        set_status(app, "Stopping build");
    } else {
#ifdef ROOK_HAVE_VTE
        terminal_send(app, "\003");
        set_status(app, "Interrupt sent to terminal");
#endif
    }
}

static void show_about_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    EditorApp *app = user_data;
    const gchar *authors[] = { "Rook contributors", NULL };
    gtk_show_about_dialog(GTK_WINDOW(app->window),
        "program-name", ROOK_APP_TITLE,
        "version", ROOK_APP_VERSION,
        "comments", "A native C development environment with project builds, diagnostics and an integrated terminal.",
        "website", "https://github.com/",
        "authors", authors,
        NULL);
}

static GtkWidget *make_icon_button(const gchar *icon, const gchar *tooltip,
                                   GCallback callback, EditorApp *app)
{
    GtkWidget *button = gtk_button_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(button, tooltip);
    g_signal_connect(button, "clicked", callback, app);
    return button;
}

static void add_accelerator(GtkWidget *widget, GtkAccelGroup *accel_group,
                            guint key, GdkModifierType modifiers)
{
    gtk_widget_add_accelerator(widget, "clicked", accel_group, key, modifiers,
                               GTK_ACCEL_VISIBLE);
}

static gboolean on_window_key_press(GtkWidget *widget, GdkEventKey *event,
                                     gpointer user_data)
{
    (void)widget;
    EditorApp *app = user_data;
    if ((event->state & GDK_CONTROL_MASK) != 0 && event->keyval == GDK_KEY_w) {
        close_document(current_document(app));
        return TRUE;
    }
    return FALSE;
}

static gboolean on_window_delete(GtkWidget *widget, GdkEvent *event, gpointer user_data)
{
    (void)widget;
    (void)event;
    EditorApp *app = user_data;
    gint pages = gtk_notebook_get_n_pages(GTK_NOTEBOOK(app->notebook));

    for (gint i = 0; i < pages; ++i) {
        GtkWidget *page = gtk_notebook_get_nth_page(GTK_NOTEBOOK(app->notebook), i);
        EditorDoc *doc = g_object_get_data(G_OBJECT(page), "rook-document");
        if (doc != NULL && !confirm_discard(doc))
            return TRUE;
    }

    app->closing = TRUE;
    if (app->active_process != NULL)
        g_subprocess_force_exit(app->active_process);

    for (gint i = 0; i < pages; ++i) {
        GtkWidget *page = gtk_notebook_get_nth_page(GTK_NOTEBOOK(app->notebook), i);
        EditorDoc *doc = g_object_get_data(G_OBJECT(page), "rook-document");
        if (doc != NULL) {
            g_object_set_data(G_OBJECT(page), "rook-document", NULL);
            free_document(doc);
        }
    }
    return FALSE;
}

static void apply_css(void)
{
    GtkCssProvider *provider = gtk_css_provider_new();
    GError *error = NULL;
    const gchar *candidates[] = {
        ROOK_SOURCE_DATA_DIR "/rook.css",
        NULL
    };
    gboolean loaded = FALSE;

    for (guint i = 0; candidates[i] != NULL; ++i) {
        if (g_file_test(candidates[i], G_FILE_TEST_IS_REGULAR)) {
            loaded = gtk_css_provider_load_from_path(provider, candidates[i], &error);
            break;
        }
    }

    if (!loaded) {
        gchar *user_css = g_build_filename(g_get_user_data_dir(), "rook-c-studio", "rook.css", NULL);
        if (g_file_test(user_css, G_FILE_TEST_IS_REGULAR))
            loaded = gtk_css_provider_load_from_path(provider, user_css, &error);
        g_free(user_css);
    }

    if (loaded) {
        gtk_style_context_add_provider_for_screen(gdk_screen_get_default(),
            GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    } else if (error != NULL) {
        g_warning("Could not load Rook stylesheet: %s", error->message);
        g_clear_error(&error);
    }
    g_object_unref(provider);
}

void rook_editor_activate(GtkApplication *application, gpointer user_data)
{
    (void)user_data;
    EditorApp *app = g_object_get_data(G_OBJECT(application), "rook-editor-state");
    if (app == NULL)
        return;

    if (app->window != NULL) {
        gtk_window_present(GTK_WINDOW(app->window));
        return;
    }

    app->application = application;
    load_settings(app);
    app->window = gtk_application_window_new(application);
    gtk_window_set_title(GTK_WINDOW(app->window), ROOK_APP_TITLE);
    gtk_window_set_default_size(GTK_WINDOW(app->window), 1180, 760);
    gtk_window_set_position(GTK_WINDOW(app->window), GTK_WIN_POS_CENTER);
    gtk_window_set_icon_name(GTK_WINDOW(app->window), "dev.rook.CStudio");
    gtk_container_set_border_width(GTK_CONTAINER(app->window), 0);
    g_signal_connect(app->window, "delete-event", G_CALLBACK(on_window_delete), app);
    g_signal_connect(app->window, "key-press-event", G_CALLBACK(on_window_key_press), app);

    GtkWidget *header = gtk_header_bar_new();
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), ROOK_APP_TITLE);
    gtk_header_bar_set_subtitle(GTK_HEADER_BAR(header), "C development");
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    gtk_window_set_titlebar(GTK_WINDOW(app->window), header);

    GtkWidget *new_button = make_icon_button("document-new-symbolic", "New file (Ctrl+N)",
                                              G_CALLBACK(new_file_clicked), app);
    GtkWidget *open_button = make_icon_button("document-open-symbolic", "Open file (Ctrl+O)",
                                               G_CALLBACK(open_file_clicked), app);
    GtkWidget *folder_button = make_icon_button("folder-open-symbolic", "Open project folder",
                                                 G_CALLBACK(open_folder_clicked), app);
    GtkWidget *new_project_button = make_icon_button("folder-new-symbolic", "Create a C project",
                                                      G_CALLBACK(new_project_clicked), app);
    GtkWidget *save_all_button = make_icon_button("document-save-all-symbolic", "Save all open files",
                                                   G_CALLBACK(save_all_clicked), app);
    GtkWidget *save_button = make_icon_button("document-save-symbolic", "Save (Ctrl+S)",
                                               G_CALLBACK(save_file_clicked), app);
    GtkWidget *save_as_button = make_icon_button("document-save-as-symbolic", "Save as (Ctrl+Shift+S)",
                                                  G_CALLBACK(save_as_clicked), app);
    GtkWidget *find_button = make_icon_button("edit-find-symbolic", "Find and replace (Ctrl+H)",
                                               G_CALLBACK(find_replace_clicked), app);
    GtkWidget *format_button = make_icon_button("text-editor-symbolic", "Format with clang-format",
                                                 G_CALLBACK(format_document_clicked), app);
    GtkWidget *goto_button = make_icon_button("go-jump-symbolic", "Go to line (Ctrl+G)",
                                               G_CALLBACK(go_to_line_clicked), app);
    GtkWidget *preferences_button = make_icon_button("preferences-system-symbolic", "Build preferences",
                                                      G_CALLBACK(preferences_clicked), app);
    GtkWidget *about_button = make_icon_button("help-about-symbolic", "About Rook",
                                                G_CALLBACK(show_about_clicked), app);
    GtkWidget *build_button = gtk_button_new_with_label("Build");
    GtkWidget *run_button = gtk_button_new_with_label("Run");
    GtkWidget *debug_button = gtk_button_new_with_label("Debug");
    GtkWidget *stop_button = gtk_button_new_with_label("Stop");
    gtk_widget_set_tooltip_text(build_button, "Build the open project (Ctrl+B)");
    gtk_widget_set_tooltip_text(run_button, "Build and run the project (F5)");
    gtk_widget_set_tooltip_text(debug_button, "Build and launch in GDB");
    gtk_widget_set_tooltip_text(stop_button, "Stop the active build or program");
    g_signal_connect(build_button, "clicked", G_CALLBACK(build_clicked), app);
    g_signal_connect(run_button, "clicked", G_CALLBACK(run_clicked), app);
    g_signal_connect(debug_button, "clicked", G_CALLBACK(debug_clicked), app);
    g_signal_connect(stop_button, "clicked", G_CALLBACK(stop_clicked), app);
    app->build_button = build_button;
    app->run_button = run_button;
    app->stop_button = stop_button;
    gtk_widget_set_sensitive(stop_button, FALSE);

    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), new_button);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), open_button);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), folder_button);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), new_project_button);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), save_button);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), save_all_button);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), save_as_button);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), find_button);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), goto_button);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), format_button);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), about_button);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), preferences_button);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), stop_button);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), debug_button);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), run_button);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), build_button);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(app->window), root);

    GtkWidget *main_paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_set_wide_handle(GTK_PANED(main_paned), TRUE);
    gtk_box_pack_start(GTK_BOX(root), main_paned, TRUE, TRUE, 0);

    GtkWidget *sidebar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_name(sidebar, "rook-sidebar");
    gtk_widget_set_size_request(sidebar, 210, -1);
    GtkWidget *explorer_header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_start(explorer_header, 12);
    gtk_widget_set_margin_end(explorer_header, 8);
    gtk_widget_set_margin_top(explorer_header, 12);
    gtk_widget_set_margin_bottom(explorer_header, 10);
    GtkWidget *explorer_title = gtk_label_new("EXPLORER");
    gtk_widget_set_halign(explorer_title, GTK_ALIGN_START);
    gtk_widget_set_hexpand(explorer_title, TRUE);
    gtk_widget_set_name(explorer_title, "rook-section-title");
    GtkWidget *refresh_button = gtk_button_new_from_icon_name("view-refresh-symbolic", GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(refresh_button), GTK_RELIEF_NONE);
    gtk_widget_set_tooltip_text(refresh_button, "Refresh project files");
    g_signal_connect(refresh_button, "clicked", G_CALLBACK(refresh_project_files_clicked), app);
    gtk_box_pack_start(GTK_BOX(explorer_header), explorer_title, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(explorer_header), refresh_button, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(sidebar), explorer_header, FALSE, FALSE, 0);

    app->project_label = gtk_label_new("No folder open");
    gtk_label_set_xalign(GTK_LABEL(app->project_label), 0.0f);
    gtk_widget_set_margin_start(app->project_label, 12);
    gtk_widget_set_margin_end(app->project_label, 8);
    gtk_widget_set_margin_bottom(app->project_label, 8);
    gtk_widget_set_name(app->project_label, "rook-project-label");
    gtk_box_pack_start(GTK_BOX(sidebar), app->project_label, FALSE, FALSE, 0);

    GtkWidget *file_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(file_scroll), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    app->file_list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(app->file_list), GTK_SELECTION_SINGLE);
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(app->file_list), FALSE);
    gtk_widget_set_name(app->file_list, "rook-file-list");
    g_signal_connect(app->file_list, "row-activated",
                     G_CALLBACK(on_project_row_activated), app);
    gtk_container_add(GTK_CONTAINER(file_scroll), app->file_list);
    gtk_box_pack_start(GTK_BOX(sidebar), file_scroll, TRUE, TRUE, 0);
    gtk_paned_pack1(GTK_PANED(main_paned), sidebar, FALSE, FALSE);

    GtkWidget *editor_area = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    app->notebook = gtk_notebook_new();
    gtk_notebook_set_scrollable(GTK_NOTEBOOK(app->notebook), TRUE);
    gtk_notebook_set_show_border(GTK_NOTEBOOK(app->notebook), FALSE);
    gtk_notebook_set_tab_pos(GTK_NOTEBOOK(app->notebook), GTK_POS_TOP);
    g_signal_connect(app->notebook, "switch-page", G_CALLBACK(on_tab_page_switched), app);
    gtk_box_pack_start(GTK_BOX(editor_area), app->notebook, TRUE, TRUE, 0);

    app->bottom_notebook = gtk_notebook_new();
    gtk_notebook_set_scrollable(GTK_NOTEBOOK(app->bottom_notebook), TRUE);
    gtk_widget_set_name(app->bottom_notebook, "rook-bottom-notebook");

    GtkWidget *output_frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *output_header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_start(output_header, 12);
    gtk_widget_set_margin_end(output_header, 8);
    gtk_widget_set_margin_top(output_header, 6);
    gtk_widget_set_margin_bottom(output_header, 6);
    GtkWidget *output_title = gtk_label_new("Build and run output");
    gtk_widget_set_name(output_title, "rook-section-title");
    gtk_widget_set_halign(output_title, GTK_ALIGN_START);
    gtk_widget_set_hexpand(output_title, TRUE);
    app->compiler_label = gtk_label_new(NULL);
    gtk_widget_set_name(app->compiler_label, "rook-muted-label");
    gtk_box_pack_start(GTK_BOX(output_header), output_title, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(output_header), app->compiler_label, FALSE, FALSE, 0);
    app->clear_button = gtk_button_new_with_label("Clear");
    gtk_button_set_relief(GTK_BUTTON(app->clear_button), GTK_RELIEF_NONE);
    g_signal_connect(app->clear_button, "clicked", G_CALLBACK(clear_output_clicked), app);
    gtk_box_pack_end(GTK_BOX(output_header), app->clear_button, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(output_frame), output_header, FALSE, FALSE, 0);

    GtkWidget *output_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(output_scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    app->output_view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(app->output_view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(app->output_view), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(app->output_view), TRUE);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(app->output_view), 10);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(app->output_view), 10);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(app->output_view), 8);
    gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(app->output_view), 8);
    gtk_widget_set_name(app->output_view, "rook-output-view");
    gtk_container_add(GTK_CONTAINER(output_scroll), app->output_view);
    gtk_box_pack_start(GTK_BOX(output_frame), output_scroll, TRUE, TRUE, 0);
    gtk_notebook_append_page(GTK_NOTEBOOK(app->bottom_notebook), output_frame,
                             gtk_label_new("Output"));

    app->problems_store = gtk_list_store_new(PROBLEM_COLUMNS,
        G_TYPE_STRING, G_TYPE_INT, G_TYPE_STRING, G_TYPE_STRING);
    app->problems_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app->problems_store));
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(app->problems_view), TRUE);
    GtkCellRenderer *severity_renderer = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *severity_column = gtk_tree_view_column_new_with_attributes(
        "Type", severity_renderer, "text", PROBLEM_SEVERITY, NULL);
    gtk_tree_view_append_column(GTK_TREE_VIEW(app->problems_view), severity_column);
    GtkCellRenderer *file_renderer = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *file_column = gtk_tree_view_column_new_with_attributes(
        "File", file_renderer, "text", PROBLEM_PATH, NULL);
    gtk_tree_view_column_set_expand(file_column, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(app->problems_view), file_column);
    GtkCellRenderer *line_renderer = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *line_column = gtk_tree_view_column_new_with_attributes(
        "Line", line_renderer, "text", PROBLEM_LINE, NULL);
    gtk_tree_view_append_column(GTK_TREE_VIEW(app->problems_view), line_column);
    GtkCellRenderer *message_renderer = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *message_column = gtk_tree_view_column_new_with_attributes(
        "Message", message_renderer, "text", PROBLEM_MESSAGE, NULL);
    gtk_tree_view_column_set_expand(message_column, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(app->problems_view), message_column);
    g_signal_connect(app->problems_view, "row-activated",
                     G_CALLBACK(problem_row_activated), app);
    GtkWidget *problems_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(problems_scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(problems_scroll), app->problems_view);
    gtk_notebook_append_page(GTK_NOTEBOOK(app->bottom_notebook), problems_scroll,
                             gtk_label_new("Problems"));

#ifdef ROOK_HAVE_VTE
    GtkWidget *terminal_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(terminal_scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    app->terminal_widget = vte_terminal_new();
    vte_terminal_set_scrollback_lines(VTE_TERMINAL(app->terminal_widget), 10000);
    vte_terminal_set_audible_bell(VTE_TERMINAL(app->terminal_widget), FALSE);
    GdkRGBA terminal_fg, terminal_bg;
    gdk_rgba_parse(&terminal_fg, "#d8dee9");
    gdk_rgba_parse(&terminal_bg, "#171b22");
    vte_terminal_set_colors(VTE_TERMINAL(app->terminal_widget),
                            &terminal_fg, &terminal_bg, NULL, 0);
    PangoFontDescription *terminal_font = pango_font_description_from_string("Monospace 10");
    vte_terminal_set_font(VTE_TERMINAL(app->terminal_widget), terminal_font);
    pango_font_description_free(terminal_font);
    gtk_widget_set_name(app->terminal_widget, "rook-terminal");
    gtk_container_add(GTK_CONTAINER(terminal_scroll), app->terminal_widget);
    gtk_notebook_append_page(GTK_NOTEBOOK(app->bottom_notebook), terminal_scroll,
                             gtk_label_new("Terminal"));
#else
    app->terminal_hint = gtk_label_new(
        "Integrated terminal support was not built. Install libvte-2.91-dev and rebuild Rook.");
    gtk_label_set_line_wrap(GTK_LABEL(app->terminal_hint), TRUE);
    gtk_widget_set_margin_start(app->terminal_hint, 20);
    gtk_widget_set_margin_end(app->terminal_hint, 20);
    gtk_notebook_append_page(GTK_NOTEBOOK(app->bottom_notebook), app->terminal_hint,
                             gtk_label_new("Terminal"));
#endif

    GtkWidget *vertical_paned = gtk_paned_new(GTK_ORIENTATION_VERTICAL);
    gtk_paned_set_wide_handle(GTK_PANED(vertical_paned), TRUE);
    gtk_paned_pack1(GTK_PANED(vertical_paned), editor_area, TRUE, FALSE);
    gtk_paned_pack2(GTK_PANED(vertical_paned), app->bottom_notebook, FALSE, FALSE);
    gtk_paned_set_position(GTK_PANED(vertical_paned), 520);
    gtk_paned_pack2(GTK_PANED(main_paned), vertical_paned, TRUE, FALSE);
    gtk_paned_set_position(GTK_PANED(main_paned), 235);

    GtkWidget *status_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_name(status_bar, "rook-status-bar");
    gtk_widget_set_margin_start(status_bar, 10);
    gtk_widget_set_margin_end(status_bar, 10);
    gtk_widget_set_margin_top(status_bar, 4);
    gtk_widget_set_margin_bottom(status_bar, 4);
    app->status_label = gtk_label_new("Ready");
    gtk_label_set_xalign(GTK_LABEL(app->status_label), 0.0f);
    gtk_widget_set_hexpand(app->status_label, TRUE);
    app->position_label = gtk_label_new("Ln 1, Col 1");
    gtk_box_pack_start(GTK_BOX(status_bar), app->status_label, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(status_bar), app->position_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), status_bar, FALSE, FALSE, 0);

    GtkAccelGroup *accel_group = gtk_accel_group_new();
    gtk_window_add_accel_group(GTK_WINDOW(app->window), accel_group);
    add_accelerator(new_button, accel_group, GDK_KEY_n, GDK_CONTROL_MASK);
    add_accelerator(open_button, accel_group, GDK_KEY_o, GDK_CONTROL_MASK);
    add_accelerator(save_button, accel_group, GDK_KEY_s, GDK_CONTROL_MASK);
    add_accelerator(save_as_button, accel_group, GDK_KEY_s, GDK_CONTROL_MASK | GDK_SHIFT_MASK);
    add_accelerator(find_button, accel_group, GDK_KEY_h, GDK_CONTROL_MASK);
    add_accelerator(goto_button, accel_group, GDK_KEY_g, GDK_CONTROL_MASK);
    add_accelerator(format_button, accel_group, GDK_KEY_F, GDK_CONTROL_MASK | GDK_SHIFT_MASK);
    add_accelerator(preferences_button, accel_group, GDK_KEY_comma, GDK_CONTROL_MASK);
    add_accelerator(build_button, accel_group, GDK_KEY_b, GDK_CONTROL_MASK);
    add_accelerator(run_button, accel_group, GDK_KEY_F5, 0);
    add_accelerator(debug_button, accel_group, GDK_KEY_F6, 0);
    g_object_unref(accel_group);

    update_compiler_label(app);

    apply_css();
    refresh_project_files(app);
    create_document(app, NULL, "#include <stdio.h>\n\nint main(void)\n{\n    printf(\"Hello from Rook C Studio!\n\");\n    return 0;\n}\n");
    gtk_widget_show_all(app->window);
    set_process_busy(app, FALSE);
#ifdef ROOK_HAVE_VTE
    start_terminal_shell(app);
#endif
    gtk_window_present(GTK_WINDOW(app->window));
}

EditorApp *rook_editor_state_new(GtkApplication *application)
{
    EditorApp *app = g_new0(EditorApp, 1);
    app->application = application;
    return app;
}

void rook_editor_state_free(EditorApp *app)
{
    if (app == NULL)
        return;

    if (app->active_process != NULL)
        g_subprocess_force_exit(app->active_process);
    g_clear_object(&app->active_process);
    g_free(app->project_dir);
    g_free(app->compiler);
    g_free(app->c_standard);
    g_free(app->optimization);
    g_free(app->queued_terminal_command);
    if (app->problems_store != NULL)
        g_object_unref(app->problems_store);
    g_free(app);
}

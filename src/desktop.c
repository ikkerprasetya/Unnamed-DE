#include <gtk/gtk.h>
#include <string.h>

#define WINDOW_WIDTH 800
#define WINDOW_HEIGHT 600
#define ICON_SIZE 48
#define ICON_MIN 24
#define ICON_MAX 96
#define ICON_STEP 4
#define LABEL_DIVISOR 4
#define BOX_SPACING 4
#define PANEL_MARGIN 12
#define SLIDER_WIDTH 160
#define ROWS_PER_COLUMN 10
#define ROWS_MIN 3
#define ROWS_MAX 20
#define ROWS_STEP 1
#define REFILL_DELAY_MS 150
#define ENTRY_FADE_MS 220
#define ENTRY_SCALE_MS 160
#define WALLPAPER_FADE_MS 300
#define REVEAL_MS 200
#define STAGGER_BASE_MS 60
#define STAGGER_STEP_MS 25
#define STAGGER_MAX_MS 500

#define ENTRY_ATTRIBUTES                       \
    G_FILE_ATTRIBUTE_STANDARD_NAME ","         \
    G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME "," \
    G_FILE_ATTRIBUTE_STANDARD_ICON ","         \
    G_FILE_ATTRIBUTE_STANDARD_TYPE

typedef struct {
    gchar *name;
    gchar *title;
    gchar *key;
    GIcon *icon;
    gboolean folder;
} Entry;

static GtkWidget *picture;
static GtkWidget *flow;
static GFileMonitor *directory_monitor;
static GFileMonitor *wallpaper_monitor;
static GHashTable *known;
static gchar *wallpaper_file;
static gchar *loaded_path;
static guint refill_source;
static guint swap_source;
static gint icon_size = ICON_SIZE;

static const gchar *desktop_directory(void) {
    return g_get_user_special_dir(G_USER_DIRECTORY_DESKTOP);
}

static gboolean is_hidden(const gchar *name) {
    return name == NULL || name[0] == '.';
}

static gint label_chars(void) {
    return icon_size / LABEL_DIVISOR;
}

static void load_css(void) {
    g_autoptr(GtkCssProvider) provider = gtk_css_provider_new();
    g_autofree gchar *css = g_strdup_printf(
        "button.entry { transition: opacity %dms ease, transform %dms ease; }"
        "button.entry.fresh { opacity: 0; transform: scale(0.85); }"
        "button.entry:hover { transform: scale(1.08); }"
        "picture.wall { transition: opacity %dms ease; }"
        "picture.wall.dim { opacity: 0; }",
        ENTRY_FADE_MS, ENTRY_SCALE_MS, WALLPAPER_FADE_MS);

    gtk_css_provider_load_from_string(provider, css);
    gtk_style_context_add_provider_for_display(gdk_display_get_default(),
                                               GTK_STYLE_PROVIDER(provider),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
}

static gchar *read_wallpaper_path(void) {
    gchar *contents = NULL;

    if (!g_file_get_contents(wallpaper_file, &contents, NULL, NULL)) {
        return NULL;
    }
    g_strstrip(contents);
    if (contents[0] == '\0' || !g_file_test(contents, G_FILE_TEST_IS_REGULAR)) {
        g_free(contents);
        return NULL;
    }
    return contents;
}

static gboolean swap_wallpaper(gpointer data) {
    (void)data;
    swap_source = 0;
    gtk_picture_set_filename(GTK_PICTURE(picture), loaded_path);
    gtk_widget_remove_css_class(picture, "dim");
    return G_SOURCE_REMOVE;
}

// The first wallpaper is set at once, later ones fade out and back in.
static void refresh_wallpaper(void) {
    gchar *path = read_wallpaper_path();
    gboolean first;

    if (path == NULL || g_strcmp0(path, loaded_path) == 0) {
        g_free(path);
        return;
    }
    first = loaded_path == NULL;
    g_free(loaded_path);
    loaded_path = path;
    if (first) {
        gtk_picture_set_filename(GTK_PICTURE(picture), loaded_path);
        return;
    }
    gtk_widget_add_css_class(picture, "dim");
    g_clear_handle_id(&swap_source, g_source_remove);
    swap_source = g_timeout_add(WALLPAPER_FADE_MS, swap_wallpaper, NULL);
}

static void on_wallpaper_changed(GFileMonitor *source, GFile *file, GFile *other,
                                 GFileMonitorEvent event, gpointer data) {
    (void)source;
    (void)file;
    (void)other;
    (void)event;
    (void)data;
    refresh_wallpaper();
}

static void watch_wallpaper(void) {
    g_autoptr(GFile) file = g_file_new_for_path(wallpaper_file);
    g_autoptr(GError) error = NULL;

    wallpaper_monitor = g_file_monitor_file(file, G_FILE_MONITOR_WATCH_MOVES, NULL, &error);
    if (wallpaper_monitor == NULL) {
        g_warning("cannot watch %s: %s", wallpaper_file, (*error).message);
        return;
    }
    g_signal_connect(wallpaper_monitor, "changed", G_CALLBACK(on_wallpaper_changed), NULL);
}

static void open_entry(GtkButton *button, gpointer data) {
    g_autoptr(GdkAppLaunchContext) context =
        gdk_display_get_app_launch_context(gtk_widget_get_display(GTK_WIDGET(button)));
    g_autoptr(GError) error = NULL;
    const gchar *uri = data;

    if (!g_app_info_launch_default_for_uri(uri, G_APP_LAUNCH_CONTEXT(context), &error)) {
        g_warning("cannot open %s: %s", uri, (*error).message);
    }
}

static void free_uri(gpointer data, GClosure *closure) {
    (void)closure;
    g_free(data);
}

static void free_entry(gpointer data) {
    Entry *entry = data;

    g_free((*entry).name);
    g_free((*entry).title);
    g_free((*entry).key);
    g_clear_object(&(*entry).icon);
    g_free(entry);
}

static Entry *new_entry(GFileInfo *info) {
    Entry *entry = g_new0(Entry, 1);
    GIcon *icon = g_file_info_get_icon(info);

    (*entry).name = g_strdup(g_file_info_get_name(info));
    (*entry).title = g_strdup(g_file_info_get_display_name(info));
    (*entry).key = g_utf8_collate_key_for_filename((*entry).title, strlen((*entry).title));
    (*entry).folder = g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
    if (icon != NULL) {
        (*entry).icon = g_object_ref(icon);
    }
    return entry;
}

// Folders come first, then names in natural order (file2 before file10).
static gint compare_entries(gconstpointer a, gconstpointer b) {
    const Entry *left = a;
    const Entry *right = b;

    if ((*left).folder != (*right).folder) {
        return (*left).folder ? G_MININT : G_MAXINT;
    }
    return strcmp((*left).key, (*right).key);
}

static GList *read_entries(const gchar *directory) {
    g_autoptr(GFile) file = NULL;
    g_autoptr(GFileEnumerator) children = NULL;
    g_autoptr(GError) error = NULL;
    GList *entries = NULL;
    GFileInfo *info = NULL;

    if (directory == NULL) {
        return NULL;
    }
    file = g_file_new_for_path(directory);
    children = g_file_enumerate_children(file, ENTRY_ATTRIBUTES, G_FILE_QUERY_INFO_NONE,
                                         NULL, &error);
    if (children == NULL) {
        g_warning("cannot read %s: %s", directory, (*error).message);
        return NULL;
    }
    while (g_file_enumerator_iterate(children, &info, NULL, NULL, &error) && info != NULL) {
        if (!is_hidden(g_file_info_get_name(info))) {
            entries = g_list_prepend(entries, new_entry(info));
        }
    }
    if (error != NULL) {
        g_warning("cannot read %s: %s", directory, (*error).message);
    }
    return g_list_sort(entries, compare_entries);
}

// Drops the reference taken when the reveal was scheduled.
static void reveal_entry(gpointer data) {
    GtkWidget *button = GTK_WIDGET(data);

    gtk_widget_remove_css_class(button, "fresh");
    g_object_unref(button);
}

static void animate_entry(GtkWidget *button, guint order) {
    guint delay = MIN(STAGGER_BASE_MS + order * STAGGER_STEP_MS, (guint)STAGGER_MAX_MS);

    gtk_widget_add_css_class(button, "fresh");
    g_timeout_add_once(delay, reveal_entry, g_object_ref(button));
}

static void resize_entry(GtkWidget *button) {
    GtkWidget *image = g_object_get_data(G_OBJECT(button), "icon");
    GtkWidget *label = g_object_get_data(G_OBJECT(button), "label");

    if (image != NULL) {
        gtk_image_set_pixel_size(GTK_IMAGE(image), icon_size);
    }
    gtk_label_set_max_width_chars(GTK_LABEL(label), label_chars());
}

static GtkWidget *build_entry(const gchar *directory, const Entry *entry) {
    g_autofree gchar *path = g_build_filename(directory, (*entry).name, NULL);
    g_autoptr(GFile) file = g_file_new_for_path(path);
    GtkWidget *button = gtk_button_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, BOX_SPACING);
    GtkWidget *label = gtk_label_new((*entry).title);

    if ((*entry).icon != NULL) {
        GtkWidget *image = gtk_image_new_from_gicon((*entry).icon);

        gtk_box_append(GTK_BOX(box), image);
        g_object_set_data(G_OBJECT(button), "icon", image);
    }
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_append(GTK_BOX(box), label);
    g_object_set_data(G_OBJECT(button), "label", label);
    gtk_button_set_child(GTK_BUTTON(button), box);
    resize_entry(button);
    gtk_widget_set_tooltip_text(button, (*entry).title);
    gtk_widget_add_css_class(button, "entry");
    g_signal_connect_data(button, "clicked", G_CALLBACK(open_entry), g_file_get_uri(file),
                          free_uri, 0);
    return button;
}

// Only names not seen before get the fade in, the rest appear at once.
static void fill_icons(void) {
    const gchar *directory = desktop_directory();
    GHashTable *current = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GList *entries = read_entries(directory);
    GList *item;
    guint order = 0;

    gtk_flow_box_remove_all(GTK_FLOW_BOX(flow));
    for (item = entries; item != NULL; item = (*item).next) {
        const Entry *entry = (*item).data;
        GtkWidget *button = build_entry(directory, entry);

        if (!g_hash_table_contains(known, (*entry).name)) {
            animate_entry(button, order++);
        }
        g_hash_table_add(current, g_strdup((*entry).name));
        gtk_flow_box_append(GTK_FLOW_BOX(flow), button);
        gtk_widget_set_focusable(gtk_widget_get_parent(button), FALSE);
    }
    g_list_free_full(entries, free_entry);
    g_hash_table_unref(known);
    known = current;
}

static gboolean run_refill(gpointer data) {
    (void)data;
    refill_source = 0;
    fill_icons();
    return G_SOURCE_REMOVE;
}

static void schedule_refill(void) {
    if (refill_source == 0) {
        refill_source = g_timeout_add(REFILL_DELAY_MS, run_refill, NULL);
    }
}

static gboolean is_visible_file(GFile *file) {
    g_autofree gchar *name = file != NULL ? g_file_get_basename(file) : NULL;

    return !is_hidden(name);
}

// A rename from a hidden name to a visible one must also refill.
static void on_directory_changed(GFileMonitor *source, GFile *file, GFile *other,
                                 GFileMonitorEvent event, gpointer data) {
    (void)source;
    (void)data;
    if (!is_visible_file(file) && !is_visible_file(other)) {
        return;
    }
    switch (event) {
    case G_FILE_MONITOR_EVENT_CREATED:
    case G_FILE_MONITOR_EVENT_DELETED:
    case G_FILE_MONITOR_EVENT_RENAMED:
    case G_FILE_MONITOR_EVENT_MOVED_IN:
    case G_FILE_MONITOR_EVENT_MOVED_OUT:
        schedule_refill();
        break;
    default:
        break;
    }
}

static void watch_directory(void) {
    const gchar *directory = desktop_directory();
    g_autoptr(GFile) file = NULL;
    g_autoptr(GError) error = NULL;

    if (directory == NULL) {
        return;
    }
    file = g_file_new_for_path(directory);
    directory_monitor = g_file_monitor_directory(file, G_FILE_MONITOR_WATCH_MOVES, NULL, &error);
    if (directory_monitor == NULL) {
        g_warning("cannot watch %s: %s", directory, (*error).message);
        return;
    }
    g_signal_connect(directory_monitor, "changed", G_CALLBACK(on_directory_changed), NULL);
}

static void apply_icon_size(void) {
    GtkWidget *child;

    for (child = gtk_widget_get_first_child(flow); child != NULL;
         child = gtk_widget_get_next_sibling(child)) {
        resize_entry(gtk_flow_box_child_get_child(GTK_FLOW_BOX_CHILD(child)));
    }
}

static void on_size_changed(GtkAdjustment *adjustment, gpointer data) {
    gint size = (gint)gtk_adjustment_get_value(adjustment);

    (void)data;
    if (size != icon_size) {
        icon_size = size;
        apply_icon_size();
    }
}

static void on_rows_changed(GtkAdjustment *adjustment, gpointer data) {
    (void)data;
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow),
                                           (guint)gtk_adjustment_get_value(adjustment));
}

static void toggle_panel(GtkButton *button, gpointer data) {
    GtkRevealer *revealer = GTK_REVEALER(data);

    (void)button;
    gtk_revealer_set_reveal_child(revealer, !gtk_revealer_get_reveal_child(revealer));
}

static GtkWidget *build_slider(const gchar *title, gdouble min, gdouble max, gdouble step,
                               gdouble value, GCallback callback) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_VERTICAL, BOX_SPACING);
    GtkWidget *label = gtk_label_new(title);
    GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, min, max, step);

    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_scale_set_digits(GTK_SCALE(scale), 0);
    gtk_scale_set_draw_value(GTK_SCALE(scale), TRUE);
    gtk_widget_set_size_request(scale, SLIDER_WIDTH, 0);
    gtk_range_set_round_digits(GTK_RANGE(scale), 0);
    gtk_range_set_value(GTK_RANGE(scale), value);
    g_signal_connect(gtk_range_get_adjustment(GTK_RANGE(scale)), "value_changed",
                     callback, NULL);
    gtk_box_append(GTK_BOX(row), label);
    gtk_box_append(GTK_BOX(row), scale);
    return row;
}

static GtkWidget *build_dock(void) {
    GtkWidget *dock = gtk_box_new(GTK_ORIENTATION_VERTICAL, BOX_SPACING);
    GtkWidget *revealer = gtk_revealer_new();
    GtkWidget *sliders = gtk_box_new(GTK_ORIENTATION_VERTICAL, BOX_SPACING);
    GtkWidget *toggle = gtk_button_new_with_label("Scale");

    gtk_revealer_set_transition_type(GTK_REVEALER(revealer), GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP);
    gtk_revealer_set_transition_duration(GTK_REVEALER(revealer), REVEAL_MS);
    gtk_box_append(GTK_BOX(sliders),
                   build_slider("Icon size", ICON_MIN, ICON_MAX, ICON_STEP, icon_size,
                                G_CALLBACK(on_size_changed)));
    gtk_box_append(GTK_BOX(sliders),
                   build_slider("Rows per column", ROWS_MIN, ROWS_MAX, ROWS_STEP, ROWS_PER_COLUMN,
                                G_CALLBACK(on_rows_changed)));
    gtk_revealer_set_child(GTK_REVEALER(revealer), sliders);
    g_signal_connect(toggle, "clicked", G_CALLBACK(toggle_panel), revealer);
    gtk_box_append(GTK_BOX(dock), revealer);
    gtk_box_append(GTK_BOX(dock), toggle);
    gtk_widget_set_halign(dock, GTK_ALIGN_END);
    gtk_widget_set_valign(dock, GTK_ALIGN_END);
    gtk_widget_set_margin_end(dock, PANEL_MARGIN);
    gtk_widget_set_margin_bottom(dock, PANEL_MARGIN);
    return dock;
}

static GtkWidget *build_icons(void) {
    flow = gtk_flow_box_new();
    gtk_orientable_set_orientation(GTK_ORIENTABLE(flow), GTK_ORIENTATION_VERTICAL);
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_NONE);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), ROWS_PER_COLUMN);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(flow), TRUE);
    gtk_widget_set_halign(flow, GTK_ALIGN_START);
    gtk_widget_set_valign(flow, GTK_ALIGN_START);
    watch_directory();
    fill_icons();
    return flow;
}

static GtkWidget *build_wallpaper(void) {
    picture = gtk_picture_new();
    gtk_widget_add_css_class(picture, "wall");
    gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_COVER);
    watch_wallpaper();
    refresh_wallpaper();
    return picture;
}

static void activate(GtkApplication *app, gpointer data) {
    GtkWidget *window = gtk_application_window_new(app);
    GtkWidget *overlay = gtk_overlay_new();

    (void)data;
    load_css();
    gtk_window_set_title(GTK_WINDOW(window), "desktop_de");
    gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
    gtk_window_set_default_size(GTK_WINDOW(window), WINDOW_WIDTH, WINDOW_HEIGHT);
    gtk_overlay_set_child(GTK_OVERLAY(overlay), build_wallpaper());
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), build_icons());
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), build_dock());
    gtk_window_set_child(GTK_WINDOW(window), overlay);
    gtk_window_present(GTK_WINDOW(window));
}

int main(int argc, char **argv) {
    GtkApplication *app = gtk_application_new("de.bare.desktop", G_APPLICATION_NON_UNIQUE);
    int status;

    wallpaper_file = g_build_filename(g_get_user_config_dir(), "de", "wallpaper", NULL);
    known = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    status = g_application_run(G_APPLICATION(app), argc, argv);
    g_clear_handle_id(&refill_source, g_source_remove);
    g_clear_handle_id(&swap_source, g_source_remove);
    g_clear_object(&directory_monitor);
    g_clear_object(&wallpaper_monitor);
    g_clear_pointer(&known, g_hash_table_unref);
    g_free(wallpaper_file);
    g_free(loaded_path);
    g_object_unref(app);
    return status;
}
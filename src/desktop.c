#include <gtk/gtk.h>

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
#define REFRESH_SECONDS 3
#define REFILL_DELAY_MS 150
#define ENTRY_FADE_MS 220
#define ENTRY_SCALE_MS 160
#define WALLPAPER_FADE_MS 300
#define REVEAL_MS 200
#define STAGGER_BASE_MS 60
#define STAGGER_STEP_MS 25
#define STAGGER_MAX_MS 500

static GtkWidget *picture;
static GtkWidget *flow;
static GFileMonitor *monitor;
static GHashTable *known;
static gchar *loaded_path;
static guint refill_source;
static guint swap_source;
static guint refresh_source;
static gint icon_size = ICON_SIZE;

static const gchar *desktop_directory(void) {
    return g_get_user_special_dir(G_USER_DIRECTORY_DESKTOP);
}

static gint compare_names(gconstpointer a, gconstpointer b) {
    return g_utf8_collate((const gchar *)a, (const gchar *)b);
}

static void free_uri(gpointer data, GClosure *closure) {
    (void)closure;
    g_free(data);
}

static gint label_chars(void) {
    return icon_size / LABEL_DIVISOR;
}

static gboolean is_hidden(const gchar *name) {
    return name == NULL || name[0] == '.';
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
    g_autofree gchar *file = g_build_filename(g_get_user_config_dir(), "de", "wallpaper", NULL);
    gchar *contents = NULL;

    if (!g_file_get_contents(file, &contents, NULL, NULL)) {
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
    if (loaded_path != NULL) {
        gtk_picture_set_filename(GTK_PICTURE(picture), loaded_path);
    }
    gtk_widget_remove_css_class(picture, "dim");
    return G_SOURCE_REMOVE;
}

// The first wallpaper is set at once, later ones fade out and back in.
static gboolean refresh_wallpaper(gpointer data) {
    gchar *path = read_wallpaper_path();
    gboolean first;

    (void)data;
    if (path == NULL || g_strcmp0(path, loaded_path) == 0) {
        g_free(path);
        return G_SOURCE_CONTINUE;
    }
    first = loaded_path == NULL;
    g_free(loaded_path);
    loaded_path = path;
    if (first) {
        gtk_picture_set_filename(GTK_PICTURE(picture), loaded_path);
        return G_SOURCE_CONTINUE;
    }
    gtk_widget_add_css_class(picture, "dim");
    g_clear_handle_id(&swap_source, g_source_remove);
    swap_source = g_timeout_add(WALLPAPER_FADE_MS, swap_wallpaper, NULL);
    return G_SOURCE_CONTINUE;
}

static void open_entry(GtkButton *button, gpointer data) {
    g_autoptr(GError) error = NULL;

    (void)button;
    if (!g_app_info_launch_default_for_uri((const char *)data, NULL, &error)) {
        g_warning("cannot open %s: %s", (const char *)data,
                  error != NULL ? (*error).message : "unknown error");
    }
}

// Drops the reference taken when the reveal was scheduled.
static void reveal_entry(gpointer data) {
    GtkWidget *button = GTK_WIDGET(data);

    gtk_widget_remove_css_class(button, "fresh");
    g_object_unref(button);
}

static GtkWidget *build_entry(const gchar *directory, const gchar *name,
                              gboolean fresh, guint order) {
    g_autoptr(GFile) file = g_file_new_build_filename(directory, name, NULL);
    g_autoptr(GFileInfo) info = g_file_query_info(file,
                                                  G_FILE_ATTRIBUTE_STANDARD_ICON ","
                                                  G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME,
                                                  G_FILE_QUERY_INFO_NONE, NULL, NULL);
    GtkWidget *button = gtk_button_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, BOX_SPACING);
    GtkWidget *image = NULL;
    GtkWidget *label;
    const gchar *text = name;

    if (info != NULL) {
        GIcon *icon = g_file_info_get_icon(info);
        const gchar *display = g_file_info_get_display_name(info);

        if (icon != NULL) {
            image = gtk_image_new_from_gicon(icon);
            gtk_image_set_pixel_size(GTK_IMAGE(image), icon_size);
            gtk_box_append(GTK_BOX(box), image);
        }
        if (display != NULL) {
            text = display;
        }
    }
    label = gtk_label_new(text);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(label), label_chars());
    gtk_widget_set_tooltip_text(label, text);
    gtk_box_append(GTK_BOX(box), label);
    gtk_button_set_child(GTK_BUTTON(button), box);
    gtk_widget_add_css_class(button, "entry");
    g_object_set_data(G_OBJECT(button), "icon", image);
    g_object_set_data(G_OBJECT(button), "label", label);
    g_signal_connect_data(button, "clicked", G_CALLBACK(open_entry), g_file_get_uri(file),
                          free_uri, 0);

    if (fresh) {
        guint delay = MIN((guint)STAGGER_BASE_MS + order * STAGGER_STEP_MS,
                          (guint)STAGGER_MAX_MS);

        gtk_widget_add_css_class(button, "fresh");
        g_timeout_add_once(delay, reveal_entry, g_object_ref(button));
    }
    return button;
}

static void apply_icon_size(void) {
    GtkWidget *child;

    for (child = gtk_widget_get_first_child(flow); child != NULL;
         child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *button = gtk_flow_box_child_get_child(GTK_FLOW_BOX_CHILD(child));
        GtkWidget *image = g_object_get_data(G_OBJECT(button), "icon");
        GtkWidget *label = g_object_get_data(G_OBJECT(button), "label");

        if (image != NULL) {
            gtk_image_set_pixel_size(GTK_IMAGE(image), icon_size);
        }
        if (label != NULL) {
            gtk_label_set_max_width_chars(GTK_LABEL(label), label_chars());
        }
    }
}

static GList *read_names(const gchar *directory) {
    GList *names = NULL;
    GDir *dir;
    const gchar *name;

    if (directory == NULL) {
        return NULL;
    }
    dir = g_dir_open(directory, 0, NULL);
    if (dir == NULL) {
        return NULL;
    }
    while ((name = g_dir_read_name(dir)) != NULL) {
        if (!is_hidden(name)) {
            names = g_list_prepend(names, g_strdup(name));
        }
    }
    g_dir_close(dir);
    return g_list_sort(names, compare_names);
}

// Only names not seen before get the fade in, the rest appear at once.
static void fill_icons(void) {
    const gchar *directory = desktop_directory();
    GHashTable *current = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GList *names = read_names(directory);
    GList *item;
    guint order = 0;

    gtk_flow_box_remove_all(GTK_FLOW_BOX(flow));
    for (item = names; item != NULL; item = (*item).next) {
        const gchar *entry = (const gchar *)(*item).data;
        gboolean fresh = !g_hash_table_contains(known, entry);

        g_hash_table_add(current, g_strdup(entry));
        gtk_flow_box_append(GTK_FLOW_BOX(flow), build_entry(directory, entry, fresh, order));
        if (fresh) {
            order++;
        }
    }
    g_list_free_full(names, g_free);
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

static void on_directory_changed(GFileMonitor *source, GFile *file, GFile *other,
                                 GFileMonitorEvent event, gpointer data) {
    g_autofree gchar *name = file != NULL ? g_file_get_basename(file) : NULL;

    (void)source;
    (void)other;
    (void)data;
    if (is_hidden(name)) {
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

    if (directory == NULL) {
        return;
    }
    file = g_file_new_for_path(directory);
    monitor = g_file_monitor_directory(file, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    if (monitor != NULL) {
        g_signal_connect(monitor, "changed", G_CALLBACK(on_directory_changed), NULL);
    }
}

static void on_size_changed(GObject *object, GParamSpec *pspec, gpointer data) {
    (void)pspec;
    (void)data;
    icon_size = (gint)gtk_adjustment_get_value(GTK_ADJUSTMENT(object));
    apply_icon_size();
}

static void on_rows_changed(GObject *object, GParamSpec *pspec, gpointer data) {
    (void)pspec;
    (void)data;
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow),
                                           (guint)gtk_adjustment_get_value(GTK_ADJUSTMENT(object)));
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
    gtk_range_set_value(GTK_RANGE(scale), value);
    g_signal_connect(gtk_range_get_adjustment(GTK_RANGE(scale)), "notify::value",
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
    known = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    flow = gtk_flow_box_new();
    gtk_orientable_set_orientation(GTK_ORIENTABLE(flow), GTK_ORIENTATION_VERTICAL);
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_NONE);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), ROWS_PER_COLUMN);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(flow), TRUE);
    gtk_widget_set_halign(flow, GTK_ALIGN_START);
    gtk_widget_set_valign(flow, GTK_ALIGN_START);
    fill_icons();
    watch_directory();
    return flow;
}

static void activate(GtkApplication *app, gpointer data) {
    GtkWidget *window = gtk_application_window_new(app);
    GtkWidget *overlay = gtk_overlay_new();

    (void)data;
    load_css();
    gtk_window_set_title(GTK_WINDOW(window), "desktop_de");
    gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
    gtk_window_set_default_size(GTK_WINDOW(window), WINDOW_WIDTH, WINDOW_HEIGHT);

    picture = gtk_picture_new();
    gtk_widget_add_css_class(picture, "wall");
    gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_COVER);
    gtk_overlay_set_child(GTK_OVERLAY(overlay), picture);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), build_icons());
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), build_dock());
    gtk_window_set_child(GTK_WINDOW(window), overlay);

    refresh_wallpaper(NULL);
    refresh_source = g_timeout_add_seconds(REFRESH_SECONDS, refresh_wallpaper, NULL);
    gtk_window_present(GTK_WINDOW(window));
}

int main(int argc, char **argv) {
    GtkApplication *app = gtk_application_new("de.bare.desktop", G_APPLICATION_NON_UNIQUE);
    int status;

    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    status = g_application_run(G_APPLICATION(app), argc, argv);
    g_clear_handle_id(&refresh_source, g_source_remove);
    g_clear_handle_id(&refill_source, g_source_remove);
    g_clear_handle_id(&swap_source, g_source_remove);
    g_clear_object(&monitor);
    g_clear_pointer(&known, g_hash_table_unref);
    g_free(loaded_path);
    g_object_unref(app);
    return status;
}
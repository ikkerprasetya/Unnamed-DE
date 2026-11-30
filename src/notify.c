#include <gio/gio.h>
#include <gtk/gtk.h>

#define WINDOW_WIDTH 320
#define WINDOW_HEIGHT 90
#define DEFAULT_SECONDS 5
#define MILLISECONDS 1000
#define REASON_EXPIRED 1
#define REASON_CLOSED 3
#define BUS_NAME "org.freedesktop.Notifications"
#define OBJECT_PATH "/org/freedesktop/Notifications"

static const gchar introspection_xml[] =
    "<node>"
    "<interface name='org.freedesktop.Notifications'>"
    "<method name='GetCapabilities'>"
    "<arg type='as' direction='out'/>"
    "</method>"
    "<method name='Notify'>"
    "<arg type='s' name='app_name' direction='in'/>"
    "<arg type='u' name='replaces_id' direction='in'/>"
    "<arg type='s' name='app_icon' direction='in'/>"
    "<arg type='s' name='summary' direction='in'/>"
    "<arg type='s' name='body' direction='in'/>"
    "<arg type='as' name='actions' direction='in'/>"
    "<arg type='a{sv}' name='hints' direction='in'/>"
    "<arg type='i' name='expire_timeout' direction='in'/>"
    "<arg type='u' name='id' direction='out'/>"
    "</method>"
    "<method name='CloseNotification'>"
    "<arg type='u' name='id' direction='in'/>"
    "</method>"
    "<method name='GetServerInformation'>"
    "<arg type='s' direction='out'/>"
    "<arg type='s' direction='out'/>"
    "<arg type='s' direction='out'/>"
    "<arg type='s' direction='out'/>"
    "</method>"
    "<signal name='NotificationClosed'>"
    "<arg type='u' name='id'/>"
    "<arg type='u' name='reason'/>"
    "</signal>"
    "</interface>"
    "</node>";

static GDBusNodeInfo *node;
static GDBusConnection *bus;
static GtkWidget *window;
static GtkWidget *summary_label;
static GtkWidget *body_label;
static guint timer;
static guint next_id = 1;
static guint current_id;

// Hides the window and tells the sender why, when a notification was showing.
static void close_notification(guint reason) {
    guint id = current_id;

    if (timer != 0) {
        g_source_remove(timer);
        timer = 0;
    }
    gtk_widget_set_visible(window, FALSE);
    current_id = 0;
    if (id != 0 && bus != NULL) {
        g_dbus_connection_emit_signal(bus, NULL, OBJECT_PATH, BUS_NAME, "NotificationClosed",
                                      g_variant_new("(uu)", id, reason), NULL);
    }
}

static gboolean on_expired(gpointer data) {
    (void)data;
    timer = 0;
    close_notification(REASON_EXPIRED);
    return G_SOURCE_REMOVE;
}

static void show_notification(guint id, const gchar *summary, const gchar *body,
                              guint seconds) {
    current_id = id;
    gtk_label_set_text(GTK_LABEL(summary_label), summary);
    gtk_label_set_text(GTK_LABEL(body_label), body);
    gtk_window_present(GTK_WINDOW(window));
    if (timer != 0) {
        g_source_remove(timer);
    }
    timer = g_timeout_add_seconds(seconds, on_expired, NULL);
}

static void handle_notify(GVariant *parameters, GDBusMethodInvocation *invocation) {
    const gchar *app;
    const gchar *icon;
    const gchar *summary;
    const gchar *body;
    guint replaces;
    guint id;
    guint seconds = DEFAULT_SECONDS;
    gint timeout;
    GVariant *actions;
    GVariant *hints;

    g_variant_get(parameters, "(&su&s&s&s@as@a{sv}i)", &app, &replaces, &icon,
                  &summary, &body, &actions, &hints, &timeout);
    if (timeout > 0) {
        seconds = (guint)((timeout + MILLISECONDS - 1) / MILLISECONDS);
    }
    id = replaces != 0 ? replaces : next_id++;
    show_notification(id, summary, body, seconds);
    g_variant_unref(actions);
    g_variant_unref(hints);
    g_dbus_method_invocation_return_value(invocation, g_variant_new("(u)", id));
}

static void handle_capabilities(GDBusMethodInvocation *invocation) {
    GVariantBuilder builder;

    g_variant_builder_init(&builder, G_VARIANT_TYPE("as"));
    g_variant_builder_add(&builder, "s", "body");
    g_dbus_method_invocation_return_value(invocation, g_variant_new("(as)", &builder));
}

static void handle_close(GVariant *parameters, GDBusMethodInvocation *invocation) {
    guint id;

    g_variant_get(parameters, "(u)", &id);
    if (id == current_id) {
        close_notification(REASON_CLOSED);
    }
    g_dbus_method_invocation_return_value(invocation, NULL);
}

static void handle_method(GDBusConnection *connection, const gchar *sender,
                          const gchar *object_path, const gchar *interface_name,
                          const gchar *method_name, GVariant *parameters,
                          GDBusMethodInvocation *invocation, gpointer data) {
    (void)connection;
    (void)sender;
    (void)object_path;
    (void)interface_name;
    (void)data;
    if (g_strcmp0(method_name, "Notify") == 0) {
        handle_notify(parameters, invocation);
    } else if (g_strcmp0(method_name, "GetCapabilities") == 0) {
        handle_capabilities(invocation);
    } else if (g_strcmp0(method_name, "GetServerInformation") == 0) {
        g_dbus_method_invocation_return_value(invocation,
                                              g_variant_new("(ssss)", "de", "bare", "1", "1.2"));
    } else if (g_strcmp0(method_name, "CloseNotification") == 0) {
        handle_close(parameters, invocation);
    }
}

static const GDBusInterfaceVTable vtable = {handle_method, NULL, NULL};

static void on_bus_acquired(GDBusConnection *connection, const gchar *name, gpointer data) {
    (void)name;
    (void)data;
    bus = connection;
    g_dbus_connection_register_object(connection, OBJECT_PATH,
                                      g_dbus_node_info_lookup_interface(node, BUS_NAME),
                                      &vtable, NULL, NULL, NULL);
}

// Another notification daemon owns the name, so there is nothing left to do.
static void on_name_lost(GDBusConnection *connection, const gchar *name, gpointer data) {
    (void)connection;
    (void)name;
    (void)data;
    g_application_quit(g_application_get_default());
}

static void activate(GtkApplication *app, gpointer data) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    (void)data;
    window = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(window), "notify_de");
    gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
    gtk_window_set_default_size(GTK_WINDOW(window), WINDOW_WIDTH, WINDOW_HEIGHT);

    summary_label = gtk_label_new("");
    body_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(summary_label), 0);
    gtk_label_set_xalign(GTK_LABEL(body_label), 0);
    gtk_label_set_wrap(GTK_LABEL(body_label), TRUE);
    gtk_box_append(GTK_BOX(box), summary_label);
    gtk_box_append(GTK_BOX(box), body_label);
    gtk_window_set_child(GTK_WINDOW(window), box);
    g_application_hold(G_APPLICATION(app));
}

int main(int argc, char **argv) {
    GtkApplication *app = gtk_application_new("de.bare.notify", G_APPLICATION_NON_UNIQUE);
    guint owner;
    int status;

    node = g_dbus_node_info_new_for_xml(introspection_xml, NULL);
    owner = g_bus_own_name(G_BUS_TYPE_SESSION, BUS_NAME, G_BUS_NAME_OWNER_FLAGS_NONE,
                           on_bus_acquired, NULL, on_name_lost, NULL, NULL);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    status = g_application_run(G_APPLICATION(app), argc, argv);
    g_bus_unown_name(owner);
    g_dbus_node_info_unref(node);
    g_object_unref(app);
    return status;
}
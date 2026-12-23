// Long-lived BlueZ external Profile1 provider for CarPlay / Wireless iAP.
// Keeps its D-Bus connection alive so the SDP records stay registered.
#include <gio/gio.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>

static const gchar xml[] =
"<node>"
" <interface name='org.bluez.Profile1'>"
"  <method name='NewConnection'>"
"   <arg type='o' name='device' direction='in'/>"
"   <arg type='h' name='fd' direction='in'/>"
"   <arg type='a{sv}' name='fd_properties' direction='in'/>"
"  </method>"
"  <method name='RequestDisconnection'>"
"   <arg type='o' name='device' direction='in'/>"
"  </method>"
"  <method name='Release'/>"
" </interface>"
"</node>";

static void spawn_harness(int fd) {
    static char lines[9][256]; static char *args[12];
    FILE *f = fopen("/tmp/allplay-tesla/iap2.args", "r");
    if (!f) { fprintf(stderr, "iap2.args missing\n"); return; }
    for (int i = 0; i < 9; ++i) {
        if (!fgets(lines[i], sizeof lines[i], f)) { fclose(f); fprintf(stderr, "iap2.args short at %d\n", i); return; }
        size_t n = strlen(lines[i]); while (n && (lines[i][n-1] == '\n' || lines[i][n-1] == '\r')) lines[i][--n] = 0;
    }
    fclose(f);
    static char sfd[16]; snprintf(sfd, sizeof sfd, "%d", fd);
    args[0] = "/tmp/allplay-tesla/iap2-fd-test";
    args[1] = sfd; args[2] = lines[0]; args[3] = lines[1]; args[4] = lines[2]; args[5] = lines[3];
    args[6] = lines[4]; args[7] = lines[5]; args[8] = lines[6]; args[9] = lines[7]; args[10] = lines[8]; args[11] = NULL;
    int fl = fcntl(fd, F_GETFD); if (fl >= 0) fcntl(fd, F_SETFD, fl & ~FD_CLOEXEC);
    pid_t pid = fork();
    if (pid == 0) {
        int lf = open("/tmp/iap2-fd-test.log", O_WRONLY|O_CREAT|O_APPEND, 0600);
        if (lf >= 0) { dup2(lf, 1); dup2(lf, 2); if (lf > 2) close(lf); }
        execv(args[0], args);
        _exit(127);
    }
    fprintf(stderr, "spawned iap2-fd-test pid=%d fd=%d\n", (int)pid, fd);
    close(fd);
}

static void on_method_call(GDBusConnection *conn, const gchar *sender,
                           const gchar *object_path, const gchar *interface_name,
                           const gchar *method_name, GVariant *parameters,
                           GDBusMethodInvocation *inv, gpointer user_data) {
    (void)conn; (void)sender; (void)object_path; (void)interface_name; (void)user_data;
    if (!strcmp(method_name, "NewConnection")) {
        const gchar *device = NULL; gint32 idx = 0; GVariant *props = NULL;
        g_variant_get(parameters, "(&oh@a{sv})", &device, &idx, &props);
        GUnixFDList *fds = g_dbus_message_get_unix_fd_list(g_dbus_method_invocation_get_message(inv));
        gint fd = -1;
        if (fds) fd = g_unix_fd_list_get(fds, idx, NULL);
        fprintf(stderr, "NewConnection fdidx=%d fd=%d\n", idx, fd);
        if (fd >= 0) spawn_harness(fd);
        g_dbus_method_invocation_return_value(inv, NULL);
        if (props) g_variant_unref(props);
    } else if (!strcmp(method_name, "RequestDisconnection")) {
        fprintf(stderr, "RequestDisconnection\n");
        g_dbus_method_invocation_return_value(inv, NULL);
    } else if (!strcmp(method_name, "Release")) {
        fprintf(stderr, "Release\n");
        g_dbus_method_invocation_return_value(inv, NULL);
    } else g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "unknown");
}

static const GDBusInterfaceVTable vtable = { on_method_call, NULL, NULL, {0} };


static const gchar agent_xml[] =
"<node>"
" <interface name='org.bluez.Agent1'>"
"  <method name='Release'/>"
"  <method name='RequestPinCode'><arg type='o' name='device' direction='in'/><arg type='s' name='pincode' direction='out'/></method>"
"  <method name='DisplayPinCode'><arg type='o' name='device' direction='in'/><arg type='s' name='pincode' direction='in'/></method>"
"  <method name='RequestPasskey'><arg type='o' name='device' direction='in'/><arg type='u' name='passkey' direction='out'/></method>"
"  <method name='DisplayPasskey'><arg type='o' name='device' direction='in'/><arg type='u' name='passkey' direction='in'/><arg type='q' name='entered' direction='in'/></method>"
"  <method name='RequestConfirmation'><arg type='o' name='device' direction='in'/><arg type='u' name='passkey' direction='in'/></method>"
"  <method name='RequestAuthorization'><arg type='o' name='device' direction='in'/></method>"
"  <method name='AuthorizeService'><arg type='o' name='device' direction='in'/><arg type='s' name='uuid' direction='in'/></method>"
"  <method name='Cancel'/>"
" </interface>"
"</node>";

static void on_agent_call(GDBusConnection *conn, const gchar *sender,
                          const gchar *object_path, const gchar *interface_name,
                          const gchar *method_name, GVariant *parameters,
                          GDBusMethodInvocation *inv, gpointer user_data) {
    (void)conn; (void)sender; (void)object_path; (void)interface_name; (void)user_data;
    fprintf(stderr, "Agent1.%s called\n", method_name);
    if (!strcmp(method_name, "RequestPinCode"))
        g_dbus_method_invocation_return_value(inv, g_variant_new("(s)", "0000"));
    else if (!strcmp(method_name, "RequestPasskey"))
        g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", 0));
    else
        g_dbus_method_invocation_return_value(inv, NULL);
}
static const GDBusInterfaceVTable agent_vtable = { on_agent_call, NULL, NULL, {0} };

static gboolean register_profile(GDBusConnection *c, const char *path,
                                 const char *uuid, const char *name,
                                 guint16 channel) {
    GError *err = NULL;
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "Name", g_variant_new_string(name));
    g_variant_builder_add(&b, "{sv}", "Role", g_variant_new_string("server"));
    g_variant_builder_add(&b, "{sv}", "Channel", g_variant_new_uint16(channel));
    g_variant_builder_add(&b, "{sv}", "AutoConnect", g_variant_new_boolean(TRUE));
    GVariant *r = g_dbus_connection_call_sync(c, "org.bluez", "/org/bluez",
        "org.bluez.ProfileManager1", "RegisterProfile",
        g_variant_new("(os@a{sv})", path, uuid, g_variant_builder_end(&b)),
        NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
    if (!r) { fprintf(stderr, "RegisterProfile %s failed: %s\n", uuid, err->message); return FALSE; }
    g_variant_unref(r);
    fprintf(stderr, "RegisterProfile %s ok (%s, channel %u)\n", uuid, name, channel);
    return TRUE;
}

int main(void) {
    GError *err = NULL;
    GDBusConnection *c = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
    if (!c) { fprintf(stderr, "dbus connect: %s\n", err->message); return 1; }
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(xml, &err);
    if (!node) { fprintf(stderr, "xml: %s\n", err->message); return 1; }

    const char *p1 = "/org/allplay/profile/iap2";
    const char *p2 = "/org/allplay/profile/carplay";
    if (!g_dbus_connection_register_object(c, p1, node->interfaces[0], &vtable, NULL, NULL, &err)) {
        fprintf(stderr, "register %s: %s\n", p1, err->message); return 1;
    }
    if (!g_dbus_connection_register_object(c, p2, node->interfaces[0], &vtable, NULL, NULL, &err)) {
        fprintf(stderr, "register %s: %s\n", p2, err->message); return 1;
    }
    register_profile(c, p1, "00000000-deca-fade-deca-deafdecacaff", "Wireless iAP", 3);
    register_profile(c, p2, "ec884348-cd41-40a2-9727-575d50bf1fd3", "CarPlay", 4);

    GDBusNodeInfo *anode = g_dbus_node_info_new_for_xml(agent_xml, &err);
    if (!anode) { fprintf(stderr, "agent xml: %s\n", err->message); return 1; }
    if (!g_dbus_connection_register_object(c, "/org/allplay/agent", anode->interfaces[0], &agent_vtable, NULL, NULL, &err)) {
        fprintf(stderr, "register agent: %s\n", err->message); return 1;
    }
    GVariant *ar = g_dbus_connection_call_sync(c, "org.bluez", "/org/bluez",
        "org.bluez.AgentManager1", "RegisterAgent",
        g_variant_new("(os)", "/org/allplay/agent", "NoInputNoOutput"),
        NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
    if (!ar) fprintf(stderr, "RegisterAgent failed: %s\n", err->message);
    else { g_variant_unref(ar); fprintf(stderr, "RegisterAgent NoInputNoOutput ok\n"); }
    GVariant *dr = g_dbus_connection_call_sync(c, "org.bluez", "/org/bluez",
        "org.bluez.AgentManager1", "RequestDefaultAgent",
        g_variant_new("(o)", "/org/allplay/agent"),
        NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
    if (!dr) fprintf(stderr, "RequestDefaultAgent failed: %s\n", err->message);
    else { g_variant_unref(dr); fprintf(stderr, "RequestDefaultAgent ok\n"); }

    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    fprintf(stderr, "profile registrant running\n");
    g_main_loop_run(loop);
    return 0;
}

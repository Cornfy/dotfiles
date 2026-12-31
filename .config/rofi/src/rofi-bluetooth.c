#include <gio/gio.h>
#include <stdio.h>
#include <string.h>

#define ADAPTER "org.bluez.Adapter1"
#define DEVICE "org.bluez.Device1"
#define MANAGER "org.bluez.AgentManager1"
#define AGENT "/local/rofi/bluetooth"
#define EQ(a,b) (g_strcmp0((a),(b)) == 0)

static GDBusConnection *bus;
static gchar *theme, *pin_theme, *owner;
static GError *failure;

static GVariant *
call(const char *path, const char *iface, const char *method, GVariant *args)
{
    return g_dbus_connection_call_sync(bus, owner, path, iface, method, args,
        NULL, G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &failure);
}

static void
set_flag(const char *path, const char *iface, const char *key, gboolean value)
{
    g_autoptr(GVariant) result = call(path, "org.freedesktop.DBus.Properties",
        "Set", g_variant_new("(ssv)", iface, key, g_variant_new_boolean(value)));
}

typedef enum { LIST, ACTION, NOTICE, INPUT, STATUS } Mode;

static GSubprocess *
dialog(Mode mode, const char *title, const char *message)
{
    g_autofree char *escaped = g_markup_escape_text(message, -1);
    /* Keep quoted Rasi properties in separate parser inputs. */
    g_autofree char *style = g_strdup_printf("textbox-title { content: \"%s\"; }", title);
    const char *skin = mode == INPUT ? pin_theme : theme;
    const char *args[32] = {"rofi", "-dmenu", "-i", "-disable-history",
        "-p", "Bluetooth", "-mesg", escaped, "-format", mode == INPUT ? "s" : "i"};
    int n = 10;
    g_autofree char *status = NULL;
    if (mode == STATUS) {
        status = g_strdup_printf("<b>%s</b>\n\n%s\n\n<small>Esc: Cancel</small>",
                                 title, escaped);
        n = 1;
        args[n++] = "-e";
        args[n++] = status;
        args[n++] = "-markup";
    }
    if (skin) {
        args[n++] = "-no-config";
        args[n++] = "-theme";
        args[n++] = skin;
    }
    if (mode != INPUT) args[n++] = "-no-custom";
    if (mode == LIST) {
        args[n++] = "-kb-custom-1";
        args[n++] = "Alt+r";
    } else if (mode == INPUT) {
        args[n++] = "-password";
    } else if (mode == ACTION || mode == NOTICE) {
        args[n++] = "-no-sort";
        args[n++] = "-theme-str";
        args[n++] = style;
        args[n++] = "-theme-str";
        args[n++] = "inputbar { enabled: false; }";
        args[n++] = "-theme-str";
        args[n++] = mode == NOTICE ?
            "textbox-hint { content: \"Enter: Select    Esc: Dismiss\"; }" :
            "textbox-hint { content: \"Enter: Select    Esc: Back\"; }";
        if (mode == NOTICE) {
            args[n++] = "-theme-str";
            args[n++] = "window { width: 580px; }\n"
                        "mainbox { padding: 24px; spacing: 12px; }\n"
                        "textbox { text-color: #E6E6E6; padding: 0px 0px 6px; }";
        }
    }
    args[n] = NULL;
    g_autoptr(GError) err = NULL;
    GSubprocess *p = g_subprocess_newv(args, G_SUBPROCESS_FLAGS_STDIN_PIPE |
        G_SUBPROCESS_FLAGS_STDOUT_PIPE, &err);
    if (!p) g_printerr("%s\n", err->message);
    return p;
}

static int
menu(Mode mode, const char *title, const char *message, const char *rows)
{
    g_autoptr(GSubprocess) p = dialog(mode, title, message);
    g_autofree char *out = NULL;
    if (!p || !g_subprocess_communicate_utf8(p, rows, NULL, &out, NULL, NULL)
        || !g_subprocess_get_if_exited(p)) return -1;
    int code = g_subprocess_get_exit_status(p);
    if (mode == LIST && code == 10) return -2;
    return code == 0 && out && g_ascii_isdigit(*out) ? atoi(out) : -1;
}

static void
report(void)
{
    g_autofree char *remote = g_dbus_error_get_remote_error(failure);
    g_dbus_error_strip_remote_error(failure);
    g_printerr("Bluetooth: %s\n", failure->message);
    const char *message = failure->message;
    if (!bus || g_error_matches(failure, G_IO_ERROR, G_IO_ERROR_CLOSED))
        message = "Cannot reach the system bus. Check D-Bus and try again.";
    else if (EQ(remote, "org.bluez.Error.NotReady"))
        message = "The adapter is not ready. Turn on Bluetooth and try again.";
    else if (EQ(remote, "org.bluez.Error.InProgress"))
        message = "Another Bluetooth operation is in progress. Try again shortly.";
    else if (EQ(remote, "org.bluez.Error.AuthenticationFailed"))
        message = "Pairing failed. Check the code on both devices and try again.";
    else if (EQ(remote, "org.bluez.Error.AuthenticationTimeout"))
        message = "Pairing timed out. Put the device in pairing mode and try again.";
    else if (EQ(remote, "org.bluez.Error.NotAuthorized"))
        message = "You do not have permission to perform this action.";
    menu(NOTICE, "Bluetooth Error", message, "Dismiss\n");
    g_clear_error(&failure);
}

/* One foreground operation owns the pairing agent and its current dialog. */
static GMainLoop *loop;
static GSubprocess *window;
static GDBusMethodInvocation *request;
static const char *target, *operation, *label;
static guint timer, dialogs;
static gboolean scanning;
static GDBusConnection *session;
static gboolean canceled;
static GCancellable *pending;

static void
dismiss(void)
{
    if (window) {
        g_subprocess_force_exit(window);
        g_subprocess_wait(window, NULL, NULL);
        g_clear_object(&window);
    }
    if (request) {
        g_dbus_method_invocation_return_dbus_error(request,
            "org.bluez.Error.Canceled", "Dialog closed");
        request = NULL;
    }
}

static void
cancel_operation(void)
{
    if (canceled) return;
    canceled = TRUE;
    /* Finish the local call before sending the matching BlueZ cleanup. */
    if (scanning) g_main_loop_quit(loop);
    else g_cancellable_cancel(pending);
}

static void show_dialog(Mode mode, const char *message);

static void
answered(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autofree char *out = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source),
        result, &out, NULL, NULL);
    dialogs--;
    /* A replaced status dialog can finish after the next one opens. */
    if (source != (GObject *)window) return;
    ok = ok && g_subprocess_get_successful(window);
    g_clear_object(&window);
    if (!request) {
        cancel_operation();
        return;
    }
    const char *method = g_dbus_method_invocation_get_method_name(request);
    GVariant *reply = NULL;
    if (ok && out) {
        out[strcspn(out, "\r\n")] = 0;
        if (EQ(method, "RequestPinCode")) {
            if (*out && strlen(out) <= 16) reply = g_variant_new("(s)", out);
        } else if (EQ(method, "RequestPasskey")) {
            if (*out && strlen(out) <= 6 && !out[strspn(out, "0123456789")])
                reply = g_variant_new("(u)", (guint)atoi(out));
        } else if (EQ(out, "1")) {
            reply = g_variant_new("()");
        }
    }
    if (reply) g_dbus_method_invocation_return_value(request, reply);
    else g_dbus_method_invocation_return_dbus_error(request,
        "org.bluez.Error.Rejected", "Canceled or invalid input");
    request = NULL;
    if (reply) show_dialog(STATUS, label);
    else cancel_operation();
    (void)data;
}

static void
show_dialog(Mode mode, const char *message)
{
    window = dialog(mode, operation, message);
    if (!window) {
        dismiss();
        cancel_operation();
        return;
    }
    dialogs++;
    g_subprocess_communicate_utf8_async(window, mode == ACTION ?
        "Reject\nAccept\n" : "", NULL, answered, NULL);
}

#define METHOD(name,args) "<method name='" #name "'>" args "</method>"
#define IN(t) "<arg type='" #t "' direction='in'/>"
#define OUT(t) "<arg type='" #t "' direction='out'/>"
static const char xml[] =
    "<node><interface name='org.bluez.Agent1'>"
    METHOD(Release,"") METHOD(Cancel,"")
    METHOD(RequestPinCode,IN(o) OUT(s)) METHOD(RequestPasskey,IN(o) OUT(u))
    METHOD(DisplayPinCode,IN(o) IN(s)) METHOD(DisplayPasskey,IN(o) IN(u) IN(q))
    METHOD(RequestConfirmation,IN(o) IN(u)) METHOD(RequestAuthorization,IN(o))
    METHOD(AuthorizeService,IN(o) IN(s))
    "</interface></node>";

static void
agent_call(GDBusConnection *connection, const char *sender, const char *path,
           const char *iface, const char *method, GVariant *args,
           GDBusMethodInvocation *inv, gpointer data)
{
    (void)connection; (void)path; (void)iface; (void)data;
    const char *device = NULL;
    if (g_variant_n_children(args)) g_variant_get_child(args, 0, "&o", &device);
    if (!EQ(sender, owner) || (device && (!EQ(device, target) || canceled))) {
        g_dbus_method_invocation_return_dbus_error(inv, "org.bluez.Error.Rejected",
                                                   "Unexpected request");
        return;
    }
    dismiss();
    if (!device) {
        g_dbus_method_invocation_return_value(inv, NULL);
        /* Cancel can simply mean that a displayed PIN is no longer needed. */
        if (!canceled) show_dialog(STATUS, label);
        return;
    }
    g_autofree char *msg = NULL;
    Mode mode = ACTION;
    if (EQ(method, "RequestConfirmation") || EQ(method, "DisplayPasskey")) {
        guint key;
        g_variant_get_child(args, 1, "u", &key);
        if (EQ(method, "DisplayPasskey")) mode = STATUS;
        msg = g_strdup_printf("%s\n%s %06u", label,
            mode == STATUS ? "Type on the device and press Enter:" : "Confirm matching code:", key);
    } else if (EQ(method, "DisplayPinCode") || EQ(method, "AuthorizeService")) {
        const char *s;
        g_variant_get_child(args, 1, "&s", &s);
        if (EQ(method, "DisplayPinCode")) mode = STATUS;
        msg = g_strdup_printf("%s\n%s %s", label,
            mode == STATUS ? "Enter PIN on device:" : "Allow service?", s);
    } else if (EQ(method, "RequestAuthorization")) {
        msg = g_strdup_printf("%s\nAllow pairing?", label);
    } else {
        mode = INPUT;
        msg = g_strdup_printf("%s\n%s", label, EQ(method,"RequestPinCode") ?
            "Enter PIN (1–16 bytes)" : "Enter numeric passkey (1–6 digits)");
    }
    if (mode == STATUS) g_dbus_method_invocation_return_value(inv, NULL);
    else request = inv;
    show_dialog(mode, msg);
}

static gboolean
scan_finished(gpointer data)
{
    (void)data;
    timer = 0;
    g_main_loop_quit(loop);
    return G_SOURCE_REMOVE;
}

static void
finished(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)data;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &failure);
    if (canceled) {
        g_clear_error(&failure);
    } else if (reply && EQ(operation, "Scan")) {
        scanning = TRUE;
        timer = g_timeout_add_seconds(10, scan_finished, NULL);
        return;
    }
    g_main_loop_quit(loop);
}

/* BlueZ tracks discovery and agents by sender. A private connection also
 * releases them if a cleanup call fails or its reply times out. */
static void
cleanup_call(const char *path, const char *iface, const char *method, GVariant *args)
{
    g_autoptr(GError) err = NULL;
    g_autoptr(GVariant) result = g_dbus_connection_call_sync(session, owner,
        path, iface, method, args, NULL, 0, 5000, NULL, &err);
    if (!err) return;
    g_autofree char *remote = g_dbus_error_get_remote_error(err);
    if ((EQ(method, "Disconnect") && EQ(remote, "org.bluez.Error.NotConnected")) ||
        (EQ(method, "CancelPairing") && EQ(remote, "org.bluez.Error.DoesNotExist")))
        return;
    g_dbus_error_strip_remote_error(err);
    g_prefix_error(&err, "%s: ", method);
    if (!failure) failure = g_steal_pointer(&err);
    else g_printerr("Bluetooth: %s\n", err->message);
}

static void
run_operation(const char *path, const char *method, const char *message)
{
    gboolean scan = EQ(method, "Scan");
    gboolean pair = EQ(method, "Pair");
    guint id = 0;
    g_autoptr(GDBusNodeInfo) info = NULL;
    g_autofree char *address = g_dbus_address_get_for_bus_sync(
        G_BUS_TYPE_SYSTEM, NULL, &failure);
    if (!address) return;
    session = g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &failure);
    if (!session) return;
    if (pair) {
        static const GDBusInterfaceVTable handlers = {.method_call = agent_call};
        info = g_dbus_node_info_new_for_xml(xml, &failure);
        if (!info) goto close_session;
        id = g_dbus_connection_register_object(session, AGENT, info->interfaces[0],
            &handlers, NULL, NULL, &failure);
        if (!id) goto close_session;
        g_autoptr(GVariant) registered = g_dbus_connection_call_sync(session, owner,
            "/org/bluez", MANAGER, "RegisterAgent", g_variant_new("(os)", AGENT,
            "KeyboardDisplay"), NULL, 0, 5000, NULL, &failure);
        if (!registered) goto close_session;
    }
    target = path;
    operation = method;
    label = message;
    canceled = scanning = FALSE;
    loop = g_main_loop_new(NULL, FALSE);
    pending = g_cancellable_new();
    g_dbus_connection_call(session, owner, path, scan ? ADAPTER : DEVICE,
        scan ? "StartDiscovery" : method, NULL, NULL, 0,
        scan ? 10000 : pair ? 120000 : 30000, pending, finished, NULL);
    show_dialog(STATUS, message);
    g_main_loop_run(loop);

    gboolean aborting = canceled || g_error_matches(failure, G_IO_ERROR,
        G_IO_ERROR_TIMED_OUT) || g_error_matches(failure, G_DBUS_ERROR, G_DBUS_ERROR_NO_REPLY);
    canceled = TRUE;
    if (timer) {
        g_source_remove(timer);
        timer = 0;
    }
    dismiss();
    if (scan && scanning)
        cleanup_call(path, ADAPTER, "StopDiscovery", NULL);
    else if (!scan && aborting)
        cleanup_call(path, DEVICE, pair ? "CancelPairing" : "Disconnect", NULL);
    if (pair)
        cleanup_call("/org/bluez", MANAGER, "UnregisterAgent", g_variant_new("(o)", AGENT));
    /* Reap callbacks even if the next menu never starts another main loop. */
    while (dialogs) g_main_context_iteration(NULL, TRUE);
    g_clear_object(&pending);
    g_clear_pointer(&loop, g_main_loop_unref);
    target = operation = label = NULL;

close_session:
    if (id) g_dbus_connection_unregister_object(session, id);
    g_dbus_connection_close_sync(session, NULL, NULL);
    g_clear_object(&session);
}

typedef struct {
    char *path, *name, *address;
    gboolean powered, connected, paired, trusted;
    int battery;
} Item;

static void
item_free(gpointer data)
{
    Item *item = data;
    g_free(item->path);
    g_free(item->name);
    g_free(item->address);
    g_free(item);
}

static gint
compare(gconstpointer a, gconstpointer b)
{
    const Item *x = *(Item * const *)a, *y = *(Item * const *)b;
    if (x->connected != y->connected) return y->connected - x->connected;
    if (x->paired != y->paired) return y->paired - x->paired;
    return g_utf8_collate(x->name, y->name);
}

static GPtrArray *
items(GVariant *objects, const char *adapter)
{
    GPtrArray *list = g_ptr_array_new_with_free_func(item_free);
    GVariantIter iter;
    const char *path;
    GVariant *interfaces;
    g_variant_iter_init(&iter, objects);
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        g_autoptr(GVariant) props = g_variant_lookup_value(interfaces,
            adapter ? DEVICE : ADAPTER, G_VARIANT_TYPE_VARDICT);
        g_autoptr(GVariant) battery = g_variant_lookup_value(interfaces,
            "org.bluez.Battery1", G_VARIANT_TYPE_VARDICT);
        g_variant_unref(interfaces);
        if (!props) continue;
        const char *parent = NULL;
        if (adapter && (!g_variant_lookup(props, "Adapter", "&o", &parent)
                        || !EQ(adapter, parent))) continue;
        Item *i = g_new0(Item, 1);
        i->path = g_strdup(path);
        if (!g_variant_lookup(props, "Address", "s", &i->address))
            i->address = g_path_get_basename(path);
        if (!g_variant_lookup(props, "Alias", "s", &i->name))
            i->name = g_strdup(i->address);
        g_strdelimit(i->name, "\n\r\t\x1f", ' ');
        g_variant_lookup(props, "Powered", "b", &i->powered);
        g_variant_lookup(props, "Connected", "b", &i->connected);
        g_variant_lookup(props, "Paired", "b", &i->paired);
        g_variant_lookup(props, "Trusted", "b", &i->trusted);
        guchar percent;
        i->battery = battery && g_variant_lookup(battery, "Percentage", "y", &percent)
                     && percent <= 100 ? percent : -1;
        g_ptr_array_add(list, i);
    }
    g_ptr_array_sort(list, compare);
    return list;
}

static const char *
state(Item *i)
{
    return i->connected ? "Connected" : i->paired ? "Paired" : "Available";
}

static void
device_actions(Item *a, Item *d)
{
    g_autofree char *msg = g_strdup_printf("%s · %s · %s\n%s", d->name,
        state(d), d->trusted ? "Trusted" : "Untrusted", d->address);
    const char *actions[4];
    int count = 0;
    if (!d->paired) actions[count++] = "Pair";
    actions[count++] = d->connected ? "Disconnect" : "Connect";
    actions[count++] = d->trusted ? "Untrust" : "Trust";
    if (d->paired || d->trusted) actions[count++] = "Forget device";
    g_autoptr(GString) rows = g_string_new(NULL);
    for (int k = 0; k < count; k++) g_string_append_printf(rows, "%s\n", actions[k]);
    int idx = menu(ACTION, "Device Actions", msg, rows->str);
    if (idx < 0 || idx >= count) return;
    const char *action = actions[idx];
    if (EQ(action, "Forget device")) {
        g_autofree char *confirm = g_strdup_printf("%s\nRemove device and pairing data?", msg);
        if (menu(ACTION, "Forget Device", confirm, "Cancel\nForget device\n") == 1) {
            g_autoptr(GVariant) removed = call(a->path, ADAPTER, "RemoveDevice",
                                               g_variant_new("(o)", d->path));
        }
    } else if (EQ(action, "Trust") || EQ(action, "Untrust")) {
        set_flag(d->path, DEVICE, "Trusted", !d->trusted);
    } else if (EQ(action, "Disconnect")) {
        g_autoptr(GVariant) disconnected = call(d->path, DEVICE, action, NULL);
    } else {
        run_operation(d->path, action, msg);
    }
}

static GVariant *
managed_objects(void)
{
    g_autoptr(GVariant) reply = call("/", "org.freedesktop.DBus.ObjectManager",
                                     "GetManagedObjects", NULL);
    return reply ? g_variant_get_child_value(reply, 0) : NULL;
}

/* Resolve the existing owner without activating bluetoothd. */
static gboolean
find_bluez(void)
{
    for (;;) {
        g_clear_pointer(&owner, g_free);
        g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus,
            "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
            "GetNameOwner", g_variant_new("(s)", "org.bluez"), NULL, 0, 5000, NULL, &failure);
        if (reply) {
            g_variant_get(reply, "(s)", &owner);
            return TRUE;
        }
        if (!g_error_matches(failure, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER))
            return FALSE;
        g_clear_error(&failure);
        if (menu(NOTICE, "Bluetooth Unavailable",
                 "Start bluetoothd, then retry.",
                 "Retry\nClose\n") != 0)
            return FALSE;
    }
}

static gboolean
main_menu(char **selected)
{
    if (!find_bluez()) return FALSE;
    g_autoptr(GVariant) objects = managed_objects();
    if (!objects) return FALSE;
    g_autoptr(GPtrArray) adapters = items(objects, NULL);
    if (!adapters->len) {
        return menu(NOTICE, "No Bluetooth Adapter", "Check that your adapter is connected, then refresh.",
                    "Refresh\nClose\n") == 0;
    }
    Item *a = adapters->pdata[0];
    for (guint k = 0; k < adapters->len; k++) {
        Item *candidate = adapters->pdata[k];
        if (EQ(candidate->path, *selected)) a = candidate;
    }
    g_autoptr(GPtrArray) devices = items(objects, a->path);
    g_autoptr(GString) rows = g_string_new(a->powered ?
        "Turn off Bluetooth\nScan for devices\n" : "Turn on Bluetooth\n");
    int offset = a->powered ? 2 : 1;
    if (adapters->len > 1) {
        g_string_append(rows, "Switch adapter\n");
        offset++;
    }
    guint connected = 0;
    for (guint k = 0; a->powered && k < devices->len; k++) {
        Item *d = devices->pdata[k];
        connected += d->connected;
        g_string_append_printf(rows, "%s  %s    ·  %s", d->connected ? "●" : "○",
                               d->name, state(d));
        if (d->battery >= 0) g_string_append_printf(rows, "    %d%%", d->battery);
        g_string_append_c(rows, '\n');
    }
    g_autofree char *id = g_path_get_basename(a->path);
    g_autofree char *msg = g_strdup_printf("%s · %s · Powered %s · %u connected",
        id, a->name, a->powered ? "on" : "off", connected);
    int idx = menu(LIST, "Bluetooth Devices", msg, rows->str);
    if (idx == -1) return FALSE;
    if (idx == 0) set_flag(a->path, ADAPTER, "Powered", !a->powered);
    else if (idx == 1 && a->powered)
        run_operation(a->path, "Scan", "Searching for nearby devices… (10 seconds)");
    else if (idx == offset - 1 && adapters->len > 1) {
        g_string_truncate(rows, 0);
        for (guint k = 0; k < adapters->len; k++) {
            Item *item = adapters->pdata[k];
            g_string_append_printf(rows, "%s · %s\n", item->name, item->address);
        }
        int choice = menu(ACTION, "Switch Adapter", msg, rows->str);
        if (choice >= 0 && (guint)choice < adapters->len) {
            g_free(*selected);
            *selected = g_strdup(((Item *)adapters->pdata[choice])->path);
        }
    } else if (idx >= offset && a->powered && (guint)(idx-offset) < devices->len)
        device_actions(a, devices->pdata[idx-offset]);
    if (failure) report();
    return TRUE;
}

int
main(int argc, char **argv)
{
    GOptionEntry options[] = {
        {"theme", 't', 0, G_OPTION_ARG_FILENAME, &theme, "Menu theme", "FILE"},
        {"pin-theme", 'p', 0, G_OPTION_ARG_FILENAME, &pin_theme, "PIN theme", "FILE"},
        {NULL}
    };
    g_autoptr(GOptionContext) context = g_option_context_new(NULL);
    g_option_context_add_main_entries(context, options, NULL);
    if (!g_option_context_parse(context, &argc, &argv, &failure)) {
        g_printerr("%s\n", failure->message);
        return 2;
    }
    bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &failure);
    g_autofree char *selected = NULL;
    if (bus) while (main_menu(&selected)) {}
    int status = failure ? 1 : 0;
    if (failure) report();
    g_clear_object(&bus);
    g_free(owner);
    g_free(theme);
    g_free(pin_theme);
    return status;
}

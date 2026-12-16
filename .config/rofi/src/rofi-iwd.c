
#include <gio/gio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <locale.h>

#define PROGRAM_NAME    "rofi-iwd"
#define PROGRAM_VERSION "1.0.0-rc1"

#define IWD_SERVICE "net.connman.iwd"
#define IWD_DEVICE  "net.connman.iwd.Device"
#define IWD_STATION "net.connman.iwd.Station"
#define IWD_NETWORK "net.connman.iwd.Network"
#define IWD_KNOWN_NETWORK "net.connman.iwd.KnownNetwork"

#define DBUS_PROPERTIES "org.freedesktop.DBus.Properties"

#define DBUS_OBJECT_MANAGER \
    "org.freedesktop.DBus.ObjectManager"

#define DBUS_TIMEOUT_MS 5000
#define SCAN_TIMEOUT_MS 30000
#define CONNECT_TIMEOUT_MS 90000
#define SCAN_INTERVAL_US 200000

#define MENU_CANCEL  -1
#define MENU_REFRESH -2
#define MENU_ERROR   -3

typedef enum {
    SCAN_SUCCESS,
    SCAN_CANCELLED,
    SCAN_FAILED
} ScanResult;

typedef struct {
    gchar *path;
    gchar *name;
    gchar *mode;
    gchar *state;

    gboolean powered;
    gboolean has_powered;
    gboolean has_station;
} WifiDevice;

typedef struct {
    gchar *path;
    gchar *name;
    gchar *type;
    gchar *known_path;

    gint16 signal;
    gboolean connected;
    gboolean known;
} WifiNetwork;

static void
wifi_device_free(gpointer data)
{
    WifiDevice *device = data;

    g_free(device->path);
    g_free(device->name);
    g_free(device->mode);
    g_free(device->state);
    g_free(device);
}

static void
wifi_network_free(gpointer data)
{
    WifiNetwork *network = data;

    g_free(network->path);
    g_free(network->name);
    g_free(network->type);
    g_free(network->known_path);
    g_free(network);
}

/* Prevent control characters from affecting terminal or menu output. */
static gchar *
display_string(const gchar *value)
{
    GString *result = g_string_new(NULL);

    for (const gchar *p = value; *p; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);

        if (g_unichar_iscntrl(c))
            g_string_append_c(result, ' ');
        else
            g_string_append_unichar(result, c);
    }

    return g_string_free(result, FALSE);
}

/*
 * Retrieve all objects managed by iwd.
 *
 * The returned variant must be released by the caller.
 */
static GVariant *
get_managed_objects(GDBusConnection *bus, GError **error)
{
    return g_dbus_connection_call_sync(
        bus,
        IWD_SERVICE,
        "/",
        DBUS_OBJECT_MANAGER,
        "GetManagedObjects",
        NULL,
        G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START,
        DBUS_TIMEOUT_MS,
        NULL,
        error
    );
}


/* Discover devices without coupling the backend to the UI. */
static GPtrArray *
get_devices(GVariant *objects, const gchar *filter)
{
    GPtrArray *devices =
        g_ptr_array_new_with_free_func(wifi_device_free);

    GVariantIter iter;
    GVariant *interfaces;
    const gchar *path;

    g_variant_iter_init(&iter, objects);

    while (g_variant_iter_next(
        &iter, "{&o@a{sa{sv}}}", &path, &interfaces
    )) {
        GVariant *props = g_variant_lookup_value(
            interfaces, IWD_DEVICE,
            G_VARIANT_TYPE("a{sv}")
        );

        if (props != NULL) {
            const gchar *name = NULL;

            g_variant_lookup(props, "Name", "&s", &name);

            if (name != NULL &&
                (filter == NULL ||
                 g_strcmp0(name, filter) == 0)) {

                WifiDevice *device = g_new0(WifiDevice, 1);

                device->path = g_strdup(path);
                device->name = g_strdup(name);

                if (!g_variant_lookup(
                    props, "Mode", "s", &device->mode
                ))
                    device->mode = g_strdup("unknown");

                device->has_powered = g_variant_lookup(
                    props, "Powered", "b", &device->powered
                );

                GVariant *station = g_variant_lookup_value(
                    interfaces, IWD_STATION,
                    G_VARIANT_TYPE("a{sv}")
                );

                device->has_station = station != NULL;

                if (station != NULL) {
                    g_variant_lookup(
                        station, "State", "s", &device->state
                    );
                    g_variant_unref(station);
                }

                if (device->state == NULL)
                    device->state = g_strdup("unavailable");

                g_ptr_array_add(devices, device);
            }

            g_variant_unref(props);
        }

        g_variant_unref(interfaces);
    }

    return devices;
}

static void
print_devices(GPtrArray *devices)
{
    for (guint i = 0; i < devices->len; i++) {
        WifiDevice *device = g_ptr_array_index(devices, i);

        g_print("Device %u\n", i + 1);
        g_print("  Name:    %s\n", device->name);
        g_print("  Mode:    %s\n", device->mode);
        g_print("  Powered: %s\n",
                !device->has_powered ? "unknown" :
                device->powered ? "yes" : "no");
        g_print("  State:   %s\n", device->state);
        g_print("  Path:    %s\n\n", device->path);
    }

    g_print("Total devices: %u\n", devices->len);
}

/* Read the current scanning state from iwd. */
static gboolean
get_scanning(GDBusConnection *bus,
             const gchar *path,
             gboolean *scanning,
             GError **error)
{
    GVariant *reply = g_dbus_connection_call_sync(
        bus, IWD_SERVICE, path,
        DBUS_PROPERTIES, "Get",
        g_variant_new("(ss)", IWD_STATION, "Scanning"),
        G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START,
        DBUS_TIMEOUT_MS, NULL, error
    );

    if (reply == NULL)
        return FALSE;

    GVariant *value;
    g_variant_get(reply, "(v)", &value);

    if (!g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
        g_set_error_literal(
            error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
            "Invalid Scanning property"
        );

        g_variant_unref(value);
        g_variant_unref(reply);
        return FALSE;
    }

    *scanning = g_variant_get_boolean(value);

    g_variant_unref(value);
    g_variant_unref(reply);

    return TRUE;
}

/* Request a scan and wait for iwd to finish it. */
static gboolean
scan_networks(GDBusConnection *bus,
              const WifiDevice *device,
              GError **error)
{
    gboolean scanning;

    if (!get_scanning(bus, device->path, &scanning, error))
        return FALSE;

    if (!scanning) {
        GVariant *reply = g_dbus_connection_call_sync(
            bus, IWD_SERVICE, device->path,
            IWD_STATION, "Scan",
            NULL, G_VARIANT_TYPE_UNIT,
            G_DBUS_CALL_FLAGS_NO_AUTO_START,
            DBUS_TIMEOUT_MS, NULL, error
        );

        if (reply == NULL)
            return FALSE;

        g_variant_unref(reply);
    }

    gint64 deadline = g_get_monotonic_time() +
                      (gint64)SCAN_TIMEOUT_MS * 1000;

    do {
        g_usleep(SCAN_INTERVAL_US);

        if (!get_scanning(
            bus, device->path, &scanning, error
        ))
            return FALSE;

        if (!scanning)
            return TRUE;

    } while (g_get_monotonic_time() < deadline);

    g_set_error_literal(
        error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
        "Wireless scan timed out"
    );

    return FALSE;
}

/* Retrieve ordered networks and resolve their properties. */
static GPtrArray *
get_networks(GDBusConnection *bus,
             const WifiDevice *device,
             GError **error)
{
    GVariant *reply = g_dbus_connection_call_sync(
        bus, IWD_SERVICE, device->path,
        IWD_STATION, "GetOrderedNetworks",
        NULL, G_VARIANT_TYPE("(a(on))"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START,
        DBUS_TIMEOUT_MS, NULL, error
    );

    if (reply == NULL)
        return NULL;

    /* Refresh the object snapshot after obtaining the network list. */
    GVariant *managed = get_managed_objects(bus, error);

    if (managed == NULL) {
        g_variant_unref(reply);
        return NULL;
    }

    GVariant *objects = g_variant_get_child_value(managed, 0);
    GVariant *ordered = g_variant_get_child_value(reply, 0);

    GPtrArray *networks =
        g_ptr_array_new_with_free_func(wifi_network_free);

    GVariantIter iter;
    const gchar *path;
    gint16 signal;

    g_variant_iter_init(&iter, ordered);

    while (g_variant_iter_next(&iter, "(&on)", &path, &signal)) {
        GVariant *interfaces = g_variant_lookup_value(
            objects, path, G_VARIANT_TYPE("a{sa{sv}}")
        );

        /* A network may disappear between the two D-Bus calls. */
        if (interfaces == NULL)
            continue;

        GVariant *props = g_variant_lookup_value(
            interfaces, IWD_NETWORK,
            G_VARIANT_TYPE("a{sv}")
        );

        if (props != NULL) {
            WifiNetwork *network = g_new0(WifiNetwork, 1);

            network->path = g_strdup(path);
            network->signal = signal;

            g_variant_lookup(props, "Name", "s", &network->name);
            g_variant_lookup(props, "Type", "s", &network->type);

            g_variant_lookup(
                props, "Connected", "b", &network->connected
            );

            network->known = g_variant_lookup(
                props, "KnownNetwork", "o", &network->known_path
            );

            if (g_strcmp0(network->known_path, "/") == 0) {
                network->known = FALSE;
                g_clear_pointer(&network->known_path, g_free);
            }

            if (network->type == NULL)
                network->type = g_strdup("unknown");

            if (network->name != NULL)
                g_ptr_array_add(networks, network);
            else
                wifi_network_free(network);

            g_variant_unref(props);
        }

        g_variant_unref(interfaces);
    }

    g_variant_unref(ordered);
    g_variant_unref(objects);
    g_variant_unref(managed);
    g_variant_unref(reply);

    return networks;
}

static void
print_networks(const WifiDevice *device, GPtrArray *networks)
{
    g_print("Device: %s | State: %s\n\n",
            device->name, device->state);

    g_print("%-10s %-10s %-10s %s\n",
            "SIGNAL", "SECURITY", "STATUS", "SSID");

    for (guint i = 0; i < networks->len; i++) {
        WifiNetwork *network = g_ptr_array_index(networks, i);

        const gchar *status =
            network->connected ? "Connected" :
            network->known ? "Saved" : "-";

        gchar *name = display_string(network->name);
        gchar *signal = g_strdup_printf(
            "%.0f dBm", network->signal / 100.0
        );

        g_print("%-10s %-10s %-10s %s\n",
                signal, network->type, status, name);

        g_free(signal);
        g_free(name);
    }

    g_print("\nTotal networks: %u\n", networks->len);
}


/* Expand a leading ~/ without invoking a shell. */
static gchar *
expand_theme_path(const gchar *path)
{
    if (path == NULL)
        return NULL;

    if (g_str_has_prefix(path, "~/"))
        return g_build_filename(
            g_get_home_dir(), path + 2, NULL
        );

    return g_strdup(path);
}

typedef enum {
    MENU_MODE_SEARCH,
    MENU_MODE_FIXED
} MenuMode;

/*
 * Encode menu rows for Rofi.
 *
 * Fixed menus use the permanent row property so that
 * typing cannot hide available actions.
 */
static GBytes *
build_menu_input(const gchar *input, MenuMode mode)
{
    if (mode == MENU_MODE_SEARCH)
        return g_bytes_new(input, strlen(input));

    GString *buffer = g_string_new(NULL);

    const gchar *start = input;

    while (*start != '\0') {
        const gchar *end = strchr(start, '\n');

        gsize length = end != NULL
            ? (gsize)(end - start)
            : strlen(start);

        g_string_append_len(buffer, start, length);

        g_string_append_c(buffer, '\0');
        g_string_append(buffer, "permanent");
        g_string_append_c(buffer, '\x1f');
        g_string_append(buffer, "true");
        g_string_append_c(buffer, '\n');

        if (end == NULL)
            break;

        start = end + 1;
    }

    gsize length = buffer->len;
    gchar *data = g_string_free(buffer, FALSE);

    return g_bytes_new_take(data, length);
}

/* Execute a Rofi menu and return the original row index. */
static gint
rofi_menu(const gchar *input,
          const gchar *prompt,
          const gchar *message,
          const gchar *theme,
          guint rows,
          gboolean allow_refresh,
          MenuMode mode,
          const gchar * const *theme_overrides,
          GError **error)
{
    GPtrArray *args = g_ptr_array_new();

    g_ptr_array_add(args, "rofi");
    g_ptr_array_add(args, "-dmenu");
    g_ptr_array_add(args, "-i");
    g_ptr_array_add(args, "-no-custom");
    g_ptr_array_add(args, "-disable-history");
    g_ptr_array_add(args, "-format");
    g_ptr_array_add(args, "i");
    g_ptr_array_add(args, "-p");
    g_ptr_array_add(args, (gpointer)prompt);

    if (message != NULL) {
        g_ptr_array_add(args, "-mesg");
        g_ptr_array_add(args, (gpointer)message);
    }

    if (allow_refresh) {
        g_ptr_array_add(args, "-kb-custom-1");
        g_ptr_array_add(args, "Alt+r");
    }

    if (theme != NULL) {
        g_ptr_array_add(args, "-no-config");
        g_ptr_array_add(args, "-theme");
        g_ptr_array_add(args, (gpointer)theme);
    }

    if (mode == MENU_MODE_FIXED) {
        g_ptr_array_add(args, "-no-sort");
        g_ptr_array_add(args, "-selected-row");
        g_ptr_array_add(args, "0");

        g_ptr_array_add(args, "-theme-str");
        g_ptr_array_add(args,
            "inputbar { enabled: false; }");

        g_ptr_array_add(args, "-theme-str");
        g_ptr_array_add(args,
            "entry { enabled: false; }");

        g_ptr_array_add(args, "-theme-str");
        g_ptr_array_add(args,
            "element-text { highlight: none; }");
    }

    if (theme_overrides != NULL) {
        for (guint i = 0;
             theme_overrides[i] != NULL;
             i++) {
            g_ptr_array_add(args, "-theme-str");
            g_ptr_array_add(
                args, (gpointer)theme_overrides[i]
            );
        }
    }

    g_ptr_array_add(args, NULL);

    GSubprocess *process = g_subprocess_newv(
        (const gchar * const *)args->pdata,
        G_SUBPROCESS_FLAGS_STDIN_PIPE |
        G_SUBPROCESS_FLAGS_STDOUT_PIPE,
        error
    );

    g_ptr_array_unref(args);

    if (process == NULL)
        return MENU_ERROR;

    gchar *output = NULL;
    gint result = MENU_ERROR;

    GBytes *input_bytes = build_menu_input(input, mode);
    GBytes *output_bytes = NULL;

    if (!g_subprocess_communicate(
        process,
        input_bytes,
        NULL,
        &output_bytes,
        NULL,
        error
    )) {
        g_subprocess_force_exit(process);
        g_subprocess_wait(process, NULL, NULL);
        goto cleanup;
    }

    if (output_bytes != NULL) {
        gsize length = 0;

        const gchar *data = g_bytes_get_data(
            output_bytes, &length
        );

        if (length == 0) {
            output = g_strdup("");
        } else {
            if (memchr(data, '\0', length) != NULL) {
                g_set_error_literal(
                    error,
                    G_IO_ERROR,
                    G_IO_ERROR_INVALID_DATA,
                    "Invalid binary output from Rofi"
                );
                goto cleanup;
            }

            output = g_strndup(data, length);
        }
    }

    if (!g_subprocess_get_if_exited(process)) {
        g_set_error_literal(
            error, G_IO_ERROR, G_IO_ERROR_FAILED,
            "Rofi terminated unexpectedly"
        );
        goto cleanup;
    }

    gint exit_code = g_subprocess_get_exit_status(process);

    if (exit_code == 1) {
        result = MENU_CANCEL;
        goto cleanup;
    }

    if (exit_code == 10 && allow_refresh) {
        result = MENU_REFRESH;
        goto cleanup;
    }

    if (exit_code != 0) {
        g_set_error(
            error, G_IO_ERROR, G_IO_ERROR_FAILED,
            "Rofi exited with status %d", exit_code
        );
        goto cleanup;
    }

    if (output != NULL) {
        g_strstrip(output);

        gchar *end = NULL;
        gint64 index = g_ascii_strtoll(output, &end, 10);

        if (end != output &&
            *end == '\0' &&
            index >= 0 &&
            index < rows &&
            index <= G_MAXINT) {
            result = (gint)index;
            goto cleanup;
        }
    }

    g_set_error_literal(
        error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
        "Invalid selection returned by Rofi"
    );

cleanup:
    g_clear_pointer(&input_bytes, g_bytes_unref);
    g_clear_pointer(&output_bytes, g_bytes_unref);
    g_free(output);
    g_object_unref(process);

    return result;
}

/* Display informational text in a separate Rofi dialog. */
static gboolean
rofi_message(const gchar *message,
             const gchar *theme,
             GError **error)
{
    gchar *escaped = g_markup_escape_text(message, -1);

    const gchar *args[10];
    guint n = 0;

    args[n++] = "rofi";
    args[n++] = "-e";
    args[n++] = escaped;

    if (theme != NULL) {
        args[n++] = "-no-config";
        args[n++] = "-theme";
        args[n++] = theme;
    }

    args[n++] = "-theme-str";
    args[n++] = "error-message { padding: 24px; }";

    args[n] = NULL;

    GSubprocess *process = g_subprocess_newv(
        args, G_SUBPROCESS_FLAGS_NONE, error
    );

    g_free(escaped);

    if (process == NULL)
        return FALSE;

    gboolean ok = g_subprocess_wait(
        process, NULL, error
    );

    g_object_unref(process);

    return ok;
}

static gboolean
device_is_usable(const WifiDevice *device)
{
    return device->has_station &&
           (!device->has_powered || device->powered);
}

/* Select a device without assuming its name or object path. */
static gint
select_device(GPtrArray *devices,
              const gchar *theme,
              GError **error)
{
    if (devices->len == 1)
        return 0;

    GString *input = g_string_new(NULL);

    for (guint i = 0; i < devices->len; i++) {
        WifiDevice *device = g_ptr_array_index(devices, i);

        gchar *name = display_string(device->name);
        gchar *mode = display_string(device->mode);
        gchar *state = display_string(device->state);

        g_string_append_printf(
            input, "%s  [%s]  %s\n",
            name, mode, state
        );

        g_free(name);
        g_free(mode);
        g_free(state);
    }

    gint selected = rofi_menu(
        input->str,
        "Device",
        "Select a wireless device",
        theme,
        devices->len,
        FALSE,
        MENU_MODE_SEARCH,
        NULL,
        error
    );

    g_string_free(input, TRUE);

    return selected;
}

static const gchar *
signal_bars(gint16 signal)
{
    if (signal >= -5000)
        return "▂▄▆█";
    if (signal >= -6500)
        return "▂▄▆·";
    if (signal >= -7500)
        return "▂▄··";

    return "▂···";
}

static const gchar *
network_security(const WifiNetwork *network)
{
    if (g_strcmp0(network->type, "open") == 0)
        return "Open";

    if (g_strcmp0(network->type, "psk") == 0)
        return "PSK";

    if (g_strcmp0(network->type, "8021x") == 0)
        return "802.1X";

    return "Unknown";
}

static const gchar *
network_status(const WifiNetwork *network)
{
    if (network->connected)
        return "Connected";

    if (network->known)
        return "Saved";

    return network_security(network);
}


/* State owned by one graphical scan operation. */
typedef struct {
    GMainLoop *loop;
    GDBusConnection *bus;
    GSubprocess *dialog;
    GCancellable *cancellable;

    const gchar *path;

    guint poll_id;
    guint timeout_id;

    gboolean requested;
    gboolean pending;
    gboolean dialog_done;
    gboolean finished;

    ScanResult result;
    GError *error;
} ScanContext;

static void scan_query_async(ScanContext *ctx);

static void
scan_maybe_quit(ScanContext *ctx)
{
    if (ctx->finished &&
        !ctx->pending &&
        ctx->dialog_done)
        g_main_loop_quit(ctx->loop);
}

/* Finish once, then drain outstanding callbacks. */
static void
scan_finish(ScanContext *ctx,
            ScanResult result,
            GError *error)
{
    if (ctx->finished) {
        g_clear_error(&error);
        return;
    }

    ctx->finished = TRUE;
    ctx->result = result;
    ctx->error = error;

    if (ctx->poll_id != 0) {
        g_source_remove(ctx->poll_id);
        ctx->poll_id = 0;
    }

    if (ctx->timeout_id != 0) {
        g_source_remove(ctx->timeout_id);
        ctx->timeout_id = 0;
    }

    g_cancellable_cancel(ctx->cancellable);

    /* Terminate only the dialog owned by this operation. */
    if (!ctx->dialog_done)
        g_subprocess_force_exit(ctx->dialog);

    scan_maybe_quit(ctx);
}

static gboolean
scan_timeout_cb(gpointer data)
{
    ScanContext *ctx = data;

    ctx->timeout_id = 0;

    scan_finish(
        ctx,
        SCAN_FAILED,
        g_error_new_literal(
            G_IO_ERROR,
            G_IO_ERROR_TIMED_OUT,
            "Wireless scan timed out"
        )
    );

    return G_SOURCE_REMOVE;
}

static gboolean
scan_poll_cb(gpointer data)
{
    ScanContext *ctx = data;

    ctx->poll_id = 0;

    if (!ctx->finished)
        scan_query_async(ctx);

    return G_SOURCE_REMOVE;
}

static void
scan_schedule_poll(ScanContext *ctx)
{
    ctx->poll_id = g_timeout_add(
        SCAN_INTERVAL_US / 1000,
        scan_poll_cb,
        ctx
    );
}

/* Handle user dismissal of the scanning dialog. */
static void
scan_dialog_cb(GObject *object,
               GAsyncResult *result,
               gpointer data)
{
    ScanContext *ctx = data;
    GError *error = NULL;

    gboolean ok = g_subprocess_wait_finish(
        G_SUBPROCESS(object), result, &error
    );

    ctx->dialog_done = TRUE;

    if (!ctx->finished) {
        if (!ok) {
            scan_finish(ctx, SCAN_FAILED, error);
            error = NULL;
        } else if (
            g_subprocess_get_if_exited(ctx->dialog) &&
            (g_subprocess_get_exit_status(ctx->dialog) == 0 ||
             g_subprocess_get_exit_status(ctx->dialog) == 1)
        ) {
            scan_finish(ctx, SCAN_CANCELLED, NULL);
        } else {
            scan_finish(
                ctx,
                SCAN_FAILED,
                g_error_new_literal(
                    G_IO_ERROR,
                    G_IO_ERROR_FAILED,
                    "Operation dialog terminated unexpectedly"
                )
            );
        }
    }

    g_clear_error(&error);
    scan_maybe_quit(ctx);
}

/* Handle the reply to Station.Scan(). */
static void
scan_request_cb(GObject *object,
                GAsyncResult *result,
                gpointer data)
{
    ScanContext *ctx = data;
    GError *error = NULL;

    GVariant *reply = g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(object), result, &error
    );

    ctx->pending = FALSE;

    if (ctx->finished) {
        g_clear_pointer(&reply, g_variant_unref);
        g_clear_error(&error);
        scan_maybe_quit(ctx);
        return;
    }

    if (reply == NULL) {
        scan_finish(ctx, SCAN_FAILED, error);
        return;
    }

    g_variant_unref(reply);

    ctx->requested = TRUE;

    scan_schedule_poll(ctx);
}

static void
scan_request_async(ScanContext *ctx)
{
    ctx->pending = TRUE;

    g_dbus_connection_call(
        ctx->bus,
        IWD_SERVICE,
        ctx->path,
        IWD_STATION,
        "Scan",
        NULL,
        G_VARIANT_TYPE_UNIT,
        G_DBUS_CALL_FLAGS_NO_AUTO_START,
        DBUS_TIMEOUT_MS,
        ctx->cancellable,
        scan_request_cb,
        ctx
    );
}

/* Handle the asynchronous Scanning property query. */
static void
scan_query_cb(GObject *object,
              GAsyncResult *result,
              gpointer data)
{
    ScanContext *ctx = data;
    GError *error = NULL;

    GVariant *reply = g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(object), result, &error
    );

    ctx->pending = FALSE;

    if (ctx->finished) {
        g_clear_pointer(&reply, g_variant_unref);
        g_clear_error(&error);
        scan_maybe_quit(ctx);
        return;
    }

    if (reply == NULL) {
        scan_finish(ctx, SCAN_FAILED, error);
        return;
    }

    GVariant *value;
    g_variant_get(reply, "(v)", &value);

    if (!g_variant_is_of_type(
        value, G_VARIANT_TYPE_BOOLEAN
    )) {
        g_variant_unref(value);
        g_variant_unref(reply);

        scan_finish(
            ctx,
            SCAN_FAILED,
            g_error_new_literal(
                G_IO_ERROR,
                G_IO_ERROR_INVALID_DATA,
                "Invalid Scanning property"
            )
        );

        return;
    }

    gboolean scanning = g_variant_get_boolean(value);

    g_variant_unref(value);
    g_variant_unref(reply);

    if (scanning) {
        /* Reuse a scan already in progress. */
        ctx->requested = TRUE;
        scan_schedule_poll(ctx);
    } else if (!ctx->requested) {
        scan_request_async(ctx);
    } else {
        scan_finish(ctx, SCAN_SUCCESS, NULL);
    }
}

static void
scan_query_async(ScanContext *ctx)
{
    ctx->pending = TRUE;

    g_dbus_connection_call(
        ctx->bus,
        IWD_SERVICE,
        ctx->path,
        DBUS_PROPERTIES,
        "Get",
        g_variant_new(
            "(ss)", IWD_STATION, "Scanning"
        ),
        G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START,
        DBUS_TIMEOUT_MS,
        ctx->cancellable,
        scan_query_cb,
        ctx
    );
}

/* Start a temporary status dialog. */
static GSubprocess *
spawn_scan_dialog(const WifiDevice *device,
                  const gchar *theme,
                  GError **error)
{
    gchar *name = g_markup_escape_text(
        device->name, -1
    );

    gchar *message = g_strdup_printf(
        "<b>Scanning networks...</b>\n\n"
        "Searching for nearby wireless networks\n"
        "Device: %s\n\n"
        "<small>Esc: Cancel waiting</small>",
        name
    );

    const gchar *args[12];
    guint n = 0;

    args[n++] = "rofi";
    args[n++] = "-e";
    args[n++] = message;
    args[n++] = "-markup";

    if (theme != NULL) {
        args[n++] = "-no-config";
        args[n++] = "-theme";
        args[n++] = theme;
    }

    args[n++] = "-theme-str";
    args[n++] =
        "error-message { padding: 30px; }";

    args[n] = NULL;

    GSubprocess *process = g_subprocess_newv(
        args,
        G_SUBPROCESS_FLAGS_NONE,
        error
    );

    g_free(name);
    g_free(message);

    return process;
}

/* Run a cancellable graphical scan. */
static ScanResult
scan_with_dialog(GDBusConnection *bus,
                 const WifiDevice *device,
                 const gchar *theme,
                 GError **error)
{
    ScanContext ctx = { 0 };

    ctx.dialog = spawn_scan_dialog(
        device, theme, error
    );

    if (ctx.dialog == NULL)
        return SCAN_FAILED;

    ctx.loop = g_main_loop_new(NULL, FALSE);
    ctx.cancellable = g_cancellable_new();
    ctx.bus = bus;
    ctx.path = device->path;
    ctx.result = SCAN_FAILED;

    g_subprocess_wait_async(
        ctx.dialog,
        NULL,
        scan_dialog_cb,
        &ctx
    );

    ctx.timeout_id = g_timeout_add(
        SCAN_TIMEOUT_MS,
        scan_timeout_cb,
        &ctx
    );

    scan_query_async(&ctx);

    g_main_loop_run(ctx.loop);

    /*
     * All outstanding D-Bus and subprocess callbacks
     * have completed before the context is released.
     */
    if (ctx.error != NULL)
        g_propagate_error(error, ctx.error);

    g_object_unref(ctx.cancellable);
    g_object_unref(ctx.dialog);
    g_main_loop_unref(ctx.loop);

    return ctx.result;
}


/* Start a temporary connection status dialog. */
static GSubprocess *
spawn_connect_dialog(const WifiDevice *device,
                     const WifiNetwork *network,
                     const gchar *theme,
                     GError **error)
{
    gchar *display = display_string(network->name);
    gchar *name = g_markup_escape_text(display, -1);
    gchar *device_name = g_markup_escape_text(
        device->name, -1
    );

    gchar *message = g_strdup_printf(
        "<b>Connecting...</b>\n\n"
        "Network: %s\n"
        "Device: %s\n\n"
        "Waiting for iwd...\n\n"
        "<small>Esc: Stop waiting</small>",
        name, device_name
    );

    const gchar *args[12];
    guint n = 0;

    args[n++] = "rofi";
    args[n++] = "-e";
    args[n++] = message;
    args[n++] = "-markup";

    if (theme != NULL) {
        args[n++] = "-no-config";
        args[n++] = "-theme";
        args[n++] = theme;
    }

    args[n++] = "-theme-str";
    args[n++] = "error-message { padding: 30px; }";
    args[n] = NULL;

    GSubprocess *process = g_subprocess_newv(
        args, G_SUBPROCESS_FLAGS_NONE, error
    );

    g_free(display);
    g_free(name);
    g_free(device_name);
    g_free(message);

    return process;
}

#define AGENT_PATH "/org/rofi_iwd/Agent"
#define AGENT_IFACE "net.connman.iwd.Agent"
#define AGENT_MANAGER "net.connman.iwd.AgentManager"
#define AGENT_CANCELED AGENT_IFACE ".Error.Canceled"

static const gchar agent_xml[] =
    "<node><interface name='net.connman.iwd.Agent'>"
    "<method name='RequestPassphrase'><arg type='o' direction='in'/>"
    "<arg type='s' direction='out'/></method>"
    "<method name='RequestPrivateKeyPassphrase'><arg type='o' direction='in'/>"
    "<arg type='s' direction='out'/></method>"
    "<method name='RequestUserNameAndPassword'><arg type='o' direction='in'/>"
    "<arg type='s' direction='out'/><arg type='s' direction='out'/></method>"
    "<method name='RequestUserPassword'><arg type='o' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='s' direction='out'/></method>"
    "<method name='Cancel'><arg type='s' direction='in'/></method>"
    "<method name='Release'/></interface></node>";

typedef struct {
    GDBusConnection *bus;
    GDBusNodeInfo *info;
    gchar *owner;
    guint object_id;
    gboolean registered;
    const WifiNetwork *target;
    const gchar *theme;
    GSubprocess *dialog;
    GDBusMethodInvocation *request;
    gboolean (*before_password)(gpointer);
    void (*after_password)(gpointer, gboolean);
    gpointer operation;
} WifiAgent;

static void
agent_cancel(WifiAgent *agent)
{
    if (agent->request != NULL) {
        g_dbus_method_invocation_return_dbus_error(
            agent->request, AGENT_CANCELED, "Authentication canceled");
        g_clear_object(&agent->request);
    }
    if (agent->dialog != NULL)
        g_subprocess_force_exit(agent->dialog);
}

static void
agent_password_cb(GObject *object, GAsyncResult *result, gpointer data)
{
    WifiAgent *agent = data;
    GBytes *output = NULL;
    GSubprocess *process = G_SUBPROCESS(object);
    gboolean ok = g_subprocess_communicate_finish(
        process, result, &output, NULL, NULL);
    gboolean accepted = FALSE;
    if (agent->request != NULL && ok &&
        g_subprocess_get_if_exited(process) &&
        g_subprocess_get_exit_status(process) == 0 && output != NULL) {
        gsize length = 0;
        const gchar *bytes = g_bytes_get_data(output, &length);
        if (length > 1 && bytes[length - 1] == '\n' &&
            memchr(bytes, '\0', length) == NULL &&
            g_utf8_validate(bytes, length - 1, NULL)) {
            accepted = TRUE;
            gchar *password = g_strndup(bytes, length - 1);
            g_dbus_method_invocation_return_value(
                agent->request, g_variant_new("(s)", password));
            g_clear_object(&agent->request);
            volatile gchar *p = password;
            for (gsize i = 0; i < length - 1; i++)
                p[i] = 0;
            g_free(password);
        }
    }
    if (agent->request != NULL)
        agent_cancel(agent);
    /* Best effort: clear the owned output buffer as well as the string.
     * GIO and D-Bus may retain other copies outside our control. */
    if (output != NULL) {
        gsize length = 0;
        gpointer data = g_bytes_unref_to_data(output, &length);
        volatile guint8 *bytes = data;
        for (gsize i = 0; i < length; i++)
            bytes[i] = 0;
        g_free(data);
    }
    g_clear_object(&agent->dialog);
    if (agent->after_password != NULL)
        agent->after_password(agent->operation, accepted);
}

static void
agent_method(GDBusConnection *connection, const gchar *sender,
             const gchar *path, const gchar *interface,
             const gchar *method, GVariant *parameters,
             GDBusMethodInvocation *invocation, gpointer data)
{
    WifiAgent *agent = data;
    (void)connection; (void)path; (void)interface;
    if (g_strcmp0(sender, agent->owner) != 0) {
        g_dbus_method_invocation_return_error_literal(invocation,
            G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED, "Not iwd");
        return;
    }
    if (g_str_equal(method, "Cancel") || g_str_equal(method, "Release")) {
        if (g_str_equal(method, "Release"))
            agent->registered = FALSE;
        agent_cancel(agent);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    const gchar *network = NULL;
    if (g_str_equal(method, "RequestPassphrase"))
        g_variant_get(parameters, "(&o)", &network);
    if (!agent->registered || agent->target == NULL || network == NULL ||
        g_strcmp0(network, agent->target->path) != 0 || agent->dialog != NULL) {
        g_dbus_method_invocation_return_dbus_error(invocation,
            AGENT_CANCELED, "Unsupported or unexpected authentication request");
        return;
    }
    if ((agent->before_password != NULL &&
        !agent->before_password(agent->operation)) ||
        !agent->registered) {
        g_dbus_method_invocation_return_dbus_error(invocation,
            AGENT_CANCELED, "Connection is no longer active");
        return;
    }
    gchar *name = display_string(agent->target->name);
    gchar *escaped = g_markup_escape_text(name, -1);
    gchar *message = g_strdup_printf("Network: %s", escaped);
    const gchar *args[24];
    guint n = 0;
    args[n++] = "rofi"; args[n++] = "-no-config";
    args[n++] = "-dmenu"; args[n++] = "-password";
    args[n++] = "-disable-history"; args[n++] = "-format";
    args[n++] = "s"; args[n++] = "-p"; args[n++] = "Password";
    args[n++] = "-mesg"; args[n++] = message;
    if (agent->theme != NULL) {
        args[n++] = "-theme"; args[n++] = agent->theme;
    } else {
        args[n++] = "-theme-str";
        args[n++] = "window { width: 600px; }";
        args[n++] = "-theme-str";
        args[n++] = "mainbox { children: [ message, inputbar ]; }";
    }
    args[n] = NULL;
    agent->dialog = g_subprocess_newv(args,
        G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE, NULL);
    g_free(message); g_free(escaped); g_free(name);
    if (agent->dialog == NULL) {
        g_dbus_method_invocation_return_dbus_error(invocation,
            AGENT_CANCELED, "Cannot open password dialog");
        if (agent->after_password != NULL)
            agent->after_password(agent->operation, FALSE);
        return;
    }
    agent->request = g_object_ref(invocation);
    GBytes *empty = g_bytes_new_static("", 0);
    g_subprocess_communicate_async(agent->dialog, empty, NULL,
        agent_password_cb, agent);
    g_bytes_unref(empty);
}

static const GDBusInterfaceVTable agent_vtable = {
    .method_call = agent_method
};

static gboolean
agent_manager_call(WifiAgent *agent, const gchar *method, GError **error)
{
    GVariant *reply = g_dbus_connection_call_sync(agent->bus, agent->owner,
        "/net/connman/iwd", AGENT_MANAGER, method,
        g_variant_new("(o)", AGENT_PATH), G_VARIANT_TYPE_UNIT,
        G_DBUS_CALL_FLAGS_NO_AUTO_START, DBUS_TIMEOUT_MS, NULL, error);
    if (reply == NULL)
        return FALSE;
    g_variant_unref(reply);
    return TRUE;
}

static gboolean
agent_start(WifiAgent *agent, GError **error)
{
    GVariant *reply = g_dbus_connection_call_sync(agent->bus,
        "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "GetNameOwner", g_variant_new("(s)", IWD_SERVICE), G_VARIANT_TYPE("(s)"),
        G_DBUS_CALL_FLAGS_NONE, DBUS_TIMEOUT_MS, NULL, error);
    if (reply == NULL)
        return FALSE;
    g_variant_get(reply, "(s)", &agent->owner);
    g_variant_unref(reply);
    agent->info = g_dbus_node_info_new_for_xml(agent_xml, error);
    if (agent->info == NULL)
        return FALSE;
    agent->object_id = g_dbus_connection_register_object(agent->bus,
        AGENT_PATH, agent->info->interfaces[0], &agent_vtable, agent, NULL, error);
    if (agent->object_id == 0)
        return FALSE;
    agent->registered = agent_manager_call(agent, "RegisterAgent", error);
    return agent->registered;
}

static gboolean
agent_stop(WifiAgent *agent, GError **error)
{
    gboolean ok = TRUE;
    agent_cancel(agent);
    if (agent->registered)
        ok = agent_manager_call(agent, "UnregisterAgent", error);
    agent->registered = FALSE;
    if (agent->object_id != 0)
        g_dbus_connection_unregister_object(agent->bus, agent->object_id);
    while (agent->dialog != NULL)
        g_main_context_iteration(NULL, TRUE);
    g_clear_pointer(&agent->info, g_dbus_node_info_unref);
    g_clear_pointer(&agent->owner, g_free);
    return ok;
}

static gboolean
agent_test(GDBusConnection *bus, GError **error)
{
    WifiAgent agent = { .bus = bus };
    gboolean ok = agent_start(&agent, error);
    if (ok)
        g_print("Agent registered successfully\n");
    gboolean stopped = agent_stop(&agent, ok ? error : NULL);
    if (ok && stopped)
        g_print("Agent unregistered successfully\n");
    return ok && stopped;
}

/* Connection and authentication share one main context. */
typedef struct {
    GMainLoop *loop;
    GDBusConnection *bus;
    const WifiDevice *device;
    const WifiNetwork *network;
    const gchar *theme;
    WifiAgent agent;
    GSubprocess *status;
    GCancellable *call_cancel;
    guint timeout;
    gboolean pending;
    gboolean paused;
    gboolean finished;
    gboolean auth_rejected;
    gboolean resume_status;
    ScanResult result;
    GError *error;
} ConnectContext;

static void connection_finish(ConnectContext *ctx, ScanResult result,
                              GError *error);

static void connection_maybe_quit(ConnectContext *ctx)
{
    if (ctx->finished && !ctx->pending && ctx->status == NULL &&
        ctx->agent.dialog == NULL)
        g_main_loop_quit(ctx->loop);
}

static void connection_finish(ConnectContext *ctx, ScanResult result,
                              GError *error)
{
    if (ctx->finished) {
        g_clear_error(&error);
        return;
    }
    ctx->finished = TRUE;
    ctx->result = result;
    ctx->error = error;
    if (ctx->timeout != 0) {
        g_source_remove(ctx->timeout);
        ctx->timeout = 0;
    }
    g_cancellable_cancel(ctx->call_cancel);
    agent_cancel(&ctx->agent);
    if (ctx->status != NULL)
        g_subprocess_force_exit(ctx->status);
    connection_maybe_quit(ctx);
}

static gboolean connection_show_status(ConnectContext *ctx, GError **error);

static void connection_status_cb(GObject *object, GAsyncResult *result,
                                 gpointer data)
{
    ConnectContext *ctx = data;
    GError *error = NULL;
    gboolean ok = g_subprocess_wait_finish(G_SUBPROCESS(object), result, &error);
    gboolean dismissed = ok && g_subprocess_get_if_exited(G_SUBPROCESS(object)) &&
        (g_subprocess_get_exit_status(G_SUBPROCESS(object)) == 0 ||
         g_subprocess_get_exit_status(G_SUBPROCESS(object)) == 1);
    g_clear_object(&ctx->status);
    if (!ctx->finished && !ctx->paused) {
        if (dismissed)
            connection_finish(ctx, SCAN_CANCELLED, NULL);
        else {
            if (error == NULL)
                error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED,
                                            "Connection dialog failed");
            connection_finish(ctx, SCAN_FAILED, g_steal_pointer(&error));
        }
    }
    g_clear_error(&error);
    if (!ctx->finished && ctx->resume_status) {
        ctx->resume_status = FALSE;
        ctx->paused = FALSE;
        if (!connection_show_status(ctx, &error))
            connection_finish(ctx, SCAN_FAILED, error);
    }
    connection_maybe_quit(ctx);
}

static gboolean connection_show_status(ConnectContext *ctx, GError **error)
{
    ctx->status = spawn_connect_dialog(ctx->device, ctx->network, ctx->theme, error);
    if (ctx->status == NULL)
        return FALSE;
    g_subprocess_wait_async(ctx->status, NULL, connection_status_cb, ctx);
    return TRUE;
}

static gboolean connection_before_password(gpointer data)
{
    ConnectContext *ctx = data;
    if (ctx->finished || ctx->auth_rejected)
        return FALSE;
    ctx->paused = TRUE;
    ctx->resume_status = FALSE;
    if (ctx->status != NULL) {
        g_subprocess_force_exit(ctx->status);
        /* Reap the old window before opening a new one. */
        GError *error = NULL;
        if (!g_subprocess_wait(ctx->status, NULL, &error)) {
            connection_finish(ctx, SCAN_FAILED, error);
            return FALSE;
        }
    }
    return !ctx->finished;
}

static void connection_after_password(gpointer data, gboolean accepted)
{
    ConnectContext *ctx = data;
    if (!ctx->finished) {
        if (!accepted) {
            /* Wait for iwd to acknowledge the rejected credential request. */
            ctx->auth_rejected = TRUE;
        }
        if (ctx->status != NULL) {
            ctx->resume_status = TRUE;
        } else {
            ctx->paused = FALSE;
            GError *error = NULL;
            if (!connection_show_status(ctx, &error))
                connection_finish(ctx, SCAN_FAILED, error);
        }
    }
    connection_maybe_quit(ctx);
}

static void connection_reply_cb(GObject *object, GAsyncResult *result,
                                gpointer data)
{
    ConnectContext *ctx = data;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(object),
                                                    result, &error);
    ctx->pending = FALSE;
    if (!ctx->finished) {
        if (reply != NULL)
            connection_finish(ctx, SCAN_SUCCESS, NULL);
        else if (ctx->auth_rejected)
            connection_finish(ctx, SCAN_CANCELLED, NULL);
        else
            connection_finish(ctx, SCAN_FAILED, g_steal_pointer(&error));
    }
    g_clear_pointer(&reply, g_variant_unref);
    g_clear_error(&error);
    connection_maybe_quit(ctx);
}

static gboolean connection_timeout_cb(gpointer data)
{
    ConnectContext *ctx = data;
    ctx->timeout = 0;
    connection_finish(ctx, SCAN_FAILED,
        g_error_new_literal(G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                            "Connection wait timed out"));
    return G_SOURCE_REMOVE;
}

static ScanResult connect_with_dialog(GDBusConnection *bus,
    const WifiDevice *device, const WifiNetwork *network,
    const gchar *theme, const gchar *password_theme, GError **error)
{
    ConnectContext ctx = { 0 };
    ctx.bus = bus;
    ctx.device = device;
    ctx.network = network;
    ctx.theme = theme;
    ctx.result = SCAN_FAILED;
    ctx.loop = g_main_loop_new(NULL, FALSE);
    ctx.call_cancel = g_cancellable_new();
    ctx.agent.bus = bus;
    ctx.agent.target = network;
    ctx.agent.theme = password_theme;
    ctx.agent.operation = &ctx;
    ctx.agent.before_password = connection_before_password;
    ctx.agent.after_password = connection_after_password;
    if (!agent_start(&ctx.agent, &ctx.error))
        goto cleanup;
    if (!connection_show_status(&ctx, &ctx.error))
        goto cleanup;
    ctx.timeout = g_timeout_add(CONNECT_TIMEOUT_MS, connection_timeout_cb, &ctx);
    ctx.pending = TRUE;
    g_dbus_connection_call(bus, ctx.agent.owner, network->path, IWD_NETWORK,
        "Connect", NULL, G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NO_AUTO_START,
        CONNECT_TIMEOUT_MS, ctx.call_cancel, connection_reply_cb, &ctx);
    g_main_loop_run(ctx.loop);
cleanup:
    ctx.finished = TRUE;
    GError *stop_error = NULL;
    if (!agent_stop(&ctx.agent, &stop_error)) {
        g_printerr("%s: agent cleanup: %s\n", PROGRAM_NAME, stop_error->message);
        g_clear_error(&stop_error);
    }
    if (ctx.error != NULL)
        g_propagate_error(error, ctx.error);
    g_object_unref(ctx.call_cancel);
    g_main_loop_unref(ctx.loop);
    return ctx.result;
}

/* Display the selected network's snapshot. */
static gboolean
show_network_details(const WifiNetwork *network,
                     const gchar *theme,
                     GError **error)
{
    gchar *name = display_string(network->name);

    gchar *details = g_strdup_printf(
        "SSID: %s\n"
        "Signal: %.0f dBm\n"
        "Security: %s\n"
        "Connected: %s\n"
        "Saved: %s",
        name,
        network->signal / 100.0,
        network_security(network),
        network->connected ? "yes" : "no",
        network->known ? "yes" : "no"
    );

    gboolean ok = rofi_message(
        details, theme, error
    );

    g_free(name);
    g_free(details);

    return ok;
}

/* Connect to open or PSK networks. */
static gboolean
connect_network(GDBusConnection *bus,
                const WifiDevice *device,
                const WifiNetwork *network,
                const gchar *theme,
                    const gchar *password_theme,
                GError **error)
{
    gboolean open = g_strcmp0(
        network->type, "open"
    ) == 0;

    gboolean psk = g_strcmp0(
        network->type, "psk"
    ) == 0;

    if (network->connected)
        return TRUE;

    if (!open && !psk) {
        return rofi_message(
            "This security type is not supported yet.",
            theme, error
        );
    }

    /* Confirm before potentially replacing a connection. */
    gchar *name = display_string(network->name);
    gchar *escaped = g_markup_escape_text(name, -1);

    gchar *message = g_strdup_printf(
        "Connect to %s?\n"
        "The current connection may be interrupted.",
        escaped
    );

    const gchar * const overrides[] = {
        "textbox-title { content: \"Confirm Connection\"; }",
        "textbox-hint { content: "
        "\"Enter: Confirm    Esc: Back\"; }",
        NULL
    };

    gint selected = rofi_menu(
        "Cancel\nConnect\n",
        "Confirm",
        message,
        theme,
        2,
        FALSE,
        MENU_MODE_FIXED,
        overrides,
        error
    );

    g_free(escaped);
    g_free(message);

    if (selected == MENU_ERROR) {
        g_free(name);
        return FALSE;
    }

    if (selected != 1) {
        g_free(name);
        return TRUE;
    }

    ScanResult result = connect_with_dialog(
        bus, device, network, theme, password_theme, error
    );

    gchar *notice;

    if (result == SCAN_SUCCESS) {
        notice = g_strdup_printf(
            "Connected to %s.\n\n"
            "Internet access has not been verified.",
            name
        );
    } else if (result == SCAN_CANCELLED) {
        notice = g_strdup(
            "Connection or authentication canceled.\n\n"
            "iwd may still be connecting."
        );
    } else {
        notice = g_strdup_printf(
            "Connection failed or was not confirmed:\n%s",
            *error != NULL ?
                (*error)->message : "Unknown error"
        );

        g_clear_error(error);
    }

    gboolean ok = rofi_message(
        notice, theme, error
    );

    g_free(notice);
    g_free(name);

    return ok;
}


#define DISCONNECT_TIMEOUT_MS 15000

/* Verify that the selected network is still connected. */
static gboolean
verify_connected_network(GDBusConnection *bus,
                         const WifiDevice *device,
                         const WifiNetwork *network,
                         GError **error)
{
    GVariant *reply = g_dbus_connection_call_sync(
        bus,
        IWD_SERVICE,
        device->path,
        "org.freedesktop.DBus.Properties",
        "Get",
        g_variant_new(
            "(ss)", IWD_STATION, "ConnectedNetwork"
        ),
        G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START,
        DBUS_TIMEOUT_MS,
        NULL,
        error
    );

    if (reply == NULL)
        return FALSE;

    GVariant *value = NULL;

    g_variant_get(reply, "(v)", &value);

    gboolean matches =
        g_variant_is_of_type(
            value, G_VARIANT_TYPE_OBJECT_PATH
        ) &&
        g_strcmp0(
            g_variant_get_string(value, NULL),
            network->path
        ) == 0;

    g_variant_unref(value);
    g_variant_unref(reply);

    if (!matches) {
        g_set_error_literal(
            error,
            G_IO_ERROR,
            G_IO_ERROR_FAILED,
            "The connected network has changed. "
            "Return to the network list and try again."
        );
    }

    return matches;
}


/* Start a temporary disconnection status dialog. */
static GSubprocess *
spawn_disconnect_dialog(const WifiDevice *device,
                        const WifiNetwork *network,
                        const gchar *theme,
                        GError **error)
{
    gchar *display = display_string(network->name);
    gchar *name = g_markup_escape_text(display, -1);
    gchar *device_name = g_markup_escape_text(
        device->name, -1
    );

    gchar *message = g_strdup_printf(
        "<b>Disconnecting...</b>\n\n"
        "Network: %s\n"
        "Device: %s\n\n"
        "Waiting for iwd...\n\n"
        "<small>Esc: Stop waiting</small>",
        name, device_name
    );

    const gchar *args[12];
    guint n = 0;

    args[n++] = "rofi";
    args[n++] = "-e";
    args[n++] = message;
    args[n++] = "-markup";

    if (theme != NULL) {
        args[n++] = "-no-config";
        args[n++] = "-theme";
        args[n++] = theme;
    }

    args[n++] = "-theme-str";
    args[n++] = "error-message { padding: 30px; }";
    args[n] = NULL;

    GSubprocess *process = g_subprocess_newv(
        args,
        G_SUBPROCESS_FLAGS_NONE,
        error
    );

    g_free(display);
    g_free(name);
    g_free(device_name);
    g_free(message);

    return process;
}


/* Handle the asynchronous Station.Disconnect reply. */
static void
disconnect_reply_cb(GObject *object,
                    GAsyncResult *result,
                    gpointer data)
{
    ScanContext *ctx = data;
    GError *error = NULL;

    GVariant *reply = g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(object),
        result,
        &error
    );

    ctx->pending = FALSE;

    if (ctx->finished) {
        g_clear_pointer(&reply, g_variant_unref);
        g_clear_error(&error);
        scan_maybe_quit(ctx);
        return;
    }

    if (reply == NULL) {
        scan_finish(ctx, SCAN_FAILED, error);
        return;
    }

    g_variant_unref(reply);
    scan_finish(ctx, SCAN_SUCCESS, NULL);
}


static gboolean
disconnect_timeout_cb(gpointer data)
{
    ScanContext *ctx = data;

    ctx->timeout_id = 0;

    scan_finish(
        ctx,
        SCAN_FAILED,
        g_error_new_literal(
            G_IO_ERROR,
            G_IO_ERROR_TIMED_OUT,
            "Disconnection wait timed out"
        )
    );

    return G_SOURCE_REMOVE;
}


/* Run a cancellable local wait for Station.Disconnect. */
static ScanResult
disconnect_with_dialog(GDBusConnection *bus,
                       const WifiDevice *device,
                       const WifiNetwork *network,
                       const gchar *theme,
                       GError **error)
{
    ScanContext ctx = { 0 };

    ctx.dialog = spawn_disconnect_dialog(
        device, network, theme, error
    );

    if (ctx.dialog == NULL)
        return SCAN_FAILED;

    ctx.loop = g_main_loop_new(NULL, FALSE);
    ctx.cancellable = g_cancellable_new();
    ctx.bus = bus;
    ctx.path = device->path;
    ctx.result = SCAN_FAILED;

    g_subprocess_wait_async(
        ctx.dialog,
        NULL,
        scan_dialog_cb,
        &ctx
    );

    ctx.timeout_id = g_timeout_add(
        DISCONNECT_TIMEOUT_MS,
        disconnect_timeout_cb,
        &ctx
    );

    ctx.pending = TRUE;

    g_dbus_connection_call(
        bus,
        IWD_SERVICE,
        device->path,
        IWD_STATION,
        "Disconnect",
        NULL,
        G_VARIANT_TYPE_UNIT,
        G_DBUS_CALL_FLAGS_NO_AUTO_START,
        DISCONNECT_TIMEOUT_MS,
        ctx.cancellable,
        disconnect_reply_cb,
        &ctx
    );

    g_main_loop_run(ctx.loop);

    if (ctx.error != NULL)
        g_propagate_error(error, ctx.error);

    g_object_unref(ctx.cancellable);
    g_object_unref(ctx.dialog);
    g_main_loop_unref(ctx.loop);

    return ctx.result;
}


/* Confirm and disconnect the selected wireless network. */
static gboolean
disconnect_network(GDBusConnection *bus,
                   const WifiDevice *device,
                   const WifiNetwork *network,
                   const gchar *theme,
                   GError **error)
{
    gchar *name = display_string(network->name);
    gchar *escaped = g_markup_escape_text(name, -1);

    gchar *message = g_strdup_printf(
        "Disconnect from %s?\n"
        "The current network connection will be interrupted.",
        escaped
    );

    const gchar * const overrides[] = {
        "textbox-title { content: \"Confirm Disconnection\"; }",
        "textbox-hint { content: "
        "\"Enter: Confirm    Esc: Back\"; }",
        NULL
    };

    gint selected = rofi_menu(
        "Cancel\nDisconnect\n",
        "Confirm",
        message,
        theme,
        2,
        FALSE,
        MENU_MODE_FIXED,
        overrides,
        error
    );

    g_free(escaped);
    g_free(message);

    if (selected == MENU_ERROR) {
        g_free(name);
        return FALSE;
    }

    if (selected != 1) {
        g_free(name);
        return TRUE;
    }

    GError *operation_error = NULL;
    gchar *notice = NULL;

    if (!verify_connected_network(
        bus, device, network, &operation_error
    )) {
        notice = g_strdup_printf(
            "Cannot disconnect the selected network:\n%s",
            operation_error != NULL ?
                operation_error->message : "Unknown error"
        );
    } else {
        ScanResult result = disconnect_with_dialog(
            bus,
            device,
            network,
            theme,
            &operation_error
        );

        if (result == SCAN_SUCCESS) {
            notice = g_strdup_printf(
                "Disconnected from %s.",
                name
            );
        } else if (result == SCAN_CANCELLED) {
            notice = g_strdup(
                "Stopped waiting for disconnection.\n\n"
                "iwd may still be disconnecting."
            );
        } else {
            notice = g_strdup_printf(
                "Disconnection failed or was not confirmed:\n%s",
                operation_error != NULL ?
                    operation_error->message : "Unknown error"
            );
        }
    }

    g_clear_error(&operation_error);

    gboolean ok = rofi_message(
        notice, theme, error
    );

    g_free(notice);
    g_free(name);

    return ok;
}


/*
 * Resolve the current KnownNetwork object instead of
 * relying exclusively on the cached network snapshot.
 */
static gchar *
resolve_known_network(GDBusConnection *bus,
                      const WifiNetwork *network,
                      GError **error)
{
    GVariant *reply = g_dbus_connection_call_sync(
        bus,
        IWD_SERVICE,
        network->path,
        DBUS_PROPERTIES,
        "Get",
        g_variant_new(
            "(ss)", IWD_NETWORK, "KnownNetwork"
        ),
        G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START,
        DBUS_TIMEOUT_MS,
        NULL,
        error
    );

    if (reply == NULL)
        return NULL;

    GVariant *boxed = g_variant_get_child_value(reply, 0);
    GVariant *value = g_variant_get_variant(boxed);

    gchar *path = NULL;

    if (g_variant_is_of_type(
        value, G_VARIANT_TYPE_OBJECT_PATH
    )) {
        const gchar *current =
            g_variant_get_string(value, NULL);

        if (g_strcmp0(current, "/") != 0 &&
            g_strcmp0(current, network->known_path) == 0) {
            path = g_strdup(current);
        }
    }

    g_variant_unref(value);
    g_variant_unref(boxed);
    g_variant_unref(reply);

    if (path == NULL) {
        g_set_error_literal(
            error,
            G_IO_ERROR,
            G_IO_ERROR_FAILED,
            "The saved network has changed or is no longer available"
        );
    }

    return path;
}


/* Remove saved network configuration through iwd. */
static gboolean
forget_network(GDBusConnection *bus,
               const WifiNetwork *network,
               const gchar *theme,
               GError **error)
{
    if (!network->known || network->known_path == NULL) {
        return rofi_message(
            "This network is not saved.",
            theme, error
        );
    }

    gchar *name = display_string(network->name);
    gchar *escaped = g_markup_escape_text(name, -1);

    gchar *message = g_strdup_printf(
        "Forget %s?\n\n"
        "Saved network configuration will be removed.\n"
        "An active connection to this network will be disconnected.\n"
        "You may need to enter the password again.",
        escaped
    );

    const gchar * const overrides[] = {
        "textbox-title { content: \"Forget Network\"; }",
        "textbox-hint { content: "
        "\"Enter: Confirm    Esc: Back\"; }",
        NULL
    };

    gint selected = rofi_menu(
        "Cancel\nForget network\n",
        "Confirm",
        message,
        theme,
        2,
        FALSE,
        MENU_MODE_FIXED,
        overrides,
        error
    );

    g_free(message);
    g_free(escaped);

    if (selected == MENU_ERROR) {
        g_free(name);
        return FALSE;
    }

    if (selected != 1) {
        g_free(name);
        return TRUE;
    }

    GError *local_error = NULL;

    gchar *known_path = resolve_known_network(
        bus, network, &local_error
    );

    GVariant *reply = NULL;

    if (known_path != NULL) {
        reply = g_dbus_connection_call_sync(
            bus,
            IWD_SERVICE,
            known_path,
            IWD_KNOWN_NETWORK,
            "Forget",
            NULL,
            G_VARIANT_TYPE_UNIT,
            G_DBUS_CALL_FLAGS_NO_AUTO_START,
            DBUS_TIMEOUT_MS,
            NULL,
            &local_error
        );
    }

    gchar *notice;

    if (reply != NULL) {
        notice = g_strdup_printf(
            "Forgot %s.\n\n"
            "Saved network configuration has been removed.",
            name
        );

        g_variant_unref(reply);
    } else {
        notice = g_strdup_printf(
            "Could not confirm that %s was forgotten:\n\n%s",
            name,
            local_error != NULL
                ? local_error->message
                : "Unknown error"
        );
    }

    g_clear_error(&local_error);
    g_free(known_path);

    gboolean ok = rofi_message(
        notice, theme, error
    );

    g_free(notice);
    g_free(name);

    return ok;
}


typedef enum {
    ACTION_CONNECT,
    ACTION_DISCONNECT,
    ACTION_DETAILS,
    ACTION_FORGET,
    ACTION_BACK
} NetworkAction;

/* Keep action indices independent of displayed text. */
static gboolean
run_network_actions(GDBusConnection *bus,
                    const WifiDevice *device,
                    const WifiNetwork *network,
                    const gchar *theme,
                    const gchar *password_theme,
                    GError **error)
{
    const gchar * const overrides[] = {
        "textbox-title { content: \"Network Actions\"; }",
        "textbox-hint { content: "
        "\"Enter: Select    Esc: Back\"; }",
        NULL
    };

    gchar *name = display_string(network->name);
    gchar *escaped = g_markup_escape_text(name, -1);

    gchar *message = g_strdup_printf(
        "%s · %s · %.0f dBm%s%s",
        escaped,
        network_security(network),
        network->signal / 100.0,
        network->connected ? " · Connected" : "",
        network->known ? " · Saved" : ""
    );

    g_free(name);
    g_free(escaped);

    NetworkAction actions[4];
    guint count = 0;

    GString *input = g_string_new(NULL);

    if (network->connected) {
        actions[count++] = ACTION_DISCONNECT;
        g_string_append(input, "Disconnect\n");
    } else {
        actions[count++] = ACTION_CONNECT;
        g_string_append(input, "Connect\n");
    }

    actions[count++] = ACTION_DETAILS;
    g_string_append(input, "Network details\n");

    if (network->known && network->known_path != NULL) {
        actions[count++] = ACTION_FORGET;
        g_string_append(input, "Forget network\n");
    }

    actions[count++] = ACTION_BACK;
    g_string_append(input, "Back\n");

    gboolean ok = TRUE;

    for (;;) {
        gint selected = rofi_menu(
            input->str,
            "Action",
            message,
            theme,
            count,
            FALSE,
            MENU_MODE_FIXED,
            overrides,
            error
        );

        if (selected == MENU_CANCEL)
            break;

        if (selected == MENU_ERROR) {
            ok = FALSE;
            break;
        }

        switch (actions[selected]) {
        case ACTION_CONNECT:
            ok = connect_network(
                bus, device, network, theme, password_theme, error
            );
            goto cleanup;

        case ACTION_DISCONNECT:
            ok = disconnect_network(
                bus, device, network, theme, error
            );
            goto cleanup;

        case ACTION_DETAILS:
            ok = show_network_details(
                network, theme, error
            );

            if (!ok)
                goto cleanup;

            break;

        case ACTION_FORGET:
            ok = forget_network(
                bus, network, theme, error
            );
            goto cleanup;

        case ACTION_BACK:
            goto cleanup;
        }
    }

cleanup:
    g_string_free(input, TRUE);
    g_free(message);

    return ok;
}

/* Main graphical network menu. */
static gboolean
run_network_menu(GDBusConnection *bus,
                 const WifiDevice *device,
                 const gchar *theme,
                    const gchar *password_theme,
                 gboolean initial_scan,
                 GError **error)
{
    if (!device_is_usable(device)) {
        return rofi_message(
            "This device is not an active wireless station.",
            theme, error
        );
    }

    gboolean refresh = initial_scan;

    for (;;) {
        if (refresh) {
            ScanResult scan_result = scan_with_dialog(
                bus, device, theme, error
            );

            if (scan_result == SCAN_CANCELLED)
                return TRUE;

            if (scan_result == SCAN_FAILED) {
                gchar *message = g_strdup_printf(
                    "Scan failed:\n%s",
                    (*error)->message
                );

                g_clear_error(error);

                gboolean ok = rofi_message(
                    message, theme, error
                );

                g_free(message);

                if (!ok)
                    return FALSE;
            }

            refresh = FALSE;
        }

        GPtrArray *networks = get_networks(
            bus, device, error
        );

        if (networks == NULL)
            return FALSE;

        GString *input = g_string_new(NULL);

        g_string_append(input, "Refresh networks  [Alt+R]\n");

        gboolean connected = FALSE;

        for (guint i = 0; i < networks->len; i++) {
            WifiNetwork *network =
                g_ptr_array_index(networks, i);

            gchar *name = display_string(network->name);

            if (network->connected)
                connected = TRUE;

            g_string_append_printf(
                input,
                "%s  %s  [%s · %.0f dBm]\n",
                signal_bars(network->signal),
                name,
                network_status(network),
                network->signal / 100.0
            );

            g_free(name);
        }

        gchar *device_name =
            g_markup_escape_text(device->name, -1);

        gchar *message = g_strdup_printf(
            "%s · %s · %u networks",
            device_name,
            connected ? "Connected" : "Not connected",
            networks->len
        );

        gint selected = rofi_menu(
            input->str,
            "Wi-Fi",
            message,
            theme,
            networks->len + 1,
            TRUE,
            MENU_MODE_SEARCH,
            NULL,
            error
        );

        g_free(device_name);
        g_free(message);
        g_string_free(input, TRUE);

        if (selected == MENU_CANCEL) {
            g_ptr_array_unref(networks);
            return TRUE;
        }

        if (selected == MENU_ERROR) {
            g_ptr_array_unref(networks);
            return FALSE;
        }

        if (selected == MENU_REFRESH ||
            selected == 0) {
            g_ptr_array_unref(networks);
            refresh = TRUE;
            continue;
        }

        WifiNetwork *network =
            g_ptr_array_index(networks, selected - 1);

        gboolean ok = run_network_actions(
            bus, device, network, theme, password_theme, error
        );

        g_ptr_array_unref(networks);

        if (!ok)
            return FALSE;
    }
}

int
main(int argc, char *argv[])
{
    setlocale(LC_ALL, "");
    GError *error = NULL;
    GDBusConnection *bus = NULL;
    GVariant *reply = NULL;
    GVariant *objects = NULL;

    gchar *device_filter = NULL;
    gchar *password_theme_option = NULL;
    gchar *password_theme = NULL;
    gchar *theme_option = NULL;
    gchar *theme = NULL;
    gboolean show_version = FALSE;
    gboolean test_agent = FALSE;

    GPtrArray *devices = NULL;

    gboolean list_devices_only = FALSE;
    gboolean list_networks_only = FALSE;
    gboolean scan = FALSE;

    int status = EXIT_FAILURE;

    GOptionEntry entries[] = {
        { "password-theme", 'p', 0, G_OPTION_ARG_FILENAME,
          &password_theme_option, "Use a custom password theme", "FILE" },
        { "test-agent", 0, 0, G_OPTION_ARG_NONE, &test_agent,
          "Test temporary iwd agent registration", NULL },
        {
            "device", 'd', 0,
            G_OPTION_ARG_STRING,
            &device_filter,
            "Select a wireless device by name",
            "NAME"
        },
        {
            "version", 'v', 0,
            G_OPTION_ARG_NONE,
            &show_version,
            "Show program version",
            NULL
        },
        {
            "list-devices", 0, 0,
            G_OPTION_ARG_NONE,
            &list_devices_only,
            "List wireless devices",
            NULL
        },
        {
            "list-networks", 0, 0,
            G_OPTION_ARG_NONE,
            &list_networks_only,
            "List available wireless networks",
            NULL
        },
        {
            "scan", 's', 0,
            G_OPTION_ARG_NONE,
            &scan,
            "Request a fresh wireless scan",
            NULL
        },
        {
            "theme", 't', 0,
            G_OPTION_ARG_FILENAME,
            &theme_option,
            "Use a custom Rofi theme",
            "FILE"
        },
        { 0 }
    };

    GOptionContext *context =
        g_option_context_new("- iwd wireless manager");

    g_option_context_add_main_entries(
        context, entries, NULL
    );

    if (!g_option_context_parse(
        context, &argc, &argv, &error
    )) {
        g_printerr("%s: %s\n",
                   PROGRAM_NAME, error->message);
        goto cleanup;
    }

    if (argc > 1) {
        g_printerr("%s: unexpected argument: %s\n",
                   PROGRAM_NAME, argv[1]);
        goto cleanup;
    }

    if (show_version) {
        g_print("%s %s\n",
                PROGRAM_NAME, PROGRAM_VERSION);

        status = EXIT_SUCCESS;
        goto cleanup;
    }

    if ((list_devices_only && list_networks_only) ||
        (scan && list_devices_only) ||
        (test_agent && (list_devices_only || list_networks_only || scan ||
                        device_filter != NULL))) {
        g_printerr("%s: conflicting options\n", PROGRAM_NAME);
        goto cleanup;
    }

    theme = expand_theme_path(theme_option);
    password_theme = expand_theme_path(password_theme_option);

    /* Connect to the system message bus. */
    bus = g_bus_get_sync(
        G_BUS_TYPE_SYSTEM, NULL, &error
    );

    if (bus == NULL) {
        g_printerr(
            "%s: cannot connect to system D-Bus: %s\n",
            PROGRAM_NAME, error->message
        );
        goto cleanup;
    }

    if (test_agent) {
        if (agent_test(bus, &error))
            status = EXIT_SUCCESS;
        else
            g_printerr("%s: agent test failed: %s\n", PROGRAM_NAME, error->message);
        goto cleanup;
    }

    /* Discover devices through the iwd ObjectManager. */
    reply = get_managed_objects(bus, &error);

    if (reply == NULL) {
        g_printerr(
            "%s: cannot query iwd: %s\n",
            PROGRAM_NAME, error->message
        );
        goto cleanup;
    }

    objects = g_variant_get_child_value(reply, 0);

    devices = get_devices(objects, device_filter);

    if (devices->len == 0) {
        if (device_filter != NULL)
            g_printerr("%s: wireless device '%s' not found\n",
                       PROGRAM_NAME, device_filter);
        else
            g_printerr("%s: no wireless devices found\n",
                       PROGRAM_NAME);

        goto cleanup;
    }

    if (list_networks_only) {
        guint usable = 0;
        gboolean failed = FALSE;

        for (guint i = 0; i < devices->len; i++) {
            WifiDevice *device = g_ptr_array_index(devices, i);

            if (!device->has_station ||
                (device->has_powered && !device->powered)) {
                g_printerr("%s: %s is not an active station\n",
                           PROGRAM_NAME, device->name);
                continue;
            }

            usable++;

            if (scan) {
                g_printerr("Scanning on %s...\n", device->name);

                if (!scan_networks(bus, device, &error)) {
                    g_printerr("%s: scan failed: %s\n",
                               PROGRAM_NAME, error->message);
                    g_clear_error(&error);
                    failed = TRUE;
                    continue;
                }
            }

            GPtrArray *networks = get_networks(
                bus, device, &error
            );

            if (networks == NULL) {
                g_printerr("%s: %s: %s\n",
                           PROGRAM_NAME, device->name,
                           error->message);
                g_clear_error(&error);
                failed = TRUE;
                continue;
            }

            print_networks(device, networks);
            g_ptr_array_unref(networks);
        }

        if (usable == 0 || failed)
            goto cleanup;
    } else if (list_devices_only) {
        print_devices(devices);
    } else {
        gint selected = select_device(
            devices, theme, &error
        );

        if (selected == MENU_CANCEL) {
            status = EXIT_SUCCESS;
            goto cleanup;
        }

        if (selected == MENU_ERROR) {
            g_printerr("%s: %s\n",
                       PROGRAM_NAME, error->message);
            goto cleanup;
        }

        WifiDevice *device =
            g_ptr_array_index(devices, selected);

        if (!run_network_menu(
            bus, device, theme, password_theme, scan, &error
        )) {
            g_printerr("%s: %s\n",
                       PROGRAM_NAME, error->message);
            goto cleanup;
        }
    }

    status = EXIT_SUCCESS;

cleanup:
    g_clear_pointer(&devices, g_ptr_array_unref);
    g_clear_pointer(&objects, g_variant_unref);
    g_clear_pointer(&reply, g_variant_unref);
    g_clear_object(&bus);
    g_clear_error(&error);
    g_clear_pointer(&device_filter, g_free);
    g_clear_pointer(&password_theme_option, g_free);
    g_clear_pointer(&password_theme, g_free);
    g_clear_pointer(&theme_option, g_free);
    g_clear_pointer(&theme, g_free);
    g_option_context_free(context);

    return status;
}


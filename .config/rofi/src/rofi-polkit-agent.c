#define POLKIT_AGENT_I_KNOW_API_IS_SUBJECT_TO_CHANGE
#include <polkitagent/polkitagent.h>
#include <gio/gio.h>
#include <unistd.h>
#include <string.h>

typedef struct { PolkitAgentListener parent; gboolean busy; } Agent;
typedef struct { PolkitAgentListenerClass parent; } AgentClass;
G_DEFINE_TYPE(Agent, agent, POLKIT_AGENT_TYPE_LISTENER)

typedef struct {
    GTask *task;
    PolkitAgentSession *session;
    GCancellable *cancel;
    GSubprocess *child;
    gulong cancel_id;
    gchar *message, *notice;
    gboolean done, cancelled;
    guint refs;
} Auth;

static gchar *theme_path;

static Auth *hold(Auth *a) { a->refs++; return a; }
static void drop(Auth *a) {
    if (--a->refs) return;
    g_clear_object(&a->child);
    g_clear_object(&a->session);
    g_clear_object(&a->cancel);
    g_object_unref(a->task);
    g_free(a->message); g_free(a->notice); g_free(a);
}
static void wipe(gchar *s) {
    if (s) { volatile char *p = s; gsize n = strlen(s); while (n--) *p++ = 0; g_free(s); }
}
static void finish(Auth *a, gboolean ok) {
    if (a->done) return;
    a->done = TRUE;
    if (a->cancel_id) g_cancellable_disconnect(a->cancel, a->cancel_id);
    if (a->child) g_subprocess_force_exit(a->child);
    if (a->session) g_signal_handlers_disconnect_by_data(a->session, a);
    ((Agent *)g_task_get_source_object(a->task))->busy = FALSE;
    if (ok) g_task_return_boolean(a->task, TRUE);
    else g_task_return_new_error(a->task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Authentication failed or cancelled");
    drop(a);
}
static void abort_auth(Auth *a) {
    if (a->done || a->cancelled) return;
    a->cancelled = TRUE;
    if (a->child) g_subprocess_force_exit(a->child);
    if (a->session) polkit_agent_session_cancel(a->session);
    else finish(a, FALSE);
}
static gboolean cancel_idle(gpointer data) { abort_auth(data); return G_SOURCE_REMOVE; }
static void cancelled(GCancellable *c, gpointer data) {
    (void)c;
    /* Defer to the main loop, including when cancellation is synchronous. */
    g_idle_add_full(G_PRIORITY_DEFAULT, cancel_idle, hold(data), (GDestroyNotify)drop);
}
static void completed(PolkitAgentSession *s, gboolean ok, gpointer data) {
    (void)s; Auth *a = data; finish(a, ok && !a->cancelled);
}
static void notice(PolkitAgentSession *s, const gchar *msg, gpointer data) {
    (void)s; Auth *a = data; g_free(a->notice); a->notice = g_strdup(msg);
}
static void response_ready(GObject *obj, GAsyncResult *res, gpointer data) {
    Auth *a = data; gchar *out = NULL; GError *err = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(obj), res, &out, NULL, &err);
    g_clear_object(&a->child);
    if (!a->done && !a->cancelled) {
        if (!ok || !g_subprocess_get_successful(G_SUBPROCESS(obj)) || !out) abort_auth(a);
        else {
            gsize n = strlen(out);
            if (n && out[n-1] == '\n') out[n-1] = 0;
            polkit_agent_session_response(a->session, out);
        }
    }
    wipe(out); g_clear_error(&err); drop(a);
}
static void request(PolkitAgentSession *s, const gchar *prompt, gboolean echo, gpointer data) {
    (void)s; Auth *a = data; GError *err = NULL;
    if (a->done || a->cancelled) return;
    if (a->child) { abort_auth(a); return; }
    gchar *label = g_strdup_printf("%s%s%s — %s", a->message, a->notice ? " — " : "", a->notice ? a->notice : "", prompt);
    const gchar *argv[16];
    guint n = 0;
    argv[n++] = "rofi";
    argv[n++] = "-dmenu";
    argv[n++] = "-no-config";
    argv[n++] = "-disable-history";
    if (theme_path) {
        argv[n++] = "-theme";
        argv[n++] = theme_path;
    }
    argv[n++] = "-format";
    argv[n++] = "s";
    argv[n++] = "-p";
    argv[n++] = label;
    argv[n++] = echo ? "-no-password" : "-password";
    argv[n] = NULL;
    a->child = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &err);
    g_free(label);
    if (!a->child) { g_warning("Cannot launch rofi: %s", err->message); g_clear_error(&err); abort_auth(a); return; }
    g_subprocess_communicate_utf8_async(a->child, "", NULL, response_ready, hold(a));
}
static void initiate(PolkitAgentListener *listener, const gchar *action, const gchar *message,
    const gchar *icon, PolkitDetails *details, const gchar *cookie, GList *identities,
    GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data) {
    (void)action; (void)icon; (void)details;
    GTask *task = g_task_new(listener, cancellable, callback, user_data);
    Agent *agent = (Agent *)listener;
    if (agent->busy) { g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_BUSY, "Another authentication is active"); g_object_unref(task); return; }
    /* Prefer the current user; otherwise accept only a single offered identity. */
    PolkitIdentity *identity = NULL;
    for (GList *l = identities; l; l = l->next)
        if (POLKIT_IS_UNIX_USER(l->data) && polkit_unix_user_get_uid(l->data) == (gint)getuid()) { identity = l->data; break; }
    if (!identity && identities && !identities->next && POLKIT_IS_UNIX_USER(identities->data)) identity = identities->data;
    if (!identity) { g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "No unambiguous Unix user identity"); g_object_unref(task); return; }
    Auth *a = g_new0(Auth, 1); a->refs = 1; a->task = task;
    agent->busy = TRUE;
    gchar *who = polkit_identity_to_string(identity);
    a->message = g_strdup_printf("%s [%s]", message, who); g_free(who);
    a->session = polkit_agent_session_new(identity, cookie);
    g_signal_connect(a->session, "request", G_CALLBACK(request), a);
    g_signal_connect(a->session, "completed", G_CALLBACK(completed), a);
    g_signal_connect(a->session, "show-error", G_CALLBACK(notice), a);
    g_signal_connect(a->session, "show-info", G_CALLBACK(notice), a);
    if (cancellable) { a->cancel = g_object_ref(cancellable); a->cancel_id = g_cancellable_connect(cancellable, G_CALLBACK(cancelled), a, NULL); }
    polkit_agent_session_initiate(a->session);
}
static gboolean initiate_finish(PolkitAgentListener *l, GAsyncResult *r, GError **e) { (void)l; return g_task_propagate_boolean(G_TASK(r), e); }
static void agent_class_init(AgentClass *klass) {
    PolkitAgentListenerClass *c = POLKIT_AGENT_LISTENER_CLASS(klass);
    c->initiate_authentication = initiate; c->initiate_authentication_finish = initiate_finish;
}
static void agent_init(Agent *a) { a->busy = FALSE; }
int main(int argc, char **argv) {
    GError *err = NULL;
    GOptionEntry options[] = {
        { "theme", 't', 0, G_OPTION_ARG_FILENAME, &theme_path,
          "Rofi theme file (optional)", "FILE" },
        { NULL, 0, 0, 0, NULL, NULL, NULL }
    };
    GOptionContext *context = g_option_context_new(NULL);
    g_option_context_add_main_entries(context, options, NULL);
    if (!g_option_context_parse(context, &argc, &argv, &err)) {
        g_printerr("%s\n", err->message);
        g_error_free(err); g_option_context_free(context); g_free(theme_path);
        return 1;
    }
    g_option_context_free(context);
    if (argc != 1) {
        g_printerr("Unexpected positional argument; see --help\n");
        g_free(theme_path); return 1;
    }
    if (theme_path) {
        /* Niri does not perform shell tilde expansion. */
        gchar *expanded = g_str_has_prefix(theme_path, "~/")
            ? g_build_filename(g_get_home_dir(), theme_path + 2, NULL)
            : g_canonicalize_filename(theme_path, NULL);
        g_free(theme_path); theme_path = expanded;
        if (!g_file_test(theme_path, G_FILE_TEST_IS_REGULAR) || access(theme_path, R_OK) != 0) {
            g_printerr("Cannot read theme file: %s\n", theme_path);
            g_free(theme_path); return 1;
        }
    }
    if (geteuid() == 0) { g_printerr("Run as a normal session user\n"); return 1; }
    PolkitSubject *subject = polkit_unix_session_new_for_process_sync(getpid(), NULL, &err);
    if (!subject) { g_printerr("Session: %s\n", err->message); g_error_free(err); return 1; }
    PolkitAgentListener *listener = g_object_new(agent_get_type(), NULL);
    gpointer registration = polkit_agent_listener_register(listener, POLKIT_AGENT_REGISTER_FLAGS_NONE, subject, NULL, NULL, &err);
    g_object_unref(subject);
    if (!registration) { g_printerr("Register: %s\n", err->message); g_error_free(err); g_object_unref(listener); return 1; }
    GMainLoop *loop = g_main_loop_new(NULL, FALSE); g_main_loop_run(loop);
    polkit_agent_listener_unregister(registration); g_main_loop_unref(loop); g_object_unref(listener); g_free(theme_path); return 0;
}

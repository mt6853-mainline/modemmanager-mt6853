#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "pecm30-speech-session.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#define SESSION_AUTHORITY "org.freedesktop.login1"
#define SESSION_MANAGER "/org/freedesktop/login1"
#define SESSION_INTERFACE "org.freedesktop.login1.Session"
#define SESSION_SEAT "/org/freedesktop/login1/seat/seat0"
#define SESSION_BUS_NAME "org.freedesktop.DBus"
#define SESSION_BUS_PATH "/org/freedesktop/DBus"
#define SESSION_PROPERTIES "org.freedesktop.DBus.Properties"
#define SESSION_RUNTIME "/run/user"
#define SESSION_MAX_ENTRIES 128U

typedef enum { SESSION_NEW, SESSION_RESOLVING, SESSION_CHECKING, SESSION_READY, SESSION_FAULTED } SessionMode;

typedef struct {
    gchar *id;
    gchar *path;
    gchar *type;
    gchar *class;
    guint32 uid;
    guint32 leader;
    guint64 started;
} SessionIdentity;

struct _Pecm30SpeechSession {
    GObject parent;
    GDBusConnection *bus;
    GMainContext *context;
    GThread *thread;
    guint timeout_ms;
    SessionMode mode;
    gchar *authority;
    GVariant *sessions;
    gsize cursor;
    SessionIdentity identity;
    GTask *task;
    GCancellable *io_cancel;
    GSource *deadline;
    GSource *cancellation;
    guint subscriptions[4];
    guint64 serial;
    int runtime_root;
    int runtime;
    struct stat root_identity;
    struct stat runtime_identity;
    gboolean disposed;
    GError *failure;
};

typedef struct {
    Pecm30SpeechSession *self;
    guint64 serial;
    gchar *id;
    gchar *path;
    guint32 uid;
} SessionCall;

G_DEFINE_TYPE (Pecm30SpeechSession, pecm30_speech_session, G_TYPE_OBJECT)

static guint fault_signal;
static void session_next (Pecm30SpeechSession *self);
static void session_selected_query (Pecm30SpeechSession *self);

static void
session_identity_clear (SessionIdentity *identity)
{
    g_free (identity->id);
    g_free (identity->path);
    g_free (identity->type);
    g_free (identity->class);
    *identity = (SessionIdentity) { 0 };
}

static void
source_clear (GSource **source)
{
    if (!*source)
        return;
    g_source_destroy (*source);
    g_source_unref (*source);
    *source = NULL;
}

static void
session_complete (Pecm30SpeechSession *self, const GError *error)
{
    GTask *task = g_steal_pointer (&self->task);

    source_clear (&self->deadline);
    source_clear (&self->cancellation);
    if (self->io_cancel)
        g_cancellable_cancel (self->io_cancel);
    g_clear_object (&self->io_cancel);
    g_clear_pointer (&self->sessions, g_variant_unref);
    if (!task)
        return;
    if (error)
        g_task_return_error (task, g_error_copy (error));
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
session_unwatch (Pecm30SpeechSession *self)
{
    for (guint index = 0; index < G_N_ELEMENTS (self->subscriptions); index++) {
        if (self->subscriptions[index])
            g_dbus_connection_signal_unsubscribe (self->bus, self->subscriptions[index]);
        self->subscriptions[index] = 0;
    }
}

static void
session_files_close (Pecm30SpeechSession *self)
{
    if (self->runtime >= 0) {
        close (self->runtime);
        self->runtime = -1;
    }
    if (self->runtime_root >= 0) {
        close (self->runtime_root);
        self->runtime_root = -1;
    }
}

static void
session_fault (Pecm30SpeechSession *self, const GError *error)
{
    g_autoptr(Pecm30SpeechSession) keep_alive = g_object_ref (self);
    gboolean first = !self->failure;

    if (self->disposed)
        return;
    if (first)
        self->failure = g_error_copy (error);
    self->mode = SESSION_FAULTED;
    session_files_close (self);
    session_unwatch (self);
    session_complete (self, error);
    if (first)
        g_signal_emit (self, fault_signal, 0, error);
}

static gboolean
session_error (GError **error, GIOErrorEnum code, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, code, message);
    return FALSE;
}

static gboolean
session_errno (GError **error, const gchar *operation)
{
    int saved = errno;

    g_set_error (error, G_IO_ERROR, g_io_error_from_errno (saved), "%s: %s", operation, g_strerror (saved));
    return FALSE;
}

static SessionCall *
session_call_new (Pecm30SpeechSession *self)
{
    SessionCall *call = g_new0 (SessionCall, 1);

    call->self = g_object_ref (self);
    call->serial = self->serial;
    return call;
}

static void
session_call_free (SessionCall *call)
{
    g_object_unref (call->self);
    g_free (call->id);
    g_free (call->path);
    g_free (call);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (SessionCall, session_call_free)

static gboolean
session_current (SessionCall *call)
{
    return !call->self->disposed && call->self->task && call->serial == call->self->serial;
}

static void
session_call (Pecm30SpeechSession *self, const gchar *destination, const gchar *path, const gchar *interface,
               const gchar *method, GVariant *arguments, const GVariantType *type,
               GAsyncReadyCallback callback, SessionCall *call)
{
    g_main_context_push_thread_default (self->context);
    g_dbus_connection_call (self->bus, destination, path, interface, method, arguments, type,
        G_DBUS_CALL_FLAGS_NO_AUTO_START, self->timeout_ms, self->io_cancel, callback, call ? call : session_call_new (self));
    g_main_context_pop_thread_default (self->context);
}

static gboolean
metadata_same (const struct stat *first, const struct stat *second)
{
    return first->st_dev == second->st_dev && first->st_ino == second->st_ino && first->st_mode == second->st_mode &&
        first->st_uid == second->st_uid && first->st_gid == second->st_gid;
}

static gboolean
session_files (Pecm30SpeechSession *self, gboolean initial, GError **error)
{
    struct stat root, runtime, named_root, named_runtime;
    gchar uid[32];

    g_snprintf (uid, sizeof (uid), "%u", self->identity.uid);
    if (initial) {
        self->runtime_root = open (SESSION_RUNTIME, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (self->runtime_root < 0)
            return session_errno (error, "Open trusted runtime parent");
        self->runtime = openat (self->runtime_root, uid, O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (self->runtime < 0)
            return session_errno (error, "Open selected session runtime directory");
    }
    if (self->runtime_root < 0 || self->runtime < 0)
        return session_error (error, G_IO_ERROR_CLOSED, "Session runtime identity is unavailable");
    if (fstat (self->runtime_root, &root) < 0 || fstat (self->runtime, &runtime) < 0 ||
        lstat (SESSION_RUNTIME, &named_root) < 0 || fstatat (self->runtime_root, uid, &named_runtime, AT_SYMLINK_NOFOLLOW) < 0)
        return session_errno (error, "Read selected session runtime identity");
    if (!S_ISDIR (root.st_mode) || root.st_uid || (root.st_mode & 0022) || !metadata_same (&root, &named_root) ||
        !S_ISDIR (runtime.st_mode) || runtime.st_uid != self->identity.uid || (runtime.st_mode & 07777) != 0700 ||
        !metadata_same (&runtime, &named_runtime))
        return session_error (error, G_IO_ERROR_INVALID_DATA, "Selected session runtime directory has unsafe identity/policy");
    if (initial) {
        self->root_identity = root;
        self->runtime_identity = runtime;
    } else if (!metadata_same (&root, &self->root_identity) || !metadata_same (&runtime, &self->runtime_identity)) {
        return session_error (error, G_IO_ERROR_CLOSED, "Selected session runtime directory inode changed");
    }
    return TRUE;
}

static gboolean
session_properties (GVariant *properties, const gchar *id, const gchar *path, guint32 expected_uid,
                     SessionIdentity *identity, gboolean *eligible, GError **error)
{
    const gchar *actual_id, *user_path, *seat, *seat_path, *type, *class, *state;
    guint32 uid, leader;
    guint64 started;
    gboolean active, remote;

    *eligible = FALSE;
    if (!g_variant_lookup (properties, "Id", "&s", &actual_id) ||
        !g_variant_lookup (properties, "User", "(u&o)", &uid, &user_path) ||
        !g_variant_lookup (properties, "Seat", "(&s&o)", &seat, &seat_path) ||
        !g_variant_lookup (properties, "Type", "&s", &type) || !g_variant_lookup (properties, "Class", "&s", &class) ||
        !g_variant_lookup (properties, "State", "&s", &state) || !g_variant_lookup (properties, "Active", "b", &active) ||
        !g_variant_lookup (properties, "Remote", "b", &remote) || !g_variant_lookup (properties, "Leader", "u", &leader) ||
        !g_variant_lookup (properties, "TimestampMonotonic", "t", &started) ||
        g_strcmp0 (id, actual_id) || uid != expected_uid || g_strcmp0 (seat, "seat0") || g_strcmp0 (seat_path, SESSION_SEAT))
        return session_error (error, G_IO_ERROR_INVALID_DATA, "logind session properties do not match the enumerated identity");
    if (!active || remote || g_strcmp0 (state, "active") ||
        (g_strcmp0 (type, "wayland") && g_strcmp0 (type, "x11")) ||
        (g_strcmp0 (class, "user") && g_strcmp0 (class, "user-early") && g_strcmp0 (class, "user-light")))
        return TRUE;
    if (!leader || !started)
        return session_error (error, G_IO_ERROR_INVALID_DATA, "Active graphical session has no lifetime identity");
    *identity = (SessionIdentity) { .id = g_strdup (id), .path = g_strdup (path), .type = g_strdup (type),
                                  .class = g_strdup (class), .uid = uid, .leader = leader, .started = started };
    *eligible = TRUE;
    return TRUE;
}

static gboolean
identity_same (const SessionIdentity *first, const SessionIdentity *second)
{
    return !g_strcmp0 (first->id, second->id) && !g_strcmp0 (first->path, second->path) &&
        !g_strcmp0 (first->type, second->type) && !g_strcmp0 (first->class, second->class) &&
        first->uid == second->uid && first->leader == second->leader && first->started == second->started;
}

static gboolean
critical_property (const gchar *key, gboolean seat)
{
    const gchar *properties[] = { "Id", "User", "Seat", "Type", "Class", "State", "Active", "Remote", "Leader", "TimestampMonotonic", NULL };

    if (seat)
        return !g_strcmp0 (key, "ActiveSession");
    return g_strv_contains (properties, key);
}

static void
session_changed (GDBusConnection *bus, const gchar *sender, const gchar *path, const gchar *interface,
                  const gchar *signal, GVariant *arguments, gpointer user_data)
{
    Pecm30SpeechSession *self = user_data;
    g_autoptr(GError) error = NULL;
    gboolean changed = FALSE;
    const GVariantType *expected;

    if (self->disposed || self->mode == SESSION_FAULTED)
        return;
    expected = !g_strcmp0 (signal, "NameOwnerChanged") ? G_VARIANT_TYPE ("(sss)") :
        !g_strcmp0 (signal, "SessionRemoved") ? G_VARIANT_TYPE ("(so)") : G_VARIANT_TYPE ("(sa{sv}as)");
    if (!g_variant_is_of_type (arguments, expected)) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Session authority emitted an invalid change notification");
        session_fault (self, error);
        return;
    }
    if (!g_strcmp0 (signal, "NameOwnerChanged")) {
        const gchar *name, *previous, *current;

        g_variant_get (arguments, "(&s&s&s)", &name, &previous, &current);
        changed = self->authority && !g_strcmp0 (previous, self->authority) && g_strcmp0 (current, self->authority);
    } else if (!g_strcmp0 (signal, "SessionRemoved")) {
        const gchar *id, *object;

        g_variant_get (arguments, "(&s&o)", &id, &object);
        changed = self->identity.path && (!g_strcmp0 (id, self->identity.id) || !g_strcmp0 (object, self->identity.path));
    } else if (g_variant_is_of_type (arguments, G_VARIANT_TYPE ("(sa{sv}as)"))) {
        const gchar *properties_interface, *key;
        g_autoptr(GVariant) values = NULL, invalidated = NULL;
        g_autoptr(GVariant) value = NULL;
        GVariantIter entries;
        gboolean seat = !g_strcmp0 (path, SESSION_SEAT);

        g_variant_get (arguments, "(&s@a{sv}@as)", &properties_interface, &values, &invalidated);
        if (g_strcmp0 (properties_interface, seat ? "org.freedesktop.login1.Seat" : SESSION_INTERFACE))
            return;
        g_variant_iter_init (&entries, values);
        while (g_variant_iter_next (&entries, "{&sv}", &key, &value)) {
            changed |= critical_property (key, seat);
            g_clear_pointer (&value, g_variant_unref);
        }
        g_variant_iter_init (&entries, invalidated);
        while (g_variant_iter_next (&entries, "&s", &key))
            changed |= critical_property (key, seat);
    }
    if (changed) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Selected graphical session authority or lifetime changed");
        session_fault (self, error);
    }
}

static void
session_watch_selected (Pecm30SpeechSession *self)
{
    g_main_context_push_thread_default (self->context);
    self->subscriptions[1] = g_dbus_connection_signal_subscribe (self->bus, self->authority, SESSION_PROPERTIES,
        "PropertiesChanged", self->identity.path, NULL, G_DBUS_SIGNAL_FLAGS_NONE, session_changed, self, NULL);
    self->subscriptions[2] = g_dbus_connection_signal_subscribe (self->bus, self->authority, SESSION_PROPERTIES,
        "PropertiesChanged", SESSION_SEAT, NULL, G_DBUS_SIGNAL_FLAGS_NONE, session_changed, self, NULL);
    self->subscriptions[3] = g_dbus_connection_signal_subscribe (self->bus, self->authority, "org.freedesktop.login1.Manager",
        "SessionRemoved", SESSION_MANAGER, NULL, G_DBUS_SIGNAL_FLAGS_NONE, session_changed, self, NULL);
    g_main_context_pop_thread_default (self->context);
}

static void
authority_final (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(SessionCall) call = user_data;
    Pecm30SpeechSession *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    const gchar *owner = NULL;

    if (!session_current (call))
        return;
    if (reply)
        g_variant_get (reply, "(&s)", &owner);
    if (!error && g_strcmp0 (owner, self->authority))
        session_error (&error, G_IO_ERROR_CLOSED, "logind authority changed during session validation");
    if (!error)
        session_files (self, FALSE, &error);
    if (error) {
        session_fault (self, error);
        return;
    }
    self->mode = SESSION_READY;
    session_complete (self, NULL);
}

static void
seat_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(SessionCall) call = user_data;
    Pecm30SpeechSession *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    g_autoptr(GVariant) value = NULL;
    const gchar *id = NULL, *path = NULL;

    if (!session_current (call))
        return;
    if (reply) {
        g_variant_get (reply, "(@v)", &value);
        g_autoptr(GVariant) tuple = g_variant_get_variant (value);

        if (g_variant_is_of_type (tuple, G_VARIANT_TYPE ("(so)")))
            g_variant_get (tuple, "(&s&o)", &id, &path);
        if (!id || g_strcmp0 (id, self->identity.id) || g_strcmp0 (path, self->identity.path))
            session_error (&error, G_IO_ERROR_CLOSED, "seat0 no longer selects the discovered graphical session");
    }
    if (!error)
        session_files (self, self->mode == SESSION_RESOLVING, &error);
    if (error) {
        session_fault (self, error);
        return;
    }
    session_call (self, SESSION_BUS_NAME, SESSION_BUS_PATH, SESSION_BUS_NAME, "GetNameOwner",
        g_variant_new ("(s)", SESSION_AUTHORITY), G_VARIANT_TYPE ("(s)"), authority_final, NULL);
}

static void
selected_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(SessionCall) call = user_data;
    Pecm30SpeechSession *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    g_autoptr(GVariant) properties = NULL;
    SessionIdentity identity = { 0 };
    gboolean eligible = FALSE;

    if (!session_current (call))
        return;
    if (reply)
        g_variant_get (reply, "(@a{sv})", &properties);
    if (!error && session_properties (properties, self->identity.id, self->identity.path, self->identity.uid,
                                      &identity, &eligible, &error) && (!eligible || !identity_same (&identity, &self->identity)))
        session_error (&error, G_IO_ERROR_CLOSED, "Graphical session lifetime changed during selection");
    session_identity_clear (&identity);
    if (error) {
        session_fault (self, error);
        return;
    }
    session_call (self, self->authority, SESSION_SEAT, SESSION_PROPERTIES, "Get",
        g_variant_new ("(ss)", "org.freedesktop.login1.Seat", "ActiveSession"), G_VARIANT_TYPE ("(v)"), seat_done, NULL);
}

static void
session_selected_query (Pecm30SpeechSession *self)
{
    session_call (self, self->authority, self->identity.path, SESSION_PROPERTIES, "GetAll",
        g_variant_new ("(s)", SESSION_INTERFACE), G_VARIANT_TYPE ("(a{sv})"), selected_done, NULL);
}

static void
candidate_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(SessionCall) call = user_data;
    Pecm30SpeechSession *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    g_autoptr(GVariant) properties = NULL;
    SessionIdentity identity = { 0 };
    gboolean eligible = FALSE;

    if (!session_current (call))
        return;
    if (reply)
        g_variant_get (reply, "(@a{sv})", &properties);
    if (!error)
        session_properties (properties, call->id, call->path, call->uid, &identity, &eligible, &error);
    if (!error && eligible) {
        if (self->identity.path) {
            session_error (&error, G_IO_ERROR_BUSY, "More than one active local graphical session matches seat0");
        } else {
            self->identity = identity;
            identity = (SessionIdentity) { 0 };
            session_watch_selected (self);
        }
    }
    session_identity_clear (&identity);
    if (error) {
        session_fault (self, error);
        return;
    }
    session_next (self);
}

static void
session_next (Pecm30SpeechSession *self)
{
    while (self->cursor < g_variant_n_children (self->sessions)) {
        const gchar *id, *user, *seat, *path;
        guint32 uid;

        g_variant_get_child (self->sessions, self->cursor++, "(&su&s&s&o)", &id, &uid, &user, &seat, &path);
        if (g_strcmp0 (seat, "seat0"))
            continue;
        if (!*id || strlen (id) > 64 || !*user || uid == G_MAXUINT32) {
            g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid seat0 session enumeration entry");

            session_fault (self, error);
            return;
        }
        SessionCall *call = session_call_new (self);

        call->id = g_strdup (id);
        call->path = g_strdup (path);
        call->uid = uid;
        session_call (self, self->authority, path, SESSION_PROPERTIES, "GetAll", g_variant_new ("(s)", SESSION_INTERFACE),
            G_VARIANT_TYPE ("(a{sv})"), candidate_done, call);
        return;
    }
    if (!self->identity.path) {
        g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "No active local graphical session on seat0");

        session_fault (self, error);
        return;
    }
    session_selected_query (self);
}

static void
listed (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(SessionCall) call = user_data;
    Pecm30SpeechSession *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);

    if (!session_current (call))
        return;
    if (reply) {
        g_variant_get (reply, "(@a(susso))", &self->sessions);
        if (g_variant_n_children (self->sessions) > SESSION_MAX_ENTRIES)
            session_error (&error, G_IO_ERROR_INVALID_DATA, "logind session enumeration exceeded its bound");
    }
    if (error) {
        session_fault (self, error);
        return;
    }
    session_next (self);
}

static void
authority_uid_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(SessionCall) call = user_data;
    Pecm30SpeechSession *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    guint32 uid = G_MAXUINT32;

    if (!session_current (call))
        return;
    if (reply)
        g_variant_get (reply, "(u)", &uid);
    if (!error && uid)
        session_error (&error, G_IO_ERROR_PERMISSION_DENIED, "logind name is not owned by a root peer on the supplied system bus");
    if (error) {
        session_fault (self, error);
        return;
    }
    if (self->mode == SESSION_CHECKING)
        session_selected_query (self);
    else
        session_call (self, self->authority, SESSION_MANAGER, "org.freedesktop.login1.Manager", "ListSessions", NULL,
            G_VARIANT_TYPE ("(a(susso))"), listed, NULL);
}

static void
authority_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(SessionCall) call = user_data;
    Pecm30SpeechSession *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    const gchar *owner = NULL;

    if (!session_current (call))
        return;
    if (reply)
        g_variant_get (reply, "(&s)", &owner);
    if (!error && (!g_dbus_is_unique_name (owner) || (self->authority && g_strcmp0 (owner, self->authority))))
        session_error (&error, G_IO_ERROR_CLOSED, "logind authority changed or is not a unique peer");
    if (error) {
        session_fault (self, error);
        return;
    }
    if (!self->authority)
        self->authority = g_strdup (owner);
    session_call (self, SESSION_BUS_NAME, SESSION_BUS_PATH, SESSION_BUS_NAME, "GetConnectionUnixUser",
        g_variant_new ("(s)", self->authority), G_VARIANT_TYPE ("(u)"), authority_uid_done, NULL);
}

static gboolean
operation_expired (gpointer user_data)
{
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Graphical session identity validation timed out");

    session_fault (user_data, error);
    return G_SOURCE_REMOVE;
}

static gboolean
operation_cancelled (GCancellable *cancellable, gpointer user_data)
{
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Graphical session identity validation cancelled");

    session_fault (user_data, error);
    return G_SOURCE_REMOVE;
}

static void
session_begin (Pecm30SpeechSession *self, GCancellable *cancellable, GAsyncReadyCallback callback,
                gpointer user_data, gboolean resolving)
{
    GTask *task;

    if (self->thread != g_thread_self ()) {
        task = g_task_new (self, cancellable, callback, user_data);
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "Session identity belongs to another thread");
        g_object_unref (task);
        return;
    }
    g_main_context_push_thread_default (self->context);
    task = g_task_new (self, cancellable, callback, user_data);
    g_main_context_pop_thread_default (self->context);
    g_task_set_check_cancellable (task, FALSE);
    if (self->disposed || self->task || (resolving ? self->mode != SESSION_NEW : self->mode != SESSION_READY)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_BUSY, "Session identity operation is not valid in this state");
        g_object_unref (task);
        return;
    }
    if (cancellable && g_cancellable_is_cancelled (cancellable)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Session identity operation was already cancelled");
        g_object_unref (task);
        return;
    }
    self->task = task;
    self->serial++;
    self->mode = resolving ? SESSION_RESOLVING : SESSION_CHECKING;
    self->io_cancel = g_cancellable_new ();
    self->deadline = g_timeout_source_new (self->timeout_ms);
    g_source_set_callback (self->deadline, operation_expired, self, NULL);
    g_source_attach (self->deadline, self->context);
    if (cancellable) {
        self->cancellation = g_cancellable_source_new (cancellable);
        g_source_set_callback (self->cancellation, G_SOURCE_FUNC (operation_cancelled), self, NULL);
        g_source_attach (self->cancellation, self->context);
    }
    if (resolving) {
        g_main_context_push_thread_default (self->context);
        self->subscriptions[0] = g_dbus_connection_signal_subscribe (self->bus, SESSION_BUS_NAME, SESSION_BUS_NAME,
            "NameOwnerChanged", SESSION_BUS_PATH, SESSION_AUTHORITY, G_DBUS_SIGNAL_FLAGS_NONE, session_changed, self, NULL);
        g_main_context_pop_thread_default (self->context);
    }
    session_call (self, SESSION_BUS_NAME, SESSION_BUS_PATH, SESSION_BUS_NAME, "GetNameOwner",
        g_variant_new ("(s)", SESSION_AUTHORITY), G_VARIANT_TYPE ("(s)"), authority_done, NULL);
}

static gboolean
closed_dispatch (gpointer user_data)
{
    Pecm30SpeechSession *self = user_data;
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "System bus for graphical session validation closed");

    if (self->mode != SESSION_NEW)
        session_fault (self, error);
    return G_SOURCE_REMOVE;
}

static void
bus_closed (GDBusConnection *bus, gboolean remote, GError *reason, gpointer user_data)
{
    Pecm30SpeechSession *self = user_data;
    GSource *source = g_idle_source_new ();

    g_source_set_callback (source, closed_dispatch, g_object_ref (self), g_object_unref);
    g_source_attach (source, self->context);
    g_source_unref (source);
}

Pecm30SpeechSession *
pecm30_speech_session_new (GDBusConnection *system_bus, guint timeout_ms, GError **error)
{
    Pecm30SpeechSession *self;

    if (!G_IS_DBUS_CONNECTION (system_bus) || g_dbus_connection_is_closed (system_bus) ||
        !(g_dbus_connection_get_flags (system_bus) & G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION) ||
        timeout_ms < 100 || timeout_ms > 30000) {
        session_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Session identity requires the caller's connected system bus and bounded timeout");
        return NULL;
    }
    self = g_object_new (PECM30_TYPE_SPEECH_SESSION, NULL);
    self->bus = g_object_ref (system_bus);
    self->timeout_ms = timeout_ms;
    g_signal_connect_object (self->bus, "closed", G_CALLBACK (bus_closed), self, 0);
    return self;
}

void
pecm30_speech_session_resolve (Pecm30SpeechSession *self, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
    session_begin (self, cancellable, callback, user_data, TRUE);
}

void
pecm30_speech_session_check (Pecm30SpeechSession *self, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
    session_begin (self, cancellable, callback, user_data, FALSE);
}

gboolean
pecm30_speech_session_finish (Pecm30SpeechSession *self, GAsyncResult *result, GError **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

gboolean
pecm30_speech_session_dup_runtime (Pecm30SpeechSession *self, int *descriptor, guint32 *uid, GError **error)
{
    g_autoptr(GError) failure = NULL;
    int duplicate;

    if (descriptor)
        *descriptor = -1;
    if (uid)
        *uid = G_MAXUINT32;
    if (self->thread != g_thread_self () || self->disposed || self->mode != SESSION_READY || self->task || !descriptor || !uid)
        return session_error (error, G_IO_ERROR_CLOSED, "Validated session runtime is not available in this owner/state");
    if (!session_files (self, FALSE, &failure)) {
        session_fault (self, failure);
        g_propagate_error (error, g_steal_pointer (&failure));
        return FALSE;
    }
    duplicate = fcntl (self->runtime, F_DUPFD_CLOEXEC, 3);
    if (duplicate < 0)
        return session_errno (error, "Duplicate selected session runtime directory");
    *descriptor = duplicate;
    *uid = self->identity.uid;
    return TRUE;
}

GVariant *
pecm30_speech_session_snapshot (Pecm30SpeechSession *self)
{
    const gchar *modes[] = { "new", "resolving", "checking", "ready", "faulted" };
    GVariantBuilder status;

    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&status, "{sv}", "state", g_variant_new_string (self->disposed ? "disposed" : modes[self->mode]));
    g_variant_builder_add (&status, "{sv}", "session-id", g_variant_new_string (self->identity.id ? self->identity.id : ""));
    g_variant_builder_add (&status, "{sv}", "uid", g_variant_new_uint32 (self->identity.uid));
    g_variant_builder_add (&status, "{sv}", "leader", g_variant_new_uint32 (self->identity.leader));
    g_variant_builder_add (&status, "{sv}", "started-monotonic", g_variant_new_uint64 (self->identity.started));
    g_variant_builder_add (&status, "{sv}", "runtime-validated", g_variant_new_boolean (!self->disposed && self->mode == SESSION_READY));
    g_variant_builder_add (&status, "{sv}", "socket-validated", g_variant_new_boolean (FALSE));
    g_variant_builder_add (&status, "{sv}", "transport-authenticated", g_variant_new_boolean (FALSE));
    g_variant_builder_add (&status, "{sv}", "audio-ready", g_variant_new_boolean (FALSE));
    return g_variant_ref_sink (g_variant_builder_end (&status));
}

gboolean
pecm30_speech_session_matches_owner (Pecm30SpeechSession *self, GMainContext *context)
{
    return self->thread == g_thread_self () && self->context == context;
}

static void
pecm30_speech_session_dispose (GObject *object)
{
    Pecm30SpeechSession *self = PECM30_SPEECH_SESSION (object);
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Graphical session identity disposed");

    self->disposed = TRUE;
    session_complete (self, error);
    if (self->bus) {
        session_unwatch (self);
        g_signal_handlers_disconnect_by_data (self->bus, self);
    }
    session_files_close (self);
    g_clear_object (&self->bus);
    G_OBJECT_CLASS (pecm30_speech_session_parent_class)->dispose (object);
}

static void
pecm30_speech_session_finalize (GObject *object)
{
    Pecm30SpeechSession *self = PECM30_SPEECH_SESSION (object);

    g_main_context_unref (self->context);
    g_thread_unref (self->thread);
    g_clear_error (&self->failure);
    g_free (self->authority);
    session_identity_clear (&self->identity);
    G_OBJECT_CLASS (pecm30_speech_session_parent_class)->finalize (object);
}

static void
pecm30_speech_session_class_init (Pecm30SpeechSessionClass *klass)
{
    GObjectClass *object = G_OBJECT_CLASS (klass);

    object->dispose = pecm30_speech_session_dispose;
    object->finalize = pecm30_speech_session_finalize;
    fault_signal = g_signal_new ("fault", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_ERROR);
}

static void
pecm30_speech_session_init (Pecm30SpeechSession *self)
{
    self->context = g_main_context_ref_thread_default ();
    self->thread = g_thread_ref (g_thread_self ());
    self->runtime_root = self->runtime = -1;
}

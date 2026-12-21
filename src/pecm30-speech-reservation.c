#include "pecm30-speech-reservation.h"
#include "pecm30-speech-bus.h"
#include "pecm30-speech-media-protocol.h"

#include <unistd.h>

#define RESERVE_INTERFACE "org.freedesktop.ReserveDevice1"
#define BUS_NAME "org.freedesktop.DBus"
#define BUS_PATH "/org/freedesktop/DBus"
#define USER_MANAGER "org.freedesktop.systemd1"
#define USER_MANAGER_PATH "/org/freedesktop/systemd1"
#define USER_MANAGER_INTERFACE "org.freedesktop.systemd1.Manager"
#define USER_UNIT "org.freedesktop.systemd1.Unit"
#define USER_SERVICE "org.freedesktop.systemd1.Service"

typedef enum { GATE_NONE, GATE_OWNER, GATE_UID, GATE_PID, GATE_MANAGER, GATE_MANAGER_UID, GATE_UNIT,
               GATE_UNIT_STATE, GATE_SERVICE, GATE_STATUS, GATE_SERVICE_AGAIN, GATE_UNIT_STATE_AGAIN,
               GATE_UNIT_AGAIN, GATE_MANAGER_AGAIN, GATE_OWNER_AGAIN } ReservationGateStep;

typedef enum { RESERVATION_NEW, RESERVATION_ACQUIRING, RESERVATION_VERIFYING, RESERVATION_HELD,
               RESERVATION_RELEASING, RESERVATION_RELEASED, RESERVATION_FAULTED } ReservationMode;
typedef enum { SESSION_OPEN, SESSION_HELLO, SESSION_NAME, SESSION_VERIFY, SESSION_DELIVER } ReservationSessionStep;

struct _Pecm30SpeechReservation {
    GObject parent;
    GWeakRef owner;
    GThread *thread;
    GMainContext *context;
    Pecm30SpeechScope scope;
    Pecm30SpeechReservationValidate validate;
    gchar *address;
    gchar *name;
    gchar *path;
    gchar *peer;
    GDBusConnection *bus;
    Pecm30SpeechSession *session;
    GSocketConnection *stream;
    gchar *helper;
    guint32 user_uid;
    gboolean authenticated;
    GTask *task;
    GCancellable *io_cancel;
    GSource *deadline;
    GSource *cancellation;
    guint subscriptions[2];
    guint registration;
    guint64 serial;
    gint64 expires_at;
    ReservationMode mode;
    gboolean delivered;
    gboolean held;
    gboolean peer_requested;
    gboolean peer_pending;
    gboolean disposed;
    gboolean gate_enabled, gate_done, gate_running, gate_verified, gate_clear;
    gchar *gate_owner, *gate_manager, *gate_unit;
    guint32 gate_pid;
    guint64 gate_generation;
    guint gate_subscriptions[3];
    int card;
    GError *failure;
};

typedef struct {
    Pecm30SpeechReservation *self;
    guint64 serial;
    ReservationSessionStep step;
    ReservationGateStep gate_step;
} ReservationCall;

typedef struct {
    int runtime;
    guint32 uid;
    guint timeout_ms;
    gchar *helper;
} ReservationWorker;

G_DEFINE_TYPE (Pecm30SpeechReservation, pecm30_speech_reservation, G_TYPE_OBJECT)

static guint fault_signal;
static GDBusNodeInfo *reservation_interface;
static void reservation_verify (Pecm30SpeechReservation *self);
static void reservation_deliver (Pecm30SpeechReservation *self);
static void reservation_register (Pecm30SpeechReservation *self);
static void reservation_open (Pecm30SpeechReservation *self);
static void reservation_hello (Pecm30SpeechReservation *self);
static void reservation_session_check (Pecm30SpeechReservation *self, ReservationSessionStep step);
static void reservation_gate_query (Pecm30SpeechReservation *self, ReservationGateStep step);
static void reservation_gate_subscribe (Pecm30SpeechReservation *self);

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
reservation_complete (Pecm30SpeechReservation *self, const GError *error)
{
    GTask *task = g_steal_pointer (&self->task);

    source_clear (&self->deadline);
    source_clear (&self->cancellation);
    if (self->io_cancel)
        g_cancellable_cancel (self->io_cancel);
    g_clear_object (&self->io_cancel);
    if (!task)
        return;
    if (error)
        g_task_return_error (task, g_error_copy (error));
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
reservation_disconnect (Pecm30SpeechReservation *self)
{
    if (self->stream) {
        g_socket_shutdown (g_socket_connection_get_socket (self->stream), TRUE, TRUE, NULL);
        g_clear_object (&self->stream);
    }
    if (!self->bus)
        return;
    for (guint index = 0; index < G_N_ELEMENTS (self->subscriptions); index++) {
        if (self->subscriptions[index])
            g_dbus_connection_signal_unsubscribe (self->bus, self->subscriptions[index]);
        self->subscriptions[index] = 0;
    }
    for (guint index = 0; index < G_N_ELEMENTS (self->gate_subscriptions); index++) {
        if (self->gate_subscriptions[index])
            g_dbus_connection_signal_unsubscribe (self->bus, self->gate_subscriptions[index]);
        self->gate_subscriptions[index] = 0;
    }
    self->gate_verified = FALSE;
    if (self->registration) {
        g_dbus_connection_unregister_object (self->bus, self->registration);
        self->registration = 0;
    }
    g_signal_handlers_disconnect_by_data (self->bus, self);
    if (!g_dbus_connection_is_closed (self->bus))
        g_dbus_connection_close (self->bus, NULL, NULL, NULL);
    g_clear_object (&self->bus);
    self->held = FALSE;
}

static void
reservation_fault (Pecm30SpeechReservation *self, const GError *error)
{
    g_autoptr(Pecm30SpeechReservation) keep_alive = g_object_ref (self);
    gboolean first = !self->failure;

    if (self->disposed)
        return;
    if (first)
        self->failure = g_error_copy (error);
    self->mode = RESERVATION_FAULTED;
    self->gate_verified = FALSE;
    if (!self->delivered)
        reservation_disconnect (self);
    reservation_complete (self, error);
    if (first)
        g_signal_emit (self, fault_signal, 0, error);
}

static gboolean
reservation_validate (Pecm30SpeechReservation *self, GError **error)
{
    g_autoptr(GObject) owner = g_weak_ref_get (&self->owner);

    if (!owner || !self->validate (owner, &self->scope, error) || (error && *error)) {
        if (error && !*error)
            g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech reservation physical provider is stale");
        return FALSE;
    }
    if (self->disposed || !self->task) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech reservation was disposed or invalidated during validation");
        return FALSE;
    }
    if (self->bus && g_dbus_connection_is_closed (self->bus)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech reservation bus closed before validation");
        return FALSE;
    }
    if (self->session) {
        int runtime = -1;
        guint32 uid;

        if (!pecm30_speech_session_matches_owner (self->session, self->context) ||
            !pecm30_speech_session_dup_runtime (self->session, &runtime, &uid, error)) {
            if (error && !*error)
                g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech reservation graphical session is unavailable");
            return FALSE;
        }
        close (runtime);
        if (self->user_uid != G_MAXUINT32 && uid != self->user_uid) {
            g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech reservation graphical UID changed");
            return FALSE;
        }
    }
    return TRUE;
}

static ReservationCall *
reservation_call_new (Pecm30SpeechReservation *self)
{
    ReservationCall *call = g_new0 (ReservationCall, 1);

    call->self = g_object_ref (self);
    call->serial = self->serial;
    return call;
}

static void
reservation_call_free (ReservationCall *call)
{
    g_object_unref (call->self);
    g_free (call);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ReservationCall, reservation_call_free)

static gboolean
reservation_current (ReservationCall *call)
{
    Pecm30SpeechReservation *self = call->self;
    g_autoptr(GError) error = NULL;

    if (self->disposed || !self->task || call->serial != self->serial)
        return FALSE;
    if (g_cancellable_is_cancelled (g_task_get_cancellable (self->task)))
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Speech reservation caller cancelled");
    else if (g_get_monotonic_time () >= self->expires_at)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Speech reservation deadline expired before callback");
    if (error) {
        reservation_fault (self, error);
        return FALSE;
    }
    return TRUE;
}

static void
reservation_call (Pecm30SpeechReservation *self, const gchar *destination, const gchar *path,
                   const gchar *interface, const gchar *method, GVariant *arguments,
                   const GVariantType *reply, GAsyncReadyCallback callback)
{
    ReservationCall *call = reservation_call_new (self);
    g_autoptr(GVariant) parameters = arguments ? g_variant_ref_sink (arguments) : NULL;
    gint64 remaining;

    if (!reservation_current (call)) {
        reservation_call_free (call);
        return;
    }
    remaining = self->expires_at - g_get_monotonic_time ();
    g_main_context_push_thread_default (self->context);
    g_dbus_connection_call (self->bus, destination, path, interface, method, parameters, reply,
                            G_DBUS_CALL_FLAGS_NO_AUTO_START, (gint) MAX (1, MIN ((remaining + 999) / 1000, 30000)),
                            self->io_cancel, callback, call);
    g_main_context_pop_thread_default (self->context);
}

static void
reservation_verified (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ReservationCall) call = user_data;
    Pecm30SpeechReservation *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    const gchar *owner = NULL;

    if (!reservation_current (call))
        return;
    if (reply)
        g_variant_get (reply, "(&s)", &owner);
    if (!error && g_strcmp0 (owner, g_dbus_connection_get_unique_name (self->bus)))
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_BUSY, "Speech reservation is not owned by this private connection");
    if (!error)
        reservation_validate (self, &error);
    if (error) {
        reservation_fault (self, error);
        return;
    }
    if (self->session)
        reservation_session_check (self, SESSION_DELIVER);
    else
        reservation_deliver (self);
}

static void
reservation_deliver (Pecm30SpeechReservation *self)
{
    if (!self->bus || g_dbus_connection_is_closed (self->bus)) {
        g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech reservation bus closed before delivery");

        reservation_fault (self, error);
        return;
    }
    if (self->gate_enabled && !self->gate_done) {
        if (!self->gate_running) {
            self->gate_running = TRUE;
            reservation_gate_subscribe (self);
            reservation_gate_query (self, GATE_OWNER);
        }
        return;
    }
    self->mode = RESERVATION_HELD;
    self->held = self->delivered = TRUE;
    reservation_complete (self, NULL);
}

static void
reservation_verify (Pecm30SpeechReservation *self)
{
    self->mode = RESERVATION_VERIFYING;
    reservation_call (self, BUS_NAME, BUS_PATH, BUS_NAME, "GetNameOwner", g_variant_new ("(s)", self->name),
                       G_VARIANT_TYPE ("(s)"), reservation_verified);
}

static gboolean
gate_pin_name (gchar **pinned, const gchar *observed)
{
    if (!observed || !g_dbus_is_unique_name (observed) || (*pinned && g_strcmp0 (*pinned, observed)))
        return FALSE;
    if (!*pinned)
        *pinned = g_strdup (observed);
    return TRUE;
}

static gboolean
gate_unit_valid (GVariant *properties)
{
    const gchar *identity = NULL, *loaded = NULL, *active = NULL, *substate = NULL;

    return g_variant_lookup (properties, "Id", "&s", &identity) && !g_strcmp0 (identity, "wireplumber.service") &&
        g_variant_lookup (properties, "LoadState", "&s", &loaded) && !g_strcmp0 (loaded, "loaded") &&
        g_variant_lookup (properties, "ActiveState", "&s", &active) && !g_strcmp0 (active, "active") &&
        g_variant_lookup (properties, "SubState", "&s", &substate) && !g_strcmp0 (substate, "running");
}

static gboolean
gate_status_valid (Pecm30SpeechReservation *self, GVariant *properties)
{
    const gchar *policy = NULL, *directory = NULL, *identity = NULL;
    guint32 protocol;
    guint64 generation;
    gboolean bound = FALSE, ready = FALSE, clear = FALSE;
    g_autoptr(GVariant) cards = g_variant_lookup_value (properties, "cards", G_VARIANT_TYPE ("au"));
    guint32 card = G_MAXUINT32;

    if (cards && g_variant_n_children (cards) == 1)
        g_variant_get_child (cards, 0, "u", &card);
    if (!g_variant_lookup (properties, "protocol", "u", &protocol) || protocol != PECM30_MEDIA_GATE_PROTOCOL ||
        !g_variant_lookup (properties, "policy", "&s", &policy) || g_strcmp0 (policy, PECM30_MEDIA_GATE_POLICY) ||
        !g_variant_lookup (properties, "directory", "&s", &directory) || g_strcmp0 (directory, PECM30_MEDIA_GATE_DIRECTORY) ||
        !g_variant_lookup (properties, "card-id", "&s", &identity) || g_strcmp0 (identity, PECM30_MEDIA_GATE_CARD_ID) ||
        !g_variant_lookup (properties, "monitor-bound", "b", &bound) || !bound ||
        !g_variant_lookup (properties, "watch-ready", "b", &ready) || !ready ||
        !g_variant_lookup (properties, "allowed", "b", &clear) || (self->gate_clear && !clear) ||
        !g_variant_lookup (properties, "generation", "t", &generation) || !generation ||
        (self->gate_generation && self->gate_generation != generation) || card != (guint32) self->card)
        return FALSE;
    self->gate_generation = generation;
    return TRUE;
}

static void
reservation_gate_reply (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ReservationCall) call = user_data;
    Pecm30SpeechReservation *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    g_autoptr(GVariant) properties = NULL;
    const gchar *value = NULL;
    guint32 number = 0;
    gboolean valid = TRUE;

    if (!reservation_current (call))
        return;
    if (!error)
        reservation_validate (self, &error);
    if (!error && !reply)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Missing live speech media gate reply");
    if (!error) {
        switch (call->gate_step) {
        case GATE_OWNER: case GATE_OWNER_AGAIN:
            g_variant_get (reply, "(&s)", &value);
            valid = gate_pin_name (&self->gate_owner, value);
            break;
        case GATE_MANAGER: case GATE_MANAGER_AGAIN:
            g_variant_get (reply, "(&s)", &value);
            valid = gate_pin_name (&self->gate_manager, value);
            break;
        case GATE_UID: case GATE_MANAGER_UID:
            g_variant_get (reply, "(u)", &number);
            valid = number == self->user_uid;
            break;
        case GATE_PID:
            g_variant_get (reply, "(u)", &number);
            valid = number > 0 && (!self->gate_pid || self->gate_pid == number);
            if (valid)
                self->gate_pid = number;
            break;
        case GATE_UNIT: case GATE_UNIT_AGAIN:
            g_variant_get (reply, "(&o)", &value);
            valid = !self->gate_unit || !g_strcmp0 (self->gate_unit, value);
            if (valid && !self->gate_unit)
                self->gate_unit = g_strdup (value);
            break;
        case GATE_UNIT_STATE: case GATE_UNIT_STATE_AGAIN:
            g_variant_get (reply, "(@a{sv})", &properties);
            valid = gate_unit_valid (properties);
            break;
        case GATE_SERVICE: case GATE_SERVICE_AGAIN:
            g_variant_get (reply, "(@a{sv})", &properties);
            valid = g_variant_lookup (properties, "MainPID", "u", &number) && number == self->gate_pid;
            break;
        case GATE_STATUS:
            g_variant_get (reply, "(@a{sv})", &properties);
            valid = gate_status_valid (self, properties);
            break;
        default: valid = FALSE; break;
        }
        if (!valid)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "Live speech media gate owner, UID, WP MainPID, policy, generation, card or clear state did not match");
    }
    if (error) {
        reservation_fault (self, error);
        return;
    }
    if (call->gate_step == GATE_OWNER_AGAIN) {
        self->gate_done = self->gate_verified = TRUE;
        self->gate_running = FALSE;
        reservation_verify (self);
    } else
        reservation_gate_query (self, call->gate_step + 1);
}

static void
reservation_gate_query (Pecm30SpeechReservation *self, ReservationGateStep step)
{
    const gchar *destination = BUS_NAME, *path = BUS_PATH, *interface = BUS_NAME, *method = NULL;
    const GVariantType *type = G_VARIANT_TYPE ("(s)");
    g_autoptr(GVariant) arguments = NULL;
    ReservationCall *call = reservation_call_new (self);
    gint64 remaining;

    call->gate_step = step;
    switch (step) {
    case GATE_OWNER: case GATE_OWNER_AGAIN:
        method = "GetNameOwner"; arguments = g_variant_new ("(s)", PECM30_MEDIA_GATE_NAME); break;
    case GATE_UID: case GATE_MANAGER_UID: case GATE_PID:
        method = step == GATE_PID ? "GetConnectionUnixProcessID" : "GetConnectionUnixUser";
        arguments = g_variant_new ("(s)", step == GATE_MANAGER_UID ? self->gate_manager : self->gate_owner);
        type = G_VARIANT_TYPE ("(u)"); break;
    case GATE_MANAGER: case GATE_MANAGER_AGAIN:
        method = "GetNameOwner"; arguments = g_variant_new ("(s)", USER_MANAGER); break;
    case GATE_UNIT: case GATE_UNIT_AGAIN:
        destination = self->gate_manager; path = USER_MANAGER_PATH; interface = USER_MANAGER_INTERFACE;
        method = "GetUnit"; arguments = g_variant_new ("(s)", "wireplumber.service"); type = G_VARIANT_TYPE ("(o)"); break;
    case GATE_UNIT_STATE: case GATE_UNIT_STATE_AGAIN: case GATE_SERVICE: case GATE_SERVICE_AGAIN:
        destination = self->gate_manager; path = self->gate_unit; interface = "org.freedesktop.DBus.Properties";
        method = "GetAll"; arguments = g_variant_new ("(s)", step == GATE_SERVICE || step == GATE_SERVICE_AGAIN ? USER_SERVICE : USER_UNIT);
        type = G_VARIANT_TYPE ("(a{sv})"); break;
    case GATE_STATUS:
        destination = self->gate_owner; path = PECM30_MEDIA_GATE_PATH; interface = PECM30_MEDIA_GATE_INTERFACE;
        method = "GetStatus"; type = G_VARIANT_TYPE ("(a{sv})"); break;
    default: g_assert_not_reached ();
    }
    if (arguments)
        g_variant_ref_sink (arguments);
    if (!reservation_current (call)) {
        reservation_call_free (call);
        return;
    }
    remaining = self->expires_at - g_get_monotonic_time ();
    g_main_context_push_thread_default (self->context);
    g_dbus_connection_call (self->bus, destination, path, interface, method, arguments, type,
        G_DBUS_CALL_FLAGS_NO_AUTO_START, (gint) MAX (1, MIN ((remaining + 999) / 1000, 30000)),
        self->io_cancel, reservation_gate_reply, call);
    g_main_context_pop_thread_default (self->context);
}

static void
reservation_gate_changed (GDBusConnection *bus, const gchar *sender, const gchar *path, const gchar *interface,
                          const gchar *signal, GVariant *arguments, gpointer user_data)
{
    Pecm30SpeechReservation *self = user_data;
    gboolean relevant = FALSE;

    if (!self->gate_enabled || self->disposed || self->mode == RESERVATION_RELEASED || self->mode == RESERVATION_FAULTED)
        return;
    if (!g_strcmp0 (interface, BUS_NAME)) {
        const gchar *name, *before, *after;

        g_variant_get (arguments, "(&s&s&s)", &name, &before, &after);
        relevant = !g_strcmp0 (name, PECM30_MEDIA_GATE_NAME) || !g_strcmp0 (name, USER_MANAGER);
    } else if (!g_strcmp0 (interface, PECM30_MEDIA_GATE_INTERFACE))
        relevant = self->gate_owner && !g_strcmp0 (sender, self->gate_owner);
    else if (self->gate_manager && self->gate_unit && !g_strcmp0 (sender, self->gate_manager) && !g_strcmp0 (path, self->gate_unit)) {
        const gchar *changed_interface;
        const gchar *keys[] = {"MainPID", "Id", "LoadState", "ActiveState", "SubState"};
        g_autoptr(GVariant) properties = NULL;
        g_auto(GStrv) invalidated = NULL;

        if (!g_variant_is_of_type (arguments, G_VARIANT_TYPE ("(sa{sv}as)")))
            relevant = TRUE;
        else {
            g_variant_get (arguments, "(&s@a{sv}^as)", &changed_interface, &properties, &invalidated);
            if (!g_strcmp0 (changed_interface, USER_UNIT) || !g_strcmp0 (changed_interface, USER_SERVICE)) {
                for (guint index = 0; index < G_N_ELEMENTS (keys); index++) {
                    g_autoptr(GVariant) property = g_variant_lookup_value (properties, keys[index], NULL);

                    relevant |= property != NULL || g_strv_contains ((const gchar *const *) invalidated, keys[index]);
                }
            }
        }
    }
    if (relevant) {
        g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED,
            "Live speech media gate or wireplumber.service binding changed; the original reservation is retained");

        reservation_fault (self, error);
    }
}

static void
reservation_gate_subscribe (Pecm30SpeechReservation *self)
{
    if (self->gate_subscriptions[0])
        return;
    g_main_context_push_thread_default (self->context);
    self->gate_subscriptions[0] = g_dbus_connection_signal_subscribe (self->bus, BUS_NAME, BUS_NAME,
        "NameOwnerChanged", BUS_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE, reservation_gate_changed, self, NULL);
    self->gate_subscriptions[1] = g_dbus_connection_signal_subscribe (self->bus, NULL, PECM30_MEDIA_GATE_INTERFACE,
        "BindingChanged", PECM30_MEDIA_GATE_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE, reservation_gate_changed, self, NULL);
    self->gate_subscriptions[2] = g_dbus_connection_signal_subscribe (self->bus, NULL, "org.freedesktop.DBus.Properties",
        "PropertiesChanged", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE, reservation_gate_changed, self, NULL);
    g_main_context_pop_thread_default (self->context);
}

static void
peer_release_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ReservationCall) call = user_data;
    Pecm30SpeechReservation *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    gboolean accepted = FALSE;

    if (!reservation_current (call) || self->mode != RESERVATION_ACQUIRING)
        return;
    if (reply)
        g_variant_get (reply, "(b)", &accepted);
    if (!error && !accepted)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_BUSY, "Current audio owner declined the speech reservation");
    if (error)
        reservation_fault (self, error);
}

static void
peer_properties_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ReservationCall) call = user_data;
    Pecm30SpeechReservation *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    g_autoptr(GVariant) properties = NULL;
    gint32 priority;
    const gchar *application = NULL, *device = NULL;

    if (!reservation_current (call) || self->mode != RESERVATION_ACQUIRING)
        return;
    if (reply)
        g_variant_get (reply, "(@a{sv})", &properties);
    if (!error && (!g_variant_lookup (properties, "Priority", "i", &priority) ||
                   !g_variant_lookup (properties, "ApplicationName", "&s", &application) ||
                   !g_variant_lookup (properties, "ApplicationDeviceName", "&s", &device)))
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Current audio owner has invalid reservation properties");
    if (!error && priority == G_MAXINT32)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_BUSY, "Current audio owner has non-preemptible priority");
    if (!error)
        reservation_validate (self, &error);
    if (error) {
        reservation_fault (self, error);
        return;
    }
    self->peer_requested = TRUE;
    reservation_call (self, self->peer, self->path, RESERVE_INTERFACE, "RequestRelease",
                       g_variant_new ("(i)", G_MAXINT32), G_VARIANT_TYPE ("(b)"), peer_release_done);
}

static void
peer_owner_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ReservationCall) call = user_data;
    Pecm30SpeechReservation *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    const gchar *owner = NULL;

    if (!reservation_current (call) || self->mode != RESERVATION_ACQUIRING)
        return;
    if (error && g_error_matches (error, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER))
        return;
    if (reply)
        g_variant_get (reply, "(&s)", &owner);
    if (!error && (!g_dbus_is_unique_name (owner) || !g_strcmp0 (owner, g_dbus_connection_get_unique_name (self->bus))))
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid competing audio reservation owner");
    if (error) {
        reservation_fault (self, error);
        return;
    }
    self->peer = g_strdup (owner);
    reservation_call (self, self->peer, self->path, "org.freedesktop.DBus.Properties", "GetAll",
                       g_variant_new ("(s)", RESERVE_INTERFACE), G_VARIANT_TYPE ("(a{sv})"), peer_properties_done);
}

static void
name_lost (Pecm30SpeechReservation *self)
{
    if (self->disposed || self->mode == RESERVATION_RELEASED)
        return;
    if (self->mode == RESERVATION_RELEASING || self->mode == RESERVATION_FAULTED) {
        self->held = FALSE;
        return;
    }
    if (self->mode == RESERVATION_ACQUIRING && self->task && !self->peer_pending) {
        self->peer_pending = TRUE;
        reservation_call (self, BUS_NAME, BUS_PATH, BUS_NAME, "GetNameOwner", g_variant_new ("(s)", self->name),
                           G_VARIANT_TYPE ("(s)"), peer_owner_done);
    } else if (self->mode == RESERVATION_ACQUIRING) {
        return;
    } else {
        g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech audio reservation ownership was lost");

        self->held = FALSE;
        reservation_fault (self, error);
    }
}

static void
name_signal (GDBusConnection *bus, const gchar *sender, const gchar *path, const gchar *interface,
              const gchar *signal, GVariant *arguments, gpointer user_data)
{
    Pecm30SpeechReservation *self = user_data;

    if (!g_strcmp0 (signal, "NameLost"))
        name_lost (self);
    else if (!self->disposed && self->mode == RESERVATION_ACQUIRING && self->task)
        reservation_verify (self);
}

static void
name_requested (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ReservationCall) call = user_data;
    Pecm30SpeechReservation *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    guint32 code = 0;

    if (!reservation_current (call) || self->mode != RESERVATION_ACQUIRING)
        return;
    if (reply)
        g_variant_get (reply, "(u)", &code);
    if (!error && code != 1 && code != 2)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Unexpected audio reservation RequestName result");
    if (error)
        reservation_fault (self, error);
    else if (code == 1)
        reservation_verify (self);
    else {
        self->peer_pending = TRUE;
        reservation_call (self, BUS_NAME, BUS_PATH, BUS_NAME, "GetNameOwner", g_variant_new ("(s)", self->name),
                           G_VARIANT_TYPE ("(s)"), peer_owner_done);
    }
}

static void
bus_closed (GDBusConnection *bus, gboolean remote, GError *reason, gpointer user_data)
{
    Pecm30SpeechReservation *self = user_data;
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech reservation session bus closed");

    if (self->disposed || self->mode == RESERVATION_RELEASED)
        return;
    self->held = FALSE;
    reservation_fault (self, error);
}

static void
reservation_method (GDBusConnection *bus, const gchar *sender, const gchar *path, const gchar *interface,
                     const gchar *method, GVariant *arguments, GDBusMethodInvocation *invocation, gpointer user_data)
{
    g_dbus_method_invocation_return_value (invocation, g_variant_new ("(b)", FALSE));
}

static GVariant *
reservation_property (GDBusConnection *bus, const gchar *sender, const gchar *path, const gchar *interface,
                       const gchar *property, GError **error, gpointer user_data)
{
    if (!g_strcmp0 (property, "Priority"))
        return g_variant_new_int32 (G_MAXINT32);
    if (!g_strcmp0 (property, "ApplicationName"))
        return g_variant_new_string ("PECM30 ModemManager");
    if (!g_strcmp0 (property, "ApplicationDeviceName"))
        return g_variant_new_string ("PECM30 MT6853 speech");
    return NULL;
}

static const GDBusInterfaceVTable reservation_vtable = { .method_call = reservation_method, .get_property = reservation_property };

static void
reservation_register (Pecm30SpeechReservation *self)
{
    g_autoptr(GError) error = NULL;

    g_main_context_push_thread_default (self->context);
    self->registration = g_dbus_connection_register_object (self->bus, self->path, reservation_interface->interfaces[0],
                                                           &reservation_vtable, self, NULL, &error);
    if (!error) {
        self->subscriptions[0] = g_dbus_connection_signal_subscribe (self->bus, BUS_NAME, BUS_NAME, "NameAcquired",
            BUS_PATH, self->name, G_DBUS_SIGNAL_FLAGS_NONE, name_signal, self, NULL);
        self->subscriptions[1] = g_dbus_connection_signal_subscribe (self->bus, BUS_NAME, BUS_NAME, "NameLost",
            BUS_PATH, self->name, G_DBUS_SIGNAL_FLAGS_NONE, name_signal, self, NULL);
    }
    g_main_context_pop_thread_default (self->context);
    if (error)
        reservation_fault (self, error);
    else
        reservation_call (self, BUS_NAME, BUS_PATH, BUS_NAME, "RequestName", g_variant_new ("(su)", self->name, 0U),
                           G_VARIANT_TYPE ("(u)"), name_requested);
}

static void
reservation_bus_id (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ReservationCall) call = user_data;
    Pecm30SpeechReservation *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    const gchar *identity = NULL;

    if (!reservation_current (call))
        return;
    if (reply)
        g_variant_get (reply, "(&s)", &identity);
    if (!error && (!identity || !g_dbus_is_guid (identity)))
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Speech reservation bus identity is invalid");
    if (error) {
        reservation_fault (self, error);
        return;
    }
    reservation_session_check (self, SESSION_NAME);
}

static void
reservation_bus_uid (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ReservationCall) call = user_data;
    Pecm30SpeechReservation *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    guint32 uid = G_MAXUINT32;

    if (!reservation_current (call))
        return;
    if (reply)
        g_variant_get (reply, "(u)", &uid);
    if (!error && uid != self->user_uid)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Speech reservation bus authenticated a different UID");
    if (error) {
        reservation_fault (self, error);
        return;
    }
    self->authenticated = TRUE;
    reservation_call (self, BUS_NAME, BUS_PATH, BUS_NAME, "GetId", NULL, G_VARIANT_TYPE ("(s)"), reservation_bus_id);
}

static void
reservation_connected (ReservationCall *call, GDBusConnection *bus, GError *failure)
{
    Pecm30SpeechReservation *self = call->self;
    g_autoptr(GError) error = failure ? g_error_copy (failure) : NULL;

    if (!reservation_current (call)) {
        if (bus)
            g_dbus_connection_close (bus, NULL, NULL, NULL);
        return;
    }
    if (!error)
        reservation_validate (self, &error);
    if (error) {
        if (bus)
            g_dbus_connection_close (bus, NULL, NULL, NULL);
        reservation_fault (self, error);
        return;
    }
    self->bus = g_object_ref (bus);
    g_dbus_connection_set_exit_on_close (self->bus, FALSE);
    g_signal_connect (self->bus, "closed", G_CALLBACK (bus_closed), self);
    if (self->session)
        reservation_call (self, BUS_NAME, BUS_PATH, BUS_NAME, "GetConnectionUnixUser",
                           g_variant_new ("(s)", g_dbus_connection_get_unique_name (self->bus)),
                           G_VARIANT_TYPE ("(u)"), reservation_bus_uid);
    else
        reservation_register (self);
}

static void
connected (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ReservationCall) call = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GDBusConnection) bus = g_dbus_connection_new_for_address_finish (result, &error);

    reservation_connected (call, bus, error);
}

static void
connected_stream (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ReservationCall) call = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GDBusConnection) bus = g_dbus_connection_new_finish (result, &error);

    reservation_connected (call, bus, error);
}

static void
reservation_hello (Pecm30SpeechReservation *self)
{
    g_main_context_push_thread_default (self->context);
    g_dbus_connection_new (G_IO_STREAM (self->stream), NULL, G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
                            NULL, self->io_cancel, connected_stream, reservation_call_new (self));
    g_main_context_pop_thread_default (self->context);
}

static void
reservation_worker_free (ReservationWorker *worker)
{
    close (worker->runtime);
    g_free (worker->helper);
    g_free (worker);
}

static void
reservation_stream_free (gpointer data)
{
    g_io_stream_close (G_IO_STREAM (data), NULL, NULL);
    g_object_unref (data);
}

static void
reservation_worker_run (GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable)
{
    ReservationWorker *worker = task_data;
    g_autoptr(GError) error = NULL;
    GSocketConnection *stream = pecm30_speech_bus_open_sync (worker->runtime, worker->uid, worker->helper,
                                                            worker->timeout_ms, cancellable, &error);

    if (stream)
        g_task_return_pointer (task, stream, reservation_stream_free);
    else
        g_task_return_error (task, g_steal_pointer (&error));
}

static void
reservation_worker_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ReservationCall) call = user_data;
    Pecm30SpeechReservation *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GSocketConnection) stream = g_task_propagate_pointer (G_TASK (result), &error);

    if (!reservation_current (call)) {
        if (stream)
            g_io_stream_close (G_IO_STREAM (stream), NULL, NULL);
        return;
    }
    if (!error)
        reservation_validate (self, &error);
    if (error) {
        if (stream)
            g_io_stream_close (G_IO_STREAM (stream), NULL, NULL);
        reservation_fault (self, error);
        return;
    }
    self->stream = g_steal_pointer (&stream);
    reservation_session_check (self, SESSION_HELLO);
}

static void
reservation_open (Pecm30SpeechReservation *self)
{
    g_autoptr(GError) error = NULL;
    gint64 remaining = self->expires_at - g_get_monotonic_time ();
    ReservationWorker *worker;
    GTask *task;
    int runtime = -1;
    guint32 uid;

    if (remaining < 100 * G_TIME_SPAN_MILLISECOND) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Insufficient remaining speech bus authentication deadline");
        reservation_fault (self, error);
        return;
    }
    if (!pecm30_speech_session_dup_runtime (self->session, &runtime, &uid, &error)) {
        reservation_fault (self, error);
        return;
    }
    self->user_uid = uid;
    worker = g_new0 (ReservationWorker, 1);
    *worker = (ReservationWorker) { runtime, uid, (guint) MIN (remaining / 1000, 30000), g_strdup (self->helper) };
    g_main_context_push_thread_default (self->context);
    task = g_task_new (self, self->io_cancel, reservation_worker_done, reservation_call_new (self));
    g_main_context_pop_thread_default (self->context);
    g_task_set_check_cancellable (task, FALSE);
    g_task_set_task_data (task, worker, (GDestroyNotify) reservation_worker_free);
    g_task_run_in_thread (task, reservation_worker_run);
    g_object_unref (task);
}

static void
reservation_session_checked (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ReservationCall) call = user_data;
    Pecm30SpeechReservation *self = call->self;
    g_autoptr(GError) error = NULL;

    pecm30_speech_session_finish (PECM30_SPEECH_SESSION (source), result, &error);
    if (!reservation_current (call))
        return;
    if (!error)
        reservation_validate (self, &error);
    if (error) {
        reservation_fault (self, error);
        return;
    }
    switch (call->step) {
    case SESSION_OPEN: reservation_open (self); break;
    case SESSION_HELLO: reservation_hello (self); break;
    case SESSION_NAME: reservation_register (self); break;
    case SESSION_VERIFY: reservation_verify (self); break;
    case SESSION_DELIVER: reservation_deliver (self); break;
    }
}

static void
reservation_session_check (Pecm30SpeechReservation *self, ReservationSessionStep step)
{
    ReservationCall *call = reservation_call_new (self);

    call->step = step;
    pecm30_speech_session_check (self->session, self->io_cancel, reservation_session_checked, call);
}

static void
reservation_session_fault (Pecm30SpeechSession *session, GError *error, gpointer user_data)
{
    Pecm30SpeechReservation *self = user_data;

    if (!self->disposed && self->mode != RESERVATION_RELEASED)
        reservation_fault (self, error);
}

static gboolean
operation_expired (gpointer user_data)
{
    Pecm30SpeechReservation *self = user_data;
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Speech audio reservation operation timed out");

    reservation_fault (self, error);
    return G_SOURCE_REMOVE;
}

static gboolean
operation_cancelled (GCancellable *cancellable, gpointer user_data)
{
    Pecm30SpeechReservation *self = user_data;
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Speech audio reservation operation cancelled");

    reservation_fault (self, error);
    return G_SOURCE_REMOVE;
}

static gboolean
reservation_begin (Pecm30SpeechReservation *self, GCancellable *cancellable, GAsyncReadyCallback callback,
                    gpointer user_data, gboolean valid_mode)
{
    GTask *task;

    if (self->thread != g_thread_self ()) {
        task = g_task_new (self, cancellable, callback, user_data);
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "Speech reservation belongs to another thread");
        g_object_unref (task);
        return FALSE;
    }
    g_main_context_push_thread_default (self->context);
    task = g_task_new (self, cancellable, callback, user_data);
    g_main_context_pop_thread_default (self->context);
    g_task_set_check_cancellable (task, FALSE);
    if (self->disposed || self->task || !valid_mode) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_BUSY, "Speech reservation operation is not valid in this owner/state");
        g_object_unref (task);
        return FALSE;
    }
    if (cancellable && g_cancellable_is_cancelled (cancellable)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Speech reservation operation was already cancelled");
        g_object_unref (task);
        return FALSE;
    }
    self->serial++;
    self->task = task;
    self->io_cancel = g_cancellable_new ();
    self->expires_at = g_get_monotonic_time () + MIN (self->scope.timeout_ms, 30000U) * G_TIME_SPAN_MILLISECOND;
    self->deadline = g_timeout_source_new (MIN (self->scope.timeout_ms, 30000U));
    g_source_set_callback (self->deadline, operation_expired, self, NULL);
    g_source_attach (self->deadline, self->context);
    if (cancellable) {
        self->cancellation = g_cancellable_source_new (cancellable);
        g_source_set_callback (self->cancellation, G_SOURCE_FUNC (operation_cancelled), self, NULL);
        g_source_attach (self->cancellation, self->context);
    }
    return TRUE;
}

static Pecm30SpeechReservation *
reservation_new (GObject *owner, const Pecm30SpeechScope *scope, int card,
                 Pecm30SpeechReservationValidate validate, GError **error)
{
    Pecm30SpeechReservation *self;

    if (!G_IS_OBJECT (owner) || !scope || !scope->binding || !*scope->binding || !scope->epoch || !scope->generation ||
        scope->timeout_ms < 100 || scope->timeout_ms > 120000 || !validate || card < 0 || card > 255) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid speech reservation scope, card or Unix session bus");
        return NULL;
    }
    self = g_object_new (PECM30_TYPE_SPEECH_RESERVATION, NULL);
    g_weak_ref_set (&self->owner, owner);
    self->scope = *scope;
    self->scope.binding = g_strdup (scope->binding);
    self->validate = validate;
    self->card = card;
    self->name = g_strdup_printf (RESERVE_INTERFACE ".Audio%d", card);
    self->path = g_strdup_printf ("/org/freedesktop/ReserveDevice1/Audio%d", card);
    return self;
}

Pecm30SpeechReservation *
pecm30_speech_reservation_new (GObject *owner, const Pecm30SpeechScope *scope, const gchar *session_address,
                               int card, Pecm30SpeechReservationValidate validate, GError **error)
{
    Pecm30SpeechReservation *self;

    if (!session_address || !g_str_has_prefix (session_address, "unix:path=") || strchr (session_address, ';') ||
        !g_dbus_is_address (session_address)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid speech reservation Unix session bus");
        return NULL;
    }
    self = reservation_new (owner, scope, card, validate, error);
    if (self)
        self->address = g_strdup (session_address);
    return self;
}

Pecm30SpeechReservation *
pecm30_speech_reservation_new_for_session (GObject *owner, const Pecm30SpeechScope *scope, Pecm30SpeechSession *session,
                                          const gchar *helper, int card, Pecm30SpeechReservationValidate validate, GError **error)
{
    Pecm30SpeechReservation *self;
    g_autoptr(GMainContext) context = g_main_context_ref_thread_default ();

    if (!PECM30_IS_SPEECH_SESSION (session) || !pecm30_speech_session_matches_owner (session, context) ||
        !helper || !g_path_is_absolute (helper)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid trusted session owner or helper path");
        return NULL;
    }
    self = reservation_new (owner, scope, card, validate, error);
    if (self) {
        self->session = g_object_ref (session);
        self->helper = g_strdup (helper);
        g_signal_connect (session, "fault", G_CALLBACK (reservation_session_fault), self);
    }
    return self;
}

void
pecm30_speech_reservation_acquire (Pecm30SpeechReservation *self, GCancellable *cancellable,
                                  GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GError) error = NULL;

    if (!reservation_begin (self, cancellable, callback, user_data, self->mode == RESERVATION_NEW))
        return;
    if (!reservation_validate (self, &error)) {
        reservation_fault (self, error);
        return;
    }
    self->mode = RESERVATION_ACQUIRING;
    if (self->session) {
        reservation_session_check (self, SESSION_OPEN);
        return;
    }
    g_main_context_push_thread_default (self->context);
    g_dbus_connection_new_for_address (self->address, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                      G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, self->io_cancel,
                                      connected, reservation_call_new (self));
    g_main_context_pop_thread_default (self->context);
}

void
pecm30_speech_reservation_check (Pecm30SpeechReservation *self, GCancellable *cancellable,
                                GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GError) error = NULL;

    if (!reservation_begin (self, cancellable, callback, user_data, self->mode == RESERVATION_HELD && self->held))
        return;
    self->gate_done = self->gate_running = self->gate_clear = FALSE;
    if (!reservation_validate (self, &error)) {
        reservation_fault (self, error);
        return;
    }
    if (self->session)
        reservation_session_check (self, SESSION_VERIFY);
    else
        reservation_verify (self);
}

void
pecm30_speech_reservation_check_media_gate (Pecm30SpeechReservation *self, gboolean require_clear,
                                          GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GError) error = NULL;

    if (!reservation_begin (self, cancellable, callback, user_data,
        self->mode == RESERVATION_HELD && self->held && self->authenticated && self->user_uid != G_MAXUINT32))
        return;
    self->gate_enabled = TRUE;
    self->gate_done = self->gate_running = FALSE;
    self->gate_clear = require_clear;
    if (!reservation_validate (self, &error)) {
        reservation_fault (self, error);
        return;
    }
    if (self->session)
        reservation_session_check (self, SESSION_VERIFY);
    else
        reservation_verify (self);
}

static void
released (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ReservationCall) call = user_data;
    Pecm30SpeechReservation *self = call->self;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
    guint32 code = 0;

    if (!reservation_current (call))
        return;
    if (reply)
        g_variant_get (reply, "(u)", &code);
    if (!error && code != 1)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Session bus did not acknowledge reservation release");
    if (error) {
        reservation_fault (self, error);
        return;
    }
    self->mode = RESERVATION_RELEASED;
    reservation_disconnect (self);
    reservation_complete (self, NULL);
}

void
pecm30_speech_reservation_release (Pecm30SpeechReservation *self, GCancellable *cancellable,
                                  GAsyncReadyCallback callback, gpointer user_data)
{
    gboolean releasable = (self->mode == RESERVATION_HELD || self->mode == RESERVATION_FAULTED) &&
        self->held && self->bus && !g_dbus_connection_is_closed (self->bus);

    if (!reservation_begin (self, cancellable, callback, user_data, releasable))
        return;
    self->mode = RESERVATION_RELEASING;
    reservation_call (self, BUS_NAME, BUS_PATH, BUS_NAME, "ReleaseName", g_variant_new ("(s)", self->name),
                       G_VARIANT_TYPE ("(u)"), released);
}

gboolean
pecm30_speech_reservation_finish (Pecm30SpeechReservation *self, GAsyncResult *result, GError **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

GVariant *
pecm30_speech_reservation_snapshot (Pecm30SpeechReservation *self)
{
    const gchar *modes[] = { "new", "acquiring", "verifying", "held", "releasing", "released", "faulted" };
    GVariantBuilder status;

    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&status, "{sv}", "state", g_variant_new_string (self->disposed ? "disposed" : modes[self->mode]));
    g_variant_builder_add (&status, "{sv}", "bus-name", g_variant_new_string (self->name));
    g_variant_builder_add (&status, "{sv}", "owned-observation", g_variant_new_boolean (self->held));
    g_variant_builder_add (&status, "{sv}", "peer-release-requested", g_variant_new_boolean (self->peer_requested));
    g_variant_builder_add (&status, "{sv}", "fault-history", g_variant_new_boolean (self->failure != NULL));
    g_variant_builder_add (&status, "{sv}", "trusted-session-bound", g_variant_new_boolean (self->session != NULL));
    g_variant_builder_add (&status, "{sv}", "authenticated-user-bus", g_variant_new_boolean (self->authenticated && self->bus && !g_dbus_connection_is_closed (self->bus)));
    g_variant_builder_add (&status, "{sv}", "uid", g_variant_new_uint32 (self->user_uid));
    g_variant_builder_add (&status, "{sv}", "live-media-gate-verified", g_variant_new_boolean (self->gate_verified &&
        !self->failure && self->held && self->bus && !g_dbus_connection_is_closed (self->bus)));
    g_variant_builder_add (&status, "{sv}", "media-gate-generation", g_variant_new_uint64 (self->gate_generation));
    g_variant_builder_add (&status, "{sv}", "media-gate-pid", g_variant_new_uint32 (self->gate_pid));
    g_variant_builder_add (&status, "{sv}", "route-enabled", g_variant_new_boolean (FALSE));
    g_variant_builder_add (&status, "{sv}", "modem-channel-released", g_variant_new_boolean (FALSE));
    return g_variant_ref_sink (g_variant_builder_end (&status));
}

static void
pecm30_speech_reservation_dispose (GObject *object)
{
    Pecm30SpeechReservation *self = PECM30_SPEECH_RESERVATION (object);
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Speech reservation disposed");

    self->disposed = TRUE;
    reservation_complete (self, error);
    reservation_disconnect (self);
    if (self->session)
        g_signal_handlers_disconnect_by_data (self->session, self);
    g_clear_object (&self->session);
    G_OBJECT_CLASS (pecm30_speech_reservation_parent_class)->dispose (object);
}

static void
pecm30_speech_reservation_finalize (GObject *object)
{
    Pecm30SpeechReservation *self = PECM30_SPEECH_RESERVATION (object);

    g_weak_ref_clear (&self->owner);
    g_thread_unref (self->thread);
    g_main_context_unref (self->context);
    g_clear_error (&self->failure);
    g_free ((gchar *) self->scope.binding);
    g_free (self->address);
    g_free (self->helper);
    g_free (self->name);
    g_free (self->path);
    g_free (self->peer);
    g_free (self->gate_owner);
    g_free (self->gate_manager);
    g_free (self->gate_unit);
    G_OBJECT_CLASS (pecm30_speech_reservation_parent_class)->finalize (object);
}

static void
pecm30_speech_reservation_class_init (Pecm30SpeechReservationClass *klass)
{
    GObjectClass *object = G_OBJECT_CLASS (klass);

    object->dispose = pecm30_speech_reservation_dispose;
    object->finalize = pecm30_speech_reservation_finalize;
    fault_signal = g_signal_new ("fault", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_ERROR);
    reservation_interface = g_dbus_node_info_new_for_xml (
        "<node><interface name='org.freedesktop.ReserveDevice1'>"
        "<method name='RequestRelease'><arg name='priority' type='i' direction='in'/><arg name='result' type='b' direction='out'/></method>"
        "<property name='Priority' type='i' access='read'/><property name='ApplicationName' type='s' access='read'/>"
        "<property name='ApplicationDeviceName' type='s' access='read'/></interface></node>", NULL);
}

static void
pecm30_speech_reservation_init (Pecm30SpeechReservation *self)
{
    g_weak_ref_init (&self->owner, NULL);
    self->thread = g_thread_ref (g_thread_self ());
    self->context = g_main_context_ref_thread_default ();
    self->user_uid = G_MAXUINT32;
}

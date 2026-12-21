#include <config.h>
#define PECM30_IMS_REQUIRE_PREFIX 1
#include <sys/stat.h>
#include "mm-ims-control-pecm30.h"
#include "mm-speech-pecm30.h"
#include "mm-sms-receive-pecm30.h"
#include "mm-apn-pecm30.h"
#include "mm-ims-pecm30.h"
#include "mm-ims-bearer-pecm30.h"
#include "mm-ims-dbus-pecm30.h"
#include "mm-ims-transport-pecm30.h"
#include "pecm30-ims-control-lease.h"
#include "pecm30-ims-notify-lease.h"
#include "mm-base-modem-at.h"
#include "mm-errors-types.h"
#include "mm-log-object.h"

#define IMS_PRIVATE_EXCHANGE_SECONDS 6
#define IMS_PREFIX_COMPLETION_SECONDS (3 * IMS_PRIVATE_EXCHANGE_SECONDS)
#define IMS_PREFIX_SETTLE_SECONDS 5
/* Modem answer to an Ifst confirm for an interface id it already retired (vendor netagent drops it). */
#define PECM30_IMS_IFST_WITHDRAWN 5636

typedef enum {
    IMS_CONTROL_PASSIVE,
    IMS_CONTROL_PREPARING,
    IMS_CONTROL_WAIT_REGISTRATION,
    IMS_CONTROL_REGISTERED,
    IMS_CONTROL_STOPPING,
    IMS_CONTROL_STOPPED,
    IMS_CONTROL_FAULTED,
} ImsControlMode;

typedef enum {
    IMS_COMMAND_FEATURE,
    IMS_COMMAND_MULTI,
    IMS_COMMAND_VOPS,
    IMS_COMMAND_BASELINE,
    IMS_COMMAND_BEARER_PROBE,
    IMS_COMMAND_REPORT_ENABLE,
    IMS_COMMAND_RCS_DISABLE,
    IMS_COMMAND_MD_RSRA,
    IMS_COMMAND_EIF_CONFIG,
    IMS_COMMAND_CONFIG_ENABLE,
    IMS_COMMAND_REGISTRATION,
    IMS_COMMAND_CONFIG_DISABLE,
    IMS_COMMAND_OFF_REGISTRATION,
    IMS_COMMAND_REPORT_RESTORE,
    IMS_COMMAND_REPORT_VERIFY,
    IMS_COMMAND_RECOVERY_BASELINE,
} ImsControlCommand;

typedef enum {
    PRIVATE_BEGIN,
    PRIVATE_POLL,
    PRIVATE_MTU,
    PRIVATE_CLAIM,
    PRIVATE_TERMINAL,
    PRIVATE_REJECTED,
    PRIVATE_RELEASE,
} PrivateOperation;

enum { PRIVATE_DATA, PRIVATE_SELECTION, PRIVATE_INDICATION, PRIVATE_COMMAND };
static const gchar *const ims_private_names[] = {
    [PRIVATE_DATA] = "gsmtty1", [PRIVATE_SELECTION] = "gsmtty2",
    [PRIVATE_INDICATION] = "gsmtty44", [PRIVATE_COMMAND] = "gsmtty45"
};

typedef struct {
    GSocket *socket;
    guint watch;
    guint prefix_timer;
    gint64 prefix_until;
    gboolean polling;
    gboolean confirming_up;
    gchar *queued_event;
    gboolean pending;
    gboolean selected;
    gboolean detached;
    gboolean registration_gap;
    gboolean up;
    gboolean releasing;
    gboolean release_waiting;
    gboolean off_waiting;
    gboolean rsra_accepted;
    gboolean eif_accepted;
    gboolean rejected;
    gboolean withdrawn;
    guint rejection_code;
    gboolean cme_known;
    guint cme;
    guint generation;
    guint transport;
    guint active;
    gchar *event;
    gchar *queued_mtu;
    gchar *queued_add;
    gboolean add_first;
    gchar *update;
    gchar *operand;
    guint revision;
    guint confirmed_mtu;
    gboolean global_confirmed;
} ImsPrivate;

typedef struct {
    GSocket *socket;
    PrivateOperation operation;
    gchar *request;
    gchar *expected;
    gboolean select;
    gboolean accept_prefix;
    gboolean waiting;
    gchar *prefix;
} PrivateExchange;

typedef struct {
    MMBaseModem *modem;
    guint64 generation;
    guint64 registration_revision;
    ImsControlMode mode;
    ImsControlCommand command;
    Pecm30ImsConfig config;
    Pecm30ImsRegistration registration;
    gint original_reporting_mode;
    gboolean registration_known;
    gboolean pending;
    gboolean stop_requested;
    gboolean report_attempted;
    gboolean configuration_attempted;
    gboolean configuration_accepted;
    gboolean private_requested;
    gboolean subscription_owned;
    gboolean off_window;
    gboolean off_seen;
    gboolean off_accepted;
    gboolean off_proved;
    gboolean shutdown_contradicted;
    gboolean engine_known;
    gboolean engine_enabled;
    gboolean bearer_pending;
    gboolean apn_pending;
    gboolean recovery_attempted;
    gboolean transport_verified;
    gboolean vops_requested;
    gboolean voice_refresh_required;
    gboolean voice_recheck_used;
    guint64 vops_revision;
    guint deadline;
    guint registration_recheck;
    guint registration_rechecks_sent;
    gboolean registration_recheck_due;
    guint multi_ims_count;
    Pecm30ImsVops vops;
    GTask *start_task;
    GTask *stop_task;
    GError *failure;
    gchar *binding;
    MMPort *command_port;
    MMPort *bearer_port;
    MMPort *private_ports[G_N_ELEMENTS (ims_private_names)];
    guint services;
    guint64 voice_epoch;
    Pecm30ImsControlLease *lease;
    gboolean net_withdrawn;
    ImsPrivate *net;
    Pecm30SpeechStartGuard *speech_guard;
    gboolean speech_pending;
    gboolean speech_clean;
    gboolean speech_recovery_sync_pending;
} ImsControl;

typedef struct {
    MMBaseModem *modem;
    guint64 generation;
    guint64 registration_revision;
    guint64 vops_revision;
    ImsControlCommand command;
} ImsControlContext;

static void ims_control_speech_release (ImsControl *control);
static gboolean ims_control_speech_prepare (ImsControl *control, gboolean recovery);

static guint64 ims_control_generation;
static guint64 ims_voice_generation;

static ImsControl *
ims_control_get (MMBaseModem *modem)
{
    return g_object_get_data (G_OBJECT (modem), "pecm30-ims-control");
}

static void
ims_control_complete (GTask **operation, const GError *error)
{
    GTask *task = g_steal_pointer (operation);

    if (!task)
        return;
    if (error)
        g_task_return_error (task, g_error_copy (error));
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
ims_private_cancel_poll (ImsPrivate *net)
{
    if (!net)
        return;
    net->prefix_until = 0;
    if (net->prefix_timer) {
        g_source_remove (net->prefix_timer);
        net->prefix_timer = 0;
    }
}

static void
ims_control_cancel_recheck (ImsControl *control)
{
    if (control->registration_recheck)
        g_source_remove (control->registration_recheck);
    control->registration_recheck = 0;
    control->registration_recheck_due = FALSE;
}

static void
ims_control_cancel_registration (ImsControl *control)
{
    ims_control_cancel_recheck (control);
    if (control->deadline)
        g_source_remove (control->deadline);
    control->deadline = 0;
}

static void
ims_control_cancel_deadline (ImsControl *control)
{
    ims_private_cancel_poll (control->net);
    ims_control_cancel_registration (control);
}

static void
ims_private_unwatch (ImsPrivate *net)
{
    if (net->watch)
        g_source_remove (net->watch);
    net->watch = 0;
}

static void
ims_private_free (ImsPrivate *net)
{
    ims_private_cancel_poll (net);
    ims_private_unwatch (net);
    if (net->socket)
        g_socket_close (net->socket, NULL);
    g_clear_object (&net->socket);
    g_free (net->event);
    g_free (net->queued_event);
    g_free (net->queued_mtu);
    g_free (net->queued_add);
    g_free (net->update);
    g_free (net->operand);
    g_free (net);
}

static gboolean
ims_private_busy (ImsControl *control)
{
    ImsPrivate *net = control->net;

    return net && (net->pending || net->event || net->queued_mtu || net->queued_add);
}

static void
ims_control_free (ImsControl *control)
{
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
        "IMS configuration owner disposed; hardware cleanup is not proved");

    ims_control_cancel_deadline (control);
    if (control->apn_pending)
        pecm30_apn_abort (control->modem, error);
    ims_control_complete (&control->start_task, error);
    ims_control_complete (&control->stop_task, error);
    pecm30_ims_command_release (control->modem, control);
    pecm30_ims_control_lease_free (control->lease);
    g_clear_pointer (&control->net, ims_private_free);
    g_clear_error (&control->failure);
    g_clear_object (&control->command_port);
    g_clear_object (&control->bearer_port);
    for (guint index = 0; index < G_N_ELEMENTS (control->private_ports); index++)
        g_clear_object (&control->private_ports[index]);
    g_free (control->binding);
    ims_control_speech_release (control);
    g_free (control);
}

static ImsControlContext *
ims_control_context_new (ImsControl *control)
{
    ImsControlContext *context = g_new0 (ImsControlContext, 1);

    context->modem = g_object_ref (control->modem);
    context->generation = control->generation;
    context->registration_revision = control->registration_revision;
    context->vops_revision = control->vops_revision;
    context->command = control->command;
    return context;
}

static void
ims_control_context_free (ImsControlContext *context)
{
    g_object_unref (context->modem);
    g_free (context);
}

static ImsControl *
ims_control_context_get (ImsControlContext *context)
{
    ImsControl *control = ims_control_get (context->modem);

    return control && control->generation == context->generation ? control : NULL;
}

static void
ims_control_remember_failure (ImsControl *control, const GError *error)
{
    if (!control->failure)
        control->failure = g_error_copy (error);
}

static void
ims_control_fault (ImsControl *control, const GError *error)
{
    ims_control_cancel_deadline (control);
    ims_control_remember_failure (control, error);
    control->mode = IMS_CONTROL_FAULTED;
    if (control->net) {
        ims_private_unwatch (control->net);
        pecm30_ims_private_boundary (control->modem, control, TRUE);
        control->registration_known = FALSE;
        control->registration = (Pecm30ImsRegistration) { 0 };
        control->registration_revision++;
        control->net->global_confirmed = FALSE;
        if (control->net->socket)
            g_socket_close (control->net->socket, NULL);
    }
    if (control->apn_pending)
        pecm30_apn_abort (control->modem, error);
    if (control->lease)
        pecm30_ims_bearer_freeze (control->modem, error);
    ims_control_complete (&control->start_task, error);
    ims_control_complete (&control->stop_task, error);
}

static gboolean
ims_control_ports_bound (ImsControl *control)
{
    if (control->private_requested) {
        for (guint index = 0; index < G_N_ELEMENTS (ims_private_names); index++) {
            if (!control->private_ports[index] ||
                mm_base_modem_peek_port (control->modem, ims_private_names[index]) != control->private_ports[index])
                return FALSE;
        }
    }
    return control->command_port && control->bearer_port &&
        mm_base_modem_peek_port (control->modem, "gsmtty5") == control->command_port &&
        mm_base_modem_peek_port (control->modem, "gsmtty58") == control->bearer_port;
}

static gboolean
ims_control_validate (ImsControl *control, GError **error)
{
    g_autofree gchar *binding = pecm30_ims_control_binding_load (error);

    if (!binding)
        return FALSE;
    if (g_strcmp0 (binding, control->binding)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "IMS physical owner generation changed");
        return FALSE;
    }
    if (!ims_control_ports_bound (control)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Original IMS configuration, bearer or private port changed");
        return FALSE;
    }
    if (control->net && control->net->watch &&
        g_socket_condition_check (control->net->socket, G_IO_IN | G_IO_ERR | G_IO_HUP | G_IO_NVAL)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Private IMS peer disconnected or out of sequence");
        return FALSE;
    }
    if (control->net && !pecm30_ims_data_idle (control->modem)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Original private IMS ports or exclusive ownership lost");
        return FALSE;
    }
    if (!control->recovery_attempted && control->mode != IMS_CONTROL_STOPPING &&
        control->mode != IMS_CONTROL_FAULTED && !pecm30_ims_transport_ready (error))
        return FALSE;
    return !control->lease || pecm30_ims_control_lease_validate (control->lease, binding, error);
}

static void
ims_control_revoke_shutdown (ImsControl *control)
{
    g_autoptr(GError) error = NULL;

    control->shutdown_contradicted = TRUE;
    control->engine_known = control->off_proved = control->off_seen = FALSE;
    if (control->bearer_pending && pecm30_ims_bearer_revoke_disable (control->modem))
        return;
    error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS registration or enable evidence contradicts shutdown; retaining intent");
    if (control->pending) {
        if (control->lease)
            pecm30_ims_bearer_freeze (control->modem, error);
        return;
    }
    ims_control_fault (control, error);
}

static void
ims_control_finish_clean (ImsControl *control)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GError) apn_error = NULL;

    if (control->apn_pending || control->net) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_PENDING, "APN or private interface cleanup still pending");
        ims_control_fault (control, error);
        return;
    }
    pecm30_apn_quiet (control->modem, &apn_error);
    if (!ims_control_speech_prepare (control, FALSE))
        return;
    if (control->lease && (!ims_control_validate (control, &error) ||
        !pecm30_ims_control_lease_remove (control->lease, control->binding, &error))) {
        ims_control_fault (control, error);
        return;
    }
    ims_control_cancel_deadline (control);
    pecm30_ims_control_lease_free (g_steal_pointer (&control->lease));
    g_clear_pointer (&control->binding, g_free);
    g_clear_object (&control->command_port);
    g_clear_object (&control->bearer_port);
    for (guint index = 0; index < G_N_ELEMENTS (control->private_ports); index++)
        g_clear_object (&control->private_ports[index]);
    control->private_requested = FALSE;
    pecm30_ims_command_release (control->modem, control);
    control->mode = IMS_CONTROL_STOPPED;
    ims_control_speech_release (control);
    ims_control_complete (&control->start_task, control->failure ? control->failure : apn_error);
    ims_control_complete (&control->stop_task, apn_error);
}

static void ims_control_send (ImsControl *control, ImsControlCommand command);
static void ims_control_begin_stop (ImsControl *control);
static void ims_control_unsubscribe (ImsControl *control);

#include "mm-speech-ims-pecm30.inc"
static void ims_control_stop_advance (ImsControl *control);

static void
ims_control_fail (ImsControl *control, const GError *error, gboolean synchronized)
{
    ims_control_remember_failure (control, error);
    if (control->recovery_attempted && control->command == IMS_COMMAND_RECOVERY_BASELINE) {
        ims_control_fault (control, error);
        return;
    }
    if (!control->lease) {
        ims_control_finish_clean (control);
        return;
    }
    if (!synchronized || control->mode == IMS_CONTROL_STOPPING) {
        ims_control_fault (control, error);
        return;
    }
    ims_control_begin_stop (control);
}

static gboolean
ims_control_deadline (ImsControlContext *context)
{
    ImsControl *control = ims_control_context_get (context);
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
        "IMS registration or cleanup deadline expired; no automatic activation retry");

    if (!control)
        return G_SOURCE_REMOVE;
    control->deadline = 0;
    if (control->pending || control->bearer_pending || control->apn_pending || ims_private_busy (control) || control->speech_pending || control->mode == IMS_CONTROL_STOPPING)
        ims_control_fault (control, error);
    else
        ims_control_fail (control, error, TRUE);
    return G_SOURCE_REMOVE;
}

static void
ims_control_arm_deadline (ImsControl *control, guint seconds)
{
    ims_control_cancel_deadline (control);
    control->deadline = g_timeout_add_seconds_full (G_PRIORITY_DEFAULT, seconds,
        (GSourceFunc) ims_control_deadline, ims_control_context_new (control),
        (GDestroyNotify) ims_control_context_free);
}

static gboolean
ims_control_can_recheck (ImsControl *control, guint delay)
{
    GSource *deadline;

    if (control->mode != IMS_CONTROL_WAIT_REGISTRATION || !control->start_task ||
        !control->configuration_accepted || !control->lease || !control->subscription_owned ||
        control->pending || control->bearer_pending || control->apn_pending || control->stop_requested ||
        control->recovery_attempted || control->failure || !control->deadline || (control->net && control->net->detached))
        return FALSE;
    deadline = g_main_context_find_source_by_id (NULL, control->deadline);
    return deadline && g_source_get_ready_time (deadline) > g_get_monotonic_time () + (delay + 8) * G_USEC_PER_SEC;
}

static void
ims_control_resume_recheck (ImsControl *control)
{
    if (!control->registration_recheck_due)
        return;
    if (!ims_control_can_recheck (control, 0)) {
        control->registration_recheck_due = FALSE;
        return;
    }
    if (ims_private_busy (control) || !pecm30_ims_bearer_drained (control->modem) ||
        (control->net && control->net->generation && !control->net->active))
        return;
    if (control->registration_rechecks_sent == 1 && control->net && control->net->prefix_timer &&
        !control->net->global_confirmed && ims_control_can_recheck (control, IMS_PREFIX_COMPLETION_SECONDS))
        return;
    control->registration_recheck_due = FALSE;
    control->registration_rechecks_sent++;
    ims_control_send (control, IMS_COMMAND_REGISTRATION);
}

static gboolean
ims_control_registration_recheck (ImsControlContext *context)
{
    ImsControl *control = ims_control_context_get (context);

    if (!control || control->registration_recheck != g_source_get_id (g_main_current_source ()))
        return G_SOURCE_REMOVE;
    control->registration_recheck = 0;
    control->registration_recheck_due = TRUE;
    ims_control_resume_recheck (control);
    return G_SOURCE_REMOVE;
}

static void
ims_control_settle_final_recheck (ImsControl *control)
{
    GSource *timer;
    gint64 earliest;

    if (control->registration_rechecks_sent != 1 || !ims_control_can_recheck (control, IMS_PREFIX_SETTLE_SECONDS))
        return;
    if (control->registration_recheck_due) {
        control->registration_recheck_due = FALSE;
        control->registration_recheck = g_timeout_add_full (G_PRIORITY_DEFAULT, IMS_PREFIX_SETTLE_SECONDS * 1000,
            (GSourceFunc) ims_control_registration_recheck, ims_control_context_new (control),
            (GDestroyNotify) ims_control_context_free);
    } else if (control->registration_recheck) {
        timer = g_main_context_find_source_by_id (NULL, control->registration_recheck);
        earliest = g_get_monotonic_time () + IMS_PREFIX_SETTLE_SECONDS * G_USEC_PER_SEC;
        if (timer && g_source_get_ready_time (timer) < earliest)
            g_source_set_ready_time (timer, earliest);
    }
}

static void
ims_control_schedule_recheck (ImsControl *control)
{
    static const guint delays[] = { 12, 38 };
    guint index = control->registration_rechecks_sent;

    if (control->registration_recheck_due) {
        ims_control_resume_recheck (control);
        return;
    }
    if (!control->registration_recheck && index < G_N_ELEMENTS (delays) &&
        ims_control_can_recheck (control, delays[index]))
        control->registration_recheck = g_timeout_add_seconds_full (G_PRIORITY_DEFAULT, delays[index],
            (GSourceFunc) ims_control_registration_recheck, ims_control_context_new (control),
            (GDestroyNotify) ims_control_context_free);
}

static gboolean
ims_private_registration_window (ImsControl *control)
{
    return control->mode == IMS_CONTROL_REGISTERED || control->mode == IMS_CONTROL_WAIT_REGISTRATION ||
        (control->mode == IMS_CONTROL_PREPARING && control->configuration_attempted &&
         control->pending && control->command == IMS_COMMAND_CONFIG_ENABLE);
}

static void
ims_private_invalidate_registration (ImsControl *control, gboolean gap)
{
    if (!ims_private_registration_window (control))
        return;
    control->net->registration_gap = gap;
    pecm30_ims_private_boundary (control->modem, control, gap);
    control->services = 0;
    control->registration_known = FALSE;
    control->registration = (Pecm30ImsRegistration) { 0 };
    control->registration_revision++;
    if (control->mode == IMS_CONTROL_REGISTERED)
        control->mode = IMS_CONTROL_WAIT_REGISTRATION;
}

static guint
ims_control_requested_services (ImsControl *control)
{
    return (control->config.volte || control->config.vonr ? 1u : 0u) | (control->config.sms ? 4u : 0u);
}

static void
ims_control_observe_registration (ImsControl *control, const Pecm30ImsRegistration *registration,
                                  guint64 vops_revision)
{
    control->registration = *registration;
    control->registration_known = TRUE;
    if (!registration->registered)
        return;
    control->engine_known = FALSE;
    if (control->vops.supported && control->vops_revision == vops_revision &&
        registration->capabilities_present && (registration->capabilities & 1u))
        control->voice_refresh_required = FALSE;
}

static void
ims_control_check_registered (ImsControl *control)
{
    guint required = ims_control_requested_services (control);
    guint offered;

    if (control->mode != IMS_CONTROL_WAIT_REGISTRATION && control->mode != IMS_CONTROL_REGISTERED)
        return;
    offered = control->configuration_accepted && control->registration_known && control->registration.registered &&
        control->registration.capabilities_present && (!control->net || (control->net->up && control->net->active && !control->net->detached)) ?
        control->registration.capabilities & required : 0;
    control->services = control->mode == IMS_CONTROL_REGISTERED ? control->services & offered : 0;
    if (!control->services)
        control->mode = IMS_CONTROL_WAIT_REGISTRATION;
    if (!offered || (offered != required && !control->services))
        return;
    if (control->pending || ims_private_busy (control) || control->stop_requested || control->failure)
        return;
    if (!pecm30_ims_bearer_drained (control->modem))
        return;
    if (control->voice_refresh_required) {
        if (control->vops.supported && (offered & 1) && control->net && !control->net->registration_gap &&
            !control->voice_recheck_used && (!control->registration_rechecks_sent ||
            (control->registration_rechecks_sent == 1 && control->net->global_confirmed)) &&
            ims_control_can_recheck (control, 0) &&
            pecm30_sms_submit_quiet (control->modem)) {
            control->voice_recheck_used = TRUE;
            ims_control_cancel_recheck (control);
            control->registration_recheck_due = TRUE;
            ims_control_resume_recheck (control);
            return;
        }
        offered &= ~1u;
        if (!offered)
            return;
    }
    if ((offered & 1) && !(control->services & 1))
        control->voice_epoch = ++ims_voice_generation;
    control->services = offered;
    control->mode = IMS_CONTROL_REGISTERED;
    ims_control_cancel_registration (control);
    ims_control_complete (&control->start_task, NULL);
}

static void ims_private_ready (MMBaseModem *modem, GAsyncResult *result, ImsControlContext *context);

static void
ims_private_exchange_free (PrivateExchange *exchange)
{
    g_clear_object (&exchange->socket);
    g_free (exchange->request);
    g_free (exchange->expected);
    g_free (exchange->prefix);
    g_free (exchange);
}

static gboolean
ims_private_round_trip (GSocket *socket, const gchar *request, const gchar *expected)
{
    gchar buffer[128];
    gssize length;

    if (g_socket_send (socket, request, strlen (request), NULL, NULL) != (gssize) strlen (request))
        return FALSE;
    length = g_socket_receive (socket, buffer, sizeof (buffer), NULL, NULL);
    return length == (gssize) strlen (expected) && !memcmp (buffer, expected, length);
}

static void
ims_private_exchange_thread (GTask *task, gpointer modem, PrivateExchange *exchange, GCancellable *cancellable)
{
    if (exchange->operation == PRIVATE_BEGIN) {
        g_autoptr(GSocketAddress) address = g_unix_socket_address_new ("/run/pecm30-ims-private/manager");
        g_autoptr(GCredentials) credentials = NULL;

        if (!g_socket_connect (exchange->socket, address, NULL, NULL) ||
            !(credentials = g_socket_get_credentials (exchange->socket, NULL)) ||
            g_credentials_get_unix_user (credentials, NULL) != 0)
            goto failed;
    }
    if (exchange->select && !ims_private_round_trip (exchange->socket, "SELECT\t+EDRETRY: \"ims\"", "SELECTED"))
        goto failed;
    if (exchange->accept_prefix) {
        gchar response[128];
        gssize length;
        g_autofree gchar *header = g_strconcat ("PREFIX ", exchange->expected + 5, " ", NULL);

        if (g_socket_send (exchange->socket, exchange->request, strlen (exchange->request), NULL, NULL) !=
            (gssize) strlen (exchange->request))
            goto failed;
        length = g_socket_receive (exchange->socket, response, sizeof (response), NULL, NULL);
        if (length == (gssize) strlen (header) + 47 && !memcmp (response, header, strlen (header))) {
            exchange->prefix = g_strndup (response + strlen (header), 47);
            if (strlen (exchange->prefix) != 47 ||
                !g_regex_match_simple ("\\A[23][0-9A-F](?::[0-9A-F]{2}){7}(?::00){7}:01\\z", exchange->prefix, G_REGEX_RAW, 0))
                goto failed;
        } else if (length == (gssize) strlen (exchange->expected) && !memcmp (response, "WAIT ", 5) &&
                   !memcmp (response + 5, exchange->expected + 5, length - 5))
            exchange->waiting = TRUE;
        else
            goto failed;
    } else if (!ims_private_round_trip (exchange->socket, exchange->request, exchange->expected))
        goto failed;
    g_task_return_boolean (task, TRUE);
    return;
failed:
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "Private IMS interface exchange not confirmed; no replay");
}

static void ims_private_fail (ImsControl *control);

static void
ims_private_exchange (ImsControl *control, PrivateOperation operation)
{
    ImsPrivate *net = control->net;
    gboolean continuation = operation == PRIVATE_TERMINAL || operation == PRIVATE_REJECTED ||
        (operation == PRIVATE_CLAIM && !g_strcmp0 (net->update, "global"));
    const gchar *transaction = control->lease ? pecm30_ims_control_lease_transaction (control->lease) : NULL;

    if (operation != PRIVATE_BEGIN && !(continuation ?
        pecm30_ims_bearer_interface_held (control->modem, transaction) :
        pecm30_ims_bearer_interface_begin (control->modem, transaction))) {
        ims_private_fail (control);
        return;
    }

    PrivateExchange *exchange = g_new0 (PrivateExchange, 1);
    g_autoptr(GTask) task = g_task_new (control->modem, NULL, (GAsyncReadyCallback) ims_private_ready,
                                         ims_control_context_new (control));
    g_autofree gchar *token = net->update ?
        g_strdup_printf ("%u %u %s %u %s", net->generation, net->transport, net->update,
                         g_str_equal (net->update, "global") ? 0 : net->revision, net->operand) :
        g_strdup_printf ("%u %u %s", net->generation, net->transport, net->up ? "UP" : "DOWN");

    ims_private_unwatch (net);
    g_socket_set_timeout (net->socket, IMS_PRIVATE_EXCHANGE_SECONDS);
    exchange->socket = g_object_ref (net->socket);
    exchange->operation = operation;
    switch (operation) {
    case PRIVATE_BEGIN:
        exchange->request = g_strdup_printf ("BEGIN-PREFIX-V1 %s %s", control->binding,
                                             pecm30_ims_control_lease_transaction (control->lease));
        exchange->expected = g_strdup ("READY-PREFIX-V1");
        break;
    case PRIVATE_POLL:
        net->polling = TRUE;
        exchange->accept_prefix = TRUE;
        exchange->request = g_strconcat ("POLL ", token, NULL);
        exchange->expected = g_strconcat ("DONE ", token, NULL);
        break;
    case PRIVATE_MTU:
    case PRIVATE_CLAIM:
        exchange->select = net->up && !net->update;
        exchange->request = !g_strcmp0 (net->update, "global") ? g_strconcat ("CONFIRM ", token, NULL) :
                            g_strconcat ("EVENT\t", net->event, NULL);
        exchange->expected = g_strconcat (operation == PRIVATE_MTU ? "APPLIED " : "CLAIM ", token, NULL);
        break;
    case PRIVATE_TERMINAL:
        exchange->accept_prefix = net->up && !net->update;
        net->confirming_up = exchange->accept_prefix;
        exchange->request = g_strconcat ("OK ", token, NULL);
        exchange->expected = g_strconcat ("DONE ", token, NULL);
        break;
    case PRIVATE_REJECTED:
        exchange->request = g_strconcat ("REJECTED ", token, NULL);
        exchange->expected = g_strconcat (net->up || net->update ? "HELD " : "WITHDRAWN ", token, NULL);
        break;
    case PRIVATE_RELEASE:
        net->releasing = TRUE;
        exchange->request = g_strdup ("RELEASE");
        exchange->expected = g_strdup ("RELEASED");
        break;
    }
    net->pending = TRUE;
    g_task_set_task_data (task, exchange, (GDestroyNotify) ims_private_exchange_free);
    g_task_run_in_thread (task, (GTaskThreadFunc) ims_private_exchange_thread);
}

static void
ims_private_fail (ImsControl *control)
{
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED,
        "Private IMS transaction interrupted or ambiguous; retain intent without replay");

    ims_control_fault (control, error);
}

static gboolean
ims_private_prefix_window (ImsControl *control, guint delay)
{
    ImsPrivate *net = control->net;

    return (control->mode == IMS_CONTROL_WAIT_REGISTRATION || control->mode == IMS_CONTROL_REGISTERED) &&
        control->configuration_accepted && control->lease && control->subscription_owned &&
        !control->stop_requested && !control->stop_task && !control->recovery_attempted &&
        !control->failure && !control->shutdown_contradicted && net->rsra_accepted && net->eif_accepted &&
        net->up && net->active && net->active == net->transport && !net->global_confirmed &&
        !net->selected && !net->detached && !net->rejected && !net->releasing &&
        net->prefix_until > g_get_monotonic_time () + (delay + 8) * G_USEC_PER_SEC;
}

static gboolean
ims_private_poll (gpointer data)
{
    ImsControl *control = data;
    ImsPrivate *net = control->net;

    if (!net || net->prefix_timer != g_source_get_id (g_main_current_source ()))
        return G_SOURCE_REMOVE;
    if (net->polling)
        return G_SOURCE_CONTINUE;
    if (!ims_private_prefix_window (control, 1)) {
        net->prefix_timer = 0;
        net->prefix_until = 0;
        return G_SOURCE_REMOVE;
    }
    if (control->pending || control->bearer_pending || control->apn_pending || ims_private_busy (control) ||
        !pecm30_ims_bearer_drained (control->modem) || !pecm30_sms_submit_quiet (control->modem))
        return G_SOURCE_CONTINUE;
    if (!net->watch || !ims_control_validate (control, NULL)) {
        net->prefix_timer = 0;
        ims_private_fail (control);
        return G_SOURCE_REMOVE;
    }
    ims_private_exchange (control, PRIVATE_POLL);
    return G_SOURCE_CONTINUE;
}

static gboolean
ims_private_peer_lost (GSocket *socket, GIOCondition condition, gpointer data)
{
    ImsControl *control = data;

    if (control->net && control->net->socket == socket &&
        control->net->watch == g_source_get_id (g_main_current_source ())) {
        control->net->watch = 0;
        ims_private_fail (control);
    }
    return G_SOURCE_REMOVE;
}

static void
ims_private_watch (ImsControl *control)
{
    ImsPrivate *net = control->net;
    g_autoptr(GSource) source = NULL;
    GIOCondition events = G_IO_IN | G_IO_ERR | G_IO_HUP | G_IO_NVAL;

    g_socket_set_timeout (net->socket, 0);
    source = g_socket_create_source (net->socket, events, NULL);
    g_source_set_callback (source, G_SOURCE_FUNC (ims_private_peer_lost), control, NULL);
    net->watch = g_source_attach (source, NULL);
}

static gboolean
ims_private_unknown_cme (const gchar *message, guint *code)
{
    static const gchar prefix[] = "Unknown mobile equipment error: ";
    const gchar *number;
    guint64 value;

    if (!message || !g_str_has_prefix (message, prefix))
        return FALSE;
    number = message + sizeof (prefix) - 1;
    if (!g_ascii_isdigit (*number) || (*number == '0' && number[1]) ||
        !g_ascii_string_to_unsigned (number, 10, 0, G_MAXUINT16, &value, NULL))
        return FALSE;
    *code = (guint) value;
    return TRUE;
}

static void
ims_private_command_ready (MMBaseModem *modem, GAsyncResult *result, ImsControlContext *context)
{
    ImsControl *control = ims_control_context_get (context);
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);

    if (control && control->mode != IMS_CONTROL_FAULTED) {
        gboolean rejected = !response && error && error->domain == MM_MOBILE_EQUIPMENT_ERROR;

        if (!control->net || !control->net->pending || !control->net->event ||
            !ims_control_validate (control, NULL) || !control->lease ||
            (!rejected && (!response || *response || error)) ||
            !pecm30_ims_control_lease_mark_busy (control->lease, control->binding, FALSE, NULL))
            ims_private_fail (control);
        else if (rejected) {
            control->net->rejected = TRUE;
            control->net->rejection_code = error->code;
            control->net->cme_known = ims_private_unknown_cme (error->message, &control->net->cme);
            ims_private_exchange (control, PRIVATE_REJECTED);
        }
        else
            ims_private_exchange (control, PRIVATE_TERMINAL);
    }
    ims_control_context_free (context);
}

static void
ims_private_ready (MMBaseModem *modem, GAsyncResult *result, ImsControlContext *context)
{
    ImsControl *control = ims_control_context_get (context);
    PrivateExchange *exchange = g_task_get_task_data (G_TASK (result));
    g_autoptr(GError) error = NULL;
    gboolean success = g_task_propagate_boolean (G_TASK (result), &error);
    ImsPrivate *net;

    if (!control || control->mode == IMS_CONTROL_FAULTED)
        goto finished;
    net = control->net;
    if (!success || !net || !net->pending || net->socket != exchange->socket ||
        control->shutdown_contradicted || !ims_control_validate (control, NULL)) {
        ims_private_fail (control);
        goto finished;
    }
    net->pending = FALSE;
    if (exchange->operation == PRIVATE_BEGIN || exchange->operation == PRIVATE_MTU || exchange->operation == PRIVATE_POLL ||
        exchange->operation == PRIVATE_TERMINAL) {
        ims_private_watch (control);
        if (!ims_control_validate (control, NULL)) {
            ims_private_fail (control);
            goto finished;
        }
    }
    if (!exchange->prefix && (exchange->operation == PRIVATE_MTU || exchange->operation == PRIVATE_POLL ||
        exchange->operation == PRIVATE_TERMINAL || exchange->operation == PRIVATE_RELEASE) &&
        (!control->lease || !pecm30_ims_bearer_interface_end (modem, pecm30_ims_control_lease_transaction (control->lease)))) {
        ims_private_fail (control);
        goto finished;
    }
    switch (exchange->operation) {
    case PRIVATE_BEGIN:
        if (control->stop_requested)
            ims_control_begin_stop (control);
        else
            ims_control_send (control, IMS_COMMAND_MD_RSRA);
        break;
    case PRIVATE_CLAIM: {
        g_autofree gchar *command = !g_strcmp0 (net->update, "global") ?
            g_strdup_printf ("+EIF=%u,\"ipadd\",2,\"%s/64\",0", net->transport, net->operand) : net->update ?
            g_strdup_printf ("+EIF=%u,\"%s\",2,\"%s\"", net->transport, net->update, net->operand) :
            g_strdup_printf ("+EIF=%u,\"ifst\",%s", net->transport, net->up ? "\"up\",2" : "\"down\",0");

        if ((net->up && (control->stop_requested || net->detached)) || !net->event || control->pending || !net->eif_accepted ||
            g_socket_condition_check (net->socket, G_IO_HUP | G_IO_ERR | G_IO_IN) || !control->lease ||
            !pecm30_ims_bearer_interface_held (modem, pecm30_ims_control_lease_transaction (control->lease)) ||
            !pecm30_ims_control_lease_mark_busy (control->lease, control->binding, TRUE, &error)) {
            ims_private_fail (control);
            break;
        }
        net->pending = TRUE;
        mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (control->private_ports[PRIVATE_COMMAND]), command, 5,
            FALSE, FALSE, NULL, (GAsyncReadyCallback) ims_private_command_ready, ims_control_context_new (control));
        break;
    }
    case PRIVATE_POLL:
        net->polling = FALSE;
        if (exchange->prefix) {
            if (net->queued_event || net->event || net->update || control->pending || control->bearer_pending ||
                control->apn_pending || !pecm30_sms_submit_quiet (modem) || !ims_private_prefix_window (control, 0)) {
                ims_private_fail (control);
                break;
            }
            ims_private_cancel_poll (net);
            net->event = g_strdup ("late-prefix");
            net->update = g_strdup ("global");
            net->operand = g_steal_pointer (&exchange->prefix);
            ims_private_exchange (control, PRIVATE_CLAIM);
            break;
        }
        if (net->queued_event) {
            g_autofree gchar *queued = g_steal_pointer (&net->queued_event);

            pecm30_ims_control_interface (modem, control->private_ports[PRIVATE_INDICATION], queued);
            break;
        }
        G_GNUC_FALLTHROUGH;
    case PRIVATE_MTU:
    case PRIVATE_TERMINAL:
        if (exchange->operation == PRIVATE_MTU)
            net->confirmed_mtu = (guint) g_ascii_strtoull (net->operand, NULL, 10);
        else if (exchange->operation == PRIVATE_TERMINAL && !net->update) {
            net->confirming_up = FALSE;
            net->active = net->up ? net->transport : 0;
            net->confirmed_mtu = net->up ? 1500 : 0;
            net->global_confirmed = FALSE;
            if (net->queued_event) {
                g_autofree gchar *queued = g_steal_pointer (&net->queued_event);

                if (!net->registration_gap || !net->up || !exchange->waiting || exchange->prefix) {
                    ims_private_fail (control);
                    break;
                }
                g_clear_pointer (&net->event, g_free);
                pecm30_ims_control_interface (modem, control->private_ports[PRIVATE_INDICATION], queued);
                break;
            }
            if (exchange->waiting && !net->prefix_timer) {
                GSource *deadline = control->deadline ? g_main_context_find_source_by_id (NULL, control->deadline) : NULL;

                net->prefix_until = deadline ? g_source_get_ready_time (deadline) :
                    (control->start_task ? 0 : g_get_monotonic_time () + 90 * G_USEC_PER_SEC);
                if (ims_private_prefix_window (control, 1))
                    net->prefix_timer = g_timeout_add (900, ims_private_poll, control);
                else
                    net->prefix_until = 0;
            }
            if (exchange->prefix) {
                if (control->stop_requested || net->detached || !net->up || !net->event || !net->rsra_accepted || !net->eif_accepted ||
                    control->pending) {
                    ims_private_fail (control);
                    break;
                }
                net->update = g_strdup ("global");
                net->operand = g_steal_pointer (&exchange->prefix);
                ims_private_exchange (control, PRIVATE_CLAIM);
                break;
            }
        } else if (!g_strcmp0 (net->update, "global")) {
            net->global_confirmed = TRUE;
            ims_control_settle_final_recheck (control);
        }
        g_clear_pointer (&net->event, g_free);
        g_clear_pointer (&net->update, g_free);
        g_clear_pointer (&net->operand, g_free);
        if (net->queued_mtu || net->queued_add) {
            gboolean address = net->queued_add && (!net->queued_mtu || net->add_first);
            g_autofree gchar *queued = address ? g_steal_pointer (&net->queued_add) : g_steal_pointer (&net->queued_mtu);

            pecm30_ims_control_interface (modem, control->private_ports[PRIVATE_INDICATION], queued);
            break;
        }
        if (net->off_waiting) {
            net->off_waiting = FALSE;
            ims_control_send (control, IMS_COMMAND_OFF_REGISTRATION);
        } else if (net->release_waiting)
            ims_control_unsubscribe (control);
        else if (control->stop_requested && control->mode != IMS_CONTROL_STOPPING)
            ims_control_begin_stop (control);
        else {
            ims_control_check_registered (control);
            ims_control_schedule_recheck (control);
        }
        break;
    case PRIVATE_REJECTED: {
        gboolean withdrawal = !net->update && !net->up;

        g_clear_pointer (&net->event, g_free);
        g_clear_pointer (&net->queued_mtu, g_free);
        g_clear_pointer (&net->queued_add, g_free);
        g_clear_pointer (&net->operand, g_free);
        g_clear_pointer (&net->update, g_free);
        if (withdrawal && net->cme_known && net->cme == PECM30_IMS_IFST_WITHDRAWN) {
            /* The vendor netagent drops an Ifst confirm for a transport id the modem already retired;
             * the modem's own ifdown plus de-registration is the operative withdrawal.  The modem also
             * retires the private IMS interface on its own when the SIM leaves: record that withdrawal
             * instead of quarantining, so the same boot can accept the replacement interface later. */
            mm_obj_warn (modem, "IMS interface down confirmation rejected with CME %u; recording the withdrawal without quarantine",
                         net->cme);
            net->withdrawn = control->net_withdrawn = TRUE;
            net->up = FALSE;
            net->active = 0;
            net->confirmed_mtu = 0;
            net->global_confirmed = FALSE;
            net->releasing = FALSE;
            net->add_first = FALSE;
            net->rejected = FALSE;
            net->rejection_code = 0;
            net->cme_known = FALSE;
            net->cme = 0;
            if (!control->lease ||
                !pecm30_ims_bearer_interface_end (modem, pecm30_ims_control_lease_transaction (control->lease))) {
                ims_private_fail (control);
                break;
            }
            if (control->stop_requested && control->mode == IMS_CONTROL_STOPPING) {
                ims_control_stop_advance (control);
                break;
            }
            ims_private_watch (control);
            control->services = 0;
            if (control->mode == IMS_CONTROL_REGISTERED)
                control->mode = IMS_CONTROL_WAIT_REGISTRATION;
            ims_control_check_registered (control);
            ims_control_schedule_recheck (control);
            break;
        }
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, net->update ?
            "Modem rejected IMS address update; retain intent" : net->up ?
            "Modem rejected IMS interface up; retain intent" : "Modem rejected IMS interface down; retain intent");
        ims_control_fault (control, error);
        break;
    }
    case PRIVATE_RELEASE:
        g_clear_pointer (&control->net, ims_private_free);
        ims_control_unsubscribe (control);
        break;
    }
finished:
    ims_control_context_free (context);
}

static void
ims_private_dispatch (ImsControl *control)
{
    ImsPrivate *net = control->net;

    if (!net || !net->event || net->pending || control->pending || control->mode == IMS_CONTROL_FAULTED ||
        !pecm30_ims_bearer_drained (control->modem))
        return;
    if ((net->up && control->stop_requested) || !ims_control_validate (control, NULL))
        ims_private_fail (control);
    else
        ims_private_exchange (control, !g_strcmp0 (net->update, "mtu") ? PRIVATE_MTU : PRIVATE_CLAIM);
}

void
pecm30_ims_control_interface (MMBaseModem *modem, gpointer port, const gchar *line)
{
    ImsControl *control = ims_control_get (modem);
    ImsPrivate *net;
    g_autoptr(GMatchInfo) match = NULL;
    g_autoptr(GRegex) pattern = NULL;
    g_autofree gchar *transport = NULL;
    g_autofree gchar *up = NULL;
    g_autofree gchar *mtu = NULL;
    g_autofree gchar *operation = NULL;
    g_autofree gchar *address = NULL;
    gboolean down;
    guint incoming;

    if (!control || !control->net || control->mode == IMS_CONTROL_FAULTED)
        return;
    net = control->net;
    if (!ims_control_validate (control, NULL) || net->releasing)
        goto uncertain;
    if (port == control->private_ports[PRIVATE_SELECTION]) {
        if (net->polling || (net->event && net->up))
            goto uncertain;
        net->selected = strstr (line, "\"ims\"") != NULL;
        return;
    }
    if (port != control->private_ports[PRIVATE_INDICATION] || !control->configuration_attempted || strlen (line) > 160)
        goto uncertain;
    pattern = g_regex_new ("\\A\\+EIF: *([0-9]{1,5}) *, *(?:(ifup) *, *2 *, *[Ff][Ee]:80:(?:00:){13}01 *, *0|ifdown *, *0"
                           "|mtu *, *(12[89][0-9]|1[34][0-9]{2}|1500)"
                           "|(ipadd|ipdel) *, *2 *, *([Ff][Ee]:80:(?:00:){6}(?:[0-9A-Fa-f]{2}:){7}[0-9A-Fa-f]{2})) *\\z",
                           G_REGEX_RAW, 0, NULL);
    if (!g_regex_match (pattern, line, 0, &match))
        goto uncertain;
    transport = g_match_info_fetch (match, 1);
    incoming = (guint) g_ascii_strtoull (transport, NULL, 10);
    if (!incoming || incoming % 100)
        return; /* another EIF interface (index != 0): not the private IMS one */
    up = g_match_info_fetch (match, 2);
    mtu = g_match_info_fetch (match, 3);
    operation = g_match_info_fetch (match, 4);
    if (operation && *operation) {
        address = g_match_info_fetch (match, 5);
        if (!address || strlen (address) != 47 || g_str_equal (address + 24, "00:00:00:00:00:00:00:00") ||
            g_str_equal (address + 24, "00:00:00:00:00:00:00:01"))
            goto uncertain;
    }
    down = (!up || !*up) && (!mtu || !*mtu) && (!operation || !*operation);
    if (down && !net->active && control->net_withdrawn && !net->pending && !net->event)
        return; /* duplicate retirement of an interface already recorded as withdrawn */
    if (down && net->active == incoming)
        ims_private_invalidate_registration (control, TRUE);
    if (net->pending || net->event) {
        if (net->confirming_up && (down || net->detached || net->queued_event)) {
            if (net->queued_event || net->queued_mtu || net->queued_add || net->transport != incoming ||
                !down || net->active || !net->pending || !ims_private_registration_window (control) ||
                !net->event || !net->up || net->update || net->selected || control->stop_requested)
                goto uncertain;
            ims_private_invalidate_registration (control, TRUE);
            net->queued_event = g_strdup (line);
            return;
        }
        if (net->polling) {
            if (net->queued_event || net->queued_mtu || net->queued_add || net->active != incoming)
                goto uncertain;
            if ((!mtu || !*mtu) && g_strcmp0 (operation, "ipadd")) {
                net->queued_event = g_strdup (line);
                return;
            }
        }
        if ((net->polling || net->event) && net->up && (!net->update || g_str_equal (net->update, "global")) &&
            net->transport == incoming && !control->stop_requested && !net->selected) {
            if (mtu && *mtu && !net->queued_mtu) {
                net->queued_mtu = g_strdup (line);
                return;
            }
            if (!g_strcmp0 (operation, "ipadd") && !net->queued_add) {
                net->add_first = !net->queued_mtu;
                net->queued_add = g_strdup (line);
                return;
            }
        }
        goto uncertain;
    }
    net->transport = incoming;
    if ((!mtu || !*mtu) && (!operation || !*operation))
        ims_private_cancel_poll (net);
    if ((mtu && *mtu) || (operation && *operation)) {
        if (net->active != incoming || control->stop_requested || !net->eif_accepted || !net->rsra_accepted ||
            net->revision == G_MAXUINT || net->selected)
            goto uncertain;
        if (mtu && *mtu) {
            net->update = g_strdup ("mtu");
            net->operand = g_steal_pointer (&mtu);
        } else {
            net->update = g_steal_pointer (&operation);
            net->operand = g_ascii_strup (address, -1);
        }
        net->revision++;
        net->up = TRUE;
        net->event = g_strdup (line);
        ims_private_dispatch (control);
        return;
    }
    net->up = up && *up;
    if (net->up) {
        if ((!net->selected && !control->net_withdrawn) || net->active || net->generation == G_MAXUINT ||
            control->stop_requested)
            goto uncertain;
        if (control->net_withdrawn) {
            /* The modem retired the previous private interface (SIM left) and immediately activates the
             * replacement without issuing another +EDRETRY: "ims"; the recorded withdrawal is the proof. */
            control->net_withdrawn = FALSE;
            net->withdrawn = FALSE;
            net->rejected = FALSE;
            net->rejection_code = 0;
            net->cme_known = FALSE;
            net->cme = 0;
        }
        if (net->generation || net->detached)
            ims_private_invalidate_registration (control, FALSE);
        net->detached = FALSE;
        net->generation++;
    } else if (net->active != net->transport)
        goto uncertain;
    net->selected = FALSE;
    net->event = g_strdup (line);
    ims_private_dispatch (control);
    return;
uncertain:
    ims_private_fail (control);
}

static gboolean
ims_control_claim_lease (ImsControl *control, GError **error)
{
    g_autofree gchar *transaction = g_uuid_string_random ();

    control->lease = pecm30_ims_control_lease_open (control->binding, 1, error);
    if (!control->lease)
        return FALSE;
    if (pecm30_ims_control_lease_existing (control->lease)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_EXISTS,
            "Prior IMS configuration intent has no proved cleanup; refusing adoption or activation replay");
        return FALSE;
    }
    return pecm30_ims_control_lease_prepare (control->lease, control->original_reporting_mode, transaction, error) &&
           pecm30_ims_control_lease_claim (control->lease, control->binding, error);
}

static void
ims_control_bearer_ready (MMBaseModem *modem, GAsyncResult *result, ImsControlContext *context)
{
    ImsControl *control = ims_control_context_get (context);
    g_autoptr(GError) error = NULL;
    gboolean success = pecm30_ims_bearer_operation_finish (modem, result, &error);

    if (!control)
        goto finished;
    control->bearer_pending = FALSE;
    if (control->mode == IMS_CONTROL_FAULTED)
        goto finished;
    if (!success || !ims_control_validate (control, &error)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS notification operation returned no result");
        ims_control_fault (control, error);
        goto finished;
    }
    if (control->mode == IMS_CONTROL_STOPPING) {
        control->subscription_owned = FALSE;
        ims_control_finish_clean (control);
    } else {
        control->subscription_owned = TRUE;
        if (control->stop_requested)
            ims_control_begin_stop (control);
        else
            ims_control_send (control, IMS_COMMAND_REPORT_ENABLE);
    }
finished:
    ims_control_context_free (context);
}

static void
ims_control_subscribe (ImsControl *control)
{
    control->bearer_pending = TRUE;
    pecm30_ims_bearer_enable_owned (control->modem, control->binding, pecm30_ims_control_lease_transaction (control->lease),
        (GAsyncReadyCallback) ims_control_bearer_ready,
        ims_control_context_new (control));
}

static void
ims_control_apn_ready (MMBaseModem *modem, GAsyncResult *result, ImsControlContext *context)
{
    ImsControl *control = ims_control_context_get (context);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *binding = pecm30_apn_prepare_finish_binding (modem, result, &error);

    if (!control)
        goto finished;
    control->apn_pending = FALSE;
    if (control->mode == IMS_CONTROL_FAULTED)
        goto finished;
    if (!binding || g_strcmp0 (binding, control->binding) || !ims_control_validate (control, &error)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS APN preparation returned no owned unlock proof");
        ims_control_fault (control, error);
        goto finished;
    }
    if (control->stop_requested)
        ims_control_begin_stop (control);
    else
        ims_control_subscribe (control);
finished:
    ims_control_context_free (context);
}

static void
ims_private_start (ImsControl *control)
{
    ImsPrivate *net;

    if (!control->private_requested || !ims_control_validate (control, NULL) ||
        control->net || !pecm30_ims_data_idle (control->modem) || !pecm30_ims_bearer_drained (control->modem)) {
        ims_private_fail (control);
        return;
    }
    net = control->net = g_new0 (ImsPrivate, 1);
    net->socket = g_socket_new (G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_SEQPACKET, G_SOCKET_PROTOCOL_DEFAULT, NULL);
    if (!net->socket) {
        ims_private_fail (control);
        return;
    }
    ims_private_exchange (control, PRIVATE_BEGIN);
}

static void
ims_control_unsubscribe (ImsControl *control)
{
    if (control->net) {
        if (control->net->releasing)
            return;
        if (ims_private_busy (control) || control->net->active || !pecm30_ims_bearer_drained (control->modem)) {
            control->net->release_waiting = TRUE;
            return;
        }
        control->net->release_waiting = FALSE;
        ims_private_exchange (control, PRIVATE_RELEASE);
        return;
    }
    if (!control->subscription_owned) {
        ims_control_finish_clean (control);
        return;
    }
    control->bearer_pending = TRUE;
    pecm30_ims_bearer_disable (control->modem, (GAsyncReadyCallback) ims_control_bearer_ready,
        ims_control_context_new (control));
}

static void
ims_control_restore_reporting (ImsControl *control)
{
    if (control->report_attempted)
        ims_control_send (control, IMS_COMMAND_REPORT_RESTORE);
    else
        ims_control_unsubscribe (control);
}

/* The modem retired its own IMS transport while the engine-off URC stayed absent. */
static gboolean
ims_control_off_equivalent (ImsControl *control)
{
    return control->off_accepted && control->stop_requested && control->net && control->net->withdrawn;
}

static void
ims_control_stop_advance (ImsControl *control)
{
    if (control->mode != IMS_CONTROL_STOPPING || control->failure || control->pending ||
        control->bearer_pending || control->apn_pending || ims_private_busy (control))
        return;
    if (control->configuration_attempted && !control->off_accepted)
        ims_control_send (control, IMS_COMMAND_CONFIG_DISABLE);
    else if (!control->off_proved)
        ims_control_send (control, IMS_COMMAND_OFF_REGISTRATION);
    else
        ims_control_restore_reporting (control);
}

static void
ims_control_command_ready (MMBaseModem *modem, GAsyncResult *result, ImsControlContext *context)
{
    ImsControl *control = ims_control_context_get (context);
    g_autoptr(GError) error = NULL;
    g_autoptr(GError) identity_error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    Pecm30ImsRegistration registration;
    gboolean valid;

    if (!control)
        goto finished;
    control->pending = FALSE;
    if (control->mode == IMS_CONTROL_FAULTED)
        goto finished;
    if (!ims_control_validate (control, &identity_error)) {
        ims_control_fail (control, identity_error, FALSE);
        goto finished;
    }
    if (control->lease && (response || (error && (error->domain == MM_MOBILE_EQUIPMENT_ERROR || error->domain == MM_MESSAGE_ERROR))) &&
        !pecm30_ims_control_lease_mark_busy (control->lease, control->binding, FALSE, &identity_error)) {
        ims_control_fault (control, identity_error);
        goto finished;
    }
    if (!response) {
        gboolean synchronized = error && (error->domain == MM_MOBILE_EQUIPMENT_ERROR || error->domain == MM_MESSAGE_ERROR);

        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS configuration command returned no usable result");
        ims_control_fail (control, error, synchronized);
        goto finished;
    }
    if (control->shutdown_contradicted) {
        ims_control_revoke_shutdown (control);
        goto finished;
    }
    if (control->stop_requested && control->mode != IMS_CONTROL_STOPPING &&
        context->command != IMS_COMMAND_RECOVERY_BASELINE) {
        ims_control_begin_stop (control);
        goto finished;
    }
    switch (context->command) {
    case IMS_COMMAND_RECOVERY_BASELINE:
        if (!pecm30_ims_registration_parse (response, TRUE, &registration))
            break;
        if (control->subscription_owned && !pecm30_ims_bearer_recovery_resume (modem, &error))
            break;
        control->engine_known = FALSE;
        control->speech_recovery_sync_pending = FALSE;
        ims_control_begin_stop (control);
        goto finished;
    case IMS_COMMAND_FEATURE:
        if (!pecm30_ims_features_parse (response, &control->config.version, control->private_requested) || !control->config.version)
            break;
        {
            g_autofree gchar *command = pecm30_ims_config_command (&control->config, &error);

            if (!command)
                break;
        }
        ims_control_send (control, IMS_COMMAND_MULTI);
        goto finished;
    case IMS_COMMAND_MULTI:
        if (!pecm30_ims_multi_count_parse (response, &control->multi_ims_count))
            break;
        ims_control_send (control, IMS_COMMAND_VOPS);
        goto finished;
    case IMS_COMMAND_VOPS:
        if (!pecm30_ims_vops_parse (response, &control->vops))
            break;
        if ((control->config.volte || control->config.vonr) && !control->vops.supported) {
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Network does not currently report IMSVOPS support");
            break;
        }
        ims_control_send (control, IMS_COMMAND_BASELINE);
        goto finished;
    case IMS_COMMAND_BASELINE:
        if (!pecm30_ims_registration_parse (response, TRUE, &registration))
            break;
        if (registration.registered || (control->registration_known && control->registration.registered)) {
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_EXISTS, "Existing IMS registration has no configuration ownership; refusing replacement");
            break;
        }
        control->original_reporting_mode = registration.reporting_mode;
        if (!pecm30_ims_accept_registration_query (modem, control, response))
            break;
        if (pecm30_ims_control_intent_pending (&error) || pecm30_ims_notify_intent_pending (&error)) {
            if (!error)
                error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_EXISTS, "An existing IMS intent prevents a new transport readiness query");
            break;
        }
        ims_control_send (control, IMS_COMMAND_BEARER_PROBE);
        goto finished;
    case IMS_COMMAND_BEARER_PROBE:
        {
            guint version;

            if (!pecm30_ims_features_parse (response, &version, control->private_requested) || version != control->config.version)
                break;
        }
        control->transport_verified = TRUE;
        if (!pecm30_apn_quiet (modem, &error)) {
            ims_control_fail (control, error, TRUE);
            goto finished;
        }
        if (!ims_control_claim_lease (control, &error)) {
            ims_control_fault (control, error);
            goto finished;
        }
        control->apn_pending = TRUE;
        pecm30_apn_prepare (modem, PECM30_APN_IMS, (GAsyncReadyCallback) ims_control_apn_ready,
                            ims_control_context_new (control));
        goto finished;
    case IMS_COMMAND_REPORT_ENABLE:
        ims_control_send (control, IMS_COMMAND_RCS_DISABLE);
        goto finished;
    case IMS_COMMAND_RCS_DISABLE:
        if (control->private_requested)
            ims_private_start (control);
        else
            ims_control_send (control, IMS_COMMAND_CONFIG_ENABLE);
        goto finished;
    case IMS_COMMAND_MD_RSRA:
    case IMS_COMMAND_EIF_CONFIG:
        if (*response || error || !control->net || !pecm30_ims_bearer_drained (modem) ||
            g_socket_condition_check (control->net->socket, G_IO_HUP | G_IO_ERR | G_IO_IN)) {
            ims_private_fail (control);
            goto finished;
        }
        if (context->command == IMS_COMMAND_MD_RSRA) {
            control->net->rsra_accepted = TRUE;
            ims_control_send (control, IMS_COMMAND_EIF_CONFIG);
        } else {
            control->net->eif_accepted = TRUE;
            ims_control_send (control, IMS_COMMAND_CONFIG_ENABLE);
        }
        goto finished;
    case IMS_COMMAND_CONFIG_ENABLE:
        control->configuration_accepted = TRUE;
        control->mode = IMS_CONTROL_WAIT_REGISTRATION;
        ims_control_send (control, IMS_COMMAND_REGISTRATION);
        goto finished;
    case IMS_COMMAND_REGISTRATION:
    case IMS_COMMAND_OFF_REGISTRATION:
    case IMS_COMMAND_REPORT_VERIFY:
        valid = pecm30_ims_registration_parse (response, TRUE, &registration);
        if (!valid)
            break;
        if (context->registration_revision == control->registration_revision &&
            !(context->command == IMS_COMMAND_REGISTRATION && registration.registered &&
              control->net && control->net->registration_gap)) {
            ims_control_observe_registration (control, &registration, context->vops_revision);
            if (!pecm30_ims_accept_registration_query (modem, control, response))
                break;
        }
        if (context->command == IMS_COMMAND_REGISTRATION) {
            ims_control_check_registered (control);
            ims_control_schedule_recheck (control);
            goto finished;
        }
        if (registration.registered) {
            ims_control_revoke_shutdown (control);
            goto finished;
        }
        if (!control->registration_known || control->registration.registered ||
            (!control->off_proved && context->command == IMS_COMMAND_REPORT_VERIFY && control->configuration_attempted)) {
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS deregistration or engine-off proof is absent");
            break;
        }
        if (context->command == IMS_COMMAND_OFF_REGISTRATION) {
            control->off_proved = control->off_accepted &&
                (control->off_seen || ims_control_off_equivalent (control));
            if (!control->off_proved)
                break;
            ims_control_restore_reporting (control);
        } else {
            if (registration.reporting_mode != control->original_reporting_mode) {
                error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Original IMS reporting mode was not read back");
                break;
            }
            ims_control_unsubscribe (control);
        }
        goto finished;
    case IMS_COMMAND_CONFIG_DISABLE:
        control->off_accepted = TRUE;
        control->configuration_accepted = FALSE;
        if (control->off_seen)
            ims_control_send (control, IMS_COMMAND_OFF_REGISTRATION);
        goto finished;
    case IMS_COMMAND_REPORT_RESTORE:
        ims_control_send (control, IMS_COMMAND_REPORT_VERIFY);
        goto finished;
    }
    if (!error)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "IMS configuration response is invalid or incomplete");
    ims_control_fail (control, error, TRUE);
finished:
    if (control)
        ims_private_dispatch (control);
    ims_control_context_free (context);
}

static void
ims_control_send (ImsControl *control, ImsControlCommand operation)
{
    MMPort *port = operation == IMS_COMMAND_BEARER_PROBE ? control->bearer_port : control->command_port;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *formatted = NULL;
    const gchar *command = NULL;

    if (control->mode == IMS_CONTROL_FAULTED || control->pending || control->bearer_pending || control->apn_pending)
        return;
    if (operation == IMS_COMMAND_OFF_REGISTRATION && ims_private_busy (control)) {
        control->net->off_waiting = TRUE;
        return;
    }
    if (!ims_control_validate (control, &error)) {
        ims_control_fail (control, error, FALSE);
        return;
    }
    if (operation == IMS_COMMAND_MD_RSRA || operation == IMS_COMMAND_EIF_CONFIG) {
        ImsPrivate *net = control->net;

        if (!net || !control->private_requested || !control->lease || !control->subscription_owned ||
            control->mode != IMS_CONTROL_PREPARING || control->stop_requested || control->configuration_attempted ||
            net->rsra_accepted != (operation == IMS_COMMAND_EIF_CONFIG) || net->eif_accepted ||
            ims_private_busy (control) || !pecm30_ims_bearer_drained (control->modem) ||
            g_socket_condition_check (net->socket, G_IO_HUP | G_IO_ERR | G_IO_IN)) {
            ims_private_fail (control);
            return;
        }
        port = control->private_ports[operation == IMS_COMMAND_MD_RSRA ? PRIVATE_DATA : PRIVATE_COMMAND];
    }
    if (!port || !MM_IS_PORT_SERIAL_AT (port)) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Original IMS configuration/readiness port is unavailable; no fallback");
        ims_control_fail (control, error, FALSE);
        return;
    }
    if (operation == IMS_COMMAND_RECOVERY_BASELINE) {
        control->command = operation;
        if (!ims_control_speech_prepare (control, TRUE))
            return;
    }
    switch (operation) {
    case IMS_COMMAND_BEARER_PROBE: command = "+EMDVER?"; break;
    case IMS_COMMAND_FEATURE: command = "+EMDVER?"; break;
    case IMS_COMMAND_MULTI: command = "+EMULTIIMS?"; break;
    case IMS_COMMAND_VOPS:
        control->vops_requested = TRUE;
        command = "+CIREP?";
        break;
    case IMS_COMMAND_BASELINE:
    case IMS_COMMAND_REGISTRATION:
    case IMS_COMMAND_OFF_REGISTRATION:
    case IMS_COMMAND_REPORT_VERIFY: command = "+CIREG?"; break;
    case IMS_COMMAND_RECOVERY_BASELINE: command = "+CIREG?"; break;
    case IMS_COMMAND_REPORT_ENABLE:
        control->report_attempted = TRUE;
        command = "+CIREG=2";
        break;
    case IMS_COMMAND_RCS_DISABLE: command = "+EIMSRCS=0,0"; break;
    case IMS_COMMAND_MD_RSRA: command = "+EMDRSRA=1"; break;
    case IMS_COMMAND_EIF_CONFIG: command = "+EIFCONFIG=3"; break;
    case IMS_COMMAND_CONFIG_ENABLE:
        if (control->private_requested && (!control->net || !control->net->rsra_accepted || !control->net->eif_accepted)) {
            ims_private_fail (control);
            return;
        }
        formatted = pecm30_ims_config_command (&control->config, &error);
        if (!formatted) {
            ims_control_fail (control, error, TRUE);
            return;
        }
        control->configuration_attempted = TRUE;
        control->engine_known = FALSE;
        command = formatted;
        break;
    case IMS_COMMAND_CONFIG_DISABLE:
        control->off_window = TRUE;
        control->off_seen = control->engine_known && !control->engine_enabled;
        control->off_accepted = control->off_proved = FALSE;
        command = "+EIMSCFG=0,0,0,0,0,0";
        break;
    case IMS_COMMAND_REPORT_RESTORE:
        formatted = g_strdup_printf ("+CIREG=%d", control->original_reporting_mode);
        command = formatted;
        break;
    }
    if (control->lease && !pecm30_ims_control_lease_mark_busy (control->lease, control->binding, TRUE, &error)) {
        ims_control_fault (control, error);
        return;
    }
    control->command = operation;
    control->pending = TRUE;
    mm_base_modem_at_command_full (control->modem, MM_IFACE_PORT_AT (port), command, 5,
        FALSE, FALSE, NULL, (GAsyncReadyCallback) ims_control_command_ready, ims_control_context_new (control));
}

static void
ims_control_begin_stop (ImsControl *control)
{
    ims_private_cancel_poll (control->net);
    ims_control_cancel_recheck (control);
    control->stop_requested = TRUE;
    if (control->mode == IMS_CONTROL_FAULTED || control->mode == IMS_CONTROL_STOPPING ||
        control->speech_recovery_sync_pending || !ims_control_speech_prepare (control, FALSE))
        return;
    if (control->pending || control->bearer_pending || control->apn_pending || ims_private_busy (control))
        return;
    control->mode = IMS_CONTROL_STOPPING;
    if (!control->lease) {
        ims_control_finish_clean (control);
        return;
    }
    ims_control_arm_deadline (control, 30);
    if (control->configuration_attempted)
        ims_control_send (control, IMS_COMMAND_CONFIG_DISABLE);
    else
        ims_control_restore_reporting (control);
}

void
pecm30_ims_control_setup (MMBaseModem *modem)
{
    ImsControl *control;

    if (ims_control_get (modem))
        return;
    pecm30_apn_setup (modem);
    control = g_new0 (ImsControl, 1);
    control->modem = modem;
    control->generation = ++ims_control_generation;
    control->original_reporting_mode = -1;
    g_object_set_data_full (G_OBJECT (modem), "pecm30-ims-control", control, (GDestroyNotify) ims_control_free);
}

void
pecm30_ims_control_dispose (MMBaseModem *modem)
{
    ImsControl *control = ims_control_get (modem);

    if (control && control->lease)
        mm_obj_warn (modem, "IMS configuration owner disposed with durable intent retained; no cleanup proof");
    g_object_set_data (G_OBJECT (modem), "pecm30-ims-control", NULL);
    pecm30_apn_dispose (modem);
}

void
pecm30_ims_control_receive (MMBaseModem *modem, const gchar *line)
{
    ImsControl *control = ims_control_get (modem);
    Pecm30ImsRegistration registration;
    Pecm30ImsPdn pdn;
    gboolean vops_supported;
    g_autoptr(GError) error = NULL;

    if (!control || !control->binding || control->mode == IMS_CONTROL_FAULTED || control->mode == IMS_CONTROL_STOPPED)
        return;
    if (!ims_control_validate (control, &error)) {
        ims_control_fault (control, error);
        return;
    }
    if (control->shutdown_contradicted)
        return;
    if (g_str_equal (line, "+CGEV: NW DETACH")) {
        if (control->net && ims_private_registration_window (control)) {
            control->net->detached = TRUE;
            control->net->selected = FALSE;
            ims_control_cancel_recheck (control);
            ims_private_cancel_poll (control->net);
            ims_private_invalidate_registration (control, TRUE);
        }
        return;
    }
    if (pecm30_ims_vops_indication_parse (line, &vops_supported)) {
        if (!vops_supported && control->vops_requested && control->mode == IMS_CONTROL_PREPARING &&
            control->start_task && !control->configuration_attempted && !control->stop_requested &&
            (control->config.volte || control->config.vonr)) {
            g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                 "Network withdrew IMS voice support during activation preparation");
            ims_control_remember_failure (control, error);
            control->stop_requested = TRUE;
        } else if (control->vops_requested && ims_private_registration_window (control) &&
                   (control->config.volte || control->config.vonr)) {
            if (control->vops.supported != vops_supported)
                control->vops_revision++;
            control->vops.supported = vops_supported;
            if (!vops_supported) {
                control->voice_refresh_required = TRUE;
                control->services &= ~1u;
                if (!control->services && control->mode == IMS_CONTROL_REGISTERED)
                    control->mode = IMS_CONTROL_WAIT_REGISTRATION;
            }
        }
        return;
    }
    if (pecm30_ims_registration_parse (line, FALSE, &registration)) {
        if (registration.registered && control->net && control->net->registration_gap && ims_private_registration_window (control))
            return;
        if (registration.registered && control->mode == IMS_CONTROL_STOPPING &&
            (control->off_seen || !control->configuration_attempted)) {
            ims_control_revoke_shutdown (control);
            return;
        }
        if (registration.registered && !control->configuration_attempted && control->mode == IMS_CONTROL_PREPARING) {
            g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_EXISTS,
                "IMS registered before the owned activation command; refusing to replace a foreign configuration");

            ims_control_fault (control, error);
            return;
        }
        ims_control_observe_registration (control, &registration, control->vops_revision);
        control->registration_revision++;
        ims_control_check_registered (control);
        return;
    }
    if (control->off_window && g_regex_match_simple ("\\A\\+EIMCFLAG:[ \\t]*0[ \\t]*\\z", line, G_REGEX_RAW, 0)) {
        if (control->off_seen)
            return;
        control->engine_known = TRUE;
        control->engine_enabled = FALSE;
        control->off_seen = TRUE;
        if (control->off_accepted && !control->pending && control->mode == IMS_CONTROL_STOPPING)
            ims_control_send (control, IMS_COMMAND_OFF_REGISTRATION);
        return;
    }
    if (control->off_window && g_regex_match_simple ("\\A\\+(?:EIMS|EIMCFLAG):[ \\t]*1[ \\t]*\\z", line, G_REGEX_RAW, 0)) {
        ims_control_revoke_shutdown (control);
        return;
    }
    if (g_regex_match_simple ("\\A\\+EIMCFLAG:[ \\t]*1[ \\t]*\\z", line, G_REGEX_RAW, 0)) {
        control->engine_known = control->engine_enabled = TRUE;
        return;
    }
    if (g_regex_match_simple ("\\A\\+EIMS:[ \\t]*1[ \\t]*\\z", line, G_REGEX_RAW, 0)) {
        control->engine_known = FALSE;
        return;
    }
    if (g_regex_match_simple ("\\A\\+(?:EIMS|EIMCFLAG):[ \\t]*0[ \\t]*\\z", line, G_REGEX_RAW, 0) ||
        g_regex_match_simple ("\\A\\+EIMSDEREG(?::[^\\r\\n]{0,512})?[ \\t]*\\z", line, G_REGEX_RAW, 0) ||
        (pecm30_ims_pdn_parse (line, &pdn) && (pdn.kind == PECM30_IMS_PDN_INIT ||
         (pdn.kind == PECM30_IMS_PDN_NOTIFY && !pdn.active && g_str_equal (pdn.type, "ims"))))) {
        if (g_str_has_prefix (line, "+EIMCFLAG:")) {
            control->engine_known = TRUE;
            control->engine_enabled = FALSE;
        } else if (g_str_has_prefix (line, "+EIMS:"))
            control->engine_known = FALSE;
        control->registration_known = FALSE;
        control->registration.registered = FALSE;
        control->registration.capabilities_present = FALSE;
        control->registration.capabilities = 0;
        control->services = 0;
        control->registration_revision++;
        if (control->mode == IMS_CONTROL_REGISTERED)
            control->mode = IMS_CONTROL_WAIT_REGISTRATION;
        return;
    }
    if (pecm30_ims_pdn_parse (line, &pdn) && pdn.kind == PECM30_IMS_PDN_REJECT && g_str_equal (pdn.type, "ims") && control->configuration_attempted) {
        g_autoptr(GError) error = g_error_new (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS PDN rejected with modem cause %u", pdn.reject_cause);

        ims_control_remember_failure (control, error);
        if (control->start_task || control->stop_task || control->mode == IMS_CONTROL_STOPPING)
            ims_control_begin_stop (control);
        else if (!pecm30_ims_dbus_schedule_owned_stop (modem))
            ims_control_fault (control, error);
    }
}

void
pecm30_ims_control_bearer_drained (MMBaseModem *modem)
{
    ImsControl *control = ims_control_get (modem);
    g_autoptr(GError) error = NULL;

    if (control && control->mode == IMS_CONTROL_STOPPING && control->net && control->net->release_waiting &&
        !ims_private_busy (control)) {
        ims_control_unsubscribe (control);
        return;
    }
    if (control)
        ims_private_dispatch (control);
    if (!control || (control->mode != IMS_CONTROL_WAIT_REGISTRATION && control->mode != IMS_CONTROL_REGISTERED) ||
        control->stop_requested || control->failure)
        return;
    if (!ims_control_validate (control, &error)) {
        ims_control_fault (control, error);
        return;
    }
    ims_control_check_registered (control);
    if (control->start_task)
        ims_control_resume_recheck (control);
}

void
pecm30_ims_control_bearer_failed (MMBaseModem *modem, const GError *error)
{
    ImsControl *control = ims_control_get (modem);

    if (control && control->lease && control->mode != IMS_CONTROL_FAULTED)
        ims_control_fault (control, error);
}

static guint
ims_control_active_services (ImsControl *control)
{
    if (!control || control->mode != IMS_CONTROL_REGISTERED || control->start_task || control->stop_task ||
        control->failure || control->stop_requested || control->shutdown_contradicted || !control->lease ||
        !control->configuration_accepted || !control->registration_known || !control->registration.registered ||
        !control->registration.capabilities_present || !ims_control_ports_bound (control))
        return 0;
    if (control->private_requested && (!control->net || !control->net->up || !control->net->active || control->net->rejected))
        return 0;
    return control->services & control->registration.capabilities;
}

GVariant *
pecm30_ims_control_snapshot (MMBaseModem *modem)
{
    ImsControl *control = ims_control_get (modem);
    GVariantBuilder status;
    const gchar *modes[] = { "passive", "preparing", "waiting-registration", "registered", "stopping", "stopped", "faulted" };

    if (!control)
        return NULL;
    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&status, "{sv}", "mode", g_variant_new_string (modes[control->mode]));
    g_variant_builder_add (&status, "{sv}", "generation", g_variant_new_uint64 (control->generation));
    g_variant_builder_add (&status, "{sv}", "durable-intent", g_variant_new_boolean (control->lease && pecm30_ims_control_lease_existing (control->lease)));
    g_variant_builder_add (&status, "{sv}", "command-pending", g_variant_new_boolean (control->pending || control->bearer_pending || control->apn_pending || ims_private_busy (control) || control->speech_pending));
    g_variant_builder_add (&status, "{sv}", "speech-stop-pending", g_variant_new_boolean (control->speech_pending));
    g_variant_builder_add (&status, "{sv}", "speech-start-inhibited", g_variant_new_boolean (control->speech_guard != NULL));
    g_variant_builder_add (&status, "{sv}", "private-interface-pending", g_variant_new_boolean (ims_private_busy (control)));
    g_variant_builder_add (&status, "{sv}", "private-interface-rejected", g_variant_new_boolean (control->net && control->net->rejected));
    g_variant_builder_add (&status, "{sv}", "private-interface-withdrawn", g_variant_new_boolean (control->net_withdrawn ||
                                  (control->net && control->net->withdrawn)));
    if (control->net && control->net->rejected) {
        g_variant_builder_add (&status, "{sv}", "private-interface-mm-error", g_variant_new_uint32 (control->net->rejection_code));
        if (control->net->cme_known)
            g_variant_builder_add (&status, "{sv}", "private-interface-cme", g_variant_new_uint32 (control->net->cme));
    }
    g_variant_builder_add (&status, "{sv}", "private-network-detached", g_variant_new_boolean (control->net && control->net->detached));
    g_variant_builder_add (&status, "{sv}", "private-rsra-accepted", g_variant_new_boolean (control->net && control->net->rsra_accepted));
    g_variant_builder_add (&status, "{sv}", "private-eif-accepted", g_variant_new_boolean (control->net && control->net->eif_accepted));
    g_variant_builder_add (&status, "{sv}", "private-interface-confirmed", g_variant_new_uint32 (control->net ? control->net->active : 0));
    g_variant_builder_add (&status, "{sv}", "private-interface-generation", g_variant_new_uint32 (control->net ? control->net->generation : 0));
    g_variant_builder_add (&status, "{sv}", "private-interface-mtu", g_variant_new_uint32 (control->net ? control->net->confirmed_mtu : 0));
    g_variant_builder_add (&status, "{sv}", "private-global-confirmed", g_variant_new_boolean (control->net && control->net->global_confirmed));
    g_variant_builder_add (&status, "{sv}", "private-prefix-waiting", g_variant_new_boolean (control->net && control->net->prefix_timer));
    g_variant_builder_add (&status, "{sv}", "configuration-accepted", g_variant_new_boolean (control->configuration_accepted));
    g_variant_builder_add (&status, "{sv}", "requested-services", g_variant_new_uint32 (ims_control_requested_services (control)));
    g_variant_builder_add (&status, "{sv}", "active-services", g_variant_new_uint32 (ims_control_active_services (control)));
    g_variant_builder_add (&status, "{sv}", "engine-off-proved", g_variant_new_boolean (control->off_proved));
    g_variant_builder_add (&status, "{sv}", "shutdown-contradicted", g_variant_new_boolean (control->shutdown_contradicted));
    g_variant_builder_add (&status, "{sv}", "engine-known", g_variant_new_boolean (control->engine_known));
    if (control->engine_known)
        g_variant_builder_add (&status, "{sv}", "engine-enabled", g_variant_new_boolean (control->engine_enabled));
    g_variant_builder_add (&status, "{sv}", "feature-version", g_variant_new_uint32 (control->config.version));
    g_variant_builder_add (&status, "{sv}", "recovery-attempted", g_variant_new_boolean (control->recovery_attempted));
    g_variant_builder_add (&status, "{sv}", "transport-verified", g_variant_new_boolean (control->transport_verified));
    g_variant_builder_add (&status, "{sv}", "registration-rechecks", g_variant_new_uint32 (control->registration_rechecks_sent));
    g_variant_builder_add (&status, "{sv}", "registration-recheck-scheduled", g_variant_new_boolean (control->registration_recheck != 0));
    g_variant_builder_add (&status, "{sv}", "registration-recheck-deferred", g_variant_new_boolean (control->registration_recheck_due));
    if (control->failure)
        g_variant_builder_add (&status, "{sv}", "failure", g_variant_new_string (control->failure->message));
    return g_variant_ref_sink (g_variant_builder_end (&status));
}

guint
pecm30_ims_control_filter_services (MMBaseModem *modem, guint reported)
{
    ImsControl *control = ims_control_get (modem);

    if (!control || control->mode == IMS_CONTROL_PASSIVE || control->mode == IMS_CONTROL_STOPPED)
        return reported;
    return reported & ims_control_active_services (control);
}

guint64
pecm30_ims_control_voice_epoch (MMBaseModem *modem, gpointer port)
{
    ImsControl *control = ims_control_get (modem);

    if (!control || !control->private_requested || !(ims_control_active_services (control) & 1) ||
        !ims_control_validate (control, NULL))
        return 0;
    if (!port)
        return control->voice_epoch;
    for (guint index = 0; index < G_N_ELEMENTS (control->private_ports); index++) {
        if (port == control->private_ports[index])
            return control->voice_epoch;
    }
    return 0;
}

gboolean
pecm30_ims_control_submit_allowed (MMBaseModem *modem, gpointer owner)
{
    ImsControl *control = ims_control_get (modem);

    if (!control || control->start_task || control->stop_task || control->pending || control->bearer_pending ||
        control->apn_pending || ims_private_busy (control) || control->shutdown_contradicted)
        return FALSE;
    if (control->mode == IMS_CONTROL_PASSIVE || control->mode == IMS_CONTROL_STOPPED)
        return !owner;
    return owner == control && (ims_control_active_services (control) & 4) && ims_control_validate (control, NULL);
}

gboolean
pecm30_ims_control_needs_stop (MMBaseModem *modem)
{
    ImsControl *control = ims_control_get (modem);

    return (control && (control->lease || control->start_task || control->pending || control->bearer_pending || control->apn_pending || control->stop_task || control->speech_guard)) ||
           !pecm30_apn_quiet (modem, NULL) ||
           pecm30_ims_control_intent_pending (NULL) || pecm30_ims_notify_intent_pending (NULL);
}

#ifdef PECM30_IMS_REQUIRE_PREFIX
static gboolean
ims_private_endpoint_present (void)
{
    struct stat directory, endpoint;

    return !lstat ("/run/pecm30-ims-private", &directory) && directory.st_uid == 0 &&
        directory.st_mode == (S_IFDIR | 0700) &&
        !lstat ("/run/pecm30-ims-private/manager", &endpoint) && endpoint.st_uid == 0 &&
        endpoint.st_mode == (S_IFSOCK | 0600) && endpoint.st_nlink == 1;
}
#endif

void
pecm30_ims_control_start (MMBaseModem *modem, const Pecm30ImsConfig *config,
                         GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    ImsControl *control = ims_control_get (modem);
    MMPort *port = mm_base_modem_peek_port (modem, "gsmtty5");
    MMPort *bearer = mm_base_modem_peek_port (modem, "gsmtty58");
    g_autoptr(GError) error = NULL;

    if (!control || !pecm30_ims_data_idle (modem) || control->speech_guard ||
        (control->mode != IMS_CONTROL_PASSIVE && control->mode != IMS_CONTROL_STOPPED)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING, "IMS configuration owner is absent, active, busy or uncertain; no replay");
        g_object_unref (task);
        return;
    }
    if (!config || !config->enabled || !(config->volte || config->vonr || config->sms) ||
        config->vilte || config->vinr || config->vowifi || config->viwifi) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "This IMS controller requires explicit LTE/NR voice or SMS; video/Wi-Fi policy is not implemented");
        g_object_unref (task);
        return;
    }
    if (!port || !bearer || !MM_IS_PORT_SERIAL_AT (port) || !MM_IS_PORT_SERIAL_AT (bearer)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CLOSED, "Original IMS configuration/bearer ports 5/58 are required; no fallback");
        g_object_unref (task);
        return;
    }
#ifdef PECM30_IMS_REQUIRE_PREFIX
    if (!ims_private_endpoint_present ()) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CLOSED, "Private IMS prefix endpoint required; no fallback");
        g_object_unref (task);
        return;
    }
#endif
    if (!pecm30_ims_transport_ready (&error) || !pecm30_apn_quiet (modem, &error)) {
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    if (!pecm30_ims_command_claim (modem, control, &error)) {
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    control->binding = pecm30_ims_control_binding_load (&error);
    if (!control->binding) {
        pecm30_ims_command_release (modem, control);
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    g_clear_error (&control->failure);
    control->command_port = g_object_ref (port);
    control->bearer_port = g_object_ref (bearer);
#ifdef PECM30_IMS_REQUIRE_PREFIX
    control->private_requested = TRUE;
#else
    control->private_requested = g_file_test ("/run/pecm30-ims-private", G_FILE_TEST_EXISTS);
#endif
    if (control->private_requested) {
        for (guint index = 0; index < G_N_ELEMENTS (ims_private_names); index++) {
            MMPort *channel = mm_base_modem_peek_port (modem, ims_private_names[index]);
            gboolean distinct = channel && MM_IS_PORT_SERIAL_AT (channel) && channel != port && channel != bearer && port != bearer;

            for (guint previous = 0; previous < index; previous++)
                distinct = distinct && channel != control->private_ports[previous];
            if (!distinct) {
                ims_control_finish_clean (control);
                g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CLOSED, "Private IMS needs six distinct original ports");
                g_object_unref (task);
                return;
            }
            control->private_ports[index] = g_object_ref (channel);
        }
    }
    control->config = *config;
    control->services = 0;
    control->config.version = 0;
    control->original_reporting_mode = -1;
    control->stop_requested = control->report_attempted = control->configuration_attempted = FALSE;
    control->configuration_accepted = control->off_window = control->off_seen = control->off_accepted = control->off_proved = FALSE;
    control->shutdown_contradicted = FALSE;
    control->registration_known = FALSE;
    control->engine_known = FALSE;
    control->recovery_attempted = FALSE;
    control->transport_verified = FALSE;
    control->net_withdrawn = FALSE;
    control->vops_requested = FALSE;
    control->voice_refresh_required = FALSE;
    control->voice_recheck_used = FALSE;
    control->registration_rechecks_sent = 0;
    control->mode = IMS_CONTROL_PREPARING;
    control->start_task = task;
    pecm30_ims_selection_begin (modem);
    ims_control_arm_deadline (control, 90);
    ims_control_send (control, IMS_COMMAND_FEATURE);
}

void
pecm30_ims_control_recover (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    ImsControl *control = ims_control_get (modem);
    MMPort *port = mm_base_modem_peek_port (modem, "gsmtty5");
    MMPort *bearer = mm_base_modem_peek_port (modem, "gsmtty58");
    Pecm30ImsBearerRecovery *recovery = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *transaction;

    if (!control || !pecm30_ims_data_idle (modem) || g_file_test ("/run/pecm30-ims-private", G_FILE_TEST_EXISTS) ||
        (control->mode != IMS_CONTROL_PASSIVE && control->mode != IMS_CONTROL_STOPPED) ||
        control->speech_guard || control->stop_task || control->lease || control->pending ||
        control->bearer_pending || !port || !bearer ||
        !MM_IS_PORT_SERIAL_AT (port) || !MM_IS_PORT_SERIAL_AT (bearer)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING, "IMS orphan recovery requires an idle fresh owner and original ports 5/58");
        g_object_unref (task);
        return;
    }
    if (!pecm30_ims_command_claim (modem, control, &error)) {
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    g_clear_error (&control->failure);
    control->command_port = g_object_ref (port);
    control->bearer_port = g_object_ref (bearer);
    control->stop_task = task;
    control->mode = IMS_CONTROL_PREPARING;
    control->recovery_attempted = TRUE;
    control->binding = pecm30_ims_control_binding_load (&error);
    if (!control->binding)
        goto failed;
    if (!pecm30_apn_quiet (modem, &error))
        goto failed;
    control->lease = pecm30_ims_control_lease_open (control->binding, 1, &error);
    if (!control->lease)
        goto failed;
    transaction = pecm30_ims_control_lease_transaction (control->lease);
    control->original_reporting_mode = pecm30_ims_control_lease_original (control->lease);
    if (!pecm30_ims_control_lease_existing (control->lease) || !transaction || control->original_reporting_mode < 0 ||
        pecm30_ims_control_lease_busy (control->lease)) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_EXISTS, "IMS recovery needs a quiet v2 configuration intent with original reporting mode; absent, legacy or uncertain intent cannot be adopted");
        goto failed;
    }
    recovery = pecm30_ims_bearer_recovery_prepare (modem, control->binding, transaction, &error);
    if (!recovery || !ims_control_validate (control, &error) ||
        !pecm30_ims_control_lease_claim (control->lease, control->binding, &error) ||
        !pecm30_ims_bearer_recovery_commit (modem, recovery, &control->subscription_owned, &error))
        goto failed;
    pecm30_ims_bearer_recovery_free (recovery);
    control->configuration_attempted = control->report_attempted = TRUE;
    control->configuration_accepted = control->engine_known = control->registration_known = FALSE;
    control->off_window = control->off_seen = control->off_accepted = control->off_proved = FALSE;
    control->shutdown_contradicted = FALSE;
    control->stop_requested = FALSE;
    control->speech_recovery_sync_pending = TRUE;
    ims_control_arm_deadline (control, 30);
    ims_control_send (control, IMS_COMMAND_RECOVERY_BASELINE);
    return;

failed:
    pecm30_ims_bearer_recovery_free (recovery);
    if (!error)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS recovery preflight failed without a usable result");
    ims_control_fault (control, error);
}

void
pecm30_ims_control_stop (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    ImsControl *control = ims_control_get (modem);
    g_autoptr(GError) error = NULL;

    if (!control || control->mode == IMS_CONTROL_FAULTED || control->stop_task || !pecm30_sms_submit_quiet (modem)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING, "IMS configuration owner is absent, stopping or uncertain; no blind cleanup replay");
        g_object_unref (task);
        return;
    }
    if (!control->lease && (pecm30_ims_control_intent_pending (&error) || pecm30_ims_notify_intent_pending (&error))) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_EXISTS, "An unowned IMS configuration or notification intent prevents modem shutdown; recovery is required");
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    g_autoptr(GVariant) speech = pecm30_mm_speech_snapshot (modem);
    gboolean speech_attached = FALSE;

    if (!speech || !g_variant_lookup (speech, "backend-attached", "b", &speech_attached)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Speech ownership observation is unavailable");
        g_object_unref (task);
        return;
    }
    if (!pecm30_ims_control_needs_stop (modem) && !speech_attached) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    if (control->start_task && !control->failure)
        control->failure = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "IMS activation cancelled by explicit shutdown");
    control->stop_task = task;
    ims_control_begin_stop (control);
}

gboolean
pecm30_ims_control_operation_finish (MMBaseModem *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

#include <config.h>
#include "mm-ims-dbus-pecm30.h"
#include "mm-ims-pecm30.h"
#include "mm-speech-pecm30.h"
#include "mm-ims-control-pecm30.h"
#include "pecm30-ims-dbus-generated.h"
#include "mm-iface-modem.h"
#include "mm-auth-provider.h"
#include "mm-error-helpers.h"
#include "mm-log-object.h"

typedef enum {
    IMS_DBUS_START,
    IMS_DBUS_STOP,
    IMS_DBUS_REFRESH,
    IMS_DBUS_PROVISIONING,
    IMS_DBUS_TRANSPORT,
    IMS_DBUS_CONFIGURATION,
    IMS_DBUS_SMS_POLICY,
    IMS_DBUS_QUIESCE,
    IMS_DBUS_RECOVER,
} ImsDbusOperation;

typedef struct {
    MMBaseModem *modem;
    guint64 generation;
    gssize operation_id;
    guint members;
    ImsDbusOperation operation;
    gboolean stopping;
    GList *stop_waiters;
    GError *retire_error;
} ImsDbusGroup;

typedef struct {
    guint64 generation;
    Pecm30DbusIms *skeleton;
    GList *requests;
    ImsDbusGroup *active;
    gboolean quiescing;
    gboolean cleanup_pending;
} ImsDbus;

typedef struct {
    MMBaseModem *modem;
    guint64 generation;
    Pecm30DbusIms *skeleton;
    GDBusMethodInvocation *invocation;
    Pecm30ImsConfig config;
    ImsDbusOperation operation;
    ImsDbusGroup *group;
    gboolean cancelled;
} ImsDbusRequest;

static guint64 ims_dbus_generation;
static const gchar *ims_dbus_interface = "org.freedesktop.ModemManager1.Modem.Pecm30.Ims";

enum {
    PROP_IMS = 1,
};

static void
ims_dbus_get_property (GObject *object, guint property_id, GValue *value, GParamSpec *specification)
{
    if (property_id == PROP_IMS)
        g_value_take_object (value, g_dbus_object_get_interface (G_DBUS_OBJECT (object), ims_dbus_interface));
    else
        G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, specification);
}

void
pecm30_ims_dbus_class_init (GObjectClass *object_class)
{
    object_class->get_property = ims_dbus_get_property;
    g_object_class_install_property (object_class, PROP_IMS,
        g_param_spec_object ("ims", "ims", "ims", PECM30_DBUS_TYPE_IMS, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));
}

static ImsDbus *
ims_dbus_get (MMBaseModem *modem)
{
    return g_object_get_data (G_OBJECT (modem), "pecm30-ims-dbus");
}

static ImsDbus *
ims_dbus_request_owner (ImsDbusRequest *request)
{
    ImsDbus *dbus = ims_dbus_get (request->modem);

    return dbus && dbus->generation == request->generation ? dbus : NULL;
}

static GVariant *
ims_dbus_status (MMBaseModem *modem)
{
    ImsDbus *dbus = ims_dbus_get (modem);
    g_autoptr(GVariant) observed = pecm30_ims_snapshot (modem);
    GVariantDict status;

    if (!dbus || !observed)
        return NULL;
    g_variant_dict_init (&status, observed);
    g_variant_dict_insert (&status, "api-generation", "t", dbus->generation);
    g_variant_dict_insert (&status, "shutdown-requested", "b", dbus->quiescing);
    return g_variant_ref_sink (g_variant_dict_end (&status));
}

static void
ims_dbus_request_free (ImsDbusRequest *request)
{
    ImsDbus *dbus = ims_dbus_request_owner (request);
    ImsDbusGroup *group = request->group;

    if (dbus)
        dbus->requests = g_list_remove (dbus->requests, request);
    if (dbus && !request->invocation)
        dbus->cleanup_pending = FALSE;
    if (group && !--group->members) {
        if (dbus && dbus->active == group)
            dbus->active = NULL;
        mm_base_modem_operation_unlock (group->modem, group->operation_id);
        g_clear_error (&group->retire_error);
        g_free (group);
    }
    g_clear_object (&request->invocation);
    g_object_unref (request->skeleton);
    g_object_unref (request->modem);
    g_free (request);
}

static void
ims_dbus_request_error (ImsDbusRequest *request, GError *error)
{
    if (!error)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS operation returned no usable result");
    if (request->invocation)
        mm_dbus_method_invocation_take_error (request->invocation, error);
    else {
        mm_obj_warn (request->modem, "Deferred IMS cleanup failed; durable intent retained: %s", error->message);
        g_error_free (error);
    }
    ims_dbus_request_free (request);
}

static void
ims_dbus_request_complete (ImsDbusRequest *request)
{
    g_autoptr(GVariant) status = ims_dbus_status (request->modem);

    if (!ims_dbus_request_owner (request) || !status) {
        ims_dbus_request_error (request, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "IMS D-Bus owner was replaced or disposed"));
        return;
    }
    if (!request->invocation) {
        ims_dbus_request_free (request);
        return;
    }
    switch (request->operation) {
    case IMS_DBUS_START:
        pecm30_dbus_ims_complete_start (request->skeleton, request->invocation, status);
        break;
    case IMS_DBUS_STOP:
        pecm30_dbus_ims_complete_stop (request->skeleton, request->invocation, status);
        break;
    case IMS_DBUS_REFRESH:
        pecm30_dbus_ims_complete_refresh (request->skeleton, request->invocation, status);
        break;
    case IMS_DBUS_PROVISIONING:
        pecm30_dbus_ims_complete_inspect_provisioning (request->skeleton, request->invocation, status);
        break;
    case IMS_DBUS_TRANSPORT:
        pecm30_dbus_ims_complete_inspect_transport (request->skeleton, request->invocation, status);
        break;
    case IMS_DBUS_CONFIGURATION:
        pecm30_dbus_ims_complete_inspect_configuration (request->skeleton, request->invocation, status);
        break;
    case IMS_DBUS_SMS_POLICY:
        pecm30_dbus_ims_complete_inspect_sms_policy (request->skeleton, request->invocation, status);
        break;
    case IMS_DBUS_QUIESCE:
        if (!request->group) {
            ims_dbus_request_error (request, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Missing shutdown group"));
            return;
        }
        if (request->group->retire_error || !pecm30_mm_speech_retire (request->modem, &request->group->retire_error)) {
            if (!request->group->retire_error)
                request->group->retire_error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "No terminal speech proof");
            ims_dbus_request_error (request, g_error_copy (request->group->retire_error));
            return;
        }
        g_clear_pointer (&status, g_variant_unref);
        if (!ims_dbus_request_owner (request) || !(status = ims_dbus_status (request->modem))) {
            ims_dbus_request_error (request, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Lost shutdown owner"));
            return;
        }
        pecm30_dbus_ims_complete_prepare_shutdown (request->skeleton, request->invocation, status);
        break;
    case IMS_DBUS_RECOVER:
        pecm30_dbus_ims_complete_recover (request->skeleton, request->invocation, status);
        break;
    }
    ims_dbus_request_free (request);
}

static void
ims_dbus_control_ready (MMBaseModem *modem, GAsyncResult *result, ImsDbusRequest *request)
{
    g_autoptr(GError) error = NULL;
    gboolean success = pecm30_ims_control_operation_finish (modem, result, &error);
    GList *waiters = NULL;

    if (request->cancelled && success) {
        g_clear_error (&error);
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "IMS start was cancelled by an authorized stop request");
        success = FALSE;
    }
    if (request->group && request->operation != IMS_DBUS_START)
        waiters = g_steal_pointer (&request->group->stop_waiters);
    for (GList *entry = waiters; entry; entry = entry->next) {
        ImsDbusRequest *waiting = entry->data;

        if (success)
            ims_dbus_request_complete (waiting);
        else
            ims_dbus_request_error (waiting, error ? g_error_copy (error) : NULL);
    }
    g_list_free (waiters);
    if (!success)
        ims_dbus_request_error (request, g_steal_pointer (&error));
    else
        ims_dbus_request_complete (request);
}

static void
ims_dbus_registration_ready (MMBaseModem *modem, GAsyncResult *result, ImsDbusRequest *request)
{
    g_autoptr(GError) error = NULL;

    if (!pecm30_ims_refresh_finish (modem, result, &error)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_BUSY, "A newer IMS notification superseded the registration query");
        ims_dbus_request_error (request, g_steal_pointer (&error));
    } else
        ims_dbus_request_complete (request);
}

static void
ims_dbus_prerequisites_ready (MMBaseModem *modem, GAsyncResult *result, ImsDbusRequest *request)
{
    g_autoptr(GError) error = NULL;

    if (!pecm30_ims_probe_prerequisites_finish (modem, result, &error) || !ims_dbus_request_owner (request)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "IMS prerequisite observation was superseded or disposed");
        ims_dbus_request_error (request, g_steal_pointer (&error));
        return;
    }
    pecm30_ims_refresh (modem, (GAsyncReadyCallback) ims_dbus_registration_ready, request);
}

static void
ims_dbus_provisioning_ready (MMBaseModem *modem, GAsyncResult *result, ImsDbusRequest *request)
{
    g_autoptr(GError) error = NULL;

    if (!(request->operation == IMS_DBUS_SMS_POLICY ?
          pecm30_ims_inspect_sms_policy_finish (modem, result, &error) :
          pecm30_ims_inspect_provisioning_finish (modem, result, &error)))
        ims_dbus_request_error (request, g_steal_pointer (&error));
    else
        ims_dbus_request_complete (request);
}

static void
ims_dbus_transport_ready (MMBaseModem *modem, GAsyncResult *result, ImsDbusRequest *request)
{
    g_autoptr(GError) error = NULL;

    if (!pecm30_ims_probe_transport_finish (modem, result, &error))
        ims_dbus_request_error (request, g_steal_pointer (&error));
    else
        ims_dbus_request_complete (request);
}

static void
ims_dbus_configuration_ready (MMBaseModem *modem, GAsyncResult *result, ImsDbusRequest *request)
{
    g_autoptr(GError) error = NULL;

    if (!pecm30_ims_inspect_configuration_finish (modem, result, &error))
        ims_dbus_request_error (request, g_steal_pointer (&error));
    else
        ims_dbus_request_complete (request);
}

static gboolean
ims_dbus_fenced (ImsDbus *dbus, ImsDbusRequest *request)
{
    return request->cancelled || (dbus->quiescing && request->operation != IMS_DBUS_STOP &&
           request->operation != IMS_DBUS_QUIESCE && request->operation != IMS_DBUS_RECOVER);
}

static void
ims_dbus_locked (MMBaseModem *modem, GAsyncResult *result, ImsDbusRequest *request)
{
    g_autoptr(GError) error = NULL;
    gssize operation_id = mm_base_modem_operation_lock_finish (modem, result, &error);
    ImsDbus *dbus = ims_dbus_request_owner (request);
    gboolean valid = FALSE;
    gint state = MM_MODEM_STATE_UNKNOWN;

    if (operation_id < 0) {
        ims_dbus_request_error (request, g_steal_pointer (&error));
        return;
    }
    if (!dbus || ims_dbus_fenced (dbus, request) || dbus->active) {
        mm_base_modem_operation_unlock (modem, operation_id);
        ims_dbus_request_error (request, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "IMS request was superseded or its owner was disposed"));
        return;
    }
    g_object_get (modem, MM_BASE_MODEM_VALID, &valid, MM_IFACE_MODEM_STATE, &state, NULL);
    if (request->operation != IMS_DBUS_STOP && request->operation != IMS_DBUS_QUIESCE && (!valid || state <
        (request->operation == IMS_DBUS_START ? MM_MODEM_STATE_REGISTERED : MM_MODEM_STATE_ENABLED))) {
        mm_base_modem_operation_unlock (modem, operation_id);
        ims_dbus_request_error (request, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED, "IMS requires a valid, enabled modem; activation additionally requires network registration"));
        return;
    }
    request->group = g_new0 (ImsDbusGroup, 1);
    request->group->modem = modem;
    request->group->generation = request->generation;
    request->group->operation_id = operation_id;
    request->group->members = 1;
    request->group->operation = request->operation;
    dbus->active = request->group;
    switch (request->operation) {
    case IMS_DBUS_START:
        pecm30_ims_control_start (modem, &request->config, (GAsyncReadyCallback) ims_dbus_control_ready, request);
        break;
    case IMS_DBUS_STOP:
    case IMS_DBUS_QUIESCE:
        request->group->stopping = TRUE;
        pecm30_ims_control_stop (modem, (GAsyncReadyCallback) ims_dbus_control_ready, request);
        break;
    case IMS_DBUS_RECOVER:
        request->group->stopping = TRUE;
        pecm30_ims_control_recover (modem, (GAsyncReadyCallback) ims_dbus_control_ready, request);
        break;
    case IMS_DBUS_REFRESH:
        pecm30_ims_probe_prerequisites (modem, (GAsyncReadyCallback) ims_dbus_prerequisites_ready, request);
        break;
    case IMS_DBUS_PROVISIONING:
        pecm30_ims_inspect_provisioning (modem, (GAsyncReadyCallback) ims_dbus_provisioning_ready, request);
        break;
    case IMS_DBUS_TRANSPORT:
        pecm30_ims_probe_transport (modem, (GAsyncReadyCallback) ims_dbus_transport_ready, request);
        break;
    case IMS_DBUS_CONFIGURATION:
        pecm30_ims_inspect_configuration (modem, (GAsyncReadyCallback) ims_dbus_configuration_ready, request);
        break;
    case IMS_DBUS_SMS_POLICY:
        pecm30_ims_inspect_sms_policy (modem, (GAsyncReadyCallback) ims_dbus_provisioning_ready, request);
        break;
    }
}

static void
ims_dbus_authorized (MMBaseModem *modem, GAsyncResult *result, ImsDbusRequest *request)
{
    g_autoptr(GError) error = NULL;
    gboolean authorized = mm_base_modem_authorize_finish (modem, result, &error);
    ImsDbus *dbus = ims_dbus_request_owner (request);
    const gchar *description;

    if (!authorized || !dbus || ims_dbus_fenced (dbus, request)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "IMS request was cancelled or its D-Bus owner was disposed");
        ims_dbus_request_error (request, g_steal_pointer (&error));
        return;
    }
    if (request->operation == IMS_DBUS_RECOVER && dbus->active) {
        ims_dbus_request_error (request, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_PENDING, "IMS orphan recovery cannot replace a live operation; use Stop"));
        return;
    }
    if (request->operation == IMS_DBUS_STOP || request->operation == IMS_DBUS_QUIESCE || request->operation == IMS_DBUS_RECOVER) {
        if (request->operation == IMS_DBUS_QUIESCE) {
            dbus->quiescing = TRUE;
            pecm30_ims_submit_fence (modem);
            if (!pecm30_speech_lifecycle_begin_shutdown (G_OBJECT (modem), &error)) {
                ims_dbus_request_error (request, g_steal_pointer (&error));
                return;
            }
        }
        for (GList *entry = dbus->requests; entry; entry = entry->next) {
            ImsDbusRequest *pending = entry->data;

            if (pending->operation == IMS_DBUS_START)
                pending->cancelled = TRUE;
        }
        if (dbus->active && dbus->active->operation == IMS_DBUS_START && !dbus->active->stopping) {
            request->group = dbus->active;
            request->group->members++;
            request->group->stopping = TRUE;
            pecm30_ims_control_stop (modem, (GAsyncReadyCallback) ims_dbus_control_ready, request);
            return;
        }
        if (dbus->active && dbus->active->stopping) {
            request->group = dbus->active;
            request->group->members++;
            request->group->stop_waiters = g_list_append (request->group->stop_waiters, request);
            return;
        }
    }
    if (dbus->active) {
        ims_dbus_request_error (request, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_PENDING, "An IMS operation is already active; use GetStatus or Stop"));
        return;
    }
    description = request->operation == IMS_DBUS_START ? "PECM30 IMS start" :
                  request->operation == IMS_DBUS_RECOVER ? "PECM30 IMS orphan recovery" :
                  request->operation == IMS_DBUS_STOP || request->operation == IMS_DBUS_QUIESCE ? "PECM30 IMS stop" : "PECM30 IMS refresh";
    mm_base_modem_operation_lock (modem, MM_BASE_MODEM_OPERATION_PRIORITY_DEFAULT, description,
        (GAsyncReadyCallback) ims_dbus_locked, request);
}

static ImsDbusRequest *
ims_dbus_request_new (MMBaseModem *modem, Pecm30DbusIms *skeleton,
                      GDBusMethodInvocation *invocation, ImsDbusOperation operation)
{
    ImsDbus *dbus = ims_dbus_get (modem);
    ImsDbusRequest *request;

    if (!dbus || g_list_length (dbus->requests) >= (operation == IMS_DBUS_QUIESCE || !invocation ? 9 : 8)) {
        if (invocation)
            g_dbus_method_invocation_return_error_literal (invocation, G_IO_ERROR,
                dbus ? G_IO_ERROR_PENDING : G_IO_ERROR_CLOSED, "IMS interface is closed or its bounded request queue is full");
        return NULL;
    }
    request = g_new0 (ImsDbusRequest, 1);
    request->modem = g_object_ref (modem);
    request->skeleton = g_object_ref (skeleton);
    request->invocation = invocation ? g_object_ref (invocation) : NULL;
    request->generation = dbus->generation;
    request->operation = operation;
    dbus->requests = g_list_append (dbus->requests, request);
    return request;
}

gboolean
pecm30_ims_dbus_schedule_owned_stop (MMBaseModem *modem)
{
    ImsDbus *dbus = ims_dbus_get (modem);
    ImsDbusRequest *request;

    if (!dbus)
        return FALSE;
    if (dbus->cleanup_pending || (dbus->active && dbus->active->stopping))
        return TRUE;
    if (dbus->active && dbus->active->operation != IMS_DBUS_START)
        return FALSE;
    request = ims_dbus_request_new (modem, dbus->skeleton, NULL, IMS_DBUS_STOP);
    if (!request)
        return FALSE;
    dbus->cleanup_pending = TRUE;
    if (dbus->active) {
        request->group = dbus->active;
        request->group->members++;
        request->group->stopping = TRUE;
        pecm30_ims_control_stop (modem, (GAsyncReadyCallback) ims_dbus_control_ready, request);
    } else
        mm_base_modem_operation_lock (modem, MM_BASE_MODEM_OPERATION_PRIORITY_DEFAULT, "PECM30 IMS network-reject cleanup",
            (GAsyncReadyCallback) ims_dbus_locked, request);
    return TRUE;
}

static gboolean
ims_dbus_get_status (Pecm30DbusIms *skeleton, GDBusMethodInvocation *invocation, MMBaseModem *modem)
{
    g_autoptr(GVariant) status = ims_dbus_status (modem);

    if (!ims_dbus_get (modem) || !status)
        g_dbus_method_invocation_return_error_literal (invocation, G_IO_ERROR, G_IO_ERROR_CLOSED, "IMS interface is closed");
    else
        pecm30_dbus_ims_complete_get_status (skeleton, invocation, status);
    return TRUE;
}

static gboolean
ims_dbus_start (Pecm30DbusIms *skeleton, GDBusMethodInvocation *invocation, const gchar *profile, MMBaseModem *modem)
{
    Pecm30ImsConfig config = { .sms = TRUE, .enabled = TRUE };
    ImsDbusRequest *request;

    if (!g_strcmp0 (profile, "volte-sms"))
        config.volte = TRUE;
    else if (!g_strcmp0 (profile, "volte-vonr-sms"))
        config.volte = config.vonr = TRUE;
    else if (g_strcmp0 (profile, "sms")) {
        g_dbus_method_invocation_return_error_literal (invocation, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
            "IMS profile must be sms, volte-sms or volte-vonr-sms; arbitrary modem commands are not accepted");
        return TRUE;
    }
    request = ims_dbus_request_new (modem, skeleton, invocation, IMS_DBUS_START);
    if (request) {
        request->config = config;
        mm_base_modem_authorize (modem, invocation, MM_AUTHORIZATION_DEVICE_CONTROL,
            (GAsyncReadyCallback) ims_dbus_authorized, request);
    }
    return TRUE;
}

static gboolean
ims_dbus_stop (Pecm30DbusIms *skeleton, GDBusMethodInvocation *invocation, MMBaseModem *modem)
{
    ImsDbusRequest *request = ims_dbus_request_new (modem, skeleton, invocation, IMS_DBUS_STOP);

    if (request)
        mm_base_modem_authorize (modem, invocation, MM_AUTHORIZATION_DEVICE_CONTROL,
            (GAsyncReadyCallback) ims_dbus_authorized, request);
    return TRUE;
}

static gboolean
ims_dbus_refresh (Pecm30DbusIms *skeleton, GDBusMethodInvocation *invocation, MMBaseModem *modem)
{
    ImsDbusRequest *request = ims_dbus_request_new (modem, skeleton, invocation, IMS_DBUS_REFRESH);

    if (request)
        mm_base_modem_authorize (modem, invocation, MM_AUTHORIZATION_DEVICE_CONTROL,
            (GAsyncReadyCallback) ims_dbus_authorized, request);
    return TRUE;
}

static gboolean
ims_dbus_inspect_provisioning (Pecm30DbusIms *skeleton, GDBusMethodInvocation *invocation, MMBaseModem *modem)
{
    ImsDbusRequest *request = ims_dbus_request_new (modem, skeleton, invocation, IMS_DBUS_PROVISIONING);

    if (request)
        mm_base_modem_authorize (modem, invocation, MM_AUTHORIZATION_DEVICE_CONTROL,
            (GAsyncReadyCallback) ims_dbus_authorized, request);
    return TRUE;
}

static gboolean
ims_dbus_inspect_transport (Pecm30DbusIms *skeleton, GDBusMethodInvocation *invocation, MMBaseModem *modem)
{
    ImsDbusRequest *request = ims_dbus_request_new (modem, skeleton, invocation, IMS_DBUS_TRANSPORT);

    if (request)
        mm_base_modem_authorize (modem, invocation, MM_AUTHORIZATION_DEVICE_CONTROL,
            (GAsyncReadyCallback) ims_dbus_authorized, request);
    return TRUE;
}

static gboolean
ims_dbus_inspect_configuration (Pecm30DbusIms *skeleton, GDBusMethodInvocation *invocation, MMBaseModem *modem)
{
    ImsDbusRequest *request = ims_dbus_request_new (modem, skeleton, invocation, IMS_DBUS_CONFIGURATION);

    if (request)
        mm_base_modem_authorize (modem, invocation, MM_AUTHORIZATION_DEVICE_CONTROL,
            (GAsyncReadyCallback) ims_dbus_authorized, request);
    return TRUE;
}

static gboolean
ims_dbus_inspect_sms_policy (Pecm30DbusIms *skeleton, GDBusMethodInvocation *invocation, MMBaseModem *modem)
{
    ImsDbusRequest *request = ims_dbus_request_new (modem, skeleton, invocation, IMS_DBUS_SMS_POLICY);

    if (request)
        mm_base_modem_authorize (modem, invocation, MM_AUTHORIZATION_DEVICE_CONTROL,
            (GAsyncReadyCallback) ims_dbus_authorized, request);
    return TRUE;
}

static gboolean
ims_dbus_recover (Pecm30DbusIms *skeleton, GDBusMethodInvocation *invocation, MMBaseModem *modem)
{
    ImsDbusRequest *request = ims_dbus_request_new (modem, skeleton, invocation, IMS_DBUS_RECOVER);

    if (request)
        mm_base_modem_authorize (modem, invocation, MM_AUTHORIZATION_DEVICE_CONTROL,
            (GAsyncReadyCallback) ims_dbus_authorized, request);
    return TRUE;
}

static gboolean
ims_dbus_prepare_shutdown (Pecm30DbusIms *skeleton, GDBusMethodInvocation *invocation, MMBaseModem *modem)
{
    ImsDbusRequest *request = ims_dbus_request_new (modem, skeleton, invocation, IMS_DBUS_QUIESCE);

    if (request)
        mm_base_modem_authorize (modem, invocation, MM_AUTHORIZATION_DEVICE_CONTROL,
            (GAsyncReadyCallback) ims_dbus_authorized, request);
    return TRUE;
}

static void
ims_dbus_free (ImsDbus *dbus)
{
    g_list_free (dbus->requests);
    g_clear_object (&dbus->skeleton);
    g_free (dbus);
}

void
pecm30_ims_dbus_setup (MMBaseModem *modem)
{
    ImsDbus *dbus;
    g_autoptr(GDBusInterface) existing = NULL;

    if (ims_dbus_get (modem))
        return;
    if (!G_IS_DBUS_OBJECT_SKELETON (modem)) {
        mm_obj_warn (modem, "Native IMS D-Bus interface requires the ModemManager object skeleton");
        return;
    }
    existing = g_dbus_object_get_interface (G_DBUS_OBJECT (modem), ims_dbus_interface);
    if (existing) {
        mm_obj_warn (modem, "IMS D-Bus interface is already owned; refusing replacement");
        return;
    }
    dbus = g_new0 (ImsDbus, 1);
    dbus->generation = ++ims_dbus_generation;
    dbus->skeleton = pecm30_dbus_ims_skeleton_new ();
    g_object_set_data_full (G_OBJECT (modem), "pecm30-ims-dbus", dbus, (GDestroyNotify) ims_dbus_free);
    g_signal_connect_object (dbus->skeleton, "handle-get-status", G_CALLBACK (ims_dbus_get_status), modem, 0);
    g_signal_connect_object (dbus->skeleton, "handle-start", G_CALLBACK (ims_dbus_start), modem, 0);
    g_signal_connect_object (dbus->skeleton, "handle-stop", G_CALLBACK (ims_dbus_stop), modem, 0);
    g_signal_connect_object (dbus->skeleton, "handle-refresh", G_CALLBACK (ims_dbus_refresh), modem, 0);
    g_signal_connect_object (dbus->skeleton, "handle-inspect-provisioning", G_CALLBACK (ims_dbus_inspect_provisioning), modem, 0);
    g_signal_connect_object (dbus->skeleton, "handle-inspect-transport", G_CALLBACK (ims_dbus_inspect_transport), modem, 0);
    g_signal_connect_object (dbus->skeleton, "handle-inspect-configuration", G_CALLBACK (ims_dbus_inspect_configuration), modem, 0);
    g_signal_connect_object (dbus->skeleton, "handle-inspect-sms-policy", G_CALLBACK (ims_dbus_inspect_sms_policy), modem, 0);
    g_signal_connect_object (dbus->skeleton, "handle-prepare-shutdown", G_CALLBACK (ims_dbus_prepare_shutdown), modem, 0);
    g_signal_connect_object (dbus->skeleton, "handle-recover", G_CALLBACK (ims_dbus_recover), modem, 0);
    g_dbus_object_skeleton_add_interface (G_DBUS_OBJECT_SKELETON (modem), G_DBUS_INTERFACE_SKELETON (dbus->skeleton));
}

void
pecm30_ims_dbus_dispose (MMBaseModem *modem)
{
    ImsDbus *dbus = ims_dbus_get (modem);

    if (!dbus)
        return;
    g_signal_handlers_disconnect_by_data (dbus->skeleton, modem);
    g_dbus_object_skeleton_remove_interface (G_DBUS_OBJECT_SKELETON (modem), G_DBUS_INTERFACE_SKELETON (dbus->skeleton));
    g_object_set_data (G_OBJECT (modem), "pecm30-ims-dbus", NULL);
}

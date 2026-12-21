#include <config.h>
#include <gmodule.h>
#include "mm-plugin-common.h"
#include "mm-broadband-modem.h"
#include "mm-base-modem-at.h"
#include "mm-iface-modem.h"
#include "mm-iface-modem-3gpp.h"
#include "mm-iface-modem-messaging.h"
#include "mm-iface-modem-voice.h"
#include "pecm30-registration.h"
#include "mm-bearer-pecm30.h"
#include "mm-bearer-list.h"
#include "mm-base-call.h"
#include "mm-modem-helpers.h"
#include "mm-call-list.h"
#include "pecm30-ims-voice.h"
#include "mm-sms-pecm30.h"
#include "mm-sms-receive-pecm30.h"
#include "mm-radio-pecm30.h"
#include "mm-ims-pecm30.h"
#include "mm-speech-pecm30.h"
#include "mm-speech-platform-pecm30.h"
#include "mm-ims-control-pecm30.h"
#include "mm-ims-dbus-pecm30.h"
#include "mm-log-object.h"
#include "mm-serial-parsers.h"
#include "pecm30-telephony-protocol.h"
#include "pecm30-ereg-lease.h"

typedef struct {
    MMBroadbandModem parent;
    MMPortSerialAt *urc_port;
    MMPortSerialAt *notification_port;
    MMPortSerialAt *sms_port;
    MMPortSerialAt *ims_data_port;
    gboolean clcc_supported;
    gboolean voice_reporting_enabled;
    GTask *voice_enabling;
    gboolean voice_disposed;
    Pecm30VoiceCalls ims_calls;
    gboolean call_reload_retry;
    guint call_reload_source;
    gboolean call_reload_pending;
    gboolean call_reload_again;
    guint registration_poll_source;
    gboolean registration_poll_pending;
    gint64 sim_event_last;
} MMBroadbandModemPecm30;

typedef struct {
    MMBroadbandModemClass parent;
} MMBroadbandModemPecm30Class;

static void iface_modem_init (MMIfaceModemInterface *iface);
static void iface_messaging_init (MMIfaceModemMessagingInterface *iface);
static void iface_voice_init (MMIfaceModemVoiceInterface *iface);
static void iface_3gpp_init (MMIfaceModem3gppInterface *iface);
static MMIfaceModemMessagingInterface *parent_messaging_iface;
static MMIfaceModem3gppInterface *parent_3gpp_iface;

G_DEFINE_TYPE_EXTENDED (MMBroadbandModemPecm30, mm_broadband_modem_pecm30,
                       MM_TYPE_BROADBAND_MODEM, 0,
                       G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM, iface_modem_init)
                       G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM_3GPP, iface_3gpp_init)
                       G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM_MESSAGING, iface_messaging_init)
                       G_IMPLEMENT_INTERFACE (MM_TYPE_IFACE_MODEM_VOICE, iface_voice_init))

#define PECM30_CAPABILITIES (MM_MODEM_CAPABILITY_GSM_UMTS | MM_MODEM_CAPABILITY_LTE | MM_MODEM_CAPABILITY_5GNR)

static void
load_supported_capabilities (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);
    GArray *capabilities = g_array_new (FALSE, FALSE, sizeof (MMModemCapability));
    MMModemCapability value = PECM30_CAPABILITIES;

    g_array_append_val (capabilities, value);
    g_task_return_pointer (task, capabilities, (GDestroyNotify) g_array_unref);
    g_object_unref (task);
}

static GArray *
load_supported_capabilities_finish (MMIfaceModem *self, GAsyncResult *result, GError **error)
{
    return g_task_propagate_pointer (G_TASK (result), error);
}

static void
load_current_capabilities (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);

    g_task_return_int (task, PECM30_CAPABILITIES);
    g_object_unref (task);
}

static MMModemCapability
load_current_capabilities_finish (MMIfaceModem *self, GAsyncResult *result, GError **error)
{
    return g_task_propagate_int (G_TASK (result), error);
}

static void
create_bearer (MMIfaceModem *self, MMBearerProperties *properties,
               GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);
    g_autoptr(GError) error = NULL;
    MMBearerList *list = NULL;
    g_auto(GStrv) paths = NULL;
    MMBaseBearer *bearer;

    g_object_get (self, MM_IFACE_MODEM_BEARER_LIST, &list, NULL);
    if (list)
        paths = mm_bearer_list_get_paths (list);
    if (paths && paths[0]) {
        g_clear_object (&list);
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_TOO_MANY,
                                 "PECM30 guarded bring-up permits only one bearer object");
        g_object_unref (task);
        return;
    }
    g_clear_object (&list);
    bearer = mm_bearer_pecm30_new (MM_BASE_MODEM (self), properties, &error);
    if (bearer)
        g_task_return_pointer (task, bearer, g_object_unref);
    else
        g_task_return_error (task, g_steal_pointer (&error));
    g_object_unref (task);
}

static MMBaseBearer *
create_bearer_finish (MMIfaceModem *self, GAsyncResult *result, GError **error)
{
    return g_task_propagate_pointer (G_TASK (result), error);
}

static void
load_supported_charsets (MMIfaceModem *self, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);

    g_task_return_int (task, MM_MODEM_CHARSET_IRA);
    g_object_unref (task);
}

static MMModemCharset
load_supported_charsets_finish (MMIfaceModem *self, GAsyncResult *result, GError **error)
{
    return g_task_propagate_int (G_TASK (result), error);
}

static void
iface_modem_init (MMIfaceModemInterface *iface)
{
    pecm30_radio_iface_init (iface);
    iface->load_supported_capabilities = load_supported_capabilities;
    iface->load_supported_capabilities_finish = load_supported_capabilities_finish;
    iface->load_current_capabilities = load_current_capabilities;
    iface->load_current_capabilities_finish = load_current_capabilities_finish;
    iface->create_bearer = create_bearer;
    iface->create_bearer_finish = create_bearer_finish;
    iface->load_supported_charsets = load_supported_charsets;
    iface->load_supported_charsets_finish = load_supported_charsets_finish;
}

static void
update_registration (MMIfaceModem3gpp *self, guint state, guint access,
                      gulong tracking_area, gulong cell)
{
    MMModemAccessTechnology technology = MM_MODEM_ACCESS_TECHNOLOGY_UNKNOWN;

    switch (access) {
    case 0: technology = MM_MODEM_ACCESS_TECHNOLOGY_GSM; break;
    case 2: technology = MM_MODEM_ACCESS_TECHNOLOGY_UMTS; break;
    case 3: technology = MM_MODEM_ACCESS_TECHNOLOGY_EDGE; break;
    case 4: technology = MM_MODEM_ACCESS_TECHNOLOGY_HSDPA; break;
    case 5: technology = MM_MODEM_ACCESS_TECHNOLOGY_HSUPA; break;
    case 6: technology = MM_MODEM_ACCESS_TECHNOLOGY_HSPA; break;
    case 7:
    case 10: technology = MM_MODEM_ACCESS_TECHNOLOGY_LTE; break;
    case 9: technology = MM_MODEM_ACCESS_TECHNOLOGY_LTE_NB_IOT; break;
    case 11:
    case 12: technology = MM_MODEM_ACCESS_TECHNOLOGY_5GNR; break;
    case 13: technology = MM_MODEM_ACCESS_TECHNOLOGY_LTE | MM_MODEM_ACCESS_TECHNOLOGY_5GNR; break;
    }
    mm_iface_modem_3gpp_update_eps_registration_state (self, state, FALSE);
    mm_iface_modem_3gpp_update_access_technologies (self, technology);
    mm_iface_modem_3gpp_update_location (self, 0, tracking_area, cell);
}

static void
registration_reloaded (MMIfaceModem3gpp *self, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;

    if (!mm_iface_modem_3gpp_reload_current_registration_info_finish (self, result, &error))
        g_task_return_error (task, g_steal_pointer (&error));
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
attach_ready (MMBaseModem *self, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_finish (self, result, &error);

    if (!response) {
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    if (!g_strcmp0 (response, "+CGATT: 1"))
        mm_iface_modem_3gpp_update_packet_service_state (MM_IFACE_MODEM_3GPP (self), MM_MODEM_3GPP_PACKET_SERVICE_STATE_ATTACHED);
    else if (!g_strcmp0 (response, "+CGATT: 0"))
        mm_iface_modem_3gpp_update_packet_service_state (MM_IFACE_MODEM_3GPP (self), MM_MODEM_3GPP_PACKET_SERVICE_STATE_DETACHED);
    else {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Invalid CGATT response");
        g_object_unref (task);
        return;
    }
    mm_iface_modem_3gpp_reload_current_registration_info (MM_IFACE_MODEM_3GPP (self),
                                                         (GAsyncReadyCallback) registration_reloaded, task);
}

static void
registration_ready (MMBaseModem *self, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_finish (self, result, &error);
    guint state, access;
    gulong tracking_area, cell;

    if (!response || !pecm30_parse_registration (response, &state, &access, &tracking_area, &cell)) {
        if (error)
            g_task_return_error (task, g_steal_pointer (&error));
        else
            g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Invalid PECM30 CEREG response");
        g_object_unref (task);
        return;
    }
    update_registration (MM_IFACE_MODEM_3GPP (self), state, access, tracking_area, cell);
    mm_base_modem_at_command (self, "+CGATT?", 5, FALSE, (GAsyncReadyCallback) attach_ready, task);
}

static void
run_registration_checks (MMIfaceModem3gpp *self, gboolean cs, gboolean ps,
                          gboolean eps, gboolean nr,
                          GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);
    MMPortSerialAt *network = pecm30_radio_peek_network (MM_BASE_MODEM (self));

    if (network) {
        mm_base_modem_at_command_full (MM_BASE_MODEM (self), MM_IFACE_PORT_AT (network),
            "+CEREG?", 5, FALSE, FALSE, NULL, (GAsyncReadyCallback) registration_ready, task);
        return;
    }
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+CEREG?", 5, FALSE,
                              (GAsyncReadyCallback) registration_ready, task);
}

static gboolean
run_registration_checks_finish (MMIfaceModem3gpp *self, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

typedef struct {
    MMPortSerialAt *network;
    gboolean cs_supported;
    gboolean ps_supported;
    gboolean eps_supported;
    gboolean disabling;
    gboolean restoring;
    gboolean verifying;
    gboolean recovering;
    gboolean setter_attempted;
    guint target_mode;
    GError *failure;
    Pecm30EregLease *new_lease;
} EregPolicyContext;

#define EREG_POLICY_OWNED "pecm30-ereg-original-mode-zero"
#define EREG_POLICY_BUSY "pecm30-ereg-policy-task"
#define EREG_POLICY_DURABLE "pecm30-ereg-durable-lease"

static gboolean
ereg_report_mode (const gchar *response, guint *mode)
{
    g_autofree gchar *normalized = NULL;
    g_autoptr(GRegex) regex = NULL;
    g_autoptr(GMatchInfo) match = NULL;
    g_autofree gchar *value = NULL;

    if (!response || strlen (response) > 512 || !g_str_is_ascii (response))
        return FALSE;
    normalized = g_strdup (response);
    g_strstrip (normalized);
    regex = g_regex_new ("^\\+EREG:[ \\t]*([0-9]),[ \\t]*(?:[0-9]|10)(?:,[^\\r\\n]*)?$",
                         G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    if (!g_regex_match (regex, normalized, 0, &match))
        return FALSE;
    value = g_match_info_fetch (match, 1);
    *mode = (guint) (value[0] - '0');
    return TRUE;
}

static gboolean
registration_feature_version (const gchar *response, guint *version)
{
    g_auto(GStrv) lines = NULL;
    g_autoptr(GRegex) regex = NULL;
    gboolean found = FALSE;

    if (!response || strlen (response) > 32768 || !g_str_is_ascii (response))
        return FALSE;
    regex = g_regex_new ("^\\+EMDVER:[ \\t]*(?:\"REG_REPORT_MODE\"|REG_REPORT_MODE)[ \\t]*,[ \\t]*(?:\"([0-9]{1,3})\"|([0-9]{1,3}))$",
                         G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    lines = g_strsplit (response, "\n", -1);
    for (guint index = 0; lines[index]; index++) {
        g_autoptr(GMatchInfo) match = NULL;
        g_autofree gchar *value = NULL;
        gchar *line = g_strstrip (lines[index]);

        if (!strstr (line, "REG_REPORT_MODE"))
            continue;
        if (found || !g_regex_match (regex, line, 0, &match))
            return FALSE;
        value = g_match_info_fetch (match, 1);
        if (!value[0]) {
            g_clear_pointer (&value, g_free);
            value = g_match_info_fetch (match, 2);
        }
        *version = (guint) g_ascii_strtoull (value, NULL, 10);
        if (*version > 255)
            return FALSE;
        found = TRUE;
    }
    return found;
}

static gboolean
ereg_supported_modes (const gchar *response, guint *mask)
{
    g_autofree gchar *normalized = NULL;
    g_autoptr(GRegex) list_regex = NULL;
    g_autoptr(GRegex) item_regex = NULL;
    g_autoptr(GMatchInfo) match = NULL;
    g_autofree gchar *list = NULL;
    g_auto(GStrv) items = NULL;
    guint result = 0;

    if (!response || strlen (response) > 512 || !g_str_is_ascii (response))
        return FALSE;
    normalized = g_strdup (response);
    g_strstrip (normalized);
    list_regex = g_regex_new ("^\\+EREG:[ \\t]*\\([ \\t]*([0-9][0-9,\\- \\t]{0,63})[ \\t]*\\)$", G_REGEX_RAW, 0, NULL);
    item_regex = g_regex_new ("^([0-9])(?:[ \\t]*-[ \\t]*([0-9]))?$", G_REGEX_RAW, 0, NULL);
    if (!g_regex_match (list_regex, normalized, 0, &match))
        return FALSE;
    list = g_match_info_fetch (match, 1);
    items = g_strsplit (list, ",", -1);
    for (guint index = 0; items[index]; index++) {
        g_autoptr(GMatchInfo) item = NULL;
        g_autofree gchar *first = NULL;
        g_autofree gchar *last = NULL;
        guint lower, upper;

        if (!g_regex_match (item_regex, g_strstrip (items[index]), 0, &item))
            return FALSE;
        first = g_match_info_fetch (item, 1);
        last = g_match_info_fetch (item, 2);
        lower = (guint) (first[0] - '0');
        upper = last[0] ? (guint) (last[0] - '0') : lower;
        if (lower > upper)
            return FALSE;
        for (guint value = lower; value <= upper; value++)
            result |= 1u << value;
    }
    *mask = result;
    return result != 0;
}

static void
state_only_registration_context_free (EregPolicyContext *context)
{
    g_clear_object (&context->network);
    g_clear_error (&context->failure);
    pecm30_ereg_lease_free (context->new_lease);
    g_free (context);
}

static void ereg_query (GTask *task);
static void ereg_restore (GTask *task);
static void ereg_parent_disable (GTask *task);

static gboolean
ereg_prepare_lease (GTask *task, GError **error)
{
    EregPolicyContext *context = g_task_get_task_data (task);
    GObject *modem = g_task_get_source_object (task);
    Pecm30EregLease *lease = g_object_get_data (modem, EREG_POLICY_DURABLE);
    g_autofree gchar *binding = pecm30_ereg_binding_load (error);

    if (!binding)
        return FALSE;
    if (lease) {
        if (GPOINTER_TO_UINT (g_object_get_data (modem, EREG_POLICY_OWNED)) != context->target_mode + 1) {
            g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG durable lease target mismatch");
            return FALSE;
        }
        return pecm30_ereg_lease_validate (lease, binding, error);
    }
    if (g_object_get_data (modem, EREG_POLICY_OWNED)) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG process ownership has no durable lease");
        return FALSE;
    }
    context->new_lease = pecm30_ereg_lease_open (binding, context->target_mode, error);
    return context->new_lease != NULL;
}

static gboolean
ereg_validate_lease (GTask *task, GError **error)
{
    EregPolicyContext *context = g_task_get_task_data (task);
    Pecm30EregLease *lease = g_object_get_data (g_task_get_source_object (task), EREG_POLICY_DURABLE);
    g_autofree gchar *binding = pecm30_ereg_binding_load (error);

    if (!binding)
        return FALSE;
    if (!lease)
        lease = context->new_lease;
    if (!lease) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG durable lease absent");
        return FALSE;
    }
    return pecm30_ereg_lease_validate (lease, binding, error);
}

static gboolean
ereg_claim_lease (GTask *task, GError **error)
{
    EregPolicyContext *context = g_task_get_task_data (task);
    GObject *modem = g_task_get_source_object (task);
    g_autofree gchar *binding = pecm30_ereg_binding_load (error);

    if (!binding)
        return FALSE;
    if (!context->new_lease)
        return ereg_validate_lease (task, error);
    if (!pecm30_ereg_lease_claim (context->new_lease, binding, error))
        return FALSE;
    g_object_set_data_full (modem, EREG_POLICY_DURABLE, g_steal_pointer (&context->new_lease),
                            (GDestroyNotify) pecm30_ereg_lease_free);
    g_object_set_data (modem, EREG_POLICY_OWNED, GUINT_TO_POINTER (context->target_mode + 1));
    mm_obj_msg (modem, "native EREG durable lease committed original 0 target %u before setter", context->target_mode);
    return TRUE;
}

static gboolean
ereg_release_lease (GTask *task, GError **error)
{
    GObject *modem = g_task_get_source_object (task);
    Pecm30EregLease *lease = g_object_get_data (modem, EREG_POLICY_DURABLE);
    g_autofree gchar *binding = pecm30_ereg_binding_load (error);

    if (!binding)
        return FALSE;
    if (!lease || !pecm30_ereg_lease_remove (lease, binding, error)) {
        if (!lease)
            g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG durable restoration ownership absent");
        return FALSE;
    }
    g_object_set_data (modem, EREG_POLICY_OWNED, NULL);
    g_object_set_data (modem, EREG_POLICY_DURABLE, NULL);
    return TRUE;
}

static void
ereg_complete (GTask *task, GError *error)
{
    GObject *modem = g_task_get_source_object (task);

    if (g_object_get_data (modem, EREG_POLICY_BUSY) == task)
        g_object_set_data (modem, EREG_POLICY_BUSY, NULL);
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
ereg_failed (GTask *task, GError *error)
{
    EregPolicyContext *context = g_task_get_task_data (task);
    GObject *modem = g_task_get_source_object (task);

    if (!context->restoring && context->setter_attempted && g_object_get_data (modem, EREG_POLICY_OWNED)) {
        context->failure = error;
        ereg_restore (task);
        return;
    }
    if (context->failure)
        g_prefix_error (&error, "original failure: %s; restore failed: ", context->failure->message);
    ereg_complete (task, error);
}

static void
ereg_set_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    EregPolicyContext *context = g_task_get_task_data (task);
    GError *error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);

    if (!response) {
        if (!error)
            g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG setter returned no result");
        g_prefix_error (&error, "EREG %s setter: ", context->restoring ? "restore" : "filter");
        ereg_failed (task, error);
        return;
    }
    context->verifying = TRUE;
    ereg_query (task);
}

static void
ereg_restore (GTask *task)
{
    EregPolicyContext *context = g_task_get_task_data (task);
    GError *error = NULL;

    context->restoring = TRUE;
    if (!ereg_validate_lease (task, &error)) {
        ereg_failed (task, error);
        return;
    }
    mm_base_modem_at_command_full (g_task_get_source_object (task), MM_IFACE_PORT_AT (context->network),
        "+EREG=0", 5, FALSE, FALSE, NULL, (GAsyncReadyCallback) ereg_set_ready, task);
}

static void
ereg_query_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    EregPolicyContext *context = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    guint mode;

    if (!ereg_validate_lease (task, error ? NULL : &error)) {
        if (!error)
            g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG binding changed during query");
        ereg_complete (task, g_steal_pointer (&error));
        return;
    }
    if (!response || !ereg_report_mode (response, &mode)) {
        if (!error)
            g_set_error (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                         "EREG read-only query failed; native response='%s'",
                         response ? response : "(null)");
        g_prefix_error (&error, "EREG %s query: ", context->restoring ? "restore" : context->verifying ? "readback" : "initial");
        ereg_failed (task, g_steal_pointer (&error));
        return;
    }
    if (context->restoring) {
        if (mode != 0) {
            ereg_failed (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG original mode0 not restored"));
            return;
        }
        if (!ereg_release_lease (task, &error)) {
            ereg_failed (task, g_steal_pointer (&error));
            return;
        }
        mm_obj_msg (modem, "native EREG original mode 0 restored on network DLCI3");
        if (context->recovering && !context->failure) {
            context->recovering = context->restoring = context->verifying = context->setter_attempted = FALSE;
            if (!ereg_prepare_lease (task, &error))
                ereg_complete (task, g_steal_pointer (&error));
            else
                ereg_query (task);
            return;
        }
        if (context->failure)
            ereg_complete (task, g_steal_pointer (&context->failure));
        else
            ereg_parent_disable (task);
        return;
    }
    if (context->verifying) {
        if (mode != context->target_mode) {
            ereg_failed (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG advertised filter mode not read back"));
            return;
        }
        mm_obj_msg (modem, "native EREG policy readback mode %u on network DLCI3; EPS policy unchanged", context->target_mode);
        ereg_complete (task, NULL);
        return;
    }
    if (context->disabling) {
        if (mode == context->target_mode)
            ereg_restore (task);
        else if (mode == 0) {
            if (!ereg_release_lease (task, &error)) {
                ereg_complete (task, g_steal_pointer (&error));
                return;
            }
            mm_obj_msg (modem, "native EREG original mode 0 restored on network DLCI3");
            ereg_parent_disable (task);
        } else
            ereg_complete (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG mode changed outside this policy; refusing restore"));
        return;
    }
    mm_obj_msg (modem, "native EREG initial mode %u on network DLCI3", mode);
    if (context->new_lease && pecm30_ereg_lease_existing (context->new_lease)) {
        if (mode != 0 && mode != context->target_mode) {
            ereg_complete (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG orphan lease has unknown external mode; refusing recovery"));
            return;
        }
        if (!ereg_claim_lease (task, &error)) {
            ereg_complete (task, g_steal_pointer (&error));
            return;
        }
        context->recovering = TRUE;
        mm_obj_msg (modem, "native EREG orphan lease claimed; restoring verified original mode 0 before reapply");
        ereg_restore (task);
        return;
    }
    if (mode == context->target_mode && GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (modem), EREG_POLICY_OWNED)) == mode + 1) {
        mm_obj_msg (modem, "native EREG policy readback mode %u on network DLCI3; EPS policy unchanged", context->target_mode);
        ereg_complete (task, NULL);
        return;
    }
    if (mode != 0) {
        ereg_complete (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG original mode is not the verified mode0 baseline"));
        return;
    }
    if (!ereg_claim_lease (task, &error)) {
        ereg_complete (task, g_steal_pointer (&error));
        return;
    }
    mm_obj_msg (modem, "native EREG lease requested original mode 0 target %u on network DLCI3", context->target_mode);
    context->setter_attempted = TRUE;
    {
        g_autofree gchar *command = g_strdup_printf ("+EREG=%u", context->target_mode);

        mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (context->network),
            command, 5, FALSE, FALSE, NULL, (GAsyncReadyCallback) ereg_set_ready, task);
    }
}

static void
ereg_query (GTask *task)
{
    EregPolicyContext *context = g_task_get_task_data (task);

    mm_base_modem_at_command_full (g_task_get_source_object (task), MM_IFACE_PORT_AT (context->network),
        "+EREG?", 5, FALSE, FALSE, NULL, (GAsyncReadyCallback) ereg_query_ready, task);
}

static void
ereg_parent_disable_ready (MMIfaceModem3gpp *modem, GAsyncResult *result, GTask *task)
{
    GError *error = NULL;

    if (!parent_3gpp_iface->disable_unsolicited_registration_events_finish (modem, result, &error) && !error)
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Parent registration disable returned no result");
    ereg_complete (task, error);
}

static void
ereg_parent_disable (GTask *task)
{
    EregPolicyContext *context = g_task_get_task_data (task);

    parent_3gpp_iface->disable_unsolicited_registration_events (g_task_get_source_object (task),
        context->cs_supported, context->ps_supported, context->eps_supported,
        (GAsyncReadyCallback) ereg_parent_disable_ready, task);
}


static void
ereg_capabilities_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    EregPolicyContext *context = g_task_get_task_data (task);
    GError *error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    guint mask;

    if (!response || !ereg_supported_modes (response, &mask)) {
        if (!error)
            g_set_error (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG capability response invalid: '%s'", response ? response : "(null)");
        g_prefix_error (&error, "EREG capability query: ");
        ereg_complete (task, error);
        return;
    }
    if (!(mask & 1u)) {
        ereg_complete (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "EREG restoration mode0 not advertised"));
        return;
    }
    if (mask & (1u << 9))
        context->target_mode = 9;
    else if (mask & (1u << 5))
        context->target_mode = 5;
    else {
        ereg_complete (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "No advertised original-RIL EREG filter mode"));
        return;
    }
    mm_obj_msg (modem, "native EREG advertised mask 0x%x selects mode %u on network DLCI3", mask, context->target_mode);
    if (!ereg_prepare_lease (task, &error)) {
        ereg_complete (task, error);
        return;
    }
    ereg_query (task);
}

static void
ereg_feature_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    EregPolicyContext *context = g_task_get_task_data (task);
    GError *error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    guint version;

    if (!response || !registration_feature_version (response, &version) || version != 5) {
        if (!error)
            g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "Native REG_REPORT_MODE is not unambiguous version5");
        g_prefix_error (&error, "EREG feature query: ");
        ereg_complete (task, error);
        return;
    }
    mm_obj_msg (modem, "native EREG feature gate REG_REPORT_MODE version 5 on network DLCI3");
    mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (context->network),
        "+EREG=?", 5, FALSE, FALSE, NULL, (GAsyncReadyCallback) ereg_capabilities_ready, task);
}

static void
registration_events_parent_ready (MMIfaceModem3gpp *modem, GAsyncResult *result, GTask *task)
{
    EregPolicyContext *context = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    MMPortSerialAt *network;

    if (!parent_3gpp_iface->enable_unsolicited_registration_events_finish (modem, result, &error)) {
        if (!error)
            g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Parent registration setup returned no result");
        ereg_complete (task, g_steal_pointer (&error));
        return;
    }
    if (!context->cs_supported) {
        ereg_complete (task, NULL);
        return;
    }
    network = pecm30_radio_peek_network (MM_BASE_MODEM (modem));
    if (!network) {
        ereg_complete (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "No native network port for CS registration policy"));
        return;
    }
    context->network = g_object_ref (network);
    mm_base_modem_at_command_full (MM_BASE_MODEM (modem), MM_IFACE_PORT_AT (context->network),
        "+EMDVER?", 5, FALSE, FALSE, NULL, (GAsyncReadyCallback) ereg_feature_ready, task);
}

static void
enable_state_only_cs_registration (MMIfaceModem3gpp *modem, gboolean cs, gboolean ps, gboolean eps,
                                    GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    EregPolicyContext *context = g_new0 (EregPolicyContext, 1);

    context->cs_supported = cs;
    context->ps_supported = ps;
    context->eps_supported = eps;
    g_task_set_task_data (task, context, (GDestroyNotify) state_only_registration_context_free);
    if (!parent_3gpp_iface || !parent_3gpp_iface->enable_unsolicited_registration_events ||
        !parent_3gpp_iface->enable_unsolicited_registration_events_finish ||
        !parent_3gpp_iface->disable_unsolicited_registration_events ||
        !parent_3gpp_iface->disable_unsolicited_registration_events_finish) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "Parent registration setup is unavailable");
        g_object_unref (task);
        return;
    }
    if (g_object_get_data (G_OBJECT (modem), EREG_POLICY_BUSY)) {
        ereg_complete (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG policy operation already pending"));
        return;
    }
    g_object_set_data (G_OBJECT (modem), EREG_POLICY_BUSY, task);
    parent_3gpp_iface->enable_unsolicited_registration_events (modem, cs, ps, eps,
        (GAsyncReadyCallback) registration_events_parent_ready, task);
}

static gboolean
enable_state_only_cs_registration_finish (MMIfaceModem3gpp *modem, GAsyncResult *result, GError **error)
{
    g_autoptr(GError) local_error = NULL;

    if (!g_task_propagate_boolean (G_TASK (result), &local_error)) {
        mm_obj_warn (modem, "native EREG policy operation failed: %s", local_error->message);
        g_propagate_error (error, g_steal_pointer (&local_error));
        return FALSE;
    }
    return TRUE;
}

static void
disable_state_only_cs_registration (MMIfaceModem3gpp *modem, gboolean cs, gboolean ps, gboolean eps,
                                    GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    EregPolicyContext *context = g_new0 (EregPolicyContext, 1);
    MMPortSerialAt *network;

    context->cs_supported = cs;
    context->ps_supported = ps;
    context->eps_supported = eps;
    context->disabling = TRUE;
    g_task_set_task_data (task, context, (GDestroyNotify) state_only_registration_context_free);
    if (!parent_3gpp_iface || !parent_3gpp_iface->disable_unsolicited_registration_events ||
        !parent_3gpp_iface->disable_unsolicited_registration_events_finish ||
        g_object_get_data (G_OBJECT (modem), EREG_POLICY_BUSY)) {
        ereg_complete (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "EREG disable unavailable or policy operation pending"));
        return;
    }
    g_object_set_data (G_OBJECT (modem), EREG_POLICY_BUSY, task);
    if (!g_object_get_data (G_OBJECT (modem), EREG_POLICY_OWNED)) {
        ereg_parent_disable (task);
        return;
    }
    network = pecm30_radio_peek_network (MM_BASE_MODEM (modem));
    if (!network) {
        ereg_complete (task, g_error_new_literal (MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Native network port unavailable for EREG restore"));
        return;
    }
    context->network = g_object_ref (network);
    context->target_mode = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (modem), EREG_POLICY_OWNED)) - 1;
    {
        GError *error = NULL;

        if (!ereg_prepare_lease (task, &error)) {
            ereg_complete (task, error);
            return;
        }
    }
    ereg_query (task);
}

static void
iface_3gpp_init (MMIfaceModem3gppInterface *iface)
{
    parent_3gpp_iface = g_type_interface_peek_parent (iface);
    pecm30_radio_3gpp_iface_init (iface);
    iface->run_registration_checks = run_registration_checks;
    iface->run_registration_checks_finish = run_registration_checks_finish;
    iface->enable_unsolicited_registration_events = enable_state_only_cs_registration;
    iface->enable_unsolicited_registration_events_finish = enable_state_only_cs_registration_finish;
    iface->disable_unsolicited_registration_events = disable_state_only_cs_registration;
    iface->disable_unsolicited_registration_events_finish = enable_state_only_cs_registration_finish;
}

static gboolean messaging_storage_probe (GTask *task);

static void
messaging_storage_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GArray) mem1 = NULL;
    g_autoptr(GArray) mem2 = NULL;
    g_autoptr(GArray) mem3 = NULL;
    const gchar *response = mm_base_modem_at_command_finish (modem, result, &error);
    guint remaining = GPOINTER_TO_UINT (g_task_get_task_data (task));

    if (!response && remaining && error && error->domain == MM_MOBILE_EQUIPMENT_ERROR &&
        (error->code == MM_MOBILE_EQUIPMENT_ERROR_UNKNOWN || error->code == MM_MOBILE_EQUIPMENT_ERROR_SIM_BUSY)) {
        g_task_set_task_data (task, GUINT_TO_POINTER (remaining - 1), NULL);
        g_timeout_add_seconds (1, (GSourceFunc) messaging_storage_probe, task);
        return;
    }
    if (error)
        g_task_return_error (task, g_steal_pointer (&error));
    else if (!response || !mm_3gpp_parse_cpms_test_response (response, &mem1, &mem2, &mem3, &error)) {
        if (error)
            g_task_return_error (task, g_steal_pointer (&error));
        else
            g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "Invalid SMS storage capabilities");
    } else if (!mem1 || !mem2 || !mem3 || !mem1->len || !mem2->len || !mem3->len)
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "SMS storage capabilities were not returned");
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static gboolean
messaging_storage_probe (GTask *task)
{
    mm_base_modem_at_command (g_task_get_source_object (task), "+CPMS=?", 5, FALSE,
                              (GAsyncReadyCallback) messaging_storage_ready, task);
    return G_SOURCE_REMOVE;
}

static void
messaging_parent_ready (MMIfaceModemMessaging *self, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;

    if (!parent_messaging_iface->check_support_finish (self, result, &error)) {
        if (error)
            g_task_return_error (task, g_steal_pointer (&error));
        else
            g_task_return_boolean (task, FALSE);
        g_object_unref (task);
        return;
    }
    messaging_storage_probe (task);
}

static void
messaging_check_support (MMIfaceModemMessaging *self, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);

    g_task_set_task_data (task, GUINT_TO_POINTER (30), NULL);
    parent_messaging_iface->check_support (self, (GAsyncReadyCallback) messaging_parent_ready, task);
}

static gboolean
messaging_check_support_finish (MMIfaceModemMessaging *self, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

static MMBaseSms *
create_sms (MMIfaceModemMessaging *self)
{
    return mm_sms_pecm30_new (MM_BASE_MODEM (self));
}

static void
messaging_cleanup_ready (MMIfaceModemMessaging *self, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;

    if (!parent_messaging_iface->cleanup_unsolicited_events_finish (self, result, &error))
        g_task_return_error (task, g_steal_pointer (&error));
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
messaging_cleanup_events (MMIfaceModemMessaging *self, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);

    pecm30_sms_receive_disable (MM_BASE_MODEM (self));
    parent_messaging_iface->cleanup_unsolicited_events (self, (GAsyncReadyCallback) messaging_cleanup_ready, task);
}

static void
iface_messaging_init (MMIfaceModemMessagingInterface *iface)
{
    parent_messaging_iface = g_type_interface_peek_parent (iface);
    iface->check_support = messaging_check_support;
    iface->check_support_finish = messaging_check_support_finish;
    iface->create_sms = create_sms;
    iface->enable_unsolicited_events = pecm30_sms_receive_enable;
    iface->enable_unsolicited_events_finish = pecm30_sms_receive_enable_finish;
    iface->cleanup_unsolicited_events = messaging_cleanup_events;
    iface->cleanup_unsolicited_events_finish = messaging_check_support_finish;
}

static void
voice_support_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    MMBroadbandModemPecm30 *self = (MMBroadbandModemPecm30 *) modem;
    g_autoptr(GError) error = NULL;

    self->clcc_supported = !!mm_base_modem_at_command_finish (modem, result, &error);
    if (error)
        g_task_return_error (task, g_steal_pointer (&error));
    else {
        g_object_set (self, MM_IFACE_MODEM_VOICE_PERIODIC_CALL_LIST_CHECK_DISABLED, FALSE,
                      MM_IFACE_MODEM_VOICE_INDICATION_CALL_LIST_RELOAD_ENABLED, TRUE, NULL);
        g_task_return_boolean (task, TRUE);
    }
    g_object_unref (task);
}

static void
voice_check_support (MMIfaceModemVoice *self, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);

    mm_base_modem_at_command (MM_BASE_MODEM (self), "+CLCC=?", 5, FALSE,
                              (GAsyncReadyCallback) voice_support_ready, task);
}

static gboolean
voice_check_support_finish (MMIfaceModemVoice *self, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

static MMBaseCall *
create_call (MMIfaceModemVoice *modem, MMCallDirection direction, const gchar *number)
{
    MMBroadbandModemPecm30 *self = (MMBroadbandModemPecm30 *) modem;

    return mm_base_call_new (MM_BASE_MODEM (self), direction, number,
                             self->clcc_supported, self->clcc_supported, self->clcc_supported);
}

#include "mm-ims-voice-pecm30.inc"

static void
voice_events_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    MMBroadbandModemPecm30 *self = (MMBroadbandModemPecm30 *) modem;
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_finish (modem, result, &error);

    pecm30_voice_armed (self, task, response, error);
    g_object_unref (task);
}

static void
voice_enable_events (MMIfaceModemVoice *self, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);

    if (!pecm30_voice_arm ((MMBroadbandModemPecm30 *) self, task)) {
        g_object_unref (task);
        return;
    }
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+ECPI=4294967295", 10, FALSE,
                              (GAsyncReadyCallback) voice_events_ready, task);
}

static void
voice_disable_events (MMIfaceModemVoice *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    MMBroadbandModemPecm30 *self = (MMBroadbandModemPecm30 *) modem;
    GTask *task = g_task_new (self, NULL, callback, user_data);

    pecm30_voice_disarm (self);
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
iface_voice_init (MMIfaceModemVoiceInterface *iface)
{
    pecm30_voice_parent = g_type_interface_peek_parent (iface);
    iface->load_call_list = pecm30_voice_poll;
    iface->load_call_list_finish = pecm30_voice_poll_finish;
    iface->check_support = voice_check_support;
    iface->check_support_finish = voice_check_support_finish;
    iface->setup_in_call_audio_channel = pecm30_mm_speech_setup_audio;
    iface->setup_in_call_audio_channel_finish = pecm30_mm_speech_setup_audio_finish;
    iface->cleanup_in_call_audio_channel = pecm30_mm_speech_cleanup_audio;
    iface->cleanup_in_call_audio_channel_finish = pecm30_mm_speech_cleanup_audio_finish;
    iface->create_call = create_call;
    iface->enable_unsolicited_events = voice_enable_events;
    iface->enable_unsolicited_events_finish = voice_check_support_finish;
    iface->disable_unsolicited_events = voice_disable_events;
    iface->disable_unsolicited_events_finish = voice_check_support_finish;
}

static void
parent_initialization_ready (MMBroadbandModem *self, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    gpointer context;

    context = MM_BROADBAND_MODEM_CLASS (mm_broadband_modem_pecm30_parent_class)->initialization_started_finish (self, result, &error);
    if (error)
        g_task_return_error (task, g_steal_pointer (&error));
    else
        g_task_return_pointer (task, context, NULL);
    g_object_unref (task);
}

static void
start_parent_initialization (GTask *task)
{
    MMBroadbandModem *self = g_task_get_source_object (task);

    MM_BROADBAND_MODEM_CLASS (mm_broadband_modem_pecm30_parent_class)->initialization_started (
        self, (GAsyncReadyCallback) parent_initialization_ready, task);
}

static gboolean wait_sim_ready (GTask *task);

static void
sim_ready_checked (MMBaseModem *self, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_finish (self, result, &error);
    guint remaining = GPOINTER_TO_UINT (g_task_get_task_data (task));

    if (response || !g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_SIM_BUSY)) {
        if (error && !g_error_matches (error, MM_MOBILE_EQUIPMENT_ERROR, MM_MOBILE_EQUIPMENT_ERROR_SIM_NOT_INSERTED)) {
            g_task_return_error (task, g_steal_pointer (&error));
            g_object_unref (task);
        } else {
            start_parent_initialization (task);
        }
        return;
    }
    if (!remaining) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_RETRY, "SIM remained busy after radio power-up");
        g_object_unref (task);
        return;
    }
    g_task_set_task_data (task, GUINT_TO_POINTER (remaining - 1), NULL);
    g_timeout_add_seconds (1, (GSourceFunc) wait_sim_ready, task);
}

static gboolean
wait_sim_ready (GTask *task)
{
    mm_base_modem_at_command (g_task_get_source_object (task), "+CPIN?", 5, FALSE,
                              (GAsyncReadyCallback) sim_ready_checked, task);
    return G_SOURCE_REMOVE;
}

static void
radio_powered (MMBaseModem *self, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;

    if (!mm_base_modem_at_command_finish (self, result, &error)) {
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    wait_sim_ready (task);
}

static void
radio_checked (MMBaseModem *self, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_finish (self, result, &error);

    if (!response) {
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    if (!g_strcmp0 (response, "+CFUN: 1")) {
        wait_sim_ready (task);
        return;
    }
    mm_base_modem_at_command (self, "+CFUN=1", 10, FALSE,
                              (GAsyncReadyCallback) radio_powered, task);
}

static void
extended_errors_ready (MMBaseModem *self, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;

    if (!mm_base_modem_at_command_finish (self, result, &error)) {
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    mm_base_modem_at_command (self, "+CFUN?", 5, FALSE,
                              (GAsyncReadyCallback) radio_checked, task);
}

static void
initialization_started (MMBroadbandModem *self, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);

    g_task_set_task_data (task, GUINT_TO_POINTER (30), NULL);
    mm_base_modem_at_command (MM_BASE_MODEM (self), "+CMEE=1", 5, FALSE,
                              (GAsyncReadyCallback) extended_errors_ready, task);
}

static gpointer
initialization_started_finish (MMBroadbandModem *self, GAsyncResult *result, GError **error)
{
    return g_task_propagate_pointer (G_TASK (result), error);
}

static void
registration_received (MMPortSerialAt *port, GMatchInfo *match, MMBroadbandModem *self)
{
    g_autofree gchar *response = g_match_info_fetch (match, 0);
    guint state, access;
    gulong tracking_area, cell;

    if (pecm30_parse_registration (response, &state, &access, &tracking_area, &cell))
        update_registration (MM_IFACE_MODEM_3GPP (self), state, access, tracking_area, cell);
}

static void
relay_unsolicited (MMPortSerialAt *port, GMatchInfo *match, MMBroadbandModemPecm30 *self)
{
    MMPortSerialAt *primary = mm_base_modem_peek_port_primary (MM_BASE_MODEM (self));
    g_autofree gchar *wire = g_match_info_fetch (match, 0);
    g_autoptr(GByteArray) buffer = NULL;
    MMPortSerialClass *serial;

    if (!primary || primary == port || !wire || strlen (wire) > 1024)
        return;
    serial = MM_PORT_SERIAL_GET_CLASS (primary);
    if (!serial->parse_unsolicited)
        return;
    buffer = g_byte_array_new ();
    g_byte_array_append (buffer, (const guint8 *) wire, strlen (wire));
    serial->parse_unsolicited (MM_PORT_SERIAL (primary), buffer);
}

static void
setup_native_urc_port (MMBroadbandModemPecm30 *self)
{
    const gchar *names[] = { "gsmtty2", "gsmtty5", "gsmtty44", "gsmtty58" };
    MMPortSerialAt **leases[] = { &self->notification_port, &self->sms_port, &self->urc_port, &self->ims_data_port };

    for (guint index = 0; index < G_N_ELEMENTS (names); index++) {
        MMPort *port;
        g_autoptr(GError) error = NULL;
        g_autoptr(GRegex) regex = NULL;

        if (*leases[index])
            continue;
        port = mm_base_modem_get_port (MM_BASE_MODEM (self), names[index]);
        if (!port)
            continue;
        if (!MM_IS_PORT_SERIAL_AT (port)) {
            g_object_unref (port);
            continue;
        }
        *leases[index] = MM_PORT_SERIAL_AT (port);
        if (!g_strcmp0 (names[index], "gsmtty58"))
            g_object_set (port, MM_PORT_SERIAL_SEND_DELAY, (guint64) 0, NULL);
        g_object_set (port, MM_PORT_SERIAL_AT_INIT_SEQUENCE_ENABLED, FALSE, NULL);
        if (!mm_port_serial_open (MM_PORT_SERIAL (port), &error)) {
            mm_obj_warn (self, "Couldn't open native unsolicited port %s: %s", names[index], error->message);
            g_clear_object (leases[index]);
            continue;
        }
        regex = g_regex_new (
            "\\r\\n(?:\\+CMTI:[^\\r\\n]{1,128}|\\+CDSI:[^\\r\\n]{1,128}|"
            "RING|\\+CRING:[^\\r\\n]{1,128}|\\+CLIP:[^\\r\\n]{1,256}|\\+CCWA:[^\\r\\n]{1,256}|"
            "NO CARRIER|BUSY|NO ANSWER|NO DIALTONE)\\r\\n",
            G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
        mm_port_serial_at_add_unsolicited_msg_handler (*leases[index], regex,
            (MMPortSerialAtUnsolicitedMsgFn) relay_unsolicited, self, NULL);
        g_clear_pointer (&regex, g_regex_unref);
        regex = mm_3gpp_cds_regex_get ();
        mm_port_serial_at_add_unsolicited_msg_handler (*leases[index], regex,
            (MMPortSerialAtUnsolicitedMsgFn) relay_unsolicited, self, NULL);
    }
}

static gboolean
telephony_response_parser (gpointer parser, GString *response, gpointer log_object, GError **error)
{
    pecm30_normalize_cpms (response);
    return mm_serial_parser_v1_parse (parser, response, log_object, error);
}

static void
setup_telephony_parser (MMPortSerialAt *port)
{
    mm_port_serial_at_set_response_parser (port, telephony_response_parser,
        mm_serial_parser_v1_new (), mm_serial_parser_v1_destroy);
}

static void
periodic_registration_ready (MMIfaceModem3gpp *modem, GAsyncResult *result,
                              MMBroadbandModemPecm30 *self)
{
    g_autoptr(GError) error = NULL;

    if (!mm_iface_modem_3gpp_run_registration_checks_finish (modem, result, &error))
        mm_obj_dbg (self, "Periodic native registration check failed: %s", error->message);
    else
        pecm30_radio_recovery_check (MM_BASE_MODEM (self));
    self->registration_poll_pending = FALSE;
    g_object_unref (self);
}

static gboolean
periodic_registration_check (MMBroadbandModemPecm30 *self)
{
    g_autoptr(GObject) skeleton = NULL;

    g_object_get (self, MM_IFACE_MODEM_DBUS_SKELETON, &skeleton, NULL);
    if (skeleton && mm_gdbus_modem_get_state (MM_GDBUS_MODEM (skeleton)) >= MM_MODEM_STATE_ENABLED &&
        !self->registration_poll_pending) {
        self->registration_poll_pending = TRUE;
        mm_iface_modem_3gpp_run_registration_checks (MM_IFACE_MODEM_3GPP (self),
            (GAsyncReadyCallback) periodic_registration_ready, g_object_ref (self));
    }
    return G_SOURCE_CONTINUE;
}

static void
sim_swap_check_ready (MMIfaceModem *modem, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GError) error = NULL;

    if (!mm_iface_modem_check_for_sim_swap_finish (modem, result, &error))
        mm_obj_warn (modem, "SIM swap check failed: %s", error->message);
    else
        mm_obj_info (modem, "SIM swap check completed");
}

static void
sim_state_received (MMPortSerialAt *port, GMatchInfo *match, MMBroadbandModemPecm30 *self)
{
    g_autofree gchar *response = g_match_info_fetch (match, 0);
    g_autoptr(GObject) skeleton = NULL;
    MMModemState state = MM_MODEM_STATE_UNKNOWN;
    gint64 now = g_get_monotonic_time ();
    g_autofree gchar *line = g_strstrip (g_strdup (response));

    g_object_get (self, MM_IFACE_MODEM_DBUS_SKELETON, &skeleton, NULL);
    if (skeleton)
        state = mm_gdbus_modem_get_state (MM_GDBUS_MODEM (skeleton));
    if (state < MM_MODEM_STATE_ENABLED) {
        mm_obj_dbg (self, "ignoring SIM state indication while modem state is %d: %s", (gint) state, line);
        return;
    }
    if (self->sim_event_last && now - self->sim_event_last < 5 * G_USEC_PER_SEC) {
        mm_obj_dbg (self, "coalescing SIM state indication: %s", line);
        return;
    }
    self->sim_event_last = now;
    mm_obj_info (self, "SIM state indication: %s; checking for SIM swap", line);
    mm_iface_modem_check_for_sim_swap (MM_IFACE_MODEM (self), (GAsyncReadyCallback) sim_swap_check_ready, NULL);
}

static void
setup_ports (MMBroadbandModem *self)
{
    static const gchar *urcs[] = {
        "EDMFAPP", "ESMLSTATUS", "ECPIN", "ETESTSIM", "ESBPID", "ESIMIND",
        "ESIMAPP", "EIND", "ECAPABILITY", "CIREPI", "CNEM5G", "EDRETRY",
        "EUSIM", "ESIMECC", "ECEMODE", "ECEVDP", "EPOK", "ECT3G", "EWIFIPDNACT", "EAPNINFO", "EXCAPRCN",
    };
    MMPortSerialAt *port;
    guint index;

    MM_BROADBAND_MODEM_CLASS (mm_broadband_modem_pecm30_parent_class)->setup_ports (self);
    pecm30_radio_setup (MM_BASE_MODEM (self));
    if (!((MMBroadbandModemPecm30 *) self)->registration_poll_source)
        ((MMBroadbandModemPecm30 *) self)->registration_poll_source = g_timeout_add_seconds (30,
            (GSourceFunc) periodic_registration_check, self);
    setup_native_urc_port ((MMBroadbandModemPecm30 *) self);
    pecm30_sms_receive_setup (MM_BASE_MODEM (self));
    pecm30_ims_setup (MM_BASE_MODEM (self));
    pecm30_mm_speech_setup (MM_BASE_MODEM (self));
    pecm30_mm_speech_platform_setup (MM_BASE_MODEM (self));
    port = mm_base_modem_peek_port_primary (MM_BASE_MODEM (self));
    if (!port)
        return;
    setup_telephony_parser (port);
    {
        g_autoptr(GRegex) registration = g_regex_new (
            "\\r\\n\\+CEREG:\\s*[0-9]{1,2}(?:,\\s*\"[^\\r\\n]*)?\\r\\n",
            G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);

        mm_port_serial_at_add_unsolicited_msg_handler (port, registration,
            (MMPortSerialAtUnsolicitedMsgFn) registration_received, self, NULL);
    }
    for (index = 0; index < G_N_ELEMENTS (urcs); index++) {
        if (!g_strcmp0 (urcs[index], "EUSIM"))
            continue;
        if ((!g_strcmp0 (urcs[index], "EAPNINFO") || !g_strcmp0 (urcs[index], "EDRETRY") || !g_strcmp0 (urcs[index], "CIREPI")) &&
            (MMPort *) port == mm_base_modem_peek_port (MM_BASE_MODEM (self), "gsmtty1"))
            continue;
        g_autofree gchar *pattern = g_strdup_printf ("\\r\\n\\+%s:[^\\r\\n]*\\r\\n", urcs[index]);
        g_autoptr(GRegex) regex = g_regex_new (pattern, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);

        mm_port_serial_at_add_unsolicited_msg_handler (port, regex, NULL, NULL, NULL);
    }
    {
        g_autoptr(GRegex) sim_state = g_regex_new ("\\r\\n\\+EUSIM:[^\\r\\n]*\\r\\n",
            G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
        MMPortSerialAt *sim_ports[] = { port, ((MMBroadbandModemPecm30 *) self)->notification_port };

        for (index = 0; index < G_N_ELEMENTS (sim_ports); index++) {
            if (sim_ports[index])
                mm_port_serial_at_add_unsolicited_msg_handler (sim_ports[index], sim_state,
                    (MMPortSerialAtUnsolicitedMsgFn) sim_state_received, self, NULL);
        }
    }
    {
        const gchar *names[] = { "gsmtty1", "gsmtty2", "gsmtty45", "gsmtty44", "ttyCCCI0" };
        g_autoptr(GRegex) progress = g_regex_new ("\\r\\n\\+(?:ECPI|EAIC):[^\\r\\n]{1,512}\\r\\n",
            G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);

        for (guint position = 0; position < G_N_ELEMENTS (names); position++) {
            MMPort *channel = mm_base_modem_peek_port (MM_BASE_MODEM (self), names[position]);

            if (channel && MM_IS_PORT_SERIAL_AT (channel))
                mm_port_serial_at_add_unsolicited_msg_handler (MM_PORT_SERIAL_AT (channel), progress,
                    (MMPortSerialAtUnsolicitedMsgFn) call_progress_received, self, NULL);
        }
    }
}

static void
dispose (GObject *object)
{
    MMBroadbandModemPecm30 *self = (MMBroadbandModemPecm30 *) object;

    self->voice_disposed = TRUE;
    pecm30_voice_disarm (self);
    pecm30_sms_receive_dispose (MM_BASE_MODEM (self));
    pecm30_mm_speech_platform_dispose (MM_BASE_MODEM (self));
    pecm30_mm_speech_dispose (MM_BASE_MODEM (self));
    pecm30_ims_dispose (MM_BASE_MODEM (self));
    pecm30_radio_dispose (MM_BASE_MODEM (self));
    if (self->registration_poll_source) {
        g_source_remove (self->registration_poll_source);
        self->registration_poll_source = 0;
    }
    if (self->call_reload_source) {
        g_source_remove (self->call_reload_source);
        self->call_reload_source = 0;
    }
    if (self->urc_port) {
        mm_port_serial_close (MM_PORT_SERIAL (self->urc_port));
        g_clear_object (&self->urc_port);
    }
    if (self->notification_port) {
        mm_port_serial_close (MM_PORT_SERIAL (self->notification_port));
        g_clear_object (&self->notification_port);
    }
    if (self->sms_port) {
        mm_port_serial_close (MM_PORT_SERIAL (self->sms_port));
        g_clear_object (&self->sms_port);
    }
    if (self->ims_data_port) {
        mm_port_serial_close (MM_PORT_SERIAL (self->ims_data_port));
        g_clear_object (&self->ims_data_port);
    }
    G_OBJECT_CLASS (mm_broadband_modem_pecm30_parent_class)->dispose (object);
}

static void
mm_broadband_modem_pecm30_init (MMBroadbandModemPecm30 *self)
{
}

#include "mm-ims-shutdown-pecm30.inc"
#include "mm-speech-disable-pecm30.inc"

static void
mm_broadband_modem_pecm30_class_init (MMBroadbandModemPecm30Class *klass)
{
    MMBaseModemClass *base_modem_class = MM_BASE_MODEM_CLASS (klass);

    pecm30_ims_dbus_class_init (G_OBJECT_CLASS (klass));
    ims_parent_modem_class = MM_BASE_MODEM_CLASS (mm_broadband_modem_pecm30_parent_class);
    base_modem_class->disable = disable_with_speech;
    base_modem_class->disable_finish = disable_with_speech_finish;
    G_OBJECT_CLASS (klass)->dispose = dispose;
    MM_BROADBAND_MODEM_CLASS (klass)->setup_ports = setup_ports;
    MM_BROADBAND_MODEM_CLASS (klass)->initialization_started = initialization_started;
    MM_BROADBAND_MODEM_CLASS (klass)->initialization_started_finish = initialization_started_finish;
}

#define MM_TYPE_PLUGIN_PECM30 (mm_plugin_pecm30_get_type ())
MM_DEFINE_PLUGIN (PECM30, pecm30, Pecm30)

static MMBaseModem *
create_modem (MMPlugin *self, const gchar *uid, const gchar *physdev,
               const gchar **drivers, guint16 vendor, guint16 product,
               guint16 subsystem_vendor, guint16 subsystem_device,
               GList *probes, GError **error)
{
    GTypeQuery query;

    g_type_query (MM_TYPE_BROADBAND_MODEM, &query);
    if (query.class_size != sizeof (MMBroadbandModemClass) ||
        query.instance_size != sizeof (MMBroadbandModem)) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                             "PECM30 plugin was built for a different ModemManager class ABI");
        return NULL;
    }
    return g_object_new (mm_broadband_modem_pecm30_get_type (),
                         MM_BASE_MODEM_DEVICE, uid,
                         MM_BASE_MODEM_PHYSDEV, physdev,
                         MM_BASE_MODEM_DRIVERS, drivers,
                         MM_BASE_MODEM_PLUGIN, mm_plugin_get_name (self),
                         MM_BASE_MODEM_VENDOR_ID, vendor,
                         MM_BASE_MODEM_PRODUCT_ID, product,
                         MM_BASE_MODEM_DATA_NET_SUPPORTED, TRUE,
                         MM_BASE_MODEM_DATA_TTY_SUPPORTED, TRUE,
                         NULL);
}

static gboolean
native_probe_init_finish (MMPortProbe *probe, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
native_probe_init (MMPortProbe *probe, MMPortSerialAt *port, GCancellable *cancellable,
                   GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (probe, cancellable, callback, user_data);

    if ((!g_strcmp0 (mm_port_probe_get_port_name (probe), "gsmtty44") ||
         !g_strcmp0 (mm_port_probe_get_port_name (probe), "gsmtty2") ||
         !g_strcmp0 (mm_port_probe_get_port_name (probe), "gsmtty5") ||
         !g_strcmp0 (mm_port_probe_get_port_name (probe), "gsmtty58")) &&
        g_file_test ("/run/pecm30-gsm-mux/ready.json", G_FILE_TEST_IS_REGULAR)) {
        g_object_set (port, MM_PORT_SERIAL_AT_INIT_SEQUENCE_ENABLED, FALSE, NULL);
        mm_port_probe_set_result_at (probe, TRUE);
    }
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

MM_PLUGIN_NAMED_CREATOR_SCOPE MMPlugin *
mm_plugin_create_pecm30 (void)
{
    static const gchar *subsystems[] = { "tty", "net", NULL };
    static const gchar *tags[] = { "ID_MM_PECM30", NULL };
    static const MMAsyncMethod custom_init = {
        .async = G_CALLBACK (native_probe_init),
        .finish = G_CALLBACK (native_probe_init_finish),
    };

    return g_object_new (MM_TYPE_PLUGIN_PECM30,
                         MM_PLUGIN_NAME, "PECM30",
                         MM_PLUGIN_ALLOWED_SUBSYSTEMS, subsystems,
                         MM_PLUGIN_ALLOWED_UDEV_TAGS, tags,
                         MM_PLUGIN_ALLOWED_AT, TRUE,
                         MM_PLUGIN_CUSTOM_INIT, &custom_init,
                         NULL);
}

static void
mm_plugin_pecm30_init (MMPluginPecm30 *self)
{
}

static gboolean
grab_port (MMPlugin *plugin, MMBaseModem *modem, MMPortProbe *probe, GError **error)
{
    MMKernelDevice *port = mm_port_probe_peek_port (probe);
    const gchar *name = mm_kernel_device_get_name (port);
    MMPortSerialAtFlag flags = MM_PORT_SERIAL_AT_FLAG_NONE_NO_GENERIC;

    if (!g_strcmp0 (mm_kernel_device_get_subsystem (port), "net"))
        return mm_base_modem_grab_port (modem, port, MM_PORT_TYPE_NET, MM_PORT_SERIAL_AT_FLAG_NONE, error);
    if (!g_strcmp0 (name, "gsmtty1") || !g_strcmp0 (name, "ttyCCCI0"))
        flags = MM_PORT_SERIAL_AT_FLAG_PRIMARY;
    else if (!g_strcmp0 (name, "gsmtty45"))
        flags = MM_PORT_SERIAL_AT_FLAG_SECONDARY;
    else if (g_strcmp0 (name, "gsmtty44") && g_strcmp0 (name, "gsmtty2") && g_strcmp0 (name, "gsmtty5") && g_strcmp0 (name, "gsmtty58")) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "Unexpected PECM30 AT channel");
        return FALSE;
    }
    return mm_base_modem_grab_port (modem, port, MM_PORT_TYPE_AT, flags, error);
}

static void
mm_plugin_pecm30_class_init (MMPluginPecm30Class *klass)
{
    MM_PLUGIN_CLASS (klass)->create_modem = create_modem;
    MM_PLUGIN_CLASS (klass)->grab_port = grab_port;
}

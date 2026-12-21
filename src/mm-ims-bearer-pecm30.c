#include <config.h>
#include "mm-ims-bearer-pecm30.h"
#include "mm-ims-control-pecm30.h"
#include "pecm30-ims-notify-lease.h"
#include "mm-base-modem-at.h"
#include "mm-log-object.h"

typedef enum {
    IMS_BEARER_PASSIVE,
    IMS_BEARER_ENABLING,
    IMS_BEARER_ENABLED,
    IMS_BEARER_DISABLING,
    IMS_BEARER_FAULTED,
} ImsBearerMode;

typedef enum {
    IMS_BEARER_ENABLE_COMMAND,
    IMS_BEARER_DISABLE_COMMAND,
    IMS_BEARER_REPLY_COMMAND,
} ImsBearerOperation;

typedef struct {
    guint64 epoch;
    gchar *key;
    gchar *identity;
    gchar *command;
} ImsBearerReply;

typedef struct {
    MMBaseModem *modem;
    guint64 generation;
    guint64 epoch;
    ImsBearerMode mode;
    gboolean write_pending;
    gboolean disable_revoked;
    gboolean notification_mode_uncertain;
    gboolean subscription_attempted;
    gboolean recovered_intent;
    gboolean recovery_suspended;
    gboolean interface_held;
    GQueue replies;
    ImsBearerReply *active;
    GTask *enable_task;
    GTask *disable_task;
    guint acknowledged;
    guint discarded;
    gchar *failure;
    Pecm30ImsNotifyLease *lease;
    MMPort *port;
    gchar *binding;
} ImsBearerControl;

typedef struct {
    MMBaseModem *modem;
    guint64 generation;
    ImsBearerOperation operation;
    ImsBearerReply *reply;
} ImsBearerCommand;

struct _Pecm30ImsBearerRecovery {
    MMBaseModem *modem;
    MMPort *port;
    guint64 generation;
    gchar *binding;
    Pecm30ImsNotifyLease *lease;
};

static guint64 ims_bearer_generation;

static ImsBearerControl *
ims_bearer_get (MMBaseModem *modem)
{
    return g_object_get_data (G_OBJECT (modem), "pecm30-ims-bearer");
}

static void
ims_bearer_reply_free (ImsBearerReply *reply)
{
    if (!reply)
        return;
    g_free (reply->key);
    g_free (reply->identity);
    g_free (reply->command);
    g_free (reply);
}

static void
ims_bearer_complete (GTask **operation, const GError *error)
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
ims_bearer_free (ImsBearerControl *control)
{
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "IMS bearer owner was disposed; modem subscription cleanup is not proved");

    ims_bearer_complete (&control->enable_task, error);
    ims_bearer_complete (&control->disable_task, error);
    g_queue_clear_full (&control->replies, (GDestroyNotify) ims_bearer_reply_free);
    g_free (control->failure);
    pecm30_ims_notify_lease_free (control->lease);
    g_clear_object (&control->port);
    g_free (control->binding);
    g_free (control);
}

static gboolean
ims_bearer_validate_lease (ImsBearerControl *control, GError **error)
{
    g_autofree gchar *binding = pecm30_ims_notify_binding_load (error);

    if (!binding)
        return FALSE;
    if (!control->lease) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "IMS bearer notification intent is not durably owned");
        return FALSE;
    }
    if (!control->port || mm_base_modem_peek_port (control->modem, "gsmtty58") != control->port) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Original IMS bearer port changed");
        return FALSE;
    }
    return pecm30_ims_notify_lease_validate (control->lease, binding, error);
}

static gboolean
ims_bearer_claim_lease (ImsBearerControl *control, const gchar *binding, const gchar *transaction, GError **error)
{
    control->binding = pecm30_ims_notify_binding_load (error);
    if (!control->binding)
        return FALSE;
    if (g_strcmp0 (control->binding, binding)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "IMS configuration/notification physical generation changed before subscription");
        return FALSE;
    }
    control->lease = pecm30_ims_notify_lease_open (control->binding, 1, error);
    if (!control->lease)
        return FALSE;
    if (pecm30_ims_notify_lease_existing (control->lease)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_EXISTS, "Prior IMS notification intent has no proved cleanup; refusing adoption or replay");
        return FALSE;
    }
    return pecm30_ims_notify_lease_prepare (control->lease, 0, transaction, error) &&
           pecm30_ims_notify_lease_claim (control->lease, control->binding, error);
}

void
pecm30_ims_bearer_freeze (MMBaseModem *modem, const GError *error)
{
    ImsBearerControl *control = ims_bearer_get (modem);

    if (!control)
        return;
    control->mode = IMS_BEARER_FAULTED;
    control->notification_mode_uncertain = TRUE;
    g_free (control->failure);
    control->failure = g_strdup (error->message);
    ims_bearer_complete (&control->enable_task, error);
    ims_bearer_complete (&control->disable_task, error);
}

static void
ims_bearer_fault (ImsBearerControl *control, const GError *error)
{
    pecm30_ims_bearer_freeze (control->modem, error);
    pecm30_ims_control_bearer_failed (control->modem, error);
}

static void ims_bearer_next (MMBaseModem *modem);

gboolean
pecm30_ims_bearer_revoke_disable (MMBaseModem *modem)
{
    ImsBearerControl *control = ims_bearer_get (modem);

    if (!control || !control->disable_task || !control->write_pending || control->mode == IMS_BEARER_FAULTED)
        return FALSE;
    control->disable_revoked = TRUE;
    return TRUE;
}

gboolean
pecm30_ims_bearer_drained (MMBaseModem *modem)
{
    ImsBearerControl *control = ims_bearer_get (modem);

    return control && control->mode == IMS_BEARER_ENABLED && !control->recovery_suspended && !control->interface_held &&
           !control->write_pending && !control->active && !control->disable_task &&
           g_queue_is_empty (&control->replies);
}

static gboolean
ims_bearer_interface_owner (ImsBearerControl *control, const gchar *transaction)
{
    return control && transaction && control->mode == IMS_BEARER_ENABLED && !control->recovery_suspended &&
           !control->write_pending && !control->active && !control->disable_task &&
           ims_bearer_validate_lease (control, NULL) && !pecm30_ims_notify_lease_busy (control->lease) &&
           !g_strcmp0 (pecm30_ims_notify_lease_transaction (control->lease), transaction);
}

gboolean
pecm30_ims_bearer_interface_begin (MMBaseModem *modem, const gchar *transaction)
{
    ImsBearerControl *control = ims_bearer_get (modem);

    if (!pecm30_ims_bearer_drained (modem) || !ims_bearer_interface_owner (control, transaction))
        return FALSE;
    control->interface_held = TRUE;
    return TRUE;
}

gboolean
pecm30_ims_bearer_interface_held (MMBaseModem *modem, const gchar *transaction)
{
    ImsBearerControl *control = ims_bearer_get (modem);

    return control && control->interface_held && ims_bearer_interface_owner (control, transaction);
}

gboolean
pecm30_ims_bearer_interface_end (MMBaseModem *modem, const gchar *transaction)
{
    ImsBearerControl *control = ims_bearer_get (modem);

    if (!pecm30_ims_bearer_interface_held (modem, transaction))
        return FALSE;
    control->interface_held = FALSE;
    ims_bearer_next (modem);
    return control->mode == IMS_BEARER_ENABLED;
}

static void
ims_bearer_command_ready (MMBaseModem *modem, GAsyncResult *result, ImsBearerCommand *context)
{
    ImsBearerControl *control = ims_bearer_get (modem);
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);

    if (control && control->generation == context->generation) {
        control->write_pending = FALSE;
        control->active = NULL;
        if (!response) {
            if (!error)
                error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS bearer command completed without a usable result");
            ims_bearer_fault (control, error);
        } else if (control->mode != IMS_BEARER_FAULTED &&
                   (!ims_bearer_validate_lease (control, &error) ||
                    !pecm30_ims_notify_lease_mark_busy (control->lease, control->binding, FALSE, &error)))
            ims_bearer_fault (control, error);
        else if (control->mode != IMS_BEARER_FAULTED && control->disable_revoked) {
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS shutdown contradicted during notification drain; retaining intent");
            ims_bearer_fault (control, error);
        } else if (control->mode != IMS_BEARER_FAULTED) {
            switch (context->operation) {
            case IMS_BEARER_ENABLE_COMMAND:
                control->mode = IMS_BEARER_ENABLED;
                control->notification_mode_uncertain = FALSE;
                ims_bearer_complete (&control->enable_task, NULL);
                break;
            case IMS_BEARER_DISABLE_COMMAND:
                if (!pecm30_ims_notify_lease_remove (control->lease, control->binding, &error)) {
                    ims_bearer_fault (control, error);
                    break;
                }
                pecm30_ims_notify_lease_free (g_steal_pointer (&control->lease));
                g_clear_pointer (&control->binding, g_free);
                g_clear_object (&control->port);
                control->mode = IMS_BEARER_PASSIVE;
                control->notification_mode_uncertain = FALSE;
                ims_bearer_complete (&control->disable_task, NULL);
                break;
            case IMS_BEARER_REPLY_COMMAND:
                if (context->reply->epoch == control->epoch)
                    control->acknowledged++;
                else
                    control->discarded++;
                break;
            }
            ims_bearer_next (modem);
            if (context->operation == IMS_BEARER_REPLY_COMMAND && pecm30_ims_bearer_drained (modem))
                pecm30_ims_control_bearer_drained (modem);
        }
    }
    ims_bearer_reply_free (context->reply);
    g_object_unref (context->modem);
    g_free (context);
}

static void
ims_bearer_send (MMBaseModem *modem, ImsBearerOperation operation, ImsBearerReply *reply)
{
    ImsBearerControl *control = ims_bearer_get (modem);
    MMPort *port = control->port;
    ImsBearerCommand *context;
    const gchar *command;
    g_autoptr(GError) lease_error = NULL;

    if (!ims_bearer_validate_lease (control, &lease_error)) {
        ims_bearer_reply_free (reply);
        ims_bearer_fault (control, lease_error);
        return;
    }

    if (!port || !MM_IS_PORT_SERIAL_AT (port)) {
        g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Original IMS bearer command channel DLCI58 is unavailable; no fallback");

        ims_bearer_reply_free (reply);
        ims_bearer_fault (control, error);
        return;
    }
    if (!pecm30_ims_notify_lease_mark_busy (control->lease, control->binding, TRUE, &lease_error)) {
        ims_bearer_reply_free (reply);
        ims_bearer_fault (control, lease_error);
        return;
    }
    context = g_new0 (ImsBearerCommand, 1);
    context->modem = g_object_ref (modem);
    context->generation = control->generation;
    context->operation = operation;
    context->reply = reply;
    control->active = reply;
    control->write_pending = TRUE;
    if (operation == IMS_BEARER_ENABLE_COMMAND)
        control->subscription_attempted = TRUE;
    command = operation == IMS_BEARER_ENABLE_COMMAND ? "+EIMSPDN=\"onoff\",1" :
              operation == IMS_BEARER_DISABLE_COMMAND ? "+EIMSPDN=\"onoff\",0" : reply->command;
    mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (port), command, 5,
        FALSE, FALSE, NULL, (GAsyncReadyCallback) ims_bearer_command_ready, context);
}

static void
ims_bearer_next (MMBaseModem *modem)
{
    ImsBearerControl *control = ims_bearer_get (modem);
    ImsBearerReply *reply;

    if (control->write_pending || control->recovery_suspended || control->interface_held || control->mode != IMS_BEARER_ENABLED)
        return;
    while ((reply = g_queue_pop_head (&control->replies))) {
        if (reply->epoch != control->epoch) {
            control->discarded++;
            ims_bearer_reply_free (reply);
            continue;
        }
        ims_bearer_send (modem, IMS_BEARER_REPLY_COMMAND, reply);
        return;
    }
    if (control->disable_task) {
        control->mode = IMS_BEARER_DISABLING;
        ims_bearer_send (modem, IMS_BEARER_DISABLE_COMMAND, NULL);
    }
}

static gboolean
ims_bearer_same_reply (ImsBearerControl *control, const ImsBearerReply *existing, const ImsBearerReply *incoming)
{
    if (existing->epoch != incoming->epoch || !g_str_equal (existing->key, incoming->key))
        return FALSE;
    if (!g_str_equal (existing->identity, incoming->identity)) {
        g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Conflicting IMS transaction identity before acknowledgement");

        ims_bearer_fault (control, error);
    }
    return TRUE;
}

static void
ims_bearer_queue (MMBaseModem *modem, ImsBearerReply *reply)
{
    ImsBearerControl *control = ims_bearer_get (modem);

    if (control->mode == IMS_BEARER_PASSIVE || control->mode == IMS_BEARER_DISABLING ||
        control->mode == IMS_BEARER_FAULTED || control->disable_task) {
        control->discarded++;
        ims_bearer_reply_free (reply);
        return;
    }
    reply->epoch = control->epoch;
    if (control->active && ims_bearer_same_reply (control, control->active, reply)) {
        ims_bearer_reply_free (reply);
        return;
    }
    for (GList *entry = control->replies.head; entry; entry = entry->next) {
        if (ims_bearer_same_reply (control, entry->data, reply)) {
            ims_bearer_reply_free (reply);
            return;
        }
    }
    if (g_queue_get_length (&control->replies) + !!control->active >= 32) {
        g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NO_SPACE, "IMS bearer acknowledgement queue full; no false confirmation");

        ims_bearer_reply_free (reply);
        ims_bearer_fault (control, error);
        return;
    }
    g_queue_push_tail (&control->replies, reply);
    ims_bearer_next (modem);
}

void
pecm30_ims_bearer_setup (MMBaseModem *modem)
{
    ImsBearerControl *control;

    if (ims_bearer_get (modem))
        return;
    control = g_new0 (ImsBearerControl, 1);
    control->modem = modem;
    control->generation = ++ims_bearer_generation;
    control->notification_mode_uncertain = TRUE;
    g_queue_init (&control->replies);
    g_object_set_data_full (G_OBJECT (modem), "pecm30-ims-bearer", control, (GDestroyNotify) ims_bearer_free);
}

void
pecm30_ims_bearer_dispose (MMBaseModem *modem)
{
    ImsBearerControl *control = ims_bearer_get (modem);

    if (control && control->mode != IMS_BEARER_PASSIVE)
        mm_obj_warn (modem, "IMS bearer owner disposed without a verified unsubscribe; no cleanup success is claimed");
    g_object_set_data (G_OBJECT (modem), "pecm30-ims-bearer", NULL);
}

gboolean
pecm30_ims_bearer_receive (MMBaseModem *modem, const gchar *line)
{
    ImsBearerControl *control = ims_bearer_get (modem);
    Pecm30ImsPdn pdn;
    Pecm30ImsPcscfRequest pcscf;
    ImsBearerReply *reply;
    g_autofree gchar *address_digest = NULL;

    if (!control)
        return FALSE;
    if (pecm30_ims_pdn_parse_full (line, &pdn, &address_digest)) {
        if (pdn.kind == PECM30_IMS_PDN_INIT) {
            control->epoch++;
            control->discarded += g_queue_get_length (&control->replies);
            g_queue_clear_full (&control->replies, (GDestroyNotify) ims_bearer_reply_free);
            return TRUE;
        }
        if (pdn.kind != PECM30_IMS_PDN_NOTIFY)
            return TRUE;
        reply = g_new0 (ImsBearerReply, 1);
        reply->key = g_strdup_printf ("pdn:%u", pdn.aid);
        reply->identity = g_strdup_printf ("%u:%u:%s:%d:%s", pdn.aid, pdn.active, pdn.type, pdn.interface_id,
                                           address_digest ? address_digest : "");
        reply->command = pecm30_ims_pdn_confirm_command (&pdn);
    } else if (pecm30_ims_pcscf_parse (line, &pcscf)) {
        reply = g_new0 (ImsBearerReply, 1);
        reply->key = g_strdup_printf ("pcscf:%u", pcscf.transaction);
        reply->identity = g_strdup_printf ("%u:%u:%u:%s", pcscf.transaction, pcscf.emergency, pcscf.method, pcscf.interface_id);
        reply->command = pecm30_ims_pcscf_default_command (&pcscf);
    } else
        return FALSE;
    ims_bearer_queue (modem, reply);
    return TRUE;
}

GVariant *
pecm30_ims_bearer_snapshot (MMBaseModem *modem)
{
    ImsBearerControl *control = ims_bearer_get (modem);
    GVariantBuilder status;

    if (!control)
        return NULL;
    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&status, "{sv}", "mode", g_variant_new_uint32 (control->mode));
    g_variant_builder_add (&status, "{sv}", "epoch", g_variant_new_uint64 (control->epoch));
    g_variant_builder_add (&status, "{sv}", "queued", g_variant_new_uint32 (g_queue_get_length (&control->replies)));
    g_variant_builder_add (&status, "{sv}", "write-pending", g_variant_new_boolean (control->write_pending));
    g_variant_builder_add (&status, "{sv}", "notification-mode-uncertain", g_variant_new_boolean (control->notification_mode_uncertain));
    g_variant_builder_add (&status, "{sv}", "subscription-attempted", g_variant_new_boolean (control->subscription_attempted));
    g_variant_builder_add (&status, "{sv}", "recovered-intent", g_variant_new_boolean (control->recovered_intent));
    g_variant_builder_add (&status, "{sv}", "recovery-suspended", g_variant_new_boolean (control->recovery_suspended));
    g_variant_builder_add (&status, "{sv}", "acknowledged", g_variant_new_uint32 (control->acknowledged));
    g_variant_builder_add (&status, "{sv}", "discarded", g_variant_new_uint32 (control->discarded));
    if (control->failure)
        g_variant_builder_add (&status, "{sv}", "failure", g_variant_new_string (control->failure));
    g_variant_builder_add (&status, "{sv}", "durable-intent", g_variant_new_boolean (control->lease && pecm30_ims_notify_lease_existing (control->lease)));
    return g_variant_ref_sink (g_variant_builder_end (&status));
}

void
pecm30_ims_bearer_enable (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    g_autofree gchar *transaction = g_uuid_string_random ();
    g_autoptr(GError) error = NULL;
    g_autofree gchar *binding = pecm30_ims_notify_binding_load (&error);

    if (!binding) {
        GTask *task = g_task_new (modem, NULL, callback, user_data);

        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    pecm30_ims_bearer_enable_owned (modem, binding, transaction, callback, user_data);
}

void
pecm30_ims_bearer_enable_owned (MMBaseModem *modem, const gchar *binding, const gchar *transaction, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    ImsBearerControl *control = ims_bearer_get (modem);
    MMPort *port = mm_base_modem_peek_port (modem, "gsmtty58");

    if (!control || control->mode != IMS_BEARER_PASSIVE || control->write_pending) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING, "IMS bearer owner is absent, busy or faulted; no replay");
        g_object_unref (task);
        return;
    }
    if (!port || !MM_IS_PORT_SERIAL_AT (port)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Original IMS bearer command channel DLCI58 is absent; no fallback or intent creation");
        g_object_unref (task);
        return;
    }
    control->port = g_object_ref (port);
    control->enable_task = task;
    {
        g_autoptr(GError) error = NULL;

        if (!ims_bearer_claim_lease (control, binding, transaction, &error)) {
            ims_bearer_fault (control, error);
            return;
        }
    }
    control->epoch++;
    control->mode = IMS_BEARER_ENABLING;
    control->notification_mode_uncertain = TRUE;
    ims_bearer_send (modem, IMS_BEARER_ENABLE_COMMAND, NULL);
}

void
pecm30_ims_bearer_recovery_free (Pecm30ImsBearerRecovery *recovery)
{
    if (!recovery)
        return;
    pecm30_ims_notify_lease_free (recovery->lease);
    g_clear_object (&recovery->port);
    g_free (recovery->binding);
    g_free (recovery);
}

Pecm30ImsBearerRecovery *
pecm30_ims_bearer_recovery_prepare (MMBaseModem *modem, const gchar *binding,
                                    const gchar *transaction, GError **error)
{
    ImsBearerControl *control = ims_bearer_get (modem);
    Pecm30ImsBearerRecovery *recovery;
    MMPort *port = mm_base_modem_peek_port (modem, "gsmtty58");

    if (!control || control->mode != IMS_BEARER_PASSIVE || control->lease || control->write_pending ||
        !transaction || !g_uuid_string_is_valid (transaction)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_PENDING, "IMS notification recovery requires a passive owner and configuration transaction");
        return NULL;
    }
    if (!port || !MM_IS_PORT_SERIAL_AT (port)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Original IMS bearer port required for recovery");
        return NULL;
    }
    recovery = g_new0 (Pecm30ImsBearerRecovery, 1);
    recovery->port = g_object_ref (port);
    recovery->modem = modem;
    recovery->generation = control->generation;
    recovery->binding = pecm30_ims_notify_binding_load (error);
    if (!recovery->binding)
        goto failed;
    if (g_strcmp0 (recovery->binding, binding)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "IMS configuration/notification physical generations disagree");
        goto failed;
    }
    recovery->lease = pecm30_ims_notify_lease_open (binding, 1, error);
    if (!recovery->lease)
        goto failed;
    if (pecm30_ims_notify_lease_existing (recovery->lease) &&
        (pecm30_ims_notify_lease_original (recovery->lease) != 0 ||
         g_strcmp0 (pecm30_ims_notify_lease_transaction (recovery->lease), transaction) ||
         pecm30_ims_notify_lease_busy (recovery->lease))) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_EXISTS, "IMS notification legacy, mismatched or uncertain transaction cannot be recovered with this configuration");
        goto failed;
    }
    if (!pecm30_ims_notify_lease_validate (recovery->lease, binding, error))
        goto failed;
    return recovery;

failed:
    pecm30_ims_bearer_recovery_free (recovery);
    return NULL;
}

gboolean
pecm30_ims_bearer_recovery_commit (MMBaseModem *modem, Pecm30ImsBearerRecovery *recovery,
                                   gboolean *owned, GError **error)
{
    ImsBearerControl *control = ims_bearer_get (modem);
    g_autofree gchar *binding = pecm30_ims_notify_binding_load (error);

    *owned = FALSE;
    if (!binding)
        return FALSE;
    if (mm_base_modem_peek_port (modem, "gsmtty58") != recovery->port) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED, "IMS bearer port changed during recovery");
        return FALSE;
    }
    if (!control || recovery->modem != modem || recovery->generation != control->generation ||
        control->mode != IMS_BEARER_PASSIVE || control->lease || g_strcmp0 (binding, recovery->binding)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "IMS notification recovery owner or physical generation changed");
        return FALSE;
    }
    if (!pecm30_ims_notify_lease_validate (recovery->lease, binding, error))
        return FALSE;
    if (!pecm30_ims_notify_lease_existing (recovery->lease))
        return TRUE;
    if (!pecm30_ims_notify_lease_claim (recovery->lease, binding, error))
        return FALSE;
    control->lease = g_steal_pointer (&recovery->lease);
    control->port = g_steal_pointer (&recovery->port);
    control->binding = g_steal_pointer (&recovery->binding);
    control->mode = IMS_BEARER_ENABLED;
    control->notification_mode_uncertain = TRUE;
    control->recovered_intent = TRUE;
    control->recovery_suspended = TRUE;
    control->epoch++;
    *owned = TRUE;
    return TRUE;
}

gboolean
pecm30_ims_bearer_recovery_resume (MMBaseModem *modem, GError **error)
{
    ImsBearerControl *control = ims_bearer_get (modem);

    if (!control || !control->recovery_suspended || control->mode != IMS_BEARER_ENABLED ||
        !ims_bearer_validate_lease (control, error)) {
        if (!error || !*error)
            g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "IMS notification recovery cannot resume an invalid owner");
        return FALSE;
    }
    control->recovery_suspended = FALSE;
    ims_bearer_next (modem);
    return control->mode != IMS_BEARER_FAULTED;
}

void
pecm30_ims_bearer_disable (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    ImsBearerControl *control = ims_bearer_get (modem);

    if (!control || control->mode == IMS_BEARER_FAULTED || control->disable_task) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING, "IMS bearer owner is absent, busy or uncertain; refusing blind unsubscribe");
        g_object_unref (task);
        return;
    }
    if (control->mode == IMS_BEARER_PASSIVE) {
        if (control->notification_mode_uncertain)
            g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED, "Passive IMS observation does not prove the modem notification mode is off");
        else
            g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    control->disable_task = task;
    ims_bearer_next (modem);
}

gboolean
pecm30_ims_bearer_operation_finish (MMBaseModem *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

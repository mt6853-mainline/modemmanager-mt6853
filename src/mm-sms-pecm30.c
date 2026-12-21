#include <config.h>
#include "mm-sms-pecm30.h"
#include "mm-sms-receive-pecm30.h"
#include "mm-ims-pecm30.h"
#include "mm-base-modem-at.h"
#include "mm-broadband-modem.h"
#include "mm-iface-modem-messaging.h"
#include "mm-sms-part-3gpp.h"
#include "pecm30-telephony-protocol.h"

typedef struct {
    MMBaseSms parent;
    GHashTable *sent_parts;
    gboolean busy;
    gboolean uncertain;
} MMSmsPecm30;

typedef struct {
    MMBaseSmsClass parent;
} MMSmsPecm30Class;

typedef struct {
    MMSmsPecm30 *sms;
    MMBaseModem *modem;
    MMIfacePortAt *port;
    GPtrArray *parts;
    GPtrArray *commands;
    guint position;
    gboolean store;
    gboolean locked;
} SmsContext;

G_DEFINE_TYPE (MMSmsPecm30, mm_sms_pecm30, MM_TYPE_BASE_SMS)

static void sms_next (GTask *task);

static void
sms_context_free (SmsContext *context)
{
    if (context->locked)
        mm_broadband_modem_unlock_sms_storages (MM_BROADBAND_MODEM (context->modem), FALSE, TRUE);
    context->sms->busy = FALSE;
    g_clear_object (&context->port);
    g_clear_object (&context->modem);
    g_ptr_array_unref (context->parts);
    g_ptr_array_unref (context->commands);
    g_free (context);
}

static void
sms_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    SmsContext *context = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    MMSmsPart *part = g_ptr_array_index (context->parts, context->position);
    guint reference;
    gboolean valid = response && !error && pecm30_sms_reference (response, context->store, &reference);

    if (!context->store) {
        gboolean rejected = !response && error && (error->domain == MM_MESSAGE_ERROR || error->domain == MM_MOBILE_EQUIPMENT_ERROR);

        if (!pecm30_sms_submit_end (modem, context, valid || rejected)) {
            context->sms->uncertain = TRUE;
            g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                     "Original SMS transport or terminal lost; no automatic replay");
            g_object_unref (task);
            return;
        }
    }

    if (!response) {
        if (!error || (error->domain != MM_MESSAGE_ERROR && error->domain != MM_MOBILE_EQUIPMENT_ERROR))
            context->sms->uncertain = TRUE;
        if (error)
            g_task_return_error (task, g_steal_pointer (&error));
        else
            g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Missing SMS terminal; do not retry uncertain submission");
        g_object_unref (task);
        return;
    }
    if (!valid) {
        context->sms->uncertain = TRUE;
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                 "SMS completed without a valid reference; do not retry uncertain submission");
        g_object_unref (task);
        return;
    }
    if (context->store)
        mm_sms_part_set_index (part, reference);
    else {
        mm_sms_part_set_message_reference (part, reference);
        g_hash_table_add (context->sms->sent_parts, part);
    }
    context->position++;
    if (!context->store && context->position < context->commands->len && pecm30_ims_submit_allowed (modem) &&
        pecm30_sms_submit_after_ack (modem, task, sms_next))
        return;
    sms_next (task);
}

static void
sms_next (GTask *task)
{
    SmsContext *context = g_task_get_task_data (task);

    if (context->position == context->commands->len) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    if ((!context->store && (!pecm30_ims_submit_allowed (context->modem) ||
            !pecm30_sms_submit_begin (context->modem, (MMPort *) context->port, context))) ||
        (context->store && (MMPort *) context->port == mm_base_modem_peek_port (context->modem, "gsmtty5"))) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS,
                                 "DLCI5 busy, changed or uncertain; no new SMS part queued");
        g_object_unref (task);
        return;
    }
    mm_base_modem_at_command_full (context->modem, context->port,
        g_ptr_array_index (context->commands, context->position),
        context->store ? 10 : MM_BASE_SMS_DEFAULT_SEND_TIMEOUT, FALSE, FALSE, NULL,
        (GAsyncReadyCallback) sms_ready, task);
}

static void
sms_storage_locked (MMBroadbandModem *modem, GAsyncResult *result, GTask *task)
{
    SmsContext *context = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;

    if (!mm_broadband_modem_lock_sms_storages_finish (modem, result, &error)) {
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    context->locked = TRUE;
    sms_next (task);
}

static void
sms_operation (MMBaseSms *base, gboolean store, MMSmsStorage storage,
               GAsyncReadyCallback callback, gpointer user_data)
{
    MMSmsPecm30 *self = (MMSmsPecm30 *) base;
    GTask *task = g_task_new (self, NULL, callback, user_data);
    g_autoptr(GError) error = NULL;
    gboolean pdu_mode = FALSE;
    SmsContext *context;
    GList *parts;

    if (self->busy || self->uncertain) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "SMS operation busy or previous submission uncertain; automatic retry prohibited");
        g_object_unref (task);
        return;
    }
    self->busy = TRUE;
    context = g_new0 (SmsContext, 1);
    context->sms = self;
    context->store = store;
    context->parts = g_ptr_array_new ();
    context->commands = g_ptr_array_new_with_free_func (g_free);
    g_object_get (self, MM_BASE_SMS_MODEM, &context->modem, NULL);
    g_task_set_task_data (task, context, (GDestroyNotify) sms_context_free);
    if (!context->modem) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "SMS modem is unavailable");
        g_object_unref (task);
        return;
    }
    g_object_get (context->modem, MM_IFACE_MODEM_MESSAGING_SMS_PDU_MODE, &pdu_mode, NULL);
    if (!pdu_mode) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "PECM30 SMS requires PDU mode; no interactive fallback");
        g_object_unref (task);
        return;
    }
    if (store)
        context->port = mm_base_modem_get_best_at_port (context->modem, &error);
    else {
        MMPort *port = mm_base_modem_peek_port (context->modem, "gsmtty5");

        if (port && MM_IS_PORT_SERIAL_AT (port))
            context->port = g_object_ref (MM_IFACE_PORT_AT (port));
        else
            g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                 "Original SMS submission channel is unavailable; no data-port fallback");
    }
    if (!context->port) {
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    parts = mm_base_sms_get_parts (base);
    if (!parts) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS, "SMS has no PDU parts");
        g_object_unref (task);
        return;
    }
    for (GList *entry = parts; entry; entry = entry->next) {
        MMSmsPart *part = entry->data;
        g_autofree guint8 *pdu = NULL;
        gchar *command;
        guint length = 0;
        guint message_start = 0;

        if (store ? mm_sms_part_get_index (part) != SMS_PART_INVALID_INDEX : g_hash_table_contains (self->sent_parts, part))
            continue;
        pdu = mm_sms_part_3gpp_get_submit_pdu (part, &length, &message_start, self, &error);
        command = pdu ? pecm30_sms_command (store, pdu, length, message_start) : NULL;
        if (!command) {
            if (error)
                g_task_return_error (task, g_steal_pointer (&error));
            else
                g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS, "SMS PDU exceeds the original modem command bounds");
            g_object_unref (task);
            return;
        }
        g_ptr_array_add (context->parts, part);
        g_ptr_array_add (context->commands, command);
    }
    if (store)
        mm_broadband_modem_lock_sms_storages (MM_BROADBAND_MODEM (context->modem),
            MM_SMS_STORAGE_UNKNOWN, storage, (GAsyncReadyCallback) sms_storage_locked, task);
    else
        sms_next (task);
}

static void
send_sms (MMBaseSms *self, GAsyncReadyCallback callback, gpointer user_data)
{
    sms_operation (self, FALSE, MM_SMS_STORAGE_UNKNOWN, callback, user_data);
}

static void
store_sms (MMBaseSms *self, MMSmsStorage storage, GAsyncReadyCallback callback, gpointer user_data)
{
    sms_operation (self, TRUE, storage, callback, user_data);
}

static gboolean
sms_finish (MMBaseSms *self, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
finalize (GObject *object)
{
    MMSmsPecm30 *self = (MMSmsPecm30 *) object;

    g_hash_table_unref (self->sent_parts);
    G_OBJECT_CLASS (mm_sms_pecm30_parent_class)->finalize (object);
}

static void
mm_sms_pecm30_init (MMSmsPecm30 *self)
{
    self->sent_parts = g_hash_table_new (g_direct_hash, g_direct_equal);
}

static void
mm_sms_pecm30_class_init (MMSmsPecm30Class *klass)
{
    MMBaseSmsClass *sms = MM_BASE_SMS_CLASS (klass);

    G_OBJECT_CLASS (klass)->finalize = finalize;
    sms->send = send_sms;
    sms->send_finish = sms_finish;
    sms->store = store_sms;
    sms->store_finish = sms_finish;
}

MMBaseSms *
mm_sms_pecm30_new (MMBaseModem *modem)
{
    return g_object_new (mm_sms_pecm30_get_type (), MM_BASE_SMS_MODEM, modem, NULL);
}

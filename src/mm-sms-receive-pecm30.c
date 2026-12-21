#include <config.h>
#include <errno.h>
#include <glib/gstdio.h>
#include "mm-sms-receive-pecm30.h"
#include "mm-base-modem-at.h"
#include "mm-modem-helpers.h"
#include "mm-sms-part-3gpp.h"
#include "mm-log-object.h"
#include "pecm30-telephony-protocol.h"

static const gchar *const receive_ports[] = { "gsmtty1", "gsmtty2", "gsmtty5", "gsmtty45", "gsmtty44", "gsmtty58" };

typedef enum {
    RECEIVE_IDLE,
    RECEIVE_FORMAT,
    RECEIVE_SERVICE,
    RECEIVE_CNMI,
} Pecm30ReceiveStep;

typedef struct {
    gchar *key;
    gboolean status_report;
    MMBaseModem *modem;
} Pecm30SmsAck;

typedef struct {
    GRegex *regex;
    MMPort *ports[G_N_ELEMENTS (receive_ports)];
    MMPort *command_port;
    GTask *enabling;
    guint generation;
    Pecm30ReceiveStep step;
    gboolean taking;
    gboolean disposed;
    gboolean enabled;
    gboolean mo_supported;
    gboolean ack_failed;
    gpointer submit_owner;
    gboolean submit_uncertain;
    GTask *waiting_part;
    void (*continue_part) (GTask *task);
    gint64 continue_until;
    Pecm30SmsAck *active_ack;
    GQueue queued_acks;
    GHashTable *acknowledged;
    GHashTable *accepted;
} Pecm30SmsReceiver;

static void
ack_free (Pecm30SmsAck *ack)
{
    if (!ack)
        return;
    g_clear_object (&ack->modem);
    g_free (ack->key);
    g_free (ack);
}

static void
receiver_free (Pecm30SmsReceiver *receiver)
{
    for (guint index = 0; index < G_N_ELEMENTS (receive_ports); index++)
        g_clear_object (&receiver->ports[index]);
    g_regex_unref (receiver->regex);
    g_queue_clear_full (&receiver->queued_acks, (GDestroyNotify) ack_free);
    g_hash_table_unref (receiver->acknowledged);
    g_hash_table_unref (receiver->accepted);
    g_free (receiver);
}

static Pecm30SmsReceiver *
receiver_get (MMBaseModem *modem)
{
    return g_object_get_data (G_OBJECT (modem), "pecm30-sms-receiver");
}

static gboolean
receive_pdu_archive (const gchar *pdu, GError **error)
{
    const gchar *directory = "/var/lib/ModemManager/pecm30-received-pdus";
    g_autofree gchar *digest = g_compute_checksum_for_string (G_CHECKSUM_SHA256, pdu, -1);
    g_autofree gchar *path = g_build_filename (directory, digest, NULL);

    if (g_mkdir_with_parents (directory, 0700)) {
        g_set_error_literal (error, G_FILE_ERROR, g_file_error_from_errno (errno), "Cannot create private received-PDU archive");
        return FALSE;
    }
    return g_file_set_contents_full (path, pdu, -1,
        G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, error);
}

static void receive_ack_next (MMBaseModem *modem);

static void
finish_waiting_part (Pecm30SmsReceiver *receiver, gboolean acknowledged)
{
    GTask *task = g_steal_pointer (&receiver->waiting_part);
    void (*next) (GTask *) = receiver->continue_part;
    gboolean timely = g_get_monotonic_time () < receiver->continue_until;

    if (!task)
        return;
    receiver->continue_part = NULL;
    receiver->continue_until = 0;
    if (acknowledged && timely && !g_task_return_error_if_cancelled (task)) {
        next (task);
        return;
    }
    if (!acknowledged || !timely)
        g_task_return_new_error (task, G_IO_ERROR, timely ? G_IO_ERROR_CANCELLED : G_IO_ERROR_TIMED_OUT,
                                 "Stopped while awaiting SMS acknowledgment; no further part queued");
    g_object_unref (task);
}

void
pecm30_sms_receive_disable (MMBaseModem *modem)
{
    Pecm30SmsReceiver *receiver = receiver_get (modem);

    if (receiver) {
        receiver->generation++;
        receiver->step = RECEIVE_IDLE;
        receiver->enabled = FALSE;
        receiver->mo_supported = FALSE;
        g_queue_clear_full (&receiver->queued_acks, (GDestroyNotify) ack_free);
        finish_waiting_part (receiver, FALSE);
    }
}

static gboolean
receive_port_current (MMBaseModem *modem, Pecm30SmsReceiver *receiver)
{
    if (!receiver->disposed && receiver->command_port &&
        receiver->command_port == mm_base_modem_peek_port (modem, "gsmtty5"))
        return TRUE;
    if (receiver->active_ack)
        receiver->ack_failed = TRUE;
    pecm30_sms_receive_disable (modem);
    return FALSE;
}

static void
receive_ack_ready (MMBaseModem *modem, GAsyncResult *result, Pecm30SmsAck *ack)
{
    Pecm30SmsReceiver *receiver = receiver_get (modem);
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);

    if (!receiver || receiver->active_ack != ack) {
        ack_free (ack);
        return;
    }
    receiver->active_ack = NULL;
    if (!response || error || receiver->ack_failed || !receive_port_current (modem, receiver)) {
        receiver->ack_failed = TRUE;
        pecm30_sms_receive_disable (modem);
        mm_obj_warn (modem, "Incoming SMS acknowledgment failed; no automatic retry: %s",
                     error ? error->message : "missing terminal or original port");
    } else {
        gint64 *acknowledged_at = g_new (gint64, 1);

        *acknowledged_at = g_get_monotonic_time ();
        g_hash_table_replace (receiver->acknowledged, g_strdup (ack->key), acknowledged_at);
        mm_obj_dbg (modem, "Incoming SMS acknowledged after native parsing, private archiving and MM acceptance");
    }
    receive_ack_next (modem);
    if (receiver->waiting_part && (!receiver->active_ack || g_get_monotonic_time () >= receiver->continue_until))
        finish_waiting_part (receiver, !receiver->active_ack && g_queue_is_empty (&receiver->queued_acks));
    ack_free (ack);
}

static void
receive_ack_next (MMBaseModem *modem)
{
    Pecm30SmsReceiver *receiver = receiver_get (modem);

    if (!receiver->enabled || receiver->ack_failed || receiver->active_ack ||
        receiver->submit_owner || receiver->submit_uncertain ||
        g_queue_is_empty (&receiver->queued_acks) || !receive_port_current (modem, receiver))
        return;
    receiver->active_ack = g_queue_pop_head (&receiver->queued_acks);
    receiver->active_ack->modem = g_object_ref (modem);
    mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (receiver->command_port),
        receiver->active_ack->status_report ? "+ECDSCNMA=1,2,\"0000\"" : "+CNMA=1,2,\"0000\"", 5,
        FALSE, FALSE, NULL, (GAsyncReadyCallback) receive_ack_ready, receiver->active_ack);
}

gboolean
pecm30_sms_submit_quiet (MMBaseModem *modem)
{
    Pecm30SmsReceiver *receiver = receiver_get (modem);

    return !receiver || (!receiver->submit_owner && !receiver->submit_uncertain && !receiver->waiting_part);
}

gboolean
pecm30_sms_submit_after_ack (MMBaseModem *modem, GTask *task, void (*next) (GTask *))
{
    Pecm30SmsReceiver *receiver = receiver_get (modem);

    if (!receiver || !receiver->active_ack || !receiver->enabled || !receiver->mo_supported ||
        receiver->ack_failed || !pecm30_sms_submit_quiet (modem) || !next || !task)
        return FALSE;
    receiver->waiting_part = task;
    receiver->continue_part = next;
    receiver->continue_until = g_get_monotonic_time () + 12 * G_USEC_PER_SEC;
    return TRUE;
}

gboolean
pecm30_sms_submit_begin (MMBaseModem *modem, MMPort *port, gpointer owner)
{
    Pecm30SmsReceiver *receiver = receiver_get (modem);

    if (!receiver || !owner || !receiver->enabled || !receiver->mo_supported ||
        !pecm30_sms_submit_quiet (modem) ||
        receiver->enabling || receiver->taking || receiver->ack_failed || receiver->active_ack ||
        !g_queue_is_empty (&receiver->queued_acks) || port != receiver->command_port ||
        !receive_port_current (modem, receiver))
        return FALSE;
    receiver->submit_owner = owner;
    return TRUE;
}

gboolean
pecm30_sms_submit_end (MMBaseModem *modem, gpointer owner, gboolean terminal)
{
    Pecm30SmsReceiver *receiver = receiver_get (modem);

    if (!receiver || !owner || receiver->submit_owner != owner)
        return FALSE;
    receiver->submit_owner = NULL;
    if (!terminal || !receive_port_current (modem, receiver)) {
        receiver->submit_uncertain = TRUE;
        pecm30_sms_receive_disable (modem);
        return FALSE;
    }
    receive_ack_next (modem);
    return TRUE;
}

static gboolean
ack_queued (Pecm30SmsReceiver *receiver, const gchar *key)
{
    if (receiver->active_ack && g_str_equal (receiver->active_ack->key, key))
        return TRUE;
    for (GList *entry = receiver->queued_acks.head; entry; entry = entry->next) {
        Pecm30SmsAck *ack = entry->data;

        if (g_str_equal (ack->key, key))
            return TRUE;
    }
    return FALSE;
}

static gchar *
receive_report_pdu (const gchar *hex, guint tpdu_length)
{
    gsize characters = strlen (hex);
    guint start;
    guint digits;

    if (characters < 42 || characters > 352 || characters % 2 || tpdu_length < 20)
        return NULL;
    for (gsize offset = 0; offset < characters; offset++) {
        if (!g_ascii_isxdigit (hex[offset]))
            return NULL;
    }
    start = 1 + 16 * g_ascii_xdigit_value (hex[0]) + g_ascii_xdigit_value (hex[1]);
    if (start + tpdu_length != characters / 2 || (g_ascii_xdigit_value (hex[2 * start + 1]) & 3) != 2)
        return NULL;
    digits = 16 * g_ascii_xdigit_value (hex[2 * start + 4]) + g_ascii_xdigit_value (hex[2 * start + 5]);
    if (!digits || tpdu_length < 19 + (digits + 1) / 2)
        return NULL;
    return g_ascii_strup (hex, -1);
}

static void
direct_sms_received (MMPortSerialAt *port, GMatchInfo *match, MMBaseModem *modem)
{
    Pecm30SmsReceiver *receiver = receiver_get (modem);
    g_autofree gchar *header = NULL;
    g_autofree gchar *length_text = NULL;
    g_autofree gchar *wire_pdu = NULL;
    g_autofree gchar *pdu = NULL;
    g_autofree gchar *key = NULL;
    g_autoptr(GError) error = NULL;
    MMSmsPart *part;
    Pecm30SmsAck *ack;
    gint64 *acknowledged_at;
    gboolean status_report;
    guint index;
    guint length;

    if ((!receiver->enabled && receiver->step != RECEIVE_CNMI) || receiver->taking ||
        receiver->ack_failed || !receive_port_current (modem, receiver))
        return;
    for (index = 0; index < G_N_ELEMENTS (receive_ports); index++) {
        if (receiver->ports[index] && MM_PORT_SERIAL_AT (receiver->ports[index]) == port)
            break;
    }
    if (index == G_N_ELEMENTS (receive_ports) ||
        receiver->ports[index] != mm_base_modem_peek_port (modem, receive_ports[index]))
        return;
    header = g_match_info_fetch (match, 1);
    length_text = g_match_info_fetch (match, 2);
    wire_pdu = g_match_info_fetch (match, 3);
    length = (guint) g_ascii_strtoull (length_text, NULL, 10);
    status_report = g_str_has_prefix (header, "CDS:") || g_str_has_prefix (header, "EIMSCDS:");
    pdu = status_report ? receive_report_pdu (wire_pdu, length) : pecm30_sms_received_pdu (wire_pdu, length);
    if (!pdu) {
        mm_obj_warn (modem, "Rejected invalid incoming SMS length or envelope without acknowledging");
        return;
    }
    key = g_strdup_printf ("%u:%s", status_report, pdu);
    acknowledged_at = g_hash_table_lookup (receiver->acknowledged, key);
    if (ack_queued (receiver, key) ||
        (acknowledged_at && g_get_monotonic_time () - *acknowledged_at < 3 * G_USEC_PER_SEC))
        return;
    if (g_queue_get_length (&receiver->queued_acks) + !!receiver->active_ack >= 32) {
        mm_obj_warn (modem, "Incoming SMS acknowledgment queue full; leaving delivery unacknowledged");
        return;
    }
    if (!g_hash_table_contains (receiver->accepted, pdu)) {
        gboolean taken;

        part = mm_sms_part_3gpp_new_from_pdu (SMS_PART_INVALID_INDEX, pdu, modem, &error);
        if (!part) {
            mm_obj_warn (modem, "Rejected incoming SMS PDU without acknowledging: %s",
                         error ? error->message : "no part");
            return;
        }
        if (mm_sms_part_get_pdu_type (part) != (status_report ? MM_SMS_PDU_TYPE_STATUS_REPORT : MM_SMS_PDU_TYPE_DELIVER) ||
            !receive_pdu_archive (pdu, &error)) {
            mm_sms_part_free (part);
            mm_obj_warn (modem, "Incoming SMS was not archived or had the wrong PDU type; not acknowledging");
            return;
        }
        receiver->taking = TRUE;
        taken = mm_iface_modem_messaging_take_part (MM_IFACE_MODEM_MESSAGING (modem), part,
                                                   MM_SMS_STATE_RECEIVED, MM_SMS_STORAGE_UNKNOWN);
        receiver->taking = FALSE;
        if (!taken) {
            mm_obj_warn (modem, "MM did not accept incoming SMS; not acknowledging");
            return;
        }
        g_hash_table_add (receiver->accepted, g_strdup (pdu));
        if ((!receiver->enabled && receiver->step != RECEIVE_CNMI) || !receive_port_current (modem, receiver))
            return;
    }
    ack = g_new0 (Pecm30SmsAck, 1);
    ack->status_report = status_report;
    ack->key = g_steal_pointer (&key);
    g_queue_push_tail (&receiver->queued_acks, ack);
    receive_ack_next (modem);
}

void
pecm30_sms_receive_setup (MMBaseModem *modem)
{
    Pecm30SmsReceiver *receiver = receiver_get (modem);
    g_autoptr(GRegex) generic_report = NULL;

    if (receiver)
        return;
    receiver = g_new0 (Pecm30SmsReceiver, 1);
    receiver->accepted = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    receiver->acknowledged = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
    g_queue_init (&receiver->queued_acks);
    g_object_set_data_full (G_OBJECT (modem), "pecm30-sms-receiver", receiver, (GDestroyNotify) receiver_free);
    generic_report = mm_3gpp_cds_regex_get ();
    receiver->regex = g_regex_new (
        "\\r\\n\\+(CMT:[ \\t]*(?:(?:\"[^\"\\r\\n]{0,80}\"|[0-9]{1,3}|)[ \\t]*,[ \\t]*)?"
        "|EIMSCMT:[ \\t]*[0-9]{1,3}[ \\t]*,[ \\t]*|(?:EIMS)?CDS:[ \\t]*)"
        "([0-9]{1,3})\\r\\n([0-9A-Fa-f]{2,352})\\r\\n",
        G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
    for (guint index = 0; index < G_N_ELEMENTS (receive_ports); index++) {
        MMPort *port = mm_base_modem_peek_port (modem, receive_ports[index]);

        if (!port || !MM_IS_PORT_SERIAL_AT (port))
            continue;
        receiver->ports[index] = g_object_ref (port);
        if (g_str_equal (receive_ports[index], "gsmtty5"))
            receiver->command_port = port;
        mm_port_serial_at_add_unsolicited_msg_handler (MM_PORT_SERIAL_AT (port), generic_report, NULL, NULL, NULL);
        mm_port_serial_at_add_unsolicited_msg_handler (MM_PORT_SERIAL_AT (port), receiver->regex,
            (MMPortSerialAtUnsolicitedMsgFn) direct_sms_received, modem, NULL);
    }
}

void
pecm30_sms_receive_dispose (MMBaseModem *modem)
{
    Pecm30SmsReceiver *receiver = receiver_get (modem);

    if (!receiver || receiver->disposed)
        return;
    receiver->disposed = TRUE;
    pecm30_sms_receive_disable (modem);
    for (guint index = 0; index < G_N_ELEMENTS (receive_ports); index++) {
        if (receiver->ports[index])
            mm_port_serial_at_add_unsolicited_msg_handler (MM_PORT_SERIAL_AT (receiver->ports[index]),
                                                         receiver->regex, NULL, NULL, NULL);
    }
}

static void
receive_enable_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    Pecm30SmsReceiver *receiver = receiver_get (modem);
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);

    if (!receiver || receiver->enabling != task) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Stale SMS enable request");
        g_object_unref (task);
        return;
    }
    if (receiver->step == RECEIVE_IDLE || !receive_port_current (modem, receiver)) {
        g_clear_error (&error);
        g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "SMS enable cancelled or original port lost");
    } else if (!response && !error)
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Missing SMS enable terminal");
    else if (!error && receiver->step == RECEIVE_SERVICE) {
        g_autoptr(GRegex) service = g_regex_new ("^\\+CSMS:[ \\t]*1[ \\t]*,[ \\t]*([01])[ \\t]*,[ \\t]*[01][ \\t]*\\z",
                                                G_REGEX_RAW, 0, NULL);
        g_autoptr(GMatchInfo) match = NULL;
        gint position;

        if (!g_regex_match (service, response, 0, &match) || !g_match_info_fetch_pos (match, 1, &position, NULL))
            g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "SMS service 1 did not confirm MT support");
        else
            receiver->mo_supported = response[position] == '1';
    }

    if (!error && receiver->step != RECEIVE_CNMI) {
        receiver->step = receiver->step == RECEIVE_FORMAT ? RECEIVE_SERVICE : RECEIVE_CNMI;
        mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (receiver->command_port),
            receiver->step == RECEIVE_SERVICE ? "+CSMS=1" : "+CNMI=1,2,2,1,1", 5,
            FALSE, FALSE, NULL, (GAsyncReadyCallback) receive_enable_ready, task);
        return;
    }
    receiver->enabling = NULL;
    if (error) {
        pecm30_sms_receive_disable (modem);
        g_task_return_error (task, g_steal_pointer (&error));
    } else {
        receiver->step = RECEIVE_IDLE;
        receiver->enabled = TRUE;
        receive_ack_next (modem);
        g_task_return_boolean (task, TRUE);
    }
    g_object_unref (task);
}

void
pecm30_sms_receive_enable (MMIfaceModemMessaging *self, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (self, NULL, callback, user_data);
    MMBaseModem *modem = MM_BASE_MODEM (self);
    Pecm30SmsReceiver *receiver;

    pecm30_sms_receive_setup (modem);
    receiver = receiver_get (modem);
    g_task_set_task_data (task, GUINT_TO_POINTER (receiver->generation), NULL);
    if (!receive_port_current (modem, receiver))
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED, "Original SMS command channel is unavailable");
    else if (receiver->ack_failed)
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "SMS acknowledgment outcome unknown");
    else if (receiver->enabling || receiver->taking || receiver->active_ack || !pecm30_sms_submit_quiet (modem))
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS, "SMS operation still pending");
    else if (receiver->enabled)
        g_task_return_boolean (task, TRUE);
    else {
        receiver->enabling = task;
        receiver->step = RECEIVE_FORMAT;
        mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (receiver->command_port), "+CMGF=0", 5,
                                       FALSE, FALSE, NULL, (GAsyncReadyCallback) receive_enable_ready, task);
        return;
    }
    g_object_unref (task);
}

gboolean
pecm30_sms_receive_enable_finish (MMIfaceModemMessaging *self, GAsyncResult *result, GError **error)
{
    MMBaseModem *modem = MM_BASE_MODEM (self);
    Pecm30SmsReceiver *receiver = receiver_get (modem);

    if (!g_task_propagate_boolean (G_TASK (result), error))
        return FALSE;
    if (!receiver || !receiver->enabled ||
        receiver->generation != GPOINTER_TO_UINT (g_task_get_task_data (G_TASK (result))) ||
        !receive_port_current (modem, receiver)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "SMS enable no longer current");
        return FALSE;
    }
    return TRUE;
}

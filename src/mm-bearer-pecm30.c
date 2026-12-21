#include <config.h>
#include "mm-bearer-pecm30.h"
#include "mm-ims-pecm30.h"
#include "mm-base-modem-at.h"
#include "mm-modem-helpers.h"
#include "mm-serial-parsers.h"
#include "pecm30-bearer-protocol.h"
#include "pecm30-data-guard.h"
#include "mm-apn-pecm30.h"
#include "pecm30-apn-lease.h"

typedef struct {
    MMBaseBearer parent;
    MMBaseModem *modem;
    MMPort *data;
    MMPortSerialAt *ports[3];
    gboolean opened[3];
    gboolean pending_at[3];
    GSubprocess *worker;
    GDataInputStream *reader;
    GQueue writes;
    gboolean writing;
    gboolean finished;
    gboolean connected;
    gboolean used;
    gboolean apn_preparing;
    gboolean apn_cancelled;
    gboolean disposed;
    gchar *apn_binding;
    GTask *connect_task;
    GTask *disconnect_task;
    GCancellable *connect_cancellable;
    gulong cancel_id;
    GRegex *cgev;
} MMBearerPecm30;

typedef struct {
    MMBaseBearerClass parent;
} MMBearerPecm30Class;

G_DEFINE_TYPE (MMBearerPecm30, mm_bearer_pecm30, MM_TYPE_BASE_BEARER)

static gboolean data_binding_valid (MMBearerPecm30 *self);
static void read_next (MMBearerPecm30 *self);
static void write_next (MMBearerPecm30 *self);

static gboolean
native_response_parser (gpointer parser, GString *response, gpointer log_object, GError **error)
{
    gint wire_code = 0;
    gboolean has_wire_code = pecm30_raw_cme_code (response->str, &wire_code);
    gboolean complete = mm_serial_parser_v1_parse (parser, response, log_object, error);

    if (complete && has_wire_code && error && *error && (*error)->domain == MM_MOBILE_EQUIPMENT_ERROR)
        (*error)->code = wire_code;
    return complete;
}

static void
clear_cancellable (MMBearerPecm30 *self)
{
    if (self->cancel_id) {
        g_signal_handler_disconnect (self->connect_cancellable, self->cancel_id);
        self->cancel_id = 0;
    }
    g_clear_object (&self->connect_cancellable);
}

static void
worker_failed (MMBearerPecm30 *self, const gchar *message)
{
    self->finished = TRUE;
    if (self->modem)
        pecm30_ims_data_detach (self->modem, G_OBJECT (self));
    clear_cancellable (self);
    if (self->connect_task) {
        g_task_return_new_error (self->connect_task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "%s", message);
        g_clear_object (&self->connect_task);
    }
    if (self->disconnect_task) {
        g_task_return_new_error (self->disconnect_task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "%s", message);
        g_clear_object (&self->disconnect_task);
    }
    if (self->connected) {
        self->connected = FALSE;
        mm_base_bearer_report_connection_status (MM_BASE_BEARER (self), MM_BEARER_CONNECTION_STATUS_DISCONNECTED);
    }
    if (self->worker)
        g_output_stream_close (g_subprocess_get_stdin_pipe (self->worker), NULL, NULL);
}

static void
write_ready (GOutputStream *stream, GAsyncResult *result, MMBearerPecm30 *self)
{
    g_autoptr(GError) error = NULL;
    gsize written;

    if (!g_output_stream_write_all_finish (stream, result, &written, &error))
        worker_failed (self, "MM bearer transport write failed; external recovery may be required");
    g_free (g_queue_pop_head (&self->writes));
    self->writing = FALSE;
    if (!self->finished)
        write_next (self);
    g_object_unref (self);
}

static void
write_next (MMBearerPecm30 *self)
{
    const gchar *line;

    if (self->writing || g_queue_is_empty (&self->writes) || !self->worker)
        return;
    line = g_queue_peek_head (&self->writes);
    self->writing = TRUE;
    g_output_stream_write_all_async (g_subprocess_get_stdin_pipe (self->worker), line, strlen (line),
                                    G_PRIORITY_DEFAULT, NULL, (GAsyncReadyCallback) write_ready, g_object_ref (self));
}

static void
send_line (MMBearerPecm30 *self, const gchar *line)
{
    if (!self->worker || self->finished)
        return;
    if (strlen (line) > 65536 || g_queue_get_length (&self->writes) >= 32) {
        worker_failed (self, "MM bearer transport queue overflow");
        return;
    }
    g_queue_push_tail (&self->writes, g_strdup_printf ("%s\n", line));
    write_next (self);
}

static void
urc_received (MMPortSerialAt *port, GMatchInfo *match, MMBearerPecm30 *self)
{
    g_autofree gchar *value = g_match_info_fetch (match, 0);
    g_autofree gchar *encoded = NULL;
    g_autofree gchar *line = NULL;
    guint channel = port == self->ports[1] ? 45 : port == self->ports[2] ? 44 : 1;

    if (!self->worker || self->finished)
        return;
    if (strlen (value) > 512) {
        worker_failed (self, "oversized native unsolicited event");
        return;
    }
    g_strstrip (value);
    encoded = g_base64_encode ((const guchar *) value, strlen (value));
    line = g_strdup_printf ("URC\t%u\t%s", channel, encoded);
    send_line (self, line);
}

typedef struct {
    MMBearerPecm30 *self;
    guint index;
    guint channel;
} AtContext;

static void
at_ready (MMBaseModem *modem, GAsyncResult *result, AtContext *context)
{
    MMBearerPecm30 *self = context->self;
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    g_autofree gchar *terminal = NULL;
    g_autofree gchar *encoded = NULL;
    g_autofree gchar *line = NULL;

    self->pending_at[context->index] = FALSE;
    if (!response) {
        if (error && error->domain == MM_MOBILE_EQUIPMENT_ERROR)
            terminal = g_strdup_printf ("+CME ERROR: %d", error->code);
        else
            terminal = g_strdup ("TRANSPORT_ERROR");
    } else
        terminal = g_strdup ("OK");
    encoded = g_base64_encode ((const guchar *) (response ? response : ""), response ? strlen (response) : 0);
    line = g_strdup_printf ("RESULT\t%u\t%s\t%s", context->channel, terminal, encoded);
    send_line (self, line);
    g_object_unref (self);
    g_free (context);
}

static gboolean
process_line (MMBearerPecm30 *self, gchar *line)
{
    g_auto(GStrv) fields = g_strsplit (line, "\t", -1);

    if (!data_binding_valid (self))
        return FALSE;

    if (!g_strcmp0 (fields[0], "AT")) {
        g_autofree gchar *command = NULL;
        guint channel, timeout, index;
        AtContext *context;

        if (!pecm30_native_at_request (fields, &channel, &timeout, &command))
            return FALSE;
        if (!pecm30_native_data_command (command) || !data_binding_valid (self))
            return FALSE;
        index = channel == 1 ? 0 : 1;
        if (self->pending_at[index])
            return FALSE;
        self->pending_at[index] = TRUE;
        context = g_new0 (AtContext, 1);
        context->self = g_object_ref (self);
        context->index = index;
        context->channel = channel;
        mm_base_modem_at_command_full (self->modem, MM_IFACE_PORT_AT (self->ports[index]), command, timeout, FALSE, FALSE,
                                      NULL, (GAsyncReadyCallback) at_ready, context);
        return TRUE;
    }
    if (!g_strcmp0 (fields[0], "READY")) {
        g_autoptr(MMBearerIpConfig) ipv4 = NULL;
        MMBearerConnectResult *connection;
        guint mtu;

        if (!self->connect_task || self->connected || !pecm30_native_ready (fields, &mtu))
            return FALSE;
        if (self->connect_cancellable && g_cancellable_is_cancelled (self->connect_cancellable)) {
            send_line (self, "CANCEL");
            return TRUE;
        }
        ipv4 = mm_bearer_ip_config_new ();
        mm_bearer_ip_config_set_method (ipv4, MM_BEARER_IP_METHOD_STATIC);
        mm_bearer_ip_config_set_address (ipv4, fields[1]);
        mm_bearer_ip_config_set_prefix (ipv4, 32);
        mm_bearer_ip_config_set_mtu (ipv4, mtu);
        connection = mm_bearer_connect_result_new (self->data, ipv4, NULL);
        self->connected = TRUE;
        clear_cancellable (self);
        g_task_return_pointer (self->connect_task, connection, (GDestroyNotify) mm_bearer_connect_result_unref);
        g_clear_object (&self->connect_task);
        return TRUE;
    }
    if (!g_strcmp0 (fields[0], "DISCONNECTED") && g_strv_length (fields) == 1) {
        self->finished = TRUE;
        pecm30_ims_data_detach (self->modem, G_OBJECT (self));
        self->connected = FALSE;
        clear_cancellable (self);
        if (self->connect_task) {
            g_task_return_new_error (self->connect_task, MM_CORE_ERROR, MM_CORE_ERROR_CANCELLED,
                                     "Connection cancelled and PDP/DMA cleanup confirmed");
            g_clear_object (&self->connect_task);
        }
        if (self->disconnect_task) {
            g_task_return_boolean (self->disconnect_task, TRUE);
            g_clear_object (&self->disconnect_task);
        } else
            mm_base_bearer_report_connection_status (MM_BASE_BEARER (self), MM_BEARER_CONNECTION_STATUS_DISCONNECTED);
        return TRUE;
    }
    if (!g_strcmp0 (fields[0], "ERROR") && g_strv_length (fields) == 2) {
        gsize length;
        g_autofree guchar *decoded = g_base64_decode (fields[1], &length);
        g_autofree gchar *message = g_strndup ((const gchar *) decoded, MIN (length, 512));

        worker_failed (self, message);
        return TRUE;
    }
    return FALSE;
}

static void
read_ready (GDataInputStream *stream, GAsyncResult *result, MMBearerPecm30 *self)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *line = NULL;
    gsize length;

    line = g_data_input_stream_read_line_finish (stream, result, &length, &error);
    if (!line) {
        if (!self->finished)
            worker_failed (self, "Native bearer worker disappeared; PDP/DMA state requires inspection");
    } else if (length > 65536 || !process_line (self, line))
        worker_failed (self, "Invalid native bearer protocol response; data remains guarded");
    else if (!self->finished)
        read_next (self);
    g_object_unref (self);
}

static void
read_next (MMBearerPecm30 *self)
{
    g_data_input_stream_read_line_async (self->reader, G_PRIORITY_DEFAULT, NULL,
                                       (GAsyncReadyCallback) read_ready, g_object_ref (self));
}

static void
connect_cancelled (GCancellable *cancellable, MMBearerPecm30 *self)
{
    send_line (self, "CANCEL");
}

#include "mm-bearer-apn-pecm30.inc"

static void
start_data_worker (MMBearerPecm30 *self)
{
    g_autoptr(GError) error = NULL;
    const gchar *names[] = { "gsmtty1", "gsmtty45", "gsmtty44" };

    self->used = TRUE;
    for (guint index = 0; index < G_N_ELEMENTS (names); index++) {
        MMPort *port = mm_base_modem_get_port (self->modem, names[index]);

        if (!port || !MM_IS_PORT_SERIAL_AT (port)) {
            g_clear_object (&port);
            worker_failed (self, "Native GSM mux ports 1/45/44 are required; raw AT fallback is prohibited");
            return;
        }
        self->ports[index] = MM_PORT_SERIAL_AT (port);
    }
    self->data = mm_base_modem_get_best_data_port (self->modem, MM_PORT_TYPE_NET);
    if (!self->data || g_strcmp0 (mm_port_get_device (self->data), "ccmni0")) {
        worker_failed (self, "The real ccmni0 data port must be grouped with this modem");
        return;
    }
    self->finished = FALSE;
    if (!pecm30_ims_data_attach (self->modem, G_OBJECT (self), self->ports,
                                (MMPortSerialAtUnsolicitedMsgFn) urc_received)) {
        worker_failed (self, "Native interface notification ports changed or already owned");
        return;
    }
    self->cgev = mm_3gpp_cgev_regex_get ();
    for (guint index = 0; index < G_N_ELEMENTS (self->ports); index++) {
        mm_port_serial_at_set_response_parser (self->ports[index], native_response_parser,
            mm_serial_parser_v1_new (), mm_serial_parser_v1_destroy);
        if (!mm_port_serial_open (MM_PORT_SERIAL (self->ports[index]), &error)) {
            worker_failed (self, error->message);
            return;
        }
        self->opened[index] = TRUE;
        mm_port_serial_at_add_unsolicited_msg_handler (self->ports[index], self->cgev,
            (MMPortSerialAtUnsolicitedMsgFn) urc_received, self, NULL);
    }
    self->worker = g_subprocess_new (G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                    G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error,
                                    "/usr/bin/python3", "/usr/local/lib/pecm30-cellular-mm/pecm30-cellular-mm-worker.py",
                                    "--execute", NULL);
    if (!self->worker) {
        worker_failed (self, error->message);
        return;
    }
    self->reader = g_data_input_stream_new (g_subprocess_get_stdout_pipe (self->worker));
    {
        g_autofree gchar *encoded = g_base64_encode ((const guchar *) self->apn_binding, strlen (self->apn_binding));
        g_autofree gchar *receipt = g_strdup_printf ("APN_READY\tcmnet\t1\t%s", encoded);

        send_line (self, receipt);
    }
    read_next (self);
}

static MMBearerConnectResult *
connect_bearer_finish (MMBaseBearer *bearer, GAsyncResult *result, GError **error)
{
    return g_task_propagate_pointer (G_TASK (result), error);
}

static gboolean
disconnect_bearer_finish (MMBaseBearer *bearer, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
dispose (GObject *object)
{
    MMBearerPecm30 *self = (MMBearerPecm30 *) object;

    self->disposed = TRUE;
    if (self->modem)
        pecm30_ims_data_detach (self->modem, G_OBJECT (self));
    if (self->connect_task || self->disconnect_task)
        worker_failed (self, "Bearer disposed; late APN completion cannot start a worker");
    g_clear_pointer (&self->apn_binding, g_free);
    clear_cancellable (self);
    for (guint index = 0; index < G_N_ELEMENTS (self->ports); index++) {
        if (self->ports[index]) {
            if (self->cgev)
                mm_port_serial_at_add_unsolicited_msg_handler (self->ports[index], self->cgev, NULL, NULL, NULL);
            if (self->opened[index])
                mm_port_serial_close (MM_PORT_SERIAL (self->ports[index]));
            self->opened[index] = FALSE;
            g_clear_object (&self->ports[index]);
        }
    }
    g_clear_pointer (&self->cgev, g_regex_unref);
    g_clear_object (&self->reader);
    g_clear_object (&self->worker);
    g_clear_object (&self->data);
    g_clear_object (&self->modem);
    g_queue_clear_full (&self->writes, g_free);
    G_OBJECT_CLASS (mm_bearer_pecm30_parent_class)->dispose (object);
}

static void
mm_bearer_pecm30_init (MMBearerPecm30 *self)
{
    g_queue_init (&self->writes);
}

static void
mm_bearer_pecm30_class_init (MMBearerPecm30Class *klass)
{
    MMBaseBearerClass *bearer = MM_BASE_BEARER_CLASS (klass);

    G_OBJECT_CLASS (klass)->dispose = dispose;
    bearer->connect = connect_bearer;
    bearer->connect_finish = connect_bearer_finish;
    bearer->disconnect = disconnect_bearer;
    bearer->disconnect_finish = disconnect_bearer_finish;
}

MMBaseBearer *
mm_bearer_pecm30_new (MMBaseModem *modem, MMBearerProperties *properties, GError **error)
{
    MMBearerPecm30 *self;
    MMBearerIpFamily family = mm_bearer_properties_get_ip_type (properties);
    const gchar *user = mm_bearer_properties_get_user (properties);
    const gchar *password = mm_bearer_properties_get_password (properties);
    MMBearerAllowedAuth auth = mm_bearer_properties_get_allowed_auth (properties);
    MMBearerApnType apn_type = mm_bearer_properties_get_apn_type (properties);

    if (g_strcmp0 (mm_bearer_properties_get_apn (properties), "cmnet") ||
        mm_bearer_properties_get_allow_roaming (properties) ||
        (family != MM_BEARER_IP_FAMILY_NONE && family != MM_BEARER_IP_FAMILY_IPV4) ||
        (user && *user) || (password && *password) ||
        (auth != MM_BEARER_ALLOWED_AUTH_UNKNOWN && auth != MM_BEARER_ALLOWED_AUTH_NONE) ||
        (apn_type != MM_BEARER_APN_TYPE_NONE && apn_type != MM_BEARER_APN_TYPE_DEFAULT)) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                             "Guarded PECM30 bearer requires cmnet, home-only, IPv4 and no credentials");
        return NULL;
    }
    self = g_object_new (mm_bearer_pecm30_get_type (), MM_BASE_BEARER_MODEM, modem,
                         MM_BASE_BEARER_CONFIG, properties, NULL);
    self->modem = g_object_ref (modem);
    mm_base_bearer_export (MM_BASE_BEARER (self));
    return MM_BASE_BEARER (self);
}

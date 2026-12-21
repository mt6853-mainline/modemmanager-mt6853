#include "pecm30-speech-prepare.h"

#define SPEECH_PREPARE_OWNER "pecm30-speech-prepare-owner"
#define SPEECH_BOOT_NOTICE 0xaf70U

typedef enum { PREPARE_NEW, PREPARE_WAIT_ALIVE, PREPARE_ACK_PENDING, PREPARE_WAIT_CLAIM,
               PREPARE_VERIFY_COPY, PREPARE_READY, PREPARE_FAULTED, PREPARE_DISPOSED, PREPARE_VERIFY_IDLE } PreparePhase;

struct _Pecm30SpeechPrepare {
    GObject parent;
    Pecm30SpeechTransport *transport;
    Pecm30SpeechParameterPool *pool;
    Pecm30SpeechScope scope;
    struct pecm30_speech_info_config config;
    guint volume;
    guint ack_timeout_ms;
    GMainContext *context;
    GThread *thread;
    PreparePhase phase;
    GSource *tick;
    GSource *deadline;
    GTask *task;
    GCancellable *ack_cancellable;
    GBytes *parameters;
    GBytes *speech_info;
    Pecm30SpeechParameterIdentity identity;
    Pecm30SpeechTransportInfo final_info;
    struct pecm30_speech_shm_request copied;
    struct pecm30_speech_modem_version alive;
    gboolean alive_known;
    gboolean boot_notice_expected;
    gboolean opened_here;
    gboolean ack_queued;
    gboolean idle_only;
    gboolean disposed;
    gchar *failure;
};

G_DEFINE_TYPE (Pecm30SpeechPrepare, pecm30_speech_prepare, G_TYPE_OBJECT)

static guint prepare_fault_signal;

static gboolean
prepare_error (GError **error, GIOErrorEnum code, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, code, message);
    return FALSE;
}

static void
prepare_source_clear (GSource **source)
{
    if (!*source)
        return;
    g_source_destroy (*source);
    g_source_unref (*source);
    *source = NULL;
}

static void
prepare_complete (Pecm30SpeechPrepare *self, const GError *error)
{
    GTask *task = g_steal_pointer (&self->task);

    prepare_source_clear (&self->tick);
    prepare_source_clear (&self->deadline);
    if (!task)
        return;
    if (error)
        g_task_return_error (task, g_error_copy (error));
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
prepare_fault (Pecm30SpeechPrepare *self, const GError *error)
{
    g_autoptr(Pecm30SpeechPrepare) keep_alive = g_object_ref (self);

    if (self->phase == PREPARE_FAULTED || self->disposed)
        return;
    self->phase = PREPARE_FAULTED;
    self->failure = g_strdup (error->message);
    if (self->ack_cancellable)
        g_cancellable_cancel (self->ack_cancellable);
    prepare_complete (self, error);
    g_signal_emit (self, prepare_fault_signal, 0, error);
}

static gboolean
prepare_expected (Pecm30SpeechPrepare *self, const Pecm30SpeechTransportInfo *info, guint32 memory_flags, gboolean managed)
{
    return info->call.epoch == self->scope.epoch && info->call.generation == self->scope.generation &&
        info->call.phase == PECM30_SPEECH_CALL_IDLE && info->call.flags == (managed ? PECM30_SPEECH_CALL_MANAGED : 0) &&
        !info->call.call_id && !info->call.transaction_id && !info->call.pending_id &&
        !info->call.last_ack_id && !info->call.last_ack_param16 && !info->call.last_ack_param32 &&
        info->call.timeout_ms == (managed ? self->ack_timeout_ms : 0) &&
        info->shared.flags == memory_flags && info->usip.flags == memory_flags &&
        info->shared.header_version == 0xaa55 && info->shared.modem_version == 0x3000 &&
        info->usip.header_version == 0xaa55 && info->usip.modem_version == 0x3000 &&
        !info->shared.write_index;
}

static void
prepare_ack_done (Pecm30SpeechTransport *transport, GAsyncResult *result, Pecm30SpeechPrepare *self)
{
    g_autoptr(GError) error = NULL;
    gboolean accepted = pecm30_speech_transport_send_finish (transport, result, &error);

    if (self->phase == PREPARE_ACK_PENDING && !self->disposed) {
        if (!accepted) {
            if (!error)
                error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Speech Alive reply has no enqueue result");
            prepare_fault (self, error);
        } else {
            self->ack_queued = TRUE;
            self->phase = PREPARE_WAIT_CLAIM;
        }
    }
    g_object_unref (self);
}

static gboolean
prepare_tick (Pecm30SpeechPrepare *data)
{
    g_autoptr(Pecm30SpeechPrepare) self = g_object_ref (data);
    g_autoptr(GError) error = NULL;
    Pecm30SpeechTransportInfo info;
    struct pecm30_speech_shm_request receipt;
    struct pecm30_speech_call_request claim;
    guint8 encoded[PECM30_SPEECH_INFO_SIZE];
    gsize parameter_length;
    gconstpointer parameters;

    if (self->phase == PREPARE_FAULTED || self->disposed || !self->task)
        return G_SOURCE_REMOVE;
    if (!self->alive_known || self->phase == PREPARE_ACK_PENDING)
        return G_SOURCE_CONTINUE;
    if (!pecm30_speech_transport_inspect (self->transport, &info, &error)) {
        if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_BUSY))
            return G_SOURCE_CONTINUE;
        goto failed;
    }
    if (self->phase == PREPARE_WAIT_ALIVE) {
        struct pecm30_speech_message reply = {.buffer_type = PECM30_SPEECH_MAILBOX, .message_id = PECM30_SPEECH_MD_ALIVE_ACK};

        if (!prepare_expected (self, &info, 1, FALSE) || info.usip.write_index) {
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Speech preparation refuses prior/foreign memory or managed state");
            goto failed;
        }
        if (!pecm30_speech_transport_initialize (self->transport, FALSE, &receipt, &error) ||
            !pecm30_speech_transport_initialize (self->transport, TRUE, &receipt, &error))
            goto failed;
        self->phase = PREPARE_ACK_PENDING;
        self->ack_cancellable = g_cancellable_new ();
        pecm30_speech_transport_send (self->transport, &reply, self->ack_cancellable,
            (GAsyncReadyCallback) prepare_ack_done, g_object_ref (self));
        return G_SOURCE_CONTINUE;
    }
    if (self->phase == PREPARE_WAIT_CLAIM) {
        if (!prepare_expected (self, &info, 19, FALSE) || info.usip.write_index) {
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Speech Alive publication has inconsistent kernel scope/state");
            goto failed;
        }
        if (!pecm30_speech_transport_claim (self->transport, self->ack_timeout_ms, &claim, &error)) {
            if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_BUSY))
                return G_SOURCE_CONTINUE;
            goto failed;
        }
        if (claim.flags != PECM30_SPEECH_CALL_MANAGED || claim.phase != PECM30_SPEECH_CALL_IDLE ||
            claim.pending_id || claim.call_id || claim.transaction_id || claim.timeout_ms != self->ack_timeout_ms) {
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Speech CLAIM lacks the expected fresh managed owner");
            goto failed;
        }
        if (self->idle_only) {
            self->phase = PREPARE_VERIFY_IDLE;
            return G_SOURCE_CONTINUE;
        }
        if (!pecm30_speech_transport_copy_parameters (self->transport, self->parameters, 0, &self->copied, &error))
            goto failed;
        parameters = g_bytes_get_data (self->parameters, &parameter_length);
        if (pecm30_speech_info_encode (&self->config, self->scope.epoch, self->scope.generation,
                                       &self->copied, parameters, parameter_length, encoded, sizeof (encoded))) {
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Speech information encoding rejected the actual copy receipt");
            goto failed;
        }
        self->speech_info = g_bytes_new (encoded, sizeof (encoded));
        self->phase = PREPARE_VERIFY_COPY;
        return G_SOURCE_CONTINUE;
    }
    if (self->phase == PREPARE_VERIFY_COPY || self->phase == PREPARE_VERIFY_IDLE) {
        if (!prepare_expected (self, &info, self->idle_only ? 19 : 23, TRUE) ||
            info.usip.write_index != (self->idle_only ? 0 : self->copied.next_index)) {
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Speech claim lacks a current managed memory readback");
            goto failed;
        }
        self->final_info = info;
        self->phase = PREPARE_READY;
        prepare_complete (self, NULL);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
failed:
    if (!error)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Speech preparation did not produce a reliable result");
    prepare_fault (self, error);
    return G_SOURCE_REMOVE;
}

static gboolean
prepare_deadline (Pecm30SpeechPrepare *data)
{
    g_autoptr(Pecm30SpeechPrepare) self = g_object_ref (data);
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
        "Speech preparation deadline expired; no replay or hardware quiet proof");

    prepare_fault (self, error);
    return G_SOURCE_REMOVE;
}

static void
prepare_received (Pecm30SpeechTransport *transport, GBytes *bytes, Pecm30SpeechPrepare *self)
{
    gsize length;
    gconstpointer packet = g_bytes_get_data (bytes, &length);
    struct pecm30_speech_message message;
    struct pecm30_speech_modem_version version;
    g_autoptr(GError) error = NULL;

    if (self->disposed || self->phase == PREPARE_FAULTED)
        return;
    if (pecm30_speech_decode_md (packet, length, &message)) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Malformed speech preparation event");
        prepare_fault (self, error);
        return;
    }
    if (self->phase == PREPARE_READY && message.message_id != PECM30_SPEECH_MD_ALIVE)
        return;
    if (self->boot_notice_expected && message.buffer_type == PECM30_SPEECH_MAILBOX &&
        message.message_id == SPEECH_BOOT_NOTICE && message.sequence == 0x8001 &&
        !message.param16 && !message.param32) {
        self->boot_notice_expected = FALSE;
        return;
    }
    if (pecm30_speech_parse_md_alive (&message, &version) ||
        version.header_version != 0xaa55 || version.modem_version != 0x3000 || self->phase == PREPARE_READY ||
        (self->alive_known && memcmp (&version, &self->alive, sizeof (version)))) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Unexpected speech event, changed Alive or unsupported version during preparation");
        prepare_fault (self, error);
        return;
    }
    self->boot_notice_expected = !self->alive_known && message.sequence == 0x8000 && message.payload_index == 1;
    self->alive = version;
    self->alive_known = TRUE;
}

static void
prepare_transport_fault (Pecm30SpeechTransport *transport, GError *error, Pecm30SpeechPrepare *self)
{
    prepare_fault (self, error);
}

static void
prepare_begin (Pecm30SpeechPrepare *self, gboolean idle_only, GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(Pecm30SpeechPrepare) keep_alive = g_object_ref (self);
    GTask *task;
    g_autoptr(GError) error = NULL;
    gboolean owner_thread = self->thread == g_thread_self ();

    if (owner_thread)
        g_main_context_push_thread_default (self->context);
    task = g_task_new (self, NULL, callback, user_data);
    if (owner_thread)
        g_main_context_pop_thread_default (self->context);
    if (!owner_thread || self->phase != PREPARE_NEW || self->disposed) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING, "Speech preparation permits one explicit attempt on its original owner");
        g_object_unref (task);
        return;
    }
    self->idle_only = idle_only;
    self->task = task;
    if (!pecm30_speech_parameter_pool_select (self->pool, self->config.output_device, self->volume,
                                             &self->parameters, &self->identity, &error))
        goto failed;
    self->phase = PREPARE_WAIT_ALIVE;
    self->deadline = g_timeout_source_new (self->scope.timeout_ms);
    g_source_set_callback (self->deadline, (GSourceFunc) prepare_deadline, self, NULL);
    g_source_attach (self->deadline, self->context);
    if (!pecm30_speech_transport_open (self->transport, &error))
        goto failed;
    self->opened_here = TRUE;
    if (!pecm30_speech_transport_start_receiver (self->transport, &error))
        goto failed;
    self->tick = g_timeout_source_new (10);
    g_source_set_callback (self->tick, (GSourceFunc) prepare_tick, self, NULL);
    g_source_attach (self->tick, self->context);
    return;
failed:
    if (!error)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Speech preparation failed without reliable evidence");
    prepare_fault (self, error);
}

void
pecm30_speech_prepare_run (Pecm30SpeechPrepare *self, GAsyncReadyCallback callback, gpointer user_data)
{
    prepare_begin (self, FALSE, callback, user_data);
}

void
pecm30_speech_prepare_claim_idle (Pecm30SpeechPrepare *self, GAsyncReadyCallback callback, gpointer user_data)
{
    prepare_begin (self, TRUE, callback, user_data);
}

gboolean
pecm30_speech_prepare_claim_idle_finish (Pecm30SpeechPrepare *self, GAsyncResult *result,
                                         Pecm30SpeechTransportInfo *kernel, GError **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    if (!g_task_propagate_boolean (G_TASK (result), error))
        return FALSE;
    if (self->phase != PREPARE_READY || self->disposed || !self->idle_only || self->speech_info || !kernel)
        return prepare_error (error, G_IO_ERROR_CLOSED, "No current idle-only speech claim");
    *kernel = self->final_info;
    return TRUE;
}

gboolean
pecm30_speech_prepare_finish (Pecm30SpeechPrepare *self, GAsyncResult *result, GBytes **speech_info,
                             Pecm30SpeechTransportInfo *kernel, Pecm30SpeechParameterIdentity *identity, GError **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    if (!g_task_propagate_boolean (G_TASK (result), error))
        return FALSE;
    if (self->phase != PREPARE_READY || self->disposed || !self->speech_info)
        return prepare_error (error, G_IO_ERROR_CLOSED, "Speech preparation is no longer current");
    if (speech_info)
        *speech_info = g_bytes_ref (self->speech_info);
    if (kernel)
        *kernel = self->final_info;
    if (identity)
        *identity = self->identity;
    return TRUE;
}

GVariant *
pecm30_speech_prepare_snapshot (Pecm30SpeechPrepare *self)
{
    static const gchar *phases[] = {"new", "waiting-alive", "alive-reply-pending", "waiting-claim", "verifying-copy",
                                    "prepared", "faulted", "disposed", "verifying-idle"};
    GVariantBuilder status;

    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    gboolean idle = self->phase == PREPARE_READY && self->idle_only;
    g_variant_builder_add (&status, "{sv}", "phase", g_variant_new_string (idle ? "claimed-idle" : phases[self->phase]));
    g_variant_builder_add (&status, "{sv}", "claimed-idle", g_variant_new_boolean (idle));
    g_variant_builder_add (&status, "{sv}", "alive-observed", g_variant_new_boolean (self->alive_known));
    g_variant_builder_add (&status, "{sv}", "alive-reply-kernel-queued", g_variant_new_boolean (self->ack_queued));
    g_variant_builder_add (&status, "{sv}", "prepared", g_variant_new_boolean (self->phase == PREPARE_READY && !self->idle_only));
    g_variant_builder_add (&status, "{sv}", "parameters-sha256", g_variant_new_string (self->parameters ? self->identity.sha256 : ""));
    g_variant_builder_add (&status, "{sv}", "runtime-calibrated", g_variant_new_boolean (FALSE));
    g_variant_builder_add (&status, "{sv}", "modem-acceptance-proven", g_variant_new_boolean (FALSE));
    g_variant_builder_add (&status, "{sv}", "audio-ready", g_variant_new_boolean (FALSE));
    g_variant_builder_add (&status, "{sv}", "normal-release-supported", g_variant_new_boolean (FALSE));
    if (self->failure)
        g_variant_builder_add (&status, "{sv}", "failure", g_variant_new_string (self->failure));
    return g_variant_ref_sink (g_variant_builder_end (&status));
}

static void
pecm30_speech_prepare_dispose (GObject *object)
{
    Pecm30SpeechPrepare *self = PECM30_SPEECH_PREPARE (object);
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Speech preparation owner disposed; normal release is not proved");

    self->disposed = TRUE;
    self->phase = PREPARE_DISPOSED;
    if (self->ack_cancellable)
        g_cancellable_cancel (self->ack_cancellable);
    prepare_complete (self, error);
    if (self->transport) {
        g_signal_handlers_disconnect_by_data (self->transport, self);
        if (g_object_get_data (G_OBJECT (self->transport), SPEECH_PREPARE_OWNER) == self)
            g_object_set_data (G_OBJECT (self->transport), SPEECH_PREPARE_OWNER, NULL);
        if (self->opened_here)
            pecm30_speech_transport_close (self->transport);
    }
    g_clear_object (&self->transport);
    g_clear_object (&self->pool);
    G_OBJECT_CLASS (pecm30_speech_prepare_parent_class)->dispose (object);
}

static void
pecm30_speech_prepare_finalize (GObject *object)
{
    Pecm30SpeechPrepare *self = PECM30_SPEECH_PREPARE (object);

    g_clear_pointer (&self->parameters, g_bytes_unref);
    g_clear_pointer (&self->speech_info, g_bytes_unref);
    g_clear_object (&self->ack_cancellable);
    g_free ((gchar *) self->scope.binding);
    g_free (self->failure);
    g_main_context_unref (self->context);
    g_thread_unref (self->thread);
    G_OBJECT_CLASS (pecm30_speech_prepare_parent_class)->finalize (object);
}

static void
pecm30_speech_prepare_class_init (Pecm30SpeechPrepareClass *klass)
{
    G_OBJECT_CLASS (klass)->dispose = pecm30_speech_prepare_dispose;
    G_OBJECT_CLASS (klass)->finalize = pecm30_speech_prepare_finalize;
    prepare_fault_signal = g_signal_new ("fault", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                                         NULL, G_TYPE_NONE, 1, G_TYPE_ERROR);
}

static void
pecm30_speech_prepare_init (Pecm30SpeechPrepare *self)
{
    self->context = g_main_context_ref_thread_default ();
    self->thread = g_thread_ref (g_thread_self ());
}

Pecm30SpeechPrepare *
pecm30_speech_prepare_new (Pecm30SpeechTransport *transport, Pecm30SpeechParameterPool *pool,
                          const Pecm30SpeechScope *scope, guint volume, guint ack_timeout_ms,
                          const struct pecm30_speech_info_config *config, GError **error)
{
    Pecm30SpeechPrepare *self;
    g_autoptr(GVariant) status = NULL;
    g_autoptr(GMainContext) context = NULL;
    const gchar *phase = NULL;

    if (!PECM30_IS_SPEECH_TRANSPORT (transport) || !PECM30_IS_SPEECH_PARAMETER_POOL (pool) || !scope ||
        !config || !pecm30_speech_transport_has_scope (transport, scope) || volume > 6 ||
        ack_timeout_ms < 100 || ack_timeout_ms > 30000 || config->application || config->loopback_flags ||
        config->loopback_delay || config->dual_smartpa || config->smartpa_echo_ref || config->smartpa_delay_us ||
        (config->output_device != 1 && config->output_device != 2 && config->output_device != 4 && config->output_device != 8) ||
        (config->sample_rate != 8000 && config->sample_rate != 16000 && config->sample_rate != 32000 && config->sample_rate != 48000)) {
        prepare_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech preparation needs a matching explicit scope, pinned physical profile and supported non-loopback policy");
        return NULL;
    }
    context = pecm30_speech_transport_ref_owner_context (transport);
    if (!context) {
        prepare_error (error, G_IO_ERROR_FAILED, "Speech preparation must share the transport owner thread/context");
        return NULL;
    }
    status = pecm30_speech_transport_snapshot (transport);
    if (!g_variant_lookup (status, "phase", "&s", &phase) || g_strcmp0 (phase, "new") ||
        g_object_get_data (G_OBJECT (transport), SPEECH_PREPARE_OWNER)) {
        prepare_error (error, G_IO_ERROR_BUSY, "Speech transport already has an owner or a prior attempt");
        return NULL;
    }
    self = g_object_new (PECM30_TYPE_SPEECH_PREPARE, NULL);
    g_main_context_unref (self->context);
    self->context = g_steal_pointer (&context);
    self->transport = g_object_ref (transport);
    self->pool = g_object_ref (pool);
    self->scope = *scope;
    self->scope.binding = g_strdup (scope->binding);
    self->config = *config;
    self->volume = volume;
    self->ack_timeout_ms = ack_timeout_ms;
    g_object_set_data (G_OBJECT (transport), SPEECH_PREPARE_OWNER, self);
    g_signal_connect_object (transport, "packet", G_CALLBACK (prepare_received), self, 0);
    g_signal_connect_object (transport, "fault", G_CALLBACK (prepare_transport_fault), self, 0);
    return self;
}

#include "pecm30-speech-lifecycle.h"
#include "pecm30-speech-control-core.h"

#define SPEECH_LIFECYCLE_KEY "pecm30-speech-lifecycle"

typedef enum {
    SPEECH_UNCONFIGURED,
    SPEECH_IDLE,
    SPEECH_STARTING,
    SPEECH_ACTIVE,
    SPEECH_STOPPING,
    SPEECH_FAULTED,
    SPEECH_DISPOSED,
} SpeechMode;

typedef struct _SpeechOperation SpeechOperation;

typedef struct {
    gatomicrefcount references;
    GMainContext *context;
    GThread *thread;
    SpeechMode mode;
    gboolean desired;
    gboolean attempted;
    gboolean quiet_known;
    gboolean shutdown_requested;
    gboolean retired;
    gboolean disposed;
    guint start_inhibitors;
    gchar *failure;
    guint64 operation_id;
    guint64 last_call_id;
    guint64 last_transaction_id;
    GPtrArray *starts;
    GPtrArray *stops;
    Pecm30SpeechScope scope;
    Pecm30SpeechBackendOps ops;
    gpointer backend;
    GDestroyNotify destroy;
    Pecm30SpeechProof active;
    SpeechOperation *operation;
} SpeechLifecycle;

struct _SpeechOperation {
    SpeechLifecycle *lifecycle;
    guint64 id;
    gboolean starting;
    gboolean stop_requested;
    GSource *deadline;
    GAsyncResult *result;
};

struct _Pecm30SpeechStartGuard {
    SpeechLifecycle *lifecycle;
};

static void speech_begin (SpeechLifecycle *lifecycle, gboolean starting);
static void speech_backend_fault (const GError *error, gpointer data);

static SpeechLifecycle *
speech_ref (SpeechLifecycle *lifecycle)
{
    g_atomic_ref_count_inc (&lifecycle->references);
    return lifecycle;
}

static void
speech_unref (SpeechLifecycle *lifecycle)
{
    if (!g_atomic_ref_count_dec (&lifecycle->references))
        return;
    if (lifecycle->ops.set_fault_handler)
        lifecycle->ops.set_fault_handler (lifecycle->backend, NULL, NULL);
    if (lifecycle->attempted && !lifecycle->disposed && lifecycle->mode != SPEECH_IDLE)
        lifecycle->ops.request_stop (lifecycle->backend);
    if (lifecycle->destroy)
        lifecycle->destroy (lifecycle->backend);
    g_ptr_array_unref (lifecycle->starts);
    g_ptr_array_unref (lifecycle->stops);
    g_main_context_unref (lifecycle->context);
    g_thread_unref (lifecycle->thread);
    g_free ((gchar *) lifecycle->scope.binding);
    g_free (lifecycle->failure);
    g_free (lifecycle);
}

static void
speech_complete (GPtrArray *tasks, const GError *error)
{
    while (tasks->len) {
        GTask *task = g_ptr_array_steal_index (tasks, tasks->len - 1);

        if (error)
            g_task_return_error (task, g_error_copy (error));
        else
            g_task_return_boolean (task, TRUE);
        g_object_unref (task);
    }
}

static void
speech_fault (SpeechLifecycle *lifecycle, const GError *error)
{
    lifecycle->mode = lifecycle->disposed ? SPEECH_DISPOSED : SPEECH_FAULTED;
    lifecycle->quiet_known = FALSE;
    g_free (lifecycle->failure);
    lifecycle->failure = g_strdup (error->message);
    speech_complete (lifecycle->starts, error);
    speech_complete (lifecycle->stops, error);
}

static void
speech_backend_fault (const GError *error, gpointer data)
{
    SpeechLifecycle *lifecycle = speech_ref (data);

    if (!lifecycle->disposed && lifecycle->mode != SPEECH_FAULTED) {
        speech_fault (lifecycle, error);
        lifecycle->ops.request_stop (lifecycle->backend);
    }
    speech_unref (lifecycle);
}

static SpeechLifecycle *
speech_get (GObject *owner)
{
    return g_object_get_data (owner, SPEECH_LIFECYCLE_KEY);
}

void
pecm30_speech_lifecycle_setup (GObject *owner)
{
    SpeechLifecycle *lifecycle;

    if (speech_get (owner))
        return;
    lifecycle = g_new0 (SpeechLifecycle, 1);
    g_atomic_ref_count_init (&lifecycle->references);
    lifecycle->context = g_main_context_ref_thread_default ();
    lifecycle->thread = g_thread_ref (g_thread_self ());
    lifecycle->starts = g_ptr_array_new_with_free_func (g_object_unref);
    lifecycle->stops = g_ptr_array_new_with_free_func (g_object_unref);
    g_object_set_data_full (owner, SPEECH_LIFECYCLE_KEY, lifecycle, (GDestroyNotify) speech_unref);
}

static gboolean
speech_error (GError **error, GIOErrorEnum code, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, code, message);
    return FALSE;
}

gboolean
pecm30_speech_lifecycle_bind (GObject *owner, const Pecm30SpeechScope *scope,
                            const Pecm30SpeechBackendOps *ops, gpointer backend,
                            GDestroyNotify destroy, GError **error)
{
    SpeechLifecycle *lifecycle;

    pecm30_speech_lifecycle_setup (owner);
    lifecycle = speech_get (owner);
    if (lifecycle->thread != g_thread_self () || lifecycle->disposed || lifecycle->start_inhibitors || lifecycle->shutdown_requested ||
        lifecycle->mode != SPEECH_UNCONFIGURED)
        return speech_error (error, G_IO_ERROR_BUSY, "Speech backend cannot be replaced or rebound across lifecycle ownership");
    if (!scope || !scope->binding || !scope->binding[0] || !scope->epoch || !scope->generation || !backend ||
        scope->timeout_ms < 100 || scope->timeout_ms > 120000 || !ops || !ops->validate || !ops->start ||
        !ops->start_finish || !ops->request_stop || !ops->stop || !ops->stop_finish)
        return speech_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech backend requires a complete scoped asynchronous contract");
    if (!ops->validate (backend, scope, error) || (error && *error)) {
        if (error && !*error)
            speech_error (error, G_IO_ERROR_FAILED, "Speech backend scope validation failed");
        return FALSE;
    }
    lifecycle->scope = *scope;
    lifecycle->scope.binding = g_strdup (scope->binding);
    lifecycle->ops = *ops;
    lifecycle->backend = backend;
    lifecycle->destroy = destroy;
    lifecycle->mode = SPEECH_IDLE;
    if (lifecycle->ops.set_fault_handler)
        lifecycle->ops.set_fault_handler (lifecycle->backend, speech_backend_fault, lifecycle);
    return TRUE;
}

static gboolean
speech_proof_valid (SpeechLifecycle *lifecycle, const Pecm30SpeechProof *proof, gboolean starting, gboolean cancelled)
{
    const struct pecm30_speech_call_request *call = &proof->call;
    const struct pecm30_speech_shm_request *memory = &proof->memory;
    guint32 flags = PECM30_SPEECH_SHM_ALIVE | PECM30_SPEECH_SHM_READY | PECM30_SPEECH_SHM_USIP_READY;
    gint ack_kind = pecm30_speech_control_kind (call->last_ack_id & 0x7fff);

    if (call->version != PECM30_SPEECH_CALL_ABI || memory->version != PECM30_SPEECH_SHM_ABI ||
        call->epoch != lifecycle->scope.epoch || memory->epoch != call->epoch ||
        call->generation != lifecycle->scope.generation || memory->generation != call->generation ||
        !(call->flags & PECM30_SPEECH_CALL_MANAGED) || call->flags &
        ~(PECM30_SPEECH_CALL_MANAGED | PECM30_SPEECH_CALL_STOP_REQUESTED | PECM30_SPEECH_CALL_LAST_ASYNC |
          PECM30_SPEECH_CALL_ON_CANCELLED) ||
        call->pending_id || call->timeout_ms < 100 || call->timeout_ms > 30000 || call->reserved[0] || call->reserved[1] ||
        memory->data || memory->length || memory->next_index || memory->reserved[0] || memory->reserved[1] ||
        memory->header_version != 0xaa55 || memory->modem_version != 0x3000)
        return FALSE;
    if (cancelled)
        return call->phase == PECM30_SPEECH_CALL_IDLE &&
            ((call->flags == (PECM30_SPEECH_CALL_MANAGED | PECM30_SPEECH_CALL_STOP_REQUESTED |
                              PECM30_SPEECH_CALL_ON_CANCELLED) &&
              ((call->call_id == lifecycle->last_call_id && call->transaction_id == lifecycle->last_transaction_id) ||
               (call->call_id > lifecycle->last_call_id && call->transaction_id > lifecycle->last_transaction_id)) &&
              (!call->last_ack_id || call->last_ack_id == 0xaf21)) ||
             (call->flags == (PECM30_SPEECH_CALL_MANAGED | PECM30_SPEECH_CALL_STOP_REQUESTED) &&
              call->call_id > lifecycle->last_call_id && call->transaction_id > lifecycle->last_transaction_id &&
              call->last_ack_id == 0xaf21)) && memory->flags == flags && !memory->write_index &&
            !proof->playback_open && !proof->capture_open && !proof->playback_running && !proof->capture_running &&
            !proof->route_enabled;
    if (call->flags & PECM30_SPEECH_CALL_ON_CANCELLED)
        return FALSE;
    if (starting)
        return call->phase == PECM30_SPEECH_CALL_ACTIVE &&
            (call->last_ack_id == 0xaf20 || (ack_kind >= 1 && (call->last_ack_id >> 8) == 0xaf)) &&
            call->call_id > lifecycle->last_call_id && call->transaction_id > lifecycle->last_transaction_id &&
            memory->flags == (flags | PECM30_SPEECH_SHM_PARAMS_COPIED | PECM30_SPEECH_SHM_VOICE_STARTED) &&
            proof->playback_open && proof->capture_open && proof->playback_running && proof->capture_running &&
            proof->route_enabled && proof->parameters_verified;
    return call->phase == PECM30_SPEECH_CALL_IDLE && call->last_ack_id == 0xaf21 &&
        !(call->flags & PECM30_SPEECH_CALL_LAST_ASYNC) && call->call_id == lifecycle->last_call_id &&
        call->transaction_id > lifecycle->last_transaction_id && memory->flags == flags && !memory->write_index &&
        !proof->playback_open && !proof->capture_open && !proof->playback_running && !proof->capture_running &&
        !proof->route_enabled;
}

static void
speech_deadline_clear (SpeechOperation *operation)
{
    if (!operation->deadline)
        return;
    g_source_destroy (operation->deadline);
    g_source_unref (operation->deadline);
    operation->deadline = NULL;
}

static gboolean
speech_deadline (SpeechOperation *operation)
{
    SpeechLifecycle *lifecycle = operation->lifecycle;
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
        "Speech backend completion timed out; hardware ownership remains uncertain");

    if (lifecycle->operation == operation && !lifecycle->disposed && lifecycle->mode != SPEECH_FAULTED) {
        speech_fault (lifecycle, error);
        lifecycle->ops.request_stop (lifecycle->backend);
    }
    return G_SOURCE_REMOVE;
}

static gboolean
speech_backend_completed (SpeechOperation *operation)
{
    SpeechLifecycle *lifecycle = operation->lifecycle;
    Pecm30SpeechProof proof = {0};
    g_autoptr(GError) error = NULL;
    gboolean success;
    gboolean cancelled;

    speech_deadline_clear (operation);
    if (operation->starting)
        success = lifecycle->ops.start_finish (lifecycle->backend, operation->result, &proof, &error);
    else
        success = lifecycle->ops.stop_finish (lifecycle->backend, operation->result, &proof, &error);
    if (success && error)
        success = FALSE;
    g_clear_object (&operation->result);
    if (lifecycle->operation != operation || lifecycle->disposed || lifecycle->mode == SPEECH_FAULTED ||
        lifecycle->operation_id != operation->id)
        goto out;
    lifecycle->operation = NULL;
    if (!success && !error)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Speech backend failed without a completion error");
    if (success) {
        success = lifecycle->ops.validate (lifecycle->backend, &lifecycle->scope, &error);
        if (success && error)
            success = FALSE;
    }
    if (success && operation->starting && (proof.call.flags & PECM30_SPEECH_CALL_STOP_REQUESTED) &&
        !operation->stop_requested) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Unexpected stop request in speech start completion");
        success = FALSE;
    }
    cancelled = operation->starting && operation->stop_requested && proof.call.phase == PECM30_SPEECH_CALL_IDLE &&
        (proof.call.flags & PECM30_SPEECH_CALL_STOP_REQUESTED) &&
        ((proof.call.flags & PECM30_SPEECH_CALL_ON_CANCELLED) || proof.call.last_ack_id == 0xaf21);
    if (success && !speech_proof_valid (lifecycle, &proof, operation->starting, cancelled)) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
            "Speech completion lacks current kernel ACK/stream/route evidence");
        success = FALSE;
    }
    if (!success) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Speech completion scope is no longer valid");
        speech_fault (lifecycle, error);
        lifecycle->ops.request_stop (lifecycle->backend);
        goto out;
    }
    lifecycle->last_call_id = proof.call.call_id;
    lifecycle->last_transaction_id = proof.call.transaction_id;
    if (operation->starting && !cancelled) {
        lifecycle->active = proof;
        lifecycle->mode = SPEECH_ACTIVE;
        lifecycle->quiet_known = FALSE;
        if (lifecycle->desired && !operation->stop_requested)
            speech_complete (lifecycle->starts, NULL);
        else {
            g_autoptr(GError) cancelled = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                "Call ended while speech setup was pending; finishing a controlled stop");

            if (!lifecycle->desired)
                speech_complete (lifecycle->starts, cancelled);
            speech_begin (lifecycle, FALSE);
        }
    } else {
        lifecycle->mode = SPEECH_IDLE;
        lifecycle->quiet_known = TRUE;
        memset (&lifecycle->active, 0, sizeof (lifecycle->active));
        speech_complete (lifecycle->stops, NULL);
        if (lifecycle->desired)
            speech_begin (lifecycle, TRUE);
    }
out:
    if (lifecycle->operation == operation)
        lifecycle->operation = NULL;
    speech_unref (lifecycle);
    g_free (operation);
    return G_SOURCE_REMOVE;
}

static void
speech_backend_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
    SpeechOperation *operation = user_data;

    operation->result = g_object_ref (result);
    {
        GSource *completion = g_idle_source_new ();

        g_source_set_callback (completion, (GSourceFunc) speech_backend_completed, operation, NULL);
        g_source_attach (completion, operation->lifecycle->context);
        g_source_unref (completion);
    }
}

static void
speech_begin (SpeechLifecycle *lifecycle, gboolean starting)
{
    SpeechOperation *operation;
    g_autoptr(GError) error = NULL;

    if (lifecycle->operation || lifecycle->mode == SPEECH_FAULTED || lifecycle->disposed)
        return;
    if (!lifecycle->ops.validate (lifecycle->backend, &lifecycle->scope, &error) || error) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Speech backend physical scope is unavailable");
        speech_fault (lifecycle, error);
        return;
    }
    if (lifecycle->operation_id == G_MAXUINT64) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NO_SPACE, "Speech operation generation exhausted");
        speech_fault (lifecycle, error);
        return;
    }
    operation = g_new0 (SpeechOperation, 1);
    operation->lifecycle = speech_ref (lifecycle);
    operation->id = ++lifecycle->operation_id;
    operation->starting = starting;
    lifecycle->operation = operation;
    lifecycle->attempted = TRUE;
    lifecycle->quiet_known = FALSE;
    lifecycle->mode = starting ? SPEECH_STARTING : SPEECH_STOPPING;
    operation->deadline = g_timeout_source_new (lifecycle->scope.timeout_ms);
    g_source_set_callback (operation->deadline, (GSourceFunc) speech_deadline, operation, NULL);
    g_source_attach (operation->deadline, lifecycle->context);
    if (starting)
        lifecycle->ops.start (lifecycle->backend, &lifecycle->scope, speech_backend_ready, operation);
    else
        lifecycle->ops.stop (lifecycle->backend, &lifecycle->scope, &lifecycle->active, speech_backend_ready, operation);
}

static void
speech_request (GObject *owner, gboolean starting, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task;
    SpeechLifecycle *lifecycle;
    gboolean owner_thread;

    pecm30_speech_lifecycle_setup (owner);
    lifecycle = speech_get (owner);
    owner_thread = lifecycle->thread == g_thread_self ();
    if (owner_thread)
        g_main_context_push_thread_default (lifecycle->context);
    task = g_task_new (owner, NULL, callback, user_data);
    if (owner_thread)
        g_main_context_pop_thread_default (lifecycle->context);
    g_task_set_check_cancellable (task, FALSE);
    if (lifecycle->thread != g_thread_self () || lifecycle->disposed || lifecycle->mode == SPEECH_FAULTED) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "Speech lifecycle is disposed, faulted or called from another thread");
        g_object_unref (task);
        return;
    }
    if (starting && (lifecycle->start_inhibitors || lifecycle->shutdown_requested)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_BUSY, "Speech setup is inhibited while modem disable is pending");
        g_object_unref (task);
        return;
    }
    if (lifecycle->mode == SPEECH_UNCONFIGURED) {
        if (starting)
            g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                "No validated PECM30 speech driver/PCM/UCM backend is installed");
        else
            g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    {
        g_autoptr(GError) error = NULL;

        if (!lifecycle->ops.validate (lifecycle->backend, &lifecycle->scope, &error) || error) {
            if (!error)
                error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Speech request physical scope is unavailable");
            speech_fault (lifecycle, error);
            if (lifecycle->attempted)
                lifecycle->ops.request_stop (lifecycle->backend);
            g_task_return_error (task, g_steal_pointer (&error));
            g_object_unref (task);
            return;
        }
    }
    lifecycle->desired = starting;
    g_ptr_array_add (starting ? lifecycle->starts : lifecycle->stops, task);
    if (starting) {
        if (lifecycle->mode == SPEECH_ACTIVE)
            speech_complete (lifecycle->starts, NULL);
        else if (lifecycle->mode == SPEECH_IDLE)
            speech_begin (lifecycle, TRUE);
    } else {
        g_autoptr(GError) cancelled = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
            "Speech setup superseded by a stop request; physical completion is still tracked");

        speech_complete (lifecycle->starts, cancelled);
        if (lifecycle->mode == SPEECH_IDLE)
            speech_complete (lifecycle->stops, NULL);
        else if (lifecycle->mode == SPEECH_ACTIVE)
            speech_begin (lifecycle, FALSE);
        else if (lifecycle->mode == SPEECH_STARTING) {
            lifecycle->operation->stop_requested = TRUE;
            lifecycle->ops.request_stop (lifecycle->backend);
        }
    }
}

void
pecm30_speech_lifecycle_start (GObject *owner, GAsyncReadyCallback callback, gpointer user_data)
{
    speech_request (owner, TRUE, callback, user_data);
}

void
pecm30_speech_lifecycle_stop (GObject *owner, GAsyncReadyCallback callback, gpointer user_data)
{
    speech_request (owner, FALSE, callback, user_data);
}

gboolean
pecm30_speech_lifecycle_begin_shutdown (GObject *owner, GError **error)
{
    SpeechLifecycle *lifecycle;

    pecm30_speech_lifecycle_setup (owner);
    lifecycle = speech_get (owner);
    if (lifecycle->thread != g_thread_self () || lifecycle->disposed)
        return speech_error (error, G_IO_ERROR_CLOSED, "Shutdown requires the current speech owner");
    lifecycle->shutdown_requested = TRUE;
    return TRUE;
}

gboolean
pecm30_speech_lifecycle_retire (GObject *owner, GError **error)
{
    SpeechLifecycle *lifecycle = speech_get (owner);

    if (!lifecycle || lifecycle->thread != g_thread_self () || lifecycle->disposed || !lifecycle->shutdown_requested ||
        lifecycle->operation || lifecycle->starts->len || lifecycle->stops->len || lifecycle->desired)
        return speech_error (error, G_IO_ERROR_BUSY, "Terminal speech release requires a completed shutdown barrier");
    if (lifecycle->mode == SPEECH_UNCONFIGURED && !lifecycle->backend)
        return TRUE;
    if (lifecycle->mode != SPEECH_IDLE || (lifecycle->attempted && !lifecycle->quiet_known) || !lifecycle->ops.retire)
        return speech_error (error, G_IO_ERROR_FAILED, "Speech owner cannot prove a clean idle channel for release");
    if (!lifecycle->ops.validate (lifecycle->backend, &lifecycle->scope, error) || (error && *error))
        return FALSE;
    if (lifecycle->retired)
        return TRUE;
    if (!lifecycle->ops.retire (lifecycle->backend, error) || (error && *error))
        return FALSE;
    if (lifecycle->mode != SPEECH_IDLE || lifecycle->disposed ||
        !lifecycle->ops.validate (lifecycle->backend, &lifecycle->scope, error) || (error && *error))
        return FALSE;
    lifecycle->retired = TRUE;
    return TRUE;
}

gboolean
pecm30_speech_lifecycle_inhibit_start (GObject *owner, GError **error)
{
    SpeechLifecycle *lifecycle;

    pecm30_speech_lifecycle_setup (owner);
    lifecycle = speech_get (owner);
    if (lifecycle->thread != g_thread_self () || lifecycle->disposed || lifecycle->mode == SPEECH_FAULTED)
        return speech_error (error, G_IO_ERROR_FAILED, "Speech disable guard has no valid lifecycle owner");
    if (lifecycle->start_inhibitors == G_MAXUINT)
        return speech_error (error, G_IO_ERROR_NO_SPACE, "Speech disable guard count exhausted");
    lifecycle->start_inhibitors++;
    return TRUE;
}

void
pecm30_speech_lifecycle_uninhibit_start (GObject *owner)
{
    SpeechLifecycle *lifecycle = speech_get (owner);

    g_return_if_fail (lifecycle && lifecycle->thread == g_thread_self () && lifecycle->start_inhibitors);
    lifecycle->start_inhibitors--;
}

Pecm30SpeechStartGuard *
pecm30_speech_lifecycle_acquire_start_guard (GObject *owner, GError **error)
{
    Pecm30SpeechStartGuard *guard;

    if (!pecm30_speech_lifecycle_inhibit_start (owner, error))
        return NULL;
    guard = g_new0 (Pecm30SpeechStartGuard, 1);
    guard->lifecycle = speech_ref (speech_get (owner));
    return guard;
}

void
pecm30_speech_lifecycle_start_guard_free (Pecm30SpeechStartGuard *guard)
{
    if (!guard)
        return;
    g_return_if_fail (guard->lifecycle->thread == g_thread_self () && guard->lifecycle->start_inhibitors);
    guard->lifecycle->start_inhibitors--;
    speech_unref (guard->lifecycle);
    g_free (guard);
}

gboolean
pecm30_speech_lifecycle_finish (GObject *owner, GAsyncResult *result, GError **error)
{
    g_return_val_if_fail (g_task_is_valid (result, owner), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

GVariant *
pecm30_speech_lifecycle_snapshot (GObject *owner)
{
    static const gchar *modes[] = {"unconfigured", "idle", "starting", "active", "stopping", "faulted", "disposed"};
    SpeechLifecycle *lifecycle = speech_get (owner);
    GVariantBuilder status;

    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&status, "{sv}", "phase", g_variant_new_string (lifecycle ? modes[lifecycle->mode] : "unconfigured"));
    g_variant_builder_add (&status, "{sv}", "backend-attached", g_variant_new_boolean (lifecycle && lifecycle->backend));
    g_variant_builder_add (&status, "{sv}", "audio-ready", g_variant_new_boolean (lifecycle && lifecycle->mode == SPEECH_ACTIVE && lifecycle->desired));
    g_variant_builder_add (&status, "{sv}", "call-quiet-known", g_variant_new_boolean (lifecycle && lifecycle->quiet_known));
    g_variant_builder_add (&status, "{sv}", "attempted", g_variant_new_boolean (lifecycle && lifecycle->attempted));
    g_variant_builder_add (&status, "{sv}", "start-inhibited", g_variant_new_boolean (lifecycle && (lifecycle->start_inhibitors || lifecycle->shutdown_requested)));
    g_variant_builder_add (&status, "{sv}", "shutdown-requested", g_variant_new_boolean (lifecycle && lifecycle->shutdown_requested));
    g_variant_builder_add (&status, "{sv}", "channel-retired", g_variant_new_boolean (lifecycle && lifecycle->retired));
    g_variant_builder_add (&status, "{sv}", "operation-pending", g_variant_new_boolean (lifecycle && lifecycle->operation));
    g_variant_builder_add (&status, "{sv}", "operation-generation", g_variant_new_uint64 (lifecycle ? lifecycle->operation_id : 0));
    g_variant_builder_add (&status, "{sv}", "call-id", g_variant_new_uint64 (lifecycle ? lifecycle->last_call_id : 0));
    g_variant_builder_add (&status, "{sv}", "transaction-id", g_variant_new_uint64 (lifecycle ? lifecycle->last_transaction_id : 0));
    g_variant_builder_add (&status, "{sv}", "normal-channel-release-supported", g_variant_new_boolean (lifecycle && lifecycle->ops.retire));
    if (lifecycle && lifecycle->failure)
        g_variant_builder_add (&status, "{sv}", "failure", g_variant_new_string (lifecycle->failure));
    return g_variant_ref_sink (g_variant_builder_end (&status));
}

void
pecm30_speech_lifecycle_dispose (GObject *owner)
{
    SpeechLifecycle *lifecycle = speech_get (owner);
    g_autoptr(GError) error = NULL;

    if (!lifecycle || lifecycle->disposed)
        return;
    lifecycle->disposed = TRUE;
    lifecycle->desired = FALSE;
    error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Speech owner disposed; unresolved hardware state is not quiet");
    speech_fault (lifecycle, error);
    if (lifecycle->attempted)
        lifecycle->ops.request_stop (lifecycle->backend);
}

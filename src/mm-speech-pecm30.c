#include <config.h>
#include "mm-speech-pecm30.h"
#include "pecm30-ims-control-lease.h"

typedef struct {
    Pecm30SpeechBackendOps ops;
    gpointer backend;
    GDestroyNotify destroy;
} SpeechNativeBackend;

static gboolean
speech_native_validate (gpointer data, const Pecm30SpeechScope *scope, GError **error)
{
    SpeechNativeBackend *backend = data;
    g_autofree gchar *binding = pecm30_ims_control_binding_load (error);

    if (!binding) {
        if (error && !*error)
            g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED, "Speech physical owner binding is unavailable");
        return FALSE;
    }
    if (g_strcmp0 (binding, scope->binding)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "Speech physical provider binding changed");
        return FALSE;
    }
    return backend->ops.validate (backend->backend, scope, error);
}

static void
speech_native_start (gpointer data, const Pecm30SpeechScope *scope, GAsyncReadyCallback callback, gpointer user_data)
{
    SpeechNativeBackend *backend = data;

    backend->ops.start (backend->backend, scope, callback, user_data);
}

static gboolean
speech_native_start_finish (gpointer data, GAsyncResult *result, Pecm30SpeechProof *proof, GError **error)
{
    SpeechNativeBackend *backend = data;

    return backend->ops.start_finish (backend->backend, result, proof, error);
}

static void
speech_native_request_stop (gpointer data)
{
    SpeechNativeBackend *backend = data;

    backend->ops.request_stop (backend->backend);
}

static void
speech_native_stop (gpointer data, const Pecm30SpeechScope *scope, const Pecm30SpeechProof *active,
                    GAsyncReadyCallback callback, gpointer user_data)
{
    SpeechNativeBackend *backend = data;

    backend->ops.stop (backend->backend, scope, active, callback, user_data);
}

static gboolean
speech_native_stop_finish (gpointer data, GAsyncResult *result, Pecm30SpeechProof *proof, GError **error)
{
    SpeechNativeBackend *backend = data;

    return backend->ops.stop_finish (backend->backend, result, proof, error);
}

static void
speech_native_free (gpointer data)
{
    SpeechNativeBackend *backend = data;

    if (backend->destroy)
        backend->destroy (backend->backend);
    g_free (backend);
}

static void
speech_native_fault_handler (gpointer data, Pecm30SpeechBackendFault handler, gpointer user_data)
{
    SpeechNativeBackend *backend = data;

    if (backend->ops.set_fault_handler)
        backend->ops.set_fault_handler (backend->backend, handler, user_data);
}

static gboolean
speech_native_retire (gpointer data, GError **error)
{
    SpeechNativeBackend *backend = data;

    return backend->ops.retire (backend->backend, error);
}

gboolean
pecm30_mm_speech_retire (MMBaseModem *modem, GError **error)
{
    GVariant *platform = g_object_get_data (G_OBJECT (modem), "pecm30-speech-platform-status");
    const gchar *state = NULL;

    if (platform && (!g_variant_lookup (platform, "state", "&s", &state) ||
        (g_strcmp0 (state, "passive") && g_strcmp0 (state, "bound") && g_strcmp0 (state, "claimed-idle")))) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_BUSY, "Speech platform is not available for terminal shutdown");
        return FALSE;
    }
    return pecm30_speech_lifecycle_retire (G_OBJECT (modem), error);
}

gboolean
pecm30_mm_speech_bind (MMBaseModem *modem, const Pecm30SpeechScope *scope,
                      const Pecm30SpeechBackendOps *ops, gpointer data, GDestroyNotify destroy, GError **error)
{
    Pecm30SpeechBackendOps native_ops = {
        .validate = speech_native_validate, .start = speech_native_start, .start_finish = speech_native_start_finish,
        .request_stop = speech_native_request_stop, .stop = speech_native_stop, .stop_finish = speech_native_stop_finish,
        .set_fault_handler = speech_native_fault_handler,
    };
    SpeechNativeBackend *backend;

    if (!ops || !ops->validate || !ops->start || !ops->start_finish || !ops->request_stop ||
        !ops->stop || !ops->stop_finish || !data) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Incomplete native speech backend");
        return FALSE;
    }
    backend = g_new0 (SpeechNativeBackend, 1);
    if (ops->retire)
        native_ops.retire = speech_native_retire;
    backend->ops = *ops;
    backend->backend = data;
    backend->destroy = destroy;
    if (!pecm30_speech_lifecycle_bind (G_OBJECT (modem), scope, &native_ops, backend, speech_native_free, error)) {
        g_free (backend);
        return FALSE;
    }
    return TRUE;
}

void
pecm30_mm_speech_setup (MMBaseModem *modem)
{
    pecm30_speech_lifecycle_setup (G_OBJECT (modem));
    g_object_set_data (G_OBJECT (modem), "mm-voice-early-cleanup-v1", GINT_TO_POINTER (1));
}

void
pecm30_mm_speech_dispose (MMBaseModem *modem)
{
    g_object_set_data (G_OBJECT (modem), "mm-voice-early-cleanup-v1", NULL);
    pecm30_speech_lifecycle_dispose (G_OBJECT (modem));
}

GVariant *
pecm30_mm_speech_snapshot (MMBaseModem *modem)
{
    g_autoptr(GVariant) lifecycle = pecm30_speech_lifecycle_snapshot (G_OBJECT (modem));
    GVariant *platform = g_object_get_data (G_OBJECT (modem), "pecm30-speech-platform-status");
    GVariantDict status;

    if (!platform)
        return g_steal_pointer (&lifecycle);
    g_variant_dict_init (&status, lifecycle);
    g_variant_dict_insert_value (&status, "cold-platform", platform);
    return g_variant_ref_sink (g_variant_dict_end (&status));
}

void
pecm30_mm_speech_setup_audio (MMIfaceModemVoice *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    pecm30_speech_lifecycle_start (G_OBJECT (modem), callback, user_data);
}

gboolean
pecm30_mm_speech_setup_audio_finish (MMIfaceModemVoice *modem, GAsyncResult *result,
                                    MMPort **audio_port, MMCallAudioFormat **audio_format, GError **error)
{
    if (audio_port)
        *audio_port = NULL;
    if (audio_format)
        *audio_format = NULL;
    return pecm30_speech_lifecycle_finish (G_OBJECT (modem), result, error);
}

void
pecm30_mm_speech_cleanup_audio (MMIfaceModemVoice *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    pecm30_speech_lifecycle_stop (G_OBJECT (modem), callback, user_data);
}

gboolean
pecm30_mm_speech_cleanup_audio_finish (MMIfaceModemVoice *modem, GAsyncResult *result, GError **error)
{
    return pecm30_speech_lifecycle_finish (G_OBJECT (modem), result, error);
}

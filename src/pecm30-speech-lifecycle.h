#ifndef PECM30_SPEECH_LIFECYCLE_H
#define PECM30_SPEECH_LIFECYCLE_H

#include <gio/gio.h>
#include "pecm30-speech-call-uapi.h"
#include "pecm30-speech-shm-uapi.h"

typedef struct {
    const gchar *binding;
    guint32 epoch;
    guint32 generation;
    guint timeout_ms;
} Pecm30SpeechScope;

typedef struct {
    struct pecm30_speech_call_request call;
    struct pecm30_speech_shm_request memory;
    gboolean playback_open;
    gboolean capture_open;
    gboolean playback_running;
    gboolean capture_running;
    gboolean route_enabled;
    gboolean parameters_verified;
} Pecm30SpeechProof;

typedef void (*Pecm30SpeechBackendFault) (const GError *error, gpointer user_data);

typedef struct {
    gboolean (*validate) (gpointer backend, const Pecm30SpeechScope *scope, GError **error);
    void (*start) (gpointer backend, const Pecm30SpeechScope *scope, GAsyncReadyCallback callback, gpointer user_data);
    gboolean (*start_finish) (gpointer backend, GAsyncResult *result, Pecm30SpeechProof *proof, GError **error);
    void (*request_stop) (gpointer backend);
    void (*stop) (gpointer backend, const Pecm30SpeechScope *scope, const Pecm30SpeechProof *active,
                 GAsyncReadyCallback callback, gpointer user_data);
    gboolean (*stop_finish) (gpointer backend, GAsyncResult *result, Pecm30SpeechProof *proof, GError **error);
    void (*set_fault_handler) (gpointer backend, Pecm30SpeechBackendFault handler, gpointer user_data);
    gboolean (*retire) (gpointer backend, GError **error);
} Pecm30SpeechBackendOps;

typedef struct _Pecm30SpeechStartGuard Pecm30SpeechStartGuard;

void pecm30_speech_lifecycle_setup (GObject *owner);
gboolean pecm30_speech_lifecycle_bind (GObject *owner, const Pecm30SpeechScope *scope,
                                      const Pecm30SpeechBackendOps *ops, gpointer backend,
                                      GDestroyNotify destroy, GError **error);
void pecm30_speech_lifecycle_start (GObject *owner, GAsyncReadyCallback callback, gpointer user_data);
void pecm30_speech_lifecycle_stop (GObject *owner, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_speech_lifecycle_inhibit_start (GObject *owner, GError **error);
gboolean pecm30_speech_lifecycle_begin_shutdown (GObject *owner, GError **error);
gboolean pecm30_speech_lifecycle_retire (GObject *owner, GError **error);
void pecm30_speech_lifecycle_uninhibit_start (GObject *owner);
Pecm30SpeechStartGuard *pecm30_speech_lifecycle_acquire_start_guard (GObject *owner, GError **error);
void pecm30_speech_lifecycle_start_guard_free (Pecm30SpeechStartGuard *guard);
gboolean pecm30_speech_lifecycle_finish (GObject *owner, GAsyncResult *result, GError **error);
GVariant *pecm30_speech_lifecycle_snapshot (GObject *owner);
void pecm30_speech_lifecycle_dispose (GObject *owner);

#endif

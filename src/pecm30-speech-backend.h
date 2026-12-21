#ifndef PECM30_SPEECH_BACKEND_H
#define PECM30_SPEECH_BACKEND_H

#include "pecm30-speech-prepare.h"
#include <sys/types.h>

#define PECM30_TYPE_SPEECH_BACKEND (pecm30_speech_backend_get_type ())
G_DECLARE_FINAL_TYPE (Pecm30SpeechBackend, pecm30_speech_backend, PECM30, SPEECH_BACKEND, GObject)

typedef struct {
    Pecm30SpeechScope scope;
    GDBusConnection *system_bus;
    Pecm30SpeechParameterPool *parameters;
    const gchar *user_bus_helper;
    int journal_directory;
    int media_directory;
    const gchar *media_directory_path;
    gid_t media_group;
    guint volume;
    guint ack_timeout_ms;
    gboolean follow_jack;
    struct pecm30_speech_info_config speech;
} Pecm30SpeechBackendConfig;

Pecm30SpeechBackend *pecm30_speech_backend_new (GObject *owner, const Pecm30SpeechBackendConfig *config,
                                              Pecm30SpeechTransportValidate validate, GError **error);
const Pecm30SpeechBackendOps *pecm30_speech_backend_get_ops (void);
gboolean pecm30_speech_backend_begin_idle_claim (Pecm30SpeechBackend *self, GError **error);
gboolean pecm30_speech_backend_retire (Pecm30SpeechBackend *self, GError **error);
gboolean pecm30_speech_backend_release_returned (Pecm30SpeechBackend *self);
GVariant *pecm30_speech_backend_snapshot (Pecm30SpeechBackend *self);

#endif

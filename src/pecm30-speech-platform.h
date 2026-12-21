#ifndef PECM30_SPEECH_PLATFORM_H
#define PECM30_SPEECH_PLATFORM_H

#include "pecm30-speech-backend.h"

#define PECM30_SPEECH_CONFIG "/etc/pecm30-speech.ini"
#define PECM30_SPEECH_PARAMETERS "/usr/lib/pecm30-speech/parameters"
#define PECM30_SPEECH_JOURNAL "/var/lib/pecm30-speech-owner"
#define PECM30_SPEECH_HELPER "/usr/local/libexec/pecm30-speech-bus-helper"
#define PECM30_SPEECH_CAPABILITIES 0x002210c0U

#define PECM30_TYPE_SPEECH_PLATFORM (pecm30_speech_platform_get_type ())
G_DECLARE_FINAL_TYPE (Pecm30SpeechPlatform, pecm30_speech_platform, PECM30, SPEECH_PLATFORM, GObject)

typedef gchar *(*Pecm30SpeechBindingLoad) (GError **error);

Pecm30SpeechPlatform *pecm30_speech_platform_new (GDBusConnection *system_bus, Pecm30SpeechBindingLoad load_binding, GError **error);
gboolean pecm30_speech_platform_enabled (Pecm30SpeechPlatform *self);
gboolean pecm30_speech_platform_claim_on_bind (Pecm30SpeechPlatform *self);
void pecm30_speech_platform_watch_idle (Pecm30SpeechPlatform *self, GObject *owner, GCallback callback);
const Pecm30SpeechScope *pecm30_speech_platform_scope (Pecm30SpeechPlatform *self);
const Pecm30SpeechBackendOps *pecm30_speech_platform_get_ops (void);
gboolean pecm30_speech_platform_begin_idle_claim (Pecm30SpeechPlatform *self, GError **error);
gboolean pecm30_speech_platform_retire (Pecm30SpeechPlatform *self, GError **error);
GVariant *pecm30_speech_platform_configured_profile (Pecm30SpeechPlatform *self);
GVariant *pecm30_speech_platform_snapshot (Pecm30SpeechPlatform *self);

#endif

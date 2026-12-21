#ifndef PECM30_SPEECH_MEDIA_GUARD_H
#define PECM30_SPEECH_MEDIA_GUARD_H

#include "pecm30-speech-lifecycle.h"

typedef struct _Pecm30SpeechMediaGuard Pecm30SpeechMediaGuard;
typedef gboolean (*Pecm30SpeechMediaGuardValidate) (GObject *owner, const Pecm30SpeechScope *scope, GError **error);

Pecm30SpeechMediaGuard *pecm30_speech_media_guard_new (GObject *owner, const Pecm30SpeechScope *scope,
                                                     Pecm30SpeechMediaGuardValidate validate, GError **error);
gboolean pecm30_speech_media_guard_try_acquire (Pecm30SpeechMediaGuard *self, GError **error);
gboolean pecm30_speech_media_guard_check (Pecm30SpeechMediaGuard *self, GError **error);
gboolean pecm30_speech_media_guard_release (Pecm30SpeechMediaGuard *self, GError **error);
GVariant *pecm30_speech_media_guard_snapshot (Pecm30SpeechMediaGuard *self);
void pecm30_speech_media_guard_free (Pecm30SpeechMediaGuard *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Pecm30SpeechMediaGuard, pecm30_speech_media_guard_free)

#endif

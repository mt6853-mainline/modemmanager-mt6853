#ifndef PECM30_SPEECH_MEDIA_LATCH_H
#define PECM30_SPEECH_MEDIA_LATCH_H

#include <gio/gio.h>
#include <sys/types.h>
#include "pecm30-speech-media-protocol.h"

#define PECM30_SPEECH_MEDIA_DIRECTORY PECM30_MEDIA_GATE_DIRECTORY

typedef struct _Pecm30SpeechMediaLatch Pecm30SpeechMediaLatch;

Pecm30SpeechMediaLatch *pecm30_speech_media_latch_new (int directory, const gchar *path, gid_t group, const gchar *token, GError **error);
gboolean pecm30_speech_media_latch_block (Pecm30SpeechMediaLatch *self, GError **error);
gboolean pecm30_speech_media_latch_check (Pecm30SpeechMediaLatch *self, GError **error);
gboolean pecm30_speech_media_latch_clear (Pecm30SpeechMediaLatch *self, GError **error);
gboolean pecm30_speech_media_latch_owned (Pecm30SpeechMediaLatch *self);
gboolean pecm30_speech_media_latch_allowed (int directory, gid_t group, GError **error);
gboolean pecm30_speech_media_latch_system_allowed (GError **error);
void pecm30_speech_media_latch_free (Pecm30SpeechMediaLatch *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Pecm30SpeechMediaLatch, pecm30_speech_media_latch_free)

#endif

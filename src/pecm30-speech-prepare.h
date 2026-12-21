#ifndef PECM30_SPEECH_PREPARE_H
#define PECM30_SPEECH_PREPARE_H

#include "pecm30-speech-transport.h"
#include "pecm30-speech-parameter-pool.h"
#include "pecm30-speech-info.h"

#define PECM30_TYPE_SPEECH_PREPARE (pecm30_speech_prepare_get_type ())
G_DECLARE_FINAL_TYPE (Pecm30SpeechPrepare, pecm30_speech_prepare, PECM30, SPEECH_PREPARE, GObject)

Pecm30SpeechPrepare *pecm30_speech_prepare_new (Pecm30SpeechTransport *transport, Pecm30SpeechParameterPool *pool,
                                              const Pecm30SpeechScope *scope, guint volume, guint ack_timeout_ms,
                                              const struct pecm30_speech_info_config *config, GError **error);
void pecm30_speech_prepare_run (Pecm30SpeechPrepare *self, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_speech_prepare_finish (Pecm30SpeechPrepare *self, GAsyncResult *result, GBytes **speech_info,
                                      Pecm30SpeechTransportInfo *kernel, Pecm30SpeechParameterIdentity *identity, GError **error);
GVariant *pecm30_speech_prepare_snapshot (Pecm30SpeechPrepare *self);
void pecm30_speech_prepare_claim_idle (Pecm30SpeechPrepare *self, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_speech_prepare_claim_idle_finish (Pecm30SpeechPrepare *self, GAsyncResult *result,
                                                 Pecm30SpeechTransportInfo *kernel, GError **error);

#endif

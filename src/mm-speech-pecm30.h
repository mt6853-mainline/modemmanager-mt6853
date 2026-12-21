#ifndef MM_SPEECH_PECM30_H
#define MM_SPEECH_PECM30_H

#include "mm-base-modem.h"
#include "mm-iface-modem-voice.h"
#include "pecm30-speech-lifecycle.h"

void pecm30_mm_speech_setup (MMBaseModem *modem);
void pecm30_mm_speech_dispose (MMBaseModem *modem);
gboolean pecm30_mm_speech_retire (MMBaseModem *modem, GError **error);
GVariant *pecm30_mm_speech_snapshot (MMBaseModem *modem);
gboolean pecm30_mm_speech_bind (MMBaseModem *modem, const Pecm30SpeechScope *scope,
                               const Pecm30SpeechBackendOps *ops, gpointer backend,
                               GDestroyNotify destroy, GError **error);
void pecm30_mm_speech_setup_audio (MMIfaceModemVoice *modem, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_mm_speech_setup_audio_finish (MMIfaceModemVoice *modem, GAsyncResult *result,
                                             MMPort **audio_port, MMCallAudioFormat **audio_format, GError **error);
void pecm30_mm_speech_cleanup_audio (MMIfaceModemVoice *modem, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_mm_speech_cleanup_audio_finish (MMIfaceModemVoice *modem, GAsyncResult *result, GError **error);

#endif

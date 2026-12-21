#ifndef PECM30_SPEECH_PCM_H
#define PECM30_SPEECH_PCM_H

#include <alsa/asoundlib.h>
#include "pecm30-speech-lifecycle.h"

typedef struct _Pecm30SpeechPcm Pecm30SpeechPcm;
typedef gboolean (*Pecm30SpeechPcmValidate) (GObject *owner, const Pecm30SpeechScope *scope, GError **error);

typedef struct {
    int card;
    int device;
    guint rate;
    guint channels;
    snd_pcm_format_t format;
    snd_pcm_state_t playback_state;
    snd_pcm_state_t capture_state;
    gboolean playback_open;
    gboolean capture_open;
    gboolean stop_confirmed;
} Pecm30SpeechPcmInfo;

typedef struct {
    guint checked_directions;
    guint owned_hostless_directions;
} Pecm30SpeechPcmMediaInfo;

Pecm30SpeechPcm *pecm30_speech_pcm_new (GObject *owner, const Pecm30SpeechScope *scope, guint rate,
                                      Pecm30SpeechPcmValidate validate, GError **error);
gboolean pecm30_speech_pcm_probe (Pecm30SpeechPcm *self, int *card, int *device, GError **error);
gboolean pecm30_speech_pcm_jack_output (Pecm30SpeechPcm *self, guint32 *output, GError **error);
gboolean pecm30_speech_pcm_media_idle (Pecm30SpeechPcm *self, Pecm30SpeechPcmMediaInfo *info, GError **error);
gboolean pecm30_speech_pcm_prepare (Pecm30SpeechPcm *self, GError **error);
gboolean pecm30_speech_pcm_start (Pecm30SpeechPcm *self, GError **error);
gboolean pecm30_speech_pcm_inspect (Pecm30SpeechPcm *self, Pecm30SpeechPcmInfo *info, GError **error);
gboolean pecm30_speech_pcm_stop (Pecm30SpeechPcm *self, GError **error);
void pecm30_speech_pcm_free (Pecm30SpeechPcm *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Pecm30SpeechPcm, pecm30_speech_pcm_free)

#endif

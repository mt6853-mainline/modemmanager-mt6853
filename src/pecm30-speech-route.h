#ifndef PECM30_SPEECH_ROUTE_H
#define PECM30_SPEECH_ROUTE_H

#include <alsa/asoundlib.h>
#include "pecm30-speech-lifecycle.h"

typedef struct _Pecm30SpeechRoute Pecm30SpeechRoute;

typedef enum {
    PECM30_SPEECH_ROUTE_PREPARE,
    PECM30_SPEECH_ROUTE_INSPECT,
    PECM30_SPEECH_ROUTE_UNMUTE,
    PECM30_SPEECH_ROUTE_MUTE,
    PECM30_SPEECH_ROUTE_RESTORE
} Pecm30SpeechRouteAction;

typedef gboolean (*Pecm30SpeechRouteAuthorize) (GObject *owner, const Pecm30SpeechScope *scope,
                                               Pecm30SpeechRouteAction action, GError **error);
typedef gboolean (*Pecm30SpeechRouteCheckpoint) (GVariant *snapshot, gpointer user_data, GError **error);

typedef struct {
    int card;
    guint32 output_device;
    guint locked_controls;
    gboolean prepared;
    gboolean muted;
    gboolean restored;
} Pecm30SpeechRouteInfo;

Pecm30SpeechRoute *pecm30_speech_route_new (GObject *owner, const Pecm30SpeechScope *scope, int card,
                                          guint32 output_device, Pecm30SpeechRouteAuthorize authorize, GError **error);
gboolean pecm30_speech_route_set_checkpoint (Pecm30SpeechRoute *self, Pecm30SpeechRouteCheckpoint checkpoint,
                                             gpointer user_data, GError **error);
gboolean pecm30_speech_route_prepare (Pecm30SpeechRoute *self, GError **error);
gboolean pecm30_speech_route_set_muted (Pecm30SpeechRoute *self, gboolean muted, GError **error);
gboolean pecm30_speech_route_inspect (Pecm30SpeechRoute *self, Pecm30SpeechRouteInfo *info, GError **error);
gboolean pecm30_speech_route_restore (Pecm30SpeechRoute *self, GError **error);
gboolean pecm30_speech_route_force_quiet (Pecm30SpeechRoute *self, GError **error);
GVariant *pecm30_speech_route_snapshot (Pecm30SpeechRoute *self);
void pecm30_speech_route_free (Pecm30SpeechRoute *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Pecm30SpeechRoute, pecm30_speech_route_free)

#endif

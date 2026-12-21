#ifndef PECM30_SPEECH_PARAMETER_POOL_H
#define PECM30_SPEECH_PARAMETER_POOL_H

#include <gio/gio.h>

#define PECM30_TYPE_SPEECH_PARAMETER_POOL (pecm30_speech_parameter_pool_get_type ())
G_DECLARE_FINAL_TYPE (Pecm30SpeechParameterPool, pecm30_speech_parameter_pool, PECM30, SPEECH_PARAMETER_POOL, GObject)

typedef struct {
    guint32 input_device;
    guint32 output_device;
    guint32 feature_mask;
    guint volume;
    gchar profile[24];
    gchar sha256[65];
} Pecm30SpeechParameterIdentity;

Pecm30SpeechParameterPool *pecm30_speech_parameter_pool_new_from_fd (int directory, const gchar *catalog_sha256, GError **error);
gboolean pecm30_speech_parameter_pool_select (Pecm30SpeechParameterPool *self, guint32 output_device, guint volume,
                                             GBytes **parameters, Pecm30SpeechParameterIdentity *identity, GError **error);
GVariant *pecm30_speech_parameter_pool_snapshot (Pecm30SpeechParameterPool *self);

#endif

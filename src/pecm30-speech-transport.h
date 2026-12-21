#ifndef PECM30_SPEECH_TRANSPORT_H
#define PECM30_SPEECH_TRANSPORT_H

#include "pecm30-speech-lifecycle.h"
#include "pecm30-speech-protocol.h"

#define PECM30_TYPE_SPEECH_TRANSPORT (pecm30_speech_transport_get_type ())
G_DECLARE_FINAL_TYPE (Pecm30SpeechTransport, pecm30_speech_transport, PECM30, SPEECH_TRANSPORT, GObject)

typedef gboolean (*Pecm30SpeechTransportValidate) (GObject *owner, const Pecm30SpeechScope *scope, GError **error);

typedef struct {
    struct pecm30_speech_call_request call;
    struct pecm30_speech_shm_request shared;
    struct pecm30_speech_shm_request usip;
} Pecm30SpeechTransportInfo;

Pecm30SpeechTransport *pecm30_speech_transport_new (GObject *owner, const Pecm30SpeechScope *scope,
                                                  Pecm30SpeechTransportValidate validate, GError **error);
gboolean pecm30_speech_transport_open (Pecm30SpeechTransport *self, GError **error);
gboolean pecm30_speech_transport_start_receiver (Pecm30SpeechTransport *self, GError **error);
void pecm30_speech_transport_send (Pecm30SpeechTransport *self, const struct pecm30_speech_message *message,
                                  GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_speech_transport_send_finish (Pecm30SpeechTransport *self, GAsyncResult *result, GError **error);
gboolean pecm30_speech_transport_inspect (Pecm30SpeechTransport *self, Pecm30SpeechTransportInfo *info, GError **error);
gboolean pecm30_speech_transport_initialize (Pecm30SpeechTransport *self, gboolean usip,
                                            struct pecm30_speech_shm_request *receipt, GError **error);
gboolean pecm30_speech_transport_copy_parameters (Pecm30SpeechTransport *self, GBytes *parameters, guint32 expected_index,
                                                 struct pecm30_speech_shm_request *receipt, GError **error);
gboolean pecm30_speech_transport_stage (Pecm30SpeechTransport *self, GBytes *parameters, guint64 call_id,
                                       guint64 transaction_id, guint32 expected_index, guint32 output_device,
                                       struct pecm30_speech_stage_request *receipt, GError **error);
gboolean pecm30_speech_transport_claim (Pecm30SpeechTransport *self, guint timeout_ms,
                                       struct pecm30_speech_call_request *receipt, GError **error);
gboolean pecm30_speech_transport_cancel (Pecm30SpeechTransport *self, guint64 call_id, guint64 transaction_id,
                                        struct pecm30_speech_call_request *receipt, GError **error);
gboolean pecm30_speech_transport_reset (Pecm30SpeechTransport *self, guint64 call_id, guint64 transaction_id,
                                       struct pecm30_speech_call_request *receipt, GError **error);
gboolean pecm30_speech_transport_release (Pecm30SpeechTransport *self, guint64 call_id, guint64 transaction_id,
                                         struct pecm30_speech_call_request *receipt, GError **error);
GVariant *pecm30_speech_transport_snapshot (Pecm30SpeechTransport *self);
gboolean pecm30_speech_transport_has_scope (Pecm30SpeechTransport *self, const Pecm30SpeechScope *scope);
GMainContext *pecm30_speech_transport_ref_owner_context (Pecm30SpeechTransport *self);
void pecm30_speech_transport_close (Pecm30SpeechTransport *self);
gboolean pecm30_speech_transport_release_returned (Pecm30SpeechTransport *self);

#endif

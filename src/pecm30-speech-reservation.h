#ifndef PECM30_SPEECH_RESERVATION_H
#define PECM30_SPEECH_RESERVATION_H

#include "pecm30-speech-lifecycle.h"
#include "pecm30-speech-session.h"

#define PECM30_TYPE_SPEECH_RESERVATION (pecm30_speech_reservation_get_type ())
G_DECLARE_FINAL_TYPE (Pecm30SpeechReservation, pecm30_speech_reservation, PECM30, SPEECH_RESERVATION, GObject)

typedef gboolean (*Pecm30SpeechReservationValidate) (GObject *owner, const Pecm30SpeechScope *scope, GError **error);

Pecm30SpeechReservation *pecm30_speech_reservation_new (GObject *owner, const Pecm30SpeechScope *scope,
                                                       const gchar *session_address, int card,
                                                       Pecm30SpeechReservationValidate validate, GError **error);
Pecm30SpeechReservation *pecm30_speech_reservation_new_for_session (GObject *owner, const Pecm30SpeechScope *scope,
                                                                  Pecm30SpeechSession *session, const gchar *helper,
                                                                  int card, Pecm30SpeechReservationValidate validate,
                                                                  GError **error);
void pecm30_speech_reservation_acquire (Pecm30SpeechReservation *self, GCancellable *cancellable,
                                       GAsyncReadyCallback callback, gpointer user_data);
void pecm30_speech_reservation_check (Pecm30SpeechReservation *self, GCancellable *cancellable,
                                     GAsyncReadyCallback callback, gpointer user_data);
void pecm30_speech_reservation_check_media_gate (Pecm30SpeechReservation *self, gboolean require_clear,
                                                GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data);
void pecm30_speech_reservation_release (Pecm30SpeechReservation *self, GCancellable *cancellable,
                                       GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_speech_reservation_finish (Pecm30SpeechReservation *self, GAsyncResult *result, GError **error);
GVariant *pecm30_speech_reservation_snapshot (Pecm30SpeechReservation *self);

#endif

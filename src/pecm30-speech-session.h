#ifndef PECM30_SPEECH_SESSION_H
#define PECM30_SPEECH_SESSION_H

#include <gio/gio.h>

#define PECM30_TYPE_SPEECH_SESSION (pecm30_speech_session_get_type ())
G_DECLARE_FINAL_TYPE (Pecm30SpeechSession, pecm30_speech_session, PECM30, SPEECH_SESSION, GObject)

Pecm30SpeechSession *pecm30_speech_session_new (GDBusConnection *system_bus, guint timeout_ms, GError **error);
void pecm30_speech_session_resolve (Pecm30SpeechSession *self, GCancellable *cancellable,
                                   GAsyncReadyCallback callback, gpointer user_data);
void pecm30_speech_session_check (Pecm30SpeechSession *self, GCancellable *cancellable,
                                 GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_speech_session_finish (Pecm30SpeechSession *self, GAsyncResult *result, GError **error);
gboolean pecm30_speech_session_dup_runtime (Pecm30SpeechSession *self, int *descriptor, guint32 *uid, GError **error);
gboolean pecm30_speech_session_matches_owner (Pecm30SpeechSession *self, GMainContext *context);
GVariant *pecm30_speech_session_snapshot (Pecm30SpeechSession *self);

#endif

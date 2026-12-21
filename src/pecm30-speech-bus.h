#ifndef PECM30_SPEECH_BUS_H
#define PECM30_SPEECH_BUS_H

#include <gio/gio.h>

GSocketConnection *pecm30_speech_bus_open_sync (int runtime_descriptor, guint32 uid, const gchar *helper,
                                               guint timeout_ms, GCancellable *cancellable, GError **error);
GDBusConnection *pecm30_speech_bus_connect_sync (int runtime_descriptor, guint32 uid, const gchar *helper,
                                                guint timeout_ms, GCancellable *cancellable, GError **error);

#endif

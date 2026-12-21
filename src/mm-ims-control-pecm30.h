#ifndef MM_IMS_CONTROL_PECM30_H
#define MM_IMS_CONTROL_PECM30_H

#include "mm-base-modem.h"
#include "pecm30-ims-protocol.h"

void pecm30_ims_control_setup (MMBaseModem *modem);
void pecm30_ims_control_dispose (MMBaseModem *modem);
void pecm30_ims_control_receive (MMBaseModem *modem, const gchar *line);
void pecm30_ims_control_interface (MMBaseModem *modem, gpointer port, const gchar *line);
void pecm30_ims_control_bearer_failed (MMBaseModem *modem, const GError *error);
void pecm30_ims_control_bearer_drained (MMBaseModem *modem);
GVariant *pecm30_ims_control_snapshot (MMBaseModem *modem);
gboolean pecm30_ims_control_needs_stop (MMBaseModem *modem);
gboolean pecm30_ims_control_submit_allowed (MMBaseModem *modem, gpointer owner);
guint pecm30_ims_control_filter_services (MMBaseModem *modem, guint reported);
guint64 pecm30_ims_control_voice_epoch (MMBaseModem *modem, gpointer port);
void pecm30_ims_control_start (MMBaseModem *modem, const Pecm30ImsConfig *config,
                             GAsyncReadyCallback callback, gpointer user_data);
void pecm30_ims_control_stop (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data);
void pecm30_ims_control_recover (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_ims_control_operation_finish (MMBaseModem *modem, GAsyncResult *result, GError **error);

#endif

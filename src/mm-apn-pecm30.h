#ifndef MM_APN_PECM30_H
#define MM_APN_PECM30_H

#include "mm-base-modem.h"
#include "pecm30-apn-protocol.h"

void pecm30_apn_setup (MMBaseModem *modem);
void pecm30_apn_dispose (MMBaseModem *modem);
void pecm30_apn_abort (MMBaseModem *modem, const GError *error);
void pecm30_apn_prepare (MMBaseModem *modem, Pecm30ApnProfile profile,
                        GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_apn_prepare_finish (MMBaseModem *modem, GAsyncResult *result, GError **error);
gchar *pecm30_apn_prepare_finish_binding (MMBaseModem *modem, GAsyncResult *result, GError **error);
gboolean pecm30_apn_quiet (MMBaseModem *modem, GError **error);
GVariant *pecm30_apn_snapshot (MMBaseModem *modem);

#endif

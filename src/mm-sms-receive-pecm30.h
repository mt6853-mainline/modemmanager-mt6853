#ifndef MM_SMS_RECEIVE_PECM30_H
#define MM_SMS_RECEIVE_PECM30_H

#include "mm-base-modem.h"
#include "mm-iface-modem-messaging.h"

void pecm30_sms_receive_setup (MMBaseModem *modem);
gboolean pecm30_sms_submit_quiet (MMBaseModem *modem);
gboolean pecm30_sms_submit_after_ack (MMBaseModem *modem, GTask *task, void (*next) (GTask *));
gboolean pecm30_sms_submit_begin (MMBaseModem *modem, MMPort *port, gpointer owner);
gboolean pecm30_sms_submit_end (MMBaseModem *modem, gpointer owner, gboolean terminal);
void pecm30_sms_receive_dispose (MMBaseModem *modem);
void pecm30_sms_receive_disable (MMBaseModem *modem);
void pecm30_sms_receive_enable (MMIfaceModemMessaging *self, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_sms_receive_enable_finish (MMIfaceModemMessaging *self, GAsyncResult *result, GError **error);

#endif

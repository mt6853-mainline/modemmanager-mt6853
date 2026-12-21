#ifndef MM_RADIO_PECM30_H
#define MM_RADIO_PECM30_H

#include "mm-base-modem.h"
#include "mm-iface-modem.h"
#include "mm-iface-modem-3gpp.h"

void pecm30_radio_setup (MMBaseModem *modem);
void pecm30_radio_dispose (MMBaseModem *modem);
void pecm30_radio_iface_init (MMIfaceModemInterface *iface);
void pecm30_radio_3gpp_iface_init (MMIfaceModem3gppInterface *iface);
void pecm30_radio_recovery_check (MMBaseModem *modem);
MMPortSerialAt *pecm30_radio_peek_network (MMBaseModem *modem);

#endif

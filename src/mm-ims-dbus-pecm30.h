#ifndef MM_IMS_DBUS_PECM30_H
#define MM_IMS_DBUS_PECM30_H

#include "mm-base-modem.h"

void pecm30_ims_dbus_class_init (GObjectClass *object_class);
void pecm30_ims_dbus_setup (MMBaseModem *modem);
void pecm30_ims_dbus_dispose (MMBaseModem *modem);
gboolean pecm30_ims_dbus_schedule_owned_stop (MMBaseModem *modem);

#endif

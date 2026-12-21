#ifndef MM_BEARER_PECM30_H
#define MM_BEARER_PECM30_H

#include "mm-base-bearer.h"
#include "mm-base-modem.h"

MMBaseBearer *mm_bearer_pecm30_new (MMBaseModem *modem, MMBearerProperties *properties, GError **error);

#endif

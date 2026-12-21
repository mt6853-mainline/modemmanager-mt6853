#ifndef MM_IMS_BEARER_PECM30_H
#define MM_IMS_BEARER_PECM30_H

#include "mm-base-modem.h"
#include "pecm30-ims-protocol.h"

typedef struct _Pecm30ImsBearerRecovery Pecm30ImsBearerRecovery;

void pecm30_ims_bearer_setup (MMBaseModem *modem);
void pecm30_ims_bearer_dispose (MMBaseModem *modem);
void pecm30_ims_bearer_freeze (MMBaseModem *modem, const GError *error);
gboolean pecm30_ims_bearer_revoke_disable (MMBaseModem *modem);
gboolean pecm30_ims_bearer_receive (MMBaseModem *modem, const gchar *line);
gboolean pecm30_ims_bearer_drained (MMBaseModem *modem);
gboolean pecm30_ims_bearer_interface_begin (MMBaseModem *modem, const gchar *transaction);
gboolean pecm30_ims_bearer_interface_held (MMBaseModem *modem, const gchar *transaction);
gboolean pecm30_ims_bearer_interface_end (MMBaseModem *modem, const gchar *transaction);
GVariant *pecm30_ims_bearer_snapshot (MMBaseModem *modem);
void pecm30_ims_bearer_enable (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data);
void pecm30_ims_bearer_enable_owned (MMBaseModem *modem, const gchar *binding, const gchar *transaction, GAsyncReadyCallback callback, gpointer user_data);
Pecm30ImsBearerRecovery *pecm30_ims_bearer_recovery_prepare (MMBaseModem *modem, const gchar *binding, const gchar *transaction, GError **error);
gboolean pecm30_ims_bearer_recovery_commit (MMBaseModem *modem, Pecm30ImsBearerRecovery *recovery, gboolean *owned, GError **error);
void pecm30_ims_bearer_recovery_free (Pecm30ImsBearerRecovery *recovery);
gboolean pecm30_ims_bearer_recovery_resume (MMBaseModem *modem, GError **error);
void pecm30_ims_bearer_disable (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_ims_bearer_operation_finish (MMBaseModem *modem, GAsyncResult *result, GError **error);

#endif

#ifndef MM_IMS_PECM30_H
#define MM_IMS_PECM30_H

#include "mm-base-modem.h"
#include "mm-port-serial-at.h"
#include "pecm30-ims-protocol.h"

void pecm30_ims_setup (MMBaseModem *modem);
void pecm30_ims_selection_begin (MMBaseModem *modem);
gboolean pecm30_ims_data_available (MMBaseModem *modem);
gboolean pecm30_ims_data_idle (MMBaseModem *modem);
gboolean pecm30_ims_data_attach (MMBaseModem *modem, GObject *owner, MMPortSerialAt **ports,
                                MMPortSerialAtUnsolicitedMsgFn callback);
void pecm30_ims_data_detach (MMBaseModem *modem, GObject *owner);
gboolean pecm30_ims_submit_allowed (MMBaseModem *modem);
void pecm30_ims_submit_fence (MMBaseModem *modem);
void pecm30_ims_dispose (MMBaseModem *modem);
GVariant *pecm30_ims_snapshot (MMBaseModem *modem);
void pecm30_ims_refresh (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_ims_refresh_finish (MMBaseModem *modem, GAsyncResult *result, GError **error);
void pecm30_ims_probe_prerequisites (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_ims_probe_prerequisites_finish (MMBaseModem *modem, GAsyncResult *result, GError **error);
void pecm30_ims_inspect_provisioning (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_ims_inspect_provisioning_finish (MMBaseModem *modem, GAsyncResult *result, GError **error);
void pecm30_ims_inspect_sms_policy (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_ims_inspect_sms_policy_finish (MMBaseModem *modem, GAsyncResult *result, GError **error);
void pecm30_ims_probe_transport (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_ims_probe_transport_finish (MMBaseModem *modem, GAsyncResult *result, GError **error);
void pecm30_ims_inspect_configuration (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data);
gboolean pecm30_ims_inspect_configuration_finish (MMBaseModem *modem, GAsyncResult *result, GError **error);
gboolean pecm30_ims_command_claim (MMBaseModem *modem, gpointer owner, GError **error);
void pecm30_ims_command_release (MMBaseModem *modem, gpointer owner);
void pecm30_ims_private_boundary (MMBaseModem *modem, gpointer owner, gboolean gap);
gboolean pecm30_ims_accept_registration_query (MMBaseModem *modem, gpointer owner, const gchar *response);

#endif

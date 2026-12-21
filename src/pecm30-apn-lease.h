#ifndef PECM30_APN_LEASE_H
#define PECM30_APN_LEASE_H

#include <gio/gio.h>

typedef struct _Pecm30ApnLease Pecm30ApnLease;

gchar *pecm30_apn_binding_load (GError **error);
Pecm30ApnLease *pecm30_apn_lease_open (const gchar *binding, guint target, GError **error);
gboolean pecm30_apn_lease_existing (Pecm30ApnLease *lease);
gboolean pecm30_apn_lease_validate (Pecm30ApnLease *lease, const gchar *binding, GError **error);
gboolean pecm30_apn_lease_claim (Pecm30ApnLease *lease, const gchar *binding, GError **error);
gboolean pecm30_apn_lease_remove (Pecm30ApnLease *lease, const gchar *binding, GError **error);
void pecm30_apn_lease_free (Pecm30ApnLease *lease);

gboolean pecm30_apn_intent_pending (GError **error);

gboolean pecm30_apn_lease_prepare (Pecm30ApnLease *lease, guint original, const gchar *transaction, GError **error);
gint pecm30_apn_lease_original (Pecm30ApnLease *lease);
const gchar *pecm30_apn_lease_transaction (Pecm30ApnLease *lease);
gboolean pecm30_apn_lease_busy (Pecm30ApnLease *lease);
gboolean pecm30_apn_lease_mark_busy (Pecm30ApnLease *lease, const gchar *binding, gboolean busy, GError **error);

#endif

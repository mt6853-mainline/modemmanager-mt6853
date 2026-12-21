#ifndef PECM30_IMS_CONTROL_LEASE_H
#define PECM30_IMS_CONTROL_LEASE_H

#include <gio/gio.h>

typedef struct _Pecm30ImsControlLease Pecm30ImsControlLease;

gchar *pecm30_ims_control_binding_load (GError **error);
Pecm30ImsControlLease *pecm30_ims_control_lease_open (const gchar *binding, guint target, GError **error);
gboolean pecm30_ims_control_lease_existing (Pecm30ImsControlLease *lease);
gboolean pecm30_ims_control_lease_validate (Pecm30ImsControlLease *lease, const gchar *binding, GError **error);
gboolean pecm30_ims_control_lease_claim (Pecm30ImsControlLease *lease, const gchar *binding, GError **error);
gboolean pecm30_ims_control_lease_remove (Pecm30ImsControlLease *lease, const gchar *binding, GError **error);
void pecm30_ims_control_lease_free (Pecm30ImsControlLease *lease);

gboolean pecm30_ims_control_intent_pending (GError **error);

gboolean pecm30_ims_control_lease_prepare (Pecm30ImsControlLease *lease, guint original, const gchar *transaction, GError **error);
gint pecm30_ims_control_lease_original (Pecm30ImsControlLease *lease);
const gchar *pecm30_ims_control_lease_transaction (Pecm30ImsControlLease *lease);
gboolean pecm30_ims_control_lease_busy (Pecm30ImsControlLease *lease);
gboolean pecm30_ims_control_lease_mark_busy (Pecm30ImsControlLease *lease, const gchar *binding, gboolean busy, GError **error);

#endif

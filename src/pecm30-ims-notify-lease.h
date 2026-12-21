#ifndef PECM30_IMS_NOTIFY_LEASE_H
#define PECM30_IMS_NOTIFY_LEASE_H

#include <gio/gio.h>

typedef struct _Pecm30ImsNotifyLease Pecm30ImsNotifyLease;

gchar *pecm30_ims_notify_binding_load (GError **error);
Pecm30ImsNotifyLease *pecm30_ims_notify_lease_open (const gchar *binding, guint target, GError **error);
gboolean pecm30_ims_notify_lease_existing (Pecm30ImsNotifyLease *lease);
gboolean pecm30_ims_notify_lease_validate (Pecm30ImsNotifyLease *lease, const gchar *binding, GError **error);
gboolean pecm30_ims_notify_lease_claim (Pecm30ImsNotifyLease *lease, const gchar *binding, GError **error);
gboolean pecm30_ims_notify_lease_remove (Pecm30ImsNotifyLease *lease, const gchar *binding, GError **error);
void pecm30_ims_notify_lease_free (Pecm30ImsNotifyLease *lease);

gboolean pecm30_ims_notify_intent_pending (GError **error);

gboolean pecm30_ims_notify_lease_prepare (Pecm30ImsNotifyLease *lease, guint original, const gchar *transaction, GError **error);
gint pecm30_ims_notify_lease_original (Pecm30ImsNotifyLease *lease);
const gchar *pecm30_ims_notify_lease_transaction (Pecm30ImsNotifyLease *lease);
gboolean pecm30_ims_notify_lease_busy (Pecm30ImsNotifyLease *lease);
gboolean pecm30_ims_notify_lease_mark_busy (Pecm30ImsNotifyLease *lease, const gchar *binding, gboolean busy, GError **error);

#endif

#ifndef PECM30_EREG_LEASE_H
#define PECM30_EREG_LEASE_H

#include <gio/gio.h>

typedef struct _Pecm30EregLease Pecm30EregLease;

gchar *pecm30_ereg_binding_load (GError **error);
Pecm30EregLease *pecm30_ereg_lease_open (const gchar *binding, guint target, GError **error);
gboolean pecm30_ereg_lease_existing (Pecm30EregLease *lease);
gboolean pecm30_ereg_lease_validate (Pecm30EregLease *lease, const gchar *binding, GError **error);
gboolean pecm30_ereg_lease_claim (Pecm30EregLease *lease, const gchar *binding, GError **error);
gboolean pecm30_ereg_lease_remove (Pecm30EregLease *lease, const gchar *binding, GError **error);
void pecm30_ereg_lease_free (Pecm30EregLease *lease);

#endif

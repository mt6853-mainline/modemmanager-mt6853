#ifndef PECM30_IDENTITY_H
#define PECM30_IDENTITY_H

#include <glib.h>

#define PECM30_IDENTITY_MAX_LENGTH 64

gboolean pecm30_identity_parse_values (const gchar * const *values, gsize n_values,
                                       gchar **out_serial, GError **error);
gboolean pecm30_identity_parse_cmdline (const gchar *command_line,
                                        gchar **out_serial, GError **error);
gboolean pecm30_identity_get (gchar **out_serial, GError **error);
gchar *pecm30_identity_regex_escape (const gchar *serial);

#endif

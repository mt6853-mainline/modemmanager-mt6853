#include "pecm30-identity.h"

#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <string.h>
#include <unistd.h>

static const gchar *cmdline_path = "/proc/cmdline";
static const gchar *cmdline_prefixes[] = {
    "androidboot.serialno=",
    "oplusboot.serialno=",
};
static const gchar *devicetree_paths[] = {
    "/sys/firmware/devicetree/base/firmware/android/serialno",
    "/sys/firmware/devicetree/base/chosen/serialno",
    "/sys/firmware/devicetree/base/serial-number",
};

static gboolean
identity_error (GError **error, GIOErrorEnum code, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, code, message);
    return FALSE;
}

static gboolean
identity_valid_value (const gchar *value, gsize *length)
{
    gsize size;

    if (!value)
        return FALSE;
    for (size = 0; size <= PECM30_IDENTITY_MAX_LENGTH && value[size]; size++)
        ;
    if (!size || size > PECM30_IDENTITY_MAX_LENGTH)
        return FALSE;
    for (gsize index = 0; index < size; index++) {
        guchar byte = (guchar) value[index];

        if (byte < 0x21 || byte > 0x7e)
            return FALSE;
    }
    if (length)
        *length = size;
    return TRUE;
}

static gboolean
identity_collect_cmdline (const gchar *command_line, GPtrArray *values, GError **error)
{
    g_auto(GStrv) tokens = NULL;

    if (!command_line)
        return identity_error (error, G_IO_ERROR_INVALID_DATA, "Command line is missing");
    tokens = g_strsplit_set (command_line, " \t\r\n", -1);
    for (guint index = 0; tokens[index]; index++) {
        for (gsize prefix = 0; prefix < G_N_ELEMENTS (cmdline_prefixes); prefix++) {
            gsize length = strlen (cmdline_prefixes[prefix]);

            if (g_str_has_prefix (tokens[index], cmdline_prefixes[prefix])) {
                g_ptr_array_add (values, g_strdup (tokens[index] + length));
                break;
            }
        }
    }
    return TRUE;
}

static gboolean
identity_read_file (const gchar *path, gsize limit, gboolean trim_property,
                    gchar **out_value, gboolean *present, GError **error)
{
    g_autofree gchar *buffer = NULL;
    gsize used = 0;
    int descriptor;

    *out_value = NULL;
    *present = FALSE;
    descriptor = open (path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        if (errno == ENOENT || errno == ENOTDIR)
            return TRUE;
        return identity_error (error, g_io_error_from_errno (errno), "Open PECM30 identity source");
    }
    buffer = g_malloc0 (limit + 2);
    while (used <= limit) {
        ssize_t count = read (descriptor, buffer + used, limit + 1 - used);

        if (count < 0) {
            int saved = errno;

            if (saved == EINTR)
                continue;
            close (descriptor);
            return identity_error (error, g_io_error_from_errno (saved), "Read PECM30 identity source");
        }
        if (!count)
            break;
        used += (gsize) count;
    }
    close (descriptor);
    if (used > limit)
        return identity_error (error, G_IO_ERROR_INVALID_DATA, "PECM30 identity source is oversized");
    if (trim_property) {
        while (used > 0 && (buffer[used - 1] == '\0' || buffer[used - 1] == '\n' || buffer[used - 1] == '\r'))
            used--;
    }
    if (memchr (buffer, '\0', used))
        return identity_error (error, G_IO_ERROR_INVALID_DATA, "PECM30 identity source contains NUL bytes");
    buffer[used] = '\0';
    *out_value = g_steal_pointer (&buffer);
    *present = TRUE;
    return TRUE;
}

gboolean
pecm30_identity_parse_values (const gchar * const *values, gsize n_values,
                              gchar **out_serial, GError **error)
{
    gchar *serial = NULL;

    if (!values || !n_values)
        return identity_error (error, G_IO_ERROR_INVALID_DATA, "No PECM30 serial identity is available");
    for (gsize index = 0; index < n_values; index++) {
        if (!identity_valid_value (values[index], NULL))
            return identity_error (error, G_IO_ERROR_INVALID_DATA, "PECM30 serial identity is empty, oversized or not visible ASCII");
        if (!serial)
            serial = g_strdup (values[index]);
        else if (g_strcmp0 (serial, values[index])) {
            g_free (serial);
            return identity_error (error, G_IO_ERROR_INVALID_DATA, "PECM30 serial identity sources conflict");
        }
    }
    if (out_serial)
        *out_serial = serial;
    else
        g_free (serial);
    return TRUE;
}

gboolean
pecm30_identity_parse_cmdline (const gchar *command_line, gchar **out_serial, GError **error)
{
    g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func (g_free);
    gboolean success;

    if (!identity_collect_cmdline (command_line, values, error))
        return FALSE;
    if (!values->len)
        return identity_error (error, G_IO_ERROR_NOT_FOUND, "Command line contains no PECM30 serial identity");
    success = pecm30_identity_parse_values ((const gchar * const *) values->pdata, values->len, out_serial, error);
    return success;
}

gboolean
pecm30_identity_get (gchar **out_serial, GError **error)
{
    g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func (g_free);
    g_autofree gchar *command_line = NULL;
    gboolean present = FALSE;
    gboolean success;

    if (!identity_read_file (cmdline_path, 8192, FALSE, &command_line, &present, error))
        return FALSE;
    if (!present)
        return identity_error (error, G_IO_ERROR_NOT_FOUND, "Kernel command line is unavailable");
    if (!identity_collect_cmdline (command_line, values, error))
        return FALSE;

    for (gsize index = 0; index < G_N_ELEMENTS (devicetree_paths); index++) {
        g_autofree gchar *value = NULL;

        if (!identity_read_file (devicetree_paths[index], 128, TRUE, &value, &present, error))
            return FALSE;
        if (present)
            g_ptr_array_add (values, g_steal_pointer (&value));
    }
    if (!values->len)
        return identity_error (error, G_IO_ERROR_NOT_FOUND, "No PECM30 serial identity is available");
    success = pecm30_identity_parse_values ((const gchar * const *) values->pdata, values->len, out_serial, error);
    return success;
}

gchar *
pecm30_identity_regex_escape (const gchar *serial)
{
    return g_regex_escape_string (serial, -1);
}

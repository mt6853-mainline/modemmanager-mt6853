#ifndef PECM30_BEARER_PROTOCOL_H
#define PECM30_BEARER_PROTOCOL_H

#include <gio/gio.h>
#include <stdlib.h>

static inline gboolean
pecm30_raw_cme_code (const gchar *response, gint *code)
{
    const gchar *start = strstr (response, "\r\n+CME ERROR:");
    gchar *end;
    guint64 value;

    if (!start)
        return FALSE;
    start += strlen ("\r\n+CME ERROR:");
    while (*start == ' ')
        start++;
    if (!g_ascii_isdigit (*start))
        return FALSE;
    value = g_ascii_strtoull (start, &end, 10);
    if (value > G_MAXINT || strncmp (end, "\r\n", 2))
        return FALSE;
    *code = value;
    return TRUE;
}

static inline gboolean
pecm30_native_at_request (gchar **fields, guint *channel, guint *timeout, gchar **command)
{
    gsize length;
    g_autofree guchar *decoded = NULL;
    g_autofree gchar *canonical = NULL;
    gchar *end = NULL;
    guint64 seconds;

    if (g_strv_length (fields) != 4 || g_strcmp0 (fields[0], "AT") ||
        (g_strcmp0 (fields[1], "1") && g_strcmp0 (fields[1], "45")))
        return FALSE;
    seconds = g_ascii_strtoull (fields[2], &end, 10);
    if (!*fields[2] || *end || !seconds || seconds > 900)
        return FALSE;
    decoded = g_base64_decode (fields[3], &length);
    if (length < 2 || length > 511 || memchr (decoded, 0, length) ||
        memchr (decoded, '\r', length) || memchr (decoded, '\n', length))
        return FALSE;
    for (gsize index = 0; index < length; index++) {
        if (decoded[index] < 32 || decoded[index] > 126)
            return FALSE;
    }
    if (memcmp (decoded, "AT", 2))
        return FALSE;
    canonical = g_base64_encode (decoded, length);
    if (g_strcmp0 (canonical, fields[3]))
        return FALSE;
    *channel = !g_strcmp0 (fields[1], "1") ? 1 : 45;
    *timeout = seconds;
    *command = g_strndup ((const gchar *) decoded, length);
    return TRUE;
}

static inline gboolean
pecm30_native_ready (gchar **fields, guint *mtu)
{
    g_autoptr(GInetAddress) address = NULL;
    gchar *end = NULL;
    guint64 value;
    const guint8 *bytes;

    if (g_strv_length (fields) != 3 || g_strcmp0 (fields[0], "READY"))
        return FALSE;
    address = g_inet_address_new_from_string (fields[1]);
    if (!address || g_inet_address_get_family (address) != G_SOCKET_FAMILY_IPV4 ||
        g_inet_address_get_is_loopback (address) || g_inet_address_get_is_any (address) ||
        g_inet_address_get_is_multicast (address) || g_inet_address_get_is_link_local (address))
        return FALSE;
    bytes = g_inet_address_to_bytes (address);
    if (!bytes[0] || bytes[0] >= 224)
        return FALSE;
    value = g_ascii_strtoull (fields[2], &end, 10);
    if (!*fields[2] || *end || value < 68 || value > 1500)
        return FALSE;
    *mtu = value;
    return TRUE;
}

#endif

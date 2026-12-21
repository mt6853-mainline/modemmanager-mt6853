#ifndef PECM30_TELEPHONY_PROTOCOL_H
#define PECM30_TELEPHONY_PROTOCOL_H

#include <glib.h>
#include <string.h>

static inline void
pecm30_normalize_cpms (GString *response)
{
    gchar *line = strstr (response->str, "+CPMS:");
    gsize offset;
    gboolean quoted = FALSE;

    if (!line || (line != response->str && line[-1] != '\n'))
        return;
    offset = (gsize) (line - response->str) + strlen ("+CPMS:");
    while (offset < response->len && response->str[offset] != '\r' && response->str[offset] != '\n') {
        if (response->str[offset] == '"')
            quoted = !quoted;
        if (!quoted && response->str[offset] == ',') {
            while (offset + 1 < response->len && response->str[offset + 1] == ' ')
                g_string_erase (response, offset + 1, 1);
        }
        offset++;
    }
}

static inline gchar *
pecm30_sms_received_pdu (const gchar *hex, guint tpdu_length)
{
    gsize characters;
    guint message_start;
    guint first_octet;

    if (!hex || !tpdu_length)
        return NULL;
    characters = strlen (hex);
    if (characters < 4 || characters > 352 || characters % 2)
        return NULL;
    for (gsize offset = 0; offset < characters; offset++) {
        if (!g_ascii_isxdigit (hex[offset]))
            return NULL;
    }
    message_start = 1 + 16 * g_ascii_xdigit_value (hex[0]) + g_ascii_xdigit_value (hex[1]);
    if (message_start >= characters / 2 || tpdu_length != characters / 2 - message_start)
        return NULL;
    first_octet = 16 * g_ascii_xdigit_value (hex[message_start * 2]) + g_ascii_xdigit_value (hex[message_start * 2 + 1]);
    if (first_octet & 3)
        return NULL;
    return g_ascii_strup (hex, -1);
}

static inline gchar *
pecm30_sms_command (gboolean store, const guint8 *pdu, guint length, guint message_start)
{
    GString *command;

    if (!pdu || !length || length > 176 || message_start != (guint) pdu[0] + 1 || message_start >= length)
        return NULL;
    command = g_string_new (NULL);
    if (store)
        g_string_append_printf (command, "+CMGW=%u,2,\"", length - message_start);
    else
        g_string_append_printf (command, "+CMGS=%u,\"", length - message_start);
    for (guint offset = 0; offset < length; offset++)
        g_string_append_printf (command, "%02X", pdu[offset]);
    g_string_append_c (command, '"');
    return g_string_free (command, FALSE);
}

static inline gboolean
pecm30_sms_reference (const gchar *response, gboolean store, guint *reference)
{
    const gchar *prefix = store ? "+CMGW:" : "+CMGS:";
    const gchar *cursor = response;
    guint64 value = 0;
    guint digits = 0;

    if (!cursor || !reference)
        return FALSE;
    while (g_ascii_isspace (*cursor))
        cursor++;
    if (!g_str_has_prefix (cursor, prefix))
        return FALSE;
    cursor += strlen (prefix);
    while (*cursor == ' ')
        cursor++;
    while (g_ascii_isdigit (*cursor)) {
        if (++digits > 10)
            return FALSE;
        value = value * 10 + (*cursor++ - '0');
        if (value > (store ? G_MAXUINT - 1 : 255))
            return FALSE;
    }
    if (!digits)
        return FALSE;
    while (*cursor == ' ')
        cursor++;
    if (!store && *cursor == ',') {
        guint hex_digits = 0;

        cursor++;
        while (*cursor == ' ')
            cursor++;
        if (*cursor++ != '"')
            return FALSE;
        while (g_ascii_isxdigit (*cursor)) {
            cursor++;
            if (++hex_digits > 352)
                return FALSE;
        }
        if (hex_digits % 2 || *cursor++ != '"')
            return FALSE;
    }
    while (g_ascii_isspace (*cursor))
        cursor++;
    if (*cursor)
        return FALSE;
    *reference = (guint) value;
    return TRUE;
}

#endif

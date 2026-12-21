#ifndef PECM30_RADIO_PROTOCOL_H
#define PECM30_RADIO_PROTOCOL_H

#include <glib.h>

static gboolean
pecm30_radio_fields (const gchar *response, const gchar *prefix, guint *values,
                     guint minimum, guint maximum, guint *count)
{
    g_autofree gchar *copy = g_strdup (response);
    g_auto(GStrv) fields = NULL;
    gchar *payload;

    if (!copy)
        return FALSE;
    payload = g_strstrip (copy);
    if (!g_str_has_prefix (payload, prefix))
        return FALSE;
    fields = g_strsplit (payload + strlen (prefix), ",", -1);
    *count = g_strv_length (fields);
    if (*count < minimum || *count > maximum)
        return FALSE;
    for (guint index = 0; index < *count; index++) {
        gchar *end = NULL;
        gchar *field = g_strstrip (fields[index]);
        guint64 value;

        if (!*field || strspn (field, "0123456789") != strlen (field))
            return FALSE;
        value = g_ascii_strtoull (field, &end, 10);
        if (*end || value > G_MAXUINT16)
            return FALSE;
        values[index] = value;
    }
    return TRUE;
}

static gboolean
pecm30_radio_mode (const gchar *response, guint *mode)
{
    guint values[5], count;

    if (!pecm30_radio_fields (response, "+ERAT:", values, 4, 5, &count) ||
        values[3] != 0 || (values[2] != 3 && values[2] != 22))
        return FALSE;
    *mode = values[2];
    return TRUE;
}

static gboolean
pecm30_radio_nr_option (const gchar *response)
{
    guint values[1], count;

    return pecm30_radio_fields (response, "+E5GOPT:", values, 1, 1, &count) && values[0] == 7;
}

static gboolean
pecm30_radio_rsrp (const gchar *response, gboolean prefer_nr, gint *rsrp)
{
    guint values[9], count;

    if (!pecm30_radio_fields (response, "+CESQ:", values, 6, 9, &count) ||
        (count != 6 && count != 9))
        return FALSE;
    if (prefer_nr && count == 9 && values[7] < 127) {
        *rsrp = -157 + (gint) values[7];
        return TRUE;
    }
    if (values[5] <= 97) {
        *rsrp = -141 + (gint) values[5];
        return TRUE;
    }
    return FALSE;
}

#endif

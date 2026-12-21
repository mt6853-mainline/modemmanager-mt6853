#ifndef PECM30_REGISTRATION_H
#define PECM30_REGISTRATION_H

#include <glib.h>

static gboolean
pecm30_parse_registration (const gchar *response, guint *state, guint *access,
                           gulong *tracking_area, gulong *cell)
{
    g_autoptr(GRegex) regex = NULL;
    g_autoptr(GMatchInfo) match = NULL;
    g_autofree gchar *state_text = NULL;
    g_autofree gchar *area_text = NULL;
    g_autofree gchar *cell_text = NULL;
    g_autofree gchar *access_text = NULL;

    regex = g_regex_new ("(?:^|[\\r\\n])\\+CEREG:\\s*(?:([0-5]),\\s*)?([0-9]{1,2})"
                         "(?:,\\s*\"([[:xdigit:]]{0,6})\",\\s*\"([[:xdigit:]]{0,9})\","
                         "\\s*([0-9]{1,2})(?:,[^\\r\\n]*)?)?(?:[\\r\\n]|$)",
                         G_REGEX_RAW, 0, NULL);
    if (!g_regex_match (regex, response, 0, &match))
        return FALSE;
    state_text = g_match_info_fetch (match, 2);
    area_text = g_match_info_fetch (match, 3);
    cell_text = g_match_info_fetch (match, 4);
    access_text = g_match_info_fetch (match, 5);
    *state = g_ascii_strtoull (state_text, NULL, 10);
    if (*state > 11)
        return FALSE;
    *tracking_area = g_ascii_strtoull (area_text, NULL, 16);
    *cell = g_ascii_strtoull (cell_text, NULL, 16);
    *access = *access_text ? g_ascii_strtoull (access_text, NULL, 10) : G_MAXUINT;
    return TRUE;
}

#endif

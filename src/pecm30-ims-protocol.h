#ifndef PECM30_IMS_PROTOCOL_H
#define PECM30_IMS_PROTOCOL_H

#include <gio/gio.h>

typedef struct {
    gint reporting_mode;
    gboolean registered;
    gboolean capabilities_present;
    guint32 capabilities;
} Pecm30ImsRegistration;

typedef enum {
    PECM30_IMS_REPORT_SIP,
    PECM30_IMS_REPORT_URI,
    PECM30_IMS_REPORT_RESPONSE,
    PECM30_IMS_REPORT_UI,
    PECM30_IMS_REPORT_EIREG,
    PECM30_IMS_REPORT_EIRS,
    PECM30_IMS_REPORT_EIDRS,
    PECM30_IMS_REPORT_EREGRT,
    PECM30_IMS_REPORT_COUNT,
} Pecm30ImsReportKind;

typedef struct {
    Pecm30ImsReportKind kind;
    gint integers[8];
    guint integer_count;
} Pecm30ImsRegistrationReport;

static inline gboolean
pecm30_ims_registration_report_parse (const gchar *line, Pecm30ImsRegistrationReport *report)
{
    static const gchar *prefixes[] = { "+ESIPREGINFO:", "+EIMSREGURI:", "+EIMSREGRESP:", "+EIMSUI:", "+EIREG:", "+EIRS:", "+EIDRS:", "+EREGRT:" };
    static const gchar *formats[] = { "isssiss", "isi", "isis", "i", "iiiiiiii", "i", "i", "iiii" };
    Pecm30ImsRegistrationReport parsed = { 0 };
    const gchar *cursor = NULL;
    const gchar *format = NULL;

    G_STATIC_ASSERT (G_N_ELEMENTS (prefixes) == PECM30_IMS_REPORT_COUNT);
    G_STATIC_ASSERT (G_N_ELEMENTS (formats) == PECM30_IMS_REPORT_COUNT);
    if (!line || !report || strlen (line) > 512)
        return FALSE;
    for (guint index = 0; index < G_N_ELEMENTS (prefixes); index++) {
        if (g_str_has_prefix (line, prefixes[index])) {
            parsed.kind = index;
            cursor = line + strlen (prefixes[index]);
            format = formats[index];
            break;
        }
    }
    if (!cursor)
        return FALSE;
    for (guint index = 0; format[index]; index++) {
        while (*cursor == ' ' || *cursor == '\t')
            cursor++;
        if (format[index] == 'i') {
            gchar *end;
            gint64 number;

            if (!g_ascii_isdigit (*cursor) && !(*cursor == '-' && g_ascii_isdigit (cursor[1])))
                return FALSE;
            number = g_ascii_strtoll (cursor, &end, 10);
            if (end - cursor > 11 || number < G_MININT || number > G_MAXINT ||
                parsed.integer_count >= G_N_ELEMENTS (parsed.integers))
                return FALSE;
            parsed.integers[parsed.integer_count++] = (gint) number;
            cursor = end;
        } else {
            gboolean quoted = *cursor == '"';
            const gchar *start;

            if (quoted)
                cursor++;
            start = cursor;
            while (*cursor && (quoted ? *cursor != '"' : *cursor != ',')) {
                if ((guchar) *cursor < 0x20 || (guchar) *cursor > 0x7e || *cursor == '"')
                    return FALSE;
                cursor++;
            }
            if (quoted) {
                if (*cursor != '"')
                    return FALSE;
                cursor++;
            } else if (cursor == start)
                return FALSE;
        }
        while (*cursor == ' ' || *cursor == '\t')
            cursor++;
        if (parsed.kind == PECM30_IMS_REPORT_EIREG && index == 6 && !*cursor)
            break;
        if (format[index + 1]) {
            if (*cursor != ',')
                return FALSE;
            cursor++;
        } else if (*cursor)
            return FALSE;
    }
    *report = parsed;
    return TRUE;
}

typedef enum {
    PECM30_IMS_PDN_INIT,
    PECM30_IMS_PDN_NOTIFY,
    PECM30_IMS_PDN_REJECT,
} Pecm30ImsPdnKind;

typedef struct {
    Pecm30ImsPdnKind kind;
    guint aid;
    gboolean active;
    gchar type[33];
    gint interface_id;
    guint reject_cause;
} Pecm30ImsPdn;

typedef struct {
    guint transaction;
    gboolean emergency;
    guint method;
    gchar interface_id[81];
} Pecm30ImsPcscfRequest;

typedef struct {
    guint version;
    gboolean volte;
    gboolean vonr;
    gboolean vilte;
    gboolean vinr;
    gboolean vowifi;
    gboolean viwifi;
    gboolean sms;
    gboolean enabled;
} Pecm30ImsConfig;

typedef struct {
    guint reporting_mode;
    gboolean supported;
    gboolean non_3gpp_present;
    gboolean non_3gpp_supported;
} Pecm30ImsVops;

static inline gboolean
pecm30_ims_report_configuration_parse (const gchar *response, gboolean *enabled)
{
    g_autofree gchar *line = response ? g_strdup (response) : NULL;
    g_autoptr(GRegex) regex = NULL;
    g_autoptr(GMatchInfo) match = NULL;
    g_autofree gchar *quoted = NULL;
    g_autofree gchar *plain = NULL;

    if (!line || strlen (line) > 128 || !enabled)
        return FALSE;
    regex = g_regex_new (
        "\\A\\+ECFGGET:[ \\t]*\"report_eimsreginfo_urc\"[ \\t]*,[ \\t]*(?:\"([01])\"|([01]))[ \\t]*\\z",
        G_REGEX_RAW, 0, NULL);
    if (!g_regex_match (regex, g_strstrip (line), 0, &match))
        return FALSE;
    quoted = g_match_info_fetch (match, 1);
    plain = g_match_info_fetch (match, 2);
    *enabled = (quoted[0] ? quoted[0] : plain[0]) == '1';
    return TRUE;
}

static inline gboolean
pecm30_ims_provision_value_parse (const gchar *response, const gchar *key, gboolean *enabled)
{
    g_autoptr(GRegex) regex = NULL;
    g_autoptr(GMatchInfo) match = NULL;
    g_autofree gchar *quoted = NULL;
    g_autofree gchar *plain = NULL;
    g_autofree gchar *pattern = NULL;

    if (!response || !key || !enabled || strlen (response) > 160 ||
        (g_strcmp0 (key, "sms_over_ip") && g_strcmp0 (key, "ipol_ims_no_voice_sup_sms_enable")))
        return FALSE;
    pattern = g_strdup_printf (
        "\\A\\+EPVSGET:[ \\t]*(?:\"%s\"|%s)[ \\t]*,[ \\t]*(?:\"([01])\"|([01]))[ \\t]*\\z", key, key);
    regex = g_regex_new (pattern, G_REGEX_RAW, 0, NULL);
    if (!g_regex_match (regex, response, 0, &match))
        return FALSE;
    quoted = g_match_info_fetch (match, 1);
    plain = g_match_info_fetch (match, 2);
    *enabled = (quoted[0] ? quoted[0] : plain[0]) == '1';
    return TRUE;
}

static inline gboolean
pecm30_ims_sms_provision_parse (const gchar *response, gboolean *enabled)
{
    return pecm30_ims_provision_value_parse (response, "sms_over_ip", enabled);
}

static inline gboolean
pecm30_ims_features_parse (const gchar *response, guint *version, gboolean private_profile)
{
    g_auto(GStrv) lines = response ? g_strsplit (response, "\n", -1) : NULL;
    g_autoptr(GHashTable) seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    g_autoptr(GRegex) regex = g_regex_new (
        "\\A\\+EMDVER:[ \\t]*(?:\"([^\"\\r\\n]{1,128})\"|([^,\"\\r\\n]{1,128}?))[ \\t]*,[ \\t]*"
        "(?:\"([0-9]{1,10})\"|([0-9]{1,10}))[ \\t]*\\z", G_REGEX_RAW, 0, NULL);
    gboolean found = FALSE;
    gboolean multi_homing = FALSE;
    gboolean md_rsra = FALSE;
    guint parsed = 0;

    if (!lines)
        return FALSE;
    for (guint index = 0; lines[index]; index++) {
        g_autoptr(GMatchInfo) match = NULL;
        g_autofree gchar *quoted_name = NULL;
        g_autofree gchar *plain_name = NULL;
        g_autofree gchar *quoted_version = NULL;
        g_autofree gchar *plain_version = NULL;
        const gchar *name;
        guint64 number;
        gchar *line = g_strstrip (lines[index]);

        if (!line[0])
            continue;
        if (g_hash_table_size (seen) >= 256 || !g_regex_match (regex, line, 0, &match))
            return FALSE;
        quoted_name = g_match_info_fetch (match, 1);
        plain_name = g_match_info_fetch (match, 2);
        quoted_version = g_match_info_fetch (match, 3);
        plain_version = g_match_info_fetch (match, 4);
        name = g_strstrip (quoted_name[0] ? quoted_name : plain_name);
        number = g_ascii_strtoull (quoted_version[0] ? quoted_version : plain_version, NULL, 10);
        if (!name[0] || number > G_MAXINT || g_hash_table_contains (seen, name))
            return FALSE;
        g_hash_table_add (seen, g_strdup (name));
        if (g_str_equal (name, "IMS over 3gpp")) {
            found = TRUE;
            parsed = (guint) number;
        } else if (g_str_equal (name, "MD_MultiHoming"))
            multi_homing = number == 1;
        else if (g_str_equal (name, "MD_RSRA"))
            md_rsra = number == 1;
    }
    if (!found || (private_profile && (!multi_homing || !md_rsra || parsed != 3)))
        return FALSE;
    *version = parsed;
    return TRUE;
}

static inline gboolean
pecm30_ims_feature_version_parse (const gchar *response, guint *version)
{
    return pecm30_ims_features_parse (response, version, FALSE);
}

static inline gboolean
pecm30_ims_multi_count_parse (const gchar *response, guint *count)
{
    g_autofree gchar *line = response ? g_strdup (response) : NULL;
    g_autoptr(GRegex) regex = g_regex_new ("\\A\\+EMULTIIMS:[ \\t]*([0-9]{1,10})[ \\t]*\\z", G_REGEX_RAW, 0, NULL);
    g_autoptr(GMatchInfo) match = NULL;
    g_autofree gchar *text = NULL;
    guint64 number;

    if (!line || !g_regex_match (regex, g_strstrip (line), 0, &match))
        return FALSE;
    text = g_match_info_fetch (match, 1);
    number = g_ascii_strtoull (text, NULL, 10);
    if (!number || number > G_MAXINT)
        return FALSE;
    *count = (guint) number;
    return TRUE;
}

static inline gboolean
pecm30_ims_vops_indication_parse (const gchar *line, gboolean *supported)
{
    const gchar *cursor;
    gboolean value;

    if (!line || !supported || !g_str_has_prefix (line, "+CIREPI:") || strlen (line) > 512)
        return FALSE;
    cursor = line + strlen ("+CIREPI:");
    cursor += strspn (cursor, " \t");
    if (*cursor != '0' && *cursor != '1')
        return FALSE;
    value = *cursor++ == '1';
    cursor += strspn (cursor, " \t");
    if (*cursor == ',') {
        cursor++;
        cursor += strspn (cursor, " \t");
        if (*cursor != '0' && *cursor != '1')
            return FALSE;
        cursor++;
        cursor += strspn (cursor, " \t");
    }
    if (*cursor)
        return FALSE;
    *supported = value;
    return TRUE;
}

static inline gboolean
pecm30_ims_vops_parse (const gchar *response, Pecm30ImsVops *vops)
{
    g_autofree gchar *line = response ? g_strdup (response) : NULL;
    g_autoptr(GRegex) regex = g_regex_new (
        "\\A\\+CIREP:[ \\t]*([01])[ \\t]*,[ \\t]*([01])(?:[ \\t]*,[ \\t]*([01]))?[ \\t]*\\z",
        G_REGEX_RAW, 0, NULL);
    g_autoptr(GMatchInfo) match = NULL;
    g_autofree gchar *reporting = NULL;
    g_autofree gchar *supported = NULL;
    g_autofree gchar *non_3gpp = NULL;
    Pecm30ImsVops parsed = { 0 };

    if (!line || !g_regex_match (regex, g_strstrip (line), 0, &match))
        return FALSE;
    reporting = g_match_info_fetch (match, 1);
    supported = g_match_info_fetch (match, 2);
    non_3gpp = g_match_info_fetch (match, 3);
    parsed.reporting_mode = reporting[0] - '0';
    parsed.supported = supported[0] == '1';
    parsed.non_3gpp_present = !!non_3gpp[0];
    parsed.non_3gpp_supported = non_3gpp[0] == '1';
    *vops = parsed;
    return TRUE;
}

static inline gboolean
pecm30_ims_registration_parse (const gchar *response, gboolean query, Pecm30ImsRegistration *registration)
{
    const gchar *fields = "([01])(?:[ \\t]*,[ \\t]*(?:\"([0-9A-Fa-f]{1,8})\"|([0-9A-Fa-f]{1,8})))?[ \\t]*\\z";
    g_autofree gchar *pattern = g_strconcat (query ? "\\A\\+CIREG:[ \\t]*([0-2])[ \\t]*,[ \\t]*" :
                                                     "\\A\\+CIREGU:[ \\t]*", fields, NULL);
    g_autofree gchar *line = response ? g_strdup (response) : NULL;
    g_autoptr(GRegex) regex = g_regex_new (pattern, G_REGEX_RAW, 0, NULL);
    g_autoptr(GMatchInfo) match = NULL;
    g_autofree gchar *registered = NULL;
    g_autofree gchar *quoted = NULL;
    g_autofree gchar *unquoted = NULL;
    Pecm30ImsRegistration parsed = { .reporting_mode = -1 };
    guint offset = query ? 1 : 0;

    if (!line || !g_regex_match (regex, g_strstrip (line), 0, &match))
        return FALSE;
    if (query) {
        g_autofree gchar *mode = g_match_info_fetch (match, 1);

        parsed.reporting_mode = mode[0] - '0';
    }
    registered = g_match_info_fetch (match, offset + 1);
    quoted = g_match_info_fetch (match, offset + 2);
    unquoted = g_match_info_fetch (match, offset + 3);
    parsed.registered = registered[0] == '1';
    parsed.capabilities_present = quoted[0] || unquoted[0];
    if (parsed.capabilities_present)
        parsed.capabilities = (guint32) g_ascii_strtoull (quoted[0] ? quoted : unquoted, NULL, 16);
    *registration = parsed;
    return TRUE;
}

static inline gboolean
pecm30_ims_pdn_address_lists (const gchar *cursor)
{
    const guint widths[] = { 4, 16 };

    for (guint family = 0; family < G_N_ELEMENTS (widths); family++) {
        guint count;

        if (family && *cursor++ != ',')
            return FALSE;
        if (*cursor < '0' || *cursor > '6')
            return FALSE;
        count = *cursor++ - '0';
        for (guint index = 0; index < count; index++) {
            for (guint byte = 0; byte < widths[family]; byte++) {
                guint value = 0;

                if (*cursor++ != (byte ? '.' : ',') || !g_ascii_isdigit (*cursor) ||
                    (*cursor == '0' && g_ascii_isdigit (cursor[1])))
                    return FALSE;
                do {
                    value = value * 10 + (*cursor++ - '0');
                    if (value > 255)
                        return FALSE;
                } while (g_ascii_isdigit (*cursor));
            }
        }
    }
    return !*cursor;
}

static inline gboolean
pecm30_ims_pdn_parse_full (const gchar *response, Pecm30ImsPdn *pdn, gchar **address_digest)
{
    g_autofree gchar *line = NULL;
    g_autoptr(GRegex) regex = NULL;
    g_autoptr(GMatchInfo) match = NULL;
    g_autofree gchar *aid = NULL;
    g_autofree gchar *action = NULL;
    g_autofree gchar *type = NULL;
    g_autofree gchar *interface_id = NULL;
    g_autofree gchar *addresses = NULL;
    Pecm30ImsPdn parsed = { .interface_id = -1 };
    guint64 number;

    if (!response || !pdn || strlen (response) > 512)
        return FALSE;
    line = g_strdup (response);
    g_strstrip (line);
    if (g_regex_match_simple ("\\A\\+EIMSPDN:[ \\t]*\"init\"[ \\t]*\\z", line, G_REGEX_RAW, 0)) {
        parsed.kind = PECM30_IMS_PDN_INIT;
        *pdn = parsed;
        return TRUE;
    }
    regex = g_regex_new (
        "\\A\\+EIMSPDN:[ \\t]*\"notify\"[ \\t]*,[ \\t]*([0-9]{1,10})[ \\t]*,[ \\t]*"
        "([01])[ \\t]*,[ \\t]*\"([A-Za-z][A-Za-z0-9_-]{0,31})\""
        "(?:[ \\t]*,[ \\t]*([0-9]{1,10})(?:,([0-9.,]{1,255}))?)?[ \\t]*\\z", G_REGEX_RAW, 0, NULL);
    if (g_regex_match (regex, line, 0, &match)) {
        parsed.kind = PECM30_IMS_PDN_NOTIFY;
        aid = g_match_info_fetch (match, 1);
        action = g_match_info_fetch (match, 2);
        type = g_match_info_fetch (match, 3);
        interface_id = g_match_info_fetch (match, 4);
        addresses = g_match_info_fetch (match, 5);
        number = g_ascii_strtoull (aid, NULL, 10);
        if (number > G_MAXINT)
            return FALSE;
        parsed.aid = (guint) number;
        parsed.active = action[0] == '1';
        if (parsed.active != !!interface_id[0])
            return FALSE;
        if (parsed.active) {
            number = g_ascii_strtoull (interface_id, NULL, 10);
            if (number > G_MAXINT)
                return FALSE;
            parsed.interface_id = (gint) number;
            if (*addresses && (strlen (line) > 255 ||
                (!g_str_equal (type, "ims") && !g_str_equal (type, "emergency")) ||
                !pecm30_ims_pdn_address_lists (addresses)))
                return FALSE;
        }
    } else {
        g_clear_pointer (&match, g_match_info_free);
        g_clear_pointer (&regex, g_regex_unref);
        regex = g_regex_new (
            "\\A\\+EIMSPDN:[ \\t]*\"reject\"[ \\t]*,[ \\t]*([0-9]{1,10})[ \\t]*,[ \\t]*"
            "\"([A-Za-z][A-Za-z0-9_-]{0,31})\"[ \\t]*\\z", G_REGEX_RAW, 0, NULL);
        if (!g_regex_match (regex, line, 0, &match))
            return FALSE;
        aid = g_match_info_fetch (match, 1);
        type = g_match_info_fetch (match, 2);
        number = g_ascii_strtoull (aid, NULL, 10);
        if (number > G_MAXINT)
            return FALSE;
        parsed.kind = PECM30_IMS_PDN_REJECT;
        parsed.reject_cause = (guint) number;
    }
    g_strlcpy (parsed.type, type, sizeof (parsed.type));
    if (address_digest && addresses && *addresses)
        *address_digest = g_compute_checksum_for_string (G_CHECKSUM_SHA256, addresses, -1);
    *pdn = parsed;
    return TRUE;
}

static inline gboolean
pecm30_ims_pdn_parse (const gchar *response, Pecm30ImsPdn *pdn)
{
    return pecm30_ims_pdn_parse_full (response, pdn, NULL);
}

static inline gchar *
pecm30_ims_pdn_confirm_command (const Pecm30ImsPdn *pdn)
{
    if (pdn->kind != PECM30_IMS_PDN_NOTIFY || pdn->aid > G_MAXINT)
        return NULL;
    return g_strdup_printf ("+EIMSPDN=\"confirm\",%u,0", pdn->aid);
}

static inline gboolean
pecm30_ims_pcscf_parse (const gchar *response, Pecm30ImsPcscfRequest *request)
{
    g_autofree gchar *line = response ? g_strdup (response) : NULL;
    g_autoptr(GRegex) regex = g_regex_new (
        "\\A\\+EIMSPDIS:[ \\t]*([0-9]{1,10})[ \\t]*,[ \\t]*([01])[ \\t]*,[ \\t]*"
        "([0-9]{1,10})[ \\t]*,[ \\t]*(?:\"([A-Za-z0-9_.:-]{0,80})\"|([A-Za-z0-9_.:-]{1,80}))[ \\t]*\\z",
        G_REGEX_RAW, 0, NULL);
    g_autoptr(GMatchInfo) match = NULL;
    g_autofree gchar *transaction = NULL;
    g_autofree gchar *emergency = NULL;
    g_autofree gchar *method = NULL;
    g_autofree gchar *quoted = NULL;
    g_autofree gchar *unquoted = NULL;
    Pecm30ImsPcscfRequest parsed = { 0 };
    guint64 number;

    if (!line || !g_regex_match (regex, g_strstrip (line), 0, &match))
        return FALSE;
    transaction = g_match_info_fetch (match, 1);
    emergency = g_match_info_fetch (match, 2);
    method = g_match_info_fetch (match, 3);
    quoted = g_match_info_fetch (match, 4);
    unquoted = g_match_info_fetch (match, 5);
    number = g_ascii_strtoull (transaction, NULL, 10);
    if (number > G_MAXINT)
        return FALSE;
    parsed.transaction = (guint) number;
    number = g_ascii_strtoull (method, NULL, 10);
    if (number > G_MAXINT)
        return FALSE;
    parsed.method = (guint) number;
    parsed.emergency = emergency[0] == '1';
    g_strlcpy (parsed.interface_id, quoted[0] ? quoted : unquoted, sizeof (parsed.interface_id));
    *request = parsed;
    return TRUE;
}

static inline gchar *
pecm30_ims_pcscf_default_command (const Pecm30ImsPcscfRequest *request)
{
    if (request->transaction > G_MAXINT || request->method > G_MAXINT)
        return NULL;
    return g_strdup_printf ("+EIMSPDIS=%u,%u,0", request->transaction, request->method);
}

static inline gchar *
pecm30_ims_config_command (const Pecm30ImsConfig *config, GError **error)
{
    if ((config->vonr || config->vinr) && config->version < 2) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "VoNR configuration requires original IMS feature version 2 or newer");
        return NULL;
    }
    if ((config->vonr && !config->volte) || (config->vinr && (!config->vonr || !config->vilte))) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "VoNR/ViNR prerequisites are missing");
        return NULL;
    }
    return g_strdup_printf ("+EIMSCFG=%u,%u,%u,%u,%u,%u",
        (guint) (!!config->volte) | ((guint) (!!config->vonr) << 1),
        (guint) (!!config->vilte) | ((guint) (!!config->vinr) << 1),
        !!config->vowifi, !!config->viwifi, !!config->sms, !!config->enabled);
}

#endif

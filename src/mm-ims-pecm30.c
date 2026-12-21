#include <config.h>
#include "mm-ims-pecm30.h"
#include "mm-speech-pecm30.h"
#include "mm-sms-receive-pecm30.h"
#include "mm-apn-pecm30.h"
#include "mm-ims-bearer-pecm30.h"
#include "mm-ims-control-pecm30.h"
#include "mm-ims-dbus-pecm30.h"
#include "mm-ims-transport-pecm30.h"
#include "pecm30-ims-control-lease.h"
#include "pecm30-ims-notify-lease.h"
#include "mm-base-modem-at.h"
#include "mm-log-object.h"

typedef enum {
    IMS_ENGINE_UNKNOWN,
    IMS_ENGINE_DISABLING,
    IMS_ENGINE_DISABLED,
    IMS_ENGINE_ENABLING,
    IMS_ENGINE_ENABLED,
} ImsEngine;

typedef struct {
    gboolean attempted;
    gboolean command_pending;
    gboolean accepted;
    gboolean result_seen;
    gboolean conflict;
    gboolean known;
    gboolean enabled;
    const gchar *key;
    GTask *task;
    guint deadline;
} ImsProvisioning;

typedef struct {
    guint64 revision;
    const gchar *source_port;
    Pecm30ImsRegistrationReport report;
} ImsRegistrationReport;

typedef enum {
    IMS_APN_PAIR,
    IMS_APN_OTHER,
    IMS_APN_ACTIVATE,
    IMS_APN_DEACTIVATE,
    IMS_APN_EPDN,
    IMS_APN_ERROR,
    IMS_PDN_RESET,
    IMS_PDN_UP,
    IMS_PDN_DOWN,
    IMS_PDN_REJECTION,
    IMS_PDN_EMERGENCY_REJECTION,
    IMS_RETRY_NAMED,
    IMS_RETRY_EMPTY,
    IMS_NETAGENT_UP,
    IMS_NETAGENT_DOWN,
    IMS_SELECTION_COUNT,
} ImsSelectionKind;

typedef struct {
    guint64 revision;
    const gchar *source_port;
    guint cause;
} ImsSelectionReport;

typedef struct {
    guint64 generation;
    guint64 revision;
    gboolean registration_known;
    gboolean private_gap;
    gboolean query_pending;
    gboolean prerequisite_pending;
    gboolean prerequisites_known;
    gboolean submit_fenced;
    gpointer command_owner;
    guint feature_version;
    guint multi_ims_count;
    Pecm30ImsVops vops;
    guint64 vops_revision;
    guint64 vops_query_revision;
    gboolean vops_indication;
    Pecm30ImsRegistration registration;
    ImsEngine engine;
    GHashTable *bearers;
    gboolean reject_known;
    guint reject_cause;
    gchar reject_type[33];
    ImsProvisioning provisioning;
    ImsProvisioning sms_policy;
    gboolean transport_pending;
    gboolean transport_known;
    guint transport_version;
    gboolean configuration_attempted;
    gboolean configuration_pending;
    gboolean configuration_known;
    gboolean configuration_report_enabled;
    guint64 report_revision;
    ImsRegistrationReport reports[PECM30_IMS_REPORT_COUNT];
    guint64 selection_revision;
    guint64 selection_start;
    guint64 selection_baseline;
    ImsSelectionReport selection[IMS_SELECTION_COUNT];
    guint netagent_requests;
    guint netagent_downs;
    guint netagent_open;
    gboolean netagent_conflict;
    GObject *data_owner;
    MMPortSerialAt *data_ports[3];
    MMPortSerialAtUnsolicitedMsgFn data_callback;
} Pecm30Ims;

typedef struct {
    guint64 generation;
    guint64 revision;
    gboolean sms_policy;
    gchar *binding;
} ImsQuery;

typedef struct {
    guint64 generation;
    guint64 revision;
    guint step;
    guint feature_version;
    guint multi_ims_count;
    Pecm30ImsVops vops;
    guint64 vops_revision;
} ImsPrerequisiteQuery;

typedef struct {
    guint64 generation;
    gchar *binding;
    guint step;
    guint version;
    guint64 revision;
} ImsTransportQuery;

static const gchar *ims_ports[] = { "gsmtty1", "gsmtty2", "gsmtty5", "gsmtty45", "gsmtty44", "gsmtty58" };
#define APN_SEPARATOR "[ \\t]{0,4},[ \\t]{0,4}"
#define APN_TEXT "\"[ !#-~]{0,100}\""
#define APN_STRING APN_SEPARATOR APN_TEXT
#define APN_NUMBER APN_SEPARATOR "-?[0-9]{1,10}"
static const gchar *ims_pattern =
    "(?:CIREGU|CIREPI|EIMS|EIMCFLAG|EIMSPDN|EIMSPDIS|EPVSGET|ESIPREGINFO|EIMSREGURI|EIMSREGRESP|EIMSUI|EIREG|EIRS|EIDRS|EREGRT):[^\\r\\n]{1,512}|EIMSDEREG(?::[^\\r\\n]{0,512})?"
    "|EDRETRY:[ \\t]{0,4}\"(?:ims)?\"[ \\t]{0,4}|EIF:[^\\r\\n]*"
    "|EAPNINFO:[ \\t]{0,4}(?:EAPNSET" APN_SEPARATOR "(?<first>" APN_TEXT ")" APN_SEPARATOR "(?<second>" APN_TEXT ")"
    APN_NUMBER APN_NUMBER APN_NUMBER APN_STRING APN_STRING APN_NUMBER
    "|EAPNACT(?:=(?<off>0)" APN_STRING APN_NUMBER APN_NUMBER APN_STRING APN_NUMBER APN_NUMBER APN_STRING
    APN_NUMBER APN_NUMBER APN_NUMBER APN_NUMBER APN_NUMBER
    "|=(?<on>1)" APN_STRING APN_STRING APN_NUMBER APN_STRING APN_NUMBER APN_NUMBER APN_STRING
    APN_NUMBER APN_NUMBER APN_NUMBER APN_NUMBER APN_NUMBER APN_NUMBER APN_NUMBER ")"
    "|(?<epdn>EPDN)" APN_STRING APN_NUMBER APN_NUMBER APN_STRING APN_NUMBER APN_NUMBER APN_NUMBER APN_NUMBER APN_NUMBER
    "|ERROR)[ \\t]{0,4}))\\r\\n";
#undef APN_NUMBER
#undef APN_STRING
#undef APN_TEXT
#undef APN_SEPARATOR

static GRegex *
ims_regex (gboolean dedicated_notification)
{
    g_autofree gchar *pattern = g_strconcat ("\\r\\n(\\+(?:", dedicated_notification ? "CGEV: NW DETACH|" : "", ims_pattern, NULL);

    return g_regex_new (pattern, G_REGEX_RAW | G_REGEX_OPTIMIZE, 0, NULL);
}

static guint64 ims_generation;

static gboolean
ims_provisioning_identity (Pecm30Ims *ims, ImsQuery *query, GError **error)
{
    g_autofree gchar *binding = NULL;

    if (ims->generation != query->generation) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "IMS provisioning observation owner changed");
        return FALSE;
    }
    if (!query->sms_policy)
        return TRUE;
    binding = pecm30_ims_control_binding_load (error);
    if (!binding || g_strcmp0 (binding, query->binding)) {
        if (error && !*error)
            g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "IMS SMS policy physical provider changed");
        return FALSE;
    }
    return pecm30_ims_transport_ready (error);
}

static void
ims_provisioning_complete (Pecm30Ims *ims, ImsProvisioning *provisioning, GError *error)
{
    GTask *task = g_steal_pointer (&provisioning->task);
    ImsQuery *query = g_task_get_task_data (task);

    if (provisioning->deadline)
        g_source_remove (provisioning->deadline);
    provisioning->deadline = 0;
    if (!error && !ims_provisioning_identity (ims, query, &error) && !error)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS provisioning identity could not be verified");
    if (!error && ims->revision != query->revision)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_BUSY, "IMS observation changed during provisioning query");
    provisioning->known = !error;
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
ims_data_clear (Pecm30Ims *ims)
{
    g_clear_weak_pointer (&ims->data_owner);
    ims->data_callback = NULL;
    for (guint index = 0; index < G_N_ELEMENTS (ims->data_ports); index++)
        g_clear_object (&ims->data_ports[index]);
}

static void
ims_free (Pecm30Ims *ims)
{
    ims_data_clear (ims);
    if (ims->provisioning.task)
        ims_provisioning_complete (ims, &ims->provisioning, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
            "IMS provisioning observation owner was disposed"));
    if (ims->sms_policy.task)
        ims_provisioning_complete (ims, &ims->sms_policy, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
            "IMS SMS policy observation owner was disposed"));
    g_hash_table_unref (ims->bearers);
    g_free (ims);
}

static Pecm30Ims *
ims_get (MMBaseModem *modem)
{
    return g_object_get_data (G_OBJECT (modem), "pecm30-ims");
}

static void
ims_forget_registration (Pecm30Ims *ims)
{
    ims->registration_known = FALSE;
    ims->registration.registered = FALSE;
    ims->registration.capabilities_present = FALSE;
    ims->registration.capabilities = 0;
}

void
pecm30_ims_private_boundary (MMBaseModem *modem, gpointer owner, gboolean gap)
{
    Pecm30Ims *ims = ims_get (modem);

    if (!ims || !owner || ims->command_owner != owner)
        return;
    ims->private_gap = gap;
    ims_forget_registration (ims);
    ims->revision++;
}

static void
ims_observe_registration (Pecm30Ims *ims, const Pecm30ImsRegistration *registration)
{
    gint reporting_mode = ims->registration.reporting_mode;

    if (ims->private_gap && registration->registered)
        return;
    ims->registration = *registration;
    if (registration->reporting_mode < 0)
        ims->registration.reporting_mode = reporting_mode;
    if (!registration->registered) {
        ims->registration.capabilities_present = FALSE;
        ims->registration.capabilities = 0;
    }
    ims->registration_known = TRUE;
    ims->revision++;
}

static void
ims_apply_vops_indication (Pecm30Ims *ims)
{
    ims->vops.supported = ims->vops_indication;
    ims->vops.non_3gpp_present = FALSE;
    ims->vops.non_3gpp_supported = FALSE;
}

static void
ims_selection_record (Pecm30Ims *ims, ImsSelectionKind kind, const gchar *port, guint cause)
{
    ims->selection[kind] = (ImsSelectionReport) { ++ims->selection_revision, port, cause };
}

static ImsSelectionKind
ims_apn_indication (GMatchInfo *match)
{
    gint start;

    if (g_match_info_fetch_named_pos (match, "first", &start, NULL) && start >= 0) {
        g_autofree gchar *first = g_match_info_fetch_named (match, "first");
        g_autofree gchar *second = g_match_info_fetch_named (match, "second");

        return g_str_equal (first, "\"ims\"") && g_str_equal (second, "\"ims\"") ? IMS_APN_PAIR : IMS_APN_OTHER;
    }
    if (g_match_info_fetch_named_pos (match, "off", &start, NULL) && start >= 0)
        return IMS_APN_DEACTIVATE;
    if (g_match_info_fetch_named_pos (match, "on", &start, NULL) && start >= 0)
        return IMS_APN_ACTIVATE;
    if (g_match_info_fetch_named_pos (match, "epdn", &start, NULL) && start >= 0)
        return IMS_APN_EPDN;
    return IMS_APN_ERROR;
}

void
pecm30_ims_selection_begin (MMBaseModem *modem)
{
    Pecm30Ims *ims = ims_get (modem);

    if (ims) {
        ims->selection_start++;
        ims->selection_baseline = ims->selection_revision;
        ims->netagent_requests = 0;
        ims->netagent_downs = 0;
        ims->netagent_conflict = ims->netagent_open != 0;
    }
}

gboolean
pecm30_ims_data_idle (MMBaseModem *modem)
{
    Pecm30Ims *ims = ims_get (modem);

    return ims && !ims->data_owner;
}

gboolean
pecm30_ims_data_available (MMBaseModem *modem)
{
    return pecm30_ims_data_idle (modem) && !pecm30_ims_control_needs_stop (modem) &&
           !g_file_test ("/run/pecm30-ims-private", G_FILE_TEST_EXISTS);
}

gboolean
pecm30_ims_data_attach (MMBaseModem *modem, GObject *owner, MMPortSerialAt **ports,
                        MMPortSerialAtUnsolicitedMsgFn callback)
{
    static const gchar *names[] = { "gsmtty1", "gsmtty45", "gsmtty44" };
    Pecm30Ims *ims = ims_get (modem);

    if (!ims || !owner || !ports || !callback || !pecm30_ims_data_available (modem))
        return FALSE;
    for (guint index = 0; index < G_N_ELEMENTS (names); index++) {
        if (!ports[index] || (MMPort *) ports[index] != mm_base_modem_peek_port (modem, names[index]))
            return FALSE;
    }
    ims_data_clear (ims);
    g_set_weak_pointer (&ims->data_owner, owner);
    ims->data_callback = callback;
    for (guint index = 0; index < G_N_ELEMENTS (names); index++)
        ims->data_ports[index] = g_object_ref (ports[index]);
    return TRUE;
}

void
pecm30_ims_data_detach (MMBaseModem *modem, GObject *owner)
{
    Pecm30Ims *ims = ims_get (modem);

    if (ims && ims->data_owner == owner)
        ims_data_clear (ims);
}

static void
ims_interface_event (Pecm30Ims *ims, MMPortSerialAt *port, const gchar *name,
                     GMatchInfo *match, const gchar *line)
{
    g_autoptr(GMatchInfo) fields = NULL;
    g_autoptr(GRegex) pattern = NULL;
    g_autofree gchar *identifier = NULL;
    g_autofree gchar *operation = NULL;
    guint transport;

    if (ims->data_owner) {
        for (guint index = 0; index < G_N_ELEMENTS (ims->data_ports); index++) {
            if (ims->data_ports[index] == port) {
                ims->data_callback (port, match, ims->data_owner);
                return;
            }
        }
        return;
    }
    if (!g_str_equal (name, "gsmtty44") || !ims->selection_start ||
        ims->selection[IMS_RETRY_NAMED].revision <= ims->selection_baseline ||
        (ims->selection[IMS_RETRY_NAMED].revision < ims->selection[IMS_RETRY_EMPTY].revision && !ims->netagent_open))
        return;
    pattern = g_regex_new (
        "\\A\\+EIF: *([0-9]{1,5}) *, *(?:(ifup) *, *2 *, *[Ff][Ee]:80:(?:00:){13}01 *, *0|ifdown *, *0) *\\z",
        G_REGEX_RAW, 0, NULL);
    if (strlen (line) > 160 || !g_regex_match (pattern, line, 0, &fields))
        return;
    identifier = g_match_info_fetch (fields, 1);
    operation = g_match_info_fetch (fields, 2);
    transport = (guint) g_ascii_strtoull (identifier, NULL, 10);
    if (!transport || transport % 100)
        return; /* another EIF interface (index != 0): not the private IMS one */
    if (operation && *operation) {
        ims_selection_record (ims, IMS_NETAGENT_UP, name, transport);
        ims->netagent_requests++;
        if (ims->netagent_open && ims->netagent_open != transport)
            ims->netagent_conflict = TRUE;
        else
            ims->netagent_open = transport;
    } else {
        ims_selection_record (ims, IMS_NETAGENT_DOWN, name, transport);
        ims->netagent_downs++;
        if (ims->netagent_open != transport)
            ims->netagent_conflict = TRUE;
        else
            ims->netagent_open = 0;
    }
}

static void
ims_received (MMPortSerialAt *port, GMatchInfo *match, MMBaseModem *modem)
{
    Pecm30Ims *ims = ims_get (modem);
    g_autofree gchar *line = g_match_info_fetch (match, 1);
    Pecm30ImsRegistration registration;
    Pecm30ImsRegistrationReport report;
    Pecm30ImsPdn pdn;
    gboolean provision_value;
    const gchar *source_port = NULL;

    if (!ims)
        return;
    for (guint index = 0; index < G_N_ELEMENTS (ims_ports); index++) {
        if (mm_base_modem_peek_port (modem, ims_ports[index]) == (MMPort *) port) {
            source_port = ims_ports[index];
            break;
        }
    }
    if (!source_port)
        return;
    if (g_str_equal (line, "+CGEV: NW DETACH")) {
        if (!ims->data_owner && g_str_equal (source_port, "gsmtty2"))
            pecm30_ims_control_receive (modem, line);
        return;
    }
    if (g_str_has_prefix (line, "+EIF:")) {
        if (!ims->data_owner && g_str_equal (source_port, "gsmtty44"))
            pecm30_ims_control_interface (modem, port, line);
        ims_interface_event (ims, port, source_port, match, line);
        return;
    }
    if (g_str_has_prefix (line, "+EDRETRY:")) {
        if (g_str_equal (source_port, "gsmtty2")) {
            ims_selection_record (ims, strstr (line, "\"ims\"") ? IMS_RETRY_NAMED : IMS_RETRY_EMPTY, source_port, 0);
            if (!ims->data_owner)
                pecm30_ims_control_interface (modem, port, line);
        }
        return;
    }
    if (g_str_has_prefix (line, "+EAPNINFO:")) {
        ims_selection_record (ims, ims_apn_indication (match), source_port, 0);
        return;
    }
    if (g_str_has_prefix (line, "+CIREPI:")) {
        if (pecm30_ims_vops_indication_parse (line, &ims->vops_indication)) {
            ims->vops_revision++;
            if (ims->prerequisites_known)
                ims_apply_vops_indication (ims);
            pecm30_ims_control_receive (modem, line);
        }
        return;
    }
    if (pecm30_ims_registration_report_parse (line, &report)) {
        ImsRegistrationReport *observation = &ims->reports[report.kind];

        observation->report = report;
        observation->revision = ++ims->report_revision;
        observation->source_port = source_port;
        return;
    }
    if (g_str_has_prefix (line, "+EPVSGET:")) {
        ImsProvisioning *observations[] = { &ims->provisioning, &ims->sms_policy };

        for (guint index = 0; index < G_N_ELEMENTS (observations); index++) {
            ImsProvisioning *provisioning = observations[index];

            if (!provisioning->task || !pecm30_ims_provision_value_parse (line, provisioning->key, &provision_value))
                continue;
            if (provisioning->result_seen && provisioning->enabled != provision_value)
                provisioning->conflict = TRUE;
            provisioning->result_seen = TRUE;
            provisioning->enabled = provision_value;
            if (!provisioning->command_pending)
                ims_provisioning_complete (ims, provisioning, provisioning->conflict ?
                    g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Conflicting IMS provisioning notifications") : NULL);
            break;
        }
        return;
    }
    if (pecm30_ims_registration_parse (line, FALSE, &registration)) {
        ims_observe_registration (ims, &registration);
        pecm30_ims_control_receive (modem, line);
        return;
    }
    pecm30_ims_control_receive (modem, line);
    if (g_str_has_prefix (line, "+EIMSPDIS:")) {
        if (pecm30_ims_bearer_receive (modem, line))
            ims->revision++;
        return;
    }
    if (pecm30_ims_pdn_parse (line, &pdn)) {
        if (pdn.kind == PECM30_IMS_PDN_INIT) {
            ims_selection_record (ims, IMS_PDN_RESET, source_port, 0);
            g_hash_table_remove_all (ims->bearers);
            ims->reject_known = FALSE;
            ims_forget_registration (ims);
        } else if (pdn.kind == PECM30_IMS_PDN_REJECT) {
            if (g_str_equal (pdn.type, "ims"))
                ims_selection_record (ims, IMS_PDN_REJECTION, source_port, pdn.reject_cause);
            else if (g_str_equal (pdn.type, "emergency"))
                ims_selection_record (ims, IMS_PDN_EMERGENCY_REJECTION, source_port, pdn.reject_cause);
            ims->reject_known = TRUE;
            ims->reject_cause = pdn.reject_cause;
            g_strlcpy (ims->reject_type, pdn.type, sizeof (ims->reject_type));
        } else {
            Pecm30ImsPdn *stored;

            if (g_str_equal (pdn.type, "ims"))
                ims_selection_record (ims, pdn.active ? IMS_PDN_UP : IMS_PDN_DOWN, source_port, 0);
            if (!g_hash_table_contains (ims->bearers, pdn.type) && g_hash_table_size (ims->bearers) >= 16) {
                ims->revision++;
                mm_obj_warn (modem, "IMS bearer observation table full; not confirming unhandled notification");
                return;
            }
            stored = g_memdup2 (&pdn, sizeof (pdn));
            g_hash_table_replace (ims->bearers, g_strdup (pdn.type), stored);
            if (!pdn.active && g_str_equal (pdn.type, "ims"))
                ims_forget_registration (ims);
        }
        pecm30_ims_bearer_receive (modem, line);
        ims->revision++;
        return;
    }
    if (g_regex_match_simple ("\\A\\+EIMS:[ \\t]*0[ \\t]*\\z", line, G_REGEX_RAW, 0)) {
        ims->engine = IMS_ENGINE_DISABLING;
        ims_forget_registration (ims);
    } else if (g_regex_match_simple ("\\A\\+EIMS:[ \\t]*1[ \\t]*\\z", line, G_REGEX_RAW, 0))
        ims->engine = IMS_ENGINE_ENABLING;
    else if (g_regex_match_simple ("\\A\\+EIMCFLAG:[ \\t]*0[ \\t]*\\z", line, G_REGEX_RAW, 0)) {
        ims->engine = IMS_ENGINE_DISABLED;
        ims_forget_registration (ims);
        g_hash_table_remove_all (ims->bearers);
    } else if (g_regex_match_simple ("\\A\\+EIMCFLAG:[ \\t]*1[ \\t]*\\z", line, G_REGEX_RAW, 0))
        ims->engine = IMS_ENGINE_ENABLED;
    else if (g_regex_match_simple ("\\A\\+EIMSDEREG(?::[^\\r\\n]{0,512})?[ \\t]*\\z", line, G_REGEX_RAW, 0))
        ims_forget_registration (ims);
    else
        return;
    ims->revision++;
}

static void
ims_set_handlers (MMBaseModem *modem, gboolean enable)
{
    g_autoptr(GRegex) common = ims_regex (FALSE);
    g_autoptr(GRegex) notification = ims_regex (TRUE);

    for (guint index = 0; index < G_N_ELEMENTS (ims_ports); index++) {
        MMPort *port = mm_base_modem_peek_port (modem, ims_ports[index]);
        gboolean dedicated;

        if (!port || !MM_IS_PORT_SERIAL_AT (port))
            continue;
        dedicated = FALSE;
        if (g_str_equal (ims_ports[index], "gsmtty2")) {
            dedicated = enable && MM_PORT_SERIAL_AT (port) != mm_base_modem_peek_port_primary (modem) &&
                MM_PORT_SERIAL_AT (port) != mm_base_modem_peek_port_secondary (modem);
            mm_port_serial_at_enable_unsolicited_msg_handler (MM_PORT_SERIAL_AT (port), dedicated ? common : notification, FALSE);
        }
        mm_port_serial_at_add_unsolicited_msg_handler (MM_PORT_SERIAL_AT (port), dedicated ? notification : common,
            enable ? (MMPortSerialAtUnsolicitedMsgFn) ims_received : NULL, enable ? modem : NULL, NULL);
    }
}

void
pecm30_ims_setup (MMBaseModem *modem)
{
    Pecm30Ims *ims = ims_get (modem);

    if (!ims) {
        ims = g_new0 (Pecm30Ims, 1);
        ims->generation = ++ims_generation;
        ims->registration.reporting_mode = -1;
        ims->bearers = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
        g_object_set_data_full (G_OBJECT (modem), "pecm30-ims", ims, (GDestroyNotify) ims_free);
    }
    pecm30_ims_bearer_setup (modem);
    pecm30_ims_control_setup (modem);
    pecm30_ims_dbus_setup (modem);
    ims_set_handlers (modem, TRUE);
}

void
pecm30_ims_dispose (MMBaseModem *modem)
{
    pecm30_ims_dbus_dispose (modem);
    pecm30_ims_control_dispose (modem);
    pecm30_ims_bearer_dispose (modem);
    if (!ims_get (modem))
        return;
    ims_set_handlers (modem, FALSE);
    g_object_set_data (G_OBJECT (modem), "pecm30-ims", NULL);
}

static GVariant *
ims_selection_snapshot (Pecm30Ims *ims)
{
    static const gchar *names[] = {
        "apn-ims-pair", "apn-other", "apn-act-1", "apn-act-0", "apn-epdn", "apn-error",
        "pdn-init", "ims-up", "ims-down", "ims-reject", "emergency-reject",
        "retry-ims", "retry-empty", "interface-up-request", "interface-down-request",
    };
    GVariantBuilder reports;

    G_STATIC_ASSERT (G_N_ELEMENTS (names) == IMS_SELECTION_COUNT);
    g_variant_builder_init (&reports, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&reports, "{sv}", "revision", g_variant_new_uint64 (ims->selection_revision));
    g_variant_builder_add (&reports, "{sv}", "start-sequence", g_variant_new_uint64 (ims->selection_start));
    g_variant_builder_add (&reports, "{sv}", "start-baseline", g_variant_new_uint64 (ims->selection_baseline));
    g_variant_builder_add (&reports, "{sv}", "interface-up-count", g_variant_new_uint32 (ims->netagent_requests));
    g_variant_builder_add (&reports, "{sv}", "interface-down-count", g_variant_new_uint32 (ims->netagent_downs));
    g_variant_builder_add (&reports, "{sv}", "interface-unpaired-id", g_variant_new_uint32 (ims->netagent_open));
    g_variant_builder_add (&reports, "{sv}", "interface-conflict", g_variant_new_boolean (ims->netagent_conflict));
    for (guint index = 0; index < G_N_ELEMENTS (names); index++) {
        ImsSelectionReport *report = &ims->selection[index];
        GVariantBuilder entry;

        if (!report->revision)
            continue;
        g_variant_builder_init (&entry, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add (&entry, "{sv}", "revision", g_variant_new_uint64 (report->revision));
        g_variant_builder_add (&entry, "{sv}", "source-port", g_variant_new_string (report->source_port));
        g_variant_builder_add (&entry, "{sv}", "since-start", g_variant_new_boolean (
            ims->selection_start && report->revision > ims->selection_baseline));
        if (index == IMS_PDN_REJECTION || index == IMS_PDN_EMERGENCY_REJECTION)
            g_variant_builder_add (&entry, "{sv}", "cause", g_variant_new_uint32 (report->cause));
        if (index == IMS_NETAGENT_UP || index == IMS_NETAGENT_DOWN)
            g_variant_builder_add (&entry, "{sv}", "transport-id", g_variant_new_uint32 (report->cause));
        g_variant_builder_add (&reports, "{sv}", names[index], g_variant_builder_end (&entry));
    }
    return g_variant_builder_end (&reports);
}

static const gchar *
ims_reported_access_hint (const Pecm30ImsRegistrationReport *report)
{
    if (report->kind != PECM30_IMS_REPORT_EIREG || report->integer_count != 8 ||
        report->integers[0] != 1 || report->integers[1] != 0 || report->integers[7] != 2)
        return NULL;

    switch (report->integers[5]) {
    case 0: return "lte";
    case 5: return "nr";
    default: return NULL;
    }
}

GVariant *
pecm30_ims_snapshot (MMBaseModem *modem)
{
    Pecm30Ims *ims = ims_get (modem);
    GVariantBuilder status;
    GVariantBuilder bearers;
    GHashTableIter iterator;
    gpointer value;
    gboolean capabilities_known;
    guint services;
    g_autoptr(GVariant) control = pecm30_ims_bearer_snapshot (modem);
    g_autoptr(GVariant) configuration = pecm30_ims_control_snapshot (modem);
    g_autoptr(GVariant) speech = pecm30_mm_speech_snapshot (modem);
    g_autoptr(GVariant) apn = pecm30_apn_snapshot (modem);

    if (!ims)
        return NULL;
    capabilities_known = ims->registration_known && ims->registration.registered && ims->registration.capabilities_present;
    services = capabilities_known ? pecm30_ims_control_filter_services (modem, ims->registration.capabilities) : 0;
    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&status, "{sv}", "speech-audio", speech);
    if (apn)
        g_variant_builder_add (&status, "{sv}", "apn-preparation", apn);
    g_variant_builder_add (&status, "{sv}", "selection-reports", ims_selection_snapshot (ims));
    g_variant_builder_add (&status, "{sv}", "sms-submit-quiet", g_variant_new_boolean (pecm30_sms_submit_quiet (modem)));
    g_variant_builder_add (&status, "{sv}", "generation", g_variant_new_uint64 (ims->generation));
    g_variant_builder_add (&status, "{sv}", "revision", g_variant_new_uint64 (ims->revision));
    g_variant_builder_add (&status, "{sv}", "engine", g_variant_new_uint32 (ims->engine));
    g_variant_builder_add (&status, "{sv}", "registration-known", g_variant_new_boolean (ims->registration_known));
    g_variant_builder_add (&status, "{sv}", "registered", g_variant_new_boolean (ims->registration_known && ims->registration.registered));
    g_variant_builder_add (&status, "{sv}", "reporting-mode", g_variant_new_int32 (ims->registration.reporting_mode));
    g_variant_builder_add (&status, "{sv}", "capabilities-known", g_variant_new_boolean (capabilities_known));
    g_variant_builder_add (&status, "{sv}", "capabilities", g_variant_new_uint32 (ims->registration.capabilities));
    g_variant_builder_add (&status, "{sv}", "voice-available", g_variant_new_boolean (services & 1));
    g_variant_builder_add (&status, "{sv}", "sms-available", g_variant_new_boolean (services & 4));
    g_variant_builder_add (&status, "{sv}", "video-available", g_variant_new_boolean (services & 8));
    g_variant_builder_add (&status, "{sv}", "reject-known", g_variant_new_boolean (ims->reject_known));
    g_variant_builder_add (&status, "{sv}", "prerequisites-known", g_variant_new_boolean (ims->prerequisites_known));
    g_variant_builder_add (&status, "{sv}", "prerequisites-pending", g_variant_new_boolean (ims->prerequisite_pending));
    g_variant_builder_add (&status, "{sv}", "vops-indication-revision", g_variant_new_uint64 (ims->vops_revision));
    if (ims->vops_revision)
        g_variant_builder_add (&status, "{sv}", "vops-last-indication", g_variant_new_boolean (ims->vops_indication));
    {
        static const gchar *names[] = { "ESIPREGINFO", "EIMSREGURI", "EIMSREGRESP", "EIMSUI", "EIREG", "EIRS", "EIDRS", "EREGRT" };
        GVariantBuilder reports;

        G_STATIC_ASSERT (G_N_ELEMENTS (names) == PECM30_IMS_REPORT_COUNT);
        g_variant_builder_init (&reports, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add (&reports, "{sv}", "revision", g_variant_new_uint64 (ims->report_revision));
        for (guint index = 0; index < G_N_ELEMENTS (names); index++) {
            ImsRegistrationReport *observation = &ims->reports[index];
            GVariantBuilder entry;

            g_variant_builder_init (&entry, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add (&entry, "{sv}", "observed", g_variant_new_boolean (observation->revision != 0));
            if (observation->revision) {
                g_variant_builder_add (&entry, "{sv}", "revision", g_variant_new_uint64 (observation->revision));
                if (index == PECM30_IMS_REPORT_EIREG || index == PECM30_IMS_REPORT_EREGRT) {
                    static const gchar *registration_fields[] = { "registration-state", "registration-type", "extended-info",
                        "deregistration-cause", "retry", "rat", "sip-uri-type", "extension-1" };
                    static const gchar *timer_fields[] = { "rereg-flag", "rereg-remain-time", "resub-flag", "resub-remain-time" };
                    const gchar **fields = index == PECM30_IMS_REPORT_EIREG ? registration_fields : timer_fields;
                    const gchar *access_hint = ims_reported_access_hint (&observation->report);

                    g_variant_builder_add (&entry, "{sv}", "field-count", g_variant_new_uint32 (observation->report.integer_count));
                    for (guint field = 0; field < observation->report.integer_count; field++)
                        g_variant_builder_add (&entry, "{sv}", fields[field], g_variant_new_int32 (observation->report.integers[field]));
                    if (access_hint)
                        g_variant_builder_add (&entry, "{sv}", "reported-access-hint", g_variant_new_string (access_hint));
                } else {
                    g_variant_builder_add (&entry, "{sv}", "integer-1", g_variant_new_int32 (observation->report.integers[0]));
                    if (observation->report.integer_count == 2)
                        g_variant_builder_add (&entry, "{sv}", "integer-2", g_variant_new_int32 (observation->report.integers[1]));
                }
                if (observation->source_port)
                    g_variant_builder_add (&entry, "{sv}", "source-port", g_variant_new_string (observation->source_port));
            }
            g_variant_builder_add (&reports, "{sv}", names[index], g_variant_builder_end (&entry));
        }
        g_variant_builder_add (&status, "{sv}", "registration-reports", g_variant_builder_end (&reports));
    }
    {
        GVariantBuilder transport;

        g_variant_builder_init (&transport, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add (&transport, "{sv}", "pending", g_variant_new_boolean (ims->transport_pending));
        g_variant_builder_add (&transport, "{sv}", "known", g_variant_new_boolean (ims->transport_known));
        if (ims->transport_known)
            g_variant_builder_add (&transport, "{sv}", "feature-version", g_variant_new_uint32 (ims->transport_version));
        g_variant_builder_add (&status, "{sv}", "transport-observation", g_variant_builder_end (&transport));
    }
    {
        GVariantBuilder provisioning;

        g_variant_builder_init (&provisioning, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add (&provisioning, "{sv}", "attempted", g_variant_new_boolean (ims->provisioning.attempted));
        g_variant_builder_add (&provisioning, "{sv}", "pending", g_variant_new_boolean (ims->provisioning.task != NULL));
        g_variant_builder_add (&provisioning, "{sv}", "command-pending", g_variant_new_boolean (ims->provisioning.command_pending));
        g_variant_builder_add (&provisioning, "{sv}", "accepted", g_variant_new_boolean (ims->provisioning.accepted));
        g_variant_builder_add (&provisioning, "{sv}", "sms-over-ip-known", g_variant_new_boolean (ims->provisioning.known));
        if (ims->provisioning.known)
            g_variant_builder_add (&provisioning, "{sv}", "sms-over-ip", g_variant_new_boolean (ims->provisioning.enabled));
        g_variant_builder_add (&status, "{sv}", "provisioning", g_variant_builder_end (&provisioning));
    }
    {
        GVariantBuilder policy;

        g_variant_builder_init (&policy, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add (&policy, "{sv}", "attempted", g_variant_new_boolean (ims->sms_policy.attempted));
        g_variant_builder_add (&policy, "{sv}", "pending", g_variant_new_boolean (ims->sms_policy.task != NULL));
        g_variant_builder_add (&policy, "{sv}", "command-pending", g_variant_new_boolean (ims->sms_policy.command_pending));
        g_variant_builder_add (&policy, "{sv}", "accepted", g_variant_new_boolean (ims->sms_policy.accepted));
        g_variant_builder_add (&policy, "{sv}", "known", g_variant_new_boolean (ims->sms_policy.known));
        if (ims->sms_policy.known)
            g_variant_builder_add (&policy, "{sv}", "no-voice-support-sms-enabled", g_variant_new_boolean (ims->sms_policy.enabled));
        g_variant_builder_add (&status, "{sv}", "sms-policy", g_variant_builder_end (&policy));
    }
    {
        GVariantBuilder configuration;

        g_variant_builder_init (&configuration, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add (&configuration, "{sv}", "attempted", g_variant_new_boolean (ims->configuration_attempted));
        g_variant_builder_add (&configuration, "{sv}", "pending", g_variant_new_boolean (ims->configuration_pending));
        g_variant_builder_add (&configuration, "{sv}", "known", g_variant_new_boolean (ims->configuration_known));
        if (ims->configuration_known)
            g_variant_builder_add (&configuration, "{sv}", "report-eimsreginfo-urc", g_variant_new_boolean (ims->configuration_report_enabled));
        g_variant_builder_add (&status, "{sv}", "configuration-observation", g_variant_builder_end (&configuration));
    }
    if (ims->prerequisites_known) {
        g_variant_builder_add (&status, "{sv}", "vops-query-indication-revision", g_variant_new_uint64 (ims->vops_query_revision));
        g_variant_builder_add (&status, "{sv}", "feature-version", g_variant_new_uint32 (ims->feature_version));
        g_variant_builder_add (&status, "{sv}", "multi-ims-count", g_variant_new_uint32 (ims->multi_ims_count));
        g_variant_builder_add (&status, "{sv}", "vops-supported", g_variant_new_boolean (ims->vops.supported));
        g_variant_builder_add (&status, "{sv}", "vops-reporting-mode", g_variant_new_uint32 (ims->vops.reporting_mode));
        if (ims->vops.non_3gpp_present)
            g_variant_builder_add (&status, "{sv}", "vops-non-3gpp-supported", g_variant_new_boolean (ims->vops.non_3gpp_supported));
    }
    if (ims->reject_known) {
        g_variant_builder_add (&status, "{sv}", "reject-cause", g_variant_new_uint32 (ims->reject_cause));
        g_variant_builder_add (&status, "{sv}", "reject-type", g_variant_new_string (ims->reject_type));
    }
    g_variant_builder_init (&bearers, G_VARIANT_TYPE ("a(subi)"));
    g_hash_table_iter_init (&iterator, ims->bearers);
    while (g_hash_table_iter_next (&iterator, NULL, &value)) {
        Pecm30ImsPdn *pdn = value;

        g_variant_builder_add (&bearers, "(subi)", pdn->type, pdn->aid, pdn->active, pdn->interface_id);
    }
    g_variant_builder_add (&status, "{sv}", "modem-bearers", g_variant_builder_end (&bearers));
    if (control)
        g_variant_builder_add (&status, "{sv}", "bearer-control", control);
    if (configuration)
        g_variant_builder_add (&status, "{sv}", "configuration-control", configuration);
    return g_variant_ref_sink (g_variant_builder_end (&status));
}

static void
ims_query_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    Pecm30Ims *ims = ims_get (modem);
    ImsQuery *query = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    Pecm30ImsRegistration registration;

    if (!ims || ims->generation != query->generation)
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "IMS observation owner was disposed");
    else {
        ims->query_pending = FALSE;
        if (!response)
            g_task_return_error (task, g_steal_pointer (&error));
        else if (!pecm30_ims_registration_parse (response, TRUE, &registration))
            g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid IMS registration query response");
        else if (ims->revision != query->revision)
            g_task_return_boolean (task, FALSE);
        else {
            ims_observe_registration (ims, &registration);
            g_task_return_boolean (task, TRUE);
        }
    }
    g_object_unref (task);
}

void
pecm30_ims_refresh (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    Pecm30Ims *ims = ims_get (modem);
    MMPort *port = mm_base_modem_peek_port (modem, "gsmtty5");
    ImsQuery *query;

    if (!ims || !port || !MM_IS_PORT_SERIAL_AT (port) || !pecm30_sms_submit_quiet (modem) ||
        ims->query_pending || ims->prerequisite_pending || ims->command_owner || ims->provisioning.task || ims->sms_policy.task) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING, "IMS observation owner or original command port is unavailable or busy");
        g_object_unref (task);
        return;
    }
    query = g_new0 (ImsQuery, 1);
    query->generation = ims->generation;
    query->revision = ims->revision;
    g_task_set_task_data (task, query, g_free);
    ims->query_pending = TRUE;
    mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (port), "+CIREG?", 5,
        FALSE, FALSE, NULL, (GAsyncReadyCallback) ims_query_ready, task);
}

gboolean
pecm30_ims_refresh_finish (MMBaseModem *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

static const gchar *prerequisite_commands[] = { "+EMDVER?", "+EMULTIIMS?", "+CIREP?" };

static void ims_prerequisite_next (GTask *task);

static void
ims_prerequisite_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    Pecm30Ims *ims = ims_get (modem);
    ImsPrerequisiteQuery *query = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    gboolean valid = FALSE;

    if (!ims || ims->generation != query->generation) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "IMS prerequisite owner was disposed");
        g_object_unref (task);
        return;
    }
    if (response) {
        switch (query->step) {
        case 0:
            valid = pecm30_ims_feature_version_parse (response, &query->feature_version);
            break;
        case 1:
            valid = pecm30_ims_multi_count_parse (response, &query->multi_ims_count);
            break;
        case 2:
            valid = pecm30_ims_vops_parse (response, &query->vops);
            break;
        }
    }
    if (!response || !valid || ims->revision != query->revision) {
        ims->prerequisite_pending = FALSE;
        if (!response) {
            if (!error)
                error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS prerequisite query completed without a usable result");
            g_task_return_error (task, g_steal_pointer (&error));
        } else if (!valid)
            g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid IMS prerequisite query response");
        else
            g_task_return_boolean (task, FALSE);
        g_object_unref (task);
        return;
    }
    query->step++;
    if (query->step < G_N_ELEMENTS (prerequisite_commands)) {
        ims_prerequisite_next (task);
        return;
    }
    ims->feature_version = query->feature_version;
    ims->multi_ims_count = query->multi_ims_count;
    ims->vops = query->vops;
    ims->vops_query_revision = query->vops_revision;
    if (ims->vops_revision != query->vops_revision)
        ims_apply_vops_indication (ims);
    ims->prerequisites_known = TRUE;
    ims->prerequisite_pending = FALSE;
    ims->revision++;
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
ims_prerequisite_next (GTask *task)
{
    MMBaseModem *modem = g_task_get_source_object (task);
    Pecm30Ims *ims = ims_get (modem);
    ImsPrerequisiteQuery *query = g_task_get_task_data (task);
    MMPort *port = mm_base_modem_peek_port (modem, "gsmtty5");

    if (!port || !MM_IS_PORT_SERIAL_AT (port)) {
        ims->prerequisite_pending = FALSE;
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CLOSED, "Original IMS prerequisite port DLCI5 is unavailable; no fallback");
        g_object_unref (task);
        return;
    }
    query->vops_revision = ims->vops_revision;
    mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (port), prerequisite_commands[query->step], 5,
        FALSE, FALSE, NULL, (GAsyncReadyCallback) ims_prerequisite_ready, task);
}

void
pecm30_ims_probe_prerequisites (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    Pecm30Ims *ims = ims_get (modem);
    MMPort *port = mm_base_modem_peek_port (modem, "gsmtty5");
    ImsPrerequisiteQuery *query;

    if (!ims || !port || !MM_IS_PORT_SERIAL_AT (port) || !pecm30_sms_submit_quiet (modem) ||
        ims->query_pending || ims->prerequisite_pending || ims->command_owner || ims->provisioning.task || ims->sms_policy.task) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING, "IMS prerequisite owner or original command port is unavailable or busy");
        g_object_unref (task);
        return;
    }
    query = g_new0 (ImsPrerequisiteQuery, 1);
    query->generation = ims->generation;
    query->revision = ims->revision;
    g_task_set_task_data (task, query, g_free);
    ims->prerequisites_known = FALSE;
    ims->prerequisite_pending = TRUE;
    ims_prerequisite_next (task);
}

gboolean
pecm30_ims_probe_prerequisites_finish (MMBaseModem *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

gboolean
pecm30_ims_submit_allowed (MMBaseModem *modem)
{
    Pecm30Ims *ims = ims_get (modem);

    return ims && !ims->submit_fenced && !g_object_get_data (G_OBJECT (modem), "pecm30-disable-pending") &&
           !ims->query_pending && !ims->prerequisite_pending &&
           !ims->provisioning.task && !ims->sms_policy.task && !ims->transport_pending &&
           !ims->configuration_pending && pecm30_ims_control_submit_allowed (modem, ims->command_owner);
}

void
pecm30_ims_submit_fence (MMBaseModem *modem)
{
    Pecm30Ims *ims = ims_get (modem);

    if (ims)
        ims->submit_fenced = TRUE;
}

gboolean
pecm30_ims_command_claim (MMBaseModem *modem, gpointer owner, GError **error)
{
    Pecm30Ims *ims = ims_get (modem);

    if (!ims || !owner || !pecm30_sms_submit_quiet (modem) || ims->query_pending || ims->prerequisite_pending ||
        ims->command_owner || ims->provisioning.task || ims->sms_policy.task) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_PENDING, "Native IMS command owner is absent or busy");
        return FALSE;
    }
    ims->command_owner = owner;
    return TRUE;
}

void
pecm30_ims_command_release (MMBaseModem *modem, gpointer owner)
{
    Pecm30Ims *ims = ims_get (modem);

    if (ims && owner && ims->command_owner == owner) {
        ims->private_gap = FALSE;
        ims->command_owner = NULL;
    }
}

gboolean
pecm30_ims_accept_registration_query (MMBaseModem *modem, gpointer owner, const gchar *response)
{
    Pecm30Ims *ims = ims_get (modem);
    Pecm30ImsRegistration registration;

    if (!ims || !owner || ims->command_owner != owner ||
        !pecm30_ims_registration_parse (response, TRUE, &registration))
        return FALSE;
    ims_observe_registration (ims, &registration);
    return TRUE;
}

static gboolean
ims_provisioning_timeout (GTask *task)
{
    MMBaseModem *modem = g_task_get_source_object (task);
    Pecm30Ims *ims = ims_get (modem);
    ImsQuery *query = g_task_get_task_data (task);
    ImsProvisioning *provisioning;

    if (!ims || ims->generation != query->generation)
        return G_SOURCE_REMOVE;
    provisioning = query->sms_policy ? &ims->sms_policy : &ims->provisioning;
    if (provisioning->task != task)
        return G_SOURCE_REMOVE;
    provisioning->deadline = 0;
    ims_provisioning_complete (ims, provisioning, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
        "IMS provisioning command was accepted but its value notification did not arrive; no automatic retry"));
    return G_SOURCE_REMOVE;
}

static void
ims_provisioning_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    Pecm30Ims *ims = ims_get (modem);
    ImsQuery *query = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);

    if (ims && ims->generation == query->generation) {
        ImsProvisioning *provisioning = query->sms_policy ? &ims->sms_policy : &ims->provisioning;

        if (provisioning->task != task) {
            g_object_unref (task);
            return;
        }
        provisioning->command_pending = FALSE;
        if (!response) {
            if (!error)
                error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS provisioning query returned no terminal result");
            ims_provisioning_complete (ims, provisioning, g_steal_pointer (&error));
        } else if (response[0])
            ims_provisioning_complete (ims, provisioning, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "Unexpected synchronous IMS provisioning payload; the original protocol returns values asynchronously"));
        else {
            provisioning->accepted = TRUE;
            if (provisioning->result_seen)
                ims_provisioning_complete (ims, provisioning, provisioning->conflict ?
                    g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Conflicting IMS provisioning notifications") : NULL);
            else
                provisioning->deadline = g_timeout_add_seconds_full (G_PRIORITY_DEFAULT, 10,
                    (GSourceFunc) ims_provisioning_timeout, g_object_ref (task), g_object_unref);
        }
    }
    g_object_unref (task);
}

static void
ims_provisioning_query_free (ImsQuery *query)
{
    g_free (query->binding);
    g_free (query);
}

static void
ims_inspect_provision_value (MMBaseModem *modem, gboolean sms_policy, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    Pecm30Ims *ims = ims_get (modem);
    MMPort *port = mm_base_modem_peek_port (modem, "gsmtty5");
    ImsQuery *query;
    ImsProvisioning *provisioning = ims ? (sms_policy ? &ims->sms_policy : &ims->provisioning) : NULL;
    g_autoptr(GError) error = NULL;

    if (!ims || !port || !MM_IS_PORT_SERIAL_AT (port) || !pecm30_sms_submit_quiet (modem) || ims->query_pending || ims->prerequisite_pending ||
        ims->command_owner || ims->provisioning.task || ims->sms_policy.task || provisioning->attempted) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING,
            "IMS provisioning requires an idle original DLCI5 and permits one observation per owner; use GetStatus after an attempt");
        g_object_unref (task);
        return;
    }
    query = g_new0 (ImsQuery, 1);
    query->generation = ims->generation;
    query->sms_policy = sms_policy;
    g_task_set_task_data (task, query, (GDestroyNotify) ims_provisioning_query_free);
    if (sms_policy) {
        query->binding = pecm30_ims_control_binding_load (&error);
        if (!query->binding || !ims_provisioning_identity (ims, query, &error)) {
            if (!error)
                error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS SMS policy physical identity is unavailable");
            g_task_return_error (task, g_steal_pointer (&error));
            g_object_unref (task);
            return;
        }
    }
    provisioning->key = sms_policy ? "ipol_ims_no_voice_sup_sms_enable" : "sms_over_ip";
    provisioning->attempted = provisioning->command_pending = TRUE;
    query->revision = ims->revision;
    provisioning->task = task;
    mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (port),
        sms_policy ? "+EPVSGET=\"ipol_ims_no_voice_sup_sms_enable\"" : "+EPVSGET=\"sms_over_ip\"", 5,
        FALSE, FALSE, NULL, (GAsyncReadyCallback) ims_provisioning_ready, g_object_ref (task));
}

void
pecm30_ims_inspect_provisioning (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    ims_inspect_provision_value (modem, FALSE, callback, user_data);
}

gboolean
pecm30_ims_inspect_provisioning_finish (MMBaseModem *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

void
pecm30_ims_inspect_sms_policy (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    ims_inspect_provision_value (modem, TRUE, callback, user_data);
}

gboolean
pecm30_ims_inspect_sms_policy_finish (MMBaseModem *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
ims_transport_query_free (ImsTransportQuery *query)
{
    g_free (query->binding);
    g_free (query);
}

static void
ims_transport_complete (GTask *task, GError *error)
{
    MMBaseModem *modem = g_task_get_source_object (task);
    Pecm30Ims *ims = ims_get (modem);
    ImsTransportQuery *query = g_task_get_task_data (task);

    if (ims && ims->generation == query->generation) {
        ims->transport_pending = FALSE;
        ims->transport_known = !error;
        ims->transport_version = query->version;
        pecm30_ims_command_release (modem, query);
    } else if (!error)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "IMS transport observation owner was replaced");
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static gboolean
ims_transport_validate (GTask *task, GError **error)
{
    MMBaseModem *modem = g_task_get_source_object (task);
    Pecm30Ims *ims = ims_get (modem);
    ImsTransportQuery *query = g_task_get_task_data (task);
    g_autofree gchar *binding = NULL;

    if (!ims || ims->generation != query->generation || ims->command_owner != query) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "IMS transport observation owner changed");
        return FALSE;
    }
    binding = pecm30_ims_control_binding_load (error);
    if (!binding) {
        if (error && !*error)
            g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "IMS physical provider identity is unavailable");
        return FALSE;
    }
    if (g_strcmp0 (binding, query->binding)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "IMS physical provider changed during transport observation");
        return FALSE;
    }
    return pecm30_ims_transport_ready (error);
}

static void ims_transport_next (GTask *task);

static void
ims_transport_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    ImsTransportQuery *query = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    g_autoptr(GError) identity_error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    guint version;

    if (!ims_transport_validate (task, &identity_error)) {
        ims_transport_complete (task, g_steal_pointer (&identity_error));
        return;
    }
    if (!response || !pecm30_ims_feature_version_parse (response, &version) || !version ||
        (query->step && query->version != version)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "IMS transport requires matching real feature versions on DLCI5 and DLCI58");
        ims_transport_complete (task, g_steal_pointer (&error));
        return;
    }
    query->version = version;
    if (!query->step++)
        ims_transport_next (task);
    else
        ims_transport_complete (task, NULL);
}

static void
ims_transport_next (GTask *task)
{
    MMBaseModem *modem = g_task_get_source_object (task);
    ImsTransportQuery *query = g_task_get_task_data (task);
    MMPort *port = mm_base_modem_peek_port (modem, query->step ? "gsmtty58" : "gsmtty5");
    g_autoptr(GError) error = NULL;

    if (!ims_transport_validate (task, &error))
        ims_transport_complete (task, g_steal_pointer (&error));
    else if (!port || !MM_IS_PORT_SERIAL_AT (port))
        ims_transport_complete (task, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Original IMS transport port is unavailable; no fallback"));
    else
        mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (port), "+EMDVER?", 5,
            FALSE, FALSE, NULL, (GAsyncReadyCallback) ims_transport_ready, task);
}

void
pecm30_ims_probe_transport (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    Pecm30Ims *ims = ims_get (modem);
    ImsTransportQuery *query = g_new0 (ImsTransportQuery, 1);
    g_autoptr(GError) error = NULL;
    gboolean allowed = ims && pecm30_ims_transport_ready (&error);

    g_task_set_task_data (task, query, (GDestroyNotify) ims_transport_query_free);
    if (allowed && (pecm30_ims_control_intent_pending (&error) || pecm30_ims_notify_intent_pending (&error))) {
        allowed = FALSE;
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_EXISTS, "A durable IMS intent requires recovery before transport inspection");
    }
    if (!allowed || !pecm30_ims_command_claim (modem, query, &error)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "IMS transport observation is unavailable");
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    query->generation = ims->generation;
    query->binding = pecm30_ims_control_binding_load (&error);
    ims->transport_known = FALSE;
    ims->transport_pending = TRUE;
    if (!query->binding) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS physical provider identity is unavailable");
        ims_transport_complete (task, g_steal_pointer (&error));
    } else
        ims_transport_next (task);
}

gboolean
pecm30_ims_probe_transport_finish (MMBaseModem *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
ims_configuration_complete (GTask *task, GError *error, gboolean enabled)
{
    MMBaseModem *modem = g_task_get_source_object (task);
    Pecm30Ims *ims = ims_get (modem);
    ImsTransportQuery *query = g_task_get_task_data (task);

    if (ims && ims->generation == query->generation) {
        ims->configuration_pending = FALSE;
        ims->configuration_known = !error;
        ims->configuration_report_enabled = !error && enabled;
        pecm30_ims_command_release (modem, query);
    } else if (!error)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "IMS configuration observation owner was replaced");
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
ims_configuration_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    Pecm30Ims *ims = ims_get (modem);
    ImsTransportQuery *query = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    g_autoptr(GError) identity_error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    gboolean enabled = FALSE;

    if (!ims_transport_validate (task, &identity_error))
        ims_configuration_complete (task, g_steal_pointer (&identity_error), FALSE);
    else if (!response || !pecm30_ims_report_configuration_parse (response, &enabled)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Missing or invalid fixed IMS configuration readback; no retry");
        ims_configuration_complete (task, g_steal_pointer (&error), FALSE);
    } else if (ims->revision != query->revision)
        ims_configuration_complete (task, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_BUSY,
            "IMS state changed during configuration observation; readback not published"), FALSE);
    else
        ims_configuration_complete (task, NULL, enabled);
}

void
pecm30_ims_inspect_configuration (MMBaseModem *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    Pecm30Ims *ims = ims_get (modem);
    ImsTransportQuery *query = g_new0 (ImsTransportQuery, 1);
    MMPort *port = mm_base_modem_peek_port (modem, "gsmtty5");
    g_autoptr(GError) error = NULL;

    g_task_set_task_data (task, query, (GDestroyNotify) ims_transport_query_free);
    if (!ims || ims->configuration_attempted || !port || !MM_IS_PORT_SERIAL_AT (port) ||
        !pecm30_ims_transport_ready (&error) || !pecm30_ims_command_claim (modem, query, &error)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_PENDING,
                "IMS configuration permits one fixed observation per idle original owner; no fallback or retry");
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    query->generation = ims->generation;
    query->revision = ims->revision;
    query->binding = pecm30_ims_control_binding_load (&error);
    if (!query->binding || !ims_transport_validate (task, &error)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS configuration physical identity is unavailable");
        ims_configuration_complete (task, g_steal_pointer (&error), FALSE);
        return;
    }
    ims->configuration_attempted = ims->configuration_pending = TRUE;
    mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (port), "+ECFGGET=\"report_eimsreginfo_urc\"", 5,
        FALSE, FALSE, NULL, (GAsyncReadyCallback) ims_configuration_ready, task);
}

gboolean
pecm30_ims_inspect_configuration_finish (MMBaseModem *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

#include <config.h>
#include "mm-radio-pecm30.h"
#include "mm-base-modem-at.h"
#include "mm-bearer-list.h"
#include "mm-modem-helpers.h"
#include "mm-serial-parsers.h"
#include "mm-log-object.h"
#include "pecm30-radio-protocol.h"
#include "pecm30-radio-recovery.h"
#include "pecm30-identity.h"

#define PECM30_RADIO_DATA "pecm30-radio-control-ports"
#define PECM30_ALL_MODES (MM_MODEM_MODE_2G | MM_MODEM_MODE_3G | MM_MODEM_MODE_4G | MM_MODEM_MODE_5G)

typedef struct {
    MMPortSerialAt *network;
    MMPortSerialAt *radio;
    gboolean changing;
    gboolean recovery_pending;
    gboolean recovery_probe_pending;
    Pecm30RadioRecovery recovery;
} Pecm30Radio;

static Pecm30RadioRecovery process_recovery;

static gboolean
process_recovery_due (Pecm30Radio *ports, gint64 now,
                      gboolean registered, gboolean unregistered, gboolean eligible)
{
    ports->recovery.attempts = MAX (ports->recovery.attempts, process_recovery.attempts);
    if (!pecm30_radio_recovery_due (&ports->recovery, now, registered, unregistered, eligible))
        return FALSE;
    return now >= process_recovery.next_attempt;
}

static gboolean
process_recovery_step (Pecm30Radio *ports, gint64 now,
                       gboolean registered, gboolean unregistered, gboolean eligible)
{
    if (!process_recovery_due (ports, now, registered, unregistered, eligible) ||
        !pecm30_radio_recovery_step (&ports->recovery, now, registered, unregistered, eligible))
        return FALSE;
    process_recovery.attempts = ports->recovery.attempts;
    process_recovery.next_attempt = ports->recovery.next_attempt;
    return TRUE;
}


static void
radio_free (Pecm30Radio *ports)
{
    if (ports->network) {
        mm_port_serial_close (MM_PORT_SERIAL (ports->network));
        g_clear_object (&ports->network);
    }
    if (ports->radio) {
        mm_port_serial_close (MM_PORT_SERIAL (ports->radio));
        g_clear_object (&ports->radio);
    }
    g_free (ports);
}

void
pecm30_radio_dispose (MMBaseModem *modem)
{
    g_object_set_data (G_OBJECT (modem), PECM30_RADIO_DATA, NULL);
}

void
pecm30_radio_setup (MMBaseModem *modem)
{
    Pecm30Radio *ports;
    MMPortSerialAt **destinations[2];
    const gchar *names[] = { "gsmtty3", "gsmtty59" };
    g_autofree gchar *serial = NULL;
    g_autoptr(GError) identity_error = NULL;

    if (g_object_get_data (G_OBJECT (modem), PECM30_RADIO_DATA))
        return;
    if (!g_file_test ("/run/pecm30-gsm-mux/ready.json", G_FILE_TEST_IS_REGULAR))
        return;
    if (!pecm30_identity_get (&serial, &identity_error)) {
        mm_obj_warn (modem, "PECM30 serial identity unavailable: %s", identity_error->message);
        return;
    }
    ports = g_new0 (Pecm30Radio, 1);
    destinations[0] = &ports->network;
    destinations[1] = &ports->radio;
    for (guint index = 0; index < G_N_ELEMENTS (names); index++) {
        g_autoptr(GError) error = NULL;
        MMPortSerialAt *port = mm_port_serial_at_new (names[index], MM_PORT_SUBSYS_TTY);

        g_object_set (port, MM_PORT_SERIAL_AT_INIT_SEQUENCE_ENABLED, FALSE, NULL);
        mm_port_serial_at_set_response_parser (port, mm_serial_parser_v1_parse,
            mm_serial_parser_v1_new (), mm_serial_parser_v1_destroy);
        if (!mm_port_serial_open (MM_PORT_SERIAL (port), &error)) {
            mm_obj_warn (modem, "Couldn't open radio control port %s: %s", names[index], error->message);
            g_object_unref (port);
            radio_free (ports);
            return;
        }
        *destinations[index] = port;
    }
    g_object_set_data_full (G_OBJECT (modem), PECM30_RADIO_DATA, ports, (GDestroyNotify) radio_free);
}

static Pecm30Radio *
radio_for_task (GTask *task)
{
    Pecm30Radio *ports = g_object_get_data (g_task_get_source_object (task), PECM30_RADIO_DATA);

    if (ports)
        return ports;
    g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                             "Native PECM30 radio ports are unavailable");
    g_object_unref (task);
    return NULL;
}

MMPortSerialAt *
pecm30_radio_peek_network (MMBaseModem *modem)
{
    Pecm30Radio *ports = g_object_get_data (G_OBJECT (modem), PECM30_RADIO_DATA);

    return ports ? ports->network : NULL;
}

static void
radio_command (GTask *task, MMPortSerialAt *port, const gchar *value, guint timeout,
                GAsyncReadyCallback callback)
{
    mm_base_modem_at_command_full (g_task_get_source_object (task), MM_IFACE_PORT_AT (port),
                                   value, timeout, FALSE, FALSE, NULL, callback, task);
}

static void
load_supported_modes (MMIfaceModem *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    GArray *modes = g_array_new (FALSE, FALSE, sizeof (MMModemModeCombination));
    MMModemModeCombination automatic = { PECM30_ALL_MODES, MM_MODEM_MODE_NONE };
    MMModemModeCombination lte = { MM_MODEM_MODE_4G, MM_MODEM_MODE_NONE };

    g_array_append_val (modes, automatic);
    g_array_append_val (modes, lte);
    g_task_return_pointer (task, modes, (GDestroyNotify) g_array_unref);
    g_object_unref (task);
}

static GArray *
load_supported_modes_finish (MMIfaceModem *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_pointer (G_TASK (result), error);
}

static void
current_modes_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    guint mode;

    if (error)
        g_task_return_error (task, g_steal_pointer (&error));
    else if (!pecm30_radio_mode (response, &mode))
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Unsupported ERAT configuration");
    else
        g_task_return_int (task, mode == 3 ? MM_MODEM_MODE_4G : PECM30_ALL_MODES);
    g_object_unref (task);
}

static void
load_current_modes (MMIfaceModem *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    Pecm30Radio *ports = radio_for_task (task);

    if (ports)
        radio_command (task, ports->radio, "+ERAT?", 5, (GAsyncReadyCallback) current_modes_ready);
}

static gboolean
load_current_modes_finish (MMIfaceModem *modem, GAsyncResult *result,
                           MMModemMode *allowed, MMModemMode *preferred, GError **error)
{
    gint value = g_task_propagate_int (G_TASK (result), error);

    if (value < 0)
        return FALSE;
    *allowed = value;
    *preferred = MM_MODEM_MODE_NONE;
    return TRUE;
}

static void
mode_change_finish (GTask *task, GError *error)
{
    Pecm30Radio *ports = g_object_get_data (g_task_get_source_object (task), PECM30_RADIO_DATA);

    if (ports)
        ports->changing = FALSE;
    if (error)
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
mode_readback_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    guint mode;

    if (!error && (!pecm30_radio_mode (response, &mode) ||
                   mode != GPOINTER_TO_UINT (g_task_get_task_data (task))))
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "ERAT readback does not match request");
    mode_change_finish (task, g_steal_pointer (&error));
}

static void
mode_set_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    Pecm30Radio *ports = g_object_get_data (G_OBJECT (modem), PECM30_RADIO_DATA);

    if (!mm_base_modem_at_command_full_finish (modem, result, &error)) {
        mode_change_finish (task, g_steal_pointer (&error));
        return;
    }
    radio_command (task, ports->radio, "+ERAT?", 5, (GAsyncReadyCallback) mode_readback_ready);
}

static void
automatic_selection_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    Pecm30Radio *ports = g_object_get_data (G_OBJECT (modem), PECM30_RADIO_DATA);
    g_autofree gchar *value = NULL;

    if (!mm_base_modem_at_command_full_finish (modem, result, &error)) {
        mode_change_finish (task, g_steal_pointer (&error));
        return;
    }
    value = g_strdup_printf ("+ERAT=%u,0", GPOINTER_TO_UINT (g_task_get_task_data (task)));
    radio_command (task, ports->radio, value, 30, (GAsyncReadyCallback) mode_set_ready);
}

static void
nr_option_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    Pecm30Radio *ports = g_object_get_data (G_OBJECT (modem), PECM30_RADIO_DATA);
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);

    if (!error && !pecm30_radio_nr_option (response))
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                             "NR options differ from the verified factory baseline; refusing to rewrite them");
    if (error) {
        mode_change_finish (task, g_steal_pointer (&error));
        return;
    }
    radio_command (task, ports->network, "+EOPS=0", 60, (GAsyncReadyCallback) automatic_selection_ready);
}

static void
set_current_modes (MMIfaceModem *modem, MMModemMode allowed, MMModemMode preferred,
                    GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    Pecm30Radio *ports;
    g_autoptr(MMBearerList) bearers = NULL;
    g_auto(GStrv) paths = NULL;

    if (preferred != MM_MODEM_MODE_NONE ||
        (allowed != MM_MODEM_MODE_4G && allowed != PECM30_ALL_MODES && allowed != MM_MODEM_MODE_ANY)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                 "Only verified automatic all-RAT and LTE-only modes are supported");
        g_object_unref (task);
        return;
    }
    g_object_get (modem, MM_IFACE_MODEM_BEARER_LIST, &bearers, NULL);
    if (bearers)
        paths = mm_bearer_list_get_paths (bearers);
    if ((paths && paths[0]) || g_file_test ("/sys/module/pecm30_dpmaif", G_FILE_TEST_EXISTS)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "Disconnect and remove guarded data owners before changing radio modes");
        g_object_unref (task);
        return;
    }
    ports = radio_for_task (task);
    if (!ports)
        return;
    if (ports->changing || ports->recovery_pending || ports->recovery_probe_pending) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS, "Radio mode change is in progress");
        g_object_unref (task);
        return;
    }
    ports->changing = TRUE;
    g_task_set_task_data (task, GUINT_TO_POINTER (allowed == MM_MODEM_MODE_4G ? 3 : 22), NULL);
    radio_command (task, ports->network, "+E5GOPT?", 5, (GAsyncReadyCallback) nr_option_ready);
}

static gboolean
set_current_modes_finish (MMIfaceModem *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
home_registration_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    const gchar *response;

    response = mm_base_modem_at_command_full_finish (modem, result, &error);
    if (!response && !error)
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                             "Automatic registration returned no response");
    mode_change_finish (task, g_steal_pointer (&error));
}

static void
register_in_network (MMIfaceModem3gpp *modem, const gchar *operator_id,
                     GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, cancellable, callback, user_data);
    Pecm30Radio *ports;
    g_autoptr(MMBearerList) bearers = NULL;
    g_auto(GStrv) paths = NULL;

    if (g_task_return_error_if_cancelled (task)) {
        g_object_unref (task);
        return;
    }
    if (operator_id && operator_id[0]) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                                 "Only native automatic operator selection is verified");
        g_object_unref (task);
        return;
    }
    g_object_get (modem, MM_IFACE_MODEM_BEARER_LIST, &bearers, NULL);
    if (bearers)
        paths = mm_bearer_list_get_paths (bearers);
    if ((paths && paths[0]) || g_file_test ("/sys/module/pecm30_dpmaif", G_FILE_TEST_EXISTS) ||
        g_file_test ("/sys/class/net/ccmni0", G_FILE_TEST_EXISTS)) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE,
                                 "Remove guarded data owners before automatic registration");
        g_object_unref (task);
        return;
    }
    ports = radio_for_task (task);
    if (!ports)
        return;
    if (ports->changing || ports->recovery_probe_pending) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS,
                                 "Native radio selection is in progress");
        g_object_unref (task);
        return;
    }
    ports->changing = TRUE;
    mm_obj_info (modem, "requesting native automatic registration on network DLCI3");
    mm_base_modem_at_command_full (MM_BASE_MODEM (modem), MM_IFACE_PORT_AT (ports->network),
        "+EOPS=0", 60, FALSE, FALSE, cancellable, (GAsyncReadyCallback) home_registration_ready, task);
}

static gboolean
register_in_network_finish (MMIfaceModem3gpp *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

void
pecm30_radio_3gpp_iface_init (MMIfaceModem3gppInterface *iface)
{
    iface->register_in_network = register_in_network;
    iface->register_in_network_finish = register_in_network_finish;
}

typedef struct {
    gboolean mutating;
    Pecm30Radio *owner;
    gchar *response;
} NativeCommandContext;

static MMIfaceModemInterface *parent_modem_iface;

static void
native_command_context_free (NativeCommandContext *context)
{
    g_free (context->response);
    g_free (context);
}

static void
native_command_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    NativeCommandContext *context = g_task_get_task_data (task);
    Pecm30Radio *ports = g_object_get_data (G_OBJECT (modem), PECM30_RADIO_DATA);
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);

    if (context->mutating && ports == context->owner)
        ports->changing = FALSE;
    if (!response && !error)
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Native command returned no response");
    if (error)
        g_task_return_error (task, g_steal_pointer (&error));
    else {
        context->response = g_strdup (response);
        g_task_return_pointer (task, context->response, NULL);
    }
    g_object_unref (task);
}

static void
parent_command_ready (MMIfaceModem *modem, GAsyncResult *result, GTask *task)
{
    NativeCommandContext *context = g_task_get_task_data (task);
    g_autoptr(GError) error = NULL;
    const gchar *response = parent_modem_iface->command_finish (modem, result, &error);

    if (!response && !error)
        g_set_error_literal (&error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "Parent command returned no response");
    if (error)
        g_task_return_error (task, g_steal_pointer (&error));
    else {
        context->response = g_strdup (response);
        g_task_return_pointer (task, context->response, NULL);
    }
    g_object_unref (task);
}

static void
native_network_command (MMIfaceModem *modem, const gchar *command, guint timeout,
                        GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    NativeCommandContext *context = g_new0 (NativeCommandContext, 1);
    const gchar *value = g_str_has_prefix (command, "AT") ? command + 2 : command;
    Pecm30Radio *ports;
    g_autoptr(MMBearerList) bearers = NULL;
    g_auto(GStrv) paths = NULL;

    g_task_set_task_data (task, context, (GDestroyNotify) native_command_context_free);
    context->mutating = !g_strcmp0 (value, "+COPS=2") || !g_strcmp0 (value, "+EOPS=0");
    if (!context->mutating && g_strcmp0 (value, "+COPS?") &&
        g_strcmp0 (value, "+CEREG?") && g_strcmp0 (value, "+CGATT?")) {
        parent_modem_iface->command (modem, command, timeout, (GAsyncReadyCallback) parent_command_ready, task);
        return;
    }
    ports = radio_for_task (task);
    if (!ports)
        return;
    if (ports->changing || (context->mutating && (ports->recovery_pending || ports->recovery_probe_pending))) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_IN_PROGRESS, "Native radio selection is in progress");
        g_object_unref (task);
        return;
    }
    if (context->mutating) {
        g_object_get (modem, MM_IFACE_MODEM_BEARER_LIST, &bearers, NULL);
        if (bearers)
            paths = mm_bearer_list_get_paths (bearers);
        if ((paths && paths[0]) || g_file_test ("/sys/module/pecm30_dpmaif", G_FILE_TEST_EXISTS) ||
            g_file_test ("/sys/class/net/ccmni0", G_FILE_TEST_EXISTS)) {
            g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE, "Native command conflicts with guarded data owners");
            g_object_unref (task);
            return;
        }
        context->owner = ports;
        ports->changing = TRUE;
    }
    mm_base_modem_at_command_full (MM_BASE_MODEM (modem), MM_IFACE_PORT_AT (ports->network),
        value, MIN (timeout, 60), FALSE, FALSE, NULL, (GAsyncReadyCallback) native_command_ready, task);
}

static const gchar *
native_network_command_finish (MMIfaceModem *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_pointer (G_TASK (result), error);
}

typedef struct {
    MMBaseModem *modem;
    Pecm30Radio *owner;
    gint64 started;
} RecoverySelectionContext;

static void
recovery_context_free (RecoverySelectionContext *context)
{
    g_object_unref (context->modem);
    g_free (context);
}

static void
recovery_ready (MMIfaceModem3gpp *modem, GAsyncResult *result, RecoverySelectionContext *context)
{
    g_autoptr(GError) error = NULL;
    Pecm30Radio *ports = g_object_get_data (G_OBJECT (modem), PECM30_RADIO_DATA);

    if (ports == context->owner)
        ports->recovery_pending = FALSE;
    if (!mm_iface_modem_3gpp_register_in_network_finish (modem, result, &error))
        mm_obj_warn (modem, "Bounded native registration recovery failed: %s", error->message);
    else
        mm_obj_info (modem, "Bounded native registration recovery verified by fresh registration checks");
    recovery_context_free (context);
}

static gboolean
recovery_snapshot (MMBaseModem *modem, Pecm30Radio *ports, gboolean *registered, gboolean *unregistered)
{
    g_autoptr(GObject) skeleton = NULL;
    g_autoptr(GObject) modem_skeleton = NULL;
    g_autoptr(MMBearerList) bearers = NULL;
    g_auto(GStrv) paths = NULL;
    g_autofree gchar *exceptions = NULL;
    MMModem3gppRegistrationState registration;
    MMModemState state;

    *registered = FALSE;
    *unregistered = FALSE;
    g_object_get (modem, MM_IFACE_MODEM_3GPP_DBUS_SKELETON, &skeleton,
                  MM_IFACE_MODEM_DBUS_SKELETON, &modem_skeleton,
                  MM_IFACE_MODEM_BEARER_LIST, &bearers, NULL);
    if (!skeleton || !modem_skeleton)
        return FALSE;
    registration = mm_gdbus_modem3gpp_get_registration_state (MM_GDBUS_MODEM3GPP (skeleton));
    *registered = registration == MM_MODEM_3GPP_REGISTRATION_STATE_HOME ||
                  registration == MM_MODEM_3GPP_REGISTRATION_STATE_ROAMING;
    *unregistered = registration == MM_MODEM_3GPP_REGISTRATION_STATE_IDLE ||
                    registration == MM_MODEM_3GPP_REGISTRATION_STATE_SEARCHING ||
                    registration == MM_MODEM_3GPP_REGISTRATION_STATE_UNKNOWN;
    state = mm_gdbus_modem_get_state (MM_GDBUS_MODEM (modem_skeleton));
    if (bearers)
        paths = mm_bearer_list_get_paths (bearers);
    return (state == MM_MODEM_STATE_ENABLED || state == MM_MODEM_STATE_SEARCHING) &&
        mm_gdbus_modem_get_power_state (MM_GDBUS_MODEM (modem_skeleton)) == MM_MODEM_POWER_STATE_ON &&
        !ports->changing && !(paths && paths[0]) &&
        !g_file_test ("/sys/module/pecm30_dpmaif", G_FILE_TEST_EXISTS) &&
        !g_file_test ("/sys/class/net/ccmni0", G_FILE_TEST_EXISTS) &&
        g_file_get_contents ("/sys/module/pecm30_md_loader/parameters/md_exceptions", &exceptions, NULL, NULL) &&
        !g_strcmp0 (g_strstrip (exceptions), "0");
}

static void
recovery_selection_ready (MMBaseModem *modem, GAsyncResult *result, RecoverySelectionContext *context)
{
    g_autoptr(GError) error = NULL;
    Pecm30Radio *ports = g_object_get_data (G_OBJECT (modem), PECM30_RADIO_DATA);
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    gboolean registered, unregistered, eligible;
    gint64 now = g_get_monotonic_time ();

    if (ports != context->owner) {
        recovery_context_free (context);
        return;
    }
    ports->recovery_probe_pending = FALSE;
    eligible = recovery_snapshot (modem, ports, &registered, &unregistered);
    if (error || now < context->started || now - context->started > 15 * G_USEC_PER_SEC ||
        !pecm30_radio_recovery_automatic (response))
        eligible = FALSE;
    if (!process_recovery_step (ports, now, registered, unregistered, eligible)) {
        recovery_context_free (context);
        return;
    }
    ports->recovery_pending = TRUE;
    mm_obj_info (modem, "Starting bounded native registration recovery %u/3", ports->recovery.attempts);
    mm_iface_modem_3gpp_register_in_network (MM_IFACE_MODEM_3GPP (modem), NULL, TRUE, 90,
        (GAsyncReadyCallback) recovery_ready, context);
}

void
pecm30_radio_recovery_check (MMBaseModem *modem)
{
    Pecm30Radio *ports = g_object_get_data (G_OBJECT (modem), PECM30_RADIO_DATA);
    RecoverySelectionContext *context;
    gboolean registered, unregistered, eligible;
    gint64 now;

    if (!ports || ports->recovery_pending || ports->recovery_probe_pending)
        return;
    eligible = recovery_snapshot (modem, ports, &registered, &unregistered);
    now = g_get_monotonic_time ();
    if (!process_recovery_due (ports, now, registered, unregistered, eligible))
        return;
    context = g_new0 (RecoverySelectionContext, 1);
    context->modem = g_object_ref (modem);
    context->owner = ports;
    context->started = now;
    ports->recovery_probe_pending = TRUE;
    mm_base_modem_at_command_full (modem, MM_IFACE_PORT_AT (ports->network), "+COPS?", 5,
        FALSE, FALSE, NULL, (GAsyncReadyCallback) recovery_selection_ready, context);
}

static void
signal_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);
    gint rsrp;

    if (error)
        g_task_return_error (task, g_steal_pointer (&error));
    else if (!pecm30_radio_rsrp (response,
              mm_iface_modem_get_access_technologies (MM_IFACE_MODEM (modem)) & MM_MODEM_ACCESS_TECHNOLOGY_5GNR,
              &rsrp))
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "No valid LTE/NR RSRP in CESQ");
    else
        g_task_return_int (task, MM_RSRP_TO_QUALITY (rsrp));
    g_object_unref (task);
}

static void
load_signal_quality (MMIfaceModem *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    Pecm30Radio *ports = radio_for_task (task);

    if (ports)
        radio_command (task, ports->network, "+CESQ", 5, (GAsyncReadyCallback) signal_ready);
}

static guint
load_signal_quality_finish (MMIfaceModem *modem, GAsyncResult *result, GError **error)
{
    gint quality = g_task_propagate_int (G_TASK (result), error);

    return quality < 0 ? 0 : quality;
}

void
pecm30_radio_iface_init (MMIfaceModemInterface *iface)
{
    parent_modem_iface = g_type_interface_peek_parent (iface);
    iface->command = native_network_command;
    iface->command_finish = native_network_command_finish;
    iface->load_supported_modes = load_supported_modes;
    iface->load_supported_modes_finish = load_supported_modes_finish;
    iface->load_current_modes = load_current_modes;
    iface->load_current_modes_finish = load_current_modes_finish;
    iface->set_current_modes = set_current_modes;
    iface->set_current_modes_finish = set_current_modes_finish;
    iface->load_signal_quality = load_signal_quality;
    iface->load_signal_quality_finish = load_signal_quality_finish;
}

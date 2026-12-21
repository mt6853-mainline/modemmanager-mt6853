#include <config.h>
#include "mm-apn-pecm30.h"
#include "mm-base-modem-at.h"
#include "mm-iface-modem-3gpp.h"
#include "mm-errors-types.h"
#include "pecm30-apn-lease.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    MMBaseModem *modem;
    guint64 generation;
    Pecm30ApnProfile profile;
    guint step;
    guint prepared_mask;
    gboolean pending;
    gboolean faulted;
    gboolean lock_uncertain;
    gchar *binding;
    Pecm30ApnLease *lease;
    GTask *task;
    GError *failure;
} Pecm30Apn;

typedef struct {
    MMBaseModem *modem;
    guint64 generation;
    guint step;
} ApnCommand;

typedef struct {
    MMPort *port;
    guint64 generation;
    gchar *binding;
} ApnReceipt;

static guint64 apn_generation;

static Pecm30Apn *
apn_get (MMBaseModem *modem)
{
    return g_object_get_data (G_OBJECT (modem), "pecm30-apn");
}

static gboolean
apn_error (GError **error, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, message);
    return FALSE;
}

static gboolean
apn_nv_readonly (GError **error)
{
    static const gchar *names[] = { "nvram", "nvdata", "nvcfg", "protect1", "protect2" };
    static const guint64 sizes[] = { 67108864, 67108864, 33554432, 8388608, 8388608 };
    dev_t devices[G_N_ELEMENTS (names)];

    for (guint index = 0; index < G_N_ELEMENTS (names); index++) {
        g_autofree gchar *path = g_build_filename ("/dev/disk/by-partlabel", names[index], NULL);
        struct stat metadata;
        guint64 size = 0;
        int readonly = 0;
        int descriptor = open (path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        gboolean valid;

        if (descriptor < 0)
            return apn_error (error, "Cannot inspect original NV block protection before APN configuration");
        valid = !fstat (descriptor, &metadata) && S_ISBLK (metadata.st_mode) &&
                metadata.st_uid == 0 && !(metadata.st_mode & 0002) &&
                !ioctl (descriptor, BLKGETSIZE64, &size) && size == sizes[index] &&
                !ioctl (descriptor, BLKROGET, &readonly) && readonly == 1;
        close (descriptor);
        if (!valid)
            return apn_error (error, "Original NV partitions must remain physically read-only; APN setup cannot repair protection");
        for (guint previous = 0; previous < index; previous++)
            if (devices[previous] == metadata.st_rdev)
                return apn_error (error, "Original NV partition labels alias the same device");
        devices[index] = metadata.st_rdev;
    }
    return TRUE;
}

static gboolean
apn_network_ready (MMBaseModem *modem, GError **error)
{
    g_autoptr(GObject) network = NULL;
    g_autofree gchar *operator_code = NULL;
    guint registration = MM_MODEM_3GPP_REGISTRATION_STATE_UNKNOWN;
    guint packet = MM_MODEM_3GPP_PACKET_SERVICE_STATE_UNKNOWN;

    g_object_get (modem, MM_IFACE_MODEM_3GPP_DBUS_SKELETON, &network, NULL);
    if (!network)
        return apn_error (error, "APN preparation requires the current 3GPP identity");
    g_object_get (network, "operator-code", &operator_code, "registration-state", &registration,
                  "packet-service-state", &packet, NULL);
    if (g_strcmp0 (operator_code, "46000") || registration != MM_MODEM_3GPP_REGISTRATION_STATE_HOME ||
        packet != MM_MODEM_3GPP_PACKET_SERVICE_STATE_ATTACHED) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
            "Only the captured home-registered 46000 IMS/default profiles are supported; no guessed carrier fallback");
        return FALSE;
    }
    return TRUE;
}

static gboolean
apn_receipt_valid (Pecm30Apn *apn, ApnReceipt *receipt, GError **error)
{
    if (!apn || !receipt || apn->generation != receipt->generation ||
        mm_base_modem_peek_port (apn->modem, "gsmtty1") != receipt->port) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED,
            "Original APN owner or DLCI1 changed; receipt is not transferable");
        return FALSE;
    }
    return TRUE;
}

static void
apn_receipt_free (ApnReceipt *receipt)
{
    g_object_unref (receipt->port);
    g_free (receipt->binding);
    g_free (receipt);
}

static gboolean
apn_validate (Pecm30Apn *apn, GError **error)
{
    g_autofree gchar *binding = pecm30_apn_binding_load (error);

    if (!binding)
        return FALSE;
    if (g_strcmp0 (binding, apn->binding))
        return apn_error (error, "APN physical owner generation changed");
    if (apn->task && !apn_receipt_valid (apn, g_task_get_task_data (apn->task), error))
        return FALSE;
    return apn_network_ready (apn->modem, error) && apn_nv_readonly (error) &&
           (!apn->lease || pecm30_apn_lease_validate (apn->lease, binding, error));
}

static void
apn_complete (Pecm30Apn *apn, const GError *error)
{
    GTask *task = g_steal_pointer (&apn->task);

    if (!task)
        return;
    if (error)
        g_task_return_error (task, g_error_copy (error));
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
apn_fault (Pecm30Apn *apn, const GError *error)
{
    apn->faulted = TRUE;
    apn->lock_uncertain = TRUE;
    if (!apn->failure)
        apn->failure = g_error_copy (error);
    apn_complete (apn, error);
}

static void
apn_free (Pecm30Apn *apn)
{
    g_autoptr(GError) error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
        "APN owner disposed; no modem lock or configuration cleanup is inferred");

    apn_complete (apn, error);
    pecm30_apn_lease_free (apn->lease);
    g_free (apn->binding);
    g_clear_error (&apn->failure);
    g_free (apn);
}

static void apn_send (Pecm30Apn *apn);

static void
apn_command_ready (MMBaseModem *modem, GAsyncResult *result, ApnCommand *context)
{
    Pecm30Apn *apn = apn_get (modem);
    g_autoptr(GError) error = NULL;
    const gchar *response = mm_base_modem_at_command_full_finish (modem, result, &error);

    if (!apn || apn->generation != context->generation)
        goto finished;
    apn->pending = FALSE;
    if (apn->faulted)
        goto finished;
    if (!response) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "APN command returned no usable result");
        apn_fault (apn, error);
        goto finished;
    }
    if (context->step != apn->step || !apn_validate (apn, &error) ||
        !pecm30_apn_empty_result (response)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "Unexpected APN completion or rejected parameter report; no blind unlock or retry");
        apn_fault (apn, error);
        goto finished;
    }
    if (!pecm30_apn_lease_mark_busy (apn->lease, apn->binding, FALSE, &error)) {
        apn_fault (apn, error);
        goto finished;
    }
    apn->step++;
    if (pecm30_apn_command (apn->profile, apn->step)) {
        apn_send (apn);
        goto finished;
    }
    if (!pecm30_apn_lease_remove (apn->lease, apn->binding, &error)) {
        apn_fault (apn, error);
        goto finished;
    }
    pecm30_apn_lease_free (g_steal_pointer (&apn->lease));
    g_clear_pointer (&apn->binding, g_free);
    apn->lock_uncertain = FALSE;
    apn->prepared_mask |= 1u << apn->profile;
    apn_complete (apn, NULL);
finished:
    g_object_unref (context->modem);
    g_free (context);
}

static void
apn_send (Pecm30Apn *apn)
{
    ApnReceipt *receipt = g_task_get_task_data (apn->task);
    const gchar *command = pecm30_apn_command (apn->profile, apn->step);
    g_autoptr(GError) error = NULL;
    ApnCommand *context;

    if (!command) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED,
            "Original APN channel DLCI1 is unavailable or transaction phase is invalid; no fallback");
        apn_fault (apn, error);
        return;
    }
    if (!apn_validate (apn, &error) ||
        !pecm30_apn_lease_mark_busy (apn->lease, apn->binding, TRUE, &error)) {
        apn_fault (apn, error);
        return;
    }
    context = g_new0 (ApnCommand, 1);
    context->modem = g_object_ref (apn->modem);
    context->generation = apn->generation;
    context->step = apn->step;
    apn->pending = apn->lock_uncertain = TRUE;
    mm_base_modem_at_command_full (apn->modem, MM_IFACE_PORT_AT (receipt->port), command, 8,
        FALSE, FALSE, NULL, (GAsyncReadyCallback) apn_command_ready, context);
}

void
pecm30_apn_setup (MMBaseModem *modem)
{
    Pecm30Apn *apn;

    if (apn_get (modem))
        return;
    apn = g_new0 (Pecm30Apn, 1);
    apn->modem = modem;
    apn->generation = ++apn_generation;
    g_object_set_data_full (G_OBJECT (modem), "pecm30-apn", apn, (GDestroyNotify) apn_free);
}

void
pecm30_apn_dispose (MMBaseModem *modem)
{
    g_object_set_data (G_OBJECT (modem), "pecm30-apn", NULL);
}

void
pecm30_apn_abort (MMBaseModem *modem, const GError *error)
{
    Pecm30Apn *apn = apn_get (modem);

    if (apn && (apn->task || apn->lease || apn->pending))
        apn_fault (apn, error);
}

void
pecm30_apn_prepare (MMBaseModem *modem, Pecm30ApnProfile profile,
                    GAsyncReadyCallback callback, gpointer user_data)
{
    Pecm30Apn *apn = apn_get (modem);
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *transaction = NULL;

    if (!apn || apn->faulted || apn->pending || apn->task || apn->lease) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING,
            "APN table owner is absent, active or uncertain; no replay");
        g_object_unref (task);
        return;
    }
    if (!pecm30_apn_command (profile, 0)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Unknown APN profile");
        g_object_unref (task);
        return;
    }
    apn->binding = pecm30_apn_binding_load (&error);
    if (!apn->binding || !apn_validate (apn, &error))
        goto refused;
    {
        MMPort *port = mm_base_modem_peek_port (modem, "gsmtty1");
        ApnReceipt *receipt;

        if (!port || !MM_IS_PORT_SERIAL_AT (port)) {
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CLOSED, "Original APN channel DLCI1 is required");
            goto refused;
        }
        receipt = g_new0 (ApnReceipt, 1);
        receipt->port = g_object_ref (port);
        receipt->generation = apn->generation;
        receipt->binding = g_strdup (apn->binding);
        g_task_set_task_data (task, receipt, (GDestroyNotify) apn_receipt_free);
    }
    apn->lease = pecm30_apn_lease_open (apn->binding, 1, &error);
    if (!apn->lease)
        goto refused;
    if (pecm30_apn_lease_existing (apn->lease)) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_EXISTS,
            "Prior APN transaction has no proved unlock; refusing adoption or reset");
        apn->task = task;
        apn_fault (apn, error);
        return;
    }
    transaction = g_uuid_string_random ();
    if (!pecm30_apn_lease_prepare (apn->lease, profile, transaction, &error))
        goto refused;
    apn->task = task;
    apn->profile = profile;
    apn->step = 0;
    if (!pecm30_apn_lease_claim (apn->lease, apn->binding, &error)) {
        apn_fault (apn, error);
        return;
    }
    apn_send (apn);
    return;
refused:
    pecm30_apn_lease_free (g_steal_pointer (&apn->lease));
    g_clear_pointer (&apn->binding, g_free);
    if (!error)
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "APN prerequisite failed without a usable result");
    g_task_return_error (task, g_steal_pointer (&error));
    g_object_unref (task);
}

gboolean
pecm30_apn_prepare_finish (MMBaseModem *modem, GAsyncResult *result, GError **error)
{
    g_return_val_if_fail (g_task_is_valid (result, modem), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error) &&
           apn_receipt_valid (apn_get (modem), g_task_get_task_data (G_TASK (result)), error);
}

gchar *
pecm30_apn_prepare_finish_binding (MMBaseModem *modem, GAsyncResult *result, GError **error)
{
    ApnReceipt *receipt;

    if (!pecm30_apn_prepare_finish (modem, result, error))
        return NULL;
    receipt = g_task_get_task_data (G_TASK (result));
    return g_strdup (receipt->binding);
}

gboolean
pecm30_apn_quiet (MMBaseModem *modem, GError **error)
{
    Pecm30Apn *apn = apn_get (modem);

    if (!apn || apn->faulted || apn->pending || apn->task || apn->lease || apn->lock_uncertain)
        return apn_error (error, "APN table unlock is not proved for the current owner");
    if (pecm30_apn_intent_pending (error)) {
        if (!error || !*error)
            apn_error (error, "An unowned APN intent prevents modem shutdown; no unlock is inferred");
        return FALSE;
    }
    return TRUE;
}

GVariant *
pecm30_apn_snapshot (MMBaseModem *modem)
{
    Pecm30Apn *apn = apn_get (modem);
    GVariantBuilder status;

    if (!apn)
        return NULL;
    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&status, "{sv}", "generation", g_variant_new_uint64 (apn->generation));
    g_variant_builder_add (&status, "{sv}", "pending", g_variant_new_boolean (apn->pending || apn->task));
    g_variant_builder_add (&status, "{sv}", "faulted", g_variant_new_boolean (apn->faulted));
    g_variant_builder_add (&status, "{sv}", "lock-uncertain", g_variant_new_boolean (apn->lock_uncertain));
    g_variant_builder_add (&status, "{sv}", "prepared-mask", g_variant_new_uint32 (apn->prepared_mask));
    g_variant_builder_add (&status, "{sv}", "durable-intent", g_variant_new_boolean (apn->lease && pecm30_apn_lease_existing (apn->lease)));
    if (apn->failure)
        g_variant_builder_add (&status, "{sv}", "failure", g_variant_new_string (apn->failure->message));
    return g_variant_ref_sink (g_variant_builder_end (&status));
}

static MMBaseModemClass *ims_parent_modem_class;

static void
ims_disable_release (gpointer modem)
{
    g_object_set_data (G_OBJECT (modem), "pecm30-disable-pending", NULL);
    g_object_unref (modem);
}

static void
ims_parent_modem_disabled (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;

    if (!ims_parent_modem_class->disable_finish (modem, result, &error)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Parent modem shutdown returned no result after IMS cleanup");
        g_task_return_error (task, g_steal_pointer (&error));
    } else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
ims_before_modem_disable_ready (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;

    if (!pecm30_ims_control_operation_finish (modem, result, &error)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS shutdown returned no proof; registration ownership retained");
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    if (!pecm30_sms_submit_quiet (modem) || pecm30_ims_control_needs_stop (modem)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING,
                                 "Modem ownership changed after IMS cleanup; parent disable must wait");
        g_object_unref (task);
        return;
    }
    ims_parent_modem_class->disable (modem, g_task_get_cancellable (task),
        (GAsyncReadyCallback) ims_parent_modem_disabled, task);
}

static void
disable_with_ims (MMBaseModem *modem, GCancellable *cancellable,
                  GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, cancellable, callback, user_data);

    g_task_set_check_cancellable (task, FALSE);
    if (g_task_return_error_if_cancelled (task)) {
        g_object_unref (task);
        return;
    }
    if (!ims_parent_modem_class || !ims_parent_modem_class->disable || !ims_parent_modem_class->disable_finish) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Parent modem disable operation is unavailable");
        g_object_unref (task);
        return;
    }
    if (!pecm30_sms_submit_quiet (modem) || g_object_get_data (G_OBJECT (modem), "pecm30-disable-pending")) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING, "DLCI5 submission is active or uncertain; parent disable must wait");
        g_object_unref (task);
        return;
    }
    g_object_set_data (G_OBJECT (modem), "pecm30-disable-pending", GINT_TO_POINTER (1));
    g_task_set_task_data (task, g_object_ref (modem), ims_disable_release);
    if (!pecm30_ims_control_needs_stop (modem)) {
        ims_parent_modem_class->disable (modem, cancellable, (GAsyncReadyCallback) ims_parent_modem_disabled, task);
        return;
    }
    pecm30_ims_control_stop (modem, (GAsyncReadyCallback) ims_before_modem_disable_ready, task);
}

static gboolean
disable_with_ims_finish (MMBaseModem *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

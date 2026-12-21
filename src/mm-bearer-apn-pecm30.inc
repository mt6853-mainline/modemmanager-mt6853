static void start_data_worker (MMBearerPecm30 *self);

static gboolean
data_binding_valid (MMBearerPecm30 *self)
{
    g_autofree gchar *binding = pecm30_apn_binding_load (NULL);

    return self->apn_binding && binding && !g_strcmp0 (binding, self->apn_binding);
}

static void
data_apn_ready (MMBaseModem *modem, GAsyncResult *result, MMBearerPecm30 *self)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *binding = pecm30_apn_prepare_finish_binding (modem, result, &error);

    self->apn_preparing = FALSE;
    if (self->disposed)
        goto finished;
    if (!binding) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Shared default APN preparation returned no binding proof");
        self->finished = TRUE;
        clear_cancellable (self);
        if (self->connect_task) {
            g_task_return_error (self->connect_task, g_error_copy (error));
            g_clear_object (&self->connect_task);
        }
        if (self->disconnect_task) {
            g_task_return_error (self->disconnect_task, g_error_copy (error));
            g_clear_object (&self->disconnect_task);
        }
        goto finished;
    }
    self->apn_binding = g_steal_pointer (&binding);
    if (!data_binding_valid (self) || !pecm30_ims_data_available (self->modem)) {
        worker_failed (self, "Modem incarnation or IMS ownership changed after default APN preparation; no worker started");
        goto finished;
    }
    if (self->apn_cancelled || (self->connect_cancellable &&
                              g_cancellable_is_cancelled (self->connect_cancellable))) {
        clear_cancellable (self);
        self->finished = TRUE;
        if (self->connect_task) {
            g_task_return_new_error (self->connect_task, MM_CORE_ERROR, MM_CORE_ERROR_CANCELLED,
                                     "Connection cancelled after shared APN unlock; no PDP/DMA was started");
            g_clear_object (&self->connect_task);
        }
        if (self->disconnect_task) {
            g_task_return_boolean (self->disconnect_task, TRUE);
            g_clear_object (&self->disconnect_task);
        }
        g_clear_pointer (&self->apn_binding, g_free);
        goto finished;
    }
    start_data_worker (self);
finished:
    g_object_unref (self);
}

static void
connect_bearer (MMBaseBearer *bearer, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
    MMBearerPecm30 *self = (MMBearerPecm30 *) bearer;
    GTask *task = g_task_new (self, NULL, callback, user_data);

    if (self->disposed || self->used || self->worker || self->connect_task || self->disconnect_task || self->apn_preparing) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING,
                                 "Native bearer already active, single-use or preparing; existing tasks are unchanged");
        g_object_unref (task);
        return;
    }
    if (cancellable && g_cancellable_is_cancelled (cancellable)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Connection cancelled before APN preparation");
        g_object_unref (task);
        return;
    }
    if (!pecm30_ims_data_available (self->modem)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING,
                                 "IMS or a native data owner prevents default APN preparation");
        g_object_unref (task);
        return;
    }
    self->connect_task = task;
    self->finished = self->apn_cancelled = FALSE;
    self->apn_preparing = TRUE;
    g_clear_pointer (&self->apn_binding, g_free);
    if (cancellable) {
        self->connect_cancellable = g_object_ref (cancellable);
        self->cancel_id = g_signal_connect (cancellable, "cancelled", G_CALLBACK (connect_cancelled), self);
    }
    pecm30_apn_prepare (self->modem, PECM30_APN_DEFAULT,
                        (GAsyncReadyCallback) data_apn_ready, g_object_ref (self));
}

static void
disconnect_bearer (MMBaseBearer *bearer, GAsyncReadyCallback callback, gpointer user_data)
{
    MMBearerPecm30 *self = (MMBearerPecm30 *) bearer;
    GTask *task = g_task_new (self, NULL, callback, user_data);

    if (self->disposed || self->disconnect_task) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING, "Native bearer is disposed or already stopping");
        g_object_unref (task);
        return;
    }
    self->disconnect_task = task;
    if (self->apn_preparing) {
        self->apn_cancelled = TRUE;
        return;
    }
    if (!self->worker || self->finished) {
        worker_failed (self, "No healthy owned bearer worker can confirm PDP/DMA teardown");
        return;
    }
    send_line (self, "DISCONNECT");
}

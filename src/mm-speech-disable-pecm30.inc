static gboolean
disable_with_speech_finish (MMBaseModem *modem, GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
speech_parent_disabled (MMBaseModem *modem, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;

    if (!disable_with_ims_finish (modem, result, &error)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Parent modem disable did not complete");
        g_task_return_error (task, g_steal_pointer (&error));
    } else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
speech_before_disable_ready (MMIfaceModemVoice *modem, GAsyncResult *result, GTask *task)
{
    g_autoptr(GError) error = NULL;
    GCancellable *cancellable = g_task_get_cancellable (task);

    if (!pecm30_mm_speech_cleanup_audio_finish (modem, result, &error)) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Speech cleanup did not complete");
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    if (cancellable && g_cancellable_is_cancelled (cancellable)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
            "Modem disable cancelled after speech cleanup; no radio command was started");
        g_object_unref (task);
        return;
    }
    disable_with_ims (MM_BASE_MODEM (modem), cancellable, (GAsyncReadyCallback) speech_parent_disabled, task);
}

static void
disable_with_speech (MMBaseModem *modem, GCancellable *cancellable,
                     GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new (modem, cancellable, callback, user_data);
    g_autoptr(GError) error = NULL;
    Pecm30SpeechStartGuard *guard;

    g_task_set_check_cancellable (task, FALSE);
    if (cancellable && g_cancellable_is_cancelled (cancellable)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Modem disable was already cancelled");
        g_object_unref (task);
        return;
    }
    guard = pecm30_speech_lifecycle_acquire_start_guard (G_OBJECT (modem), &error);
    if (!guard) {
        g_task_return_error (task, g_steal_pointer (&error));
        g_object_unref (task);
        return;
    }
    g_task_set_task_data (task, guard, (GDestroyNotify) pecm30_speech_lifecycle_start_guard_free);
    pecm30_mm_speech_cleanup_audio (MM_IFACE_MODEM_VOICE (modem), (GAsyncReadyCallback) speech_before_disable_ready, task);
}

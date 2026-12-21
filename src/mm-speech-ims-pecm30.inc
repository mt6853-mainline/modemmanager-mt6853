typedef struct {
    ImsControlContext *owner;
    gboolean recovery;
} ImsSpeechStop;

static void
ims_control_speech_release (ImsControl *control)
{
    pecm30_speech_lifecycle_start_guard_free (g_steal_pointer (&control->speech_guard));
    control->speech_clean = FALSE;
}

static void
ims_control_speech_stopped (MMIfaceModemVoice *modem, GAsyncResult *result, ImsSpeechStop *stop)
{
    ImsControl *control = ims_control_context_get (stop->owner);
    g_autoptr(GError) error = NULL;
    gboolean success = pecm30_mm_speech_cleanup_audio_finish (modem, result, &error);

    if (!control)
        goto finished;
    control->speech_pending = FALSE;
    if (control->mode == IMS_CONTROL_FAULTED)
        goto finished;
    if (!success || (control->binding && !ims_control_validate (control, &error))) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS shutdown lacks current speech stop proof");
        ims_control_fault (control, error);
        goto finished;
    }
    control->speech_clean = TRUE;
    if (stop->recovery)
        ims_control_send (control, IMS_COMMAND_RECOVERY_BASELINE);
    else
        ims_control_begin_stop (control);
finished:
    ims_control_context_free (stop->owner);
    g_free (stop);
}

static gboolean
ims_control_speech_prepare (ImsControl *control, gboolean recovery)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) status = NULL;
    gboolean attached = FALSE;
    ImsSpeechStop *stop;

    if (control->mode == IMS_CONTROL_FAULTED)
        return FALSE;
    if (!control->speech_guard) {
        control->speech_guard = pecm30_speech_lifecycle_acquire_start_guard (G_OBJECT (control->modem), &error);
        if (!control->speech_guard) {
            if (!error)
                error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "IMS shutdown cannot inhibit speech setup");
            ims_control_fault (control, error);
            return FALSE;
        }
    }
    if (control->speech_clean)
        return TRUE;
    if (control->speech_pending)
        return FALSE;
    status = pecm30_mm_speech_snapshot (control->modem);
    if (!status || !g_variant_lookup (status, "backend-attached", "b", &attached)) {
        error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "IMS shutdown has no speech ownership observation");
        ims_control_fault (control, error);
        return FALSE;
    }
    if (!attached) {
        control->speech_clean = TRUE;
        return TRUE;
    }
    stop = g_new0 (ImsSpeechStop, 1);
    stop->owner = ims_control_context_new (control);
    stop->recovery = recovery;
    control->speech_pending = TRUE;
    pecm30_mm_speech_cleanup_audio (MM_IFACE_MODEM_VOICE (control->modem),
        (GAsyncReadyCallback) ims_control_speech_stopped, stop);
    return FALSE;
}

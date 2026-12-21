static MMIfaceModemVoiceInterface *pecm30_voice_parent;

typedef struct {
    Pecm30VoiceHint hint;
    MMBaseCall *outgoing;
    gboolean conflict;
} Pecm30VoiceBinding;

typedef struct {
    MMBaseCall *call;
    gulong number_watch;
    gboolean conflict;
} Pecm30VoiceCandidate;

typedef struct {
    Pecm30VoiceCalls calls;
    Pecm30VoiceCandidate candidates[G_N_ELEMENTS (((Pecm30VoiceCalls *) NULL)->slots)];
} Pecm30VoiceEarly;

static void
pecm30_voice_match (MMBaseCall *call, gpointer user_data)
{
    Pecm30VoiceBinding *binding = user_data;
    MMCallState state = mm_base_call_get_state (call);

    if (state == MM_CALL_STATE_TERMINATED)
        return;
    if (mm_base_call_get_index (call) == binding->hint.index)
        binding->conflict = TRUE;
    if (!mm_base_call_get_index (call) && mm_base_call_get_direction (call) == MM_CALL_DIRECTION_OUTGOING &&
        state == MM_CALL_STATE_DIALING && !g_strcmp0 (mm_base_call_get_number (call), binding->hint.number)) {
        if (binding->outgoing)
            binding->conflict = TRUE;
        binding->outgoing = call;
    }
}

static MMBaseCall *
pecm30_voice_lookup (MMBroadbandModemPecm30 *self, Pecm30VoiceBinding *binding)
{
    MMCallList *list = NULL;

    g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &list, NULL);
    if (!list)
        return NULL;
    mm_call_list_foreach (list, pecm30_voice_match, binding);
    g_object_unref (list);
    return binding->conflict ? NULL : binding->outgoing;
}

static void
pecm30_voice_candidate_clear (Pecm30VoiceCandidate *candidate)
{
    if (candidate->call) {
        g_signal_handler_disconnect (candidate->call, candidate->number_watch);
        g_clear_weak_pointer (&candidate->call);
    }
    *candidate = (Pecm30VoiceCandidate) { 0 };
}

static void
pecm30_voice_early_free (Pecm30VoiceEarly *early)
{
    for (guint index = 0; index < G_N_ELEMENTS (early->candidates); index++)
        pecm30_voice_candidate_clear (&early->candidates[index]);
    g_free (early);
}

static void
pecm30_voice_number_changed (MMBaseCall *call, GParamSpec *property, Pecm30VoiceCandidate *candidate)
{
    candidate->conflict = TRUE;
}

static void
pecm30_voice_early_event (MMBroadbandModemPecm30 *self, Pecm30VoiceEarly *early, guint64 epoch, const gchar *wire)
{
    Pecm30VoiceBinding binding = { 0 };
    guint64 previous = early->calls.epoch;
    Pecm30VoiceCandidate *candidate;
    MMBaseCall *call;

    pecm30_voice_event_hint (&early->calls, epoch, wire, g_get_monotonic_time (), &binding.hint);
    for (guint index = 0; index < G_N_ELEMENTS (early->candidates); index++) {
        if (previous != early->calls.epoch || early->calls.slots[index].direction != MM_CALL_DIRECTION_OUTGOING)
            pecm30_voice_candidate_clear (&early->candidates[index]);
    }
    if (!binding.hint.index)
        return;
    candidate = &early->candidates[binding.hint.index - 1];
    call = pecm30_voice_lookup (self, &binding);
    if (candidate->number_watch) {
        if (candidate->call != call)
            candidate->conflict = TRUE;
        return;
    }
    if (!call)
        return;
    for (guint index = 0; index < G_N_ELEMENTS (early->candidates); index++) {
        if (early->candidates[index].call == call)
            candidate->conflict = early->candidates[index].conflict = TRUE;
    }
    g_set_weak_pointer (&candidate->call, call);
    candidate->number_watch = g_signal_connect (call, "notify::number", G_CALLBACK (pecm30_voice_number_changed), candidate);
}

static void
pecm30_voice_early_commit (MMBroadbandModemPecm30 *self, Pecm30VoiceEarly *early)
{
    for (guint index = 0; index < G_N_ELEMENTS (early->candidates); index++) {
        Pecm30VoiceCandidate *candidate = &early->candidates[index];
        Pecm30VoiceBinding binding = { 0 };
        const gchar *number;

        if (!candidate->call || candidate->conflict)
            continue;
        number = mm_base_call_get_number (candidate->call);
        if (!number || !*number || g_strlcpy (binding.hint.number, number, sizeof (binding.hint.number)) >= sizeof (binding.hint.number))
            continue;
        binding.hint.index = index + 1;
        if (pecm30_voice_lookup (self, &binding) && binding.outgoing == candidate->call)
            mm_base_call_set_index (candidate->call, binding.hint.index);
    }
}

static guint64
pecm30_voice_sync (MMBroadbandModemPecm30 *self)
{
    guint64 epoch = self->voice_reporting_enabled && self->clcc_supported ?
        pecm30_ims_control_voice_epoch (MM_BASE_MODEM (self), NULL) : 0;

    if (self->ims_calls.epoch != epoch)
        pecm30_voice_reset (&self->ims_calls, epoch);
    return epoch;
}

static void
pecm30_voice_poll_ready (MMIfaceModemVoice *modem, GAsyncResult *result, GTask *task)
{
    g_task_return_pointer (task, g_object_ref (result), g_object_unref);
    g_object_unref (task);
}

static void
pecm30_voice_poll (MMIfaceModemVoice *modem, GAsyncReadyCallback callback, gpointer user_data)
{
    MMBroadbandModemPecm30 *self = (MMBroadbandModemPecm30 *) modem;
    GTask *task = g_task_new (modem, NULL, callback, user_data);
    guint64 *revision = g_new (guint64, 1);

    pecm30_voice_sync (self);
    *revision = self->ims_calls.revision;
    g_task_set_task_data (task, revision, g_free);
    pecm30_voice_parent->load_call_list (modem, (GAsyncReadyCallback) pecm30_voice_poll_ready, task);
}

typedef struct {
    GList *reports;
    GList *fallback;
    guint unowned;
    gboolean dialing;
    gboolean conflict;
} Pecm30VoiceMerge;

static gboolean
pecm30_voice_parent_has_number (Pecm30VoiceMerge *merge, const gchar *number)
{
    if (!number || !*number)
        return FALSE;
    for (GList *entry = merge->reports; entry != merge->fallback; entry = entry->next) {
        const MMCallInfo *report = entry->data;

        if (report->direction == MM_CALL_DIRECTION_OUTGOING && !g_strcmp0 (report->number, number))
            return TRUE;
    }
    return FALSE;
}

static void
pecm30_voice_check_fallback (MMBaseCall *call, gpointer user_data)
{
    Pecm30VoiceMerge *merge = user_data;
    MMCallState state = mm_base_call_get_state (call);
    MMCallDirection direction = mm_base_call_get_direction (call);
    guint index = mm_base_call_get_index (call);

    if (merge->conflict || state == MM_CALL_STATE_TERMINATED)
        return;
    if (!index && direction == MM_CALL_DIRECTION_OUTGOING && state == MM_CALL_STATE_DIALING &&
        !pecm30_voice_parent_has_number (merge, mm_base_call_get_number (call)))
        merge->dialing = TRUE;
    for (GList *entry = merge->fallback; entry; entry = entry->next) {
        const MMCallInfo *report = entry->data;

        if ((index == report->index && direction != report->direction) ||
            (!index && direction == MM_CALL_DIRECTION_OUTGOING &&
             direction == report->direction && state == report->state)) {
            merge->conflict = TRUE;
            return;
        }
        if (index == report->index)
            merge->unowned &= ~(1u << (report->index - 1));
    }
}

static gboolean
pecm30_voice_poll_finish (MMIfaceModemVoice *modem, GAsyncResult *result, GList **list, GError **error)
{
    MMBroadbandModemPecm30 *self = (MMBroadbandModemPecm30 *) modem;
    guint64 *revision = g_task_get_task_data (G_TASK (result));
    g_autoptr(GObject) inner = g_task_propagate_pointer (G_TASK (result), error);
    guint64 epoch;
    GList *parent_tail;
    Pecm30VoiceMerge merge = { 0 };

    if (!inner)
        return FALSE;
    epoch = pecm30_voice_sync (self);
    if (*revision != self->ims_calls.revision) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Superseded voice call list snapshot");
        return FALSE;
    }
    if (!pecm30_voice_parent->load_call_list_finish (modem, G_ASYNC_RESULT (inner), list, error)) {
        /* This firmware answers AT+CLCC with a bare ERROR while an IMS call is up; the calls
         * it refuses to list are the ones already tracked from +ECPI. */
        if (!epoch || !pecm30_voice_live (&self->ims_calls) || !error || !*error ||
            (*error)->domain != MM_MOBILE_EQUIPMENT_ERROR)
            return FALSE;
        g_clear_error (error);
        *list = NULL;
    }
    parent_tail = g_list_last (*list);
    pecm30_voice_merge (&self->ims_calls, epoch, list);
    merge.fallback = parent_tail ? parent_tail->next : *list;
    if (merge.fallback) {
        g_autoptr(MMCallList) current = NULL;

        merge.reports = *list;
        for (GList *entry = merge.fallback; entry; entry = entry->next) {
            const MMCallInfo *report = entry->data;

            if (report->direction == MM_CALL_DIRECTION_OUTGOING)
                merge.unowned |= 1u << (report->index - 1);
        }
        g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &current, NULL);
        if (current)
            mm_call_list_foreach (current, pecm30_voice_check_fallback, &merge);
        if (!current || merge.conflict || (merge.dialing && merge.unowned)) {
            mm_3gpp_call_info_list_free (*list);
            *list = NULL;
            g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_BUSY, "Unresolved IMS call list identity");
            return FALSE;
        }
    }
    return TRUE;
}

static gboolean
pecm30_voice_observe (MMBroadbandModemPecm30 *self, MMPortSerialAt *port, GMatchInfo *match)
{
    guint64 epoch = pecm30_ims_control_voice_epoch (MM_BASE_MODEM (self), port);
    guint64 revision = self->ims_calls.revision;
    g_autofree gchar *wire = g_match_info_fetch (match, 0);
    Pecm30VoiceBinding binding = { 0 };

    if (epoch && pecm30_voice_event_hint (&self->ims_calls, epoch, wire, g_get_monotonic_time (), &binding.hint)) {
        self->ims_calls.refresh_retries = 2;
        if (binding.hint.index && pecm30_voice_lookup (self, &binding))
            mm_base_call_set_index (binding.outgoing, binding.hint.index);
        return TRUE;
    }
    return (self->call_reload_pending && revision != self->ims_calls.revision) ||
        (wire && g_str_has_prefix (wire, "\r\n+ECPI:"));
}

static gboolean reload_calls (MMBroadbandModemPecm30 *self);

static void
pecm30_voice_schedule (MMBroadbandModemPecm30 *self, gboolean retry)
{
    guint delay = retry ? (self->ims_calls.refresh_retries == 2 ? 250 : 750) : 100;

    if (self->call_reload_source) {
        if (!self->call_reload_retry || retry)
            return;
        g_source_remove (self->call_reload_source);
    }
    self->call_reload_retry = retry;
    self->call_reload_source = g_timeout_add_full (G_PRIORITY_DEFAULT, delay,
        (GSourceFunc) reload_calls, g_object_ref (self), g_object_unref);
}

static void
calls_reloaded (MMIfaceModemVoice *modem, GAsyncResult *result, MMBroadbandModemPecm30 *self)
{
    g_autoptr(GError) error = NULL;
    gboolean success = mm_iface_modem_voice_reload_all_calls_finish (modem, result, &error);
    gboolean again = self->call_reload_again;

    self->call_reload_pending = FALSE;
    self->call_reload_again = FALSE;
    if (again && self->voice_reporting_enabled && self->clcc_supported)
        pecm30_voice_schedule (self, FALSE);
    else if (!success && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
             pecm30_voice_sync (self) && self->ims_calls.refresh_retries)
        pecm30_voice_schedule (self, TRUE);
    else
        self->ims_calls.refresh_retries = 0;
    g_object_unref (self);
}

static gboolean
reload_calls (MMBroadbandModemPecm30 *self)
{
    g_autoptr(GObject) skeleton = NULL;
    gboolean retry = self->call_reload_retry;

    self->call_reload_source = 0;
    self->call_reload_retry = FALSE;
    g_object_get (self, MM_IFACE_MODEM_VOICE_DBUS_SKELETON, &skeleton, NULL);
    if (!skeleton || !self->voice_reporting_enabled || !self->clcc_supported)
        return G_SOURCE_REMOVE;
    if (retry) {
        if (!pecm30_voice_sync (self) || !self->ims_calls.refresh_retries)
            return G_SOURCE_REMOVE;
        self->ims_calls.refresh_retries--;
    }
    self->call_reload_pending = TRUE;
    mm_iface_modem_voice_reload_all_calls (MM_IFACE_MODEM_VOICE (self),
        (GAsyncReadyCallback) calls_reloaded, g_object_ref (self));
    return G_SOURCE_REMOVE;
}

static void
pecm30_voice_refresh (MMBroadbandModemPecm30 *self)
{
    if (self->call_reload_pending)
        self->call_reload_again = TRUE;
    else
        pecm30_voice_schedule (self, FALSE);
}

static gboolean
pecm30_voice_arm (MMBroadbandModemPecm30 *self, GTask *task)
{
    if (self->voice_disposed)
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Voice reporting disposed");
    else if (self->voice_enabling)
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PENDING, "Voice reporting still pending");
    else if (self->voice_reporting_enabled)
        g_task_return_boolean (task, TRUE);
    else {
        self->voice_enabling = task;
        g_task_set_task_data (task, g_new0 (Pecm30VoiceEarly, 1), (GDestroyNotify) pecm30_voice_early_free);
        return TRUE;
    }
    return FALSE;
}

static void
pecm30_voice_disarm (MMBroadbandModemPecm30 *self)
{
    if (self->voice_enabling)
        g_task_set_task_data (self->voice_enabling, NULL, NULL);
    self->voice_reporting_enabled = FALSE;
    pecm30_voice_reset (&self->ims_calls, 0);
    self->call_reload_again = FALSE;
    self->call_reload_retry = FALSE;
    if (self->call_reload_source) {
        g_source_remove (self->call_reload_source);
        self->call_reload_source = 0;
    }
}

static void
pecm30_voice_armed (MMBroadbandModemPecm30 *self, GTask *task, const gchar *response, GError *error)
{
    Pecm30VoiceEarly *pending = g_task_get_task_data (task);
    Pecm30VoiceCalls *early = pending ? &pending->calls : NULL;

    if (self->voice_enabling == task)
        self->voice_enabling = NULL;
    else
        early = NULL;
    if (!early || self->voice_disposed)
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Voice reporting cancelled");
    else if (error)
        g_task_return_error (task, g_error_copy (error));
    else if (!response)
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "Missing voice reporting terminal");
    else {
        self->voice_reporting_enabled = TRUE;
        if (early->epoch && self->clcc_supported &&
            early->epoch == pecm30_ims_control_voice_epoch (MM_BASE_MODEM (self), NULL)) {
            early->revision = self->ims_calls.revision + 1;
            self->ims_calls = *early;
            pecm30_voice_early_commit (self, pending);
            for (guint index = 0; index < G_N_ELEMENTS (early->slots); index++) {
                if (early->slots[index].state != MM_CALL_STATE_UNKNOWN) {
                    self->ims_calls.refresh_retries = 2;
                    pecm30_voice_refresh (self);
                    break;
                }
            }
        }
        g_task_return_boolean (task, TRUE);
    }
    g_task_set_task_data (task, NULL, NULL);
}

static void
call_progress_received (MMPortSerialAt *port, GMatchInfo *match, MMBroadbandModemPecm30 *self)
{
    g_autoptr(GObject) skeleton = NULL;

    if (self->voice_disposed || !self->clcc_supported)
        return;
    if (self->voice_enabling) {
        Pecm30VoiceEarly *early = g_task_get_task_data (self->voice_enabling);
        guint64 epoch = early ? pecm30_ims_control_voice_epoch (MM_BASE_MODEM (self), port) : 0;

        if (epoch) {
            g_autofree gchar *wire = g_match_info_fetch (match, 0);
            pecm30_voice_early_event (self, early, epoch, wire);
        }
        return;
    }
    g_object_get (self, MM_IFACE_MODEM_VOICE_DBUS_SKELETON, &skeleton, NULL);
    if (!skeleton || !self->voice_reporting_enabled)
        return;
    if (!pecm30_voice_observe (self, port, match))
        return;
    pecm30_voice_refresh (self);
}

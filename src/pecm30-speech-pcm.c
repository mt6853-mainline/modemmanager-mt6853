#include "pecm30-speech-pcm.h"

#include <errno.h>

#define SPEECH_CARD "mt6853mt6359"
#define SPEECH_PCM_ID "Hostless_Speech (*)"
#define SPEECH_CHANNELS 2U
#define SPEECH_PERIODS 4U
#define SPEECH_MAX_DEVICES 256U

typedef enum { PCM_NEW, PCM_PREPARED, PCM_RUNNING, PCM_FAULTED, PCM_STOPPED } PcmMode;

struct _Pecm30SpeechPcm {
    GWeakRef owner;
    GThread *thread;
    Pecm30SpeechScope scope;
    Pecm30SpeechPcmValidate validate;
    guint rate;
    PcmMode mode;
    snd_ctl_t *control;
    snd_pcm_t *streams[2];
    int card;
    int device;
    gboolean stop_confirmed;
    GError *failure;
};

static gboolean
pcm_error (GError **error, GIOErrorEnum code, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, code, message);
    return FALSE;
}

static gboolean
pcm_alsa (int result, const gchar *operation, GError **error)
{
    if (result >= 0)
        return TRUE;
    g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-result), "%s: %s", operation, snd_strerror (result));
    return FALSE;
}

static gboolean
pcm_thread (Pecm30SpeechPcm *self, GError **error)
{
    return self->thread == g_thread_self () ||
        pcm_error (error, G_IO_ERROR_FAILED, "Speech PCM belongs to another thread");
}

static gboolean
pcm_validate (Pecm30SpeechPcm *self, GError **error)
{
    g_autoptr(GObject) owner = g_weak_ref_get (&self->owner);

    if (!owner)
        return pcm_error (error, G_IO_ERROR_CLOSED, "Speech physical provider is unavailable");
    if (!self->validate (owner, &self->scope, error)) {
        if (error && !*error)
            pcm_error (error, G_IO_ERROR_CLOSED, "Speech physical binding is stale");
        return FALSE;
    }
    return !error || !*error;
}

static gboolean
pcm_card_identity (snd_ctl_t *control, int *expected_card, GError **error)
{
    snd_ctl_card_info_t *card;

    snd_ctl_card_info_alloca (&card);
    if (snd_ctl_type (control) != SND_CTL_TYPE_HW ||
        !pcm_alsa (snd_ctl_card_info (control, card), "Read speech card", error)) {
        if (error && !*error)
            pcm_error (error, G_IO_ERROR_INVALID_DATA, "Speech control is not raw hardware");
        return FALSE;
    }
    if (g_strcmp0 (snd_ctl_card_info_get_id (card), SPEECH_CARD) ||
        (*expected_card >= 0 && *expected_card != snd_ctl_card_info_get_card (card)))
        return pcm_error (error, G_IO_ERROR_INVALID_DATA, "Speech card identity changed");
    *expected_card = snd_ctl_card_info_get_card (card);
    return *expected_card >= 0 || pcm_error (error, G_IO_ERROR_INVALID_DATA, "Invalid speech card number");
}

static gboolean
pcm_card (Pecm30SpeechPcm *self, GError **error)
{
    return pcm_card_identity (self->control, &self->card, error);
}

static gboolean
pcm_identity (Pecm30SpeechPcm *self, snd_pcm_info_t *info, int device, snd_pcm_stream_t stream)
{
    return snd_pcm_info_get_card (info) == self->card &&
        snd_pcm_info_get_device (info) == (guint) device &&
        snd_pcm_info_get_subdevice (info) == 0 &&
        snd_pcm_info_get_stream (info) == stream &&
        snd_pcm_info_get_subdevices_count (info) == 1 &&
        !g_strcmp0 (snd_pcm_info_get_id (info), SPEECH_PCM_ID);
}

static gboolean
pcm_discover (Pecm30SpeechPcm *self, GError **error)
{
    snd_pcm_info_t *info;
    int device = -1, found = -1;
    guint count;

    snd_pcm_info_alloca (&info);
    for (count = 0; count < SPEECH_MAX_DEVICES; count++) {
        int previous = device;
        int result;

        if (!pcm_alsa (snd_ctl_pcm_next_device (self->control, &device), "Enumerate speech PCM", error))
            return FALSE;
        if (device < 0)
            break;
        if (device <= previous)
            return pcm_error (error, G_IO_ERROR_INVALID_DATA, "Non-monotonic speech PCM enumeration");
        snd_pcm_info_set_device (info, device);
        snd_pcm_info_set_subdevice (info, 0);
        snd_pcm_info_set_stream (info, SND_PCM_STREAM_PLAYBACK);
        result = snd_ctl_pcm_info (self->control, info);
        if (result == -ENOENT)
            continue;
        if (!pcm_alsa (result, "Inspect playback PCM", error))
            return FALSE;
        if (g_strcmp0 (snd_pcm_info_get_id (info), SPEECH_PCM_ID))
            continue;
        if (found >= 0 || !pcm_identity (self, info, device, SND_PCM_STREAM_PLAYBACK))
            return pcm_error (error, G_IO_ERROR_INVALID_DATA, "Ambiguous or invalid Hostless speech playback PCM");
        snd_pcm_info_set_stream (info, SND_PCM_STREAM_CAPTURE);
        if (!pcm_alsa (snd_ctl_pcm_info (self->control, info), "Inspect capture PCM", error))
            return FALSE;
        if (!pcm_identity (self, info, device, SND_PCM_STREAM_CAPTURE))
            return pcm_error (error, G_IO_ERROR_INVALID_DATA, "Hostless speech capture does not match playback");
        found = device;
    }
    if (count == SPEECH_MAX_DEVICES)
        return pcm_error (error, G_IO_ERROR_INVALID_DATA, "Speech PCM enumeration exceeded bound");
    if (found < 0)
        return pcm_error (error, G_IO_ERROR_NOT_FOUND, "Kernel has no Hostless speech PCM");
    if (self->device >= 0 && self->device != found)
        return pcm_error (error, G_IO_ERROR_INVALID_DATA, "Hostless speech PCM changed after discovery");
    self->device = found;
    return TRUE;
}

static gboolean
pcm_open_control (snd_ctl_t **control, GError **error)
{
    snd_config_t *configuration = NULL;
    gboolean success;

    if (!pcm_alsa (snd_config_load_string (&configuration, "ctl.pecm30 { type hw card " SPEECH_CARD " }", 0),
                   "Create private speech control configuration", error))
        return FALSE;
    success = pcm_alsa (snd_ctl_open_lconf (control, "pecm30", SND_CTL_NONBLOCK, configuration),
                        "Open speech control", error);
    snd_config_delete (configuration);
    return success;
}

static gboolean
pcm_stream_identity (Pecm30SpeechPcm *self, guint direction, GError **error)
{
    snd_pcm_info_t *info;

    snd_pcm_info_alloca (&info);
    if (snd_pcm_type (self->streams[direction]) != SND_PCM_TYPE_HW)
        return pcm_error (error, G_IO_ERROR_INVALID_DATA, "Speech PCM is not raw hardware");
    if (!pcm_alsa (snd_pcm_info (self->streams[direction], info), "Read open speech PCM identity", error))
        return FALSE;
    return pcm_identity (self, info, self->device, direction) ||
        pcm_error (error, G_IO_ERROR_INVALID_DATA, "Open speech PCM identity mismatch");
}

static gboolean
pcm_observe (Pecm30SpeechPcm *self, guint direction, snd_pcm_state_t *state, GError **error)
{
    snd_pcm_t *stream = self->streams[direction];
    snd_pcm_status_t *status;
    snd_pcm_hw_params_t *hardware;
    snd_pcm_sw_params_t *software;
    snd_pcm_format_t format;
    snd_pcm_access_t access;
    snd_pcm_uframes_t buffer, period, boundary, threshold;
    guint rate, channels, wakeup;

    snd_pcm_status_alloca (&status);
    snd_pcm_hw_params_alloca (&hardware);
    snd_pcm_sw_params_alloca (&software);
    if (!pcm_stream_identity (self, direction, error))
        return FALSE;
    if (!pcm_alsa (snd_pcm_hw_params_current (stream, hardware), "Read speech hardware parameters", error) ||
        !pcm_alsa (snd_pcm_hw_params_get_format (hardware, &format), "Read speech format", error) ||
        !pcm_alsa (snd_pcm_hw_params_get_access (hardware, &access), "Read speech access", error) ||
        !pcm_alsa (snd_pcm_hw_params_get_channels (hardware, &channels), "Read speech channels", error) ||
        !pcm_alsa (snd_pcm_hw_params_get_rate (hardware, &rate, NULL), "Read speech rate", error) ||
        !pcm_alsa (snd_pcm_hw_params_get_period_wakeup (stream, hardware, &wakeup), "Read speech period wakeup", error) ||
        !pcm_alsa (snd_pcm_get_params (stream, &buffer, &period), "Read speech buffer geometry", error) ||
        !pcm_alsa (snd_pcm_sw_params_current (stream, software), "Read speech software parameters", error) ||
        !pcm_alsa (snd_pcm_sw_params_get_boundary (software, &boundary), "Read speech boundary", error) ||
        !pcm_alsa (snd_pcm_sw_params_get_start_threshold (software, &threshold), "Read speech start threshold", error))
        return FALSE;
    if (format != SND_PCM_FORMAT_S16_LE || access != SND_PCM_ACCESS_MMAP_INTERLEAVED ||
        rate != self->rate || channels != SPEECH_CHANNELS || wakeup || period != self->rate / 100 ||
        buffer != period * SPEECH_PERIODS || boundary <= buffer || threshold != boundary)
        return pcm_error (error, G_IO_ERROR_INVALID_DATA, "Speech hardware geometry or explicit-start policy mismatch");
    if (!pcm_alsa (snd_pcm_sw_params_get_stop_threshold (software, &threshold), "Read speech stop threshold", error))
        return FALSE;
    if (threshold != boundary)
        return pcm_error (error, G_IO_ERROR_INVALID_DATA, "Hostless PCM must not require CPU audio samples");
    if (!pcm_alsa (snd_pcm_status (stream, status), "Read speech PCM status", error))
        return FALSE;
    *state = snd_pcm_status_get_state (status);
    return *state == (self->mode == PCM_RUNNING ? SND_PCM_STATE_RUNNING : SND_PCM_STATE_PREPARED) ||
        pcm_error (error, G_IO_ERROR_FAILED, "Speech PCM is not in the expected hardware state");
}

static gboolean
pcm_configure (Pecm30SpeechPcm *self, guint direction, GError **error)
{
    snd_pcm_t *stream = self->streams[direction];
    snd_pcm_hw_params_t *hardware;
    snd_pcm_sw_params_t *software;
    snd_pcm_uframes_t boundary;
    snd_pcm_state_t state;

    snd_pcm_hw_params_alloca (&hardware);
    snd_pcm_sw_params_alloca (&software);
    if (!pcm_alsa (snd_pcm_hw_params_any (stream, hardware), "Initialize speech parameters", error) ||
        !pcm_alsa (snd_pcm_hw_params_set_access (stream, hardware, SND_PCM_ACCESS_MMAP_INTERLEAVED), "Set speech access", error) ||
        !pcm_alsa (snd_pcm_hw_params_set_format (stream, hardware, SND_PCM_FORMAT_S16_LE), "Set speech format", error) ||
        !pcm_alsa (snd_pcm_hw_params_set_channels (stream, hardware, SPEECH_CHANNELS), "Set speech channels", error) ||
        !pcm_alsa (snd_pcm_hw_params_set_rate (stream, hardware, self->rate, 0), "Set exact speech rate", error) ||
        !pcm_alsa (snd_pcm_hw_params_set_period_size (stream, hardware, self->rate / 100, 0), "Set speech period", error) ||
        !pcm_alsa (snd_pcm_hw_params_set_periods (stream, hardware, SPEECH_PERIODS, 0), "Set speech periods", error) ||
        !pcm_alsa (snd_pcm_hw_params_set_buffer_size (stream, hardware, self->rate / 100 * SPEECH_PERIODS), "Set speech buffer", error) ||
        !pcm_alsa (snd_pcm_hw_params_set_period_wakeup (stream, hardware, 0), "Disable hostless period wakeups", error) ||
        !pcm_alsa (snd_pcm_hw_params (stream, hardware), "Apply speech hardware parameters", error) ||
        !pcm_alsa (snd_pcm_sw_params_current (stream, software), "Initialize speech software parameters", error) ||
        !pcm_alsa (snd_pcm_sw_params_get_boundary (software, &boundary), "Read speech boundary", error) ||
        !pcm_alsa (snd_pcm_sw_params_set_start_threshold (stream, software, boundary), "Require explicit speech start", error) ||
        !pcm_alsa (snd_pcm_sw_params_set_stop_threshold (stream, software, boundary), "Set hostless stop threshold", error) ||
        !pcm_alsa (snd_pcm_sw_params_set_silence_threshold (stream, software, 0), "Disable CPU silence threshold", error) ||
        !pcm_alsa (snd_pcm_sw_params_set_silence_size (stream, software, 0), "Disable CPU silence writes", error) ||
        !pcm_alsa (snd_pcm_sw_params (stream, software), "Apply speech software parameters", error) ||
        !pcm_alsa (snd_pcm_prepare (stream), "Prepare speech PCM", error))
        return FALSE;
    return pcm_observe (self, direction, &state, error);
}

static gboolean
pcm_cleanup (Pecm30SpeechPcm *self, GError **error)
{
    g_autoptr(GError) first = NULL;
    snd_pcm_status_t *status;
    guint direction;

    snd_pcm_status_alloca (&status);
    for (direction = 0; direction < G_N_ELEMENTS (self->streams); direction++) {
        snd_pcm_t *stream = g_steal_pointer (&self->streams[direction]);
        g_autoptr(GError) failure = NULL;

        if (!stream)
            continue;
        pcm_alsa (snd_pcm_drop (stream), "Drop speech PCM", &failure);
        if (!failure && pcm_alsa (snd_pcm_status (stream, status), "Read stopped speech PCM", &failure) &&
            snd_pcm_status_get_state (status) != SND_PCM_STATE_SETUP)
            pcm_error (&failure, G_IO_ERROR_FAILED, "Speech PCM drop did not reach SETUP");
        if (!failure)
            pcm_alsa (snd_pcm_hw_free (stream), "Free speech hardware parameters", &failure);
        if (!first && failure)
            first = g_steal_pointer (&failure);
        g_clear_error (&failure);
        pcm_alsa (snd_pcm_close (stream), "Close speech PCM", &failure);
        if (!first && failure)
            first = g_steal_pointer (&failure);
    }
    if (self->control) {
        int result = snd_ctl_close (g_steal_pointer (&self->control));

        if (!first)
            pcm_alsa (result, "Close speech control", &first);
    }
    if (first) {
        g_propagate_error (error, g_steal_pointer (&first));
        return FALSE;
    }
    return TRUE;
}

static gboolean
pcm_fail (Pecm30SpeechPcm *self, GError *failure, GError **error)
{
    if (!self->failure)
        self->failure = g_error_copy (failure);
    self->mode = PCM_FAULTED;
    self->stop_confirmed = FALSE;
    pcm_cleanup (self, NULL);
    g_propagate_error (error, failure);
    return FALSE;
}

Pecm30SpeechPcm *
pecm30_speech_pcm_new (GObject *owner, const Pecm30SpeechScope *scope, guint rate,
                       Pecm30SpeechPcmValidate validate, GError **error)
{
    Pecm30SpeechPcm *self;

    if (!G_IS_OBJECT (owner) || !scope || !scope->binding || !*scope->binding || !scope->epoch ||
        !scope->generation || !validate || (rate != 8000 && rate != 16000 && rate != 32000 && rate != 48000)) {
        pcm_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Invalid speech PCM provider, scope or sample rate");
        return NULL;
    }
    self = g_new0 (Pecm30SpeechPcm, 1);
    g_weak_ref_init (&self->owner, owner);
    self->thread = g_thread_self ();
    self->scope = *scope;
    self->scope.binding = g_strdup (scope->binding);
    self->validate = validate;
    self->rate = rate;
    self->card = self->device = -1;
    return self;
}

gboolean
pecm30_speech_pcm_probe (Pecm30SpeechPcm *self, int *card, int *device, GError **error)
{
    g_autoptr(GError) failure = NULL;

    if (card)
        *card = -1;
    if (device)
        *device = -1;
    if (!pcm_thread (self, error))
        return FALSE;
    if (self->mode != PCM_NEW)
        return pcm_error (error, G_IO_ERROR_CLOSED, "Speech PCM discovery requires an unprepared object");
    if (!pcm_validate (self, &failure) || !pcm_open_control (&self->control, &failure) ||
        !pcm_card (self, &failure) || !pcm_discover (self, &failure) ||
        !pcm_alsa (snd_ctl_close (g_steal_pointer (&self->control)), "Close discovery control", &failure) ||
        !pcm_validate (self, &failure))
        return pcm_fail (self, g_steal_pointer (&failure), error);
    if (card)
        *card = self->card;
    if (device)
        *device = self->device;
    return TRUE;
}

static gboolean
jack_read (snd_ctl_t *control, const gchar *name, gboolean *present, GError **error)
{
    snd_ctl_elem_info_t *info;
    snd_ctl_elem_value_t *value;
    snd_ctl_elem_id_t *id;
    long state;

    snd_ctl_elem_info_alloca (&info);
    snd_ctl_elem_value_alloca (&value);
    snd_ctl_elem_id_alloca (&id);
    snd_ctl_elem_id_set_interface (id, SND_CTL_ELEM_IFACE_CARD);
    snd_ctl_elem_id_set_name (id, name);
    snd_ctl_elem_info_set_id (info, id);
    if (!pcm_alsa (snd_ctl_elem_info (control, info), "Inspect speech jack", error))
        return FALSE;
    snd_ctl_elem_info_get_id (info, id);
    if (snd_ctl_elem_id_get_interface (id) != SND_CTL_ELEM_IFACE_CARD ||
        g_strcmp0 (snd_ctl_elem_id_get_name (id), name) || snd_ctl_elem_id_get_index (id) ||
        snd_ctl_elem_id_get_device (id) || snd_ctl_elem_id_get_subdevice (id) || !snd_ctl_elem_id_get_numid (id) ||
        snd_ctl_elem_info_get_type (info) != SND_CTL_ELEM_TYPE_BOOLEAN || snd_ctl_elem_info_get_count (info) != 1 ||
        !snd_ctl_elem_info_is_readable (info) || snd_ctl_elem_info_is_writable (info) || snd_ctl_elem_info_is_inactive (info))
        return pcm_error (error, G_IO_ERROR_INVALID_DATA, "Unexpected speech jack control");
    snd_ctl_elem_value_set_id (value, id);
    if (!pcm_alsa (snd_ctl_elem_read (control, value), "Read speech jack", error))
        return FALSE;
    state = snd_ctl_elem_value_get_boolean (value, 0);
    if ((state != 0 && state != 1) || snd_ctl_elem_value_get_numid (value) != snd_ctl_elem_id_get_numid (id) ||
        snd_ctl_elem_value_get_interface (value) != SND_CTL_ELEM_IFACE_CARD ||
        g_strcmp0 (snd_ctl_elem_value_get_name (value), name))
        return pcm_error (error, G_IO_ERROR_INVALID_DATA, "Inconsistent speech jack readback");
    *present = state;
    return TRUE;
}

gboolean
pecm30_speech_pcm_jack_output (Pecm30SpeechPcm *self, guint32 *output, GError **error)
{
    snd_ctl_t *control = NULL;
    gboolean headphone, microphone, check_headphone, check_microphone, valid;
    int expected_card, result;

    *output = 0;
    if (!pcm_thread (self, error))
        return FALSE;
    if (self->card < 0 || self->device < 0)
        return pcm_error (error, G_IO_ERROR_CLOSED, "Speech jack requires a discovered card");
    expected_card = self->card;
    if (!pcm_validate (self, error) || !pcm_open_control (&control, error))
        return FALSE;
    valid = pcm_card_identity (control, &expected_card, error) &&
        jack_read (control, "Headphone Jack", &headphone, error) &&
        jack_read (control, "Headset Mic Jack", &microphone, error) &&
        jack_read (control, "Headset Mic Jack", &check_microphone, error) &&
        jack_read (control, "Headphone Jack", &check_headphone, error);
    result = snd_ctl_close (control);
    if (!valid || !pcm_alsa (result, "Close speech jack control", error) || !pcm_validate (self, error))
        return FALSE;
    if (headphone != check_headphone || microphone != check_microphone || (!headphone && microphone))
        return pcm_error (error, G_IO_ERROR_INVALID_DATA, "Unstable or inconsistent speech jack");
    *output = !headphone ? 1 : (microphone ? 4 : 8);
    return TRUE;
}

gboolean
pecm30_speech_pcm_media_idle (Pecm30SpeechPcm *self, Pecm30SpeechPcmMediaInfo *info, GError **error)
{
    g_autoptr(GError) failure = NULL;
    snd_ctl_t *control = NULL;
    snd_pcm_info_t *pcm;
    Pecm30SpeechPcmMediaInfo observed = { 0 };
    gboolean busy = FALSE;
    guint count, speech_directions = 0;
    int device = -1, expected_card = self->card;

    if (info)
        *info = (Pecm30SpeechPcmMediaInfo) { 0 };
    if (!pcm_thread (self, error))
        return FALSE;
    if ((self->mode != PCM_NEW && self->mode != PCM_PREPARED && self->mode != PCM_RUNNING) ||
        self->card < 0 || self->device < 0)
        return pcm_error (error, G_IO_ERROR_CLOSED, "Media availability requires discovered speech card identity");
    if (self->mode != PCM_NEW && !pecm30_speech_pcm_inspect (self, &(Pecm30SpeechPcmInfo) { 0 }, error))
        return FALSE;
    if (!pcm_validate (self, &failure) || !pcm_open_control (&control, &failure) ||
        !pcm_card_identity (control, &expected_card, &failure))
        goto done;
    snd_pcm_info_alloca (&pcm);
    for (count = 0; count < SPEECH_MAX_DEVICES && !failure; count++) {
        int previous = device;

        if (!pcm_alsa (snd_ctl_pcm_next_device (control, &device), "Enumerate media availability", &failure))
            break;
        if (device < 0)
            break;
        if (device <= previous) {
            pcm_error (&failure, G_IO_ERROR_INVALID_DATA, "Non-monotonic media PCM enumeration");
            break;
        }
        for (guint direction = 0; direction < 2 && !failure; direction++) {
            guint total, available, owned = 0;
            int result;
            gboolean speech;

            snd_pcm_info_set_device (pcm, device);
            snd_pcm_info_set_subdevice (pcm, 0);
            snd_pcm_info_set_stream (pcm, direction);
            result = snd_ctl_pcm_info (control, pcm);
            if (result == -ENOENT)
                continue;
            if (!pcm_alsa (result, "Read media PCM availability", &failure))
                break;
            speech = !g_strcmp0 (snd_pcm_info_get_id (pcm), SPEECH_PCM_ID);
            total = snd_pcm_info_get_subdevices_count (pcm);
            available = snd_pcm_info_get_subdevices_avail (pcm);
            if (snd_pcm_info_get_card (pcm) != self->card || snd_pcm_info_get_device (pcm) != (guint) device ||
                snd_pcm_info_get_subdevice (pcm) || snd_pcm_info_get_stream (pcm) != (snd_pcm_stream_t) direction ||
                !total || total > 256 || available > total || speech != (device == self->device) || (speech && total != 1)) {
                pcm_error (&failure, G_IO_ERROR_INVALID_DATA, "Media PCM identity or availability is inconsistent");
                break;
            }
            if (speech) {
                speech_directions |= 1U << direction;
                owned = self->streams[direction] != NULL;
            }
            if (available != total - owned)
                busy = TRUE;
            observed.checked_directions++;
            observed.owned_hostless_directions += owned;
        }
    }
    if (!failure && (count == SPEECH_MAX_DEVICES || speech_directions != 3))
        pcm_error (&failure, G_IO_ERROR_INVALID_DATA, "Media scan exceeded bound or lost a Hostless direction");

done:
    if (control) {
        int result = snd_ctl_close (control);

        if (!failure)
            pcm_alsa (result, "Close media availability control", &failure);
    }
    if (!failure)
        pcm_validate (self, &failure);
    if (failure) {
        g_propagate_error (error, g_steal_pointer (&failure));
        return FALSE;
    }
    if (busy)
        return pcm_error (error, G_IO_ERROR_BUSY, "A media PCM remains open outside the owned Hostless streams");
    if (info)
        *info = observed;
    return TRUE;
}

gboolean
pecm30_speech_pcm_prepare (Pecm30SpeechPcm *self, GError **error)
{
    g_autoptr(GError) failure = NULL;
    snd_config_t *configuration = NULL;
    g_autofree gchar *text = NULL;
    guint direction;

    if (!pcm_thread (self, error))
        return FALSE;
    if (self->mode != PCM_NEW)
        return pcm_error (error, G_IO_ERROR_CLOSED, "Speech PCM preparation is one-shot");
    if (!pcm_validate (self, &failure))
        return pcm_fail (self, g_steal_pointer (&failure), error);
    if (!pcm_open_control (&self->control, &failure) || !pcm_card (self, &failure) ||
        !pcm_discover (self, &failure) || !pcm_validate (self, &failure))
        return pcm_fail (self, g_steal_pointer (&failure), error);
    text = g_strdup_printf ("pcm.pecm30 { type hw card " SPEECH_CARD " device %d subdevice 0 }", self->device);
    if (!pcm_alsa (snd_config_load_string (&configuration, text, 0), "Create private speech PCM configuration", &failure))
        return pcm_fail (self, g_steal_pointer (&failure), error);
    for (direction = 0; direction < G_N_ELEMENTS (self->streams); direction++) {
        if (!pcm_validate (self, &failure) ||
            !pcm_alsa (snd_pcm_open_lconf (&self->streams[direction], "pecm30", direction,
                                         SND_PCM_NONBLOCK | SND_PCM_NO_AUTO_RESAMPLE |
                                         SND_PCM_NO_AUTO_CHANNELS | SND_PCM_NO_AUTO_FORMAT, configuration),
                       "Open raw Hostless speech PCM", &failure) ||
            !pcm_stream_identity (self, direction, &failure) ||
            !pcm_configure (self, direction, &failure))
            break;
    }
    snd_config_delete (configuration);
    if (failure)
        return pcm_fail (self, g_steal_pointer (&failure), error);
    self->mode = PCM_PREPARED;
    return pecm30_speech_pcm_inspect (self, &(Pecm30SpeechPcmInfo) { 0 }, error);
}

gboolean
pecm30_speech_pcm_inspect (Pecm30SpeechPcm *self, Pecm30SpeechPcmInfo *info, GError **error)
{
    g_autoptr(GError) failure = NULL;
    Pecm30SpeechPcmInfo observed = { .card = self->card, .device = self->device, .rate = self->rate,
                                    .channels = SPEECH_CHANNELS, .format = SND_PCM_FORMAT_S16_LE,
                                    .playback_state = SND_PCM_STATE_DISCONNECTED,
                                    .capture_state = SND_PCM_STATE_DISCONNECTED };

    if (info)
        *info = (Pecm30SpeechPcmInfo) { .card = -1, .device = -1,
                                      .playback_state = SND_PCM_STATE_DISCONNECTED,
                                      .capture_state = SND_PCM_STATE_DISCONNECTED };
    if (!pcm_thread (self, error))
        return FALSE;
    if (self->mode == PCM_STOPPED) {
        observed.stop_confirmed = self->stop_confirmed;
    } else {
        if (self->mode != PCM_PREPARED && self->mode != PCM_RUNNING)
            return pcm_error (error, G_IO_ERROR_CLOSED, "Speech PCM is not prepared or is faulted");
        if (!pcm_validate (self, &failure) || !pcm_card (self, &failure) ||
            !pcm_observe (self, SND_PCM_STREAM_PLAYBACK, &observed.playback_state, &failure) ||
            !pcm_observe (self, SND_PCM_STREAM_CAPTURE, &observed.capture_state, &failure) ||
            !pcm_validate (self, &failure))
            return pcm_fail (self, g_steal_pointer (&failure), error);
        observed.playback_open = observed.capture_open = TRUE;
    }
    if (info)
        *info = observed;
    return TRUE;
}

gboolean
pecm30_speech_pcm_start (Pecm30SpeechPcm *self, GError **error)
{
    g_autoptr(GError) failure = NULL;
    int direction;

    if (!pcm_thread (self, error))
        return FALSE;
    if (self->mode != PCM_PREPARED)
        return pcm_error (error, G_IO_ERROR_CLOSED, "Speech PCM is not awaiting explicit start");
    if (!pecm30_speech_pcm_inspect (self, &(Pecm30SpeechPcmInfo) { 0 }, error))
        return FALSE;
    for (direction = SND_PCM_STREAM_CAPTURE; direction >= SND_PCM_STREAM_PLAYBACK; direction--) {
        if (!pcm_validate (self, &failure) ||
            !pcm_alsa (snd_pcm_start (self->streams[direction]), "Start Hostless speech PCM", &failure))
            return pcm_fail (self, g_steal_pointer (&failure), error);
    }
    self->mode = PCM_RUNNING;
    return pecm30_speech_pcm_inspect (self, &(Pecm30SpeechPcmInfo) { 0 }, error);
}

gboolean
pecm30_speech_pcm_stop (Pecm30SpeechPcm *self, GError **error)
{
    g_autoptr(GError) failure = NULL;

    if (!pcm_thread (self, error))
        return FALSE;
    if (self->mode == PCM_STOPPED)
        return self->stop_confirmed;
    if (self->mode == PCM_FAULTED) {
        g_propagate_error (error, g_error_copy (self->failure));
        return FALSE;
    }
    if (self->mode != PCM_PREPARED && self->mode != PCM_RUNNING)
        return pcm_error (error, G_IO_ERROR_CLOSED, "Speech PCM has no prepared streams to stop");
    pcm_validate (self, &failure);
    if (failure) {
        pcm_cleanup (self, NULL);
        return pcm_fail (self, g_steal_pointer (&failure), error);
    }
    if (!pcm_cleanup (self, &failure))
        return pcm_fail (self, g_steal_pointer (&failure), error);
    if (!pcm_validate (self, &failure))
        return pcm_fail (self, g_steal_pointer (&failure), error);
    self->mode = PCM_STOPPED;
    self->stop_confirmed = TRUE;
    return TRUE;
}

void
pecm30_speech_pcm_free (Pecm30SpeechPcm *self)
{
    if (!self)
        return;
    pcm_cleanup (self, NULL);
    g_weak_ref_clear (&self->owner);
    g_clear_error (&self->failure);
    g_free ((gchar *) self->scope.binding);
    g_free (self);
}

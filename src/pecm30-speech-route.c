#include "pecm30-speech-route.h"

#include <errno.h>

#define ROUTE_CARD "mt6853mt6359"
#define ROUTE_MAX_ELEMENTS 4096U
#define ROUTE_MAX_CONTROLS 256U
#define ROUTE_MAX_ENUM_ITEMS 64U

typedef enum { ROUTE_NEW, ROUTE_PREPARED, ROUTE_ACTIVE, ROUTE_FAULTED, ROUTE_RESTORED } RouteMode;

typedef struct {
    const gchar *name;
    snd_ctl_elem_type_t type;
    guint count;
    long maximum;
    const gchar *internal;
    const gchar *headset;
} RouteSpec;

static const RouteSpec route_specs[] = {
    {"Speaker Switch", SND_CTL_ELEM_TYPE_BOOLEAN, 1, 1, NULL, NULL},
    {"Earpiece Switch", SND_CTL_ELEM_TYPE_BOOLEAN, 1, 1, NULL, NULL},
    {"Headphone Jack Switch", SND_CTL_ELEM_TYPE_BOOLEAN, 1, 1, NULL, NULL},
    {"HP Mux", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "Open", "Audio Playback"},
    {"LOL Mux", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "Open", "Open"},
    {"RCV Mux", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "Open", "Open"},
    {"Headset Volume", SND_CTL_ELEM_TYPE_INTEGER, 2, 18, NULL, NULL},
    {"Lineout Volume", SND_CTL_ELEM_TYPE_INTEGER, 2, 18, NULL, NULL},
    {"Handset Volume", SND_CTL_ELEM_TYPE_INTEGER, 1, 18, NULL, NULL},
    {"Main Mic Switch", SND_CTL_ELEM_TYPE_BOOLEAN, 1, 1, NULL, NULL},
    {"Headset Mic Switch", SND_CTL_ELEM_TYPE_BOOLEAN, 1, 1, NULL, NULL},
    {"Sub Mic Switch", SND_CTL_ELEM_TYPE_BOOLEAN, 1, 1, NULL, NULL},
    {"PGA_L_Mux", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "AIN0", "AIN1"},
    {"PGA_R_Mux", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "AIN0", "AIN0"},
    {"ADC_L_Mux", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "Idle", "Left Preamplifier"},
    {"ADC_R_Mux", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "Right Preamplifier", "Idle"},
    {"PGA1 Volume", SND_CTL_ELEM_TYPE_INTEGER, 1, 4, NULL, NULL},
    {"PGA2 Volume", SND_CTL_ELEM_TYPE_INTEGER, 1, 4, NULL, NULL},
    {"UL_SRC_MUX", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "AMIC", "AMIC"},
    {"MISO0_MUX", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "UL1_CH1", "UL1_CH1"},
    {"MISO1_MUX", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "UL1_CH2", "UL1_CH2"},
    {"AIF Out Mux", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "Normal Path", "Normal Path"},
    {"ADDA_UL_Mux", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "MTKAIF", "MTKAIF"},
    {"ADDA_CH34_UL_Mux", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "MTKAIF", "MTKAIF"},
    {"DAC In Mux", SND_CTL_ELEM_TYPE_ENUMERATED, 1, 0, "Normal Path", "Normal Path"},
};

static const gchar *required_matrix[] = {
    "ADDA_DL_CH1 PCM_2_CAP_CH1", "ADDA_DL_CH2 PCM_2_CAP_CH1", "ADDA_DL_CH2 PCM_2_CAP_CH2",
    "ADDA_DL_CH3 PCM_2_CAP_CH1", "ADDA_DL_CH4 PCM_2_CAP_CH1", "ADDA_DL_CH4 PCM_2_CAP_CH2",
    "PCM_2_PB_CH1 ADDA_UL_CH1", "PCM_2_PB_CH1 ADDA_UL_CH2", "PCM_2_PB_CH1 ADDA_UL_CH3",
    "PCM_2_PB_CH2 ADDA_UL_CH1", "PCM_2_PB_CH2 ADDA_UL_CH2", "PCM_2_PB_CH2 ADDA_UL_CH3",
    "PCM_2_PB_CH3 ADDA_UL_CH3",
};

typedef struct {
    snd_ctl_elem_id_t *id;
    snd_ctl_elem_value_t *saved;
    snd_ctl_elem_value_t *expected;
    const RouteSpec *spec;
    gboolean locked;
    long desired;
    guint items;
} RouteControl;

struct _Pecm30SpeechRoute {
    GWeakRef owner;
    GThread *thread;
    Pecm30SpeechScope scope;
    Pecm30SpeechRouteAuthorize authorize;
    Pecm30SpeechRouteCheckpoint checkpoint;
    gpointer checkpoint_data;
    int card;
    guint32 output_device;
    RouteMode mode;
    snd_ctl_t *control;
    GPtrArray *elements;
    gboolean attempted;
    gboolean restored;
    gint64 operation_deadline;
    gchar *failure;
};

static gboolean
route_error (GError **error, GIOErrorEnum code, const gchar *message)
{
    g_set_error_literal (error, G_IO_ERROR, code, message);
    return FALSE;
}

static gboolean
route_alsa (int result, const gchar *operation, GError **error)
{
    if (result >= 0)
        return TRUE;
    g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-result), "%s: %s", operation, snd_strerror (result));
    return FALSE;
}

static gboolean
route_fail (Pecm30SpeechRoute *self, GError *failure, GError **error)
{
    if (!failure)
        failure = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Speech route failed without ownership/readback proof");
    if (!self->failure)
        self->failure = g_strdup (failure->message);
    self->mode = ROUTE_FAULTED;
    g_propagate_error (error, failure);
    return FALSE;
}

static gboolean
route_thread (Pecm30SpeechRoute *self, GError **error)
{
    return self->thread == g_thread_self () || route_error (error, G_IO_ERROR_FAILED, "Speech route belongs to another thread");
}

static gboolean
route_authorize (Pecm30SpeechRoute *self, Pecm30SpeechRouteAction action, GError **error)
{
    g_autoptr(GObject) owner = g_weak_ref_get (&self->owner);

    if (!self->operation_deadline || g_get_monotonic_time () >= self->operation_deadline)
        return route_error (error, G_IO_ERROR_TIMED_OUT, "Speech route operation exceeded its original deadline");
    if (!owner || !self->authorize (owner, &self->scope, action, error) || (error && *error)) {
        if (error && !*error)
            route_error (error, G_IO_ERROR_CLOSED, "Speech route lacks current physical/media ownership authorization");
        return FALSE;
    }
    if (self->control) {
        snd_ctl_card_info_t *card;

        snd_ctl_card_info_alloca (&card);
        if (snd_ctl_type (self->control) != SND_CTL_TYPE_HW)
            return route_error (error, G_IO_ERROR_INVALID_DATA, "Speech route requires a raw hardware control");
        if (!route_alsa (snd_ctl_card_info (self->control, card), "Read speech route card identity", error))
            return FALSE;
        if (g_strcmp0 (snd_ctl_card_info_get_id (card), ROUTE_CARD) || snd_ctl_card_info_get_card (card) != self->card)
            return route_error (error, G_IO_ERROR_INVALID_DATA, "Speech route card does not match the discovered PCM card");
    }
    return g_get_monotonic_time () < self->operation_deadline ||
        route_error (error, G_IO_ERROR_TIMED_OUT, "Speech route authorization/readback exhausted the original deadline");
}

static void
route_control_free (gpointer data)
{
    RouteControl *element = data;

    if (element->id)
        snd_ctl_elem_id_free (element->id);
    if (element->saved)
        snd_ctl_elem_value_free (element->saved);
    if (element->expected)
        snd_ctl_elem_value_free (element->expected);
    g_free (element);
}

static gboolean
route_matrix (const gchar *name)
{
    return g_str_has_prefix (name, "ADDA_DL_CH1 ") || g_str_has_prefix (name, "ADDA_DL_CH2 ") ||
        g_str_has_prefix (name, "ADDA_DL_CH3 ") || g_str_has_prefix (name, "ADDA_DL_CH4 ") ||
        g_str_has_prefix (name, "PCM_2_PB_CH1 ") || g_str_has_prefix (name, "PCM_2_PB_CH2 ") ||
        g_str_has_prefix (name, "PCM_2_PB_CH3 ") || g_str_has_prefix (name, "PCM_2_PB_CH4 ") ||
        g_str_has_prefix (name, "PCM_2_PB_CH5 ");
}

static const RouteSpec *
route_spec (const gchar *name)
{
    for (guint index = 0; index < G_N_ELEMENTS (route_specs); index++)
        if (!g_strcmp0 (name, route_specs[index].name))
            return &route_specs[index];
    return NULL;
}

static RouteControl *
route_find (Pecm30SpeechRoute *self, const gchar *name)
{
    for (guint index = 0; index < self->elements->len; index++) {
        RouteControl *element = g_ptr_array_index (self->elements, index);

        if (!g_strcmp0 (snd_ctl_elem_id_get_name (element->id), name))
            return element;
    }
    return NULL;
}

static gboolean
route_output (RouteControl *element)
{
    return element->spec && element->spec >= &route_specs[0] && element->spec <= &route_specs[2];
}

static gboolean
route_metadata (Pecm30SpeechRoute *self, RouteControl *element, GError **error)
{
    snd_ctl_elem_info_t *info;
    snd_ctl_elem_id_t *observed;
    snd_ctl_elem_type_t type = element->spec ? element->spec->type : SND_CTL_ELEM_TYPE_BOOLEAN;
    guint count = element->spec ? element->spec->count : 1;

    snd_ctl_elem_info_alloca (&info);
    snd_ctl_elem_id_alloca (&observed);
    snd_ctl_elem_info_set_id (info, element->id);
    if (!route_alsa (snd_ctl_elem_info (self->control, info), "Read locked speech route control metadata", error))
        return FALSE;
    snd_ctl_elem_info_get_id (info, observed);
    if (snd_ctl_elem_id_compare_numid (observed, element->id) || snd_ctl_elem_id_compare_set (observed, element->id) ||
        snd_ctl_elem_info_get_type (info) != type || snd_ctl_elem_info_get_count (info) != count ||
        !snd_ctl_elem_info_is_readable (info) || !snd_ctl_elem_info_is_writable (info) ||
        snd_ctl_elem_info_is_volatile (info) || !snd_ctl_elem_info_is_locked (info) || !snd_ctl_elem_info_is_owner (info))
        return route_error (error, G_IO_ERROR_INVALID_DATA, "Speech route control changed identity, schema or fd lock ownership");
    if (type == SND_CTL_ELEM_TYPE_INTEGER &&
        (snd_ctl_elem_info_get_min (info) != 0 || snd_ctl_elem_info_get_max (info) != element->spec->maximum ||
         snd_ctl_elem_info_get_step (info) > 1))
        return route_error (error, G_IO_ERROR_INVALID_DATA, "Speech route gain range differs from the MT6359 driver");
    if (type == SND_CTL_ELEM_TYPE_ENUMERATED && element->items && snd_ctl_elem_info_get_items (info) != element->items)
        return route_error (error, G_IO_ERROR_INVALID_DATA, "Speech route enum item count changed");
    return TRUE;
}

static gboolean
route_enum (Pecm30SpeechRoute *self, RouteControl *element, const gchar *name, GError **error)
{
    snd_ctl_elem_info_t *info;
    guint matches = 0;

    snd_ctl_elem_info_alloca (&info);
    snd_ctl_elem_info_set_id (info, element->id);
    if (!route_alsa (snd_ctl_elem_info (self->control, info), "Read route enum size", error))
        return FALSE;
    element->items = snd_ctl_elem_info_get_items (info);
    if (!element->items || element->items > ROUTE_MAX_ENUM_ITEMS)
        return route_error (error, G_IO_ERROR_INVALID_DATA, "Speech route enum exceeds the supported bound");
    for (guint item = 0; item < element->items; item++) {
        snd_ctl_elem_info_set_item (info, item);
        if (!route_alsa (snd_ctl_elem_info (self->control, info), "Resolve route enum by exact label", error))
            return FALSE;
        if (!g_strcmp0 (snd_ctl_elem_info_get_item_name (info), name)) {
            element->desired = item;
            matches++;
        }
    }
    return matches == 1 || route_error (error, G_IO_ERROR_INVALID_DATA, "Missing or ambiguous speech route enum label");
}

static const gchar *
route_enum_name (Pecm30SpeechRoute *self, RouteControl *element)
{
    const gchar *name = element->spec->name;

    if (!g_strcmp0 (name, "HP Mux"))
        return self->output_device == 4 || self->output_device == 8 ? "Audio Playback" : "Open";
    if (!g_strcmp0 (name, "LOL Mux"))
        return self->output_device == 2 ? "Playback" : "Open";
    if (!g_strcmp0 (name, "RCV Mux"))
        return self->output_device == 1 ? "Voice Playback" : "Open";
    return self->output_device == 4 ? element->spec->headset : element->spec->internal;
}

static long
route_desired (Pecm30SpeechRoute *self, const gchar *name)
{
    gboolean headset = self->output_device == 4;

    if (!g_strcmp0 (name, "Main Mic Switch"))
        return !headset;
    if (!g_strcmp0 (name, "Headset Mic Switch"))
        return headset;
    if (!g_strcmp0 (name, "ADDA_DL_CH1 PCM_2_CAP_CH1") || !g_strcmp0 (name, "ADDA_DL_CH2 PCM_2_CAP_CH1"))
        return self->output_device != 2;
    if (!g_strcmp0 (name, "ADDA_DL_CH3 PCM_2_CAP_CH1") || !g_strcmp0 (name, "ADDA_DL_CH4 PCM_2_CAP_CH1"))
        return self->output_device == 2;
    if (!g_strcmp0 (name, "PCM_2_PB_CH1 ADDA_UL_CH1") || !g_strcmp0 (name, "PCM_2_PB_CH2 ADDA_UL_CH1"))
        return headset;
    if (!g_strcmp0 (name, "PCM_2_PB_CH1 ADDA_UL_CH2") || !g_strcmp0 (name, "PCM_2_PB_CH2 ADDA_UL_CH2"))
        return !headset;
    return 0;
}

static gboolean
route_enumerate (Pecm30SpeechRoute *self, GError **error)
{
    snd_ctl_elem_list_t *list;
    snd_ctl_elem_id_t *id;
    guint count;
    gboolean success = FALSE;

    snd_ctl_elem_list_alloca (&list);
    snd_ctl_elem_id_alloca (&id);
    if (!route_alsa (snd_ctl_elem_list (self->control, list), "Count speech route controls", error))
        return FALSE;
    count = snd_ctl_elem_list_get_count (list);
    if (!count || count > ROUTE_MAX_ELEMENTS)
        return route_error (error, G_IO_ERROR_INVALID_DATA, "Speech control enumeration exceeds bound");
    if (!route_alsa (snd_ctl_elem_list_alloc_space (list, count), "Allocate speech route control inventory", error))
        return FALSE;
    if (!route_alsa (snd_ctl_elem_list (self->control, list), "Enumerate speech route controls", error))
        goto done;
    if (snd_ctl_elem_list_get_count (list) != count || snd_ctl_elem_list_get_used (list) != count) {
        route_error (error, G_IO_ERROR_INVALID_DATA, "Speech control inventory changed while enumerating");
        goto done;
    }
    for (guint index = 0; index < count; index++) {
        const gchar *name;
        const RouteSpec *spec;
        RouteControl *element;

        snd_ctl_elem_list_get_id (list, index, id);
        name = snd_ctl_elem_id_get_name (id);
        spec = route_spec (name);
        if (!spec && !route_matrix (name))
            continue;
        if (snd_ctl_elem_id_get_interface (id) != SND_CTL_ELEM_IFACE_MIXER ||
            snd_ctl_elem_id_get_index (id) || snd_ctl_elem_id_get_device (id) || snd_ctl_elem_id_get_subdevice (id) ||
            !snd_ctl_elem_id_get_numid (id) || route_find (self, name) || self->elements->len == ROUTE_MAX_CONTROLS) {
            route_error (error, G_IO_ERROR_INVALID_DATA, "Ambiguous or non-mixer speech route control identity");
            goto done;
        }
        for (guint previous = 0; previous < self->elements->len; previous++) {
            RouteControl *other = g_ptr_array_index (self->elements, previous);

            if (snd_ctl_elem_id_get_numid (id) == snd_ctl_elem_id_get_numid (other->id)) {
                route_error (error, G_IO_ERROR_INVALID_DATA, "Duplicate speech route control number");
                goto done;
            }
        }
        element = g_new0 (RouteControl, 1);
        element->spec = spec;
        g_ptr_array_add (self->elements, element);
        if (!route_alsa (snd_ctl_elem_id_malloc (&element->id), "Allocate route control identity", error) ||
            !route_alsa (snd_ctl_elem_value_malloc (&element->saved), "Allocate route snapshot", error) ||
            !route_alsa (snd_ctl_elem_value_malloc (&element->expected), "Allocate route readback", error))
            goto done;
        snd_ctl_elem_id_copy (element->id, id);
    }
    for (guint index = 0; index < G_N_ELEMENTS (route_specs); index++)
        if (!route_find (self, route_specs[index].name)) {
            route_error (error, G_IO_ERROR_NOT_FOUND, "Required MT6359 speech route control is absent");
            goto done;
        }
    for (guint index = 0; index < G_N_ELEMENTS (required_matrix); index++)
        if (!route_find (self, required_matrix[index])) {
            route_error (error, G_IO_ERROR_NOT_FOUND, "Required Hostless speech matrix control is absent");
            goto done;
        }
    success = TRUE;
done:
    snd_ctl_elem_list_free_space (list);
    return success;
}

static gboolean
route_read (Pecm30SpeechRoute *self, RouteControl *element, snd_ctl_elem_value_t *value, GError **error)
{
    snd_ctl_elem_value_set_id (value, element->id);
    return route_metadata (self, element, error) &&
        route_alsa (snd_ctl_elem_read (self->control, value), "Read locked speech route control", error);
}

static gboolean
route_current (Pecm30SpeechRoute *self, RouteControl *element, GError **error)
{
    snd_ctl_elem_value_t *observed;

    snd_ctl_elem_value_alloca (&observed);
    if (!route_read (self, element, observed, error))
        return FALSE;
    return snd_ctl_elem_value_compare (observed, element->expected) == 0 ||
        route_error (error, G_IO_ERROR_INVALID_DATA, "Speech route changed outside the owning control fd");
}

static gboolean
route_write (Pecm30SpeechRoute *self, RouteControl *element, snd_ctl_elem_value_t *value,
             Pecm30SpeechRouteAction action, GError **error)
{
    snd_ctl_elem_value_t *observed;

    snd_ctl_elem_value_alloca (&observed);
    if (!route_authorize (self, action, error) || !route_current (self, element, error))
        return FALSE;
    self->attempted = TRUE;
    if (!route_alsa (snd_ctl_elem_write (self->control, value), "Write locked speech route control", error) ||
        !route_authorize (self, action, error) || !route_read (self, element, observed, error))
        return FALSE;
    if (snd_ctl_elem_value_compare (value, observed))
        return route_error (error, G_IO_ERROR_INVALID_DATA, "Speech route control did not retain the requested value");
    snd_ctl_elem_value_copy (element->expected, observed);
    return TRUE;
}

static gboolean
route_set (Pecm30SpeechRoute *self, RouteControl *element, long desired, Pecm30SpeechRouteAction action, GError **error)
{
    snd_ctl_elem_value_t *value;
    guint count = element->spec ? element->spec->count : 1;

    snd_ctl_elem_value_alloca (&value);
    snd_ctl_elem_value_copy (value, element->expected);
    for (guint channel = 0; channel < count; channel++) {
        if (element->spec && element->spec->type == SND_CTL_ELEM_TYPE_ENUMERATED)
            snd_ctl_elem_value_set_enumerated (value, channel, desired);
        else
            snd_ctl_elem_value_set_integer (value, channel, desired);
    }
    return route_write (self, element, value, action, error);
}

static gboolean
route_check (Pecm30SpeechRoute *self, Pecm30SpeechRouteAction action, GError **error)
{
    if (!route_authorize (self, action, error))
        return FALSE;
    for (guint index = 0; index < self->elements->len; index++)
        if (!route_authorize (self, action, error) ||
            !route_current (self, g_ptr_array_index (self->elements, index), error))
            return FALSE;
    return route_authorize (self, action, error);
}

static gboolean
route_checkpoint (Pecm30SpeechRoute *self, GError **error)
{
    GVariantBuilder controls, snapshot;
    g_autoptr(GVariant) record = NULL;

    if (!self->checkpoint)
        return TRUE;
    g_variant_builder_init (&controls, G_VARIANT_TYPE ("a(suuax)"));
    for (guint index = 0; index < self->elements->len; index++) {
        RouteControl *element = g_ptr_array_index (self->elements, index);
        GVariantBuilder values;
        snd_ctl_elem_type_t type = element->spec ? element->spec->type : SND_CTL_ELEM_TYPE_BOOLEAN;

        g_variant_builder_init (&values, G_VARIANT_TYPE ("ax"));
        for (guint channel = 0; channel < (element->spec ? element->spec->count : 1); channel++)
            g_variant_builder_add (&values, "x", type == SND_CTL_ELEM_TYPE_ENUMERATED ?
                (gint64) snd_ctl_elem_value_get_enumerated (element->saved, channel) :
                (gint64) snd_ctl_elem_value_get_integer (element->saved, channel));
        g_variant_builder_add (&controls, "(suu@ax)", snd_ctl_elem_id_get_name (element->id),
                               snd_ctl_elem_id_get_numid (element->id), (guint) type, g_variant_builder_end (&values));
    }
    g_variant_builder_init (&snapshot, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&snapshot, "{sv}", "binding", g_variant_new_string (self->scope.binding));
    g_variant_builder_add (&snapshot, "{sv}", "epoch", g_variant_new_uint32 (self->scope.epoch));
    g_variant_builder_add (&snapshot, "{sv}", "generation", g_variant_new_uint32 (self->scope.generation));
    g_variant_builder_add (&snapshot, "{sv}", "card", g_variant_new_int32 (self->card));
    g_variant_builder_add (&snapshot, "{sv}", "output-device", g_variant_new_uint32 (self->output_device));
    g_variant_builder_add (&snapshot, "{sv}", "controls", g_variant_builder_end (&controls));
    record = g_variant_ref_sink (g_variant_builder_end (&snapshot));
    return self->checkpoint (record, self->checkpoint_data, error) && (!error || !*error);
}

gboolean
pecm30_speech_route_set_checkpoint (Pecm30SpeechRoute *self, Pecm30SpeechRouteCheckpoint checkpoint,
                                    gpointer user_data, GError **error)
{
    if (!route_thread (self, error))
        return FALSE;
    if (self->mode != ROUTE_NEW || self->checkpoint || !checkpoint)
        return route_error (error, G_IO_ERROR_BUSY, "Route checkpoint must be bound once before preparation");
    self->checkpoint = checkpoint;
    self->checkpoint_data = user_data;
    return TRUE;
}

gboolean
pecm30_speech_route_prepare (Pecm30SpeechRoute *self, GError **error)
{
    g_autoptr(GError) failure = NULL;
    snd_config_t *configuration = NULL;
    gboolean opened;

    if (!route_thread (self, error))
        return FALSE;
    if (self->mode != ROUTE_NEW)
        return route_error (error, G_IO_ERROR_PENDING, "Speech route preparation permits one explicit attempt");
    self->operation_deadline = g_get_monotonic_time () + (gint64) self->scope.timeout_ms * 1000;
    if (!route_authorize (self, PECM30_SPEECH_ROUTE_PREPARE, &failure) ||
        !route_alsa (snd_config_load_string (&configuration, "ctl.pecm30_voice { type hw card " ROUTE_CARD " }", 0),
                     "Create private voice control configuration", &failure))
        return route_fail (self, g_steal_pointer (&failure), error);
    opened = route_alsa (snd_ctl_open_lconf (&self->control, "pecm30_voice", SND_CTL_NONBLOCK, configuration),
                         "Open private voice hardware control", &failure);
    snd_config_delete (configuration);
    if (!opened || !route_authorize (self, PECM30_SPEECH_ROUTE_PREPARE, &failure) || !route_enumerate (self, &failure))
        return route_fail (self, g_steal_pointer (&failure), error);
    for (guint index = 0; index < self->elements->len; index++) {
        RouteControl *element = g_ptr_array_index (self->elements, index);

        if (!route_authorize (self, PECM30_SPEECH_ROUTE_PREPARE, &failure) ||
            !route_alsa (snd_ctl_elem_lock (self->control, element->id), "Lock voice control on the writing fd", &failure))
            return route_fail (self, g_steal_pointer (&failure), error);
        element->locked = TRUE;
    }
    for (guint index = 0; index < self->elements->len; index++) {
        RouteControl *element = g_ptr_array_index (self->elements, index);

        if (!route_authorize (self, PECM30_SPEECH_ROUTE_PREPARE, &failure) || !route_read (self, element, element->saved, &failure))
            return route_fail (self, g_steal_pointer (&failure), error);
        snd_ctl_elem_value_copy (element->expected, element->saved);
        element->desired = route_desired (self, snd_ctl_elem_id_get_name (element->id));
        if (element->spec && element->spec->type == SND_CTL_ELEM_TYPE_ENUMERATED &&
            !route_enum (self, element, route_enum_name (self, element), &failure))
            return route_fail (self, g_steal_pointer (&failure), error);
        for (guint channel = 0; channel < (element->spec ? element->spec->count : 1); channel++) {
            gboolean enumerated = element->spec && element->spec->type == SND_CTL_ELEM_TYPE_ENUMERATED;
            long value = enumerated ? (long) snd_ctl_elem_value_get_enumerated (element->saved, channel) :
                snd_ctl_elem_value_get_integer (element->saved, channel);
            long maximum = enumerated ? (long) element->items - 1 : (element->spec ? element->spec->maximum : 1);

            if (value < 0 || value > maximum) {
                route_error (&failure, G_IO_ERROR_INVALID_DATA, "Speech route snapshot contains an out-of-range control value");
                return route_fail (self, g_steal_pointer (&failure), error);
            }
        }
    }
    for (guint index = 0; index < G_N_ELEMENTS (required_matrix); index++) {
        RouteControl *element = route_find (self, required_matrix[index]);

        if (snd_ctl_elem_value_get_integer (element->saved, 0)) {
            route_error (&failure, G_IO_ERROR_BUSY, "Speech route refuses an already-connected modem matrix");
            return route_fail (self, g_steal_pointer (&failure), error);
        }
    }
    if (!route_checkpoint (self, &failure))
        return route_fail (self, g_steal_pointer (&failure), error);
    for (guint index = 0; index < 3; index++)
        if (!route_set (self, route_find (self, route_specs[index].name), 0, PECM30_SPEECH_ROUTE_PREPARE, &failure))
            return route_fail (self, g_steal_pointer (&failure), error);
    for (guint index = 0; index < self->elements->len; index++) {
        RouteControl *element = g_ptr_array_index (self->elements, index);

        if (!route_output (element) && !route_set (self, element, element->desired, PECM30_SPEECH_ROUTE_PREPARE, &failure))
            return route_fail (self, g_steal_pointer (&failure), error);
    }
    if (!route_check (self, PECM30_SPEECH_ROUTE_PREPARE, &failure))
        return route_fail (self, g_steal_pointer (&failure), error);
    self->mode = ROUTE_PREPARED;
    return TRUE;
}

gboolean
pecm30_speech_route_set_muted (Pecm30SpeechRoute *self, gboolean muted, GError **error)
{
    g_autoptr(GError) failure = NULL;
    Pecm30SpeechRouteAction action = muted ? PECM30_SPEECH_ROUTE_MUTE : PECM30_SPEECH_ROUTE_UNMUTE;
    const gchar *selected = self->output_device == 1 ? "Earpiece Switch" :
        (self->output_device == 2 ? "Speaker Switch" : "Headphone Jack Switch");

    if (!route_thread (self, error))
        return FALSE;
    if (self->mode != ROUTE_PREPARED && self->mode != ROUTE_ACTIVE)
        return route_error (error, G_IO_ERROR_CLOSED, "Speech route is not prepared or is faulted");
    self->operation_deadline = g_get_monotonic_time () + (gint64) self->scope.timeout_ms * 1000;
    if (!route_check (self, action, &failure))
        return route_fail (self, g_steal_pointer (&failure), error);
    for (guint index = 0; index < 3; index++)
        if (!route_set (self, route_find (self, route_specs[index].name),
                        !muted && !g_strcmp0 (selected, route_specs[index].name), action, &failure))
            return route_fail (self, g_steal_pointer (&failure), error);
    if (!route_check (self, action, &failure))
        return route_fail (self, g_steal_pointer (&failure), error);
    self->mode = muted ? ROUTE_PREPARED : ROUTE_ACTIVE;
    return TRUE;
}

gboolean
pecm30_speech_route_inspect (Pecm30SpeechRoute *self, Pecm30SpeechRouteInfo *info, GError **error)
{
    g_autoptr(GError) failure = NULL;

    if (!info || !route_thread (self, error))
        return info ? FALSE : route_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech route inspection needs an output");
    if (self->mode != ROUTE_PREPARED && self->mode != ROUTE_ACTIVE)
        return route_error (error, G_IO_ERROR_CLOSED, "Speech route has no current prepared hardware state");
    self->operation_deadline = g_get_monotonic_time () + (gint64) self->scope.timeout_ms * 1000;
    if (!route_check (self, PECM30_SPEECH_ROUTE_INSPECT, &failure))
        return route_fail (self, g_steal_pointer (&failure), error);
    *info = (Pecm30SpeechRouteInfo) {.card = self->card, .output_device = self->output_device,
        .locked_controls = self->elements->len, .prepared = TRUE, .muted = self->mode == ROUTE_PREPARED};
    return TRUE;
}

gboolean
pecm30_speech_route_restore (Pecm30SpeechRoute *self, GError **error)
{
    g_autoptr(GError) failure = NULL;

    if (!route_thread (self, error))
        return FALSE;
    if (self->mode != ROUTE_PREPARED)
        return route_error (error, G_IO_ERROR_CLOSED, "Speech restore requires an explicitly muted, unfaulted route");
    self->operation_deadline = g_get_monotonic_time () + (gint64) self->scope.timeout_ms * 1000;
    if (!route_check (self, PECM30_SPEECH_ROUTE_RESTORE, &failure))
        return route_fail (self, g_steal_pointer (&failure), error);
    for (guint outputs = 0; outputs < 2; outputs++)
        for (guint index = self->elements->len; index > 0; index--) {
            RouteControl *element = g_ptr_array_index (self->elements, index - 1);

            if (route_output (element) == (outputs != 0) &&
                !route_write (self, element, element->saved, PECM30_SPEECH_ROUTE_RESTORE, &failure))
                return route_fail (self, g_steal_pointer (&failure), error);
        }
    if (!route_check (self, PECM30_SPEECH_ROUTE_RESTORE, &failure))
        return route_fail (self, g_steal_pointer (&failure), error);
    for (guint index = self->elements->len; index > 0; index--) {
        RouteControl *element = g_ptr_array_index (self->elements, index - 1);

        if (!route_authorize (self, PECM30_SPEECH_ROUTE_RESTORE, &failure) ||
            !route_alsa (snd_ctl_elem_unlock (self->control, element->id), "Release restored voice control fd lock", &failure))
            return route_fail (self, g_steal_pointer (&failure), error);
        element->locked = FALSE;
    }
    if (!route_authorize (self, PECM30_SPEECH_ROUTE_RESTORE, &failure))
        return route_fail (self, g_steal_pointer (&failure), error);
    {
        int result = snd_ctl_close (self->control);

        self->control = NULL;
        if (!route_alsa (result, "Close restored voice control", &failure) ||
            !route_authorize (self, PECM30_SPEECH_ROUTE_RESTORE, &failure))
            return route_fail (self, g_steal_pointer (&failure), error);
    }
    self->restored = TRUE;
    self->mode = ROUTE_RESTORED;
    return TRUE;
}

GVariant *
pecm30_speech_route_snapshot (Pecm30SpeechRoute *self)
{
    const gchar *modes[] = {"new", "prepared-muted", "active", "faulted", "restored"};
    GVariantBuilder status;
    guint locked = 0;

    for (guint index = 0; index < self->elements->len; index++)
        locked += ((RouteControl *) g_ptr_array_index (self->elements, index))->locked;
    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&status, "{sv}", "phase", g_variant_new_string (modes[self->mode]));
    g_variant_builder_add (&status, "{sv}", "card", g_variant_new_int32 (self->card));
    g_variant_builder_add (&status, "{sv}", "output-device", g_variant_new_uint32 (self->output_device));
    g_variant_builder_add (&status, "{sv}", "locked-controls", g_variant_new_uint32 (locked));
    g_variant_builder_add (&status, "{sv}", "attempted", g_variant_new_boolean (self->attempted));
    g_variant_builder_add (&status, "{sv}", "restored", g_variant_new_boolean (self->restored));
    g_variant_builder_add (&status, "{sv}", "ownership-barrier-proved", g_variant_new_boolean (FALSE));
    g_variant_builder_add (&status, "{sv}", "modem-or-acoustic-success-proved", g_variant_new_boolean (FALSE));
    if (self->failure)
        g_variant_builder_add (&status, "{sv}", "failure", g_variant_new_string (self->failure));
    return g_variant_ref_sink (g_variant_builder_end (&status));
}

gboolean
pecm30_speech_route_force_quiet (Pecm30SpeechRoute *self, GError **error)
{
    g_autoptr(GError) first_failure = NULL;

    if (!route_thread (self, error))
        return FALSE;
    if (!self->attempted || !self->control || self->mode == ROUTE_RESTORED)
        return route_error (error, G_IO_ERROR_CLOSED, "Emergency quiet requires a retained attempted route owner");
    self->operation_deadline = g_get_monotonic_time () + (gint64) self->scope.timeout_ms * 1000;
    self->mode = ROUTE_FAULTED;
    if (!self->failure)
        self->failure = g_strdup ("Emergency output mute does not prove media/PCM/MD restoration");
    for (guint index = 0; index < 3; index++) {
        RouteControl *element = route_find (self, route_specs[index].name);
        g_autoptr(GError) failure = NULL;
        snd_ctl_elem_value_t *value, *observed;

        snd_ctl_elem_value_alloca (&value);
        snd_ctl_elem_value_alloca (&observed);
        if (!element || !element->locked)
            route_error (&failure, G_IO_ERROR_CLOSED, "Emergency mute does not own an output control fd lock");
        else if (route_authorize (self, PECM30_SPEECH_ROUTE_MUTE, &failure) && route_read (self, element, value, &failure)) {
            snd_ctl_elem_value_set_integer (value, 0, 0);
            if (route_authorize (self, PECM30_SPEECH_ROUTE_MUTE, &failure) &&
                route_alsa (snd_ctl_elem_write (self->control, value), "Emergency mute owned output", &failure) &&
                route_authorize (self, PECM30_SPEECH_ROUTE_MUTE, &failure) && route_read (self, element, observed, &failure)) {
                if (snd_ctl_elem_value_get_integer (observed, 0))
                    route_error (&failure, G_IO_ERROR_INVALID_DATA, "Emergency output mute has no zero readback");
                else
                    snd_ctl_elem_value_copy (element->expected, observed);
            }
        }
        if (failure && !first_failure)
            first_failure = g_steal_pointer (&failure);
    }
    if (first_failure) {
        g_propagate_error (error, g_steal_pointer (&first_failure));
        return FALSE;
    }
    return route_authorize (self, PECM30_SPEECH_ROUTE_MUTE, error);
}

void
pecm30_speech_route_free (Pecm30SpeechRoute *self)
{
    if (!self)
        return;
    if (self->control) {
        if (self->attempted && self->thread == g_thread_self ())
            pecm30_speech_route_force_quiet (self, NULL);
        snd_ctl_close (self->control);
    }
    g_ptr_array_unref (self->elements);
    g_weak_ref_clear (&self->owner);
    g_thread_unref (self->thread);
    g_free ((gchar *) self->scope.binding);
    g_free (self->failure);
    g_free (self);
}

Pecm30SpeechRoute *
pecm30_speech_route_new (GObject *owner, const Pecm30SpeechScope *scope, int card, guint32 output_device,
                         Pecm30SpeechRouteAuthorize authorize, GError **error)
{
    Pecm30SpeechRoute *self;

    if (!G_IS_OBJECT (owner) || !scope || !scope->binding || !scope->binding[0] || !scope->epoch ||
        !scope->generation || scope->timeout_ms < 100 || scope->timeout_ms > 120000 || card < 0 || !authorize ||
        (output_device != 1 && output_device != 2 && output_device != 4 && output_device != 8)) {
        route_error (error, G_IO_ERROR_INVALID_ARGUMENT, "Speech route requires an explicit physical/card/profile scope and ownership authorizer");
        return NULL;
    }
    self = g_new0 (Pecm30SpeechRoute, 1);
    g_weak_ref_init (&self->owner, owner);
    self->thread = g_thread_ref (g_thread_self ());
    self->scope = *scope;
    self->scope.binding = g_strdup (scope->binding);
    self->card = card;
    self->output_device = output_device;
    self->authorize = authorize;
    self->elements = g_ptr_array_new_with_free_func (route_control_free);
    return self;
}

#include <config.h>
#include "mm-speech-platform-pecm30.h"
#include "mm-speech-pecm30.h"
#include "pecm30-speech-platform.h"
#include "pecm30-ims-control-lease.h"

static void
speech_platform_status (MMBaseModem *modem, const gchar *state, Pecm30SpeechPlatform *platform, const GError *error)
{
    GVariantBuilder status;

    g_variant_builder_init (&status, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&status, "{sv}", "state", g_variant_new_string (state));
    g_variant_builder_add (&status, "{sv}", "requires-cold-opt-in", g_variant_new_boolean (TRUE));
    g_variant_builder_add (&status, "{sv}", "negotiated-profile", g_variant_new_boolean (FALSE));
    if (platform && pecm30_speech_platform_enabled (platform)) {
        const Pecm30SpeechScope *scope = pecm30_speech_platform_scope (platform);
        g_autoptr(GVariant) profile = pecm30_speech_platform_configured_profile (platform);

        g_variant_builder_add (&status, "{sv}", "configured-profile", profile);
        g_variant_builder_add (&status, "{sv}", "epoch", g_variant_new_uint32 (scope->epoch));
        g_variant_builder_add (&status, "{sv}", "generation", g_variant_new_uint32 (scope->generation));
    }
    if (error)
        g_variant_builder_add (&status, "{sv}", "failure", g_variant_new_string (error->message));
    g_object_set_data_full (G_OBJECT (modem), "pecm30-speech-platform-status",
        g_variant_ref_sink (g_variant_builder_end (&status)), (GDestroyNotify) g_variant_unref);
}

static void
speech_idle_claimed (GObject *modem, Pecm30SpeechBackend *backend)
{
    Pecm30SpeechPlatform *platform = g_object_get_data (modem, "pecm30-speech-platform");

    if (!platform || !g_object_get_data (modem, "pecm30-speech-claim-guard"))
        return;
    speech_platform_status (MM_BASE_MODEM (modem), "claimed-idle", platform, NULL);
    g_object_set_data (modem, "pecm30-speech-claim-guard", NULL);
}

static void
speech_connection_ready (MMBaseModem *modem, GParamSpec *property, gpointer data)
{
    g_autoptr(GDBusConnection) bus = NULL;
    g_autoptr(Pecm30SpeechPlatform) platform = NULL;
    g_autoptr(GError) error = NULL;

    g_object_get (modem, MM_BASE_MODEM_CONNECTION, &bus, NULL);
    if (!bus)
        return;
    g_signal_handlers_disconnect_by_func (modem, speech_connection_ready, NULL);
    platform = pecm30_speech_platform_new (bus, pecm30_ims_control_binding_load, &error);
    if (!platform) {
        if (!error)
            error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Cold speech factory did not create an owner");
        speech_platform_status (modem, "failed", NULL, error);
        return;
    }
    if (!pecm30_speech_platform_enabled (platform)) {
        speech_platform_status (modem, "passive", platform, NULL);
        return;
    }
    if (!pecm30_mm_speech_bind (modem, pecm30_speech_platform_scope (platform),
        pecm30_speech_platform_get_ops (), platform, g_object_unref, &error)) {
        speech_platform_status (modem, "failed", platform, error);
        return;
    }
    g_object_set_data_full (G_OBJECT (modem), "pecm30-speech-platform", g_object_ref (platform), g_object_unref);
    if (pecm30_speech_platform_claim_on_bind (platform)) {
        Pecm30SpeechStartGuard *guard = pecm30_speech_lifecycle_acquire_start_guard (G_OBJECT (modem), &error);

        if (guard) {
            g_object_set_data_full (G_OBJECT (modem), "pecm30-speech-claim-guard", guard,
                                    (GDestroyNotify) pecm30_speech_lifecycle_start_guard_free);
            pecm30_speech_platform_watch_idle (platform, G_OBJECT (modem), G_CALLBACK (speech_idle_claimed));
        }
        if (!guard || !pecm30_speech_platform_begin_idle_claim (platform, &error))
            speech_platform_status (modem, "failed", platform, error);
        else
            speech_platform_status (modem, "claiming-idle", platform, NULL);
    } else
        speech_platform_status (modem, "bound", platform, NULL);
    g_steal_pointer (&platform);
}

void
pecm30_mm_speech_platform_setup (MMBaseModem *modem)
{
    if (g_object_get_data (G_OBJECT (modem), "pecm30-speech-platform-seen"))
        return;
    g_object_set_data (G_OBJECT (modem), "pecm30-speech-platform-seen", GINT_TO_POINTER (1));
    speech_platform_status (modem, "waiting-connection", NULL, NULL);
    g_signal_connect (modem, "notify::" MM_BASE_MODEM_CONNECTION, G_CALLBACK (speech_connection_ready), NULL);
    speech_connection_ready (modem, NULL, NULL);
}

void
pecm30_mm_speech_platform_dispose (MMBaseModem *modem)
{
    g_signal_handlers_disconnect_by_func (modem, speech_connection_ready, NULL);
    g_object_set_data (G_OBJECT (modem), "pecm30-speech-platform-seen", GINT_TO_POINTER (1));
    g_object_set_data (G_OBJECT (modem), "pecm30-speech-claim-guard", NULL);
    g_object_set_data (G_OBJECT (modem), "pecm30-speech-platform", NULL);
    speech_platform_status (modem, "disposed", NULL, NULL);
}

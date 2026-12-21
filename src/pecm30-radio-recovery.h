#ifndef PECM30_RADIO_RECOVERY_H
#define PECM30_RADIO_RECOVERY_H

#include <glib.h>

typedef struct {
    gint64 lost_since;
    gint64 next_attempt;
    guint attempts;
} Pecm30RadioRecovery;

static inline gboolean
pecm30_radio_recovery_automatic (const gchar *response)
{
    return response && g_regex_match_simple (
        "\\A\\s*\\+COPS:\\s*0(?:\\s*,\\s*[0-2]\\s*,\\s*(?:\"[^\"\\r\\n]*\"|[0-9]+)"
        "(?:\\s*,\\s*[0-9]{1,2})?)?\\s*\\z", response, 0, 0);
}

static inline gboolean
pecm30_radio_recovery_due (Pecm30RadioRecovery *policy, gint64 now,
                           gboolean registered, gboolean unregistered, gboolean eligible)
{
    if (registered || !unregistered || !eligible) {
        policy->lost_since = 0;
        policy->next_attempt = 0;
        return FALSE;
    }
    if (policy->attempts >= 3)
        return FALSE;
    if (!policy->lost_since || now < policy->lost_since) {
        policy->lost_since = now;
        policy->next_attempt = now + 180 * G_USEC_PER_SEC;
        return FALSE;
    }
    if (now < policy->next_attempt)
        return FALSE;
    return TRUE;
}

static inline gboolean
pecm30_radio_recovery_step (Pecm30RadioRecovery *policy, gint64 now,
                            gboolean registered, gboolean unregistered, gboolean eligible)
{
    if (!pecm30_radio_recovery_due (policy, now, registered, unregistered, eligible))
        return FALSE;
    policy->attempts++;
    policy->next_attempt = now + ((gint64) 180 << policy->attempts) * G_USEC_PER_SEC;
    return TRUE;
}

#endif

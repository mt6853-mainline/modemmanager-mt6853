#ifndef PECM30_APN_PROTOCOL_H
#define PECM30_APN_PROTOCOL_H

#include <gio/gio.h>

typedef enum {
    PECM30_APN_IMS,
    PECM30_APN_DEFAULT,
    PECM30_APN_PROFILE_COUNT,
} Pecm30ApnProfile;

static inline const gchar *
pecm30_apn_command (Pecm30ApnProfile profile, guint step)
{
    static const gchar *commands[PECM30_APN_PROFILE_COUNT][4] = {
        { "+EAPNLOCK=1", "+EAPNSET=\"ims\",1,\"\",\"\"",
          "+EAPNSET=\"ims\",2,\"type=ims;protocol=IPV4V6;roaming_protocol=IPV4V6;authtype=0;carrier_enabled=1;max_conns=0;max_conns_time=0;wait_time=0;bearer_bitmask=2147352575;inactive_timer=0\"",
          "+EAPNLOCK=0" },
        { "+EAPNLOCK=1", "+EAPNSET=\"cmnet\",1,\"\",\"\"",
          "+EAPNSET=\"cmnet\",2,\"type=default;protocol=IPV4V6;roaming_protocol=IPV4V6;authtype=0;carrier_enabled=1;max_conns=0;max_conns_time=0;wait_time=0;bearer_bitmask=2147352575;inactive_timer=0\"",
          "+EAPNLOCK=0" },
    };

    if ((guint) profile >= PECM30_APN_PROFILE_COUNT || step >= G_N_ELEMENTS (commands[0]))
        return NULL;
    return commands[profile][step];
}

static inline gboolean
pecm30_apn_empty_result (const gchar *response)
{
    if (!response || strlen (response) > 32)
        return FALSE;
    for (const gchar *cursor = response; *cursor; cursor++)
        if (*cursor != ' ' && *cursor != '\t' && *cursor != '\r' && *cursor != '\n')
            return FALSE;
    return TRUE;
}

#endif

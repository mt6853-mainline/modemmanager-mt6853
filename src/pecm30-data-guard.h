#ifndef PECM30_DATA_GUARD_H
#define PECM30_DATA_GUARD_H

#include <gio/gio.h>

static inline gboolean
pecm30_native_data_command (const gchar *command)
{
    return g_regex_match_simple (
        "\\AAT(?:\\+(?:CPIN\\?|CEREG\\?|CGATT\\?|EDALLOW=(?:1|2,1)|ECNCFG=1,0,,0|EIFCONFIG=3|"
        "EAPNACT=(?:1,\"cmnet\",\"default\",0|0,[1-9][0-9]*,1)|"
        "EPDN=[1-9][0-9]*,\"(?:ifst\",20|addr\")|EIF=100,\"ifst\",\"(?:up\",[13]|down\",0)))?\\z",
        command, 0, 0);
}

#endif

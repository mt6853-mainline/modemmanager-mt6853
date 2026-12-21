#ifndef PECM30_SPEECH_CONTROL_CORE_H
#define PECM30_SPEECH_CONTROL_CORE_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/errno.h>
#else
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#endif

static inline int pecm30_speech_control_kind(uint16_t identifier)
{
    switch (identifier) {
    case 0x2f00:
    case 0x2f01:
    case 0x2f05:
    case 0x2f09:
        return 0;
    case 0x2f02:
    case 0x2f03:
    case 0x2f08:
    case 0x2f0a:
        return 1;
    case 0x2f2b:
    case 0x2f7b:
        return 2;
    default:
        return -EOPNOTSUPP;
    }
}

static inline bool pecm30_speech_control_value_valid(uint16_t identifier, uint16_t value)
{
    if (identifier == 0x2f00 || identifier == 0x2f01 || identifier == 0x2f05)
        return true;
    return pecm30_speech_control_kind(identifier) >= 0 &&
        pecm30_speech_control_kind(identifier) < 2 && value <= 1;
}

#endif

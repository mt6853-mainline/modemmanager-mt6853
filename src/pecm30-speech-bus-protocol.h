#ifndef PECM30_SPEECH_BUS_PROTOCOL_H
#define PECM30_SPEECH_BUS_PROTOCOL_H

#include <stdint.h>

#define PECM30_BUS_PROTOCOL 0x50425331U
#define PECM30_BUS_RUNTIME_FD 3
#define PECM30_BUS_CHANNEL_FD 4
#define PECM30_BUS_EXEC_FD 5

typedef struct {
    uint32_t version;
    uint32_t failure;
    uint32_t uid;
    uint32_t gid;
    uint32_t peer_pid;
    uint32_t reserved;
    uint64_t runtime_device;
    uint64_t runtime_inode;
    char guid[33];
    char padding[7];
} Pecm30BusPacket;

_Static_assert (sizeof (Pecm30BusPacket) == 80, "Unexpected private bus handoff layout");

#endif

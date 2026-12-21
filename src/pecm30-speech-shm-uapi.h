#ifndef PECM30_SPEECH_SHM_UAPI_H
#define PECM30_SPEECH_SHM_UAPI_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define PECM30_SPEECH_SHM_ABI 1U
#define PECM30_SPEECH_SHM_ALIVE (1U << 0)
#define PECM30_SPEECH_SHM_READY (1U << 1)
#define PECM30_SPEECH_SHM_PARAMS_COPIED (1U << 2)
#define PECM30_SPEECH_SHM_VOICE_STARTED (1U << 3)
#define PECM30_SPEECH_SHM_USIP_READY (1U << 4)

struct pecm30_speech_shm_request {
	__u32 version;
	__u32 epoch;
	__u32 generation;
	__u32 flags;
	__aligned_u64 data;
	__u32 length;
	__u32 write_index;
	__u32 next_index;
	__u16 header_version;
	__u16 modem_version;
	__u32 reserved[2];
};

#define PECM30_SPEECH_SHM_INFO _IOWR('P', 0x50, struct pecm30_speech_shm_request)
#define PECM30_SPEECH_SHM_INIT _IOWR('P', 0x51, struct pecm30_speech_shm_request)
#define PECM30_SPEECH_SHM_PARAMS _IOWR('P', 0x52, struct pecm30_speech_shm_request)
#define PECM30_SPEECH_USIP_INFO _IOWR('P', 0x53, struct pecm30_speech_shm_request)
#define PECM30_SPEECH_USIP_INIT _IOWR('P', 0x54, struct pecm30_speech_shm_request)
#define PECM30_SPEECH_USIP_PARAMS _IOWR('P', 0x55, struct pecm30_speech_shm_request)

#endif

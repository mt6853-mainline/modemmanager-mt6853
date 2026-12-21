#ifndef PECM30_SPEECH_CALL_UAPI_H
#define PECM30_SPEECH_CALL_UAPI_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define PECM30_SPEECH_CALL_ABI 1U
#define PECM30_SPEECH_CALL_MANAGED (1U << 0)
#define PECM30_SPEECH_CALL_STOP_REQUESTED (1U << 1)
#define PECM30_SPEECH_CALL_LAST_ASYNC (1U << 2)
#define PECM30_SPEECH_CALL_PARAMETERS_STAGED (1U << 3)
#define PECM30_SPEECH_CALL_ON_CANCELLED (1U << 4)
#define PECM30_SPEECH_CALL_RELEASED (1U << 5)
#define PECM30_SPEECH_CALL_IDLE 0U
#define PECM30_SPEECH_CALL_ON_QUEUED 1U
#define PECM30_SPEECH_CALL_ON_WAIT 2U
#define PECM30_SPEECH_CALL_ACTIVE 3U
#define PECM30_SPEECH_CALL_OFF_QUEUED 4U
#define PECM30_SPEECH_CALL_OFF_WAIT 5U
#define PECM30_SPEECH_CALL_RESET_REQUIRED 6U
#define PECM30_SPEECH_CALL_CONTROL_QUEUED 7U
#define PECM30_SPEECH_CALL_CONTROL_WAIT 8U
#define PECM30_SPEECH_CALL_CANCEL_RESET_REQUIRED 9U

struct pecm30_speech_call_request {
	__u32 version;
	__u32 epoch;
	__u32 generation;
	__u32 flags;
	__u32 phase;
	__u32 pending_id;
	__u32 last_ack_id;
	__u32 timeout_ms;
	__aligned_u64 call_id;
	__aligned_u64 transaction_id;
	__u32 last_ack_param16;
	__u32 last_ack_param32;
	__u32 reserved[2];
};

#define PECM30_SPEECH_CALL_INFO _IOWR('P', 0x56, struct pecm30_speech_call_request)
#define PECM30_SPEECH_CALL_CLAIM _IOWR('P', 0x57, struct pecm30_speech_call_request)
#define PECM30_SPEECH_CALL_CANCEL _IOWR('P', 0x58, struct pecm30_speech_call_request)
#define PECM30_SPEECH_CALL_RESET _IOWR('P', 0x59, struct pecm30_speech_call_request)

#define PECM30_SPEECH_STAGE_ABI 1U

struct pecm30_speech_stage_request {
	__u32 version;
	__u32 epoch;
	__u32 generation;
	__u32 flags;
	__aligned_u64 call_id;
	__aligned_u64 transaction_id;
	__aligned_u64 data;
	__u32 length;
	__u32 write_index;
	__u32 next_index;
	__u32 output_device;
	__u16 header_version;
	__u16 modem_version;
	__u32 reserved;
};

#define PECM30_SPEECH_USIP_STAGE _IOWR('P', 0x5a, struct pecm30_speech_stage_request)
#define PECM30_SPEECH_CALL_RELEASE _IOWR('P', 0x5b, struct pecm30_speech_call_request)

#endif

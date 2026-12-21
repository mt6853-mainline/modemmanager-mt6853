#ifndef PECM30_SPEECH_INFO_H
#define PECM30_SPEECH_INFO_H

#include <stddef.h>
#include <stdint.h>

#include "pecm30-speech-shm-uapi.h"
#include "pecm30-speech-call-uapi.h"

#define PECM30_SPEECH_INFO_SIZE 128U
#define PECM30_SPEECH_INFO_PAYLOAD_TYPE 25U

struct pecm30_speech_info_config {
    uint32_t sample_rate;
    uint32_t output_device;
    uint32_t smartpa_delay_us;
    uint16_t enhancement;
    uint8_t application;
    uint8_t mute_info;
    uint8_t dual_smartpa;
    uint8_t smartpa_echo_ref;
    uint8_t loopback_flags;
    uint8_t loopback_delay;
};

int pecm30_speech_info_encode(const struct pecm30_speech_info_config *config,
                              uint32_t epoch, uint32_t generation,
                              const struct pecm30_speech_shm_request *receipt,
                              const void *parameters, size_t length,
                              uint8_t *output, size_t capacity);

int pecm30_speech_info_encode_staged(const struct pecm30_speech_info_config *config,
                                     uint32_t epoch, uint32_t generation, uint64_t call_id,
                                     uint64_t transaction_id, const struct pecm30_speech_stage_request *stage,
                                     const void *parameters, size_t length, uint8_t *output, size_t capacity);

#endif

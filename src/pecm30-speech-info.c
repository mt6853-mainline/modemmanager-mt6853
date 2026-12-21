#include "pecm30-speech-info.h"
#include "pecm30-speech-usip-core.h"

static uint16_t info_read16(const uint8_t *bytes)
{
    return (uint16_t)bytes[0] | (uint16_t)((uint16_t)bytes[1] << 8);
}

static void info_write16(uint8_t *bytes, uint16_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
}

static int speech_info_encode(const struct pecm30_speech_info_config *config,
                              uint32_t epoch, uint32_t generation,
                              const struct pecm30_speech_shm_request *receipt,
                              const void *parameters, size_t length,
                              uint8_t *output, size_t capacity, bool live)
{
    const uint32_t required = PECM30_SPEECH_SHM_ALIVE | PECM30_SPEECH_SHM_READY |
        PECM30_SPEECH_SHM_PARAMS_COPIED | PECM30_SPEECH_SHM_USIP_READY |
        (live ? PECM30_SPEECH_SHM_VOICE_STARTED : 0);
    const uint8_t *blob = parameters;
    uint8_t encoded[PECM30_SPEECH_INFO_SIZE] = {0};
    uint16_t external_device = 0;

    if (!config || !receipt || !parameters || !output || !epoch || !generation)
        return -EINVAL;
    if (capacity < sizeof(encoded) || length != PECM30_SPEECH_USIP_BLOB_SIZE ||
        receipt->length != length)
        return -EMSGSIZE;
    if (receipt->version != PECM30_SPEECH_SHM_ABI || receipt->reserved[0] || receipt->reserved[1])
        return -EINVAL;
    if (receipt->epoch != epoch || receipt->generation != generation)
        return -ESTALE;
    if (receipt->header_version != 0xaa55 || receipt->modem_version != 0x3000)
        return -EOPNOTSUPP;
    if (!live && (receipt->flags & PECM30_SPEECH_SHM_VOICE_STARTED))
        return -EBUSY;
    if (receipt->flags != required)
        return -EAGAIN;
    if (receipt->write_index > PECM30_SPEECH_USIP_PARAM_SIZE - 16U - length ||
        receipt->next_index != (receipt->write_index + length) % PECM30_SPEECH_USIP_PARAM_SIZE)
        return -ERANGE;
    if (info_read16(blob + 3072) != 1 || info_read16(blob + 3074) != 11 ||
        info_read16(blob + 3076) != 0x1010 || info_read16(blob + 3078) ||
        info_read16(blob + 3084) != config->output_device ||
        info_read16(blob + 3088) != 12 || info_read16(blob + 3114) != 16 ||
        info_read16(blob + 3208) != 0x0b0b)
        return -EBADMSG;
    if ((config->application != 0 && config->application != 2) ||
        config->dual_smartpa > 1 || config->smartpa_echo_ref > 1 || config->loopback_flags > 3 ||
        (config->application == 0 && (config->loopback_flags || config->loopback_delay)))
        return -EINVAL;
    switch (config->sample_rate) {
    case 8000:
        encoded[2] = 0;
        break;
    case 16000:
        encoded[2] = 1;
        break;
    case 32000:
        encoded[2] = 2;
        break;
    case 48000:
        encoded[2] = 3;
        break;
    default:
        return -EOPNOTSUPP;
    }
    switch (config->output_device) {
    case 1:
        external_device = config->smartpa_echo_ref ? 3 : 0;
        break;
    case 2:
        external_device = config->smartpa_echo_ref ? (config->dual_smartpa ? 7 : 3) : 0;
        break;
    case 4:
    case 8:
        external_device = 6;
        break;
    default:
        return -EOPNOTSUPP;
    }
    if (external_device == 3 || external_device == 7) {
        if (config->smartpa_delay_us / 1000U > 64)
            return -ERANGE;
        encoded[16] = (uint8_t)(config->smartpa_delay_us / 1000U);
    }
    encoded[0] = config->application;
    encoded[4] = 2;
    encoded[5] = 1;
    info_write16(encoded + 10, external_device);
    if (config->application == 2) {
        encoded[12] = config->loopback_flags ^ 3U;
        encoded[13] = config->loopback_delay;
    }
    encoded[17] = config->mute_info;
    info_write16(encoded + 18, config->enhancement);
    pecm30_shm_put32(encoded + 20, receipt->length);
    pecm30_shm_put32(encoded + 24, receipt->write_index);
    memcpy(encoded + 28, blob + 3090, 24);
    memcpy(encoded + 52, blob + 3116, 32);
    encoded[84] = config->dual_smartpa ? 2 : 1;
    memcpy(output, encoded, sizeof(encoded));
    return 0;
}

int pecm30_speech_info_encode(const struct pecm30_speech_info_config *config,
                              uint32_t epoch, uint32_t generation,
                              const struct pecm30_speech_shm_request *receipt,
                              const void *parameters, size_t length,
                              uint8_t *output, size_t capacity)
{
    return speech_info_encode(config, epoch, generation, receipt, parameters, length, output, capacity, false);
}

int pecm30_speech_info_encode_staged(const struct pecm30_speech_info_config *config,
                                     uint32_t epoch, uint32_t generation, uint64_t call_id,
                                     uint64_t transaction_id, const struct pecm30_speech_stage_request *stage,
                                     const void *parameters, size_t length, uint8_t *output, size_t capacity)
{
    struct pecm30_speech_shm_request receipt;

    if (!config || !stage || !call_id || !transaction_id)
        return -EINVAL;
    if (stage->version != PECM30_SPEECH_STAGE_ABI || stage->reserved)
        return -EINVAL;
    if (stage->call_id != call_id || stage->transaction_id != transaction_id)
        return -ESTALE;
    if (stage->output_device != config->output_device)
        return -EBADMSG;
    receipt = (struct pecm30_speech_shm_request){.version = PECM30_SPEECH_SHM_ABI,
        .epoch = stage->epoch, .generation = stage->generation, .flags = stage->flags,
        .data = stage->data, .length = stage->length, .write_index = stage->write_index,
        .next_index = stage->next_index, .header_version = stage->header_version,
        .modem_version = stage->modem_version};
    return speech_info_encode(config, epoch, generation, &receipt, parameters, length, output, capacity, true);
}

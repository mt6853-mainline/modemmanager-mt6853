#include "pecm30-speech-protocol.h"

#include <errno.h>
#include <string.h>

static uint16_t read16(const uint8_t *buffer)
{
    return (uint16_t)buffer[0] | (uint16_t)((uint16_t)buffer[1] << 8);
}

static uint32_t read32(const uint8_t *buffer)
{
    return (uint32_t)read16(buffer) | ((uint32_t)read16(buffer + 2) << 16);
}

static void write16(uint8_t *buffer, uint16_t value)
{
    buffer[0] = (uint8_t)value;
    buffer[1] = (uint8_t)(value >> 8);
}

static void write32(uint8_t *buffer, uint32_t value)
{
    write16(buffer, (uint16_t)value);
    write16(buffer + 2, (uint16_t)(value >> 16));
}

int pecm30_speech_encode_ap_user(const struct pecm30_speech_message *message,
                                uint8_t *output, size_t capacity, size_t *output_size)
{
    size_t required;

    if (!output_size)
        return -EINVAL;
    *output_size = 0;
    if (!message || !output || (message->message_id >> 8) != 0x2f)
        return -EINVAL;
    if (message->buffer_type == PECM30_SPEECH_MAILBOX)
        required = 16;
    else if (message->buffer_type == PECM30_SPEECH_PAYLOAD) {
        if (!message->payload || message->payload_size > PECM30_SPEECH_AP_PAYLOAD_MAX)
            return -EINVAL;
        required = 22U + message->payload_size;
    } else
        return -EINVAL;
    if (capacity < required)
        return -EMSGSIZE;
    if (message->buffer_type == PECM30_SPEECH_MAILBOX) {
        write32(output, UINT32_MAX);
        write16(output + 4, message->param16);
        write16(output + 6, message->message_id);
        write32(output + 8, 5);
        write32(output + 12, message->param32);
    } else {
        memmove(output + 22, message->payload, message->payload_size);
        write32(output, 0);
        write32(output + 4, (uint32_t)message->payload_size + 6U);
        write32(output + 8, 5);
        write16(output + 12, (uint16_t)(message->payload_size + 6U));
        write16(output + 14, message->message_id);
        write16(output + 16, 0xa2a2);
        write16(output + 18, message->payload_type);
        write16(output + 20, message->payload_size);
    }
    *output_size = required;
    return 0;
}

int pecm30_speech_decode_md(const uint8_t *packet, size_t packet_size,
                            struct pecm30_speech_message *message)
{
    struct pecm30_speech_message decoded = {0};

    if (!packet || !message)
        return -EINVAL;
    if (packet_size < 16 || packet_size > PECM30_SPEECH_PACKET_MAX || read16(packet + 8) != 4)
        return -EBADMSG;
    decoded.sequence = read16(packet + 10);
    if (read32(packet) == UINT32_MAX) {
        if (packet_size != 16)
            return -EBADMSG;
        decoded.buffer_type = PECM30_SPEECH_MAILBOX;
        decoded.message_id = read16(packet + 6);
        decoded.param16 = read16(packet + 4);
        decoded.param32 = read32(packet + 12);
    } else {
        if (packet_size < 26 || read32(packet + 4) != packet_size ||
            read16(packet + 16) != 0x1234)
            return -EBADMSG;
        decoded.buffer_type = PECM30_SPEECH_PAYLOAD;
        decoded.message_id = read16(packet + 14);
        decoded.payload_type = read16(packet + 18);
        decoded.payload_size = read16(packet + 20);
        if (decoded.payload_size > PECM30_SPEECH_MD_PAYLOAD_MAX ||
            packet_size != 26U + decoded.payload_size)
            return -EBADMSG;
        decoded.payload_index = read16(packet + 22);
        decoded.payload_total_index = read16(packet + 24);
        decoded.payload = packet + 26;
    }
    if ((decoded.message_id >> 8) != 0xaf)
        return -EBADMSG;
    *message = decoded;
    return 0;
}

bool pecm30_speech_ack_ids_match(uint16_t request, uint16_t response)
{
    return (request >> 8) == 0x2f && (response >> 8) == 0xaf &&
           (uint16_t)(request | 0x8000U) == response;
}

int pecm30_speech_parse_md_alive(const struct pecm30_speech_message *message,
                                struct pecm30_speech_modem_version *version)
{
    struct pecm30_speech_modem_version decoded;

    if (!message || !version)
        return -EINVAL;
    if (message->message_id != PECM30_SPEECH_MD_ALIVE ||
        message->buffer_type != PECM30_SPEECH_PAYLOAD || !message->payload ||
        message->payload_type != 26 || message->payload_size != 32 ||
        message->payload_index != message->payload_total_index)
        return -EBADMSG;
    decoded.header_version = read16(message->payload);
    decoded.modem_version = read16(message->payload + 2);
    memcpy(decoded.opaque, message->payload + 4, sizeof(decoded.opaque));
    *version = decoded;
    return 0;
}

#ifndef PECM30_SPEECH_PROTOCOL_H
#define PECM30_SPEECH_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PECM30_SPEECH_PACKET_MAX 3456U
#define PECM30_SPEECH_AP_PAYLOAD_MAX 3434U
#define PECM30_SPEECH_MD_PAYLOAD_MAX 3430U
#define PECM30_SPEECH_ON 0x2f20U
#define PECM30_SPEECH_OFF 0x2f21U
#define PECM30_SPEECH_MD_ALIVE 0xafa0U
#define PECM30_SPEECH_MD_ALIVE_ACK 0x2fa0U

enum pecm30_speech_buffer_type {
    PECM30_SPEECH_MAILBOX,
    PECM30_SPEECH_PAYLOAD,
};

struct pecm30_speech_message {
    enum pecm30_speech_buffer_type buffer_type;
    uint16_t message_id;
    uint16_t param16;
    uint32_t param32;
    uint16_t payload_type;
    uint16_t payload_size;
    const uint8_t *payload;
    uint16_t payload_index;
    uint16_t payload_total_index;
    uint16_t sequence;
};

struct pecm30_speech_modem_version {
    uint16_t header_version;
    uint16_t modem_version;
    uint8_t opaque[28];
};

int pecm30_speech_encode_ap_user(const struct pecm30_speech_message *message,
                                uint8_t *output, size_t capacity, size_t *output_size);
int pecm30_speech_decode_md(const uint8_t *packet, size_t packet_size,
                            struct pecm30_speech_message *message);
int pecm30_speech_parse_md_alive(const struct pecm30_speech_message *message,
                                struct pecm30_speech_modem_version *version);
bool pecm30_speech_ack_ids_match(uint16_t request, uint16_t response);

#endif

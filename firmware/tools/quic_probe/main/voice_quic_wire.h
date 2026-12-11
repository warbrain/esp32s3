#pragma once

#include <stdint.h>

#define VOICE_QUIC_ALPN "s3voice/1"

enum {
    VOICE_QUIC_HEADER_SIZE = 20,
    VOICE_QUIC_MAX_PAYLOAD = 512,
    VOICE_QUIC_HELLO = 1,
    VOICE_QUIC_START = 2,
    VOICE_QUIC_GRANT = 3,
    VOICE_QUIC_FINISH = 4,
    VOICE_QUIC_FINISH_ACK = 5,
    VOICE_QUIC_AUDIO = 16,
    VOICE_QUIC_FRAME_MS = 20,
    VOICE_QUIC_FINISH_ACK_BYTES = 8,
};

static const uint8_t VOICE_QUIC_FORMAT[] = {0, 0, 0xbb, 0x80, 2, VOICE_QUIC_FRAME_MS};
static const uint8_t VOICE_QUIC_OPUS_SILENCE[] = {0xf8, 0xff, 0xfe};

typedef struct {
    uint8_t kind;
    uint16_t length;
    uint32_t capture;
    uint32_t sequence;
    uint32_t sample_ms;
} voice_quic_header_t;

static inline void voice_quic_put_u32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static inline uint32_t voice_quic_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static inline void voice_quic_write_header(uint8_t *data, uint8_t kind, uint16_t length,
                                           uint32_t capture, uint32_t sequence, uint32_t sample_ms)
{
    data[0] = 'S';
    data[1] = 'V';
    data[2] = 1;
    data[3] = kind;
    data[4] = 0;
    data[5] = 0;
    data[6] = (uint8_t)(length >> 8);
    data[7] = (uint8_t)length;
    voice_quic_put_u32(data + 8, capture);
    voice_quic_put_u32(data + 12, sequence);
    voice_quic_put_u32(data + 16, sample_ms);
}

/* Call after the complete fixed header has been collected. */
static inline int voice_quic_read_header(const uint8_t *data, voice_quic_header_t *header)
{
    const uint16_t length = (uint16_t)(((uint16_t)data[6] << 8) | data[7]);
    if (data[0] != 'S' || data[1] != 'V' || data[2] != 1 || data[4] != 0 || data[5] != 0 ||
        length > VOICE_QUIC_MAX_PAYLOAD) {
        return 0;
    }
    header->kind = data[3];
    header->length = length;
    header->capture = voice_quic_get_u32(data + 8);
    header->sequence = voice_quic_get_u32(data + 12);
    header->sample_ms = voice_quic_get_u32(data + 16);
    return 1;
}

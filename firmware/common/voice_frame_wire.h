#pragma once

#include <stddef.h>
#include <stdint.h>

/* A5 C3 | type | flags | sequence(2) | payload length(2) | timestamp(4).
 * All multibyte fields are little-endian. */
enum {
    VOICE_FRAME_HEADER_BYTES = 12,
    VOICE_FRAME_HELLO = 1,
    VOICE_FRAME_AUDIO_UP = 2,
    VOICE_FRAME_AUDIO_DOWN = 3,
    VOICE_FRAME_CONTROL = 4,
    VOICE_FRAME_STATUS = 5,
};

/* A flagged "ping" opts in. In that capture, start/end controls and the
 * four-byte delivery status carry the ID in the header timestamp. AudioUp
 * prefixes the audio payload with the little-endian ID and keeps its timestamp. */
enum { VOICE_CAPTURE_ID_FLAG = 0x01, VOICE_CAPTURE_ID_BYTES = 4 };

/* AudioUp flags for independent microphone channels. */
enum { VOICE_AUDIO_UP_RAW_STEREO_FLAG = 0x08, VOICE_AUDIO_UP_FILTERED_STEREO_FLAG = 0x10 };

/* QUIC AudioDown carries a 20 ms, 48 kHz mono Opus frame after a
 * playback_48k_v1 announcement. Unflagged audio uses legacy playback. */
enum { VOICE_AUDIO_DOWN_48K_FLAG = 0x02 };

/* QUIC PCM16 is requested on ping, selected in scoped capture-start
 * controls, and marked separately on AudioUp.
 * Keep the 20 ms frame index for all four 5 ms parts. Each part has the
 * capture ID, a zero-based part index, and interleaved 48 kHz stereo S16LE. */
enum {
    VOICE_PING_PCM16_UP_FLAG = 0x02,
    VOICE_CAPTURE_PCM16_FLAG = 0x08,
    VOICE_AUDIO_UP_PCM16_FLAG = 0x20,
    VOICE_PCM16_UP_PARTS = 4,
    VOICE_PCM16_UP_PART_INDEX_BYTES = 1,
    VOICE_PCM16_UP_PART_BYTES = 960,
    VOICE_PCM16_UP_FRAME_BYTES = VOICE_PCM16_UP_PARTS * VOICE_PCM16_UP_PART_BYTES,
};

static inline uint32_t voice_wire_read_u32(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
        ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static inline void voice_wire_write_u32(uint8_t *data, uint32_t value)
{
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
    data[2] = (uint8_t)(value >> 16);
    data[3] = (uint8_t)(value >> 24);
}

static inline uint32_t voice_capture_read_id(const uint8_t *data)
{
    return voice_wire_read_u32(data);
}

static inline void voice_capture_write_id(uint8_t *data, uint32_t id)
{
    voice_wire_write_u32(data, id);
}

/* Return the declared size once the header is available. The caller checks
 * whether the payload has arrived and applies its transport limits. */
static inline size_t voice_frame_size(const uint8_t *data, size_t received)
{
    if (received < VOICE_FRAME_HEADER_BYTES || data[0] != 0xa5 || data[1] != 0xc3) return 0;
    return VOICE_FRAME_HEADER_BYTES + data[6] + ((size_t)data[7] << 8);
}

static inline uint8_t voice_frame_type(const uint8_t *data)
{
    return data[2];
}

static inline uint8_t voice_frame_flags(const uint8_t *data)
{
    return data[3];
}

static inline void voice_frame_add_flags(uint8_t *data, uint8_t flags)
{
    data[3] |= flags;
}

static inline uint16_t voice_frame_sequence(const uint8_t *data)
{
    return (uint16_t)(data[4] | ((uint16_t)data[5] << 8));
}

static inline uint32_t voice_frame_timestamp_ms(const uint8_t *data)
{
    return voice_wire_read_u32(data + 8);
}

static inline void voice_frame_write_header(uint8_t *data, uint8_t type, uint8_t flags,
                                           uint16_t sequence, uint16_t payload_len, uint32_t timestamp_ms)
{
    data[0] = 0xa5;
    data[1] = 0xc3;
    data[2] = type;
    data[3] = flags;
    data[4] = (uint8_t)sequence;
    data[5] = (uint8_t)(sequence >> 8);
    data[6] = (uint8_t)payload_len;
    data[7] = (uint8_t)(payload_len >> 8);
    voice_wire_write_u32(data + 8, timestamp_ms);
}

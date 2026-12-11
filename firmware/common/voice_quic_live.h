#pragma once

#include "voice_frame_wire.h"

#define VOICE_QUIC_LIVE_ALPN "s3voice/live/1"
#define VOICE_QUIC_AUTH_PREFIX "quic_auth:"
#define VOICE_QUIC_PLAYBACK_48K_CAPABILITY "playback_48k_v1"
#define VOICE_QUIC_ARCHIVE_CAPABILITY "archive_v1"
#define VOICE_QUIC_ARCHIVE_ENABLE "archive_enable:1"
#define VOICE_QUIC_ARCHIVE_REQUEST "archive_request:"
#define VOICE_QUIC_ARCHIVE_BEGIN "archive_begin:"
#define VOICE_QUIC_ARCHIVE_END "archive_end:"

enum {
    VOICE_QUIC_LIVE_MAX_FRAME = 1600,
    VOICE_QUIC_LIVE_MAX_DATAGRAM = 1100,
    VOICE_QUIC_AUTH_KEY_BYTES = 64,
    VOICE_QUIC_ARCHIVE_MAX_BYTES = 256 * 1024,
    VOICE_QUIC_ARCHIVE_MAX_FRAMES = 1800,
    VOICE_QUIC_ARCHIVE_MASK_DIGITS = (VOICE_QUIC_ARCHIVE_MAX_FRAMES + 3) / 4,
};

static inline size_t voice_quic_frame_size(const uint8_t *data, size_t received)
{
    const size_t frame_size = voice_frame_size(data, received);
    if (frame_size == 0 || voice_frame_type(data) < VOICE_FRAME_HELLO ||
        voice_frame_type(data) > VOICE_FRAME_STATUS) return 0;
    return frame_size <= VOICE_QUIC_LIVE_MAX_FRAME ? frame_size : 0;
}

static inline int voice_quic_frame_is_audio(const uint8_t *data)
{
    const uint8_t type = voice_frame_type(data);
    return type == VOICE_FRAME_AUDIO_UP || type == VOICE_FRAME_AUDIO_DOWN;
}

static inline int voice_quic_valid_audio_datagram(const uint8_t *data, size_t received)
{
    return data != NULL && received >= VOICE_FRAME_HEADER_BYTES && received <= VOICE_QUIC_LIVE_MAX_DATAGRAM &&
        voice_frame_size(data, received) == received && voice_quic_frame_is_audio(data);
}

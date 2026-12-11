"""Exercise the firmware PCM16 sender with a bounded fake QUIC queue."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_link_ota import function_source


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "components/voice/local_voice/local_voice.c"
COMMON = ROOT.parents[1] / "common"


class VoicePcm16UplinkTest(unittest.TestCase):
    def test_parts_preserve_header_and_pcm_order_and_stop_on_queue_failure(self) -> None:
        configured = os.environ.get("CC") or shutil.which("cc") or shutil.which("clang")
        if not configured:
            self.skipTest("C compiler unavailable")
        compiler = [configured] if Path(configured).is_file() else shlex.split(configured)

        source = SOURCE.read_text(encoding="utf-8")
        functions = "\n".join(function_source(source, signature) for signature in (
            "static uint16_t write_uplink_header(", "static esp_err_t send_pcm16_uplink(",
        ))
        program = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "voice_frame_wire.h"

enum capture_transport { CAPTURE_TRANSPORT_BLE, CAPTURE_TRANSPORT_QUIC };
enum { pdTRUE = 1, ESP_OK = 0, ESP_ERR_INVALID_STATE, ESP_ERR_TIMEOUT, ESP_ERR_NO_MEM };
enum { CAPTURE_DELIVERY_FLAG = 0x02, VAD_GRANT_AGE_FLAG = 0x04 };
typedef int esp_err_t;
typedef struct {
    uint32_t capture_id;
    uint16_t audio_sequence;
    uint16_t grant_age_ms;
} mic_frame_t;

static const int s_tx_lock = 1;
static int16_t pcm[VOICE_PCM16_UP_FRAME_BYTES / sizeof(int16_t)];
static int16_t *const s_opus_pcm = pcm;
static bool s_capture_pcm16, link_ready, lock_available, lock_held, capture_current;
static enum capture_transport transport;
static unsigned attempts, takes, releases, clock_reads, fail_part;
static uint8_t packets[VOICE_PCM16_UP_PARTS][977];

static bool wifi_voice_link_up(void) { return link_ready; }
static enum capture_transport current_transport(void) { return transport; }
static bool mic_capture_current(const mic_frame_t *frame) { return frame && capture_current; }
static uint32_t voice_now_ms(void) { return 123456 + clock_reads++; }

static int xSemaphoreTake(int lock, unsigned wait)
{
    assert(lock == s_tx_lock && wait == 0 && !lock_held);
    ++takes;
    lock_held = lock_available;
    return lock_held ? pdTRUE : 0;
}

static void xSemaphoreGive(int lock)
{
    assert(lock == s_tx_lock && lock_held);
    ++releases;
    lock_held = false;
}

static esp_err_t send_wire_locked(const uint8_t *packet, uint16_t size, enum capture_transport path)
{
    assert(lock_held && path == CAPTURE_TRANSPORT_QUIC && size == 977 && attempts < VOICE_PCM16_UP_PARTS);
    const unsigned part = attempts++;
    if (part == fail_part) return ESP_ERR_NO_MEM;
    memcpy(packets[part], packet, size);
    return ESP_OK;
}
''' + functions + r'''

static void reset_fixture(void)
{
    attempts = takes = releases = clock_reads = 0;
    fail_part = VOICE_PCM16_UP_PARTS;
    link_ready = lock_available = capture_current = s_capture_pcm16 = true;
    lock_held = false;
    transport = CAPTURE_TRANSPORT_QUIC;
    memset(packets, 0, sizeof(packets));
}

static void check_part(unsigned part, uint16_t sequence, uint32_t timestamp, uint8_t extra_flags)
{
    const uint8_t *packet = packets[part];
    assert(voice_frame_size(packet, sizeof(packets[part])) == sizeof(packets[part]));
    assert(voice_frame_type(packet) == VOICE_FRAME_AUDIO_UP);
    assert(voice_frame_flags(packet) == (VOICE_CAPTURE_ID_FLAG | CAPTURE_DELIVERY_FLAG |
           VOICE_AUDIO_UP_FILTERED_STEREO_FLAG | VOICE_AUDIO_UP_PCM16_FLAG | extra_flags));
    assert(voice_frame_sequence(packet) == sequence);
    assert(voice_frame_timestamp_ms(packet) == timestamp);
    const uint8_t *payload = packet + VOICE_FRAME_HEADER_BYTES;
    assert(voice_capture_read_id(payload) == UINT32_C(0x12345678));
    assert(payload[VOICE_CAPTURE_ID_BYTES] == part);
    const uint8_t *data = payload + VOICE_CAPTURE_ID_BYTES + VOICE_PCM16_UP_PART_INDEX_BYTES;
    const unsigned end = VOICE_PCM16_UP_PART_BYTES / sizeof(int16_t);
    for (unsigned sample = 0; sample < end; ++sample) {
        const uint16_t expected = (uint16_t)pcm[part * end + sample];
        assert(data[2 * sample] == (uint8_t)expected && data[2 * sample + 1] == (uint8_t)(expected >> 8));
    }
}

int main(void)
{
    for (unsigned i = 0; i < sizeof(pcm) / sizeof(pcm[0]); i += 2) {
        pcm[i] = (int16_t)(13000 + i * 3);
        pcm[i + 1] = (int16_t)(-15000 - (int)i * 5);
    }
    uint8_t scratch[977];
    mic_frame_t frame = {.capture_id = UINT32_C(0x12345678), .audio_sequence = 0, .grant_age_ms = 312};

    reset_fixture();
    unsigned sent = 0;
    assert(send_pcm16_uplink(scratch, &frame, &sent) == ESP_OK);
    assert(sent == 4 && attempts == 4 && takes == 1 && releases == 1 && !lock_held && clock_reads == 1);
    for (unsigned part = 0; part < sent; ++part) check_part(part, 0, 312, VAD_GRANT_AGE_FLAG);

    reset_fixture();
    sent = 0;
    fail_part = 2;
    frame.audio_sequence = 521;
    assert(send_pcm16_uplink(scratch, &frame, &sent) == ESP_ERR_NO_MEM);
    assert(sent == 2 && attempts == 3 && takes == 1 && releases == 1 && !lock_held && clock_reads == 1);
    for (unsigned part = 0; part < sent; ++part) check_part(part, 521, 123456, 0);

    reset_fixture();
    sent = 0;
    lock_available = false;
    assert(send_pcm16_uplink(scratch, &frame, &sent) == ESP_ERR_TIMEOUT);
    assert(sent == 0 && attempts == 0 && takes == 1 && releases == 0 && !lock_held);

    reset_fixture();
    transport = CAPTURE_TRANSPORT_BLE;
    assert(send_pcm16_uplink(scratch, &frame, &sent) == ESP_ERR_INVALID_STATE);
    assert(sent == 0 && attempts == 0 && takes == 1 && releases == 1 && !lock_held);

    reset_fixture();
    capture_current = false;
    assert(send_pcm16_uplink(scratch, &frame, &sent) == ESP_ERR_INVALID_STATE);
    assert(sent == 0 && attempts == 0 && takes == 1 && releases == 1 && !lock_held);

    reset_fixture();
    s_capture_pcm16 = false;
    assert(send_pcm16_uplink(scratch, &frame, &sent) == ESP_ERR_INVALID_STATE);
    assert(sent == 0 && attempts == 0 && takes == 1 && releases == 1 && !lock_held);

    reset_fixture();
    link_ready = false;
    assert(send_pcm16_uplink(scratch, &frame, &sent) == ESP_ERR_INVALID_STATE);
    assert(sent == 0 && attempts == 0 && takes == 0 && releases == 0 && !lock_held);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as directory:
            case = Path(directory) / "voice_pcm16_uplink.c"
            binary = case.with_suffix(".exe" if os.name == "nt" else ".bin")
            case.write_text(program, encoding="utf-8")
            subprocess.run(compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(COMMON),
                                       str(case), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()

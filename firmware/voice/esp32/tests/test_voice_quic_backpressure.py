"""Run the firmware QUIC admission and replay paths against a bounded fake queue."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_link_ota import function_source


ROOT = Path(__file__).resolve().parents[1]
VOICE = ROOT / "components/voice/local_voice"


class VoiceQuicBackpressureTest(unittest.TestCase):
    def compile_and_run(self, program: str) -> None:
        configured = os.environ.get("CC") or shutil.which("cc") or shutil.which("clang")
        if not configured:
            self.skipTest("C compiler unavailable")
        compiler = [configured] if Path(configured).is_file() else shlex.split(configured)
        with tempfile.TemporaryDirectory() as directory:
            case = Path(directory) / "voice_quic_backpressure.c"
            binary = case.with_suffix(".exe" if os.name == "nt" else ".bin")
            case.write_text(program, encoding="utf-8")
            subprocess.run(compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT.parents[1] / "common"),
                                       str(case), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_socket_retry_retains_packet_and_original_age(self) -> None:
        quic = (VOICE / "voice_quic.c").read_text(encoding="utf-8")
        constants = "\n".join(line for line in quic.splitlines() if line.lstrip().startswith((
            "TX_AUDIO_MAX_AGE_MS =", "SOCKET_RETRY_LIMIT_MS =", "SOCKET_RETRY_INTERVAL_MS =",
        )))
        functions = "\n".join(function_source(quic, signature) for signature in (
            "static int send_socket_packet(", "static int output_packet(",
        ))
        program = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
enum { MSG_DONTWAIT = 1, NGTCP2_ERR_CALLBACK_FAILURE = -1, NGTCP2_MILLISECONDS = 1000000,
''' + constants + r'''
};
typedef int ngtcp2_ssize;
typedef uint64_t ngtcp2_tstamp;
typedef unsigned fd_set;
#define FD_ZERO(p) (*(p) = 0)
#define FD_SET(n, p) (*(p) |= 1u << (n))
struct timeval { unsigned tv_sec, tv_usec; };
typedef struct {
    size_t size;
    ngtcp2_tstamp retry_at, deadline;
    bool has_audio, retried;
} socket_packet_t;
typedef struct {
    int fd;
    void *connection, *audio;
    uint8_t tx_packet[4];
    socket_packet_t socket_packet;
    struct { unsigned audio_socket_sent, socket_recovered, socket_retries;
             unsigned socket_drops, socket_retry_expired, tx_local_drop; } window;
} session_t;

static unsigned now_ms, age_ms, pressure_ms, builds, socket_calls, marks;
static bool writable;
static int socket_error;
static uint32_t milliseconds(void) { return now_ms; }
static ngtcp2_tstamp timestamp(void) { return (ngtcp2_tstamp)now_ms * NGTCP2_MILLISECONDS; }
static void note_audio_pressure(uint32_t at) { pressure_ms = at; }
static void ngtcp2_conn_update_pkt_tx_time(void *connection, ngtcp2_tstamp time)
{
    assert(!connection && time == timestamp());
    ++marks;
}
static int send(int fd, const uint8_t *data, size_t length, unsigned flags)
{
    assert(fd == 1 && length == 1 && *data == builds && flags == MSG_DONTWAIT);
    ++socket_calls;
    if (socket_error == 0) return 1;
    errno = socket_error;
    return -1;
}
static int select(int n, void *r, fd_set *w, void *x, struct timeval *wait)
{
    assert(n == 2 && !r && *w == 2 && !x && wait->tv_sec == 0 && wait->tv_usec == 0);
    return writable;
}
static int write_control(session_t *s, ngtcp2_tstamp now) { assert(s && now); return 0; }
static int write_archive(session_t *s, ngtcp2_tstamp now) { assert(s && now); return 0; }
static int write_audio(session_t *s, ngtcp2_tstamp now, bool *audio, uint32_t *age)
{
    assert(now == timestamp());
    *audio = true;
    *age = age_ms;
    s->tx_packet[0] = (uint8_t)++builds;
    return 1;
}
static int ngtcp2_conn_write_pkt(void *conn, void *p, void *i, uint8_t *d, size_t s, ngtcp2_tstamp now)
{
    assert(!conn && !p && !i && d && s && now);
    assert(false);
    return 0;
}
''' + functions + r'''

int main(void)
{
    session_t session = {.fd = 1};
    bool archive_turn = true;
    now_ms = 1000;
    socket_error = EAGAIN;
    assert(output_packet(&session, timestamp(), &archive_turn) == 0);
    assert(builds == 1 && socket_calls == 1 && pressure_ms == 0);
    ++now_ms;
    assert(output_packet(&session, timestamp(), &archive_turn) == 0);
    assert(builds == 1 && socket_calls == 1 && marks == 0);
    ++now_ms;
    assert(output_packet(&session, timestamp(), &archive_turn) == 0);
    assert(builds == 1 && socket_calls == 1 && pressure_ms == now_ms);
    socket_error = 0;
    writable = true;
    now_ms += 2;
    assert(output_packet(&session, timestamp(), &archive_turn) == 1);
    assert(builds == 1 && socket_calls == 2 && marks == 1 && session.socket_packet.size == 0);
    assert(session.window.audio_socket_sent == 1 && session.window.socket_recovered == 1);

    now_ms = 2000;
    age_ms = TX_AUDIO_MAX_AGE_MS - 1;
    socket_error = ENOBUFS;
    assert(output_packet(&session, timestamp(), &archive_turn) == 0);
    assert(session.socket_packet.retry_at == timestamp() + NGTCP2_MILLISECONDS);
    ++now_ms;
    assert(output_packet(&session, timestamp(), &archive_turn) == 1);
    assert(builds == 2 && socket_calls == 3 && session.window.tx_local_drop == 1);
    assert(session.window.socket_retry_expired == 1 && session.window.socket_drops == 1);

    now_ms = 3000;
    socket_error = EINVAL;
    assert(output_packet(&session, timestamp(), &archive_turn) == NGTCP2_ERR_CALLBACK_FAILURE);
    assert(session.socket_packet.size == 0 && session.window.socket_drops == 2);
    return 0;
}
'''
        self.compile_and_run(program)

    def test_archive_allocation_is_released_on_stream_completion_or_abort(self) -> None:
        quic = (VOICE / "voice_quic.c").read_text(encoding="utf-8")
        functions = "\n".join(function_source(quic, signature) for signature in (
            "bool voice_quic_archive_pending(", "bool voice_quic_send_archive(",
            "static void finish_archive(", "static int stream_closed(",
            "static int prepare_archive(", "static ngtcp2_ssize write_archive(",
        ))
        program = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include "voice_quic_live.h"

enum { pdTRUE = 1, NGTCP2_MILLISECONDS = 1000000, NGTCP2_WRITE_STREAM_FLAG_FIN = 1,
       NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET = 1, NGTCP2_ERR_CALLBACK_FAILURE = -1,
       NGTCP2_ERR_STREAM_ID_BLOCKED = -2, NGTCP2_ERR_STREAM_NOT_FOUND = -3,
       NGTCP2_ERR_STREAM_SHUT_WR = -4, NGTCP2_ERR_STREAM_DATA_BLOCKED = -5, ARCHIVE_TIMEOUT_MS = 6000 };
typedef void ngtcp2_conn;
typedef uint64_t ngtcp2_tstamp;
typedef int ngtcp2_ssize;
typedef struct {
    const uint8_t *data;
    size_t size, sent, acked;
    int64_t stream_id;
    ngtcp2_tstamp started;
    bool fin;
} archive_stream_t;
typedef struct {
    int64_t stream_id;
    bool authenticated;
    unsigned epoch, ordinal;
    void *connection;
    uint8_t tx_packet[4];
    archive_stream_t archive;
} session_t;

#define ESP_LOGI(...) fake_log(__VA_ARGS__)
static const char TAG[] = "voice_quic";
static const int s_queue_lock = 1;
static atomic_bool s_archive_available;
static _Atomic(uint8_t *) s_archive_data;
static size_t s_archive_size;
static unsigned opened, stopped, freed;
static uint8_t bytes[] = {1, 2, 3, 4};
static void heap_caps_free(void *data) { assert(data == bytes); ++freed; }
static void fake_log(const char *tag, const char *format, ...) { assert(tag && format); }
static ngtcp2_tstamp timestamp(void) { return NGTCP2_MILLISECONDS; }
static bool voice_quic_connected(void) { return true; }
static int xSemaphoreTake(int lock, int wait) { assert(lock == 1 && wait == 1); return pdTRUE; }
static void xSemaphoreGive(int lock) { assert(lock == 1); }
static int ngtcp2_conn_open_uni_stream(void *conn, int64_t *id, void *user)
{
    assert(!conn && *id == -1 && !user);
    *id = 2 + 4 * opened++;
    return 0;
}
static int ngtcp2_conn_shutdown_stream_write(void *conn, uint32_t flags, int64_t id, unsigned reason)
{
    assert(!conn && flags == 0 && id == 6 && reason == 1 && atomic_load(&s_archive_data) == bytes);
    ++stopped;
    return 0;
}
static int ngtcp2_conn_write_stream(void *conn, void *path, void *info, uint8_t *out, size_t cap,
                                    int *used, uint32_t flags, int64_t id,
                                    const uint8_t *data, size_t size, ngtcp2_tstamp now)
{
    assert(!conn && !path && !info && out && cap == 4 && now);
    assert(id == 2 && data == bytes + (4 - size) && (size == 2 || size == 4));
    assert(flags == NGTCP2_WRITE_STREAM_FLAG_FIN);
    *used = 2;
    return 2;
}
''' + functions + r'''

int main(void)
{
    session_t session = {.authenticated = true, .archive = {.stream_id = -1}};
    assert(!voice_quic_send_archive(bytes, sizeof(bytes)));
    atomic_store(&s_archive_available, true);
    assert(!voice_quic_send_archive(bytes, VOICE_QUIC_ARCHIVE_MAX_BYTES + 1));
    assert(voice_quic_send_archive(bytes, sizeof(bytes)));
    assert(!voice_quic_send_archive(bytes, sizeof(bytes)));
    assert(prepare_archive(&session, 1) == 0 && opened == 1 && voice_quic_archive_pending());
    assert(write_archive(&session, 2) == 2 && session.archive.sent == 2 && !session.archive.fin);
    assert(write_archive(&session, 3) == 2 && session.archive.sent == 4 && session.archive.fin);
    assert(voice_quic_archive_pending() && write_archive(&session, 4) == 0);
    assert(freed == 0);
    session.archive.acked = 4;
    assert(stream_closed(NULL, 0, 2, 0, &session, NULL) == 0 && !voice_quic_archive_pending());
    assert(freed == 1);

    assert(voice_quic_send_archive(bytes, sizeof(bytes)) && prepare_archive(&session, 5) == 0);
    assert(prepare_archive(&session, 5 + (ngtcp2_tstamp)ARCHIVE_TIMEOUT_MS * NGTCP2_MILLISECONDS) == 0);
    assert(stopped == 1 && !voice_quic_archive_pending());
    assert(stream_closed(NULL, NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET, 6, 1, &session, NULL) == 0);
    assert(stream_closed(NULL, 0, 0, 0, &session, NULL) == NGTCP2_ERR_CALLBACK_FAILURE);
    assert(freed == 2);
    return 0;
}
'''
        self.compile_and_run(program)

    def test_sparse_archive_copy_survives_reuse_of_capture_storage(self) -> None:
        bridge = (VOICE / "local_voice.c").read_text(encoding="utf-8")
        copy = function_source(bridge, "static size_t copy_requested_archive(")
        self.compile_and_run(r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "voice_quic_live.h"

enum { WIFI_ARCHIVE_HEADER_BYTES = 6, WIFI_ARCHIVE_TAIL_BYTES = 4 };
static uint8_t s_archive_buffer[128];
static uint16_t s_archive_frame_sizes[VOICE_QUIC_ARCHIVE_MAX_FRAMES];
static struct { size_t bytes; unsigned frames; } s_archive;
''' + copy + r'''

int main(void)
{
    memset(s_archive_buffer, 0x5a, WIFI_ARCHIVE_HEADER_BYTES);
    size_t end = WIFI_ARCHIVE_HEADER_BYTES;
    size_t offsets[4];
    for (unsigned seq = 0; seq < 4; ++seq) {
        const uint16_t payload = 1 + seq;
        offsets[seq] = end;
        voice_frame_write_header(s_archive_buffer + end, VOICE_FRAME_AUDIO_UP, 0, seq, payload, 0);
        memset(s_archive_buffer + end + VOICE_FRAME_HEADER_BYTES, 20 + seq, payload);
        s_archive_frame_sizes[seq] = VOICE_FRAME_HEADER_BYTES + payload;
        end += s_archive_frame_sizes[seq];
    }
    memset(s_archive_buffer + end, 0xa5, WIFI_ARCHIVE_TAIL_BYTES);
    s_archive.bytes = end + WIFI_ARCHIVE_TAIL_BYTES;
    s_archive.frames = 4;

    unsigned frames;
    uint8_t wire[128];
    const char mask[] = "a"; /* 1 and 3 */
    /* Unrequested packet headers are never touched during either pass. */
    s_archive_buffer[offsets[0]] = s_archive_buffer[offsets[2]] = 0;
    const size_t required = copy_requested_archive(mask, NULL, &frames);
    assert(frames == 2 && required == (size_t)WIFI_ARCHIVE_HEADER_BYTES + s_archive_frame_sizes[1] +
           s_archive_frame_sizes[3] + WIFI_ARCHIVE_TAIL_BYTES);
    assert(copy_requested_archive(mask, wire, &frames) == required);
    s_archive_frame_sizes[3] = UINT16_MAX;
    assert(copy_requested_archive(mask, NULL, &frames) == 0);
    s_archive_frame_sizes[3] = VOICE_FRAME_HEADER_BYTES + 4;
    memset(s_archive_buffer, 0, sizeof(s_archive_buffer));
    assert(wire[0] == 0x5a && wire[required - 1] == 0xa5);
    assert(wire[WIFI_ARCHIVE_HEADER_BYTES + VOICE_FRAME_HEADER_BYTES] == 21);
    assert(wire[required - WIFI_ARCHIVE_TAIL_BYTES - 1] == 23);
    assert(copy_requested_archive(mask, NULL, &frames) == 0);
    return 0;
}
''')

    def test_capture_report_records_authenticated_quic_session(self) -> None:
        quic = (VOICE / "voice_quic.c").read_text(encoding="utf-8")
        controls = function_source(quic, "static void fill_controls(")
        self.compile_and_run(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include "voice_frame_wire.h"

enum { CONTROL_SLOTS = 8, REPORT_BYTES = VOICE_FRAME_HEADER_BYTES + 8 };
typedef struct {
    unsigned epoch, ordinal, retained;
    uint32_t reported_capture_id;
    bool authenticated, capture_report_seen;
} session_t;

static const int s_tx_control = 1;
static uint8_t packets[5][REPORT_BYTES];
static const size_t sizes[] = {REPORT_BYTES, REPORT_BYTES - 4, REPORT_BYTES, REPORT_BYTES, REPORT_BYTES};
static unsigned next, returned, logged;

static uint8_t *xRingbufferReceive(int ring, size_t *size, unsigned wait)
{
    assert(ring == s_tx_control && wait == 0);
    if (next == 5) return NULL;
    *size = sizes[next];
    return packets[next++];
}

static void append_control(session_t *session, const uint8_t *frame, size_t size)
{
    assert(voice_frame_size(frame, size) == size);
    ++session->retained;
}

static void vRingbufferReturnItem(int ring, uint8_t *frame)
{
    assert(ring == s_tx_control && frame == packets[returned]);
    ++returned;
}

static void capture_log(unsigned epoch, unsigned ordinal, uint32_t id)
{
    assert(epoch == 2 && ordinal == 7 && returned == next);
    assert(id == (logged == 0 ? 0u : UINT32_MAX));
    ++logged;
}

#define ESP_LOGI(tag, format, epoch, ordinal, id) capture_log(epoch, ordinal, id)
''' + controls + r'''

int main(void)
{
    for (unsigned i = 0; i < 5; ++i) {
        const uint16_t length = (uint16_t)(sizes[i] - VOICE_FRAME_HEADER_BYTES);
        voice_frame_write_header(packets[i], i == 0 ? VOICE_FRAME_CONTROL : VOICE_FRAME_STATUS,
                                 0, i, length, 0);
        voice_capture_write_id(packets[i] + VOICE_FRAME_HEADER_BYTES + 4, i == 4 ? UINT32_MAX : 0);
    }
    session_t session = {.epoch = 2, .ordinal = 7};
    fill_controls(&session);
    assert(next == 0 && logged == 0);
    session.authenticated = true;
    fill_controls(&session);
    assert(session.retained == 5 && returned == 5 && logged == 2);
    return 0;
}
''')

    def test_host_finish_keeps_queued_audio_and_retries_the_report(self) -> None:
        bridge = (VOICE / "local_voice.c").read_text(encoding="utf-8")
        functions = "\n".join(function_source(bridge, signature) for signature in (
            "static bool parse_repair_number(", "static void finish_capture_locked(",
            "static void handle_quic_capture_finish(", "static void complete_capture_release_locked(",
            "static void send_wifi_report_locked(", "static void send_capture_release_locked(",
        ))
        self.assertIn('!from_ble && strncmp(cmd, "vad_capture_finish:",', bridge)
        self.assertIn('send_ctrl("vad_capture_finish_v1")', bridge)
        program = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_OK 0
#define SPEAKER_BEEP_END 2
#define atomic_store_explicit(p, v, order) (*(p) = (v))

enum { CAPTURE_REPORT_TAIL_MS = 60, CAPTURE_REPORT_RETRY_MS = 180, CAPTURE_REPORT_DEADLINE_MS = 1800 };
enum { CAPTURE_DELIVERY_FLAG = 2, CAPTURE_REPORT_FLAG = 16, VOICE_FRAME_STATUS = 4 };
enum { LOCAL_VOICE_ASSISTANT_NONE, CAPTURE_MANUAL, CAPTURE_AUTO, CAPTURE_TRANSPORT_QUIC, CAPTURE_TRANSPORT_BLE };
enum capture_end_reason { CAPTURE_HOST_FINISH };
typedef struct { uint16_t offered_frames, dma_overflows; } capture_delivery_t;

static unsigned s_capture_id = 7, s_capture_mode = CAPTURE_AUTO, s_capture_assistant;
static unsigned s_capture_transport = CAPTURE_TRANSPORT_QUIC, active_transport = CAPTURE_TRANSPORT_QUIC;
static bool s_talking = true, s_capture_tagged = true, s_capture_report = true;
static bool s_release_ready, s_release_pending, s_release_delivery_sent, s_capture_pcm16, s_vad_result_pending;
static unsigned s_vad_ready_until_ms, s_vad_ended_ms, s_wifi_repair_until_ms;
static int64_t s_release_retry_ms;
static enum capture_end_reason s_capture_end_reason;
static capture_delivery_t s_release_delivery;
static struct {
    unsigned id, attempts, queued;
    capture_delivery_t delivery;
    int64_t retry_ms, deadline_ms;
} s_wifi_report;
static unsigned sends;
static const unsigned s_capture_lock = 1, portMAX_DELAY = 2;
static void xSemaphoreTake(unsigned lock, unsigned ticks) { assert(lock == 1 && ticks == 2); }
static void xSemaphoreGive(unsigned lock) { assert(lock == 1); }
static unsigned current_transport(void) { return active_transport; }
static bool voice_link_up(void) { return true; }
static bool wifi_voice_link_up(void) { return true; }
static unsigned voice_now_ms(void) { return 1000; }
static void start_assistant_wait_locked(void) { assert(false); }
static int send_frame(unsigned type, unsigned flags, const uint8_t *p, unsigned n)
{
    assert(type == VOICE_FRAME_STATUS && flags == (CAPTURE_DELIVERY_FLAG | CAPTURE_REPORT_FLAG));
    assert(n == 8 && (p[0] | (p[1] << 8)) == 1514 && p[2] == 0 && p[4] == 7);
    return sends++ == 0 ? -1 : ESP_OK;
}
static int send_frame_with_id(unsigned type, unsigned flags, const uint8_t *p, unsigned n, const unsigned *id)
{
    (void)type; (void)flags; (void)p; (void)n; (void)id;
    assert(false);
    return -1;
}
static bool send_vad_capture_control(const char *name, unsigned id, bool tagged, bool pcm16)
{
    (void)name; (void)id; (void)tagged; (void)pcm16;
    assert(false);
    return false;
}
static bool send_capture_control(const char *name, unsigned id, bool tagged, bool pcm16)
{
    return send_vad_capture_control(name, id, tagged, pcm16);
}

''' + functions + r'''

int main(void)
{
    handle_quic_capture_finish("6");
    handle_quic_capture_finish("4294967296");
    handle_quic_capture_finish("7:8");
    active_transport = CAPTURE_TRANSPORT_BLE;
    handle_quic_capture_finish("7");
    assert(s_talking && !s_release_pending);

    active_transport = CAPTURE_TRANSPORT_QUIC;
    handle_quic_capture_finish("7");
    assert(!s_talking && s_release_pending && !s_release_ready && s_capture_end_reason == CAPTURE_HOST_FINISH);
    send_capture_release_locked(1000);
    assert(s_wifi_report.deadline_ms == 0);

    /* The sender reaches the end marker only after all queued audio. */
    s_release_delivery.offered_frames = 1514;
    s_release_ready = true;
    handle_quic_capture_finish("7");
    assert(s_release_ready);
    send_capture_release_locked(1000);
    assert(!s_release_pending && s_wifi_report.id == 7 && s_wifi_repair_until_ms == 2800);
    send_wifi_report_locked(1059);
    assert(sends == 0);
    send_wifi_report_locked(1060);
    assert(sends == 1 && s_wifi_report.queued == 0);
    send_wifi_report_locked(1240);
    assert(sends == 2 && s_wifi_report.attempts == 2 && s_wifi_report.queued == 1);
    send_wifi_report_locked(2800);
    assert(sends == 2 && s_wifi_report.deadline_ms == 0);
    return 0;
}
'''
        self.compile_and_run(program)

    def test_datagram_pressure_preserves_ordered_receive_control_capacity(self) -> None:
        quic = (VOICE / "voice_quic.c").read_text(encoding="utf-8")
        reserve_constants = "\n".join(line for line in quic.splitlines()
                                      if line.lstrip().startswith(("RX_RING_ITEM_HEADER_BYTES =", "RX_CONTROL_RESERVE_BYTES =")))
        functions = "\n".join(function_source(quic, signature) for signature in (
            "static int accept_control(", "static int receive_datagram(",
        ))
        program = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "voice_quic_live.h"

enum { pdTRUE = 1, NGTCP2_DATAGRAM_FLAG_0RTT = 1, NGTCP2_ERR_CALLBACK_FAILURE = -1 };
enum {
''' + reserve_constants + r'''
};
typedef struct ngtcp2_conn ngtcp2_conn;
typedef uint64_t ngtcp2_tstamp;
typedef struct {
    uint8_t incoming[VOICE_QUIC_LIVE_MAX_FRAME];
    struct { unsigned rx_queue_drop, rx_control_reject; } window;
    unsigned epoch, ordinal;
    bool authenticated;
    ngtcp2_tstamp auth_started, last_frame;
} session_t;

static atomic_bool s_connected;
static atomic_uint s_connected_epoch, s_connected_session;
static const int s_rx = 1;
static size_t contiguous_bytes;
static uint8_t admitted[3];
static uint8_t admitted_flags[3];
static size_t admitted_count;

#define ESP_LOGI(...) ((void)0)
static ngtcp2_tstamp timestamp(void) { return 1; }
static void report_connect_phase(const session_t *session, const char *phase, const char *outcome,
                                 ngtcp2_tstamp from, ngtcp2_tstamp to)
{
    (void)session; (void)phase; (void)outcome; (void)from; (void)to;
}
static size_t xRingbufferGetCurFreeSize(int ring)
{
    assert(ring == s_rx);
    return contiguous_bytes < 8 ? 0 : contiguous_bytes - 8;
}
static int xRingbufferSend(int ring, const uint8_t *frame, size_t size, unsigned wait)
{
    assert(ring == s_rx && wait == 0);
    const size_t occupied = 8 + ((size + 3) & ~(size_t)3);
    if (occupied > contiguous_bytes) return 0;
    contiguous_bytes -= occupied;
    assert(admitted_count < sizeof(admitted));
    admitted_flags[admitted_count] = voice_frame_flags(frame);
    admitted[admitted_count++] = voice_frame_type(frame);
    return pdTRUE;
}
''' + functions + r'''

int main(void)
{
    session_t session = {.authenticated = true};
    uint8_t audio[VOICE_FRAME_HEADER_BYTES + 1] = {0};
    voice_frame_write_header(audio, VOICE_FRAME_AUDIO_DOWN, VOICE_AUDIO_DOWN_48K_FLAG, 1, 1, 0);
    voice_frame_write_header(session.incoming, VOICE_FRAME_CONTROL, 0, 2,
                             VOICE_QUIC_LIVE_MAX_FRAME - VOICE_FRAME_HEADER_BYTES, 0);

    // TTS has enough room to fit but would leave the contiguous space one alignment unit too small.
    const size_t control_bytes = 2 * (VOICE_QUIC_LIVE_MAX_FRAME + 8);
    const size_t audio_bytes = 8 + ((sizeof(audio) + 3) & ~(size_t)3);
    contiguous_bytes = control_bytes + audio_bytes;
    assert(receive_datagram(NULL, NGTCP2_DATAGRAM_FLAG_0RTT, audio, sizeof(audio), &session) == 0);
    assert(admitted_count == 0 && contiguous_bytes == control_bytes + audio_bytes);
    contiguous_bytes = control_bytes + audio_bytes - 4;
    assert(receive_datagram(NULL, 0, audio, sizeof(audio), &session) == 0);
    assert(session.window.rx_queue_drop == 1 && admitted_count == 0);

    contiguous_bytes += 4;
    assert(receive_datagram(NULL, 0, audio, sizeof(audio), &session) == 0);
    assert(admitted_count == 1 && contiguous_bytes == control_bytes);
    assert(receive_datagram(NULL, 0, audio, sizeof(audio), &session) == 0);
    assert(session.window.rx_queue_drop == 2 && admitted_count == 1);
    assert(accept_control(&session, sizeof(session.incoming)) == 0);
    assert(accept_control(&session, sizeof(session.incoming)) == 0);
    assert(admitted_count == 3 && contiguous_bytes == 0);
    assert(admitted[0] == VOICE_FRAME_AUDIO_DOWN && admitted_flags[0] == VOICE_AUDIO_DOWN_48K_FLAG);
    assert(admitted[1] == VOICE_FRAME_CONTROL && admitted[2] == VOICE_FRAME_CONTROL);
    assert(session.window.rx_control_reject == 0);
    assert(accept_control(&session, sizeof(session.incoming)) == NGTCP2_ERR_CALLBACK_FAILURE);
    assert(session.window.rx_control_reject == 1);
    return 0;
}
'''
        self.compile_and_run(program)

    def test_queue_pressure_and_request_expiry(self) -> None:
        quic = (VOICE / "voice_quic.c").read_text(encoding="utf-8")
        quic_header = (VOICE / "voice_quic.h").read_text(encoding="utf-8")
        bridge = (VOICE / "local_voice.c").read_text(encoding="utf-8")
        send_policy = function_source(quic_header, "enum voice_quic_send_policy") + ";"
        capture_flags = function_source(bridge, "enum { CAPTURE_DELIVERY_FLAG") + ";"
        constants_start = bridge.index("enum { WIFI_REPAIR_CACHE_FRAMES")
        repair_constants = bridge[constants_start:bridge.index("};", constants_start) + 2]
        pressure_constant = next(line for line in quic.splitlines() if "TX_AUDIO_PRESSURE_HOLD_MS =" in line)
        functions = "\n".join(function_source(source, signature) for source, signature in (
            (quic, "static void note_audio_pressure("),
            (quic, "bool voice_quic_audio_pressured("),
            (quic, "esp_err_t voice_quic_send("),
            (bridge, "static esp_err_t send_wire_locked("),
            (bridge, "static bool parse_repair_number("),
            (bridge, "static void handle_wifi_audio_nack("),
            (bridge, "static void service_wifi_audio_repair("),
        ))
        program = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include "voice_quic_live.h"

enum { ESP_OK = 0, ESP_FAIL, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE, ESP_ERR_NO_MEM, ESP_ERR_NOT_FOUND };
enum { pdTRUE = 1, AUDIO_RING, CONTROL_RING, QUEUE_LOCK, TX_LOCK, REPAIR_LOCK };
enum capture_transport { CAPTURE_TRANSPORT_BLE, CAPTURE_TRANSPORT_QUIC };
enum {
''' + pressure_constant + r'''
};
''' + repair_constants + r'''
''' + send_policy + r'''
''' + capture_flags + r'''
typedef int esp_err_t;
typedef unsigned TickType_t, UBaseType_t;
typedef struct { uint32_t queued_ms; uint8_t frame[]; } queued_audio_t;
typedef struct {
    unsigned capture_id, epoch;
    uint16_t sequence, size;
    unsigned attempts;
    uint8_t packet[VOICE_FRAME_HEADER_BYTES + 3];
} wifi_repair_frame_t;
typedef struct {
    enum capture_transport transport;
    unsigned capture_id, epoch;
    uint16_t first_seq;
    unsigned count, processed, sent, unavailable, send_errors;
    uint32_t started_ms;
} wifi_repair_request_t;

static const int s_queue_lock = QUEUE_LOCK, s_tx_lock = TX_LOCK, s_wifi_repair_lock = REPAIR_LOCK;
static const int s_tx_audio = AUDIO_RING, s_tx_control = CONTROL_RING, s_up_ring = AUDIO_RING;
static atomic_uint s_tx_audio_lock_rejects, s_tx_audio_ring_rejects, s_wifi_audio_pressure_ms, s_audio_pressure_ms;
static atomic_uint s_connected_session, s_tx_audio_lock_recovered, s_tx_control_deferred;
static wifi_repair_request_t s_wifi_repair_request;
static wifi_repair_frame_t cache[WIFI_REPAIR_CACHE_FRAMES];
static wifi_repair_frame_t *s_wifi_repair_cache = cache;
static const unsigned s_capture_epoch = 3;
static bool connected, queue_locked_elsewhere, ring_full;
static bool release_in_wait, reconnect_in_wait;
static bool held[REPAIR_LOCK + 1];
static uint32_t now_ms = 100;
static unsigned admitted, control_admitted, timed_out, lock_waits;
static _Alignas(queued_audio_t) uint8_t entry[sizeof(queued_audio_t) + VOICE_FRAME_HEADER_BYTES + 3];

static bool voice_quic_connected(void) { return connected; }
static void voice_quic_reset(void) { connected = false; }
static bool wifi_network_current(void) { return connected; }
static enum capture_transport current_transport(void) { return CAPTURE_TRANSPORT_QUIC; }
static bool is_wifi_transport(enum capture_transport transport) { return transport == CAPTURE_TRANSPORT_QUIC; }
static uint32_t voice_now_ms(void) { return now_ms; }
static uint32_t milliseconds(void) { return now_ms; }
static int64_t esp_timer_get_time(void) { return 1000 * (int64_t)now_ms; }
static TickType_t pdMS_TO_TICKS(unsigned ms) { return ms; }
static int xSemaphoreTake(int lock, unsigned wait)
{
    assert(!held[lock]);
    if (wait != 0) {
        assert(lock == QUEUE_LOCK && queue_locked_elsewhere && wait == 1);
        ++lock_waits;
        ++now_ms;
        if (reconnect_in_wait) atomic_fetch_add(&s_connected_session, 1);
        if (release_in_wait) queue_locked_elsewhere = false;
    }
    if (lock == QUEUE_LOCK && queue_locked_elsewhere) return 0;
    held[lock] = true;
    return pdTRUE;
}
static void xSemaphoreGive(int lock)
{
    assert(held[lock]);
    held[lock] = false;
}
static int xRingbufferSend(int ring, const uint8_t *frame, size_t length, unsigned wait)
{
    assert(ring == CONTROL_RING && frame && length >= VOICE_FRAME_HEADER_BYTES && wait == 0);
    if (ring_full) return 0;
    ++control_admitted;
    return pdTRUE;
}
static int xRingbufferSendAcquire(int ring, void **slot, size_t length, unsigned wait)
{
    assert(held[QUEUE_LOCK] && ring == AUDIO_RING && length == sizeof(entry) && wait == 0);
    if (ring_full) return 0;
    *slot = entry;
    return pdTRUE;
}
static int xRingbufferSendComplete(int ring, void *slot)
{
    assert(held[QUEUE_LOCK] && ring == AUDIO_RING && slot == entry);
    ++admitted;
    return pdTRUE;
}
static esp_err_t ble_voice_send(const uint8_t *frame, size_t size, TickType_t wait)
{
    (void)frame; (void)size; (void)wait;
    assert(false);
    return ESP_FAIL;
}
static bool wifi_repair_current(const wifi_repair_request_t *request)
{
    return connected && request->transport == current_transport() &&
        request->capture_id == 4 && request->epoch == s_capture_epoch;
}
static void finish_wifi_audio_repair(const char *reason)
{
    if (strcmp(reason, "timeout") == 0) {
        ++timed_out;
    } else {
        assert(strcmp(reason, "done") == 0);
    }
    s_wifi_repair_request.count = 0;
}
static void vRingbufferGetInfo(int ring, void *a, void *b, void *c, void *d, UBaseType_t *pending)
{
    assert(ring == AUDIO_RING && !a && !b && !c && !d);
    *pending = 0;
}
''' + functions + r'''

static void request_replay(void)
{
    s_wifi_repair_request = (wifi_repair_request_t){
        .transport = CAPTURE_TRANSPORT_QUIC, .capture_id = 4, .epoch = 3, .first_seq = 2, .count = 1, .started_ms = now_ms,
    };
}

int main(void)
{
    wifi_repair_frame_t *slot = &s_wifi_repair_cache[2];
    *slot = (wifi_repair_frame_t){.capture_id = 4, .epoch = 3, .sequence = 2, .size = sizeof(slot->packet)};
    voice_frame_write_header(slot->packet, VOICE_FRAME_AUDIO_UP, 0x82, 2, 3, 0);
    assert(send_wire_locked(slot->packet, slot->size, CAPTURE_TRANSPORT_QUIC) == ESP_ERR_INVALID_STATE);
    assert(atomic_load(&s_tx_audio_lock_rejects) == 0 && atomic_load(&s_tx_audio_ring_rejects) == 0);

    connected = true;
    queue_locked_elsewhere = true;
    uint8_t control[VOICE_FRAME_HEADER_BYTES];
    voice_frame_write_header(control, VOICE_FRAME_CONTROL, 0, 0, 0, 0);
    assert(send_wire_locked(control, sizeof(control), CAPTURE_TRANSPORT_QUIC) == ESP_ERR_INVALID_STATE);
    assert(connected && atomic_load(&s_tx_audio_lock_rejects) == 0 && atomic_load(&s_tx_audio_ring_rejects) == 0);

    request_replay();
    service_wifi_audio_repair();
    assert(s_wifi_repair_request.processed == 0 && slot->attempts == 0 && lock_waits == 0);
    assert(atomic_load(&s_tx_audio_lock_rejects) == 1 && atomic_load(&s_tx_audio_ring_rejects) == 0);
    assert(atomic_load(&s_wifi_audio_pressure_ms) == now_ms);
    now_ms += WIFI_REPAIR_SPACING_MS;
    queue_locked_elsewhere = false;
    ring_full = true;
    service_wifi_audio_repair();
    assert(s_wifi_repair_request.processed == 0 && slot->attempts == 0);
    assert(atomic_load(&s_tx_audio_lock_rejects) == 1 && atomic_load(&s_tx_audio_ring_rejects) == 1);

    ring_full = false;
    now_ms += WIFI_REPAIR_SPACING_MS;
    service_wifi_audio_repair();
    assert(s_wifi_repair_request.count == 0 && s_wifi_repair_request.sent == 1 && slot->attempts == 1);
    assert(s_wifi_repair_request.send_errors == 2 && admitted == 1);
    assert(memcmp(entry + sizeof(queued_audio_t), slot->packet, slot->size) == 0);
    request_replay();
    service_wifi_audio_repair();
    assert(slot->attempts == WIFI_REPAIR_MAX_REPLAYS && admitted == WIFI_REPAIR_MAX_REPLAYS);
    request_replay();
    service_wifi_audio_repair();
    assert(s_wifi_repair_request.unavailable == 1 && admitted == WIFI_REPAIR_MAX_REPLAYS);

    request_replay();
    now_ms += WIFI_REPAIR_REQUEST_MS - 1;
    handle_wifi_audio_nack("4:3:1");
    assert(timed_out == 0 && s_wifi_repair_request.first_seq == 2 && s_wifi_repair_request.count == 1);
    ++now_ms;
    handle_wifi_audio_nack("4:3:1");
    assert(timed_out == 1 && s_wifi_repair_request.first_seq == 3 && s_wifi_repair_request.count == 1);
    assert(s_wifi_repair_request.started_ms == now_ms && s_wifi_repair_request.processed == 0);
    note_audio_pressure(now_ms);
    now_ms += TX_AUDIO_PRESSURE_HOLD_MS - 1;
    assert(voice_quic_audio_pressured());
    ++now_ms;
    assert(!voice_quic_audio_pressured());

    uint8_t live[sizeof(slot->packet)] = {0};
    voice_frame_write_header(live, VOICE_FRAME_AUDIO_UP, CAPTURE_DELIVERY_FLAG, 3, 3, 0);
    queue_locked_elsewhere = true;
    release_in_wait = true;
    const uint32_t before_wait = now_ms;
    assert(send_wire_locked(live, sizeof(live), CAPTURE_TRANSPORT_QUIC) == ESP_OK);
    assert(admitted == WIFI_REPAIR_MAX_REPLAYS + 1 && lock_waits == 1);
    assert(((const queued_audio_t *)entry)->queued_ms == before_wait);
    assert(memcmp(entry + sizeof(queued_audio_t), live, sizeof(live)) == 0);
    assert(atomic_load(&s_tx_audio_lock_recovered) == 1 && atomic_load(&s_tx_audio_lock_rejects) == 1);

    queue_locked_elsewhere = true;
    release_in_wait = false;
    assert(send_wire_locked(live, sizeof(live), CAPTURE_TRANSPORT_QUIC) == ESP_ERR_NO_MEM);
    assert(lock_waits == 2 && atomic_load(&s_tx_audio_lock_rejects) == 2);

    release_in_wait = true;
    reconnect_in_wait = true;
    assert(send_wire_locked(live, sizeof(live), CAPTURE_TRANSPORT_QUIC) == ESP_ERR_INVALID_STATE);
    assert(lock_waits == 3 && admitted == WIFI_REPAIR_MAX_REPLAYS + 1);
    assert(connected && atomic_load(&s_tx_audio_lock_rejects) == 2 && atomic_load(&s_tx_audio_lock_recovered) == 1);

    uint8_t report[VOICE_FRAME_HEADER_BYTES + 8] = {0};
    voice_frame_write_header(report, VOICE_FRAME_STATUS, CAPTURE_DELIVERY_FLAG | CAPTURE_REPORT_FLAG, 4, 8, 0);
    queue_locked_elsewhere = true;
    assert(send_wire_locked(report, sizeof(report), CAPTURE_TRANSPORT_QUIC) == ESP_ERR_NO_MEM);
    assert(connected && lock_waits == 3 && atomic_load(&s_tx_control_deferred) == 1);
    queue_locked_elsewhere = false;
    ring_full = true;
    assert(send_wire_locked(report, sizeof(report), CAPTURE_TRANSPORT_QUIC) == ESP_ERR_NO_MEM);
    assert(connected && control_admitted == 0 && atomic_load(&s_tx_control_deferred) == 2);
    assert(send_wire_locked(live, sizeof(live), CAPTURE_TRANSPORT_QUIC) == ESP_ERR_NO_MEM);
    assert(lock_waits == 3 && atomic_load(&s_tx_audio_ring_rejects) == 2);

    ring_full = false;
    assert(send_wire_locked(report, sizeof(report), CAPTURE_TRANSPORT_QUIC) == ESP_OK);
    assert(connected && control_admitted == 1 && atomic_load(&s_tx_control_deferred) == 2);
    ring_full = true;
    assert(send_wire_locked(control, sizeof(control), CAPTURE_TRANSPORT_QUIC) == ESP_ERR_NO_MEM);
    assert(!connected && control_admitted == 1 && atomic_load(&s_tx_control_deferred) == 2);
    return 0;
}
'''
        self.compile_and_run(program)


if __name__ == "__main__":
    unittest.main()

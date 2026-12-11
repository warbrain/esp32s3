#include "voice_quic.h"
#include "voice_frame_wire.h"
#include "voice_quic_config.h"
#include "voice_quic_live.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "mdns.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/ringbuf.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_wolfssl.h>
#include <wolfssl/wolfcrypt/memory.h>

#ifndef VOICE_QUIC_NTP_HOST
#define VOICE_QUIC_NTP_HOST "pool.ntp.org"
#endif

extern const uint8_t voice_quic_ca_start[] asm("_binary_voice_quic_ca_pem_start");
extern const uint8_t voice_quic_ca_end[] asm("_binary_voice_quic_ca_pem_end");

enum {
    CONTROL_SLOTS = 8,
    QUIC_STACK_BYTES = 12 * 1024,
    QUIC_TASK_PRIORITY = 5,
    TX_AUDIO_MAX_AGE_MS = 120,
    TX_AUDIO_PRESSURE_AGE_MS = 60,
    TX_AUDIO_PRESSURE_HOLD_MS = 1200,
    HANDSHAKE_TIMEOUT_SEC = 8,
    SESSION_IDLE_SEC = 10,
    IO_INTERVAL_MS = 10,
    IO_RX_BURST = 4,
    RX_RING_ITEM_HEADER_BYTES = 8,
    RX_CONTROL_RESERVE_BYTES = 2 * (VOICE_QUIC_LIVE_MAX_FRAME + RX_RING_ITEM_HEADER_BYTES),
    NETWORK_POLL_MS = 500,
    SOCKET_RETRY_LIMIT_MS = 16,
    SOCKET_RETRY_INTERVAL_MS = 2,
    ARCHIVE_TIMEOUT_MS = 6000,
    AUDIO_STATS_INTERVAL_MS = 5000,
};

#define QUIC_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

static const char *TAG = "voice_quic";
static SemaphoreHandle_t s_queue_lock;
static RingbufHandle_t s_tx_control;
static RingbufHandle_t s_tx_audio;
static RingbufHandle_t s_rx;
static atomic_bool s_connected;
static atomic_bool s_suspended;
static atomic_uint s_epoch;
static atomic_uint s_connected_epoch;
static atomic_uint s_connected_session;
static atomic_uint s_tx_audio_lock_rejects;
static atomic_uint s_tx_audio_lock_recovered;
static atomic_uint s_tx_audio_ring_rejects;
static atomic_uint s_tx_control_deferred;
static atomic_uint s_audio_pressure_ms;
static atomic_bool s_archive_available;
static _Atomic(uint8_t *) s_archive_data;
static size_t s_archive_size;
#ifdef VOICE_VOICE_FRAME_PROFILE
static _Atomic(TaskHandle_t) s_profile_task;

TaskHandle_t voice_quic_profile_task(void)
{
    return atomic_load(&s_profile_task);
}
#endif

static void *voice_wolfssl_malloc(size_t size)
{
    void *pointer = heap_caps_malloc(size, QUIC_CAPS);
    if (pointer == NULL) {
        ESP_LOGE(TAG, "TLS PSRAM allocation failed: %u bytes", (unsigned)size);
    }
    return pointer;
}

static void voice_wolfssl_free(void *pointer)
{
    heap_caps_free(pointer);
}

static void *voice_wolfssl_realloc(void *pointer, size_t size)
{
    void *resized = heap_caps_realloc(pointer, size, QUIC_CAPS);
    if (resized == NULL && size != 0) {
        ESP_LOGE(TAG, "TLS PSRAM reallocation failed: %u bytes", (unsigned)size);
    }
    return resized;
}

typedef struct {
    uint32_t queued_ms;
    uint8_t frame[];
} queued_audio_t;

typedef struct {
    uint64_t offset;
    uint16_t size;
    uint16_t sent;
    uint16_t acked;
    uint8_t frame[VOICE_QUIC_LIVE_MAX_FRAME];
} retained_control_t;

typedef struct {
    size_t size;
    ngtcp2_tstamp retry_at, deadline;
    bool has_audio, retried;
} socket_packet_t;

typedef struct {
    const uint8_t *data;
    size_t size, sent, acked;
    int64_t stream_id;
    ngtcp2_tstamp started;
    bool fin;
} archive_stream_t;

#ifdef VOICE_VOICE_FRAME_PROFILE
enum { QUIC_PROFILE_STRIDE = 8 };

typedef struct {
    uint32_t calls;
    uint32_t samples;
    uint32_t total_us;
    uint32_t max_us;
} quic_timing_t;

static bool sample_timing(quic_timing_t *timing)
{
    return ++timing->calls % QUIC_PROFILE_STRIDE == 0;
}

static void record_timing(quic_timing_t *timing, uint32_t start_us)
{
    const uint32_t elapsed = (uint32_t)esp_timer_get_time() - start_us;
    ++timing->samples;
    timing->total_us += elapsed;
    if (elapsed > timing->max_us) timing->max_us = elapsed;
}
#endif

typedef struct {
    uint32_t audio_accepted;
    uint32_t tx_queue_wait_total_ms;
    uint32_t tx_queue_wait_max_ms;
    uint32_t audio_socket_sent;
    uint32_t audio_acked;
    uint32_t audio_loss_events;
    uint32_t tx_expired;
    uint32_t tx_local_drop;
    uint32_t tx_closed;
    uint32_t rx_queue_drop;
    uint32_t rx_control_reject;
    uint32_t socket_retries;
    uint32_t socket_drops;
    uint32_t socket_recovered;
    uint32_t socket_retry_expired;
#ifdef VOICE_VOICE_FRAME_PROFILE
    quic_timing_t select_wait;
    quic_timing_t rx_parse;
    quic_timing_t tx_build;
#endif
} quic_window_t;

typedef struct {
    ngtcp2_crypto_conn_ref connection_ref;
    ngtcp2_conn *connection;
    WOLFSSL_CTX *tls_context;
    WOLFSSL *tls;
    int fd;
    struct sockaddr_storage local, remote;
    ngtcp2_path path;
    int64_t stream_id;
    unsigned epoch;
    unsigned ordinal;
    bool authenticated;
    ngtcp2_tstamp last_frame;
    ngtcp2_tstamp window_start;
    ngtcp2_tstamp auth_started;
    uint64_t next_audio_id;
    quic_window_t window;
    uint64_t read_offset, read_credit, write_offset;
    unsigned head, retained;
    retained_control_t control[CONTROL_SLOTS];
    uint8_t incoming[VOICE_QUIC_LIVE_MAX_FRAME];
    size_t incoming_size;
    uint32_t reported_capture_id;
    bool capture_report_seen;
    queued_audio_t *audio;
    size_t audio_size;
    socket_packet_t socket_packet;
    archive_stream_t archive;
    uint8_t rx_packet[NGTCP2_MAX_UDP_PAYLOAD_SIZE];
    uint8_t tx_packet[NGTCP2_MAX_UDP_PAYLOAD_SIZE];
} session_t;

static ngtcp2_tstamp timestamp(void)
{
    return (ngtcp2_tstamp)esp_timer_get_time() * 1000;
}

static uint32_t milliseconds(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static bool session_active(const session_t *session)
{
    return !atomic_load(&s_suspended) && session->epoch == atomic_load(&s_epoch);
}

static void report_connect_phase(const session_t *session, const char *phase, const char *outcome,
                                 ngtcp2_tstamp started, ngtcp2_tstamp finished)
{
    ESP_LOGI(TAG, "quic_connect: epoch=%u session=%u phase=%s outcome=%s elapsed_us=%llu",
             session->epoch, session->ordinal, phase, outcome,
             (unsigned long long)((finished - started) / NGTCP2_MICROSECONDS));
}

static void report_endpoint_phase(const session_t *session, const char *phase, int status, ngtcp2_tstamp started)
{
    ESP_LOGI(TAG, "quic_connect: epoch=%u session=%u phase=%s outcome=%s elapsed_us=%llu status=%d",
             session->epoch, session->ordinal, phase,
             !session_active(session) ? "cancelled" : status == 0 ? "ok" : "failed",
             (unsigned long long)((timestamp() - started) / NGTCP2_MICROSECONDS), status);
}

bool voice_quic_connected(void)
{
    return atomic_load(&s_connected) && !atomic_load(&s_suspended) &&
        atomic_load(&s_connected_epoch) == atomic_load(&s_epoch);
}

static void note_audio_pressure(uint32_t now_ms)
{
    atomic_store_explicit(&s_audio_pressure_ms, now_ms, memory_order_relaxed);
}

bool voice_quic_audio_pressured(void)
{
    const uint32_t at = atomic_load_explicit(&s_audio_pressure_ms, memory_order_relaxed);
    return at != 0 && milliseconds() - at < TX_AUDIO_PRESSURE_HOLD_MS;
}

bool voice_quic_archive_pending(void)
{
    return atomic_load_explicit(&s_archive_data, memory_order_acquire) != NULL;
}

bool voice_quic_send_archive(uint8_t *data, size_t size)
{
    if (data == NULL || size == 0 || size > VOICE_QUIC_ARCHIVE_MAX_BYTES || !voice_quic_connected() ||
        !atomic_load(&s_archive_available) || xSemaphoreTake(s_queue_lock, 1) != pdTRUE) return false;
    const bool accepted = voice_quic_connected() && !voice_quic_archive_pending();
    if (accepted) {
        s_archive_size = size;
        atomic_store_explicit(&s_archive_data, data, memory_order_release);
    }
    xSemaphoreGive(s_queue_lock);
    return accepted;
}

void voice_quic_reset(void)
{
    atomic_fetch_add(&s_epoch, 1);
}

void voice_quic_set_suspended(bool suspended)
{
    if (atomic_exchange(&s_suspended, suspended) != suspended && suspended) voice_quic_reset();
}

esp_err_t voice_quic_send(const uint8_t *frame, size_t length, enum voice_quic_send_policy policy)
{
    const bool datagram = policy == VOICE_QUIC_SEND_LIVE_AUDIO || policy == VOICE_QUIC_SEND_REPLAY_AUDIO;
    const bool retryable_control = policy == VOICE_QUIC_SEND_RETRYABLE_CONTROL;
    if (frame == NULL || length < VOICE_FRAME_HEADER_BYTES || voice_quic_frame_size(frame, length) != length ||
        voice_quic_frame_is_audio(frame) != datagram || (datagram && length > VOICE_QUIC_LIVE_MAX_DATAGRAM))
        return ESP_ERR_INVALID_ARG;
    const unsigned session = atomic_load_explicit(&s_connected_session, memory_order_relaxed);
    if (!voice_quic_connected()) return ESP_ERR_INVALID_STATE;
    const uint32_t queued_ms = datagram ? milliseconds() : 0;
    const bool lock_contended = xSemaphoreTake(s_queue_lock, 0) != pdTRUE;
    /* A brief receive-side lock can overlap admission. Wait at most one tick
     * without refreshing the frame's queue age or waiting on a full ring. */
    if (lock_contended && (policy != VOICE_QUIC_SEND_LIVE_AUDIO ||
                           xSemaphoreTake(s_queue_lock, pdMS_TO_TICKS(1)) != pdTRUE)) {
        if (!voice_quic_connected() || session != atomic_load_explicit(&s_connected_session, memory_order_relaxed))
            return ESP_ERR_INVALID_STATE;
        if (datagram) atomic_fetch_add_explicit(&s_tx_audio_lock_rejects, 1, memory_order_relaxed);
        else if (retryable_control) atomic_fetch_add_explicit(&s_tx_control_deferred, 1, memory_order_relaxed);
        else return ESP_ERR_INVALID_STATE;
        return ESP_ERR_NO_MEM;
    }
    esp_err_t result = ESP_ERR_INVALID_STATE;
    if (voice_quic_connected() && session == atomic_load_explicit(&s_connected_session, memory_order_relaxed)) {
        if (!datagram) {
            result = xRingbufferSend(s_tx_control, frame, length, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
            if (result != ESP_OK) {
                if (retryable_control) atomic_fetch_add_explicit(&s_tx_control_deferred, 1, memory_order_relaxed);
                else voice_quic_reset();
            }
        } else {
            void *slot = NULL;
            if (xRingbufferSendAcquire(s_tx_audio, &slot, sizeof(queued_audio_t) + length, 0) == pdTRUE) {
                queued_audio_t *audio = slot;
                audio->queued_ms = queued_ms;
                memcpy(audio->frame, frame, length);
                result = xRingbufferSendComplete(s_tx_audio, slot) == pdTRUE ? ESP_OK : ESP_FAIL;
            } else {
                result = ESP_ERR_NO_MEM;
            }
            if (result == ESP_OK && lock_contended) {
                atomic_fetch_add_explicit(&s_tx_audio_lock_recovered, 1, memory_order_relaxed);
            } else if (result != ESP_OK) {
                atomic_fetch_add_explicit(&s_tx_audio_ring_rejects, 1, memory_order_relaxed);
                note_audio_pressure(milliseconds());
            }
        }
    }
    xSemaphoreGive(s_queue_lock);
    return result;
}

esp_err_t voice_quic_receive(uint8_t *frame, size_t capacity, size_t *length)
{
    if (frame == NULL || length == NULL) return ESP_ERR_INVALID_ARG;
    if (!voice_quic_connected() || xSemaphoreTake(s_queue_lock, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;
    esp_err_t result = ESP_ERR_NOT_FOUND;
    if (voice_quic_connected()) {
        size_t size;
        const void *packet = xRingbufferReceive(s_rx, &size, 0);
        if (packet != NULL) {
            if (size <= capacity) {
                memcpy(frame, packet, size);
                *length = size;
                result = ESP_OK;
            } else {
                result = ESP_ERR_INVALID_SIZE;
            }
            vRingbufferReturnItem(s_rx, (void *)packet);
        }
    }
    xSemaphoreGive(s_queue_lock);
    return result;
}

static void append_control(session_t *session, const uint8_t *frame, size_t size)
{
    retained_control_t *slot = &session->control[(session->head + session->retained) % CONTROL_SLOTS];
    slot->offset = session->write_offset;
    slot->size = (uint16_t)size;
    slot->sent = 0;
    slot->acked = 0;
    memcpy(slot->frame, frame, size);
    session->write_offset += size;
    ++session->retained;
}

static int acknowledge_control(ngtcp2_conn *conn, int64_t stream_id, uint64_t offset, uint64_t length,
                               void *user_data, void *stream_user_data)
{
    (void)conn;
    (void)stream_user_data;
    session_t *session = user_data;
    if (stream_id != session->stream_id) {
        archive_stream_t *archive = &session->archive;
        if (archive->data != NULL && stream_id == archive->stream_id) {
            if (offset > archive->sent || length > archive->sent - offset ||
                length > archive->size - archive->acked) return NGTCP2_ERR_CALLBACK_FAILURE;
            archive->acked += (size_t)length;
        }
        return 0;
    }
    if (offset > session->write_offset || length > session->write_offset - offset)
        return NGTCP2_ERR_CALLBACK_FAILURE;
    const uint64_t end = offset + length;
    for (unsigned i = 0; i < session->retained; ++i) {
        retained_control_t *slot = &session->control[(session->head + i) % CONTROL_SLOTS];
        const uint64_t first = offset > slot->offset ? offset : slot->offset;
        const uint64_t slot_end = slot->offset + slot->size;
        const uint64_t last = end < slot_end ? end : slot_end;
        if (last > first) slot->acked += (uint16_t)(last - first);
    }
    // Out-of-order acknowledgments may leave a hole in the oldest slot.
    while (session->retained != 0) {
        const retained_control_t *slot = &session->control[session->head];
        if (slot->acked != slot->size) break;
        session->head = (session->head + 1) % CONTROL_SLOTS;
        --session->retained;
    }
    return 0;
}

static int accept_control(session_t *session, size_t length)
{
    const uint8_t *frame = session->incoming;
    if (voice_quic_frame_is_audio(frame)) return NGTCP2_ERR_CALLBACK_FAILURE;
    const ngtcp2_tstamp now = timestamp();
    const bool authenticating = !session->authenticated;
    if (authenticating) {
        static const char ping[] = "ping";
        if (voice_frame_type(frame) != VOICE_FRAME_CONTROL || length != VOICE_FRAME_HEADER_BYTES + sizeof(ping) - 1 ||
            memcmp(frame + VOICE_FRAME_HEADER_BYTES, ping, sizeof(ping) - 1) != 0)
            return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    // Stateful controls cannot be dropped independently of their stream.
    if (xRingbufferSend(s_rx, frame, length, 0) != pdTRUE) {
        ++session->window.rx_control_reject;
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    session->last_frame = now;
    if (authenticating) {
        session->authenticated = true;
        atomic_store(&s_connected_epoch, session->epoch);
        atomic_store_explicit(&s_connected_session, session->ordinal, memory_order_relaxed);
        atomic_store(&s_connected, true);
        ESP_LOGI(TAG, "authenticated Wi-Fi voice connection ready");
        report_connect_phase(session, "auth", "ok", session->auth_started, now);
    }
    return 0;
}

static int receive_control(ngtcp2_conn *conn, uint32_t flags, int64_t stream_id, uint64_t offset,
                           const uint8_t *data, size_t length, void *user_data, void *stream_user_data)
{
    (void)conn;
    (void)stream_user_data;
    session_t *session = user_data;
    if (stream_id != session->stream_id || offset != session->read_offset ||
        (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0) return NGTCP2_ERR_CALLBACK_FAILURE;
    session->read_offset += length;
    session->read_credit += length;
    while (length != 0) {
        size_t expected = VOICE_FRAME_HEADER_BYTES;
        if (session->incoming_size >= expected) {
            expected = voice_quic_frame_size(session->incoming, session->incoming_size);
            if (expected == 0) return NGTCP2_ERR_CALLBACK_FAILURE;
        }
        const size_t space = expected - session->incoming_size;
        const size_t copy = length < space ? length : space;
        memcpy(session->incoming + session->incoming_size, data, copy);
        session->incoming_size += copy;
        data += copy;
        length -= copy;
        if (session->incoming_size >= VOICE_FRAME_HEADER_BYTES) {
            const size_t frame_size = voice_quic_frame_size(session->incoming, session->incoming_size);
            if (frame_size == 0) return NGTCP2_ERR_CALLBACK_FAILURE;
            if (session->incoming_size == frame_size) {
                const int result = accept_control(session, frame_size);
                if (result != 0) return result;
                session->incoming_size = 0;
            }
        }
    }
    return 0;
}

static int receive_datagram(ngtcp2_conn *conn, uint32_t flags, const uint8_t *data, size_t length, void *user_data)
{
    (void)conn;
    session_t *session = user_data;
    if (!session->authenticated || (flags & NGTCP2_DATAGRAM_FLAG_0RTT) != 0 ||
        !voice_quic_valid_audio_datagram(data, length)) return 0;
    session->last_frame = timestamp();
    // Only the QUIC task enqueues. The consumer can only release space between the check and send.
    // Free size is contiguous payload capacity, already excluding one NOSPLIT item header.
    const size_t audio_aligned_bytes = (length + 3) & ~(size_t)3;
    if (xRingbufferGetCurFreeSize(s_rx) < audio_aligned_bytes + RX_CONTROL_RESERVE_BYTES ||
        xRingbufferSend(s_rx, data, length, 0) != pdTRUE) ++session->window.rx_queue_drop;
    return 0;
}

static int ack_audio_datagram(ngtcp2_conn *conn, uint64_t id, void *user_data)
{
    (void)conn;
    (void)id;
    session_t *session = user_data;
    ++session->window.audio_acked;
    return 0;
}

static int lose_audio_datagram(ngtcp2_conn *conn, uint64_t id, void *user_data)
{
    (void)conn;
    (void)id;
    session_t *session = user_data;
    ++session->window.audio_loss_events;
    return 0;
}

static void finish_archive(session_t *session, const char *state)
{
    archive_stream_t *archive = &session->archive;
    ESP_LOGI(TAG, "quic_archive: epoch=%u session=%u bytes=%u sent=%u acked=%u elapsed_ms=%u state=%s",
             session->epoch, session->ordinal, (unsigned)archive->size, (unsigned)archive->sent,
             (unsigned)archive->acked, (unsigned)((timestamp() - archive->started) / NGTCP2_MILLISECONDS), state);
    *archive = (archive_stream_t){.stream_id = -1};
    heap_caps_free(atomic_exchange_explicit(&s_archive_data, NULL, memory_order_acq_rel));
}

static int stream_closed(ngtcp2_conn *conn, uint32_t flags, int64_t stream_id, uint64_t application_error,
                         void *user_data, void *stream_user_data)
{
    (void)conn;
    (void)application_error;
    (void)stream_user_data;
    session_t *session = user_data;
    if (stream_id == session->stream_id) return NGTCP2_ERR_CALLBACK_FAILURE;
    const archive_stream_t *archive = &session->archive;
    if (archive->data != NULL && stream_id == archive->stream_id) {
        const bool complete = !(flags & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET) &&
            archive->fin && archive->acked == archive->size;
        finish_archive(session, complete ? "acked" : "interrupted");
    }
    return 0;
}

static ngtcp2_conn *get_connection(ngtcp2_crypto_conn_ref *reference)
{
    session_t *session = reference->user_data;
    return session->connection;
}

static void random_cb(uint8_t *data, size_t length, const ngtcp2_rand_ctx *context)
{
    (void)context;
    esp_fill_random(data, length);
}

static int new_connection_id(ngtcp2_conn *conn, ngtcp2_cid *cid, uint8_t *token, size_t length, void *user_data)
{
    (void)conn;
    (void)user_data;
    esp_fill_random(cid->data, length);
    cid->datalen = length;
    esp_fill_random(token, NGTCP2_STATELESS_RESET_TOKENLEN);
    return 0;
}

static void *quic_malloc(size_t size, void *user_data)
{
    (void)user_data;
    return heap_caps_malloc(size, QUIC_CAPS);
}

static void quic_free(void *pointer, void *user_data)
{
    (void)user_data;
    heap_caps_free(pointer);
}

static void *quic_calloc(size_t count, size_t size, void *user_data)
{
    (void)user_data;
    return heap_caps_calloc(count, size, QUIC_CAPS);
}

static void *quic_realloc(void *pointer, size_t size, void *user_data)
{
    (void)user_data;
    return heap_caps_realloc(pointer, size, QUIC_CAPS);
}

static bool service_matches(const mdns_result_t *record, const char *hostname)
{
    return record && record->hostname && strcasecmp(record->hostname, hostname) == 0 &&
        record->port == VOICE_QUIC_PORT;
}

static bool service_txt_ipv4(const mdns_result_t *record, struct in_addr *address)
{
    if (!record || !record->txt || !record->txt_value_len) return false;
    for (size_t i = 0; i < record->txt_count; ++i) {
        const mdns_txt_item_t *item = &record->txt[i];
        if (item->key && strcasecmp(item->key, "ipv4") == 0 && item->value &&
            strlen(item->value) == record->txt_value_len[i] &&
            inet_pton(AF_INET, item->value, address) == 1 && address->s_addr != INADDR_ANY)
            return true;
    }
    return false;
}

static bool resolve_named_service_ipv4(const session_t *session, const char *hostname, struct in_addr *address)
{
    // The Windows backend publishes Voice._voice._udp.local even if its host A record is absent.
    const uint32_t quick_timeout_ms = 500;
    mdns_result_t *result = NULL;
    const ngtcp2_tstamp srv_started = timestamp();
    const esp_err_t srv = mdns_query_srv("Voice", "_voice", "_udp", quick_timeout_ms, &result);
    const bool matched = srv == ESP_OK && service_matches(result, hostname);
    report_endpoint_phase(session, "mdns_srv", srv == ESP_OK && !matched ? ESP_ERR_NOT_FOUND : srv, srv_started);
    if (matched) {
        for (const mdns_ip_addr_t *ip = result->addr; ip; ip = ip->next) {
            if (ip->addr.type == ESP_IPADDR_TYPE_V4 && ip->addr.u_addr.ip4.addr != INADDR_ANY) {
                address->s_addr = ip->addr.u_addr.ip4.addr;
                mdns_query_results_free(result);
                return true;
            }
        }
    }
    mdns_query_results_free(result);
    if (!matched || !session_active(session)) return false;

    result = NULL;
    const ngtcp2_tstamp txt_started = timestamp();
    const esp_err_t txt = mdns_query_txt("Voice", "_voice", "_udp", quick_timeout_ms, &result);
    const bool found = txt == ESP_OK && service_txt_ipv4(result, address);
    mdns_query_results_free(result);
    report_endpoint_phase(session, "mdns_txt", txt == ESP_OK && !found ? ESP_ERR_NOT_FOUND : txt, txt_started);
    return found;
}

static bool resolve_service_ipv4(const session_t *session, const char *hostname, struct in_addr *address)
{
    mdns_result_t *results = NULL;
    // Windows may publish PTR/SRV/TXT for the service without answering for its host alias.
    const ngtcp2_tstamp started = timestamp();
    const esp_err_t error = mdns_query_generic(NULL, "_voice", "_udp", MDNS_TYPE_PTR,
                                               MDNS_QUERY_UNICAST, 1800, 4, &results);
    bool found = false;
    for (const mdns_result_t *record = results; error == ESP_OK && record && !found; record = record->next) {
        found = service_matches(record, hostname) && service_txt_ipv4(record, address);
    }
    mdns_query_results_free(results);
    report_endpoint_phase(session, "mdns_browse", error == ESP_OK && !found ? ESP_ERR_NOT_FOUND : error, started);
    return found;
}

static bool resolve_server_ipv4(const session_t *session, struct in_addr *address)
{
    const ngtcp2_tstamp config_started = timestamp();
    if (inet_pton(AF_INET, VOICE_QUIC_HOST, address) == 1) return true;

    char hostname[64];
    const char *const configured_host = VOICE_QUIC_HOST;
    size_t host_length = strlen(configured_host);
    if (host_length > 0 && configured_host[host_length - 1] == '.') --host_length;
    const size_t suffix_length = sizeof(".local") - 1;
    if (host_length > suffix_length &&
        strncasecmp(configured_host + host_length - suffix_length, ".local", suffix_length) == 0)
        host_length -= suffix_length;
    if (host_length == 0 || host_length >= sizeof(hostname)) {
        report_endpoint_phase(session, "mdns_config", ESP_ERR_INVALID_ARG, config_started);
        return false;
    }
    memcpy(hostname, configured_host, host_length);
    hostname[host_length] = '\0';

    if (resolve_named_service_ipv4(session, hostname, address)) return session_active(session);
    if (!session_active(session)) return false;
    const ngtcp2_tstamp started = timestamp();
    esp_ip4_addr_t resolved = {0};
    const esp_err_t lookup = mdns_query_a(hostname, 2500, &resolved);
    const bool found = lookup == ESP_OK && resolved.addr != INADDR_ANY;
    report_endpoint_phase(session, "mdns_a", lookup == ESP_OK && !found ? ESP_ERR_NOT_FOUND : lookup, started);
    if (!session_active(session)) return false;
    if (found) {
        address->s_addr = resolved.addr;
        return true;
    }
    return resolve_service_ipv4(session, hostname, address) && session_active(session);
}

static int setup_socket(session_t *session)
{
    struct sockaddr_in remote = {0};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(VOICE_QUIC_PORT);
    if (!session_active(session) || !resolve_server_ipv4(session, &remote.sin_addr) ||
        !session_active(session)) return -1;

    const socklen_t remote_length = sizeof(remote);
    memset(&session->remote, 0, sizeof(session->remote));
    memcpy(&session->remote, &remote, remote_length);
    ngtcp2_tstamp started = timestamp();
    session->fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    report_endpoint_phase(session, "udp_open", session->fd < 0 ? errno : 0, started);
    if (session->fd < 0) return -1;
    started = timestamp();
    const int connected = connect(session->fd, (struct sockaddr *)&remote, remote_length);
    report_endpoint_phase(session, "udp_connect", connected != 0 ? errno : 0, started);
    if (connected != 0) return -1;
    socklen_t local_length = sizeof(session->local);
    started = timestamp();
    const int local = getsockname(session->fd, (struct sockaddr *)&session->local, &local_length);
    report_endpoint_phase(session, "udp_local", local != 0 ? errno : 0, started);
    if (local != 0) return -1;
    session->path.local.addr = (struct sockaddr *)&session->local;
    session->path.local.addrlen = local_length;
    session->path.remote.addr = (struct sockaddr *)&session->remote;
    session->path.remote.addrlen = remote_length;
    return 0;
}

static int setup_tls(session_t *session)
{
    const size_t ca_length = (size_t)(voice_quic_ca_end - voice_quic_ca_start);
    session->tls_context = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    if (ca_length == 0 || ca_length > LONG_MAX || session->tls_context == NULL ||
        ngtcp2_crypto_wolfssl_configure_client_context(session->tls_context) != 0 ||
        wolfSSL_CTX_load_verify_buffer(session->tls_context, voice_quic_ca_start,
                                      (long)ca_length, WOLFSSL_FILETYPE_PEM) != WOLFSSL_SUCCESS) return -1;
    wolfSSL_CTX_set_verify(session->tls_context, WOLFSSL_VERIFY_PEER, NULL);
    session->tls = wolfSSL_new(session->tls_context);
    char protocols[] = VOICE_QUIC_LIVE_ALPN;
    if (session->tls == NULL ||
        wolfSSL_set_app_data(session->tls, &session->connection_ref) != WOLFSSL_SUCCESS ||
        wolfSSL_UseALPN(session->tls, protocols, sizeof(protocols) - 1,
                       WOLFSSL_ALPN_FAILED_ON_MISMATCH) != WOLFSSL_SUCCESS) return -1;
    wolfSSL_set_connect_state(session->tls);
    uint8_t ip[16];
    if (inet_pton(AF_INET, VOICE_QUIC_SERVER_NAME, ip) == 1 ||
        inet_pton(AF_INET6, VOICE_QUIC_SERVER_NAME, ip) == 1)
        return wolfSSL_check_ip_address(session->tls, VOICE_QUIC_SERVER_NAME) == WOLFSSL_SUCCESS ? 0 : -1;
    return wolfSSL_check_domain_name(session->tls, VOICE_QUIC_SERVER_NAME) == WOLFSSL_SUCCESS &&
        wolfSSL_UseSNI(session->tls, WOLFSSL_SNI_HOST_NAME, VOICE_QUIC_SERVER_NAME,
                       sizeof(VOICE_QUIC_SERVER_NAME) - 1) == WOLFSSL_SUCCESS ? 0 : -1;
}

static int setup_quic(session_t *session)
{
    const ngtcp2_callbacks callbacks = {
        .client_initial = ngtcp2_crypto_client_initial_cb,
        .recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb,
        .encrypt = ngtcp2_crypto_encrypt_cb,
        .decrypt = ngtcp2_crypto_decrypt_cb,
        .hp_mask = ngtcp2_crypto_hp_mask_cb,
        .recv_retry = ngtcp2_crypto_recv_retry_cb,
        .recv_stream_data = receive_control,
        .acked_stream_data_offset = acknowledge_control,
        .stream_close = stream_closed,
        .recv_datagram = receive_datagram,
        .ack_datagram = ack_audio_datagram,
        .lost_datagram = lose_audio_datagram,
        .rand = random_cb,
        .get_new_connection_id = new_connection_id,
        .update_key = ngtcp2_crypto_update_key_cb,
        .delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb,
        .delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb,
        .get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb,
        .version_negotiation = ngtcp2_crypto_version_negotiation_cb,
    };
    static const ngtcp2_mem memory = {
        .malloc = quic_malloc, .free = quic_free, .calloc = quic_calloc, .realloc = quic_realloc,
    };
    ngtcp2_settings settings;
    ngtcp2_settings_default(&settings);
    settings.initial_ts = timestamp();
    settings.max_tx_udp_payload_size = sizeof(session->tx_packet);
    settings.no_pmtud = 1;
    settings.handshake_timeout = HANDSHAKE_TIMEOUT_SEC * NGTCP2_SECONDS;
    ngtcp2_transport_params params;
    ngtcp2_transport_params_default(&params);
    params.initial_max_stream_data_bidi_local = 2 * VOICE_QUIC_LIVE_MAX_FRAME;
    params.initial_max_data = params.initial_max_stream_data_bidi_local;
    params.max_udp_payload_size = sizeof(session->rx_packet);
    params.max_datagram_frame_size = sizeof(session->rx_packet);
    params.max_idle_timeout = SESSION_IDLE_SEC * NGTCP2_SECONDS;
    ngtcp2_cid destination = {.datalen = NGTCP2_MIN_INITIAL_DCIDLEN};
    ngtcp2_cid source = {.datalen = 8};
    esp_fill_random(destination.data, destination.datalen);
    esp_fill_random(source.data, source.datalen);
    const int result = ngtcp2_conn_client_new(&session->connection, &destination, &source, &session->path,
        NGTCP2_PROTO_VER_V2, &callbacks, &settings, &params, &memory, session);
    if (result != 0) return result;
    ngtcp2_conn_set_tls_native_handle(session->connection, session->tls);
    return 0;
}

static int start_control(session_t *session)
{
    if (session->stream_id != -1 || !ngtcp2_conn_get_handshake_completed(session->connection)) return 0;
    if (session->auth_started == 0) {
        session->auth_started = timestamp();
        report_connect_phase(session, "handshake", "ok", session->window_start, session->auth_started);
    }
    char *selected = NULL;
    unsigned short length = 0;
    const ngtcp2_transport_params *peer = ngtcp2_conn_get_remote_transport_params(session->connection);
    if (wolfSSL_ALPN_GetProtocol(session->tls, &selected, &length) != WOLFSSL_SUCCESS ||
        length != sizeof(VOICE_QUIC_LIVE_ALPN) - 1 || memcmp(selected, VOICE_QUIC_LIVE_ALPN, length) != 0 ||
        peer == NULL || peer->max_datagram_frame_size < VOICE_QUIC_LIVE_MAX_DATAGRAM + 3)
        return NGTCP2_ERR_CALLBACK_FAILURE;
    const int result = ngtcp2_conn_open_bidi_stream(session->connection, &session->stream_id, NULL);
    if (result == NGTCP2_ERR_STREAM_ID_BLOCKED) return 0;
    if (result != 0) return result;
    ESP_LOGI(TAG, "quic_version: ngtcp2=%s wire=0x%08" PRIx32 " tls=%s alpn=%s",
        ngtcp2_version(0)->version_str, ngtcp2_conn_get_negotiated_version(session->connection),
        wolfSSL_get_version(session->tls), VOICE_QUIC_LIVE_ALPN);
    atomic_store(&s_archive_available, peer->initial_max_streams_uni != 0);

    static const char auth[] = VOICE_QUIC_AUTH_PREFIX VOICE_QUIC_DEVICE_KEY;
    const size_t payload_size = sizeof(auth) - 1;
    const uint32_t now = milliseconds();
    uint8_t frame[VOICE_FRAME_HEADER_BYTES + sizeof(auth) - 1];
    voice_frame_write_header(frame, VOICE_FRAME_CONTROL, 0, 0, (uint16_t)payload_size, now);
    memcpy(frame + VOICE_FRAME_HEADER_BYTES, auth, payload_size);
    append_control(session, frame, sizeof(frame));
    return 0;
}

static void fill_controls(session_t *session)
{
    while (session->authenticated && session->retained < CONTROL_SLOTS) {
        size_t size;
        uint8_t *frame = xRingbufferReceive(s_tx_control, &size, 0);
        if (frame == NULL) break;
        append_control(session, frame, size);
        /* The terminal status has offered/DMA u16 values followed by a u32 ID.
         * Legacy delivery status carries only the first four bytes. */
        const bool capture_report = size == VOICE_FRAME_HEADER_BYTES + 8 && voice_frame_type(frame) == VOICE_FRAME_STATUS;
        const uint32_t id = capture_report ? voice_capture_read_id(frame + VOICE_FRAME_HEADER_BYTES + 4) : 0;
        vRingbufferReturnItem(s_tx_control, frame);
        if (capture_report && (!session->capture_report_seen || session->reported_capture_id != id)) {
            ESP_LOGI(TAG, "quic_capture: epoch=%u session=%u id=%" PRIu32, session->epoch, session->ordinal, id);
            session->reported_capture_id = id;
            session->capture_report_seen = true;
        }
    }
}

static ngtcp2_ssize write_control(session_t *session, ngtcp2_tstamp now)
{
    fill_controls(session);
    for (unsigned i = 0; i < session->retained; ++i) {
        retained_control_t *slot = &session->control[(session->head + i) % CONTROL_SLOTS];
        if (slot->sent == slot->size) continue;
        ngtcp2_ssize consumed = -1;
        const ngtcp2_ssize result = ngtcp2_conn_write_stream(session->connection, NULL, NULL,
            session->tx_packet, sizeof(session->tx_packet), &consumed, NGTCP2_WRITE_STREAM_FLAG_NONE,
            session->stream_id, slot->frame + slot->sent, slot->size - slot->sent, now);
        if (consumed > 0) slot->sent += (uint16_t)consumed;
        return result == NGTCP2_ERR_STREAM_DATA_BLOCKED ? 0 : result;
    }
    return 0;
}

static int prepare_archive(session_t *session, ngtcp2_tstamp now)
{
    if (!session->authenticated) return 0;
    archive_stream_t *archive = &session->archive;
    if (archive->data == NULL) {
        const uint8_t *data = atomic_load_explicit(&s_archive_data, memory_order_acquire);
        if (data == NULL) return 0;
        *archive = (archive_stream_t){.data = data, .size = s_archive_size, .stream_id = -1, .started = now};
    }
    if (now - archive->started >= (ngtcp2_tstamp)ARCHIVE_TIMEOUT_MS * NGTCP2_MILLISECONDS) {
        // ngtcp2 discards every unacknowledged application byte on successful write shutdown.
        const int result = archive->stream_id == -1 ? 0 :
            ngtcp2_conn_shutdown_stream_write(session->connection, 0, archive->stream_id, 1);
        if (result == 0 && archive->data != NULL) finish_archive(session, "timeout");
        return result;
    }
    if (archive->stream_id != -1) return 0;
    const int result = ngtcp2_conn_open_uni_stream(session->connection, &archive->stream_id, NULL);
    return result == NGTCP2_ERR_STREAM_ID_BLOCKED ? 0 : result;
}

static ngtcp2_ssize write_archive(session_t *session, ngtcp2_tstamp now)
{
    archive_stream_t *archive = &session->archive;
    if (archive->stream_id == -1 || archive->fin) return 0;
    ngtcp2_ssize consumed = -1;
    const ngtcp2_ssize result = ngtcp2_conn_write_stream(session->connection, NULL, NULL,
        session->tx_packet, sizeof(session->tx_packet), &consumed, NGTCP2_WRITE_STREAM_FLAG_FIN,
        archive->stream_id, archive->data + archive->sent, archive->size - archive->sent, now);
    if (consumed > 0) {
        archive->sent += (size_t)consumed;
        archive->fin = archive->sent == archive->size;
    }
    if (result == NGTCP2_ERR_STREAM_SHUT_WR || result == NGTCP2_ERR_STREAM_NOT_FOUND) {
        // The peer has aborted this stream; stop retaining bytes for future sends.
        const int stopped = ngtcp2_conn_shutdown_stream_write(session->connection, 0, archive->stream_id, 1);
        if (stopped == 0 && archive->data != NULL) finish_archive(session, "interrupted");
        return stopped;
    }
    return result == NGTCP2_ERR_STREAM_DATA_BLOCKED ? 0 : result;
}

static void return_audio(session_t *session)
{
    if (session->audio == NULL) return;
    vRingbufferReturnItem(s_tx_audio, session->audio);
    session->audio = NULL;
}

static ngtcp2_ssize write_audio(session_t *session, ngtcp2_tstamp now, bool *has_audio, uint32_t *audio_age_ms)
{
    if (!session->authenticated) return 0;
    if (session->audio == NULL) session->audio = xRingbufferReceive(s_tx_audio, &session->audio_size, 0);
    uint32_t queue_wait_ms = 0;
    while (session->audio != NULL) {
        const uint32_t now_ms = milliseconds();
        queue_wait_ms = now_ms - session->audio->queued_ms;
        if (queue_wait_ms >= TX_AUDIO_PRESSURE_AGE_MS) note_audio_pressure(now_ms);
        if (queue_wait_ms <= TX_AUDIO_MAX_AGE_MS) break;
        ++session->window.tx_expired;
        return_audio(session);
        session->audio = xRingbufferReceive(s_tx_audio, &session->audio_size, 0);
    }
    if (session->audio == NULL) return 0;
    int accepted = 0;
    const ngtcp2_ssize result = ngtcp2_conn_write_datagram(session->connection, NULL, NULL,
        session->tx_packet, sizeof(session->tx_packet), &accepted, NGTCP2_WRITE_DATAGRAM_FLAG_NONE, session->next_audio_id,
        session->audio->frame, session->audio_size - sizeof(queued_audio_t), now);
    if (accepted) {
        ++session->window.audio_accepted;
        session->window.tx_queue_wait_total_ms += queue_wait_ms;
        if (queue_wait_ms > session->window.tx_queue_wait_max_ms)
            session->window.tx_queue_wait_max_ms = queue_wait_ms;
        ++session->next_audio_id;
        *has_audio = result > 0;
        *audio_age_ms = queue_wait_ms;
        return_audio(session);
    }
    return result;
}

static int send_socket_packet(session_t *session, ngtcp2_tstamp now)
{
    socket_packet_t *packet = &session->socket_packet;
    if (now < packet->retry_at) return 0;
    int result = 1;
    if (!packet->retried || now < packet->deadline) {
        bool writable = true;
        if (packet->retried) {
            fd_set sockets;
            FD_ZERO(&sockets);
            FD_SET(session->fd, &sockets);
            struct timeval timeout = {0};
            const int ready = select(session->fd + 1, NULL, &sockets, NULL, &timeout);
            writable = ready > 0;
            if (ready < 0 && errno != EINTR) result = NGTCP2_ERR_CALLBACK_FAILURE;
        }
        if (writable) {
            const int sent = send(session->fd, session->tx_packet, packet->size, MSG_DONTWAIT);
            if (sent == (int)packet->size) {
                if (packet->has_audio) ++session->window.audio_socket_sent;
                if (packet->retried) ++session->window.socket_recovered;
                packet->size = 0;
                ngtcp2_conn_update_pkt_tx_time(session->connection, timestamp());
                return 1;
            }
            if (sent >= 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK &&
                              errno != ENOBUFS && errno != ENOMEM)) result = NGTCP2_ERR_CALLBACK_FAILURE;
            else ++session->window.socket_retries;
        }
    }
    if (result > 0 && now < packet->deadline) {
        const ngtcp2_tstamp retry = now + SOCKET_RETRY_INTERVAL_MS * NGTCP2_MILLISECONDS;
        packet->retry_at = retry < packet->deadline ? retry : packet->deadline;
        if (packet->retried) note_audio_pressure(milliseconds());
        packet->retried = true;
        return 0;
    }
    ++session->window.socket_drops;
    if (packet->has_audio) ++session->window.tx_local_drop;
    if (result > 0) {
        ++session->window.socket_retry_expired;
        note_audio_pressure(milliseconds());
        ngtcp2_conn_update_pkt_tx_time(session->connection, now);
    }
    packet->size = 0;
    return result;
}

static int output_packet(session_t *session, ngtcp2_tstamp now, bool *archive_turn)
{
    if (session->socket_packet.size != 0) return send_socket_packet(session, now);
#ifdef VOICE_VOICE_FRAME_PROFILE
    quic_timing_t *timing = &session->window.tx_build;
    const bool sampled = session->authenticated && sample_timing(timing);
#endif
    bool has_audio = false;
    uint32_t audio_age_ms = 0;
    ngtcp2_ssize length = write_control(session, now);
    if (length == 0) length = write_audio(session, now, &has_audio, &audio_age_ms);
    if (length == 0 && *archive_turn && session->audio == NULL) {
        length = write_archive(session, now);
        if (length > 0) *archive_turn = false;
    }
    if (length == 0) length = ngtcp2_conn_write_pkt(session->connection, NULL, NULL,
        session->tx_packet, sizeof(session->tx_packet), now);
#ifdef VOICE_VOICE_FRAME_PROFILE
    if (sampled) record_timing(timing, (uint32_t)(now / NGTCP2_MICROSECONDS));
#endif
    if (length <= 0) return (int)length;
    // ngtcp2 has committed this packet. Keep its exact bytes until sent or expired.
    unsigned retry_ms = SOCKET_RETRY_LIMIT_MS;
    if (has_audio && TX_AUDIO_MAX_AGE_MS - audio_age_ms < retry_ms)
        retry_ms = TX_AUDIO_MAX_AGE_MS - audio_age_ms;
    session->socket_packet = (socket_packet_t){.size = (size_t)length, .has_audio = has_audio,
                                                .deadline = now + retry_ms * NGTCP2_MILLISECONDS};
    return send_socket_packet(session, now);
}

static int read_packets(session_t *session, uint64_t wait_us)
{
    fd_set sockets;
    FD_ZERO(&sockets);
    FD_SET(session->fd, &sockets);
    struct timeval timeout = {.tv_sec = 0, .tv_usec = (suseconds_t)wait_us};
#ifdef VOICE_VOICE_FRAME_PROFILE
    quic_timing_t *wait = &session->window.select_wait;
    const bool sample_wait = session->authenticated && sample_timing(wait);
    const uint32_t wait_start_us = sample_wait ? (uint32_t)esp_timer_get_time() : 0;
#endif
    const int ready = select(session->fd + 1, &sockets, NULL, NULL, &timeout);
    const int wait_error = ready < 0 ? errno : 0;
#ifdef VOICE_VOICE_FRAME_PROFILE
    if (sample_wait) record_timing(wait, wait_start_us);
#endif
    if (ready == 0 || (ready < 0 && wait_error == EINTR)) return 0;
    if (ready < 0) return NGTCP2_ERR_CALLBACK_FAILURE;
    /* Drain queued datagrams after one readiness check, then give TX and timers a turn. */
    for (unsigned packet = 0; packet < IO_RX_BURST; ++packet) {
        if (!session_active(session)) break;
        const int length = recv(session->fd, session->rx_packet, sizeof(session->rx_packet), MSG_DONTWAIT);
        if (length == 0) continue; // An empty UDP datagram does not carry a QUIC packet.
        if (length < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
        if (length < 0) return NGTCP2_ERR_CALLBACK_FAILURE;
        ngtcp2_pkt_info info = {0};
#ifdef VOICE_VOICE_FRAME_PROFILE
        quic_timing_t *parse = &session->window.rx_parse;
        const bool sample_parse = session->authenticated && sample_timing(parse);
#endif
        const ngtcp2_tstamp received_at = timestamp();
        const int result = ngtcp2_conn_read_pkt(session->connection, &session->path, &info,
            session->rx_packet, (size_t)length, received_at);
#ifdef VOICE_VOICE_FRAME_PROFILE
        if (sample_parse) record_timing(parse, (uint32_t)(received_at / NGTCP2_MICROSECONDS));
#endif
        if (result != 0) return result;
        if (session->read_credit != 0) {
            const uint64_t credit = session->read_credit;
            session->read_credit = 0;
            const int extended = ngtcp2_conn_extend_max_stream_offset(session->connection, session->stream_id, credit);
            if (extended != 0) return extended;
            ngtcp2_conn_extend_max_offset(session->connection, credit);
        }
    }
    return 0;
}

static uint32_t station_address(void)
{
    esp_netif_t *station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t address;
    return station != NULL && esp_netif_is_netif_up(station) &&
        esp_netif_get_ip_info(station, &address) == ESP_OK ? address.ip.addr : 0;
}

static bool valid_clock(void)
{
    const time_t now = time(NULL);
    if (now >= INT64_C(1704067200) && now < INT64_C(4102444800)) return true;
    static bool requested;
    if (!requested) {
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(VOICE_QUIC_NTP_HOST);
        const esp_err_t result = esp_netif_sntp_init(&config);
        requested = result == ESP_OK || result == ESP_ERR_INVALID_STATE;
        if (requested) ESP_LOGI(TAG, "waiting for a valid TLS clock");
    }
    return false;
}

static void report_quic_window(session_t *session, ngtcp2_tstamp now, bool final)
{
    ngtcp2_conn_info info;
    ngtcp2_conn_get_conn_info(session->connection, &info);
    const quic_window_t *window = &session->window;
    const unsigned lock_rejects = atomic_exchange_explicit(&s_tx_audio_lock_rejects, 0, memory_order_relaxed);
    const unsigned ring_rejects = atomic_exchange_explicit(&s_tx_audio_ring_rejects, 0, memory_order_relaxed);
    const unsigned lock_recovered = atomic_exchange_explicit(&s_tx_audio_lock_recovered, 0, memory_order_relaxed);
    const unsigned control_deferred = atomic_exchange_explicit(&s_tx_control_deferred, 0, memory_order_relaxed);
    // ACK and loss are packet events. The peer can still acknowledge a declared loss later.
    ESP_LOGI(TAG, "quic_telemetry: epoch=%u session=%u window_us=%llu final=%d srtt_us=%llu rttvar_us=%llu "
                  "pto_us=%llu cwnd_bytes=%llu in_flight_bytes=%llu audio_accepted=%u audio_socket_sent=%u "
                  "tx_queue_wait_total_ms=%u tx_queue_wait_max_ms=%u "
                  "audio_acked=%u audio_loss_events=%u tx_queue_reject=%u tx_queue_lock_busy=%u tx_queue_ring_reject=%u "
                  "tx_expired=%u tx_local_drop=%u "
                  "tx_closed=%u rx_queue_drop=%u rx_control_reject=%u socket_retries=%u socket_drops=%u "
                  "socket_recovered=%u socket_retry_expired=%u tx_audio_lock_recovered=%u tx_control_deferred=%u",
             session->epoch, session->ordinal, (unsigned long long)((now - session->window_start) / NGTCP2_MICROSECONDS),
             final, (unsigned long long)(info.smoothed_rtt / NGTCP2_MICROSECONDS),
             (unsigned long long)(info.rttvar / NGTCP2_MICROSECONDS),
             (unsigned long long)(ngtcp2_conn_get_pto(session->connection) / NGTCP2_MICROSECONDS),
             (unsigned long long)info.cwnd, (unsigned long long)info.bytes_in_flight, window->audio_accepted,
             window->audio_socket_sent, window->tx_queue_wait_total_ms, window->tx_queue_wait_max_ms,
             window->audio_acked, window->audio_loss_events, lock_rejects + ring_rejects, lock_rejects, ring_rejects,
             window->tx_expired, window->tx_local_drop, window->tx_closed, window->rx_queue_drop, window->rx_control_reject,
              window->socket_retries, window->socket_drops, window->socket_recovered, window->socket_retry_expired,
              lock_recovered, control_deferred);
#ifdef VOICE_VOICE_FRAME_PROFILE
    ESP_LOGI(TAG, "quic_hotspot: epoch=%u session=%u window_us=%llu final=%d stride=%u "
                  "select_samples=%u select_wait_total_us=%u select_wait_max_us=%u "
                  "rx_samples=%u rx_parse_total_us=%u rx_parse_max_us=%u "
                  "tx_samples=%u tx_build_total_us=%u tx_build_max_us=%u",
             session->epoch, session->ordinal, (unsigned long long)((now - session->window_start) / NGTCP2_MICROSECONDS),
             final, (unsigned)QUIC_PROFILE_STRIDE,
             window->select_wait.samples, window->select_wait.total_us, window->select_wait.max_us,
             window->rx_parse.samples, window->rx_parse.total_us, window->rx_parse.max_us,
             window->tx_build.samples, window->tx_build.total_us, window->tx_build.max_us);
#endif
    session->window_start = now;
    session->window = (quic_window_t){0};
}

static int run_session(session_t *session, uint32_t local_address)
{
    session->window_start = timestamp();
    const ngtcp2_tstamp deadline = session->window_start + HANDSHAKE_TIMEOUT_SEC * NGTCP2_SECONDS;
    ngtcp2_tstamp next_network_poll = 0;
    ngtcp2_tstamp next_audio_stats = session->window_start + AUDIO_STATS_INTERVAL_MS * NGTCP2_MILLISECONDS;
    while (session_active(session)) {
        const ngtcp2_tstamp now = timestamp();
        if (session->authenticated && now >= next_audio_stats) {
            report_quic_window(session, now, false);
            next_audio_stats = now + AUDIO_STATS_INTERVAL_MS * NGTCP2_MILLISECONDS;
        }
        if (!session->authenticated && now >= deadline) return NGTCP2_ERR_HANDSHAKE_TIMEOUT;
        if (session->authenticated && now - session->last_frame >= SESSION_IDLE_SEC * NGTCP2_SECONDS)
            return NGTCP2_ERR_IDLE_CLOSE;
        if (now >= next_network_poll) {
            if (station_address() != local_address) return 0;
            next_network_poll = now + NETWORK_POLL_MS * NGTCP2_MILLISECONDS;
        }
        if (ngtcp2_conn_get_expiry(session->connection) <= now) {
            const int expired = ngtcp2_conn_handle_expiry(session->connection, now);
            if (expired != 0) return expired;
        }
        const int start = start_control(session);
        if (start != 0) return start;
        const int archive = prepare_archive(session, now);
        if (archive != 0) return archive;
        bool archive_turn = true;
        for (unsigned packet = 0; packet < 8; ++packet) {
            const int written = output_packet(session, timestamp(), &archive_turn);
            if (written < 0) return written;
            if (written == 0) break;
        }
        const ngtcp2_tstamp after_write = timestamp();
        const ngtcp2_tstamp expiry = ngtcp2_conn_get_expiry(session->connection);
        const ngtcp2_tstamp poll_at = after_write + IO_INTERVAL_MS * NGTCP2_MILLISECONDS;
        ngtcp2_tstamp wake = expiry < poll_at ? expiry : poll_at;
        if (session->socket_packet.size != 0 && session->socket_packet.retry_at < wake)
            wake = session->socket_packet.retry_at;
        const int read = read_packets(session, wake > after_write ? (wake - after_write + 999) / 1000 : 0);
        if (read != 0) return read;
    }
    return 0;
}

static uint32_t clear_ring(RingbufHandle_t ring)
{
    size_t size;
    void *item;
    uint32_t count = 0;
    while ((item = xRingbufferReceive(ring, &size, 0)) != NULL) {
        vRingbufferReturnItem(ring, item);
        ++count;
    }
    return count;
}

static void end_session(session_t *session)
{
    xSemaphoreTake(s_queue_lock, portMAX_DELAY);
    atomic_store(&s_connected, false);
    atomic_store(&s_archive_available, false);
    atomic_store_explicit(&s_audio_pressure_ms, 0, memory_order_relaxed);
    session->window.tx_closed = (session->audio != NULL) +
        (session->socket_packet.size != 0 && session->socket_packet.has_audio);
    return_audio(session);
    clear_ring(s_rx);
    session->window.tx_closed += clear_ring(s_tx_audio);
    clear_ring(s_tx_control);
    xSemaphoreGive(s_queue_lock);
    if (session->connection != NULL) {
        if (session->authenticated) {
            report_quic_window(session, timestamp(), true);
            ngtcp2_ccerr close_error;
            ngtcp2_ccerr_default(&close_error);
            const ngtcp2_ssize length = ngtcp2_conn_write_connection_close(session->connection, NULL, NULL,
                session->tx_packet, sizeof(session->tx_packet), &close_error, timestamp());
            if (length > 0) send(session->fd, session->tx_packet, (size_t)length, MSG_DONTWAIT);
        }
        ngtcp2_conn_del(session->connection);
    }
    if (session->archive.data != NULL) finish_archive(session, "disconnected");
    else heap_caps_free(atomic_exchange_explicit(&s_archive_data, NULL, memory_order_acq_rel));
    if (session->tls != NULL) wolfSSL_free(session->tls);
    if (session->tls_context != NULL) wolfSSL_CTX_free(session->tls_context);
    if (session->fd >= 0) close(session->fd);
}

static bool open_session(session_t *session)
{
    const ngtcp2_tstamp endpoint_start = timestamp();
    const int endpoint = setup_socket(session);
    const ngtcp2_tstamp endpoint_finished = timestamp();
    report_connect_phase(session, "endpoint", endpoint == 0 ? "ok" :
                         (session_active(session) ? "failed" : "cancelled"), endpoint_start, endpoint_finished);
    if (endpoint != 0) {
        if (session_active(session)) ESP_LOGW(TAG, "QUIC endpoint could not be opened");
        return false;
    }
    if (!session_active(session)) return false;

    const ngtcp2_tstamp tls_setup_start = timestamp();
    const int tls_setup = setup_tls(session);
    report_connect_phase(session, "tls_setup", tls_setup == 0 ? "ok" : "failed", tls_setup_start, timestamp());
    if (tls_setup != 0) {
        ESP_LOGW(TAG, "cannot initialize QUIC certificate verification");
        return false;
    }
    if (!session_active(session)) return false;

    const ngtcp2_tstamp connection_start = timestamp();
    const int connection = setup_quic(session);
    report_connect_phase(session, "quic_setup", connection == 0 ? "ok" : "failed", connection_start, timestamp());
    if (connection != 0) ESP_LOGW(TAG, "cannot initialize QUIC connection: %s", ngtcp2_strerror(connection));
    return connection == 0;
}

static void quic_task(void *arg)
{
#ifdef VOICE_VOICE_FRAME_PROFILE
    atomic_store(&s_profile_task, xTaskGetCurrentTaskHandle());
#endif
    session_t *session = arg;
    unsigned ordinal = 0;
    unsigned retry_ms = 1000;
    while (true) {
        const uint32_t address = atomic_load(&s_suspended) ? 0 : station_address();
        if (address == 0 || !valid_clock()) {
            retry_ms = 1000;
            vTaskDelay(pdMS_TO_TICKS(NETWORK_POLL_MS));
            continue;
        }
        memset(session, 0, sizeof(*session));
        session->fd = -1;
        session->stream_id = -1;
        session->archive.stream_id = -1;
        session->epoch = atomic_load(&s_epoch);
        session->ordinal = ++ordinal;
        session->connection_ref = (ngtcp2_crypto_conn_ref){.get_conn = get_connection, .user_data = session};
        if (open_session(session)) {
            const int result = run_session(session, address);
            if (!session->authenticated) {
                const bool handshaking = session->auth_started == 0;
                report_connect_phase(session, handshaking ? "handshake" : "auth",
                    result == 0 ? "cancelled" : "failed",
                    handshaking ? session->window_start : session->auth_started, timestamp());
            }
            if (result != 0) {
                const unsigned alert = (unsigned)ngtcp2_conn_get_tls_alert(session->connection);
                ESP_LOGW(TAG, "QUIC connection closed: %s, TLS alert %u", ngtcp2_strerror(result), alert);
            }
        }
        end_session(session);
        // A new epoch starts with its own retry budget.
        if (session->authenticated || !session_active(session)) retry_ms = 1000;
        vTaskDelay(pdMS_TO_TICKS(retry_ms));
        if (!session_active(session)) retry_ms = 1000;
        else if (retry_ms < 8000) retry_ms *= 2;
    }
}

esp_err_t voice_quic_start(void)
{
#if !VOICE_QUIC_CONFIGURED
    ESP_LOGI(TAG, "QUIC is compiled in but has no local trust configuration");
    return ESP_ERR_NOT_SUPPORTED;
#else
    _Static_assert(sizeof(VOICE_QUIC_DEVICE_KEY) - 1 == VOICE_QUIC_AUTH_KEY_BYTES, "QUIC device key must be 64 hex digits");
    if (s_queue_lock != NULL) return ESP_ERR_INVALID_STATE;
    esp_err_t mdns_error = mdns_init();
    if (mdns_error != ESP_OK) {
        ESP_LOGE(TAG, "mDNS initialization failed: %s", esp_err_to_name(mdns_error));
        return mdns_error;
    }
    static StaticSemaphore_t lock_storage;
    s_queue_lock = xSemaphoreCreateMutexStatic(&lock_storage);
    session_t *session = heap_caps_calloc(1, sizeof(*session), QUIC_CAPS);
    s_tx_control = xRingbufferCreateWithCaps(12 * VOICE_QUIC_LIVE_MAX_FRAME, RINGBUF_TYPE_NOSPLIT, QUIC_CAPS);
    s_tx_audio = xRingbufferCreateWithCaps(8 * VOICE_QUIC_LIVE_MAX_DATAGRAM, RINGBUF_TYPE_NOSPLIT, QUIC_CAPS);
    s_rx = xRingbufferCreateWithCaps(20 * VOICE_QUIC_LIVE_MAX_FRAME, RINGBUF_TYPE_NOSPLIT, QUIC_CAPS);
    esp_err_t error = ESP_ERR_NO_MEM;
    if (s_queue_lock != NULL && session != NULL && s_tx_control != NULL && s_tx_audio != NULL && s_rx != NULL) {
        if (wolfSSL_SetAllocators(voice_wolfssl_malloc, voice_wolfssl_free,
                                  voice_wolfssl_realloc) == 0 &&
            wolfSSL_Init() == WOLFSSL_SUCCESS) {
            if (xTaskCreateWithCaps(quic_task, "voice_quic", QUIC_STACK_BYTES, session,
                                    QUIC_TASK_PRIORITY, NULL, QUIC_CAPS) == pdPASS)
                return ESP_OK;
            wolfSSL_Cleanup();
        } else {
            ESP_LOGE(TAG, "Failed to initialize TLS with PSRAM allocator");
            error = ESP_FAIL;
        }
    }
    if (s_rx != NULL) vRingbufferDeleteWithCaps(s_rx);
    if (s_tx_audio != NULL) vRingbufferDeleteWithCaps(s_tx_audio);
    if (s_tx_control != NULL) vRingbufferDeleteWithCaps(s_tx_control);
    if (s_queue_lock != NULL) vSemaphoreDelete(s_queue_lock);
    s_queue_lock = NULL;
    heap_caps_free(session);
    return error;
#endif
}

#include "quic_client.h"
#include "voice_quic_wire.h"

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_wolfssl.h>

enum {
    FRAME_COUNT = 4,
    PROBE_TIMEOUT_SECONDS = 8,
};

static const char *const TAG = "quic_voice_probe";

typedef struct {
    ngtcp2_crypto_conn_ref connection_ref;
    ngtcp2_conn *connection;
    WOLFSSL_CTX *tls_context;
    WOLFSSL *tls;
    int fd;
    struct sockaddr_storage local;
    struct sockaddr_storage remote;
    ngtcp2_path path;
    int64_t stream_id;
    /* QUIC retains pointers to stream data until acknowledged. */
    uint8_t control[3 * VOICE_QUIC_HEADER_SIZE + sizeof(VOICE_QUIC_FORMAT) + 4];
    size_t control_size;
    size_t control_offset;
    uint8_t response[VOICE_QUIC_HEADER_SIZE + VOICE_QUIC_FINISH_ACK_BYTES];
    size_t response_size;
    uint64_t stream_received;
    unsigned offered;
    bool granted;
    bool finished;
    uint32_t received;
    uint32_t missing;
    ngtcp2_tstamp next_frame;
    uint8_t rx_packet[2048];
    uint8_t tx_packet[NGTCP2_MAX_UDP_PAYLOAD_SIZE];
} probe_t;

static ngtcp2_tstamp timestamp(void)
{
    return (ngtcp2_tstamp)esp_timer_get_time() * 1000;
}

static void queue_control(probe_t *probe, uint8_t kind, uint32_t capture,
                          const uint8_t *payload, uint16_t length)
{
    uint8_t *record = probe->control + probe->control_size;
    voice_quic_write_header(record, kind, length, capture, 0, 0);
    if (length != 0) {
        memcpy(record + VOICE_QUIC_HEADER_SIZE, payload, length);
    }
    probe->control_size += VOICE_QUIC_HEADER_SIZE + length;
}

static int accept_control(probe_t *probe)
{
    const uint8_t *record = probe->response;
    const uint8_t kind = probe->granted ? VOICE_QUIC_FINISH_ACK : VOICE_QUIC_GRANT;
    const uint8_t length = probe->granted ? VOICE_QUIC_FINISH_ACK_BYTES : 0;
    uint8_t expected[VOICE_QUIC_HEADER_SIZE];
    voice_quic_write_header(expected, kind, length, 1, 0, 0);
    if (memcmp(record, expected, VOICE_QUIC_HEADER_SIZE) != 0 || probe->finished) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    if (probe->granted) {
        if (probe->control_offset != sizeof(probe->control)) {
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }
        probe->received = voice_quic_get_u32(record + VOICE_QUIC_HEADER_SIZE);
        probe->missing = voice_quic_get_u32(record + VOICE_QUIC_HEADER_SIZE + 4);
        if (probe->received > FRAME_COUNT || probe->missing != FRAME_COUNT - probe->received) {
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }
        probe->finished = true;
    } else {
        probe->granted = true;
        probe->next_frame = timestamp();
    }
    return 0;
}

static int receive_stream(ngtcp2_conn *conn, uint32_t flags, int64_t stream_id,
                          uint64_t offset, const uint8_t *data, size_t length,
                          void *user_data, void *stream_user_data)
{
    (void)conn;
    (void)stream_user_data;
    probe_t *probe = user_data;
    if (stream_id != probe->stream_id || offset != probe->stream_received) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    probe->stream_received += length;
    while (length != 0) {
        const size_t expected = VOICE_QUIC_HEADER_SIZE + (probe->granted ? VOICE_QUIC_FINISH_ACK_BYTES : 0);
        size_t count = expected - probe->response_size;
        if (count > length) {
            count = length;
        }
        memcpy(probe->response + probe->response_size, data, count);
        probe->response_size += count;
        data += count;
        length -= count;
        if (probe->response_size == expected) {
            int result = accept_control(probe);
            if (result != 0) {
                return result;
            }
            probe->response_size = 0;
        }
    }
    return (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0 && !probe->finished
               ? NGTCP2_ERR_CALLBACK_FAILURE
               : 0;
}

static ngtcp2_conn *get_connection(ngtcp2_crypto_conn_ref *reference)
{
    probe_t *probe = reference->user_data;
    return probe->connection;
}

static void random_cb(uint8_t *data, size_t length, const ngtcp2_rand_ctx *context)
{
    (void)context;
    esp_fill_random(data, length);
}

static int new_connection_id(ngtcp2_conn *conn, ngtcp2_cid *cid, uint8_t *token,
                             size_t length, void *user_data)
{
    (void)conn;
    (void)user_data;
    esp_fill_random(cid->data, length);
    cid->datalen = length;
    esp_fill_random(token, NGTCP2_STATELESS_RESET_TOKENLEN);
    return 0;
}

static int setup_socket(probe_t *probe, const char *host, const char *port)
{
    const struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM,
                                  .ai_flags = AI_NUMERICHOST};
    struct addrinfo *result = NULL;
    if (getaddrinfo(host, port, &hints, &result) != 0) {
        ESP_LOGE(TAG, "invalid numeric QUIC endpoint");
        return -1;
    }
    const socklen_t remote_length = result->ai_addrlen;
    probe->fd = socket(result->ai_family, SOCK_DGRAM, IPPROTO_UDP);
    memcpy(&probe->remote, result->ai_addr, remote_length);
    freeaddrinfo(result);
    socklen_t local_length = sizeof(probe->local);
    if (probe->fd < 0 ||
        connect(probe->fd, (struct sockaddr *)&probe->remote, remote_length) != 0 ||
        getsockname(probe->fd, (struct sockaddr *)&probe->local, &local_length) != 0) {
        ESP_LOGE(TAG, "UDP socket setup failed: %s", strerror(errno));
        return -1;
    }
    probe->path.local.addr = (struct sockaddr *)&probe->local;
    probe->path.local.addrlen = local_length;
    probe->path.remote.addr = (struct sockaddr *)&probe->remote;
    probe->path.remote.addrlen = remote_length;
    return 0;
}

static int setup_tls(probe_t *probe, const char *server_name, const char *pem, long pem_length)
{
    probe->tls_context = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    if (probe->tls_context == NULL ||
        ngtcp2_crypto_wolfssl_configure_client_context(probe->tls_context) != 0 ||
        wolfSSL_CTX_load_verify_buffer(probe->tls_context, (const unsigned char *)pem,
                                       pem_length, WOLFSSL_FILETYPE_PEM) != WOLFSSL_SUCCESS) {
        return -1;
    }
    wolfSSL_CTX_set_verify(probe->tls_context, WOLFSSL_VERIFY_PEER, NULL);
    probe->tls = wolfSSL_new(probe->tls_context);
    char protocols[] = VOICE_QUIC_ALPN;
    if (probe->tls == NULL ||
        wolfSSL_set_app_data(probe->tls, &probe->connection_ref) != WOLFSSL_SUCCESS ||
        wolfSSL_UseALPN(probe->tls, protocols, sizeof(protocols) - 1,
                       WOLFSSL_ALPN_FAILED_ON_MISMATCH) != WOLFSSL_SUCCESS) {
        return -1;
    }
    wolfSSL_set_connect_state(probe->tls);

    uint8_t ip[16];
    if (inet_pton(AF_INET, server_name, ip) == 1 || inet_pton(AF_INET6, server_name, ip) == 1) {
        return wolfSSL_check_ip_address(probe->tls, server_name) == WOLFSSL_SUCCESS ? 0 : -1;
    }
    return wolfSSL_check_domain_name(probe->tls, server_name) == WOLFSSL_SUCCESS &&
                   wolfSSL_UseSNI(probe->tls, WOLFSSL_SNI_HOST_NAME, server_name,
                                  (unsigned short)strlen(server_name)) == WOLFSSL_SUCCESS
               ? 0
               : -1;
}

static int setup_quic(probe_t *probe)
{
    const ngtcp2_callbacks callbacks = {
        .client_initial = ngtcp2_crypto_client_initial_cb,
        .recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb,
        .encrypt = ngtcp2_crypto_encrypt_cb,
        .decrypt = ngtcp2_crypto_decrypt_cb,
        .hp_mask = ngtcp2_crypto_hp_mask_cb,
        .recv_retry = ngtcp2_crypto_recv_retry_cb,
        .recv_stream_data = receive_stream,
        .rand = random_cb,
        .get_new_connection_id = new_connection_id,
        .update_key = ngtcp2_crypto_update_key_cb,
        .delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb,
        .delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb,
        .get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb,
        .version_negotiation = ngtcp2_crypto_version_negotiation_cb,
    };
    ngtcp2_settings settings;
    ngtcp2_settings_default(&settings);
    settings.initial_ts = timestamp();
    settings.max_tx_udp_payload_size = sizeof(probe->tx_packet);
    settings.no_pmtud = 1;
    ngtcp2_transport_params params;
    ngtcp2_transport_params_default(&params);
    params.initial_max_stream_data_bidi_local = 512;
    params.initial_max_data = 512;
    params.max_udp_payload_size = sizeof(probe->rx_packet);
    params.max_idle_timeout = PROBE_TIMEOUT_SECONDS * NGTCP2_SECONDS;
    ngtcp2_cid destination = {.datalen = NGTCP2_MIN_INITIAL_DCIDLEN};
    ngtcp2_cid source = {.datalen = 8};
    esp_fill_random(destination.data, destination.datalen);
    esp_fill_random(source.data, source.datalen);
    int result = ngtcp2_conn_client_new(&probe->connection, &destination, &source, &probe->path,
                                        NGTCP2_PROTO_VER_V1, &callbacks, &settings, &params,
                                        NULL, probe);
    if (result != 0) {
        ESP_LOGE(TAG, "QUIC setup: %s", ngtcp2_strerror(result));
        return -1;
    }
    ngtcp2_conn_set_tls_native_handle(probe->connection, probe->tls);
    return 0;
}

static int try_start(probe_t *probe)
{
    if (probe->stream_id != -1 || !ngtcp2_conn_get_handshake_completed(probe->connection)) {
        return 0;
    }
    char *selected = NULL;
    unsigned short selected_length = 0;
    if (wolfSSL_ALPN_GetProtocol(probe->tls, &selected, &selected_length) != WOLFSSL_SUCCESS ||
        selected_length != sizeof(VOICE_QUIC_ALPN) - 1 || memcmp(selected, VOICE_QUIC_ALPN, selected_length) != 0) {
        ESP_LOGE(TAG, "QUIC voice ALPN was not negotiated");
        return -1;
    }
    int result = ngtcp2_conn_open_bidi_stream(probe->connection, &probe->stream_id, NULL);
    if (result == NGTCP2_ERR_STREAM_ID_BLOCKED) {
        return 0;
    }
    if (result != 0) {
        ESP_LOGE(TAG, "opening control stream: %s", ngtcp2_strerror(result));
        return -1;
    }
    queue_control(probe, VOICE_QUIC_HELLO, 0, VOICE_QUIC_FORMAT, sizeof(VOICE_QUIC_FORMAT));
    queue_control(probe, VOICE_QUIC_START, 1, NULL, 0);
    ESP_LOGI(TAG, "TLS verified, control stream opened");
    return 0;
}

static ngtcp2_ssize write_datagram(probe_t *probe, ngtcp2_tstamp now)
{
    uint8_t frame[VOICE_QUIC_HEADER_SIZE + sizeof(VOICE_QUIC_OPUS_SILENCE)];
    voice_quic_write_header(frame, VOICE_QUIC_AUDIO, sizeof(VOICE_QUIC_OPUS_SILENCE), 1, probe->offered, probe->offered * VOICE_QUIC_FRAME_MS);
    memcpy(frame + VOICE_QUIC_HEADER_SIZE, VOICE_QUIC_OPUS_SILENCE, sizeof(VOICE_QUIC_OPUS_SILENCE));
    int accepted = 0;
    ngtcp2_ssize result = ngtcp2_conn_write_datagram(probe->connection, NULL, NULL,
                                                    probe->tx_packet, sizeof(probe->tx_packet),
                                                    &accepted, NGTCP2_WRITE_DATAGRAM_FLAG_NONE,
                                                    probe->offered, frame, sizeof(frame), now);
    if (result > 0 && accepted != 0) {
        ++probe->offered;
        probe->next_frame = now + VOICE_QUIC_FRAME_MS * NGTCP2_MILLISECONDS;
        if (probe->offered == FRAME_COUNT) {
            uint8_t count[4];
            voice_quic_put_u32(count, probe->offered);
            queue_control(probe, VOICE_QUIC_FINISH, 1, count, sizeof(count));
        }
    }
    return result;
}

static int write_packet(probe_t *probe, ngtcp2_tstamp now)
{
    ngtcp2_ssize length;
    if (probe->control_offset < probe->control_size) {
        ngtcp2_ssize consumed = 0;
        length = ngtcp2_conn_write_stream(probe->connection, NULL, NULL,
                                          probe->tx_packet, sizeof(probe->tx_packet), &consumed,
                                          NGTCP2_WRITE_STREAM_FLAG_NONE, probe->stream_id,
                                          probe->control + probe->control_offset,
                                          probe->control_size - probe->control_offset, now);
        if (consumed > 0) {
            probe->control_offset += (size_t)consumed;
        }
    } else if (probe->granted && probe->offered < FRAME_COUNT && now >= probe->next_frame) {
        length = write_datagram(probe, now);
    } else {
        length = ngtcp2_conn_write_pkt(probe->connection, NULL, NULL,
                                       probe->tx_packet, sizeof(probe->tx_packet), now);
    }
    if (length < 0) {
        ESP_LOGE(TAG, "writing QUIC packet: %s", ngtcp2_strerror((int)length));
        return -1;
    }
    if (length > 0 && send(probe->fd, probe->tx_packet, (size_t)length, 0) != length) {
        ESP_LOGE(TAG, "UDP send failed: %s", strerror(errno));
        return -1;
    }
    if (length > 0) {
        ngtcp2_conn_update_pkt_tx_time(probe->connection, now);
    }
    return 0;
}

static int read_packet(probe_t *probe, uint64_t wait_us)
{
    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(probe->fd, &read_fds);
    struct timeval wait = {.tv_sec = wait_us / 1000000, .tv_usec = wait_us % 1000000};
    int ready = select(probe->fd + 1, &read_fds, NULL, NULL, &wait);
    if (ready == 0 || (ready < 0 && errno == EINTR)) {
        return 0;
    }
    if (ready < 0) {
        ESP_LOGE(TAG, "UDP select failed: %s", strerror(errno));
        return -1;
    }
    const ssize_t received = recv(probe->fd, probe->rx_packet, sizeof(probe->rx_packet), MSG_DONTWAIT);
    if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return 0;
    }
    if (received < 0) {
        ESP_LOGE(TAG, "UDP receive failed: %s", strerror(errno));
        return -1;
    }
    if (received == 0) {
        return 0;
    }
    ngtcp2_pkt_info info = {0};
    int result = ngtcp2_conn_read_pkt(probe->connection, &probe->path, &info,
                                      probe->rx_packet, (size_t)received, timestamp());
    if (result != 0) {
        ESP_LOGE(TAG, "reading QUIC packet: %s (TLS alert %u)", ngtcp2_strerror(result),
                 (unsigned)ngtcp2_conn_get_tls_alert(probe->connection));
        return -1;
    }
    return 0;
}

static int run_probe(probe_t *probe)
{
    const ngtcp2_tstamp deadline = timestamp() + PROBE_TIMEOUT_SECONDS * NGTCP2_SECONDS;
    while (!probe->finished) {
        const ngtcp2_tstamp now = timestamp();
        if (now >= deadline) {
            ESP_LOGE(TAG, "timed out waiting for QUIC probe completion");
            return -1;
        }
        if (ngtcp2_conn_get_expiry(probe->connection) <= now) {
            int result = ngtcp2_conn_handle_expiry(probe->connection, now);
            if (result != 0) {
                ESP_LOGE(TAG, "QUIC timer: %s", ngtcp2_strerror(result));
                return -1;
            }
        }
        if (try_start(probe) != 0 || write_packet(probe, now) != 0) {
            return -1;
        }
        ngtcp2_tstamp wake = ngtcp2_conn_get_expiry(probe->connection);
        if (wake > now + VOICE_QUIC_FRAME_MS * NGTCP2_MILLISECONDS) {
            wake = now + VOICE_QUIC_FRAME_MS * NGTCP2_MILLISECONDS;
        }
        if (probe->granted && probe->offered < FRAME_COUNT && probe->next_frame > now &&
            probe->next_frame < wake) {
            wake = probe->next_frame;
        }
        if (wake > deadline) {
            wake = deadline;
        }
        const ngtcp2_tstamp after_write = timestamp();
        if (read_packet(probe, wake > after_write ? (wake - after_write + 999) / 1000 : 0) != 0) {
            return -1;
        }
    }
    ESP_LOGI(TAG, "capture 1: received %lu of %d, missing %lu",
             (unsigned long)probe->received, FRAME_COUNT, (unsigned long)probe->missing);
    return probe->missing == 0 ? 0 : -1;
}

int quic_probe_exchange(const char *host, const char *port, const char *server_name,
                        const char *root_pem, size_t root_pem_len)
{
    if (host == NULL || port == NULL || server_name == NULL || strlen(server_name) > 253 ||
        root_pem == NULL || root_pem_len == 0 || root_pem_len > LONG_MAX) {
        return -1;
    }
    probe_t *probe = calloc(1, sizeof(*probe));
    if (probe == NULL) {
        return -1;
    }
    probe->fd = -1;
    probe->stream_id = -1;
    probe->connection_ref.get_conn = get_connection;
    probe->connection_ref.user_data = probe;
    int result = -1;
    if (wolfSSL_Init() != WOLFSSL_SUCCESS) {
        ESP_LOGE(TAG, "wolfSSL initialization failed");
    } else {
        if (setup_socket(probe, host, port) == 0) {
            if (setup_tls(probe, server_name, root_pem, (long)root_pem_len) != 0) {
                ESP_LOGE(TAG, "TLS trust or ALPN setup failed");
            } else if (setup_quic(probe) == 0) {
                result = run_probe(probe);
            }
        }
        if (probe->connection != NULL) {
            ngtcp2_conn_del(probe->connection);
        }
        if (probe->tls != NULL) {
            wolfSSL_free(probe->tls);
        }
        if (probe->tls_context != NULL) {
            wolfSSL_CTX_free(probe->tls_context);
        }
        wolfSSL_Cleanup();
    }
    if (probe->fd >= 0) {
        close(probe->fd);
    }
    free(probe);
    return result;
}

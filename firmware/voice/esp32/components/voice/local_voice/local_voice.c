/* Local Windows Voice transport for Waveshare ESP32-S3-Touch-AMOLED-1.75C.
 * This module owns I2S/Opus and the S3-Voice NimBLE service. The host
 * application owns NVS, Wi-Fi station settings, display, and buttons.
 *
 * BLE and Wi-Fi QUIC share a 12-byte little-endian header: A5 C3 magic,
 * packet type, flags, 16-bit sequence, 16-bit payload size, and board time.
 * Audio packets carry indexed stereo uplink or mono Opus readback. QUIC peers
 * can use 48 kHz readback or PCM16 uplink. Reports include offered frames and DMA
 * overflows; the first indexed frame can also carry the grant age.
 */
#include "local_voice.h"
#include "voice_history.h"
#include "voice_owner.h"

#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/ringbuf.h"
#ifdef VOICE_VOICE_FRAME_PROFILE
#include "freertos/queue.h"
#include "esp_app_desc.h"
#endif
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "esp_private/esp_clk.h"
#include "esp_vad.h"
#include <time.h>
#include "esp_heap_caps.h"
#include "esp_pthread.h"
#include <pthread.h>
#include <errno.h>
#include "esp_wifi.h"
#include "esp_codec_dev.h"
#include "sdkconfig.h"
#include "opus.h"
#include "ble_voice.h"
#include "board_audio.h"
#include "board_audio_rate.h"
#include "stereo_wiener_48k.h"
#include "voice_frame_wire.h"
#include "voice_quic.h"
#include "voice_quic_live.h"
#include "voice_settings.h"
#include "voice_settings_ui.h"
#include "voice_state.h"
#include "voice_wakeword_glue.h"
#ifdef VOICE_AUDIO_SWITCH_PROFILE
#include "voice_switch_profile.h"
#endif
#if CONFIG_VOICE_LOCAL_VOICE_BARGE_IN
#include "voice_barge.h"
#endif

static const char *TAG = "bridge";

/* Confirmation tones are read by the mixer, never passed to DMA. */
enum {
    BEEP_START_SAMPLES = BOARD_AUDIO_CAPTURE_RATE * 70 / 1000,
    BEEP_END_SAMPLES = BOARD_AUDIO_CAPTURE_RATE * 90 / 1000,
};
static EXT_RAM_BSS_ATTR int16_t s_beep_up[BEEP_START_SAMPLES];
static EXT_RAM_BSS_ATTR int16_t s_beep_down[BEEP_END_SAMPLES];
enum speaker_beep { SPEAKER_BEEP_NONE, SPEAKER_BEEP_START, SPEAKER_BEEP_END };
static atomic_int s_pending_beep;

/* Telemetry samples these counters across tasks and CPU cores. */
static atomic_uint s_up_frames;
static atomic_uint s_up_bytes;
static atomic_uint s_up_swb_fb_frames;
static atomic_uint s_wifi_catchup_frames;
static atomic_uint s_down_frames;
static atomic_uint s_down_received;
static atomic_uint s_down_rejected_not_ready;
static atomic_uint s_down_rejected_tts_disabled;
static atomic_uint s_down_rejected_capture;
static atomic_uint s_down_invalid;
static atomic_uint s_down_idle;
static atomic_uint s_down_dropped;
static atomic_uint s_speaker_errors;
static atomic_uint s_mic_frames;
static atomic_uint s_mic_errors;
static atomic_uint s_mic_dropped;
static atomic_int s_mic_last_error;
static atomic_uint s_mic_gap_ms;
static atomic_uint s_up_packet_peak;
static atomic_uint s_encode_us;
static atomic_uint s_encode_peak_us;
static atomic_uint s_encode_late;
static atomic_uint s_uplink_work_peak_us;
static atomic_uint s_uplink_work_late;
static atomic_uint s_uplink_send_us;
static atomic_bool s_uplink_in_flight;
static atomic_uint s_wifi_audio_pressure_ms;
static atomic_uint s_opus_lock_peak_us;
static atomic_uint s_up_queue_peak_us;
static atomic_uint s_encode_errors;
static atomic_uint s_send_errors;
static atomic_uint s_decode_errors;
static atomic_uint s_decode_lock_contentions;
static atomic_uint s_decode_lock_waits;
static portMUX_TYPE s_tts_telemetry_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_tts_rebuffers;
static uint32_t s_tts_rebuffer_peak_us;
static uint64_t s_tts_pcm_sum_squares;
static uint64_t s_tts_pcm_samples;
static uint32_t s_tts_pcm_frames;
static uint32_t s_tts_pcm_48k_frames;
static uint32_t s_tts_pcm_peak;
static uint32_t s_tts_pcm_near_clip;

#define VOICE_RATE      BOARD_AUDIO_VOICE_RATE
#define UPLINK_RATE     BOARD_AUDIO_CAPTURE_RATE
#define CHANNELS        BOARD_AUDIO_CAPTURE_CHANNELS
#define FRAME_SAMPLES   BOARD_AUDIO_FRAME_SAMPLES
#define UPLINK_SAMPLES  BOARD_AUDIO_CAPTURE_SAMPLES


#define FRAME_MS        BOARD_AUDIO_FRAME_MS
#define OPUS_MAX_PACKET 512
#define UPLINK_PACKET_BYTES (VOICE_FRAME_HEADER_BYTES + VOICE_CAPTURE_ID_BYTES + OPUS_MAX_PACKET)
#define PCM16_UP_PACKET_BYTES (VOICE_FRAME_HEADER_BYTES + VOICE_CAPTURE_ID_BYTES + \
                               VOICE_PCM16_UP_PART_INDEX_BYTES + VOICE_PCM16_UP_PART_BYTES)
#define OPUS_UP_BITRATE 48000
#define OPUS_UP_WEAK_LINK_BITRATE 40000
#define OPUS_UP_LOSS_PERCENT 5
#define OPUS_UP_WEAK_LINK_LOSS_PERCENT 10
#define OPUS_UP_COMPLEXITY 1
#define OPUS_UP_RATE    VOICE_RATE
#define OPUS_UP_SAMPLES FRAME_SAMPLES
#define AUDIO_CORE      (CONFIG_FREERTOS_NUMBER_OF_CORES - 1)
#define AUDIO_STARTUP_DONE BIT0
#define PSRAM_STACK_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#ifdef VOICE_VOICE_FRAME_PROFILE
#define MIC_STORAGE_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_CACHE_ALIGNED)
#else
#define MIC_STORAGE_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#endif
#define PLAYBACK_PREFILL_FRAMES 5
#define PLAYBACK_PREFILL_US     (PLAYBACK_PREFILL_FRAMES * FRAME_MS * 1000)
#define PLAYBACK_RESUME_US      200000
#define PLAYBACK_DECODE_WAIT_MS 2
#define BLE_PLAYBACK_TRACE_FLAG 0x80
#define BLE_PLAYBACK_TRACE_IDLE_MS 2000
#define BLE_PLAYBACK_TRACE_TIMEOUT_MS 4000
#define BLE_PLAYBACK_TRACE_RECORDS 8

#define VAD_PREROLL_FRAMES     (240 / FRAME_MS)
#define VAD_ONSET_FRAMES       (100 / FRAME_MS)
#define VAD_FAST_SILENCE_FRAMES (760 / FRAME_MS)
#define VAD_FAST_SPEECH_FRAMES  (120 / FRAME_MS)
#define VAD_FAST_CAPTURE_FRAMES (3500 / FRAME_MS)
#define VAD_FAST_LEVEL_CENTIDB  (-4000)
#define VAD_SILENCE_FRAMES     (900 / FRAME_MS)
#define VAD_HOLD_SPEECH_FRAMES (200 / FRAME_MS)
#define VAD_HOLD_SILENCE_FRAMES (1500 / FRAME_MS)
#define VAD_SILENCE_KEEP_FRAMES (200 / FRAME_MS)
#define VAD_ONSET_HOLD_MS      600
#define VAD_START_QUEUE_MS     300
#define VAD_BLE_GRANT_MS       750
#define VAD_WIFI_GRANT_MS      2200
#define VAD_BLE_START_RETRY_MS 180
#define VAD_WIFI_START_RETRY_MS 140
/* Preserve the pre-roll and detected onset until the Wi-Fi grant deadline. */
#define VAD_BUFFER_FRAMES      (3200 / FRAME_MS)
#define VAD_SPEAKER_GUARD_MS   300
#define WIENER_QUIET_LEARN_FRAMES 3
#define WIENER_ONSET_GUARD_FRAMES 2
#define WIENER_REUSE_MAX_MS    3000
#define VAD_BARGE_TAIL_MS      60
#define VAD_STATUS_POLL_MS     250
#define VAD_BLE_STATUS_LEASE_MS 850
#define VAD_WIFI_STATUS_LEASE_MS 1800
#define VAD_RX_WARMUP_FRAMES   (100 / FRAME_MS)
#define VAD_END_DRAIN_MS       1000
#define VAD_LIVE_FRAME_AGE_MS  (3 * FRAME_MS)
/* Require headroom on the last successful send before increasing the Wi-Fi rate. */
#define WIFI_CATCHUP_GUARD_US  1000
#define WIFI_CATCHUP_COOLDOWN_MS 250
#define MIC_READ_FAILURE_LIMIT 3
#define VOICE_EMOTION_HOLD_MS   4000
#define VOICE_EMOTION_RESULT_MS 8000
#define VOICE_ASR_LEASE_MS      30000
/* Voice allows 90 s to load the local model and 120 s to generate a reply. */
#define VOICE_ASSISTANT_WAIT_MS 225000
#define VOICE_READBACK_LEASE_MS 6000
#define VOICE_READBACK_TAIL_MS  1500

static const vad_mode_t s_capture_vad_mode = VAD_MODE_1;

_Static_assert(VAD_BUFFER_FRAMES * FRAME_MS >= VAD_WIFI_GRANT_MS + VAD_ONSET_HOLD_MS + VAD_PREROLL_FRAMES * FRAME_MS,
               "VAD buffering must cover the pre-roll and grant deadline");

enum { CAPTURE_DELIVERY_FLAG = 0x02, VAD_GRANT_AGE_FLAG = 0x04,
       CAPTURE_REPORT_FLAG = 0x10, AUDIO_REPLAY_FLAG = 0x80 };
enum { TRANSCRIPT_RESULT_FLAG = 0x20, ASSISTANT_CONTROL_FLAG = 0x40, ONLINE_ASSISTANT_FLAG = 0x80,
       TRANSCRIPT_CHUNK_BYTES = 768 };
enum { CAPTURE_REPORT_TAIL_MS = 60, CAPTURE_REPORT_RETRY_MS = 180, CAPTURE_REPORT_DEADLINE_MS = 1800 };
enum { BLE_ACTIVE_RX_WAIT_MS = 5 };
enum { NET_IDLE_POLL_MS = 30, QUIC_ACTIVE_POLL_MS = 10 };
enum { WIFI_IP_READY = 1u, WIFI_NETWORK_GENERATION_STEP = 2u };
enum { WIFI_REPAIR_CACHE_FRAMES = 32, WIFI_REPAIR_REQUEST_FRAMES = 24,
       WIFI_REPAIR_BATCH_FRAMES = 4, WIFI_REPAIR_BATCH_US = 2000, WIFI_REPAIR_REQUEST_MS = 90,
       WIFI_REPAIR_SPACING_MS = 10, WIFI_REPAIR_MAX_REPLAYS = 2 };
enum { WIFI_ARCHIVE_HEADER_BYTES = VOICE_FRAME_HEADER_BYTES + sizeof(VOICE_QUIC_ARCHIVE_BEGIN "0000000000:0000") - 1,
       WIFI_ARCHIVE_TAIL_BYTES = VOICE_FRAME_HEADER_BYTES + sizeof(VOICE_QUIC_ARCHIVE_END "0000000000") - 1,
       WIFI_ARCHIVE_RETAIN_MS = 10000 };
enum mic_item_type { MIC_AUDIO, MIC_AUTO_START, MIC_CAPTURE_END };
enum capture_mode { CAPTURE_MANUAL, CAPTURE_AUTO_WAITING, CAPTURE_AUTO };
enum capture_transport { CAPTURE_TRANSPORT_NONE, CAPTURE_TRANSPORT_BLE, CAPTURE_TRANSPORT_QUIC };
enum auto_capture_stop { AUTO_STOP_CHECK_STATE, AUTO_STOP_SILENCE, AUTO_STOP_AUDIO_ERROR };
enum capture_end_reason { CAPTURE_RELEASED, CAPTURE_SILENCE,
                          CAPTURE_GRANT_TIMEOUT, CAPTURE_AUDIO_ERROR, CAPTURE_HOST_FINISH };

typedef struct {
    uint16_t offered_frames;
    uint16_t dma_overflows;
} capture_delivery_t;

#ifdef VOICE_VOICE_FRAME_PROFILE
/* Sample all phases of the four-frame Wiener estimate cycle. */
enum { FRAME_PROFILE_STRIDE = 9, FRAME_PROFILE_QUEUE_SIZE = 48 };
enum {
    VAD_PROFILE_WINDOW_MS = 5000,
    VAD_PROFILE_WINDOW_FRAMES = VAD_PROFILE_WINDOW_MS / FRAME_MS,
    VAD_PROFILE_QUEUE_SIZE = 8,
};
enum vad_profile_phase { VAD_PROFILE_IDLE, VAD_PROFILE_AUTO, VAD_PROFILE_MANUAL };
enum vad_profile_decision { VAD_PROFILE_SKIPPED, VAD_PROFILE_QUIET, VAD_PROFILE_SPEECH, VAD_PROFILE_DECISIONS };

typedef struct {
    board_audio_input_levels_t stereo;
    uint64_t mono_energy[VAD_PROFILE_DECISIONS];
    unsigned mono_level_frames[VAD_PROFILE_DECISIONS];
    uint32_t start_ms;
    uint32_t last_ms;
    unsigned capture_id;
    enum capture_transport transport;
    enum vad_profile_phase phase;
    int gain_db;
    unsigned frames;
    unsigned classified;
    unsigned speech;
    unsigned onsets;
    unsigned max_run;
    unsigned host_wait;
    unsigned speaker_guard;
    unsigned level_frames;
    unsigned vad_samples;
    unsigned vad_total_us;
    unsigned vad_max_us;
} vad_profile_window_t;

static _Atomic(QueueHandle_t) s_vad_profile_queue;
static atomic_uint s_vad_profile_drops;

enum frame_pcm_path { FRAME_PCM_MANUAL, FRAME_PCM_DIRECT, FRAME_PCM_BUFFERED };

typedef struct {
    board_audio_read_timing_t input;
    uint32_t sample;
    int32_t vad_us;
    uint32_t pcm_vad_copy_us;
    uint32_t pcm_ring_copy_us;
    enum capture_transport transport;
    enum frame_pcm_path pcm_path;
    bool periodic;
} frame_capture_profile_t;

typedef struct {
    frame_capture_profile_t capture;
    unsigned capture_id;
    unsigned sequence;
    int32_t queue_us;
    int32_t wiener_us;
    int32_t unpack_us;
    int32_t opus_resample_us;
    int32_t lock_us;
    int32_t encode_us;
    int32_t send_us;
    int32_t work_us;
    uint32_t prequeue_us;
    stereo_wiener_estimate_t wiener_estimate;
    stereo_wiener_guard_t wiener_guard;
    bool wiener_applied;
    bool late;
    const char *result;
#ifdef VOICE_AUDIO_SWITCH_PROFILE
    voice_switch_profile_sample_t wiener_trace;
    voice_switch_profile_sample_t fir_trace;
    voice_switch_profile_sample_t encode_trace;
#endif
} frame_profile_record_t;

static _Atomic(QueueHandle_t) s_frame_profile_queue;
static atomic_uint s_frame_profile_drops;
#endif

#if defined(VOICE_VOICE_FRAME_PROFILE) && CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && \
    CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER
#define VOICE_VOICE_TASK_PROFILE 1
enum profile_task { PROFILE_MIC, PROFILE_OPUS_TX, PROFILE_OPUS_SPK, PROFILE_NET, PROFILE_TASKS };
static _Atomic(TaskHandle_t) s_profile_tasks[PROFILE_TASKS];

enum { HOTSPOT_PROFILE_QUEUE_SIZE = 40 };
typedef struct {
    int64_t uptime_us;
    int32_t decode_us;
    int32_t write_us;
    bool full_rate;
} hotspot_profile_sample_t;

static _Atomic(QueueHandle_t) s_hotspot_profile_queue;
static atomic_uint s_hotspot_profile_drops;
#endif

typedef struct {
    uint32_t gain_epoch;
    uint32_t speaker_active_ms;
    bool context_valid;
    bool learn_noise;
} mic_wiener_frame_t;

typedef struct {
    unsigned epoch;
    unsigned capture_id;
    uint32_t queued_us;
    uint32_t sample_started_ms;
    uint32_t pcm_epoch;
    unsigned listening_epoch;
    mic_wiener_frame_t wiener;
    enum mic_item_type type;
    union {
        struct {
            uint16_t audio_sequence;
            uint16_t grant_age_ms;
        };
        capture_delivery_t delivery;
        struct {
            uint32_t queued_ms;
            uint16_t buffered_frames;
            uint16_t held_ms;
            uint16_t voiced_to_onset_ms;
            uint16_t queue_full;
            bool barge_in;
        } onset;
    };
#ifdef VOICE_VOICE_FRAME_PROFILE
    frame_capture_profile_t profile;
#endif
    uint8_t pcm24[BOARD_AUDIO_CAPTURE_BYTES];
} mic_frame_t;

#define MIC_CONTROL_SIZE offsetof(mic_frame_t, pcm24)
#ifdef VOICE_VOICE_FRAME_PROFILE
/* NoSplit ring items have 8-byte headers. Both item sizes must keep the
 * next item aligned for the diagnostic frame's 64-bit timestamp. */
_Static_assert(_Alignof(mic_frame_t) <= 8 && MIC_CONTROL_SIZE % 8 == 0 && sizeof(mic_frame_t) % 8 == 0,
               "microphone ring item sizes must preserve profile alignment");
#endif

typedef struct {
    unsigned capture_id;
    unsigned epoch;
    uint16_t sequence;
    uint16_t size;
    uint8_t attempts;
    uint8_t packet[UPLINK_PACKET_BYTES];
} wifi_repair_frame_t;

typedef struct {
    enum capture_transport transport;
    unsigned capture_id;
    unsigned epoch;
    uint16_t first_seq;
    unsigned count;
    unsigned processed;
    unsigned sent;
    unsigned unavailable;
    unsigned send_errors;
    uint32_t started_ms;
} wifi_repair_request_t;

static SemaphoreHandle_t s_tx_lock;
static SemaphoreHandle_t s_capture_lock;
static SemaphoreHandle_t s_archive_lock;
static uint8_t *s_archive_buffer;
static uint16_t *s_archive_frame_sizes;
static atomic_bool s_peer_archive;
/* The archive mutex serializes the Opus producer with requests from the
 * network worker. The QUIC task owns a separate copy of the requested packets. */
static struct {
    uint32_t id;
    unsigned epoch;
    unsigned frames;
    size_t bytes;
    uint32_t sealed_ms;
} s_archive;
static SemaphoreHandle_t s_wifi_repair_lock;
static wifi_repair_frame_t *s_wifi_repair_cache;
static wifi_repair_request_t s_wifi_repair_request;  /* Network worker only. */
static atomic_uint s_wifi_repair_until_ms;
static SemaphoreHandle_t s_volume_lock;
static RingbufHandle_t s_up_ring;    /* microphone PCM -> audio sender */
static RingbufHandle_t s_down_ring;  /* incoming Opus -> speaker */
static SemaphoreHandle_t s_down_lock;   /* Serializes the playback queue with its epoch. */
typedef struct {
    bool full_rate;
    uint8_t opus[];
} playback_packet_t;
static mic_frame_t *s_mic_frame;     /* capture scratch in PSRAM */
static int16_t *s_opus_pcm;
static stereo_wiener_48k_t *s_uplink_wiener;
static board_audio_stereo_decimator_t s_opus_decimator;
_Static_assert((int)STEREO_WIENER_48K_RATE == UPLINK_RATE &&
               (int)STEREO_WIENER_48K_FRAME_SAMPLES == UPLINK_SAMPLES && CHANNELS == 2,
               "Wiener must process the native dual-mic input frame");
_Static_assert(UPLINK_RATE == 3 * OPUS_UP_RATE && UPLINK_SAMPLES == 3 * OPUS_UP_SAMPLES,
               "Opus uplink resampling must preserve frame duration");
_Static_assert(VOICE_PCM16_UP_FRAME_BYTES == UPLINK_SAMPLES * CHANNELS * sizeof(int16_t),
               "PCM16 fragments must cover one 48 kHz stereo frame");
_Static_assert(PCM16_UP_PACKET_BYTES <= VOICE_QUIC_LIVE_MAX_DATAGRAM &&
               PCM16_UP_PACKET_BYTES >= UPLINK_PACKET_BYTES,
               "Shared uplink scratch must fit both formats and the QUIC datagram limit");
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "PCM16 wire samples are little-endian");
static esp_codec_dev_handle_t s_spk, s_mic;
static OpusEncoder *s_enc;   /* 16 kHz, 2 ch: both microphones */
static OpusDecoder *s_dec;   /* 16 kHz, 1 ch: TTS downlink */
static OpusDecoder *s_dec_48k;
static int16_t *s_playback_48k_pcm;
static atomic_int s_volume;
static atomic_int s_mic_gain_db;
static atomic_uint s_wiener_gain_epoch;
static atomic_bool s_monitor_enabled;
static atomic_int s_mic_level_centidb = -10000;
static atomic_uint s_mic_mouth_frame;
static SemaphoreHandle_t s_opus_lock;   /* micro-opus runs a single pseudostack */
static atomic_bool s_audio_ready;
static atomic_bool s_ota_suspended;
static atomic_bool s_capture_stopping;
static atomic_bool s_talking;
static atomic_int s_capture_mode;
static atomic_int s_capture_transport;
static atomic_int s_voice_listening_mode;
static atomic_int s_assistant_provider, s_assistant_selected;
static atomic_uint s_assistant_context;
/* High bits identify the UI request; two low bits store its acknowledgment. */
static atomic_uint s_assistant_control;
static atomic_uint s_assistant_wait_started_ms;
static unsigned s_assistant_choice_ticket;  /* Protected by s_capture_lock. */
static atomic_bool s_barge_capture;
static local_voice_assistant_provider_t s_capture_assistant;  /* Protected by s_capture_lock. */
static atomic_uint s_voice_listening_epoch;
static atomic_bool s_vad_available;
static atomic_bool s_vad_listening;
static atomic_bool s_vad_result_pending;
static atomic_uint s_vad_ready_until_ms;
static atomic_uint s_vad_started_ms;
static uint32_t s_vad_start_retry_ms;   /* Protected by s_capture_lock. */
static unsigned s_vad_start_attempts;
static atomic_uint s_vad_grant_ms;
static uint32_t s_vad_first_audio_ack_ms;  /* Protected by s_capture_lock. */
static atomic_uint s_vad_capture_listening_epoch;
static atomic_uint s_vad_ended_ms;
static atomic_uint s_voice_emotion_ms;
static atomic_int s_voice_emotion;
static bool s_voice_emotion_capture;  /* Protected by s_capture_lock. */
static SemaphoreHandle_t s_result_lock;
static local_voice_result_t *s_result_storage;
static local_voice_result_t *s_latest_result, *s_staged_result;
static atomic_uint s_result_revision;
/* Only the link task reads or updates the transfer in progress. */
static struct {
    uint64_t id;
    uint16_t length;
    uint16_t received;
} s_result_transfer;
static atomic_uint s_asr_started_ms;
static atomic_uint s_speaker_active_ms;
static atomic_uint s_readback_queued_ms;
static atomic_uint s_readback_active_ms;
static atomic_uint s_readback_pcm_power;
static atomic_uint s_readback_pcm_epoch;
static atomic_uint s_readback_mouth_frame;
static atomic_uint s_readback_pending_ms;
static atomic_bool s_tts_enabled;
static atomic_uint s_capture_epoch;
static atomic_uint s_capture_id;
static atomic_bool s_peer_capture_ids;
static atomic_bool s_peer_pcm16_requested;
static atomic_bool s_capture_pcm16;
static atomic_bool s_capture_tagged;
static atomic_uint s_capture_dma_start;
static atomic_uint s_down_epoch;
/* The low bit is IP readiness. An IP transition advances the generation. */
static atomic_uint s_wifi_network_state;
static atomic_uint s_wifi_applied_state;
static atomic_bool s_ble_link_up;
static atomic_bool s_quic_link_up;
static atomic_bool s_release_pending;
static bool s_release_ready;           /* Protected by s_capture_lock. */
static bool s_release_delivery_sent;
static capture_delivery_t s_release_delivery;
static enum capture_end_reason s_capture_end_reason;  /* Protected by s_capture_lock. */
static int64_t s_release_retry_ms;
static atomic_bool s_capture_report;  /* Started under s_capture_lock; read by the Opus sender. */
static struct {
    unsigned id;
    capture_delivery_t delivery;
    int64_t retry_ms;
    int64_t deadline_ms;
    unsigned attempts;
    unsigned queued;
} s_wifi_report;                      /* Last capture report, independent of the microphone. */
static uint16_t s_seq = 0;

static void clear_audio_ring(RingbufHandle_t ring);
static void reset_voice_audio(void);
static void cancel_capture_locked(void);

enum ble_playback_trace_end {
    BLE_PLAYBACK_DRAINED,
    BLE_PLAYBACK_INCOMPLETE,
    BLE_PLAYBACK_OVERLAP,
    BLE_PLAYBACK_RESET,
};

typedef struct {
    uint32_t id, epoch;
    uint32_t received, admitted, i2s_submitted;
    uint32_t first_rx_ms, last_rx_ms, first_i2s_ms;
    uint64_t first_rx_unix_ms, first_i2s_unix_ms;
    enum ble_playback_trace_end end;
} ble_playback_trace_t;

/* Keep tracing off the playback ring. Only attribute a frame when the BLE
 * trace started on an empty queue and belongs to the same playback epoch. */
static portMUX_TYPE s_ble_playback_trace_mux = portMUX_INITIALIZER_UNLOCKED;
static atomic_bool s_ble_playback_in_flight;
static ble_playback_trace_t s_ble_playback_trace;
static ble_playback_trace_t s_ble_playback_records[BLE_PLAYBACK_TRACE_RECORDS];
static unsigned s_ble_playback_record_count;
static unsigned s_ble_playback_record_drops;

static uint64_t ble_playback_unix_ms(void)
{
    struct timeval tv;
    if (gettimeofday(&tv, NULL) != 0 || tv.tv_sec < 1700000000) return 0;
    return (uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

/* Caller holds s_ble_playback_trace_mux. */
static void finish_ble_playback_trace(enum ble_playback_trace_end end)
{
    if (s_ble_playback_trace.id == 0) return;
    if (s_ble_playback_trace.end == BLE_PLAYBACK_OVERLAP) end = BLE_PLAYBACK_OVERLAP;
    if (s_ble_playback_record_count < BLE_PLAYBACK_TRACE_RECORDS) {
        s_ble_playback_trace.end = end;
        s_ble_playback_records[s_ble_playback_record_count++] = s_ble_playback_trace;
    } else {
        ++s_ble_playback_record_drops;
    }
    s_ble_playback_trace.id = 0;
}

/* Caller holds s_down_lock. The ring already includes this frame if admitted. */
static void note_ble_playback_rx(uint32_t id, unsigned epoch, uint32_t now_ms, bool admitted)
{
    portENTER_CRITICAL(&s_ble_playback_trace_mux);
    const bool starts = id != 0 && id != s_ble_playback_trace.id;
    if (id != s_ble_playback_trace.id && (id != 0 || admitted)) {
        const bool drained = s_ble_playback_trace.admitted == s_ble_playback_trace.i2s_submitted;
        const bool complete = s_ble_playback_trace.received == s_ble_playback_trace.admitted;
        finish_ble_playback_trace(drained ?
            (complete ? BLE_PLAYBACK_DRAINED : BLE_PLAYBACK_INCOMPLETE) : BLE_PLAYBACK_OVERLAP);
    }
    if (!starts && id != 0) {
        s_ble_playback_trace.last_rx_ms = now_ms;
        ++s_ble_playback_trace.received;
        s_ble_playback_trace.admitted += admitted;
    }
    portEXIT_CRITICAL(&s_ble_playback_trace_mux);

    if (starts) {
        UBaseType_t pending = 0;
        vRingbufferGetInfo(s_down_ring, NULL, NULL, NULL, NULL, &pending);
        const bool overlap = pending > (admitted ? 1u : 0u) || atomic_load(&s_ble_playback_in_flight);
        const uint64_t unix_ms = ble_playback_unix_ms();
        portENTER_CRITICAL(&s_ble_playback_trace_mux);
        s_ble_playback_trace = (ble_playback_trace_t){
            .id = id, .epoch = epoch, .first_rx_ms = now_ms, .last_rx_ms = now_ms,
            .first_rx_unix_ms = unix_ms, .end = overlap ? BLE_PLAYBACK_OVERLAP : BLE_PLAYBACK_DRAINED,
        };
        ++s_ble_playback_trace.received;
        s_ble_playback_trace.admitted += admitted;
        portEXIT_CRITICAL(&s_ble_playback_trace_mux);
    }
}

/* Called under s_down_lock at dequeue, before another span can claim the queue. */
static uint32_t begin_ble_playback_write(unsigned epoch)
{
    atomic_store(&s_ble_playback_in_flight, true);
    portENTER_CRITICAL(&s_ble_playback_trace_mux);
    const uint32_t id = s_ble_playback_trace.epoch == epoch && s_ble_playback_trace.end != BLE_PLAYBACK_OVERLAP
        ? s_ble_playback_trace.id : 0;
    portEXIT_CRITICAL(&s_ble_playback_trace_mux);
    return id;
}

static void end_ble_playback_write(uint32_t id, unsigned epoch, bool submitted)
{
    if (submitted && id != 0) {
        bool first = false;
        portENTER_CRITICAL(&s_ble_playback_trace_mux);
        if (s_ble_playback_trace.id == id && s_ble_playback_trace.epoch == epoch) {
            first = s_ble_playback_trace.i2s_submitted == 0;
            if (!first) ++s_ble_playback_trace.i2s_submitted;
        }
        portEXIT_CRITICAL(&s_ble_playback_trace_mux);
        if (first) {
            const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
            const uint64_t unix_ms = ble_playback_unix_ms();
            portENTER_CRITICAL(&s_ble_playback_trace_mux);
            if (s_ble_playback_trace.id == id && s_ble_playback_trace.epoch == epoch) {
                s_ble_playback_trace.first_i2s_ms = now_ms;
                s_ble_playback_trace.first_i2s_unix_ms = unix_ms;
                ++s_ble_playback_trace.i2s_submitted;
            }
            portEXIT_CRITICAL(&s_ble_playback_trace_mux);
        }
    }
    atomic_store(&s_ble_playback_in_flight, false);
}

static void report_ble_playback_traces(uint32_t now_ms)
{
    ble_playback_trace_t records[BLE_PLAYBACK_TRACE_RECORDS];
    portENTER_CRITICAL(&s_ble_playback_trace_mux);
    /* RX can advance last_rx_ms after the telemetry task samples its clock. */
    const int32_t idle_ms = (int32_t)(now_ms - s_ble_playback_trace.last_rx_ms);
    const bool drained = s_ble_playback_trace.admitted == s_ble_playback_trace.i2s_submitted;
    const bool complete = drained && s_ble_playback_trace.received == s_ble_playback_trace.admitted;
    if (idle_ms >= (drained ? BLE_PLAYBACK_TRACE_IDLE_MS : BLE_PLAYBACK_TRACE_TIMEOUT_MS)) {
        finish_ble_playback_trace(complete ? BLE_PLAYBACK_DRAINED : BLE_PLAYBACK_INCOMPLETE);
    }
    const unsigned count = s_ble_playback_record_count;
    const unsigned dropped = s_ble_playback_record_drops;
    memcpy(records, s_ble_playback_records, count * sizeof(records[0]));
    s_ble_playback_record_count = s_ble_playback_record_drops = 0;
    portEXIT_CRITICAL(&s_ble_playback_trace_mux);

    static const char *const reasons[] = {"drained", "incomplete", "overlap", "reset"};
    for (unsigned i = 0; i < count; ++i) {
        const ble_playback_trace_t *r = &records[i];
        ESP_LOGI(TAG, "ble_playback_watch: trace_id=%u reason=%s received=%u admitted=%u i2s_submitted=%u "
                 "first_rx_uptime_ms=%u first_rx_unix_ms=%llu first_i2s_unix_ms=%llu rx_to_first_i2s_ms=%d",
                 (unsigned)r->id, reasons[r->end], (unsigned)r->received, (unsigned)r->admitted,
                 (unsigned)r->i2s_submitted, (unsigned)r->first_rx_ms, (unsigned long long)r->first_rx_unix_ms,
                 (unsigned long long)r->first_i2s_unix_ms,
                 r->i2s_submitted == 0 ? -1 : (int)(r->first_i2s_ms - r->first_rx_ms));
    }
    if (dropped) ESP_LOGW(TAG, "ble_playback_watch: summary_drops=%u", dropped);
}

static void reset_downlink_audio(void)
{
    xSemaphoreTake(s_down_lock, portMAX_DELAY);
    atomic_fetch_add(&s_down_epoch, 1);
    portENTER_CRITICAL(&s_ble_playback_trace_mux);
    finish_ble_playback_trace(BLE_PLAYBACK_RESET);
    portEXIT_CRITICAL(&s_ble_playback_trace_mux);
    clear_audio_ring(s_down_ring);
    atomic_store_explicit(&s_readback_pending_ms, 0, memory_order_relaxed);
    atomic_store_explicit(&s_readback_queued_ms, 0, memory_order_relaxed);
    xSemaphoreGive(s_down_lock);
}

/* ---------------------------------------------------------------- transport */

static bool wifi_network_current(void)
{
    const unsigned state = atomic_load(&s_wifi_network_state);
    return (state & WIFI_IP_READY) != 0 && state == atomic_load(&s_wifi_applied_state);
}

static bool wifi_voice_link_up(void)
{
    return !voice_owner_blocked() && wifi_network_current() && atomic_load(&s_quic_link_up);
}

static bool voice_link_up(void)
{
    return !voice_owner_blocked() && (atomic_load(&s_ble_link_up) || wifi_voice_link_up());
}

static enum capture_transport current_transport(void)
{
    if (voice_owner_blocked()) return CAPTURE_TRANSPORT_NONE;
    if (atomic_load(&s_ble_link_up)) return CAPTURE_TRANSPORT_BLE;
    if (!wifi_network_current()) return CAPTURE_TRANSPORT_NONE;
    if (atomic_load(&s_quic_link_up)) return CAPTURE_TRANSPORT_QUIC;
    return CAPTURE_TRANSPORT_NONE;
}

static bool is_wifi_transport(enum capture_transport transport)
{
    return transport == CAPTURE_TRANSPORT_QUIC;
}

static const char *capture_transport_name(enum capture_transport transport)
{
    switch (transport) {
    case CAPTURE_TRANSPORT_BLE: return "ble";
    case CAPTURE_TRANSPORT_QUIC: return "quic";
    case CAPTURE_TRANSPORT_NONE: return "none";
    }
    return "unknown";
}

#ifdef VOICE_VOICE_FRAME_PROFILE
static void frame_profile_start(void)
{
    QueueHandle_t queue = xQueueCreateWithCaps(FRAME_PROFILE_QUEUE_SIZE, sizeof(frame_profile_record_t),
                                             PSRAM_STACK_CAPS);
    if (queue == NULL) {
        ESP_LOGW(TAG, "frame profiling unavailable: could not allocate the sample queue");
        return;
    }
#ifdef VOICE_AUDIO_SWITCH_PROFILE
    const char *const switch_profile_marker = " switch_trace=1 peer_trace=1";
#else
    const char *const switch_profile_marker = "";
#endif
    ESP_LOGI(TAG, "frame_profile_stats: stride=%u dropped=0 start=1%s",
             (unsigned)FRAME_PROFILE_STRIDE, switch_profile_marker);
    atomic_store_explicit(&s_frame_profile_queue, queue, memory_order_release);
}

static frame_profile_record_t frame_profile_record(const mic_frame_t *frame, const char *result)
{
    return (frame_profile_record_t){
        .capture = frame->profile,
        .capture_id = frame->capture_id,
        .sequence = frame->audio_sequence,
        .queue_us = -1,
        .wiener_us = -1,
        .unpack_us = -1,
        .opus_resample_us = -1,
        .lock_us = -1,
        .encode_us = -1,
        .send_us = -1,
        .work_us = -1,
        /* Both timestamps use the board's monotonic microsecond clock.
         * Unsigned subtraction handles wrap of queued_us. */
        .prequeue_us = frame->queued_us - (uint32_t)frame->profile.input.read_end_us,
        .result = result,
    };
}

static void frame_profile_enqueue(const frame_profile_record_t *record)
{
    QueueHandle_t queue = atomic_load_explicit(&s_frame_profile_queue, memory_order_acquire);
    if (queue != NULL && xQueueSend(queue, record, 0) != pdTRUE)
        atomic_fetch_add_explicit(&s_frame_profile_drops, 1, memory_order_relaxed);
}

static void frame_profile_discard(const mic_frame_t *frame, size_t size)
{
    if (size != sizeof(*frame) || frame->type != MIC_AUDIO || !frame->profile.periodic) return;
    frame_profile_record_t record = frame_profile_record(frame, "stale");
    record.queue_us = (int32_t)((uint32_t)esp_timer_get_time() - frame->queued_us);
    frame_profile_enqueue(&record);
}

#ifdef VOICE_AUDIO_SWITCH_PROFILE
static void frame_profile_peers(char *dst, size_t size, const char *key,
                                const voice_switch_profile_sample_t *trace)
{
    if (!trace->valid) return;
    snprintf(dst, size, " %s_peer0=%s:%u %s_peer1=%s:%u %s_peer_slices=%u %s_peer_other_us=%u %s_peer_unknown_us=%u",
             key, voice_switch_profile_peer_name(trace->peers[0].task_id), (unsigned)trace->peers[0].scheduled_us,
             key, voice_switch_profile_peer_name(trace->peers[1].task_id), (unsigned)trace->peers[1].scheduled_us,
             key, (unsigned)trace->peer_slices, key, (unsigned)trace->other_known_us, key, (unsigned)trace->unknown_us);
}

static void frame_profile_span(char *dst, size_t size, const char *key,
                               const voice_switch_profile_sample_t *sample, bool late)
{
    const bool valid = sample->valid;
    const int length = snprintf(dst, size,
                                " %s_trace_us=%lld %s_off_us=%lld %s_switches=%lld %s_irq_us=%lld %s_irqs=%lld",
                                key, valid ? (long long)sample->wall_us : -1,
                                key, valid ? (long long)sample->off_task_us : -1,
                                key, valid ? (long long)sample->switches : -1,
                                key, valid ? (long long)sample->irq_us : -1,
                                key, valid ? (long long)sample->irqs : -1);
    if (late && length >= 0 && (size_t)length < size)
        frame_profile_peers(dst + length, size - (size_t)length, key, sample);
}
#endif

static void frame_profile_drain(void)
{
    static const char *const pcm_paths[] = {
        [FRAME_PCM_MANUAL] = "manual", [FRAME_PCM_DIRECT] = "direct", [FRAME_PCM_BUFFERED] = "buffered",
    };
    static const char *const wiener_estimates[] = {
        [STEREO_WIENER_ESTIMATE_IDLE] = "idle",
        [STEREO_WIENER_ESTIMATE_UPDATED] = "updated",
        [STEREO_WIENER_ESTIMATE_DEFERRED] = "deferred",
    };
    static const char *const wiener_guards[STEREO_WIENER_GUARD_COUNT] = {
        [STEREO_WIENER_GUARD_NONE] = "none",
        [STEREO_WIENER_GUARD_LOW_LEVEL] = "low_level",
        [STEREO_WIENER_GUARD_HIGH_LEVEL] = "high_level",
        [STEREO_WIENER_GUARD_IMBALANCE] = "imbalance",
        [STEREO_WIENER_GUARD_CREST] = "crest",
        [STEREO_WIENER_GUARD_GROUP_ENERGY] = "group_energy",
        [STEREO_WIENER_GUARD_COHERENCE] = "coherence",
        [STEREO_WIENER_GUARD_CLIPPED] = "clipped",
    };
    static unsigned previous_drops;
    QueueHandle_t queue = atomic_load_explicit(&s_frame_profile_queue, memory_order_relaxed);
    if (queue == NULL) return;

    frame_profile_record_t record;
    unsigned drained = 0;
    while (drained < FRAME_PROFILE_QUEUE_SIZE && xQueueReceive(queue, &record, 0) == pdTRUE) {
#ifdef VOICE_AUDIO_SWITCH_PROFILE
        // Owned by the telemetry task, outside its formatting stack.
        static EXT_RAM_BSS_ATTR char switch_profile_suffix[1024];
        frame_profile_span(switch_profile_suffix, sizeof(switch_profile_suffix), "wiener", &record.wiener_trace, record.late);
        size_t used = strlen(switch_profile_suffix);
        frame_profile_span(switch_profile_suffix + used, sizeof(switch_profile_suffix) - used, "fir", &record.fir_trace, record.late);
        used = strlen(switch_profile_suffix);
        frame_profile_span(switch_profile_suffix + used, sizeof(switch_profile_suffix) - used, "encode", &record.encode_trace, record.late);
#else
        const char *const switch_profile_suffix = "";
#endif
        const uint32_t stage_copy_us = record.capture.pcm_path == FRAME_PCM_BUFFERED ?
            record.capture.pcm_vad_copy_us + record.capture.pcm_ring_copy_us : 0;
        ESP_LOGI(TAG, "frame_profile: capture=%u seq=%u transport=%s read_us=%u decimate_us=%d vad_us=%d "
                      "queue_us=%d unpack_us=%d lock_us=%d encode_us=%d send_us=%d result=%s "
                      "sample=%u read_end_us=%llu prequeue_us=%u pcm_path=%s pcm_stage_copy_us=%u "
                      "pcm_vad_copy_us=%u pcm_ring_copy_us=%u "
                      "wiener_us=%d wiener_estimate=%s wiener_applied=%u wiener_guard=%s "
                      "opus_resample_us=%d periodic=%u late=%u work_us=%d%s",
                 record.capture_id, record.sequence, capture_transport_name(record.capture.transport),
                 (unsigned)record.capture.input.read_us, (int)record.capture.input.decimate_us,
                 (int)record.capture.vad_us, (int)record.queue_us, (int)record.unpack_us,
                 (int)record.lock_us, (int)record.encode_us, (int)record.send_us, record.result,
                 (unsigned)record.capture.sample, (unsigned long long)record.capture.input.read_end_us,
                 (unsigned)record.prequeue_us, pcm_paths[record.capture.pcm_path],
                  (unsigned)stage_copy_us, (unsigned)record.capture.pcm_vad_copy_us,
                  (unsigned)record.capture.pcm_ring_copy_us, (int)record.wiener_us,
                  wiener_estimates[record.wiener_estimate], (unsigned)record.wiener_applied,
                  wiener_guards[record.wiener_guard], (int)record.opus_resample_us,
                  (unsigned)record.capture.periodic, (unsigned)record.late, (int)record.work_us,
                  switch_profile_suffix);
        ++drained;
    }
    const unsigned dropped = atomic_load_explicit(&s_frame_profile_drops, memory_order_relaxed);
    if (drained != 0 || dropped != previous_drops)
        ESP_LOGI(TAG, "frame_profile_stats: stride=%u dropped=%u", (unsigned)FRAME_PROFILE_STRIDE, dropped);
    previous_drops = dropped;
}
#endif

static uint32_t voice_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* Publish shape, frame age and turn identity in a single word across cores.
 * Capture IDs and playback epochs cannot cycle in the three-frame lifetime. */
#define MOUTH_FRAME_MS_MASK ((UINT32_C(1) << 22) - 1)

static uint32_t mouth_frame_stamp(voice_mouth_pose_t pose, uint32_t at_ms, unsigned turn)
{
    return ((at_ms & MOUTH_FRAME_MS_MASK) << 10) | ((turn & 0xffu) << 2) | (unsigned)pose;
}

static voice_mouth_pose_t mouth_frame_pose(uint32_t stamp, unsigned turn)
{
    const uint32_t age = (voice_now_ms() - (stamp >> 10)) & MOUTH_FRAME_MS_MASK;
    if (((stamp >> 2) & 0xffu) != (turn & 0xffu) || age >= 3 * FRAME_MS) return VOICE_MOUTH_CLOSED;
    return (voice_mouth_pose_t)(stamp & 3u);
}

static bool recent_voice_activity(uint32_t now_ms, uint32_t started_ms, int32_t timeout_ms)
{
    return started_ms != 0 && (int32_t)(now_ms - started_ms) < timeout_ms;
}

static bool assistant_waiting(uint32_t now_ms)
{
    return recent_voice_activity(now_ms, s_assistant_wait_started_ms, VOICE_ASSISTANT_WAIT_MS);
}

static bool readback_waiting(uint32_t now_ms)
{
    return s_tts_enabled && (recent_voice_activity(now_ms, s_readback_pending_ms, VOICE_READBACK_LEASE_MS) ||
        recent_voice_activity(now_ms, s_readback_queued_ms, VOICE_READBACK_TAIL_MS));
}

static void start_assistant_wait_locked(void)
{
    const uint32_t now_ms = voice_now_ms();
    atomic_store(&s_assistant_wait_started_ms, now_ms == 0 ? 1 : now_ms);
    ESP_LOGI(TAG, "event=assistant_wait_started");
}

static void end_assistant_wait_locked(const char *reason)
{
    s_assistant_choice_ticket = 0;
    if (atomic_exchange(&s_assistant_wait_started_ms, 0) != 0) {
        ESP_LOGI(TAG, "event=assistant_wait_ended reason=%s", reason);
    }
}

static void expire_assistant_wait(uint32_t now_ms)
{
    unsigned started = atomic_load(&s_assistant_wait_started_ms);
    if (started != 0 && (int32_t)(now_ms - started) >= VOICE_ASSISTANT_WAIT_MS &&
        atomic_compare_exchange_strong(&s_assistant_wait_started_ms, &started, 0)) {
        ESP_LOGW(TAG, "event=assistant_wait_ended reason=timeout");
    }
}

static uint32_t vad_grant_timeout_ms(void)
{
    return atomic_load(&s_ble_link_up) ? VAD_BLE_GRANT_MS : VAD_WIFI_GRANT_MS;
}

static uint32_t vad_start_retry_interval_ms(void)
{
    return atomic_load(&s_ble_link_up) ? VAD_BLE_START_RETRY_MS : VAD_WIFI_START_RETRY_MS;
}

static bool vad_host_ready(uint32_t now_ms)
{
    const uint32_t until = s_vad_ready_until_ms;
    return until != 0 && (int32_t)(until - now_ms) > 0;
}

static bool vad_speaker_quiet_at(uint32_t now_ms)
{
    const uint32_t active = s_speaker_active_ms;
    const uint32_t queued = s_readback_queued_ms;
    return atomic_load_explicit(&s_pending_beep, memory_order_relaxed) == SPEAKER_BEEP_NONE &&
        !recent_voice_activity(now_ms, active, VAD_SPEAKER_GUARD_MS) &&
        !recent_voice_activity(now_ms, queued, VAD_SPEAKER_GUARD_MS);
}

static bool vad_speaker_quiet(void)
{
    return vad_speaker_quiet_at(voice_now_ms());
}

static bool wiener_context_current(const mic_wiener_frame_t *context)
{
    return !(context->gain_epoch & 1u) &&
        atomic_load_explicit(&s_wiener_gain_epoch, memory_order_acquire) == context->gain_epoch &&
        atomic_load_explicit(&s_speaker_active_ms, memory_order_relaxed) == context->speaker_active_ms;
}

static const char *auto_start_command(local_voice_assistant_provider_t assistant, bool barge_in)
{
    if (assistant == LOCAL_VOICE_ASSISTANT_DEEPSEEK) {
        return barge_in ? "online_assistant_barge_start" : "online_assistant_start";
    }
    if (assistant == LOCAL_VOICE_ASSISTANT_LOCAL) {
        return barge_in ? "assistant_barge_start" : "assistant_start";
    }
    return barge_in ? "barge_start" : "vad_start";
}

static const char *vad_status_command(local_voice_assistant_provider_t assistant)
{
    if (assistant == LOCAL_VOICE_ASSISTANT_DEEPSEEK) return "online_assistant_vad_status";
    if (assistant == LOCAL_VOICE_ASSISTANT_LOCAL) return "assistant_vad_status";
    return "vad_status";
}

static local_voice_listening_mode_t desired_listening_mode(bool asleep)
{
    if (!voice_settings_vad_enabled()) return LOCAL_VOICE_LISTENING_OFF;
    const bool foreground = !asleep && voice_settings_ui_voice_active();
    if (foreground && local_voice_selected_assistant() != LOCAL_VOICE_ASSISTANT_NONE)
        return LOCAL_VOICE_LISTENING_ASSISTANT;
    const bool dictation = voice_settings_auto_dictation();
    if (foreground && dictation) return LOCAL_VOICE_LISTENING_DICTATION;
    if (voice_wakeword_enabled()) return LOCAL_VOICE_LISTENING_KEYWORD;
    if (dictation && voice_settings_background_listening()) return LOCAL_VOICE_LISTENING_DICTATION;
    return LOCAL_VOICE_LISTENING_OFF;
}

local_voice_listening_mode_t local_voice_desired_listening_mode(void)
{
    return desired_listening_mode(voice_state_asleep());
}

static local_voice_assistant_provider_t auto_assistant(void)
{
    return s_voice_listening_mode == LOCAL_VOICE_LISTENING_ASSISTANT ?
        local_voice_selected_assistant() : LOCAL_VOICE_ASSISTANT_NONE;
}

static bool waiting_for_barge_grant(void)
{
    return s_capture_mode == CAPTURE_AUTO_WAITING && s_barge_capture;
}

static bool capture_blocks_playback(void)
{
    return s_ota_suspended || ((s_talking || s_release_pending) && !waiting_for_barge_grant());
}

static void expect_readback(uint32_t now_ms)
{
    xSemaphoreTake(s_down_lock, portMAX_DELAY);
    if (s_tts_enabled && !capture_blocks_playback()) {
        atomic_store_explicit(&s_readback_pending_ms, now_ms == 0 ? 1 : now_ms, memory_order_relaxed);
    }
    xSemaphoreGive(s_down_lock);
}

#if CONFIG_VOICE_LOCAL_VOICE_BARGE_IN
static bool barge_tail_elapsed(uint32_t read_ms)
{
    const uint32_t grant_ms = s_vad_grant_ms;
    if ((int32_t)(read_ms - grant_ms) >= VAD_SPEAKER_GUARD_MS) return true;
    uint32_t ended_us;
    return board_audio_capture_ended_at(&ended_us) &&
        (int32_t)(ended_us - grant_ms * 1000u) >= (VAD_BARGE_TAIL_MS + FRAME_MS) * 1000;
}
#endif

static bool mic_capture_current(const mic_frame_t *frame)
{
    return (atomic_load(&s_talking) || atomic_load(&s_release_pending))
        && frame->epoch == atomic_load(&s_capture_epoch)
        && frame->capture_id == atomic_load(&s_capture_id);
}

/* The caller owns s_tx_lock and has validated the transport and capture. */
static esp_err_t send_wire_locked(const uint8_t *packet, uint16_t size, enum capture_transport transport)
{
    const uint8_t type = voice_frame_type(packet);
    const bool audio = type == VOICE_FRAME_AUDIO_UP;
    if (transport == CAPTURE_TRANSPORT_BLE) {
        const TickType_t wait = audio ? 0 : pdMS_TO_TICKS(30);
        return ble_voice_send(packet, size, wait) == ESP_OK ? ESP_OK : ESP_FAIL;
    }
    if (!wifi_network_current()) return ESP_ERR_INVALID_STATE;
    if (transport == CAPTURE_TRANSPORT_QUIC) {
        const uint8_t flags = voice_frame_flags(packet);
        enum voice_quic_send_policy policy = VOICE_QUIC_SEND_CONTROL;
        if (audio) {
            policy = (flags & AUDIO_REPLAY_FLAG) != 0 ? VOICE_QUIC_SEND_REPLAY_AUDIO : VOICE_QUIC_SEND_LIVE_AUDIO;
        } else if (type == VOICE_FRAME_STATUS &&
                   (flags & (CAPTURE_DELIVERY_FLAG | CAPTURE_REPORT_FLAG)) == (CAPTURE_DELIVERY_FLAG | CAPTURE_REPORT_FLAG)) {
            policy = VOICE_QUIC_SEND_RETRYABLE_CONTROL;
        }
        const esp_err_t rc = voice_quic_send(packet, size, policy);
        if (audio && rc == ESP_ERR_NO_MEM)
            atomic_store_explicit(&s_wifi_audio_pressure_ms, voice_now_ms(), memory_order_relaxed);
        return rc;
    }
    return ESP_FAIL;
}

static esp_err_t send_frame_with_id(uint8_t type, uint8_t flags, const void *payload, uint16_t len,
                                   const uint32_t *capture_id)
{
    if (!voice_link_up()) return ESP_FAIL;
    // Shared control scratch for all senders holding s_tx_lock.
    static uint8_t packet[BLE_VOICE_MAX_FRAME_BYTES];
    if (len > sizeof(packet) - VOICE_FRAME_HEADER_BYTES) return ESP_FAIL;
    if (xSemaphoreTake(s_tx_lock, pdMS_TO_TICKS(200)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (capture_id != NULL) flags |= VOICE_CAPTURE_ID_FLAG;
    voice_frame_write_header(packet, type, flags, s_seq++, len, capture_id != NULL ? *capture_id : voice_now_ms());
    if (len > 0) memcpy(packet + VOICE_FRAME_HEADER_BYTES, payload, len);
    const esp_err_t rc = send_wire_locked(packet, VOICE_FRAME_HEADER_BYTES + len, current_transport());
    xSemaphoreGive(s_tx_lock);
    return rc;
}

static esp_err_t send_frame(uint8_t type, uint8_t flags, const void *payload, uint16_t len)
{
    return send_frame_with_id(type, flags, payload, len, NULL);
}

static esp_err_t send_indexed_audio(const uint8_t *packet, uint16_t size, const mic_frame_t *frame)
{
    if (!voice_link_up()) return ESP_FAIL;
    if (xSemaphoreTake(s_tx_lock, pdMS_TO_TICKS(200)) != pdTRUE) return ESP_ERR_TIMEOUT;
    const enum capture_transport transport = current_transport();
    esp_err_t rc = ESP_ERR_INVALID_STATE;
    if (mic_capture_current(frame) && atomic_load(&s_capture_transport) == (int)transport) {
        ++s_seq;
        rc = send_wire_locked(packet, size, transport);
    }
    xSemaphoreGive(s_tx_lock);
    return rc;
}

static uint8_t voice_capability_flags(void)
{
    return s_result_storage != NULL ? TRANSCRIPT_RESULT_FLAG | ASSISTANT_CONTROL_FLAG | ONLINE_ASSISTANT_FLAG : 0;
}

static bool send_ctrl(const char *text)
{
    return send_frame(VOICE_FRAME_CONTROL, voice_capability_flags(), text, (uint16_t)strlen(text)) == ESP_OK;
}

static bool send_tts_state(void)
{
    // The BLE relay may have attached before Voice and missed the initial Hello.
    return send_ctrl(atomic_load(&s_tts_enabled) ? "tts:1" : "tts:0");
}

static void announce_quic_audio_features(void)
{
    if (current_transport() != CAPTURE_TRANSPORT_QUIC) return;
    if (s_wifi_repair_cache != NULL) send_ctrl("vad_audio_repair:1");
    send_ctrl("vad_capture_finish_v1");
    if (s_archive_buffer != NULL) send_ctrl(VOICE_QUIC_ARCHIVE_CAPABILITY);
    if (s_audio_ready && s_dec_48k != NULL) send_ctrl(VOICE_QUIC_PLAYBACK_48K_CAPABILITY);
}

static bool wifi_repair_current(const wifi_repair_request_t *request)
{
    const uint32_t until = s_wifi_repair_until_ms;
    return s_capture_report && !s_capture_pcm16 &&
        s_capture_id == request->capture_id && s_capture_epoch == request->epoch &&
        atomic_load(&s_capture_transport) == (int)request->transport && current_transport() == request->transport &&
        (s_talking || s_release_pending || (until != 0 && (int32_t)(until - voice_now_ms()) > 0));
}

static bool parse_repair_number(const char **cursor, char separator, unsigned limit, unsigned *value)
{
    const char *p = *cursor;
    if (*p < '0' || *p > '9') return false;
    unsigned parsed = 0;
    do {
        const unsigned digit = (unsigned)(*p - '0');
        if (parsed > limit / 10 || (parsed == limit / 10 && digit > limit % 10)) return false;
        parsed = parsed * 10 + digit;
        ++p;
    } while (*p >= '0' && *p <= '9');
    if (*p != separator) return false;
    *cursor = separator == '\0' ? p : p + 1;
    *value = parsed;
    return true;
}

static size_t copy_requested_archive(const char *mask, uint8_t *output, unsigned *frames)
{
    *frames = 0;
    if (s_archive.bytes < WIFI_ARCHIVE_HEADER_BYTES + WIFI_ARCHIVE_TAIL_BYTES ||
        s_archive.frames > VOICE_QUIC_ARCHIVE_MAX_FRAMES) return 0;
    const size_t payload_end = s_archive.bytes - WIFI_ARCHIVE_TAIL_BYTES;
    size_t read = WIFI_ARCHIVE_HEADER_BYTES;
    size_t written = read;
    /* Scan the packed lengths to keep unrequested packet headers and payloads
     * out of the cache during both sizing and copying. */
    for (unsigned seq = 0; seq < s_archive.frames; ++seq) {
        const size_t size = s_archive_frame_sizes[seq];
        if (size < VOICE_FRAME_HEADER_BYTES || size > payload_end - read) return 0;
        const char digit = mask[seq / 4];
        const unsigned bits = digit <= '9' ? (unsigned)(digit - '0') : (unsigned)(digit - 'a' + 10);
        if ((bits & (1u << (seq % 4))) != 0) {
            if (voice_frame_size(s_archive_buffer + read, size) != size) return 0;
            if (output != NULL) memcpy(output + written, s_archive_buffer + read, size);
            written += size;
            ++*frames;
        }
        read += size;
    }
    if (*frames == 0 || read != payload_end) return 0;
    if (output != NULL) {
        memcpy(output, s_archive_buffer, WIFI_ARCHIVE_HEADER_BYTES);
        memcpy(output + written, s_archive_buffer + read, WIFI_ARCHIVE_TAIL_BYTES);
    }
    return written + WIFI_ARCHIVE_TAIL_BYTES;
}

static void handle_wifi_archive_request(const char *fields)
{
    unsigned id;
    if (s_archive_buffer == NULL || !atomic_load(&s_peer_archive) ||
        current_transport() != CAPTURE_TRANSPORT_QUIC ||
        !parse_repair_number(&fields, ':', UINT32_MAX, &id) ||
        strlen(fields) != VOICE_QUIC_ARCHIVE_MASK_DIGITS ||
        strspn(fields, "0123456789abcdef") != VOICE_QUIC_ARCHIVE_MASK_DIGITS) return;
    xSemaphoreTake(s_archive_lock, portMAX_DELAY);
    const bool ready = !voice_quic_archive_pending() && s_archive.id == id &&
        s_archive.epoch == atomic_load(&s_capture_epoch) &&
        s_archive.sealed_ms != 0 && voice_now_ms() - s_archive.sealed_ms <= WIFI_ARCHIVE_RETAIN_MS;
    const int64_t prepare_started_us = ready ? esp_timer_get_time() : 0;
    unsigned frames = 0;
    const size_t bytes = ready ? copy_requested_archive(fields, NULL, &frames) : 0;
    // Allocate only the requested packets. The next capture can reuse its buffer while QUIC retransmits these.
    uint8_t *response = bytes ? heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    const bool prepared = response != NULL && copy_requested_archive(fields, response, &frames) == bytes;
    const unsigned prepare_us = ready ? (unsigned)(esp_timer_get_time() - prepare_started_us) : 0;
    const bool queued = prepared && voice_quic_send_archive(response, bytes);
    if (queued) s_archive.sealed_ms = 0;
    xSemaphoreGive(s_archive_lock);
    if (!queued) {
        heap_caps_free(response);
        char unavailable[48];
        snprintf(unavailable, sizeof(unavailable), "archive_unavailable:%u", id);
        send_ctrl(unavailable);
    }
    ESP_LOGI(TAG, "capture archive: transport=quic id=%u state=%s frames=%u bytes=%u prepare_us=%u",
             id, queued ? "queued" : "unavailable", frames, (unsigned)bytes, prepare_us);
}

static void finish_wifi_audio_repair(const char *reason)
{
    wifi_repair_request_t *request = &s_wifi_repair_request;
    ESP_LOGI(TAG, "capture repair: transport=%s id=%u start_seq=%u requested=%u checked=%u sent=%u "
             "cache_miss=%u send_err=%u elapsed_ms=%u state=%s",
             capture_transport_name(request->transport), request->capture_id, (unsigned)request->first_seq,
             request->count, request->processed, request->sent, request->unavailable, request->send_errors,
             (unsigned)(voice_now_ms() - request->started_ms), reason);
    request->count = 0;
}

/* Parsed only on the current Wi-Fi peer, by the network worker. */
static void handle_wifi_audio_nack(const char *fields)
{
    if (s_wifi_repair_cache == NULL) return;
    unsigned capture_id, first_seq, count;
    if (!parse_repair_number(&fields, ':', UINT32_MAX, &capture_id) ||
        !parse_repair_number(&fields, ':', UINT16_MAX, &first_seq) ||
        !parse_repair_number(&fields, '\0', WIFI_REPAIR_REQUEST_FRAMES, &count) || count == 0) return;
    const enum capture_transport transport = current_transport();
    if (!is_wifi_transport(transport)) return;

    const uint32_t now_ms = voice_now_ms();
    wifi_repair_request_t *request = &s_wifi_repair_request;
    if (request->count != 0 && wifi_repair_current(request)) {
        if (now_ms - request->started_ms < WIFI_REPAIR_REQUEST_MS) return;
        finish_wifi_audio_repair("timeout");
    }
    if (request->capture_id == capture_id && now_ms - request->started_ms < WIFI_REPAIR_SPACING_MS) return;
    const wifi_repair_request_t next = {
        .transport = transport,
        .capture_id = capture_id,
        .epoch = s_capture_epoch,
        .first_seq = (uint16_t)first_seq,
        .count = count,
        .started_ms = now_ms,
    };
    if (wifi_repair_current(&next)) *request = next;
}

static void service_wifi_audio_repair(void)
{
    wifi_repair_request_t *request = &s_wifi_repair_request;
    if (request->count == 0) return;
    if (!wifi_repair_current(request)) {
        finish_wifi_audio_repair("stale");
        return;
    }
    const uint32_t now_ms = voice_now_ms();
    if (now_ms - request->started_ms >= WIFI_REPAIR_REQUEST_MS) {
        finish_wifi_audio_repair("timeout");
        return;
    }
    const uint32_t pressure_ms = atomic_load_explicit(&s_wifi_audio_pressure_ms, memory_order_relaxed);
    if (pressure_ms != 0 && now_ms - pressure_ms < WIFI_REPAIR_SPACING_MS) return;

    // Yield to the live PCM ring and bound both each batch and each request.
    const int64_t deadline = esp_timer_get_time() + WIFI_REPAIR_BATCH_US;
    for (unsigned batch = 0; batch < WIFI_REPAIR_BATCH_FRAMES && request->processed < request->count &&
         esp_timer_get_time() < deadline; ++batch) {
        UBaseType_t pending = 0;
        vRingbufferGetInfo(s_up_ring, NULL, NULL, NULL, NULL, &pending);
        if (pending > 1 || xSemaphoreTake(s_tx_lock, 0) != pdTRUE) break;
        if (!wifi_repair_current(request) || voice_now_ms() - request->started_ms >= WIFI_REPAIR_REQUEST_MS ||
            xSemaphoreTake(s_wifi_repair_lock, 0) != pdTRUE) {
            xSemaphoreGive(s_tx_lock);
            break;
        }

        const uint16_t seq = (uint16_t)(request->first_seq + request->processed);
        wifi_repair_frame_t *slot = &s_wifi_repair_cache[seq % WIFI_REPAIR_CACHE_FRAMES];
        const bool available = slot->capture_id == request->capture_id && slot->epoch == request->epoch &&
            slot->sequence == seq && slot->size != 0 && slot->attempts < WIFI_REPAIR_MAX_REPLAYS;
        // QUIC copies into its queue without blocking. Keep the slot stable
        // through admission so only queued copies consume the replay limit.
        const esp_err_t sent = available ? send_wire_locked(slot->packet, slot->size, request->transport) : ESP_ERR_NOT_FOUND;
        if (sent == ESP_OK) ++slot->attempts;
        xSemaphoreGive(s_wifi_repair_lock);
        xSemaphoreGive(s_tx_lock);
        if (!available) {
            ++request->processed;
            ++request->unavailable;
            continue;
        }
        if (sent != ESP_OK) {
            ++request->send_errors;
            // Keep the oldest gap pending while the send queue drains.
            if (sent != ESP_ERR_NO_MEM) ++request->processed;
            break;
        }
        ++request->sent;
        ++request->processed;
    }
    if (request->processed == request->count) finish_wifi_audio_repair("done");
}

static bool peer_requests_pcm16(enum capture_transport transport, bool tagged)
{
    return transport == CAPTURE_TRANSPORT_QUIC && tagged && s_peer_pcm16_requested;
}

static bool send_capture_control(const char *command, uint32_t capture_id, bool tagged, bool pcm16)
{
    const uint8_t flags = voice_capability_flags() | (pcm16 ? VOICE_CAPTURE_PCM16_FLAG : 0);
    return send_frame_with_id(VOICE_FRAME_CONTROL, flags, command, (uint16_t)strlen(command),
                              tagged ? &capture_id : NULL) == ESP_OK;
}

static bool send_vad_capture_control(const char *command, uint32_t capture_id, bool tagged, bool pcm16)
{
    char text[48];
    const int length = snprintf(text, sizeof(text), "%s:%u", command, (unsigned)capture_id);
    if (length <= 0 || (size_t)length >= sizeof(text)) return false;
    const bool start = strcmp(command, "vad_end") != 0;
    const uint8_t report = !atomic_load(&s_ble_link_up) && start ? CAPTURE_REPORT_FLAG : 0;
    const uint8_t flags = voice_capability_flags() | report | (pcm16 ? VOICE_CAPTURE_PCM16_FLAG : 0);
    return send_frame_with_id(VOICE_FRAME_CONTROL, flags, text, (uint16_t)length,
                              tagged ? &capture_id : NULL) == ESP_OK;
}

static void complete_capture_release_locked(bool automatic)
{
    s_release_ready = false;
    s_vad_ready_until_ms = 0;
    s_vad_ended_ms = voice_now_ms();
    s_vad_result_pending = automatic;
    s_release_pending = false;
    ESP_LOGI(TAG, "-> %s", automatic ? "vad_end" : "ptt_up");
}

static void send_wifi_report_locked(int64_t now_ms)
{
    if (s_wifi_report.deadline_ms == 0 || now_ms < s_wifi_report.retry_ms) return;
    const unsigned id = s_wifi_report.id;
    const capture_delivery_t delivery = s_wifi_report.delivery;
    if (now_ms >= s_wifi_report.deadline_ms) {
        ESP_LOGW(TAG, "capture report: transport=quic id=%u state=timeout offered=%u attempts=%u queued=%u",
                 id, (unsigned)delivery.offered_frames, s_wifi_report.attempts, s_wifi_report.queued);
        s_wifi_report.deadline_ms = 0;
        return;
    }
    // One frame carries the capture ID and final count. Voice can acknowledge a duplicate
    // without transcribing twice, while retransmission leaves the microphone free to listen.
    const uint8_t payload[] = {
        (uint8_t)delivery.offered_frames, (uint8_t)(delivery.offered_frames >> 8),
        (uint8_t)delivery.dma_overflows, (uint8_t)(delivery.dma_overflows >> 8),
        (uint8_t)id, (uint8_t)(id >> 8), (uint8_t)(id >> 16), (uint8_t)(id >> 24),
    };
    s_wifi_report.retry_ms = now_ms + CAPTURE_REPORT_RETRY_MS;
    if (wifi_voice_link_up()) {
        ++s_wifi_report.attempts;
        if (send_frame(VOICE_FRAME_STATUS, CAPTURE_DELIVERY_FLAG | CAPTURE_REPORT_FLAG, payload, sizeof(payload)) == ESP_OK) {
            ++s_wifi_report.queued;
        }
    }
}

static void send_capture_release_locked(int64_t now_ms)
{
    if (s_release_pending && s_release_ready && voice_link_up() && now_ms >= s_release_retry_ms) {
        const uint32_t id = s_capture_id;
        const bool tagged = s_capture_tagged;
        if (s_capture_report) {
            s_wifi_report.id = id;
            s_wifi_report.delivery = s_release_delivery;
            s_wifi_report.retry_ms = now_ms + CAPTURE_REPORT_TAIL_MS;
            s_wifi_report.deadline_ms = now_ms + CAPTURE_REPORT_DEADLINE_MS;
            s_wifi_report.attempts = 0;
            s_wifi_report.queued = 0;
            if (!s_capture_pcm16) s_wifi_repair_until_ms = (uint32_t)now_ms + CAPTURE_REPORT_DEADLINE_MS;
            complete_capture_release_locked(true);
            return;
        }

        s_release_retry_ms = now_ms + 60;
        if (!s_release_delivery_sent) {
            const uint8_t payload[] = {
                (uint8_t)s_release_delivery.offered_frames, (uint8_t)(s_release_delivery.offered_frames >> 8),
                (uint8_t)s_release_delivery.dma_overflows, (uint8_t)(s_release_delivery.dma_overflows >> 8),
            };
            if (send_frame_with_id(VOICE_FRAME_STATUS, CAPTURE_DELIVERY_FLAG, payload, sizeof(payload),
                                   tagged ? &id : NULL) != ESP_OK) return;
            s_release_delivery_sent = true;
        }
        const bool automatic = s_capture_mode != CAPTURE_MANUAL;
        const bool sent = automatic ? send_vad_capture_control("vad_end", id, tagged, false) :
            send_capture_control("ptt_up", id, tagged, false);
        if (sent) complete_capture_release_locked(automatic);
    }
}

static void retry_capture_release(int64_t now_ms)
{
    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    send_capture_release_locked(now_ms);
    send_wifi_report_locked(now_ms);
    xSemaphoreGive(s_capture_lock);
}

/* --------------------------------------------------------------------- opus */

static esp_err_t opus_start(void)
{
    int err = OPUS_OK;
    s_enc = opus_encoder_create(OPUS_UP_RATE, CHANNELS, OPUS_APPLICATION_VOIP, &err);
    if (err != OPUS_OK || s_enc == NULL) {
        ESP_LOGE(TAG, "opus encoder create failed: %s", opus_strerror(err));
        return ESP_FAIL;
    }
    if (opus_encoder_ctl(s_enc, OPUS_SET_BITRATE(OPUS_UP_BITRATE)) != OPUS_OK ||
        opus_encoder_ctl(s_enc, OPUS_SET_FORCE_CHANNELS(CHANNELS)) != OPUS_OK ||
        opus_encoder_ctl(s_enc, OPUS_SET_COMPLEXITY(OPUS_UP_COMPLEXITY)) != OPUS_OK ||
        opus_encoder_ctl(s_enc, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND)) != OPUS_OK ||
        opus_encoder_ctl(s_enc, OPUS_SET_INBAND_FEC(1)) != OPUS_OK ||
        opus_encoder_ctl(s_enc, OPUS_SET_PACKET_LOSS_PERC(OPUS_UP_LOSS_PERCENT)) != OPUS_OK ||
        opus_encoder_ctl(s_enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE)) != OPUS_OK) {
        ESP_LOGE(TAG, "configure Opus uplink failed");
        return ESP_FAIL;
    }

    s_dec = opus_decoder_create(VOICE_RATE, 1, &err);
    if (err != OPUS_OK || s_dec == NULL) {
        ESP_LOGE(TAG, "opus decoder create failed: %s", opus_strerror(err));
        return ESP_FAIL;
    }

    s_dec_48k = heap_caps_malloc(opus_decoder_get_size(1), PSRAM_STACK_CAPS);
    s_playback_48k_pcm = heap_caps_malloc(BOARD_AUDIO_CAPTURE_SAMPLES * sizeof(*s_playback_48k_pcm), PSRAM_STACK_CAPS);
    if (s_dec_48k == NULL || s_playback_48k_pcm == NULL ||
        opus_decoder_init(s_dec_48k, BOARD_AUDIO_CAPTURE_RATE, 1) != OPUS_OK) {
        heap_caps_free(s_dec_48k);
        heap_caps_free(s_playback_48k_pcm);
        s_dec_48k = NULL;
        s_playback_48k_pcm = NULL;
        ESP_LOGW(TAG, "48 kHz Opus playback unavailable; use %d Hz", VOICE_RATE);
    }
    ESP_LOGI(TAG, "opus ready: encoder input %d Hz stereo voice, max bandwidth wideband, FEC enabled, %d bps, complexity %d; downlink %d Hz mono",
             OPUS_UP_RATE, OPUS_UP_BITRATE, OPUS_UP_COMPLEXITY, VOICE_RATE);
    return ESP_OK;
}

static void beep_build(int16_t *out, int count, int freq_hz)
{
    const int ramp = count / 6; /* short fade in and out, no click */
    for (int i = 0; i < count; i++) {
        const double phase = 2.0 * 3.14159265358979 * freq_hz * i / BOARD_AUDIO_CAPTURE_RATE;
        double gain = 0.22;
        if (i < ramp) gain *= (double)i / ramp;
        if (i > count - ramp) gain *= (double)(count - i) / ramp;
        out[i] = (int16_t)(sin(phase) * gain * 32767.0);
    }
}

static void beep_init(void)
{
    beep_build(s_beep_up, BEEP_START_SAMPLES, 880);
    beep_build(s_beep_down, BEEP_END_SAMPLES, 587);
}

/* Called under the capture lock on the transition to recording. */
static void start_capture_locked(enum capture_mode mode, local_voice_assistant_provider_t assistant,
                                 bool barge_in, bool tagged, enum capture_transport transport, bool pcm16)
{
    end_assistant_wait_locked("new_capture");
    clear_audio_ring(s_up_ring);
    if (!barge_in) reset_downlink_audio();
    else atomic_store(&s_readback_pending_ms, 0);
    atomic_fetch_add(&s_capture_id, 1);
    atomic_store(&s_capture_tagged, tagged);
    s_voice_emotion_capture = false;
    atomic_store(&s_voice_emotion, LOCAL_VOICE_EMOTION_NONE);
    s_capture_dma_start = board_audio_rx_overflows();
    s_vad_ready_until_ms = 0;
    s_vad_result_pending = false;
    atomic_store(&s_vad_grant_ms, 0);
    s_vad_first_audio_ack_ms = 0;
    atomic_store_explicit(&s_uplink_send_us, 0, memory_order_relaxed);
    s_capture_report = false;
    s_wifi_repair_until_ms = 0;
    s_capture_assistant = assistant;
    s_barge_capture = barge_in;
    s_capture_mode = mode;
    s_capture_transport = transport;
    s_capture_pcm16 = pcm16;
    atomic_store(&s_talking, true);
}

static void finish_capture_locked(enum capture_end_reason reason)
{
    /* The mic appends an end marker after its queued audio. */
    if (s_capture_assistant != LOCAL_VOICE_ASSISTANT_NONE) start_assistant_wait_locked();
    s_capture_end_reason = reason;
    s_release_ready = false;
    s_release_pending = true;
    s_talking = false;
}

/* Serialize manual capture with peer changes and remote stops. */
bool local_voice_set_ptt(bool active)
{
    if (!s_audio_ready) return false;
    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    bool changed = false;
    if (active) {
        const local_voice_assistant_provider_t assistant = local_voice_selected_assistant();
        const char *command = "ptt_down";
        if (assistant == LOCAL_VOICE_ASSISTANT_DEEPSEEK) command = "online_assistant_ptt_down";
        else if (assistant == LOCAL_VOICE_ASSISTANT_LOCAL) command = "assistant_ptt_down";
        const bool tagged = s_peer_capture_ids;
        const enum capture_transport transport = current_transport();
        const bool pcm16 = peer_requests_pcm16(transport, tagged);
        if (!s_capture_stopping && !s_ota_suspended && !s_talking && !s_release_pending && voice_link_up() &&
            send_tts_state() && send_capture_control(command, s_capture_id + 1, tagged, pcm16)) {
            start_capture_locked(CAPTURE_MANUAL, assistant, false, tagged, transport, pcm16);
            changed = true;
            ESP_LOGI(TAG, "-> %s", command);
        }
    } else if (s_talking && s_capture_mode == CAPTURE_MANUAL) {
        finish_capture_locked(CAPTURE_RELEASED);
        changed = true;
    }
    xSemaphoreGive(s_capture_lock);
    return changed;
}

static bool wait_for_audio_startup(EventGroupHandle_t startup)
{
    xEventGroupWaitBits(startup, AUDIO_STARTUP_DONE, pdFALSE, pdTRUE, portMAX_DELAY);
    return s_audio_ready;
}

typedef struct {
    uint32_t sample_started_ms;
    uint32_t pcm_epoch;
    mic_wiener_frame_t wiener;
#ifdef VOICE_VOICE_FRAME_PROFILE
    frame_capture_profile_t profile;
#endif
    uint8_t pcm24[BOARD_AUDIO_CAPTURE_BYTES];
} vad_buffered_frame_t;

typedef struct {
    vad_handle_t detector;
    vad_buffered_frame_t *buffer;
    unsigned head;
    unsigned count;
    unsigned voiced_frames;
    unsigned silent_frames;
    uint32_t quiet_gain_epoch;
    unsigned start_queue_full;
    unsigned onset_overwritten_frames;
    uint32_t first_voiced_ms;
    uint32_t onset_ms;
    uint32_t request_ms;
} auto_capture_t;

typedef struct {
    unsigned id;
    unsigned epoch;
    enum capture_transport transport;
    bool active;
    uint16_t offered_frames;
    unsigned preroll_frames;
    unsigned read_frames;
    unsigned read_errors;
    unsigned rx_state_errors;
    unsigned overwritten_frames;
    unsigned guard_frames;
    unsigned trimmed_frames;
    unsigned grant_wait_speech_frames;
    unsigned endpoint_speech_run;
    unsigned endpoint_clear_speech_frames;
    unsigned endpoint_last_speech_frame;
    unsigned endpoint_silence_frames;
    unsigned endpoint_quiet_skipped;
    unsigned ring_queued;
    unsigned ring_dropped;
    unsigned ring_full_retained;
    unsigned auto_direct_frames;
    unsigned backlog_peak_frames;
    unsigned drain_dropped_frames;
    unsigned wifi_catchup_frames;
    unsigned wifi_catchup_pressure;
    unsigned wifi_catchup_budget;
    unsigned wifi_catchup_interval;
    unsigned wifi_catchup_worker_busy;
    uint32_t drain_started_ms;
    uint32_t wifi_catchup_observed_us;
    unsigned wifi_catchup_cost_us;
    unsigned wifi_catchup_credit_us;
    bool wifi_catchup_held_credit;
    bool wifi_grant_read_overlap;
    bool endpoint_backlog_stop;
} mic_capture_progress_t;

static void log_capture_source(const mic_capture_progress_t *progress, unsigned pending, bool aborted)
{
    const unsigned drain_ms = progress->drain_started_ms ? voice_now_ms() - progress->drain_started_ms : 0;
    const bool incomplete = progress->overwritten_frames || progress->drain_dropped_frames || progress->ring_dropped;
    ESP_LOG_LEVEL(aborted || incomplete ? ESP_LOG_WARN : ESP_LOG_INFO, TAG,
                  "capture source: transport=%s id=%u state=%s i2s_read=%u i2s_err=%u rx_state_err=%u "
                  "preroll=%u vad_overwritten=%u speaker_guard=%u tail_trimmed=%u grant_wait_speech_frames=%u endpoint_silence_ms=%u "
                  "endpoint_backlog_stop=%d endpoint_quiet_skipped=%u buffered_unsent=%u "
                  "offered=%u ring_queued=%u ring_drop=%u ring_full_retained=%u backlog_peak_frames=%u "
                  "drain_ms=%u drain_dropped=%u auto_direct_frames=%u wifi_catchup=%u "
                  "catchup_pressure=%u catchup_budget=%u catchup_interval=%u catchup_worker_busy=%u grant_read_overlap=%d",
                  capture_transport_name(progress->transport), progress->id, aborted ? "aborted" : "ended",
                  progress->read_frames, progress->read_errors, progress->rx_state_errors, progress->preroll_frames,
                  progress->overwritten_frames, progress->guard_frames, progress->trimmed_frames,
                  progress->grant_wait_speech_frames,
                  progress->endpoint_silence_frames * FRAME_MS, progress->endpoint_backlog_stop,
                  progress->endpoint_quiet_skipped, pending,
                  (unsigned)progress->offered_frames, progress->ring_queued, progress->ring_dropped,
                  progress->ring_full_retained, progress->backlog_peak_frames, drain_ms, progress->drain_dropped_frames,
                  progress->auto_direct_frames, progress->wifi_catchup_frames, progress->wifi_catchup_pressure,
                  progress->wifi_catchup_budget, progress->wifi_catchup_interval, progress->wifi_catchup_worker_busy,
                  progress->wifi_grant_read_overlap);
}

static void begin_mic_capture_progress(mic_capture_progress_t *progress, const mic_frame_t *frame,
                                       const auto_capture_t *preroll)
{
    if (progress->active && progress->id == frame->capture_id && progress->epoch == frame->epoch) return;
    *progress = (mic_capture_progress_t){
        .id = frame->capture_id,
        .epoch = frame->epoch,
        .transport = atomic_load(&s_capture_transport),
        .active = true,
        .offered_frames = preroll ? (uint16_t)preroll->onset_overwritten_frames : 0,
        .overwritten_frames = preroll ? preroll->onset_overwritten_frames : 0,
        .preroll_frames = preroll ? preroll->count : 0,
        .backlog_peak_frames = preroll ? preroll->count : 0,
        .endpoint_speech_run = preroll ? preroll->voiced_frames : 0,
    };
}

static unsigned auto_capture_silence_limit(mic_capture_progress_t *progress, bool speech, bool clear_level)
{
    if (progress->endpoint_speech_run < VAD_HOLD_SPEECH_FRAMES) {
        progress->endpoint_speech_run = speech ? progress->endpoint_speech_run + 1 : 0;
    }
    if (speech) {
        progress->endpoint_last_speech_frame = progress->read_frames;
        if (clear_level && progress->endpoint_clear_speech_frames < VAD_FAST_SPEECH_FRAMES) {
            ++progress->endpoint_clear_speech_frames;
        }
    }
    if (progress->endpoint_speech_run < VAD_HOLD_SPEECH_FRAMES) return VAD_SILENCE_FRAMES;
    /* Keep the longer pause window for quiet speech and once the utterance grows. */
    return progress->endpoint_clear_speech_frames == VAD_FAST_SPEECH_FRAMES &&
           progress->endpoint_last_speech_frame <= VAD_FAST_CAPTURE_FRAMES
        ? VAD_FAST_SILENCE_FRAMES : VAD_HOLD_SILENCE_FRAMES;
}

static void clear_auto_audio(auto_capture_t *capture)
{
    capture->head = 0;
    capture->count = 0;
    capture->voiced_frames = 0;
    capture->silent_frames = 0;
    capture->start_queue_full = 0;
    capture->onset_overwritten_frames = 0;
    capture->first_voiced_ms = 0;
    capture->onset_ms = 0;
    capture->request_ms = 0;
}

static void guard_wiener_onset(auto_capture_t *capture)
{
    /* The first VAD-positive frame can follow a quiet syllable. */
    for (unsigned i = 0; i < WIENER_ONSET_GUARD_FRAMES && i < capture->count; ++i) {
        const unsigned index = (capture->head + capture->count - 1 - i) % VAD_BUFFER_FRAMES;
        capture->buffer[index].wiener.learn_noise = false;
    }
}

static unsigned buffer_auto_audio(auto_capture_t *capture, const mic_frame_t *frame, unsigned limit)
{
    unsigned discard = 0;
    if (capture->count >= limit) {
        discard = capture->count + 1 - limit;
        capture->head = (capture->head + discard) % VAD_BUFFER_FRAMES;
        capture->count -= discard;
    }
    const unsigned next = (capture->head + capture->count) % VAD_BUFFER_FRAMES;
    vad_buffered_frame_t *slot = &capture->buffer[next];
#ifdef VOICE_VOICE_FRAME_PROFILE
    const bool timed = frame->profile.sample != 0;
    const int64_t copy_started_us = timed ? esp_timer_get_time() : 0;
#endif
    memcpy(slot->pcm24, frame->pcm24, sizeof(frame->pcm24));
#ifdef VOICE_VOICE_FRAME_PROFILE
    const uint32_t copy_us = timed ? (uint32_t)(esp_timer_get_time() - copy_started_us) : 0;
    slot->profile = frame->profile;
    slot->profile.pcm_path = FRAME_PCM_BUFFERED;
    slot->profile.pcm_vad_copy_us = copy_us;
    slot->profile.pcm_ring_copy_us = 0;
#endif
    slot->sample_started_ms = frame->sample_started_ms;
    slot->pcm_epoch = frame->pcm_epoch;
    slot->wiener = frame->wiener;
    capture->count++;
    return discard;
}

static void buffer_recording_audio(auto_capture_t *capture, const mic_frame_t *frame, mic_capture_progress_t *progress)
{
    const unsigned overwritten = buffer_auto_audio(capture, frame, VAD_BUFFER_FRAMES);
    // Skipping the overwritten sequences makes a true gap visible to Voice.
    progress->overwritten_frames += overwritten;
    progress->offered_frames += overwritten;
    if (capture->count > progress->backlog_peak_frames) progress->backlog_peak_frames = capture->count;
}

enum mic_queue_policy { MIC_DROP_IF_FULL, MIC_KEEP_IF_FULL };

static void prepare_mic_audio(mic_frame_t *frame, const mic_capture_progress_t *progress)
{
    frame->type = MIC_AUDIO;
    frame->audio_sequence = progress->offered_frames;
    frame->grant_age_ms = UINT16_MAX;
    if (frame->audio_sequence == 0 && frame->sample_started_ms != 0) {
        const uint32_t grant_ms = atomic_load(&s_vad_grant_ms);
        if (grant_ms != 0) {
            /* Unsigned subtraction also handles wrap of the monotonic millisecond counter. */
            const uint32_t before_ms = grant_ms - frame->sample_started_ms;
            if (before_ms < UINT16_MAX) {
                frame->grant_age_ms = (uint16_t)before_ms;
            } else if (frame->sample_started_ms - grant_ms < UINT16_MAX) {
                frame->grant_age_ms = 0;
            }
        }
    }
#ifdef VOICE_VOICE_FRAME_PROFILE
    frame->profile.transport = progress->transport;
#endif
}

static void count_offered_mic_audio(mic_capture_progress_t *progress)
{
    ++progress->offered_frames;
    atomic_fetch_add_explicit(&s_mic_frames, 1, memory_order_relaxed);
}

static bool queue_mic_audio(mic_frame_t *frame, mic_capture_progress_t *progress,
                            enum mic_queue_policy policy)
{
    if (!mic_capture_current(frame)) return false;
    prepare_mic_audio(frame, progress);
    void *item;
    const bool reserved = xRingbufferSendAcquire(s_up_ring, &item, sizeof(*frame), 0) == pdTRUE;
    if (reserved) {
        /* Copy PCM outside the ring lock. Publish even across a reset so the
         * consumer can discard the stale epoch and reclaim the reservation. */
        mic_frame_t *queued = item;
#ifdef VOICE_VOICE_FRAME_PROFILE
        const bool timed = frame->profile.sample != 0;
        const int64_t copy_started_us = timed ? esp_timer_get_time() : 0;
#endif
        memcpy(queued, frame, sizeof(*frame));
#ifdef VOICE_VOICE_FRAME_PROFILE
        if (timed) queued->profile.pcm_ring_copy_us = (uint32_t)(esp_timer_get_time() - copy_started_us);
#endif
        queued->queued_us = (uint32_t)esp_timer_get_time();
        xRingbufferSendComplete(s_up_ring, queued);
        ++progress->ring_queued;
    } else {
        if (policy == MIC_KEEP_IF_FULL) {
            ++progress->ring_full_retained;
            return false;
        }
#ifdef VOICE_VOICE_FRAME_PROFILE
        if (frame->profile.periodic) {
            frame->queued_us = (uint32_t)esp_timer_get_time();
            const frame_profile_record_t record = frame_profile_record(frame, "ring_dropped");
            frame_profile_enqueue(&record);
        }
#endif
        ++progress->ring_dropped;
        atomic_fetch_add_explicit(&s_mic_dropped, 1, memory_order_relaxed);
    }
    count_offered_mic_audio(progress);
    return reserved;
}

static bool queue_buffered_audio(auto_capture_t *capture, const mic_frame_t *frame,
                                 mic_capture_progress_t *progress)
{
    if (!mic_capture_current(frame)) return false;
    void *item;
    if (xRingbufferSendAcquire(s_up_ring, &item, sizeof(mic_frame_t), 0) != pdTRUE) {
        ++progress->ring_full_retained;
        return false;
    }
    /* Complete every reservation. The sender filters stale capture IDs and
     * epochs if a reset occurs between reservation and publication. */
    const vad_buffered_frame_t *slot = &capture->buffer[capture->head];
    mic_frame_t *queued = item;
    queued->epoch = frame->epoch;
    queued->capture_id = frame->capture_id;
    queued->listening_epoch = frame->listening_epoch;
    queued->sample_started_ms = slot->sample_started_ms;
    queued->pcm_epoch = slot->pcm_epoch;
    queued->wiener = slot->wiener;
#ifdef VOICE_VOICE_FRAME_PROFILE
    queued->profile = slot->profile;
    const bool timed = slot->profile.sample != 0;
    const int64_t copy_started_us = timed ? esp_timer_get_time() : 0;
#endif
    memcpy(queued->pcm24, slot->pcm24, sizeof(queued->pcm24));
#ifdef VOICE_VOICE_FRAME_PROFILE
    if (timed) queued->profile.pcm_ring_copy_us = (uint32_t)(esp_timer_get_time() - copy_started_us);
#endif
    prepare_mic_audio(queued, progress);
    queued->queued_us = (uint32_t)esp_timer_get_time();
    xRingbufferSendComplete(s_up_ring, queued);
    ++progress->ring_queued;
    count_offered_mic_audio(progress);
    capture->head = (capture->head + 1) % VAD_BUFFER_FRAMES;
    capture->count--;
    return true;
}

static void send_auto_audio(auto_capture_t *capture, const mic_frame_t *frame, mic_capture_progress_t *progress)
{
    const bool held_credit = progress->wifi_catchup_held_credit;
    progress->wifi_catchup_held_credit = false;
    if (!queue_buffered_audio(capture, frame, progress) || capture->count == 0 ||
        !is_wifi_transport(progress->transport) || !wifi_voice_link_up()) {
        progress->wifi_catchup_credit_us = 0;
        progress->wifi_catchup_cost_us = 0;
        return;
    }

    const unsigned frame_us = FRAME_MS * 1000;
    const uint32_t now_us = (uint32_t)esp_timer_get_time();
    const uint32_t pressure_ms = atomic_load_explicit(&s_wifi_audio_pressure_ms, memory_order_relaxed);
    const bool pressured = voice_quic_audio_pressured() ||
        (pressure_ms != 0 && voice_now_ms() - pressure_ms < WIFI_CATCHUP_COOLDOWN_MS);
    const unsigned work_us = atomic_load_explicit(&s_uplink_send_us, memory_order_relaxed);
    const unsigned previous_cost_us = progress->wifi_catchup_cost_us;
    if (pressured || work_us == 0 || work_us >= frame_us - WIFI_CATCHUP_GUARD_US) {
        progress->wifi_catchup_pressure += pressured;
        progress->wifi_catchup_budget += !pressured;
        progress->wifi_catchup_credit_us = 0;
        // Before the first successful frame there is no cost observation yet.
        if (pressured || work_us != 0 || previous_cost_us != 0) progress->wifi_catchup_cost_us = frame_us;
        progress->wifi_catchup_observed_us = now_us;
        return;
    }

    const uint32_t elapsed_us = now_us - progress->wifi_catchup_observed_us;
    const unsigned current_cost_us = work_us + WIFI_CATCHUP_GUARD_US;
    const unsigned cost_us = previous_cost_us > current_cost_us ? previous_cost_us : current_cost_us;
    const unsigned previous_credit_us = progress->wifi_catchup_credit_us;
    progress->wifi_catchup_observed_us = now_us;
    progress->wifi_catchup_cost_us = current_cost_us;
    if (previous_cost_us == 0) {
        // Retain the initial idle-worker advance once per capture.
        progress->wifi_catchup_credit_us = progress->wifi_catchup_frames == 0 ? cost_us : 0;
    } else if (elapsed_us > 2 * frame_us || elapsed_us < frame_us / 2 || elapsed_us < cost_us) {
        progress->wifi_catchup_credit_us = 0;
    } else {
        // Do not spend idle time as multiple frame periods. Retain fractional
        // headroom from one observed interval and bound the available credit.
        const unsigned period_us = elapsed_us < frame_us ? elapsed_us : frame_us;
        const unsigned credit_us = progress->wifi_catchup_credit_us + period_us - cost_us;
        progress->wifi_catchup_credit_us = credit_us < frame_us ? credit_us : frame_us;
    }
    if (progress->wifi_catchup_credit_us < cost_us) {
        if (held_credit && atomic_load_explicit(&s_uplink_in_flight, memory_order_acquire))
            progress->wifi_catchup_credit_us = 0;
        ++progress->wifi_catchup_interval;
        return;
    }

    // The lower-priority TX task shares the mic core. The regular frame we
    // just sent must be the sole queued frame before spending catch-up credit.
    UBaseType_t pending = 0;
    vRingbufferGetInfo(s_up_ring, NULL, NULL, NULL, NULL, &pending);
    if (pending != 1 || atomic_load_explicit(&s_uplink_in_flight, memory_order_acquire)) {
        ++progress->wifi_catchup_worker_busy;
        /* A lone frame still encoding can make this turn ineligible. Keep only
         * credit earned before that turn, once. A backed-up ring clears it. */
        progress->wifi_catchup_credit_us = pending <= 1 && !held_credit ? previous_credit_us : 0;
        progress->wifi_catchup_held_credit = progress->wifi_catchup_credit_us != 0;
        return;
    }
    if (queue_buffered_audio(capture, frame, progress)) {
        progress->wifi_catchup_credit_us -= cost_us;
        ++progress->wifi_catchup_frames;
        atomic_fetch_add_explicit(&s_wifi_catchup_frames, 1, memory_order_relaxed);
    } else {
        progress->wifi_catchup_credit_us = 0;
    }
    if (capture->count == 0) {
        progress->wifi_catchup_credit_us = 0;
        progress->wifi_catchup_cost_us = 0;
    }
}

static enum capture_mode mic_capture_mode_after_read(const mic_frame_t *frame,
                                                     mic_capture_progress_t *progress,
                                                     enum capture_mode mode)
{
    if (mode == CAPTURE_AUTO_WAITING && is_wifi_transport(progress->transport) &&
        atomic_load(&s_capture_mode) == CAPTURE_AUTO && atomic_load(&s_talking) && mic_capture_current(frame)) {
        progress->wifi_grant_read_overlap = true;
        return CAPTURE_AUTO;
    }
    return mode;
}

static void submit_recording_audio(auto_capture_t *capture, mic_frame_t *frame,
                                   mic_capture_progress_t *progress, enum capture_mode mode)
{
    if (mode == CAPTURE_AUTO && capture->count == 0) {
        /* The live frame is already the oldest. Copy it directly to the TX ring. */
#ifdef VOICE_VOICE_FRAME_PROFILE
        frame->profile.pcm_path = FRAME_PCM_DIRECT;
#endif
        if (queue_mic_audio(frame, progress, MIC_KEEP_IF_FULL)) {
            ++progress->auto_direct_frames;
        } else if (mic_capture_current(frame)) {
            buffer_recording_audio(capture, frame, progress);
        }
        return;
    }
    buffer_recording_audio(capture, frame, progress);
    if (mode == CAPTURE_AUTO) send_auto_audio(capture, frame, progress);
}

static bool drain_auto_audio(auto_capture_t *capture, const mic_frame_t *frame, mic_capture_progress_t *progress,
                             uint32_t now_ms)
{
    if (capture->count == 0) return true;
    if (now_ms - progress->drain_started_ms < VAD_END_DRAIN_MS) {
        send_auto_audio(capture, frame, progress);
        return capture->count == 0;
    }

    // Preserve the missing tail in the final sequence count.
    progress->drain_dropped_frames = capture->count;
    progress->offered_frames += capture->count;
    clear_auto_audio(capture);
    return true;
}

static bool auto_capture_should_stop(enum capture_mode mode, uint32_t now_ms)
{
    return mode == CAPTURE_AUTO_WAITING && now_ms - s_vad_started_ms >= vad_grant_timeout_ms();
}

static const char *capture_end_reason_name(enum capture_end_reason reason)
{
    switch (reason) {
    case CAPTURE_RELEASED: return "released";
    case CAPTURE_SILENCE: return "silence";
    case CAPTURE_GRANT_TIMEOUT: return "grant_timeout";
    case CAPTURE_AUDIO_ERROR: return "audio_error";
    case CAPTURE_HOST_FINISH: return "host_finish";
    }
    return "unknown";
}

static bool finish_auto_capture(const mic_frame_t *frame, enum auto_capture_stop stop)
{
    if (xSemaphoreTake(s_capture_lock, 0) != pdTRUE) return false;
    const enum capture_mode mode = s_capture_mode;
    bool trim_silence = false;
    if (s_talking && mode != CAPTURE_MANUAL && mic_capture_current(frame)) {
        const uint32_t now_ms = voice_now_ms();
        const bool forced = auto_capture_should_stop(mode, now_ms);
        if (stop != AUTO_STOP_CHECK_STATE || forced) {
            enum capture_end_reason reason = CAPTURE_SILENCE;
            if (forced) reason = CAPTURE_GRANT_TIMEOUT;
            else if (stop == AUTO_STOP_AUDIO_ERROR) reason = CAPTURE_AUDIO_ERROR;
            if (mode == CAPTURE_AUTO_WAITING) {
                ESP_LOGW(TAG, "VAD start ended: id=%u reason=%s wait_ms=%u attempts=%u", frame->capture_id,
                         capture_end_reason_name(reason), (unsigned)(now_ms - s_vad_started_ms), s_vad_start_attempts);
            }
            finish_capture_locked(reason);
            trim_silence = stop == AUTO_STOP_SILENCE && !forced && mode == CAPTURE_AUTO;
        }
    }
    xSemaphoreGive(s_capture_lock);
    return trim_silence;
}

static void finish_quiet_auto_capture(auto_capture_t *capture, const mic_frame_t *frame,
                                      mic_capture_progress_t *progress, bool backlog_stop)
{
    if (!finish_auto_capture(frame, AUTO_STOP_SILENCE)) return;
    progress->endpoint_silence_frames = capture->silent_frames;
    progress->endpoint_backlog_stop = backlog_stop;
    /* Only omit the newest submitted quiet frames that still remain in the buffer. */
    const unsigned excess = capture->silent_frames - VAD_SILENCE_KEEP_FRAMES;
    const unsigned trimmed = excess < capture->count ? excess : capture->count;
    capture->count -= trimmed;
    progress->trimmed_frames += trimmed;
}

static void submit_auto_capture_audio(auto_capture_t *capture, mic_frame_t *frame,
                                      mic_capture_progress_t *progress, enum capture_mode mode,
                                      bool speech, bool clear_level)
{
    // Track the speech before authorization as well as the silence that follows it.
    const unsigned endpoint_limit = auto_capture_silence_limit(progress, speech, clear_level);
    const unsigned silence_limit = mode == CAPTURE_AUTO ? endpoint_limit : 0;
    if (mode == CAPTURE_AUTO_WAITING) progress->grant_wait_speech_frames += speech;
    if (!speech && silence_limit == VAD_HOLD_SILENCE_FRAMES && capture->silent_frames >= VAD_SILENCE_FRAMES &&
        capture->count == VAD_BUFFER_FRAMES) {
        /* Give the TX ring a chance to make space before accepting the next hold frame. */
        send_auto_audio(capture, frame, progress);
        if (capture->count == VAD_BUFFER_FRAMES) {
            /* Leave older PCM intact even if the capture lock is temporarily busy. */
            ++progress->endpoint_quiet_skipped;
            finish_quiet_auto_capture(capture, frame, progress, true);
            return;
        }
        buffer_recording_audio(capture, frame, progress);
    } else {
        submit_recording_audio(capture, frame, progress, mode);
    }
    capture->silent_frames = speech ? 0 : capture->silent_frames + 1;
    if (silence_limit != 0 && capture->silent_frames >= silence_limit) {
        finish_quiet_auto_capture(capture, frame, progress, false);
    }
}

static void note_mic_error(int rc)
{
    atomic_fetch_add_explicit(&s_mic_errors, 1, memory_order_relaxed);
    atomic_store_explicit(&s_mic_last_error, rc, memory_order_relaxed);
}

#if CONFIG_VOICE_LOCAL_VOICE_ECHO_REFERENCE
static bool pause_unsynchronized_idle_rx(void)
{
    if (!board_audio_rx_needs_resync() || xSemaphoreTake(s_capture_lock, 0) != pdTRUE) return false;
    bool paused = false;
    if (!s_talking && !s_release_pending) {
        const int rc = board_audio_set_capture_active(false);
        if (rc == ESP_CODEC_DEV_OK) {
            /* Drop any queued onset based on audio before the DMA discontinuity. */
            atomic_fetch_add(&s_capture_epoch, 1);
            paused = true;
        } else {
            note_mic_error(rc);
        }
    }
    xSemaphoreGive(s_capture_lock);
    return paused;
}
#endif

static int update_mic_level(const int16_t *samples)
{
    uint64_t squares = 0;
    for (int i = 0; i < FRAME_SAMPLES; ++i) {
        const int32_t sample = samples[i];
        squares += sample * sample;
    }
    const float mean_square = (float)squares / (FRAME_SAMPLES * 32768.0f * 32768.0f);
    const int level = mean_square > 0.0f ? (int)(1000.0f * log10f(mean_square)) : -10000;
    const int previous = atomic_load_explicit(&s_mic_level_centidb, memory_order_relaxed);
    atomic_store_explicit(&s_mic_level_centidb,
                          level > previous ? level : previous + (level - previous) / 8,
                          memory_order_relaxed);
    return level;
}

static inline bool detect_capture_speech(vad_handle_t detector, int16_t *mono, mic_frame_t *frame)
{
#ifdef VOICE_VOICE_FRAME_PROFILE
    const int64_t started = frame->profile.sample != 0 ? esp_timer_get_time() : 0;
#else
    (void)frame;
#endif
    const bool speech = vad_process(detector, mono, VOICE_RATE, FRAME_MS) == VAD_SPEECH;
#ifdef VOICE_VOICE_FRAME_PROFILE
    if (frame->profile.sample != 0)
        frame->profile.vad_us = (int32_t)(esp_timer_get_time() - started);
#endif
    return speech;
}

#if CONFIG_VOICE_WAKEWORD_ENABLE
static bool wake_keeps_preroll(local_voice_listening_mode_t expected, local_voice_listening_mode_t next,
                              unsigned epoch_delta, uint32_t armed_ms, uint32_t now_ms)
{
    return epoch_delta == 1 && armed_ms != 0 && now_ms - armed_ms < CONFIG_VOICE_WAKEWORD_START_TIMEOUT_MS &&
           next == expected && (next == LOCAL_VOICE_LISTENING_DICTATION || next == LOCAL_VOICE_LISTENING_ASSISTANT);
}
#endif

#ifdef VOICE_VOICE_FRAME_PROFILE
static void vad_profile_publish(vad_profile_window_t *window, QueueHandle_t queue)
{
    if (xQueueSend(queue, window, 0) != pdTRUE)
        atomic_fetch_add_explicit(&s_vad_profile_drops, 1, memory_order_relaxed);
    window->frames = 0;
}

static vad_profile_window_t *vad_profile_observe(vad_profile_window_t *window, const mic_frame_t *frame,
                                               const int16_t *mono, uint32_t now_ms,
                                               enum vad_profile_phase phase, enum vad_profile_decision decision)
{
    QueueHandle_t queue = atomic_load_explicit(&s_vad_profile_queue, memory_order_acquire);
    if (queue == NULL) return NULL;
    const bool idle = phase == VAD_PROFILE_IDLE;
    const unsigned capture_id = idle ? 0 : frame->capture_id;
    const enum capture_transport transport = idle ? current_transport() : atomic_load(&s_capture_transport);
    const int gain_db = atomic_load_explicit(&s_mic_gain_db, memory_order_relaxed);
    if (window->frames != 0 &&
        (window->phase != phase || window->capture_id != capture_id ||
         window->transport != transport || window->gain_db != gain_db)) {
        vad_profile_publish(window, queue);
    }
    if (window->frames == 0) {
        *window = (vad_profile_window_t){
            .start_ms = now_ms, .capture_id = capture_id, .transport = transport,
            .phase = phase, .gain_db = gain_db,
        };
    }
    window->last_ms = now_ms;
    ++window->frames;
    window->classified += decision != VAD_PROFILE_SKIPPED;
    window->speech += decision == VAD_PROFILE_SPEECH;
    window->speaker_guard += idle && decision == VAD_PROFILE_SKIPPED;
    if (frame->profile.periodic) {
        ++window->level_frames;
        board_audio_measure_pcm24(frame->pcm24, BOARD_AUDIO_CAPTURE_SAMPLES, &window->stereo);
        uint64_t mono_energy = 0;
        for (unsigned i = 0; i < FRAME_SAMPLES; ++i) {
            const int32_t value = mono[i];
            mono_energy += (uint32_t)(value * value);
        }
        window->mono_energy[decision] += mono_energy;
        ++window->mono_level_frames[decision];
        if (frame->profile.vad_us >= 0) {
            const unsigned elapsed = (unsigned)frame->profile.vad_us;
            ++window->vad_samples;
            window->vad_total_us += elapsed;
            if (elapsed > window->vad_max_us) window->vad_max_us = elapsed;
        }
    }
    return window;
}

static double pcm_rms_dbfs(uint64_t energy, unsigned samples, double full_scale)
{
    return energy == 0 || samples == 0 ? -200.0 : 10.0 * log10((double)energy / (samples * full_scale * full_scale));
}

static double vad_profile_peak_dbfs(uint32_t peak)
{
    return peak == 0 ? -200.0 : 20.0 * log10(peak / 8388608.0);
}

static void vad_profile_drain(void)
{
    static const char *const phases[] = {
        [VAD_PROFILE_IDLE] = "idle", [VAD_PROFILE_AUTO] = "auto", [VAD_PROFILE_MANUAL] = "manual",
    };
    QueueHandle_t queue = atomic_load_explicit(&s_vad_profile_queue, memory_order_relaxed);
    if (queue == NULL) return;
    vad_profile_window_t record;
    for (unsigned i = 0; i < VAD_PROFILE_QUEUE_SIZE && xQueueReceive(queue, &record, 0) == pdTRUE; ++i) {
        const unsigned pcm_samples = record.level_frames * BOARD_AUDIO_CAPTURE_SAMPLES;
        const unsigned quiet_frames = record.mono_level_frames[VAD_PROFILE_QUIET];
        const unsigned speech_frames = record.mono_level_frames[VAD_PROFILE_SPEECH];
        const uint64_t mono_energy = record.mono_energy[VAD_PROFILE_SKIPPED] +
            record.mono_energy[VAD_PROFILE_QUIET] + record.mono_energy[VAD_PROFILE_SPEECH];
        ESP_LOGI(TAG, "vad_profile: transport=%s phase=%s gain_db=%d vad_mode=%d "
                 "capture=%u start_ms=%u window_ms=%u frames=%u "
                 "classified=%u speech=%u onsets=%u max_run=%u host_wait=%u speaker_guard=%u "
                 "level_frames=%u pcm_samples=%u left_rms_dbfs=%.1f right_rms_dbfs=%.1f mono_rms_dbfs=%.1f "
                 "left_peak_dbfs=%.1f right_peak_dbfs=%.1f left_rail=%u right_rail=%u "
                 "quiet_level_frames=%u quiet_mono_rms_dbfs=%.1f speech_level_frames=%u speech_mono_rms_dbfs=%.1f "
                 "vad_samples=%u vad_total_us=%u vad_max_us=%u dropped=%u",
                 capture_transport_name(record.transport), phases[record.phase], record.gain_db,
                 (int)s_capture_vad_mode, record.capture_id,
                 (unsigned)record.start_ms, (unsigned)(record.last_ms - record.start_ms + FRAME_MS), record.frames,
                 record.classified, record.speech, record.onsets, record.max_run, record.host_wait, record.speaker_guard,
                 record.level_frames, pcm_samples,
                 pcm_rms_dbfs(record.stereo.energy[0], pcm_samples, 8388608.0),
                 pcm_rms_dbfs(record.stereo.energy[1], pcm_samples, 8388608.0),
                 pcm_rms_dbfs(mono_energy, record.level_frames * FRAME_SAMPLES, 32768.0),
                 vad_profile_peak_dbfs(record.stereo.peak[0]), vad_profile_peak_dbfs(record.stereo.peak[1]),
                 (unsigned)record.stereo.rail[0], (unsigned)record.stereo.rail[1],
                 quiet_frames, pcm_rms_dbfs(record.mono_energy[VAD_PROFILE_QUIET], quiet_frames * FRAME_SAMPLES, 32768.0),
                 speech_frames, pcm_rms_dbfs(record.mono_energy[VAD_PROFILE_SPEECH], speech_frames * FRAME_SAMPLES, 32768.0),
                 record.vad_samples, record.vad_total_us, record.vad_max_us,
                 atomic_load_explicit(&s_vad_profile_drops, memory_order_relaxed));
    }
}
#endif

/* The microphone never waits for the transport. Drop if the ring fills. */
static void mic_task(void *arg)
{
    if (!wait_for_audio_startup(arg)) {
        vTaskDeleteWithCaps(NULL);
        return;
    }
#ifdef VOICE_VOICE_TASK_PROFILE
    atomic_store(&s_profile_tasks[PROFILE_MIC], xTaskGetCurrentTaskHandle());
#endif
    mic_frame_t *const frame = s_mic_frame;
    static int16_t vad_mono[FRAME_SAMPLES];
    auto_capture_t automatic = {
        .detector = vad_create(s_capture_vad_mode),
        .buffer = heap_caps_malloc(VAD_BUFFER_FRAMES * sizeof(vad_buffered_frame_t), MIC_STORAGE_CAPS),
    };
    const bool vad_available = automatic.detector != NULL && automatic.buffer != NULL;
    if (!vad_available) {
        if (automatic.detector != NULL) vad_destroy(automatic.detector);
        heap_caps_free(automatic.buffer);
        ESP_LOGE(TAG, "automatic capture unavailable: VAD allocation failed");
    } else {
        ESP_LOGI(TAG, "automatic capture: vad_mode=%d onset_ms=%d preroll_ms=%d speaker_guard_ms=%d",
                 (int)s_capture_vad_mode, VAD_ONSET_FRAMES * FRAME_MS,
                 VAD_PREROLL_FRAMES * FRAME_MS, VAD_SPEAKER_GUARD_MS);
    }
    s_vad_available = vad_available;
    mic_capture_progress_t progress = {0};
    unsigned release_marker_capture = 0;
    unsigned listening_epoch = 0;
    unsigned peer_epoch = 0;
    unsigned warmup = VAD_RX_WARMUP_FRAMES;
    unsigned consecutive_failures = 0;
    uint32_t last_read_ms = 0;
    uint32_t read_gap_peak_ms = 0;
    bool reading = false;
#ifdef VOICE_VOICE_FRAME_PROFILE
    uint32_t read_attempts = 0;
    vad_profile_window_t vad_profile = {0};
#endif
#if CONFIG_VOICE_WAKEWORD_ENABLE
    uint32_t wake_armed_ms = 0;
    local_voice_listening_mode_t wake_foreground_mode = LOCAL_VOICE_LISTENING_OFF;
#endif
#if CONFIG_VOICE_LOCAL_VOICE_BARGE_IN
    uint32_t barge_requested_ms = 0;
#endif

    while (1) {
        frame->epoch = atomic_load(&s_capture_epoch);
        frame->capture_id = atomic_load(&s_capture_id);
        frame->listening_epoch = s_voice_listening_epoch;
        bool recording = s_talking;
        const bool releasing = s_release_pending;
        const local_voice_listening_mode_t listening_mode = atomic_load(&s_voice_listening_mode);
        const bool armed = listening_mode != LOCAL_VOICE_LISTENING_OFF;
#if CONFIG_VOICE_WAKEWORD_ENABLE
        bool keyword = listening_mode == LOCAL_VOICE_LISTENING_KEYWORD && voice_wakeword_enabled();
#else
        const bool keyword = false;
#endif
        enum capture_mode mode = s_capture_mode;
        const uint32_t now_ms = voice_now_ms();
#ifdef VOICE_VOICE_FRAME_PROFILE
        if (vad_profile.frames != 0 &&
            (vad_profile.frames >= VAD_PROFILE_WINDOW_FRAMES || now_ms - vad_profile.start_ms >= VAD_PROFILE_WINDOW_MS))
            vad_profile_publish(&vad_profile, atomic_load_explicit(&s_vad_profile_queue, memory_order_relaxed));
#endif
        if (progress.active && (progress.id != frame->capture_id || progress.epoch != frame->epoch ||
                                !mic_capture_current(frame))) {
            log_capture_source(&progress, automatic.count, true);
            progress.active = false;
        }
        bool reset_listening = !recording && !releasing && frame->listening_epoch != listening_epoch;
#if CONFIG_VOICE_WAKEWORD_ENABLE
        /* Waking the display can select the current Voice page's foreground mode while RX stays active. */
        if (reset_listening && wake_keeps_preroll(wake_foreground_mode, listening_mode,
                                                frame->listening_epoch - listening_epoch, wake_armed_ms, now_ms) &&
            voice_wakeword_enabled()) {
            reset_listening = false;
            automatic.request_ms = 0;
            wake_foreground_mode = LOCAL_VOICE_LISTENING_OFF;
        }
#endif
        if (frame->epoch != peer_epoch || reset_listening) {
            clear_auto_audio(&automatic);
#if CONFIG_VOICE_WAKEWORD_ENABLE
            voice_wakeword_local_audio(NULL);
            wake_armed_ms = 0;
#endif
#if CONFIG_VOICE_LOCAL_VOICE_BARGE_IN
            voice_barge_observe(NULL, 0, now_ms);
            barge_requested_ms = 0;
#endif
            warmup = VAD_RX_WARMUP_FRAMES;
            consecutive_failures = 0;
        }
        peer_epoch = frame->epoch;
        if (!recording && !releasing) listening_epoch = frame->listening_epoch;
        if ((recording || releasing) && frame->capture_id != release_marker_capture && mic_capture_current(frame)) {
            begin_mic_capture_progress(&progress, frame, mode == CAPTURE_MANUAL ? NULL : &automatic);
        }

        bool auto_stopping = recording && mode != CAPTURE_MANUAL && auto_capture_should_stop(mode, now_ms);
        if (auto_stopping) {
            finish_auto_capture(frame, AUTO_STOP_CHECK_STATE);
            if (mode == CAPTURE_AUTO_WAITING && s_capture_mode == CAPTURE_AUTO) {
                mode = CAPTURE_AUTO;
                auto_stopping = auto_capture_should_stop(mode, now_ms);
            }
        }

        const bool monitoring = atomic_load(&s_monitor_enabled);
        const bool reading_now = !s_ota_suspended && !releasing && !auto_stopping &&
            (monitoring || keyword || (voice_link_up() && (recording || (vad_available && armed))));
        int rc = ESP_CODEC_DEV_OK;
        if (reading_now != reading) {
            rc = board_audio_set_capture_active(reading_now);
            if (rc == ESP_CODEC_DEV_OK) {
                reading = reading_now;
                if (reading) {
                    last_read_ms = 0;
                    read_gap_peak_ms = 0;
                    warmup = VAD_RX_WARMUP_FRAMES;
                    atomic_store_explicit(&s_mic_gap_ms, 0, memory_order_relaxed);
                } else {
                    atomic_store_explicit(&s_mic_mouth_frame, 0, memory_order_relaxed);
                }
            }
        }
        if (!reading_now) {
#if CONFIG_VOICE_LOCAL_VOICE_BARGE_IN
            voice_barge_observe(NULL, 0, now_ms);
#endif
#if CONFIG_VOICE_WAKEWORD_ENABLE
            voice_wakeword_local_audio(NULL);
            wake_armed_ms = 0;
#endif
            if (rc != ESP_CODEC_DEV_OK) {
                note_mic_error(rc);
                if (progress.active && mic_capture_current(frame)) ++progress.rx_state_errors;
            }
            consecutive_failures = 0;
            s_vad_listening = false;
            warmup = VAD_RX_WARMUP_FRAMES;
            if (releasing && frame->capture_id != release_marker_capture && voice_link_up() && mic_capture_current(frame)) {
                if (progress.drain_started_ms == 0) progress.drain_started_ms = now_ms;
                if (mode == CAPTURE_AUTO && !drain_auto_audio(&automatic, frame, &progress, now_ms)) {
                    vTaskDelay(pdMS_TO_TICKS(FRAME_MS));
                    continue;
                }
                const uint32_t dma_overflows = board_audio_rx_overflows() - s_capture_dma_start;
                frame->type = MIC_CAPTURE_END;
                frame->delivery = (capture_delivery_t){
                    .offered_frames = progress.id == frame->capture_id ? progress.offered_frames : 0,
                    .dma_overflows = (uint16_t)(dma_overflows > UINT16_MAX ? UINT16_MAX : dma_overflows),
                };
                if (xRingbufferSend(s_up_ring, frame, MIC_CONTROL_SIZE, 0) == pdTRUE) {
                    release_marker_capture = frame->capture_id;
                    log_capture_source(&progress, automatic.count, false);
                    progress.active = false;
                }
            }
            if (!auto_stopping) clear_auto_audio(&automatic);
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        const bool read_attempted = rc == ESP_CODEC_DEV_OK;
        if (read_attempted) {
            frame->wiener = (mic_wiener_frame_t){
                .gain_epoch = atomic_load_explicit(&s_wiener_gain_epoch, memory_order_acquire),
                .speaker_active_ms = atomic_load_explicit(&s_speaker_active_ms, memory_order_relaxed),
            };
#ifdef VOICE_VOICE_FRAME_PROFILE
            ++read_attempts;
            const bool profile_frames = atomic_load_explicit(&s_frame_profile_queue, memory_order_acquire) != NULL;
            const bool periodic = read_attempts % FRAME_PROFILE_STRIDE == 0 &&
                (profile_frames || atomic_load_explicit(&s_vad_profile_queue, memory_order_acquire) != NULL);
            // The TX worker can decide that a frame is late only after it finishes processing.
            const bool timed = profile_frames || periodic;
            frame->profile.sample = timed ? read_attempts : 0;
            frame->profile.periodic = periodic;
            frame->profile.vad_us = -1;
            frame->profile.pcm_vad_copy_us = 0;
            frame->profile.pcm_ring_copy_us = 0;
            frame->profile.pcm_path = FRAME_PCM_MANUAL;
            rc = board_audio_read_profiled(frame->pcm24, vad_mono, &frame->pcm_epoch,
                                            timed ? &frame->profile.input : NULL);
#else
            rc = board_audio_read(frame->pcm24, vad_mono, &frame->pcm_epoch);
#endif
        }
        if (!recording && s_talking && s_capture_mode != CAPTURE_MANUAL &&
            frame->epoch == s_capture_epoch && frame->listening_epoch == s_vad_capture_listening_epoch) {
            /* An onset can be sent while I2S is blocked, including a failed read. */
            frame->capture_id = s_capture_id;
            mode = s_capture_mode;
            recording = true;
            begin_mic_capture_progress(&progress, frame, &automatic);
        } else if (recording && rc == ESP_CODEC_DEV_OK) {
            /* A grant can also arrive while a WAITING capture is blocked in I2S. */
            mode = mic_capture_mode_after_read(frame, &progress, mode);
        }
        if (rc != ESP_CODEC_DEV_OK) {
            atomic_store_explicit(&s_mic_mouth_frame, 0, memory_order_relaxed);
#if CONFIG_VOICE_LOCAL_VOICE_BARGE_IN
            voice_barge_observe(NULL, 0, now_ms);
#endif
#if CONFIG_VOICE_WAKEWORD_ENABLE
            voice_wakeword_local_audio(NULL);
            wake_armed_ms = 0;
#endif
            note_mic_error(rc);
            if (progress.active && mic_capture_current(frame)) {
                if (read_attempted) ++progress.read_errors;
                else ++progress.rx_state_errors;
            }
            s_vad_listening = false;
            automatic.silent_frames = 0;
            if (progress.endpoint_speech_run < VAD_HOLD_SPEECH_FRAMES) progress.endpoint_speech_run = 0;
            if (!recording) clear_auto_audio(&automatic);
            if (consecutive_failures < MIC_READ_FAILURE_LIMIT) ++consecutive_failures;
            if (recording && mode != CAPTURE_MANUAL && consecutive_failures == MIC_READ_FAILURE_LIMIT) {
                finish_auto_capture(frame, AUTO_STOP_AUDIO_ERROR);
            }
            if (reading) {
                const int pause_rc = board_audio_set_capture_active(false);
                if (pause_rc == ESP_CODEC_DEV_OK) reading = false;
                else note_mic_error(pause_rc);
            }
            vTaskDelay(pdMS_TO_TICKS(FRAME_MS));
            continue;
        }
        consecutive_failures = 0;
        const int level = (monitoring || recording) ? update_mic_level(vad_mono) : -10000;
        const uint32_t read_ms = voice_now_ms();
        if (last_read_ms != 0 && read_ms - last_read_ms > read_gap_peak_ms) {
            read_gap_peak_ms = read_ms - last_read_ms;
            atomic_store_explicit(&s_mic_gap_ms, read_gap_peak_ms, memory_order_relaxed);
        }
        last_read_ms = read_ms;
        frame->sample_started_ms = read_ms - FRAME_MS;
        frame->wiener.context_valid = vad_speaker_quiet_at(read_ms) && wiener_context_current(&frame->wiener);
#if CONFIG_VOICE_LOCAL_VOICE_ECHO_REFERENCE
        if (!recording && pause_unsynchronized_idle_rx()) {
            /* The next idle read reopens RX with a known DMA origin. */
            reading = false;
            s_vad_listening = false;
            continue;
        }
#endif
        if (recording) {
#if CONFIG_VOICE_LOCAL_VOICE_BARGE_IN
            voice_barge_observe(NULL, 0, read_ms);
#endif
#if CONFIG_VOICE_WAKEWORD_ENABLE
            voice_wakeword_local_audio(NULL);
            wake_armed_ms = 0;
#endif
            s_vad_listening = false;
            if (!mic_capture_current(frame)) continue;
            ++progress.read_frames;
#if CONFIG_VOICE_LOCAL_VOICE_BARGE_IN
            /* Preserve native dual-mic PCM after the emitted speaker tail. */
            if (mode != CAPTURE_MANUAL && s_barge_capture &&
                (mode != CAPTURE_AUTO || !barge_tail_elapsed(read_ms))) {
                ++progress.guard_frames;
                continue;
            }
#endif
            const voice_mouth_pose_t mouth = voice_mouth_analyze(vad_mono, FRAME_SAMPLES);
            atomic_store_explicit(&s_mic_mouth_frame, mouth_frame_stamp(mouth, read_ms, frame->capture_id),
                                  memory_order_relaxed);
            if (mode == CAPTURE_MANUAL) {
#ifdef VOICE_VOICE_FRAME_PROFILE
                vad_profile_observe(&vad_profile, frame, vad_mono, read_ms, VAD_PROFILE_MANUAL, VAD_PROFILE_SKIPPED);
#endif
                clear_auto_audio(&automatic);
                queue_mic_audio(frame, &progress, MIC_DROP_IF_FULL);
                continue;
            }
            const bool speech = detect_capture_speech(automatic.detector, vad_mono, frame);
#ifdef VOICE_VOICE_FRAME_PROFILE
            vad_profile_observe(&vad_profile, frame, vad_mono, read_ms, VAD_PROFILE_AUTO,
                                speech ? VAD_PROFILE_SPEECH : VAD_PROFILE_QUIET);
#endif
            const bool clear_level = level >= VAD_FAST_LEVEL_CENTIDB && !s_barge_capture;
            submit_auto_capture_audio(&automatic, frame, &progress, mode, speech, clear_level);
            continue;
        }

        if (warmup > 0) warmup--;
        const uint32_t sampled_ms = voice_now_ms();
        const unsigned current_listening_epoch = atomic_load(&s_voice_listening_epoch);
        const local_voice_listening_mode_t current_listening_mode = atomic_load(&s_voice_listening_mode);
#if CONFIG_VOICE_WAKEWORD_ENABLE
        /* The UI can publish the foreground state during a blocked I2S read. */
        if (frame->epoch == s_capture_epoch && wake_keeps_preroll(wake_foreground_mode, current_listening_mode,
                current_listening_epoch - frame->listening_epoch, wake_armed_ms, sampled_ms) &&
            voice_wakeword_enabled()) {
            frame->listening_epoch = current_listening_epoch;
            listening_epoch = current_listening_epoch;
            automatic.request_ms = 0;
            keyword = false;
            wake_foreground_mode = LOCAL_VOICE_LISTENING_OFF;
        }
#endif
        const bool listen_surface = armed && warmup == 0 &&
            frame->listening_epoch == current_listening_epoch && frame->epoch == s_capture_epoch &&
            current_listening_mode != LOCAL_VOICE_LISTENING_OFF;
        const bool waiting_for_reply = assistant_waiting(sampled_ms);
        const bool listen = !waiting_for_reply && vad_available && listen_surface && voice_link_up();
        const bool quiet = !waiting_for_reply && (listen || keyword) && vad_speaker_quiet();
        const bool can_buffer = listen && quiet;
        const bool host_ready = vad_host_ready(sampled_ms);
        s_vad_listening = can_buffer && host_ready;
#if CONFIG_VOICE_LOCAL_VOICE_BARGE_IN
        uint32_t capture_ended_us = 0;
        const bool qualifying_playback = listen && !can_buffer && local_voice_speaking() &&
            voice_settings_ui_voice_active() && board_audio_capture_ended_at(&capture_ended_us);
        if (voice_barge_observe(qualifying_playback ? vad_mono : NULL, capture_ended_us, sampled_ms) &&
            (barge_requested_ms == 0 || sampled_ms - barge_requested_ms >= VAD_START_QUEUE_MS)) {
            frame->type = MIC_AUTO_START;
            frame->onset.queued_ms = sampled_ms;
            frame->onset.buffered_frames = 0;
            frame->onset.held_ms = 0;
            frame->onset.voiced_to_onset_ms = UINT16_MAX;
            frame->onset.queue_full = 0;
            frame->onset.barge_in = true;
            if (xRingbufferSend(s_up_ring, frame, MIC_CONTROL_SIZE, 0) == pdTRUE) {
                barge_requested_ms = sampled_ms;
                ESP_LOGI(TAG, "readback interruption detected by matched AEC");
            }
        }
#endif
#if CONFIG_VOICE_WAKEWORD_ENABLE
        if (keyword && (wake_armed_ms == 0 || sampled_ms - wake_armed_ms >= CONFIG_VOICE_WAKEWORD_START_TIMEOUT_MS)) {
            clear_auto_audio(&automatic);
            wake_armed_ms = 0;
            if (voice_wakeword_local_audio(listen_surface && quiet ? vad_mono : NULL)) {
                voice_wakeword_local_audio(NULL);
                wake_armed_ms = sampled_ms;
                const bool was_asleep = voice_state_asleep();
                wake_foreground_mode = was_asleep ? desired_listening_mode(false) : LOCAL_VOICE_LISTENING_OFF;
                voice_state_set_asleep(false);
                ESP_LOGI(TAG, "local wake word heard: screen_was_asleep=%d pc_connected=%d",
                         was_asleep, voice_link_up());
            }
            continue;
        }
#endif
        if (!can_buffer) {
#ifdef VOICE_VOICE_FRAME_PROFILE
            if (listen)
                vad_profile_observe(&vad_profile, frame, vad_mono, sampled_ms, VAD_PROFILE_IDLE, VAD_PROFILE_SKIPPED);
#endif
#if CONFIG_VOICE_WAKEWORD_ENABLE
            voice_wakeword_local_audio(NULL);
            if (!listen_surface || !quiet) wake_armed_ms = 0;
#endif
            if (!s_talking) clear_auto_audio(&automatic);
            continue;
        }
        const bool start_requested = automatic.request_ms != 0 && sampled_ms - automatic.request_ms < VAD_START_QUEUE_MS;
        if (!start_requested && automatic.onset_ms != 0 && sampled_ms - automatic.onset_ms >= VAD_ONSET_HOLD_MS) {
#ifdef VOICE_VOICE_FRAME_PROFILE
            ESP_LOGI(TAG, "VAD onset expired: reason=%s held_ms=%u buffered=%u queue_full=%u",
                     host_ready ? "start_unavailable" : "host_not_ready",
                     (unsigned)(sampled_ms - automatic.onset_ms), automatic.count, automatic.start_queue_full);
#endif
            automatic.onset_ms = 0;
            automatic.voiced_frames = 0;
            automatic.start_queue_full = 0;
            automatic.onset_overwritten_frames = 0;
        }
        const bool speech = detect_capture_speech(automatic.detector, vad_mono, frame);
#ifdef VOICE_VOICE_FRAME_PROFILE
        const bool had_onset = automatic.onset_ms != 0;
#endif
        if (automatic.onset_ms == 0 && speech && automatic.voiced_frames == 0) {
            automatic.first_voiced_ms = sampled_ms;
            guard_wiener_onset(&automatic);
        }
        if (automatic.voiced_frames < VAD_HOLD_SPEECH_FRAMES)
            automatic.voiced_frames = speech ? automatic.voiced_frames + 1 : 0;
        if (automatic.onset_ms == 0 && automatic.voiced_frames >= VAD_ONSET_FRAMES)
            automatic.onset_ms = sampled_ms;
#ifdef VOICE_VOICE_FRAME_PROFILE
        vad_profile_window_t *window = vad_profile_observe(&vad_profile, frame, vad_mono, sampled_ms, VAD_PROFILE_IDLE,
                                                           speech ? VAD_PROFILE_SPEECH : VAD_PROFILE_QUIET);
        if (window != NULL) {
            window->onsets += !had_onset && automatic.onset_ms != 0;
            window->host_wait += automatic.onset_ms != 0 && !host_ready;
            if (!had_onset && automatic.voiced_frames > window->max_run)
                window->max_run = automatic.voiced_frames;
        }
#endif
        if (automatic.quiet_gain_epoch != frame->wiener.gain_epoch) {
            automatic.quiet_gain_epoch = frame->wiener.gain_epoch;
            automatic.silent_frames = 0;
        } else if (speech || !frame->wiener.context_valid) {
            automatic.silent_frames = 0;
        } else if (automatic.silent_frames < WIENER_QUIET_LEARN_FRAMES) {
            ++automatic.silent_frames;
        }
        /* Keep a detected onset through brief host busy periods. */
        const bool keep_onset = automatic.onset_ms != 0 || start_requested;
        frame->wiener.learn_noise = !keep_onset && automatic.silent_frames >= WIENER_QUIET_LEARN_FRAMES;
        const unsigned overwritten = buffer_auto_audio(&automatic, frame,
                                                        keep_onset ? VAD_BUFFER_FRAMES : VAD_PREROLL_FRAMES);
        if (keep_onset) automatic.onset_overwritten_frames += overwritten;
        if (host_ready && automatic.onset_ms != 0 && !start_requested) {
            frame->type = MIC_AUTO_START;
            frame->onset.queued_ms = sampled_ms;
            frame->onset.buffered_frames = automatic.count;
            frame->onset.held_ms = (uint16_t)(sampled_ms - automatic.onset_ms);
            frame->onset.voiced_to_onset_ms = (uint16_t)(automatic.onset_ms - automatic.first_voiced_ms);
            frame->onset.queue_full = (uint16_t)automatic.start_queue_full;
            frame->onset.barge_in = false;
            if (xRingbufferSend(s_up_ring, frame, MIC_CONTROL_SIZE, 0) == pdTRUE) automatic.request_ms = sampled_ms;
            else ++automatic.start_queue_full;
        }
    }
}

static void send_auto_start(const mic_frame_t *frame)
{
    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    const uint32_t now_ms = voice_now_ms();
    const bool barge_in = frame->onset.barge_in;
    const bool authorized = barge_in ? voice_settings_ui_voice_active() && local_voice_speaking() :
        vad_host_ready(now_ms) && vad_speaker_quiet();
    const local_voice_listening_mode_t listening_mode = atomic_load(&s_voice_listening_mode);
    if (authorized && !assistant_waiting(now_ms) && !s_ota_suspended && !s_capture_stopping &&
        listening_mode != LOCAL_VOICE_LISTENING_OFF &&
        frame->listening_epoch == s_voice_listening_epoch && frame->epoch == s_capture_epoch &&
        frame->capture_id == s_capture_id && !s_talking && !s_release_pending && voice_link_up() &&
        now_ms - (frame->sample_started_ms + FRAME_MS) < VAD_START_QUEUE_MS) {
        const enum capture_transport transport = current_transport();
        const bool wifi = is_wifi_transport(transport);
        // Wi-Fi also publishes this state on every backend ping and on toggle.
        if ((wifi || send_tts_state()) && listening_mode == local_voice_desired_listening_mode()) {
            const local_voice_assistant_provider_t assistant = auto_assistant();
            const char *command = auto_start_command(assistant, barge_in);
            const bool tagged = s_peer_capture_ids;
            const bool pcm16 = peer_requests_pcm16(transport, tagged);
            const uint32_t send_started_ms = voice_now_ms();
            const bool queued = send_vad_capture_control(command, frame->capture_id + 1, tagged, pcm16);
            // Keep the onset for an early retry after a failed local Wi-Fi send.
            if (queued || (wifi && wifi_voice_link_up())) {
                s_vad_started_ms = voice_now_ms();
                s_vad_start_retry_ms = s_vad_started_ms + vad_start_retry_interval_ms();
                s_vad_start_attempts = 1;
                s_vad_capture_listening_epoch = frame->listening_epoch;
                start_capture_locked(CAPTURE_AUTO_WAITING, assistant, barge_in, tagged, transport, pcm16);
                ESP_LOGI(TAG, "-> %s: transport=%s id=%u buffered_ms=%u held_ms=%u grant_timeout_ms=%u "
                              "queued=%d voiced_to_onset_ms=%d start_queue_full=%u "
                              "control_queue_ms=%u control_send_ms=%u",
                         command, capture_transport_name(transport), (unsigned)s_capture_id,
                         (unsigned)frame->onset.buffered_frames * FRAME_MS,
                         (unsigned)frame->onset.held_ms, (unsigned)vad_grant_timeout_ms(), queued,
                         barge_in ? -1 : (int)frame->onset.voiced_to_onset_ms, (unsigned)frame->onset.queue_full,
                         (unsigned)(send_started_ms - frame->onset.queued_ms),
                         (unsigned)(s_vad_started_ms - send_started_ms));
            }
        }
    }
    xSemaphoreGive(s_capture_lock);
}

static void retry_vad_capture_start(void)
{
    if (!s_talking || s_capture_mode != CAPTURE_AUTO_WAITING) return;
    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    const uint32_t now_ms = voice_now_ms();
    if (s_talking && s_capture_mode == CAPTURE_AUTO_WAITING && voice_link_up() &&
        atomic_load(&s_capture_transport) == (int)current_transport() &&
        !auto_capture_should_stop(CAPTURE_AUTO_WAITING, now_ms) &&
        (int32_t)(now_ms - s_vad_start_retry_ms) >= 0) {
        s_vad_start_retry_ms = now_ms + vad_start_retry_interval_ms();
        ++s_vad_start_attempts;
        const unsigned id = s_capture_id;
        const char *command = auto_start_command(s_capture_assistant, s_barge_capture);
        const bool queued = send_vad_capture_control(command, id, s_capture_tagged, s_capture_pcm16);
        ESP_LOGI(TAG, "VAD start retry: id=%u attempt=%u wait_ms=%u queued=%d", id,
                 s_vad_start_attempts, (unsigned)(now_ms - s_vad_started_ms), queued);
    }
    xSemaphoreGive(s_capture_lock);
}

typedef struct {
    unsigned seq;
    unsigned work_us;
    unsigned queue_us;
    unsigned wiener_us;
    unsigned conversion_us;
    unsigned lock_us;
    unsigned encode_us;
    int post_encode_us;
} capture_slow_frame_t;

typedef struct {
    unsigned encode_attempts;
    unsigned sent;
    unsigned encode_errors;
    unsigned send_errors;
    unsigned tx_lock_timeouts;
    unsigned stale_send_dropped;
    unsigned first_send_ms;
    unsigned last_send_ms;
    unsigned first_sent_sample_ms;
    unsigned first_live_send_ms;
    unsigned first_live_age_ms;
    uint64_t opus_resample_total_us;
    unsigned opus_resample_peak_us;
    unsigned opus_weak_link_frames;
    unsigned wiener_applied;
    unsigned wiener_peak_us;
    unsigned wiener_pressure_frames;
    unsigned wiener_estimate_deferred_frames;
    unsigned wiener_learnable_frames;
    unsigned wiener_estimate_updates;
    unsigned wiener_guarded_frames;
    unsigned wiener_transition_frames;
    unsigned wiener_background_resets;
    unsigned wiener_context_resets;
    unsigned wiener_discontinuities;
    unsigned wiener_active_peak_us;
    bool wiener_estimate_reused;
    unsigned wiener_guard_counts[STEREO_WIENER_GUARD_COUNT];
    unsigned wiener_learning_guard_counts[STEREO_WIENER_GUARD_COUNT];
    unsigned queue_late_frames;
    unsigned late_frames;
    capture_slow_frame_t slowest;
    unsigned pcm16_parts_sent;
#ifdef VOICE_VOICE_FRAME_PROFILE
    unsigned wiener_level_frames;
    uint64_t wiener_input_energy[BOARD_AUDIO_CAPTURE_CHANNELS];
    uint64_t wiener_output_energy[BOARD_AUDIO_CAPTURE_CHANNELS];
    unsigned wiener_high_level_frames;
    uint64_t wiener_high_level_energy[BOARD_AUDIO_CAPTURE_CHANNELS];
#endif
} capture_tx_stats_t;

static void log_capture_wiener(enum capture_transport transport, unsigned capture_id,
                               const capture_tx_stats_t *stats)
{
    const unsigned *guards = stats->wiener_guard_counts;
    const unsigned *learning_guards = stats->wiener_learning_guard_counts;
    const char *levels = "";
    const char *high_levels = "";
#ifdef VOICE_VOICE_FRAME_PROFILE
    char fields[152];
    char high_fields[112];
    if (stats->wiener_level_frames != 0) {
        const unsigned samples = stats->wiener_level_frames * BOARD_AUDIO_CAPTURE_SAMPLES;
        const uint64_t input = stats->wiener_input_energy[0] + stats->wiener_input_energy[1];
        const uint64_t output = stats->wiener_output_energy[0] + stats->wiener_output_energy[1];
        const double input_dbfs = pcm_rms_dbfs(input, samples * BOARD_AUDIO_CAPTURE_CHANNELS, 8388608.0);
        const double output_dbfs = pcm_rms_dbfs(output, samples * BOARD_AUDIO_CAPTURE_CHANNELS, 8388608.0);
        snprintf(fields, sizeof(fields),
                 " measured_frames=%u input_dbfs=%.2f output_dbfs=%.2f attenuation_db=%.2f",
                 stats->wiener_level_frames, input_dbfs, output_dbfs, input_dbfs - output_dbfs);
        levels = fields;
    }
    if (stats->wiener_high_level_frames != 0) {
        const unsigned samples = stats->wiener_high_level_frames * BOARD_AUDIO_CAPTURE_SAMPLES;
        snprintf(high_fields, sizeof(high_fields),
                 " high_level_sampled_frames=%u high_level_left_dbfs=%.2f high_level_right_dbfs=%.2f",
                 stats->wiener_high_level_frames,
                 pcm_rms_dbfs(stats->wiener_high_level_energy[0], samples, 8388608.0),
                 pcm_rms_dbfs(stats->wiener_high_level_energy[1], samples, 8388608.0));
        high_levels = high_fields;
    }
#endif
    ESP_LOGI(TAG, "capture wiener: transport=%s id=%u applied=%u peak_us=%u "
             "pressure_frames=%u estimate_deferred_frames=%u learnable=%u estimate_updates=%u estimate_reused=%d "
             "guarded=%u transition=%u background_resets=%u context_resets=%u discontinuities=%u active_peak_us=%u "
             "low_level=%u high_level=%u imbalance=%u crest=%u group_energy=%u coherence=%u clipped=%u "
             "learn_low_level=%u learn_high_level=%u learn_imbalance=%u learn_crest=%u "
             "learn_group_energy=%u learn_coherence=%u learn_clipped=%u%s%s",
             capture_transport_name(transport), capture_id, stats->wiener_applied, stats->wiener_peak_us,
             stats->wiener_pressure_frames, stats->wiener_estimate_deferred_frames, stats->wiener_learnable_frames,
             stats->wiener_estimate_updates, stats->wiener_estimate_reused,
             stats->wiener_guarded_frames, stats->wiener_transition_frames, stats->wiener_background_resets,
             stats->wiener_context_resets, stats->wiener_discontinuities, stats->wiener_active_peak_us,
             guards[STEREO_WIENER_GUARD_LOW_LEVEL], guards[STEREO_WIENER_GUARD_HIGH_LEVEL],
             guards[STEREO_WIENER_GUARD_IMBALANCE], guards[STEREO_WIENER_GUARD_CREST],
             guards[STEREO_WIENER_GUARD_GROUP_ENERGY], guards[STEREO_WIENER_GUARD_COHERENCE],
             guards[STEREO_WIENER_GUARD_CLIPPED],
             learning_guards[STEREO_WIENER_GUARD_LOW_LEVEL], learning_guards[STEREO_WIENER_GUARD_HIGH_LEVEL],
             learning_guards[STEREO_WIENER_GUARD_IMBALANCE], learning_guards[STEREO_WIENER_GUARD_CREST],
             learning_guards[STEREO_WIENER_GUARD_GROUP_ENERGY], learning_guards[STEREO_WIENER_GUARD_COHERENCE],
             learning_guards[STEREO_WIENER_GUARD_CLIPPED], levels, high_levels);
}

static void cache_indexed_audio(const uint8_t *packet, uint16_t size, const mic_frame_t *frame)
{
    if (s_wifi_repair_cache == NULL || !s_capture_report || !mic_capture_current(frame) ||
        !is_wifi_transport(atomic_load(&s_capture_transport)) ||
        xSemaphoreTake(s_wifi_repair_lock, 0) != pdTRUE) return;

    wifi_repair_frame_t *slot = &s_wifi_repair_cache[frame->audio_sequence % WIFI_REPAIR_CACHE_FRAMES];
    slot->capture_id = frame->capture_id;
    slot->epoch = frame->epoch;
    slot->sequence = frame->audio_sequence;
    slot->size = size;
    slot->attempts = 0;
    memcpy(slot->packet, packet, size);
    voice_frame_add_flags(slot->packet, AUDIO_REPLAY_FLAG);
    xSemaphoreGive(s_wifi_repair_lock);
}

static uint16_t write_uplink_header(uint8_t *packet, uint16_t length, const mic_frame_t *frame,
                                    bool tagged, uint8_t flags)
{
    // This stream runs the board Wiener, including its adaptive protection for speech.
    flags |= CAPTURE_DELIVERY_FLAG | VOICE_AUDIO_UP_FILTERED_STEREO_FLAG;
    if (tagged) {
        flags |= VOICE_CAPTURE_ID_FLAG;
        voice_capture_write_id(packet + VOICE_FRAME_HEADER_BYTES, frame->capture_id);
        length += VOICE_CAPTURE_ID_BYTES;
    }
    uint32_t ts = voice_now_ms();
    if (frame->audio_sequence == 0 && frame->grant_age_ms != UINT16_MAX) {
        flags |= VAD_GRANT_AGE_FLAG;
        ts = frame->grant_age_ms;
    }
    voice_frame_write_header(packet, VOICE_FRAME_AUDIO_UP, flags, frame->audio_sequence, length, ts);
    return VOICE_FRAME_HEADER_BYTES + length;
}

static void archive_uplink_packet(const mic_frame_t *frame, const uint8_t *packet, size_t size)
{
    if (s_archive_buffer == NULL || !atomic_load(&s_peer_archive) || !s_capture_report ||
        !s_capture_tagged || atomic_load(&s_capture_transport) != CAPTURE_TRANSPORT_QUIC) return;
    if (xSemaphoreTake(s_archive_lock, 0) != pdTRUE) return;
    if (mic_capture_current(frame)) {
        if (frame->audio_sequence == 0) {
            s_archive.id = frame->capture_id;
            s_archive.epoch = frame->epoch;
            s_archive.bytes = WIFI_ARCHIVE_HEADER_BYTES;
            s_archive.frames = 0;
            s_archive.sealed_ms = 0;
        }
        if (s_archive.id == frame->capture_id && s_archive.epoch == frame->epoch && s_archive.sealed_ms == 0 &&
            s_archive.bytes != 0) {
            if (s_archive.frames != frame->audio_sequence || s_archive.frames == VOICE_QUIC_ARCHIVE_MAX_FRAMES ||
                size > UINT16_MAX || size > VOICE_QUIC_ARCHIVE_MAX_BYTES - s_archive.bytes - WIFI_ARCHIVE_TAIL_BYTES) {
                s_archive.bytes = 0; // Never advertise a truncated or non-contiguous archive.
            } else {
                memcpy(s_archive_buffer + s_archive.bytes, packet, size);
                s_archive_frame_sizes[s_archive.frames] = (uint16_t)size;
                s_archive.bytes += size;
                ++s_archive.frames;
            }
        }
    }
    xSemaphoreGive(s_archive_lock);
}

static size_t write_archive_control(uint8_t *frame, const char *command, size_t length)
{
    voice_frame_write_header(frame, VOICE_FRAME_CONTROL, 0, 0, (uint16_t)length, 0);
    memcpy(frame + VOICE_FRAME_HEADER_BYTES, command, length);
    return VOICE_FRAME_HEADER_BYTES + length;
}

static void seal_uplink_archive(const mic_frame_t *frame)
{
    if (s_archive_buffer == NULL || !atomic_load(&s_peer_archive)) return;
    xSemaphoreTake(s_archive_lock, portMAX_DELAY);
    if (s_archive.id == frame->capture_id && s_archive.epoch == frame->epoch &&
        s_archive.bytes > WIFI_ARCHIVE_HEADER_BYTES && s_archive.sealed_ms == 0 &&
        s_archive.frames == frame->delivery.offered_frames) {
        char begin[WIFI_ARCHIVE_HEADER_BYTES - VOICE_FRAME_HEADER_BYTES + 1];
        char end[WIFI_ARCHIVE_TAIL_BYTES - VOICE_FRAME_HEADER_BYTES + 1];
        const int begin_size = snprintf(begin, sizeof(begin), VOICE_QUIC_ARCHIVE_BEGIN "%010u:%04u",
                                        (unsigned)frame->capture_id, s_archive.frames);
        const int end_size = snprintf(end, sizeof(end), VOICE_QUIC_ARCHIVE_END "%010u", (unsigned)frame->capture_id);
        if (begin_size == (int)sizeof(begin) - 1 && end_size == (int)sizeof(end) - 1) {
            write_archive_control(s_archive_buffer, begin, (size_t)begin_size);
            s_archive.bytes += write_archive_control(s_archive_buffer + s_archive.bytes, end, (size_t)end_size);
            s_archive.sealed_ms = voice_now_ms();
        }
    }
    xSemaphoreGive(s_archive_lock);
}

static esp_err_t send_uplink_frame(uint8_t *packet, uint16_t length, const mic_frame_t *frame, bool tagged)
{
    const uint16_t size = write_uplink_header(packet, length, frame, tagged, 0);
    // Cache before taking the transmit lock so locally backpressured packets are also repairable.
    cache_indexed_audio(packet, size, frame);
    archive_uplink_packet(frame, packet, size);
    return send_indexed_audio(packet, size, frame);
}

static esp_err_t send_pcm16_uplink(uint8_t *packet, const mic_frame_t *frame, unsigned *parts_sent)
{
    if (!wifi_voice_link_up()) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_tx_lock, 0) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t result = ESP_ERR_INVALID_STATE;
    if (mic_capture_current(frame) && s_capture_pcm16 && current_transport() == CAPTURE_TRANSPORT_QUIC) {
        const uint16_t size = write_uplink_header(packet, VOICE_PCM16_UP_PART_INDEX_BYTES +
                                                  VOICE_PCM16_UP_PART_BYTES, frame, true,
                                                  VOICE_AUDIO_UP_PCM16_FLAG);
        uint8_t *part_index = packet + VOICE_FRAME_HEADER_BYTES + VOICE_CAPTURE_ID_BYTES;
        const uint8_t *pcm = (const uint8_t *)s_opus_pcm;
        for (unsigned part = 0; part < VOICE_PCM16_UP_PARTS; ++part) {
            *part_index = (uint8_t)part;
            memcpy(part_index + VOICE_PCM16_UP_PART_INDEX_BYTES,
                   pcm + part * VOICE_PCM16_UP_PART_BYTES, VOICE_PCM16_UP_PART_BYTES);
            result = send_wire_locked(packet, size, CAPTURE_TRANSPORT_QUIC);
            if (result != ESP_OK) break;
            ++*parts_sent;
        }
    }
    xSemaphoreGive(s_tx_lock);
    return result;
}

static bool wiener_queue_pressured(bool pressured, uint32_t wait_us)
{
    /* One frame of debt starts deferral. Leave half a frame of headroom to resume. */
    const uint32_t frame_us = FRAME_MS * 1000;
    return pressured ? wait_us > frame_us / 2 : wait_us >= frame_us;
}

/* I2S supplies one 20 ms frame at a time. Wake on the queue to avoid adding
 * a second clock that can miss a frame while filtering or encoding. */
static void *tx_task(void *arg)
{
    if (!wait_for_audio_startup(arg)) return NULL;
#ifdef VOICE_VOICE_TASK_PROFILE
    atomic_store(&s_profile_tasks[PROFILE_OPUS_TX], xTaskGetCurrentTaskHandle());
#endif
    static uint8_t packet[PCM16_UP_PACKET_BYTES];
    uint8_t *const opus_payload = packet + VOICE_FRAME_HEADER_BYTES + VOICE_CAPTURE_ID_BYTES;
    unsigned capture_id = 0;
    uint32_t queue_peak_us = 0;
    unsigned encode_peak_us = 0;
    unsigned lock_peak_us = 0;
    unsigned packet_peak = 0;
    unsigned work_peak_us = 0;
    capture_tx_stats_t capture_tx = {0};
    bool wiener_pressure = false;
    bool wiener_has_observations = false;
    uint32_t wiener_learned_ms = 0;
    mic_wiener_frame_t last_wiener_context = {0};
    bool weak_link_opus = false;
    uint32_t last_pcm_epoch = 0;
    unsigned last_capture_epoch = 0;
    uint16_t next_sequence = 0;

    while (1) {
        size_t size = 0;
        mic_frame_t *frame = xRingbufferReceive(s_up_ring, &size, portMAX_DELAY);
        if (frame == NULL) {
            continue;
        }
        if (size < MIC_CONTROL_SIZE || size !=
            (frame->type == MIC_AUTO_START || frame->type == MIC_CAPTURE_END ? MIC_CONTROL_SIZE : sizeof(*frame))) {
            vRingbufferReturnItem(s_up_ring, frame);
            continue;
        }
        if (frame->type == MIC_AUTO_START) {
            send_auto_start(frame);
            vRingbufferReturnItem(s_up_ring, frame);
            continue;
        }
        if (!mic_capture_current(frame)) {
#ifdef VOICE_VOICE_FRAME_PROFILE
            frame_profile_discard(frame, size);
#endif
            vRingbufferReturnItem(s_up_ring, frame);
            continue;
        }

        if (frame->type == MIC_CAPTURE_END) {
            xSemaphoreTake(s_capture_lock, portMAX_DELAY);
            const bool release = s_release_pending && mic_capture_current(frame);
            const bool pcm16 = s_capture_pcm16;
            const enum capture_transport transport = atomic_load(&s_capture_transport);
            const bool automatic = s_capture_mode != CAPTURE_MANUAL;
            const enum capture_end_reason reason = s_capture_end_reason;
            const uint32_t grant_ms = atomic_load(&s_vad_grant_ms);
            const uint32_t first_ack_ms = s_vad_first_audio_ack_ms;
            if (release) {
                seal_uplink_archive(frame);
                s_release_ready = true;
                s_release_delivery_sent = false;
                s_release_delivery = frame->delivery;
                s_release_retry_ms = 0;
                if (s_capture_mode == CAPTURE_MANUAL) {
                    atomic_store_explicit(&s_pending_beep, SPEAKER_BEEP_END, memory_order_relaxed);
                }
                send_capture_release_locked(esp_timer_get_time() / 1000);
            }
            xSemaphoreGive(s_capture_lock);
            if (release) {
                const bool have_stats = capture_id == frame->capture_id;
                const capture_tx_stats_t stats = have_stats ? capture_tx : (capture_tx_stats_t){0};
                const bool zero_frame_vad = automatic && stats.sent == 0;
                const bool incomplete = (uint16_t)stats.sent != frame->delivery.offered_frames;
                ESP_LOG_LEVEL(zero_frame_vad || incomplete ? ESP_LOG_WARN : ESP_LOG_INFO, TAG,
                              "capture uplink: transport=%s id=%u codec=%s offered=%u encoded=%u sent=%u "
                              "pcm16_parts_sent=%u encode_err=%u send_err=%u "
                              "tx_lock_timeout=%u stale_send_drop=%u dma_ovf=%u end_reason=%s zero_frame_vad=%d "
                              "first_send_ms=%u last_send_ms=%u first_ack=%d first_ack_ms=%u "
                              "first_frame_age_at_grant_ms=%u first_live_send_ms=%d first_live_age_ms=%d "
                              "opus_input_hz=%u opus_resample_frames=%u opus_resample_total_us=%llu opus_resample_peak_us=%u "
                               "opus_weak_link_frames=%u queue_peak_us=%u queue_late_frames=%u "
                               "work_peak_us=%u work_late_frames=%u",
                              capture_transport_name(transport), frame->capture_id, pcm16 ? "pcm16" : "opus",
                              (unsigned)frame->delivery.offered_frames, stats.encode_attempts - stats.encode_errors,
                              stats.sent, stats.pcm16_parts_sent, stats.encode_errors, stats.send_errors,
                              stats.tx_lock_timeouts, stats.stale_send_dropped, (unsigned)frame->delivery.dma_overflows,
                              capture_end_reason_name(reason), zero_frame_vad,
                              stats.sent != 0 && grant_ms != 0 ? (unsigned)(stats.first_send_ms - grant_ms) : 0,
                              stats.sent != 0 && grant_ms != 0 ? (unsigned)(stats.last_send_ms - grant_ms) : 0,
                              first_ack_ms != 0, first_ack_ms != 0 && grant_ms != 0 ? (unsigned)(first_ack_ms - grant_ms) : 0,
                               stats.sent != 0 && grant_ms != 0 && (int32_t)(grant_ms - stats.first_sent_sample_ms) > 0 ?
                                   (unsigned)(grant_ms - stats.first_sent_sample_ms) : 0,
                               stats.first_live_send_ms != 0 && grant_ms != 0 ? (int)(stats.first_live_send_ms - grant_ms) : -1,
                               stats.first_live_send_ms != 0 ? (int)stats.first_live_age_ms : -1,
                               pcm16 ? 0u : (unsigned)OPUS_UP_RATE, stats.encode_attempts,
                               (unsigned long long)stats.opus_resample_total_us, stats.opus_resample_peak_us,
                                stats.opus_weak_link_frames, have_stats ? queue_peak_us : 0,
                                stats.queue_late_frames, have_stats ? work_peak_us : 0, stats.late_frames);
                log_capture_wiener(transport, frame->capture_id, &stats);
                if (stats.late_frames != 0) {
                    const capture_slow_frame_t *slow = &stats.slowest;
                    ESP_LOGI(TAG, "capture slow: transport=%s id=%u count=%u seq=%u work_us=%u queue_us=%u "
                             "wiener_us=%u conversion_us=%u lock_us=%u encode_us=%u post_encode_us=%d",
                             capture_transport_name(transport), frame->capture_id, stats.late_frames, slow->seq,
                             slow->work_us, slow->queue_us, slow->wiener_us, slow->conversion_us,
                             slow->lock_us, slow->encode_us, slow->post_encode_us);
                }
            }
            vRingbufferReturnItem(s_up_ring, frame);
            continue;
        }

        atomic_store_explicit(&s_uplink_in_flight, true, memory_order_relaxed);
        const bool pcm16 = s_capture_pcm16;
        const bool new_capture = frame->capture_id != capture_id;
        if (new_capture) {
            capture_id = frame->capture_id;
            queue_peak_us = 0;
            encode_peak_us = 0;
            lock_peak_us = 0;
            packet_peak = 0;
            work_peak_us = 0;
            capture_tx = (capture_tx_stats_t){0};
            wiener_pressure = false;
            atomic_store_explicit(&s_up_packet_peak, 0, memory_order_relaxed);
        }
        const int64_t work_started = esp_timer_get_time();
        const uint32_t wait_us = (uint32_t)work_started - frame->queued_us;
        if (wait_us > queue_peak_us) queue_peak_us = wait_us;
        capture_tx.queue_late_frames += wait_us > FRAME_MS * 1000u;
        atomic_store_explicit(&s_up_queue_peak_us, queue_peak_us, memory_order_relaxed);

        const bool input_epoch_changed = last_capture_epoch != frame->epoch || last_pcm_epoch != frame->pcm_epoch;
        const bool discontinuity = new_capture || input_epoch_changed || next_sequence != frame->audio_sequence;
        if (discontinuity) {
            capture_tx.wiener_discontinuities += !new_capture;
            memset(&s_opus_decimator, 0, sizeof(s_opus_decimator));
        }
        last_capture_epoch = frame->epoch;
        last_pcm_epoch = frame->pcm_epoch;
        next_sequence = (uint16_t)(frame->audio_sequence + 1);
        wiener_pressure = wiener_queue_pressured(wiener_pressure, wait_us);
#ifdef VOICE_VOICE_FRAME_PROFILE
        board_audio_input_levels_t before_wiener = {0};
        const bool measure_levels = frame->profile.periodic;
        if (measure_levels)
            board_audio_measure_pcm24(frame->pcm24, BOARD_AUDIO_CAPTURE_SAMPLES, &before_wiener);
#endif
#ifdef VOICE_AUDIO_SWITCH_PROFILE
        // The late-frame decision happens after the sampled spans have finished.
        const bool trace_frame = frame->profile.sample != 0;
        voice_switch_profile_sample_t wiener_trace = {0};
        voice_switch_profile_sample_t fir_trace = {0};
        voice_switch_profile_sample_t encode_trace = {0};
        if (trace_frame) voice_switch_profile_begin();
#endif
        const int64_t wiener_started = esp_timer_get_time();
        const bool context_valid = frame->wiener.context_valid && wiener_context_current(&frame->wiener);
        const bool context_changed = context_valid != last_wiener_context.context_valid ||
            (context_valid && (frame->wiener.gain_epoch != last_wiener_context.gain_epoch ||
                              frame->wiener.speaker_active_ms != last_wiener_context.speaker_active_ms));
        const bool stale_estimate = new_capture && (!wiener_has_observations ||
            (uint32_t)(wiener_started / 1000) - wiener_learned_ms > WIENER_REUSE_MAX_MS);
        if (input_epoch_changed || context_changed || stale_estimate) {
            capture_tx.wiener_context_resets += wiener_has_observations;
            stereo_wiener_48k_reset(s_uplink_wiener);
            wiener_has_observations = false;
        } else if (discontinuity) {
            stereo_wiener_48k_reset_history(s_uplink_wiener);
            if (new_capture) capture_tx.wiener_estimate_reused = wiener_has_observations;
        }
        last_wiener_context = frame->wiener;
        last_wiener_context.context_valid = context_valid;
        const bool learn_noise = context_valid && frame->wiener.learn_noise;
        const stereo_wiener_48k_result_t wiener =
            stereo_wiener_48k_process(s_uplink_wiener, frame->pcm24, learn_noise, wiener_pressure);
        const unsigned wiener_us = (unsigned)(esp_timer_get_time() - wiener_started);
#ifdef VOICE_AUDIO_SWITCH_PROFILE
        if (trace_frame) wiener_trace = voice_switch_profile_end();
#endif
        capture_tx.wiener_applied += wiener.applied;
        capture_tx.wiener_pressure_frames += wiener_pressure;
        capture_tx.wiener_learnable_frames += learn_noise;
        capture_tx.wiener_estimate_deferred_frames += wiener.estimate == STEREO_WIENER_ESTIMATE_DEFERRED;
        capture_tx.wiener_estimate_updates += wiener.estimate == STEREO_WIENER_ESTIMATE_UPDATED;
        capture_tx.wiener_guarded_frames += wiener.background == STEREO_WIENER_BACKGROUND_GUARDED;
        capture_tx.wiener_transition_frames += wiener.background == STEREO_WIENER_BACKGROUND_TRANSITION;
        capture_tx.wiener_background_resets += wiener.background == STEREO_WIENER_BACKGROUND_RESET;
        if (wiener.estimate == STEREO_WIENER_ESTIMATE_UPDATED) {
            wiener_learned_ms = frame->sample_started_ms;
            wiener_has_observations = true;
        } else if (wiener.background == STEREO_WIENER_BACKGROUND_RESET) {
            wiener_has_observations = false;
        }
        if (wiener.guard != STEREO_WIENER_GUARD_NONE) {
            ++capture_tx.wiener_guard_counts[wiener.guard];
            capture_tx.wiener_learning_guard_counts[wiener.guard] += learn_noise;
        }
        if (wiener.applied && wiener_us > capture_tx.wiener_active_peak_us)
            capture_tx.wiener_active_peak_us = wiener_us;
        if (wiener_us > capture_tx.wiener_peak_us) capture_tx.wiener_peak_us = wiener_us;
#ifdef VOICE_VOICE_FRAME_PROFILE
        if (measure_levels && wiener.applied) {
            board_audio_input_levels_t after_wiener = {0};
            board_audio_measure_pcm24(frame->pcm24, BOARD_AUDIO_CAPTURE_SAMPLES, &after_wiener);
            ++capture_tx.wiener_level_frames;
            for (unsigned channel = 0; channel < BOARD_AUDIO_CAPTURE_CHANNELS; ++channel) {
                capture_tx.wiener_input_energy[channel] += before_wiener.energy[channel];
                capture_tx.wiener_output_energy[channel] += after_wiener.energy[channel];
            }
        } else if (measure_levels && wiener.guard == STEREO_WIENER_GUARD_HIGH_LEVEL) {
            ++capture_tx.wiener_high_level_frames;
            for (unsigned channel = 0; channel < BOARD_AUDIO_CAPTURE_CHANNELS; ++channel)
                capture_tx.wiener_high_level_energy[channel] += before_wiener.energy[channel];
        }
#endif
        const int64_t conversion_started = esp_timer_get_time();
        if (pcm16) {
            board_audio_unpack_capture(frame->pcm24, s_opus_pcm, UPLINK_SAMPLES);
        } else {
#ifdef VOICE_AUDIO_SWITCH_PROFILE
            if (trace_frame) voice_switch_profile_begin();
#endif
            board_audio_downsample_stereo(&s_opus_decimator, frame->pcm24, s_opus_pcm, OPUS_UP_SAMPLES);
#ifdef VOICE_AUDIO_SWITCH_PROFILE
            if (trace_frame) fir_trace = voice_switch_profile_end();
#endif
        }

        const int64_t lock_started = esp_timer_get_time();
        const unsigned conversion_us = (unsigned)(lock_started - conversion_started);
        int64_t started = lock_started;
        int64_t encoded = lock_started;
        int n = VOICE_PCM16_UP_FRAME_BYTES;
        if (!pcm16) {
            capture_tx.opus_resample_total_us += conversion_us;
            if (conversion_us > capture_tx.opus_resample_peak_us) capture_tx.opus_resample_peak_us = conversion_us;
            const bool weak_link = atomic_load(&s_capture_transport) == CAPTURE_TRANSPORT_QUIC &&
                voice_quic_audio_pressured();
            xSemaphoreTake(s_opus_lock, portMAX_DELAY);
            started = esp_timer_get_time();
            if (weak_link_opus != weak_link) {
                // Spend a larger share of a smaller bitrate on resilience.
                opus_encoder_ctl(s_enc, OPUS_SET_BITRATE(weak_link ? OPUS_UP_WEAK_LINK_BITRATE : OPUS_UP_BITRATE));
                opus_encoder_ctl(s_enc, OPUS_SET_PACKET_LOSS_PERC(weak_link ?
                    OPUS_UP_WEAK_LINK_LOSS_PERCENT : OPUS_UP_LOSS_PERCENT));
                weak_link_opus = weak_link;
            }
            capture_tx.opus_weak_link_frames += weak_link_opus;
            ++capture_tx.encode_attempts;
#ifdef VOICE_AUDIO_SWITCH_PROFILE
            if (trace_frame) voice_switch_profile_begin();
#endif
            n = opus_encode(s_enc, s_opus_pcm, OPUS_UP_SAMPLES, opus_payload, OPUS_MAX_PACKET);
            encoded = esp_timer_get_time();
#ifdef VOICE_AUDIO_SWITCH_PROFILE
            if (trace_frame) encode_trace = voice_switch_profile_end();
#endif
            xSemaphoreGive(s_opus_lock);
        }
        const unsigned encode_us = (unsigned)(encoded - started);
        const unsigned work_us = (unsigned)(encoded - work_started);
        if (work_us > work_peak_us) work_peak_us = work_us;
        atomic_store_explicit(&s_uplink_work_peak_us, work_peak_us, memory_order_relaxed);
        const bool late = work_us > FRAME_MS * 1000;
        if (late) {
            atomic_fetch_add_explicit(&s_uplink_work_late, 1, memory_order_relaxed);
            ++capture_tx.late_frames;
        }
        const unsigned lock_us = (unsigned)(started - lock_started);
        if (lock_us > lock_peak_us) lock_peak_us = lock_us;
        atomic_store_explicit(&s_opus_lock_peak_us, lock_peak_us, memory_order_relaxed);
        atomic_store_explicit(&s_encode_us, encode_us, memory_order_relaxed);
        if (encode_us > encode_peak_us) encode_peak_us = encode_us;
        atomic_store_explicit(&s_encode_peak_us, encode_peak_us, memory_order_relaxed);
        if (encode_us > FRAME_MS * 1000) atomic_fetch_add_explicit(&s_encode_late, 1, memory_order_relaxed);
        unsigned send_us = 0;
#ifdef VOICE_VOICE_FRAME_PROFILE
        const bool record_frame = frame->profile.sample != 0 && (frame->profile.periodic || late);
        int32_t profile_send_us = -1;
        const char *profile_result = "encode_failed";
#endif
        if (n <= 0) {
            ++capture_tx.encode_errors;
            atomic_fetch_add_explicit(&s_encode_errors, 1, memory_order_relaxed);
        } else {
            // The two Opus header layouts share an encoded payload without a copy.
            const bool tagged = s_capture_tagged;
            uint8_t *const wire = tagged ? packet : packet + VOICE_CAPTURE_ID_BYTES;
#ifdef VOICE_VOICE_FRAME_PROFILE
            const int64_t send_started = record_frame ? esp_timer_get_time() : 0;
#endif
            unsigned parts_sent = 0;
            const esp_err_t sent = pcm16 ? send_pcm16_uplink(packet, frame, &parts_sent) :
                send_uplink_frame(wire, (uint16_t)n, frame, tagged);
#ifdef VOICE_VOICE_FRAME_PROFILE
            if (record_frame) {
                profile_send_us = (int32_t)(esp_timer_get_time() - send_started);
                profile_result = sent == ESP_OK ? "ok" : "send_failed";
            }
#endif
            capture_tx.pcm16_parts_sent += parts_sent;
            const unsigned packet_bytes = pcm16 ? VOICE_PCM16_UP_PART_BYTES : (unsigned)n;
            unsigned payload_bytes = sent == ESP_OK ? packet_bytes : 0;
            if (pcm16) payload_bytes = parts_sent * packet_bytes;
            if (payload_bytes != 0) {
                atomic_fetch_add_explicit(&s_up_bytes, payload_bytes, memory_order_relaxed);
                if (packet_bytes > packet_peak) {
                    packet_peak = packet_bytes;
                    atomic_store_explicit(&s_up_packet_peak, packet_peak, memory_order_relaxed);
                }
            }
            if (sent == ESP_OK) {
                send_us = (unsigned)(esp_timer_get_time() - work_started);
                ++capture_tx.sent;
                capture_tx.last_send_ms = voice_now_ms();
                if (capture_tx.sent == 1) {
                    capture_tx.first_send_ms = capture_tx.last_send_ms;
                    capture_tx.first_sent_sample_ms = frame->sample_started_ms;
                }
                if (capture_tx.first_live_send_ms == 0 && s_capture_mode == CAPTURE_AUTO) {
                    const uint32_t grant_ms = atomic_load_explicit(&s_vad_grant_ms, memory_order_relaxed);
                    // Require post-grant audio close to its I2S read completion.
                    const uint32_t age_ms = capture_tx.last_send_ms - (frame->sample_started_ms + FRAME_MS);
                    if (grant_ms != 0 && (int32_t)(frame->sample_started_ms - grant_ms) >= 0 &&
                        age_ms <= VAD_LIVE_FRAME_AGE_MS) {
                        capture_tx.first_live_send_ms = capture_tx.last_send_ms;
                        capture_tx.first_live_age_ms = age_ms;
                    }
                }
                atomic_fetch_add_explicit(&s_up_frames, 1, memory_order_relaxed);
                if (!pcm16 && opus_packet_get_bandwidth(opus_payload) >= OPUS_BANDWIDTH_SUPERWIDEBAND) {
                    atomic_fetch_add_explicit(&s_up_swb_fb_frames, 1, memory_order_relaxed);
                }
            } else if (sent == ESP_ERR_INVALID_STATE) {
                ++capture_tx.stale_send_dropped;
            } else {
                ++capture_tx.send_errors;
                if (sent == ESP_ERR_TIMEOUT) ++capture_tx.tx_lock_timeouts;
                atomic_fetch_add_explicit(&s_send_errors, 1, memory_order_relaxed);
            }
        }

        atomic_store_explicit(&s_uplink_send_us, send_us, memory_order_relaxed);
        if (late && work_us > capture_tx.slowest.work_us) {
            capture_tx.slowest = (capture_slow_frame_t){
                .seq = frame->audio_sequence, .work_us = work_us, .queue_us = wait_us,
                .wiener_us = wiener_us, .conversion_us = conversion_us, .lock_us = lock_us,
                .encode_us = encode_us, .post_encode_us = send_us == 0 ? -1 : (int)(send_us - work_us),
            };
        }
#ifdef VOICE_VOICE_FRAME_PROFILE
        if (record_frame) {
            frame_profile_record_t record = frame_profile_record(frame, profile_result);
            record.queue_us = (int32_t)wait_us;
            record.wiener_us = (int32_t)wiener_us;
            record.wiener_estimate = wiener.estimate;
            record.wiener_guard = wiener.guard;
            record.wiener_applied = wiener.applied;
            record.unpack_us = pcm16 ? (int32_t)conversion_us : 0;
            record.opus_resample_us = pcm16 ? -1 : (int32_t)conversion_us;
            record.lock_us = pcm16 ? -1 : (int32_t)lock_us;
            record.encode_us = pcm16 ? -1 : (int32_t)encode_us;
            record.send_us = profile_send_us;
            record.work_us = (int32_t)work_us;
            record.late = late;
#ifdef VOICE_AUDIO_SWITCH_PROFILE
            record.wiener_trace = wiener_trace;
            record.fir_trace = fir_trace;
            record.encode_trace = encode_trace;
#endif
            frame_profile_enqueue(&record);
        }
#endif
        vRingbufferReturnItem(s_up_ring, frame);
        atomic_store_explicit(&s_uplink_in_flight, false, memory_order_release);
    }
    return NULL;
}

typedef struct {
    unsigned epoch;
    bool playing;
    int64_t primed_since_us;
    int64_t last_played_us;
    int64_t rebuffer_started_us;
} playback_buffer_t;

static void *next_playback_packet(playback_buffer_t *buffer, int64_t now_us, size_t *length)
{
    const unsigned epoch = atomic_load(&s_down_epoch);
    if (buffer->epoch != epoch) {
        *buffer = (playback_buffer_t){.epoch = epoch};
    }
    if (!atomic_load(&s_tts_enabled) || capture_blocks_playback()) {
        return NULL;
    }

    if (buffer->playing) {
        void *packet = xRingbufferReceive(s_down_ring, length, 0);
        if (packet != NULL) return packet;
        buffer->playing = false;
        buffer->rebuffer_started_us = now_us;
    }

    UBaseType_t queued = 0;
    vRingbufferGetInfo(s_down_ring, NULL, NULL, NULL, NULL, &queued);
    if (queued == 0) {
        buffer->primed_since_us = 0;
        if (buffer->last_played_us != 0 && now_us - buffer->last_played_us >= PLAYBACK_RESUME_US) {
            atomic_store_explicit(&s_readback_queued_ms, 0, memory_order_relaxed);
        }
        return NULL;
    }
    if (buffer->primed_since_us == 0) buffer->primed_since_us = now_us;
    if (queued < PLAYBACK_PREFILL_FRAMES && now_us - buffer->primed_since_us < PLAYBACK_PREFILL_US) {
        return NULL;
    }

    buffer->primed_since_us = 0;
    void *packet = xRingbufferReceive(s_down_ring, length, 0);
    if (packet != NULL) {
        buffer->playing = true;
        /* Measure from a missed dequeue until quick resume, including prefill. */
        if (buffer->rebuffer_started_us != 0 && buffer->last_played_us != 0 &&
            now_us - buffer->last_played_us < PLAYBACK_RESUME_US) {
            const uint32_t wait_us = (uint32_t)(now_us - buffer->rebuffer_started_us);
            portENTER_CRITICAL(&s_tts_telemetry_mux);
            ++s_tts_rebuffers;
            if (wait_us > s_tts_rebuffer_peak_us) s_tts_rebuffer_peak_us = wait_us;
            portEXIT_CRITICAL(&s_tts_telemetry_mux);
        }
        buffer->rebuffer_started_us = 0;
    }
    return packet;
}

static bool playback_packet_current(unsigned epoch)
{
    return epoch == atomic_load(&s_down_epoch) && atomic_load(&s_tts_enabled) && !capture_blocks_playback();
}

/* The sender starts a fresh encoder when its playback rate changes. */
static OpusDecoder *playback_select_decoder(bool full_rate, unsigned epoch)
{
    static unsigned decoder_epoch;
    static bool decoder_full_rate;
    OpusDecoder *decoder = full_rate ? s_dec_48k : s_dec;
    if (full_rate != decoder_full_rate || (full_rate && epoch != decoder_epoch)) {
        opus_decoder_ctl(decoder, OPUS_RESET_STATE);
        decoder_epoch = epoch;
        decoder_full_rate = full_rate;
    }
    return decoder;
}

static int decode_playback_packet(const playback_packet_t *packet, size_t size, unsigned epoch, int16_t *mono, bool *retry,
                                  int32_t *decode_us)
{
    *retry = false;
    if (!playback_packet_current(epoch)) return 0;
    if (xSemaphoreTake(s_opus_lock, 0) != pdTRUE) {
        atomic_fetch_add_explicit(&s_decode_lock_contentions, 1, memory_order_relaxed);
        if (xSemaphoreTake(s_opus_lock, pdMS_TO_TICKS(PLAYBACK_DECODE_WAIT_MS)) != pdTRUE) {
            *retry = playback_packet_current(epoch);
            if (*retry) {
                atomic_fetch_add_explicit(&s_decode_lock_waits, 1, memory_order_relaxed);
            }
            return 0;
        }
    }
    int samples = 0;
    if (playback_packet_current(epoch)) {
#ifdef VOICE_VOICE_TASK_PROFILE
        const int64_t started_us = decode_us ? esp_timer_get_time() : 0;
#else
        (void)decode_us;
#endif
        OpusDecoder *decoder = playback_select_decoder(packet->full_rate, epoch);
        const int capacity = packet->full_rate ? BOARD_AUDIO_CAPTURE_SAMPLES : FRAME_SAMPLES;
        samples = opus_decode(decoder, packet->opus, size - sizeof(*packet), mono, capacity, 0);
#ifdef VOICE_VOICE_TASK_PROFILE
        if (decode_us) *decode_us = (int32_t)(esp_timer_get_time() - started_us);
#endif
    }
    xSemaphoreGive(s_opus_lock);
    return samples;
}

/* I2S DMA paces output. The speaker never waits for the transport queue. */
static void *spk_task(void *arg)
{
    if (!wait_for_audio_startup(arg)) return NULL;
#ifdef VOICE_VOICE_TASK_PROFILE
    atomic_store(&s_profile_tasks[PROFILE_OPUS_SPK], xTaskGetCurrentTaskHandle());
    unsigned decode_attempts = 0;
#endif
    static int16_t mono[FRAME_SAMPLES];
    playback_buffer_t buffer = {0};
    const int16_t *beep = NULL;
    int beep_length = 0;
    int beep_pos = 0;
    playback_packet_t *pending_packet = NULL;
    size_t pending_size = 0;
    bool ble_playback_packet = false;
    uint32_t ble_playback_id = 0;
    unsigned output_epoch = atomic_load(&s_down_epoch);
#if CONFIG_VOICE_LOCAL_VOICE_ECHO_REFERENCE
    bool measuring_tail = false;
    uint32_t stop_us = 0;
#endif

    while (1) {
        const int64_t now_us = esp_timer_get_time();
        if (pending_packet != NULL && !playback_packet_current(buffer.epoch)) {
            vRingbufferReturnItem(s_down_ring, pending_packet);
            pending_packet = NULL;
            if (ble_playback_packet) {
                end_ble_playback_write(ble_playback_id, buffer.epoch, false);
                ble_playback_packet = false;
            }
        }
        if (pending_packet == NULL && xSemaphoreTake(s_down_lock, pdMS_TO_TICKS(1)) == pdTRUE) {
            pending_packet = next_playback_packet(&buffer, now_us, &pending_size);
            ble_playback_packet = pending_packet != NULL && atomic_load(&s_ble_link_up);
            if (ble_playback_packet) ble_playback_id = begin_ble_playback_write(buffer.epoch);
            xSemaphoreGive(s_down_lock);
        }
        int samples = 0;
        const bool packet_full_rate = pending_packet != NULL && pending_packet->full_rate;
        int16_t *const decoded = packet_full_rate ? s_playback_48k_pcm : mono;
#ifdef VOICE_VOICE_TASK_PROFILE
        int32_t decode_us = -1;
        QueueHandle_t profile_queue = NULL;
#endif
        if (pending_packet != NULL) {
            bool retry;
#ifdef VOICE_VOICE_TASK_PROFILE
            if (++decode_attempts % FRAME_PROFILE_STRIDE == 0)
                profile_queue = atomic_load_explicit(&s_hotspot_profile_queue, memory_order_acquire);
            int32_t *profile_decode_us = profile_queue ? &decode_us : NULL;
#else
            int32_t *profile_decode_us = NULL;
#endif
            samples = decode_playback_packet(pending_packet, pending_size, buffer.epoch, decoded, &retry, profile_decode_us);
            /* An expired lock wait defers this item to the next DMA slot, in order. */
            if (!retry || !playback_packet_current(buffer.epoch)) {
                vRingbufferReturnItem(s_down_ring, pending_packet);
                pending_packet = NULL;
            }
            if (samples < 0) {
                atomic_fetch_add_explicit(&s_decode_errors, 1, memory_order_relaxed);
                samples = 0;
            }
        }
        /* Treat a queue reset as a cancellation of both queued Opus and the
         * remaining TX PCM. Only this task writes or clears the TX buffers. */
        const unsigned epoch = atomic_load(&s_down_epoch);
        if (epoch != output_epoch) {
            output_epoch = epoch;
#if CONFIG_VOICE_LOCAL_VOICE_ECHO_REFERENCE
            const uint32_t last_readback_ms = s_readback_active_ms;
            measuring_tail = last_readback_ms != 0 && voice_now_ms() - last_readback_ms <= 2 * FRAME_MS;
            stop_us = (uint32_t)esp_timer_get_time();
#endif
            const bool flushed = board_audio_flush_playback();
            const uint32_t active_ms = s_speaker_active_ms;
            if (active_ms != 0 && voice_now_ms() - active_ms <= 2 * FRAME_MS) {
                ESP_LOGI(TAG, "playback DMA stop: epoch=%u flushed=%d", epoch, flushed);
            }
        }
        if (samples > 0 && buffer.epoch == output_epoch && playback_packet_current(buffer.epoch)) {
            atomic_fetch_add_explicit(&s_down_frames, 1, memory_order_relaxed);
            buffer.last_played_us = now_us;
            s_readback_active_ms = (uint32_t)(now_us / 1000);
        } else {
            samples = 0;
            atomic_fetch_add_explicit(&s_down_idle, 1, memory_order_relaxed);
        }

        const int pending_beep = atomic_exchange_explicit(&s_pending_beep, SPEAKER_BEEP_NONE, memory_order_relaxed);
        if (s_ota_suspended) {
            samples = 0;
            beep_pos = beep_length;
        } else if (pending_beep != SPEAKER_BEEP_NONE) {
            const bool ending = pending_beep == SPEAKER_BEEP_END;
            beep = ending ? s_beep_down : s_beep_up;
            beep_length = ending ? BEEP_END_SAMPLES : BEEP_START_SAMPLES;
            beep_pos = 0;
        }
        /* Keep I2S paced during idle without mixing or interpolating silence. */
        const int beep_start = beep_pos;
        const bool active = samples > 0 || beep_pos < beep_length;
        const bool full_rate = samples > 0 && packet_full_rate;
        const int frame_samples = full_rate ? BOARD_AUDIO_CAPTURE_SAMPLES : FRAME_SAMPLES;
        const int beep_step = full_rate ? 1 : BOARD_AUDIO_RATE_RATIO;
        int16_t *const output = full_rate ? decoded : mono;
        voice_mouth_pose_t mouth = VOICE_MOUTH_CLOSED;
        if (samples > 0 && atomic_load_explicit(&s_volume, memory_order_relaxed) > 0) {
            const int mouth_samples = full_rate ? samples / BOARD_AUDIO_RATE_RATIO : samples;
            if (full_rate) {
                /* Lip analysis expects 16 kHz. This scratch never feeds the speaker. */
                for (int i = 0; i < mouth_samples; ++i) {
                    const int16_t *p = decoded + i * BOARD_AUDIO_RATE_RATIO;
                    mono[i] = (int16_t)((p[0] + p[1] + p[2]) / BOARD_AUDIO_RATE_RATIO);
                }
            }
            mouth = voice_mouth_analyze(mono, (size_t)mouth_samples);
        }
        uint64_t sum_squares = 0;
        if (active) {
            s_speaker_active_ms = (uint32_t)(now_us / 1000);
            uint32_t peak = 0, near_clip = 0;
            for (int i = 0; i < frame_samples; i++) {
                int16_t v = i < samples ? output[i] : 0;
                if (i < samples) {
                    const int32_t decoded = v;
                    const uint32_t magnitude = (uint32_t)(decoded < 0 ? -decoded : decoded);
                    sum_squares += (uint64_t)magnitude * magnitude;
                    if (magnitude > peak) peak = magnitude;
                    if (magnitude >= 32760) ++near_clip;
                }
                if (beep_pos < beep_length) {
                    const int mixed = v + beep[beep_pos];
                    beep_pos += beep_step;
                    v = (int16_t)(mixed > 32767 ? 32767 : (mixed < -32768 ? -32768 : mixed));
                }
                output[i] = v;
            }
            if (samples > 0) {
                portENTER_CRITICAL(&s_tts_telemetry_mux);
                s_tts_pcm_sum_squares += sum_squares;
                s_tts_pcm_samples += (uint32_t)samples;
                ++s_tts_pcm_frames;
                s_tts_pcm_48k_frames += full_rate;
                if (peak > s_tts_pcm_peak) s_tts_pcm_peak = peak;
                s_tts_pcm_near_clip += near_clip;
                portEXIT_CRITICAL(&s_tts_telemetry_mux);
            }
        }
        const bool canceled = samples > 0 && !playback_packet_current(buffer.epoch);
        if (canceled) beep_pos = beep_start;
#if CONFIG_VOICE_LOCAL_VOICE_ECHO_REFERENCE
        if (measuring_tail) {
            /* Leave time for the 30 ms TX ring to drain, while the 80 ms
             * reference history still covers the stop. A new sound ends
             * the observation before it can be counted as a tail. */
            if ((uint32_t)esp_timer_get_time() - stop_us >= 3 * FRAME_MS * 1000u) {
                uint32_t tail_us = 0;
                const bool measured = board_audio_playback_tail(stop_us, &tail_us);
                ESP_LOGI(TAG, "playback DMA tail: epoch=%u measured=%d ref_tail_bound_us=%u",
                         output_epoch, measured, (unsigned)tail_us);
                measuring_tail = false;
            } else if (active && !canceled) {
                measuring_tail = false;
            }
        }
#endif
#ifdef VOICE_VOICE_TASK_PROFILE
        // Time the driver call separately. It may block waiting for a free DMA slot.
        const int64_t write_started_us = profile_queue && samples > 0 && !canceled ? esp_timer_get_time() : 0;
#endif
        const int write_rc = full_rate && !canceled ? board_audio_write_48k(output) :
            board_audio_write(active && !canceled ? output : NULL);
#ifdef VOICE_VOICE_TASK_PROFILE
        if (decode_us >= 0 || write_started_us != 0) {
            const hotspot_profile_sample_t sample = {
                .uptime_us = now_us,
                .decode_us = decode_us,
                .write_us = write_started_us ? (int32_t)(esp_timer_get_time() - write_started_us) : -1,
                .full_rate = packet_full_rate,
            };
            if (xQueueSend(profile_queue, &sample, 0) != pdTRUE)
                atomic_fetch_add_explicit(&s_hotspot_profile_drops, 1, memory_order_relaxed);
        }
#endif
        // Follow the PCM accepted by I2S, excluding the watch's own chimes.
        const bool submitted = write_rc == ESP_CODEC_DEV_OK && samples > 0 && !canceled;
        if (ble_playback_packet && pending_packet == NULL) {
            end_ble_playback_write(ble_playback_id, buffer.epoch, submitted);
            ble_playback_packet = false;
        }
        const uint32_t power = submitted ? (uint32_t)(sum_squares / frame_samples) : 0;
        atomic_store_explicit(&s_readback_mouth_frame,
                              submitted ? mouth_frame_stamp(mouth, voice_now_ms(), output_epoch) : 0,
                              memory_order_relaxed);
        atomic_store_explicit(&s_readback_pcm_power, power, memory_order_relaxed);
        atomic_store_explicit(&s_readback_pcm_epoch, output_epoch, memory_order_release);
        if (write_rc != ESP_CODEC_DEV_OK) {
            atomic_fetch_add_explicit(&s_speaker_errors, 1, memory_order_relaxed);
            vTaskDelay(pdMS_TO_TICKS(FRAME_MS));
        }
    }
    return NULL;
}

/* --------------------------------------------------------------- telemetry */

#ifdef VOICE_VOICE_TASK_PROFILE
static void hotspot_profile_start(void)
{
    QueueHandle_t queue = xQueueCreateWithCaps(HOTSPOT_PROFILE_QUEUE_SIZE, sizeof(hotspot_profile_sample_t),
                                              PSRAM_STACK_CAPS);
    if (!queue) {
        ESP_LOGW(TAG, "could not allocate speaker hotspot profile queue");
        return;
    }
    ESP_LOGI(TAG, "hotspot_profile_stats: stride=%u dropped=0 start=1", (unsigned)FRAME_PROFILE_STRIDE);
    atomic_store_explicit(&s_hotspot_profile_queue, queue, memory_order_release);
}

static void hotspot_profile_drain(void)
{
    static unsigned last_dropped;
    QueueHandle_t queue = atomic_load_explicit(&s_hotspot_profile_queue, memory_order_relaxed);
    if (!queue) return;
    hotspot_profile_sample_t sample;
    for (unsigned drained = 0; drained < HOTSPOT_PROFILE_QUEUE_SIZE && xQueueReceive(queue, &sample, 0) == pdTRUE; ++drained) {
        if (sample.decode_us >= 0)
            ESP_LOGI(TAG, "hotspot_profile: uptime_us=%lld stage=%s elapsed_us=%d",
                     (long long)sample.uptime_us, sample.full_rate ? "opus_decode_48k" : "opus_decode", (int)sample.decode_us);
        if (sample.write_us >= 0)
            ESP_LOGI(TAG, "hotspot_profile: uptime_us=%lld stage=%s elapsed_us=%d",
                     (long long)sample.uptime_us, sample.full_rate ? "board_audio_write_48k" : "board_audio_write", (int)sample.write_us);
    }
    const unsigned dropped = atomic_load_explicit(&s_hotspot_profile_drops, memory_order_relaxed);
    if (dropped != last_dropped) {
        ESP_LOGI(TAG, "hotspot_profile_stats: stride=%u dropped=%u", (unsigned)FRAME_PROFILE_STRIDE, dropped);
        last_dropped = dropped;
    }
}

static void task_profile_report(void)
{
    enum { PROFILE_QUIC = PROFILE_TASKS, PROFILE_TCPIP, PROFILE_MDNS, PROFILE_WIFI, PROFILE_LVGL,
           PROFILE_LCD_SEND, CORE_COUNTERS, COUNTERS = CORE_COUNTERS + CONFIG_FREERTOS_NUMBER_OF_CORES };
    static const char *const system_names[CORE_COUNTERS] = {
        [PROFILE_TCPIP] = "tcpip",
        [PROFILE_MDNS] = "mdns",
#if !CONFIG_VOICE_POWER_TEST
        [PROFILE_WIFI] = "wifi",
#endif
#if CONFIG_VOICE_BOARD_WAVESHARE_S3_175C
        [PROFILE_LVGL] = "lvgl",
        [PROFILE_LCD_SEND] = "lcd_send",
#endif
    };
    static TaskHandle_t tasks[COUNTERS];
    static configRUN_TIME_COUNTER_TYPE previous[COUNTERS];
    static int64_t previous_us;
    const esp_app_desc_t *app_desc = esp_app_get_description();
    static char elf_sha256[2 * sizeof(app_desc->app_elf_sha256) + 1];
    configRUN_TIME_COUNTER_TYPE delta[COUNTERS] = {0};
    unsigned stack_min_bytes[PROFILE_QUIC + 1] = {0};
    int system_us[CORE_COUNTERS];

    // These workers publish their own handles only after successful startup.
    // They and the idle tasks persist for the lifetime of local Voice.
    for (unsigned i = 0; i < PROFILE_TASKS; ++i) {
        tasks[i] = atomic_load(&s_profile_tasks[i]);
        if (tasks[i] == NULL) return;
    }
    tasks[PROFILE_QUIC] = voice_quic_profile_task();
    for (unsigned i = CORE_COUNTERS; i < COUNTERS; ++i)
        tasks[i] = xTaskGetIdleTaskHandleForCore((BaseType_t)(i - CORE_COUNTERS));
    if (!elf_sha256[0]) {
        static const char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < sizeof(app_desc->app_elf_sha256); ++i) {
            const uint8_t byte = app_desc->app_elf_sha256[i];
            elf_sha256[2 * i] = hex[byte >> 4];
            elf_sha256[2 * i + 1] = hex[byte & 15u];
        }
    }

    const int64_t now_us = esp_timer_get_time();
    for (unsigned i = 0; i < COUNTERS; ++i) {
        const bool system_task = i >= PROFILE_TCPIP && i < CORE_COUNTERS;
        const bool have_baseline = tasks[i] != NULL;
        if (system_task) {
            // These services persist on the watch. Its Wi-Fi and LVGL paths do not deinitialize them.
            if (!have_baseline && system_names[i]) tasks[i] = xTaskGetHandle(system_names[i]);
            system_us[i] = -1;
        }
        if (!tasks[i]) continue;
        TaskStatus_t status;
        // The kernel accounts runtime at task switch-out. Stack fill is measured separately.
        vTaskGetInfo(tasks[i], &status, pdFALSE, eRunning);
        delta[i] = status.ulRunTimeCounter - previous[i];
        previous[i] = status.ulRunTimeCounter;
        if (system_task && have_baseline) system_us[i] = (int)delta[i];
    }
    if (previous_us != 0) {
        const int64_t snapshot_end_us = esp_timer_get_time();
        // Scan stack fill outside the scheduler lock used by vTaskGetInfo().
        for (unsigned i = 0; i <= PROFILE_QUIC; ++i) {
            if (tasks[i]) stack_min_bytes[i] = (unsigned)(uxTaskGetStackHighWaterMark(tasks[i]) * sizeof(StackType_t));
        }
        const unsigned stats_stack_min_bytes = (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t));
        const unsigned idle1 = CONFIG_FREERTOS_NUMBER_OF_CORES > 1 ? CORE_COUNTERS + 1 : CORE_COUNTERS;
        ESP_LOGI(TAG, "task_runtime: window_us=%u snapshot_us=%u cores=%u mic_us=%u opus_tx_us=%u "
                      "opus_spk_us=%u voice_net_us=%u idle0_us=%u idle1_us=%u quic_present=%d voice_quic_us=%u "
                      "mic_stack_min_bytes=%u opus_tx_stack_min_bytes=%u opus_spk_stack_min_bytes=%u "
                      "voice_net_stack_min_bytes=%u voice_quic_stack_min_bytes=%u voice_stats_stack_min_bytes=%u stack_scan_us=%u "
                      "tcpip_us=%d mdns_us=%d wifi_us=%d lvgl_us=%d lcd_send_us=%d elf_sha256=%s idf=%s",
                 (unsigned)(now_us - previous_us), (unsigned)(snapshot_end_us - now_us),
                 (unsigned)CONFIG_FREERTOS_NUMBER_OF_CORES, (unsigned)delta[PROFILE_MIC],
                 (unsigned)delta[PROFILE_OPUS_TX], (unsigned)delta[PROFILE_OPUS_SPK], (unsigned)delta[PROFILE_NET],
                 (unsigned)delta[CORE_COUNTERS], CONFIG_FREERTOS_NUMBER_OF_CORES > 1 ? (unsigned)delta[idle1] : 0,
                 tasks[PROFILE_QUIC] != NULL, (unsigned)delta[PROFILE_QUIC],
                 stack_min_bytes[PROFILE_MIC], stack_min_bytes[PROFILE_OPUS_TX], stack_min_bytes[PROFILE_OPUS_SPK],
                  stack_min_bytes[PROFILE_NET], stack_min_bytes[PROFILE_QUIC], stats_stack_min_bytes,
                 (unsigned)(esp_timer_get_time() - snapshot_end_us), system_us[PROFILE_TCPIP],
                 system_us[PROFILE_MDNS], system_us[PROFILE_WIFI], system_us[PROFILE_LVGL], system_us[PROFILE_LCD_SEND],
                 elf_sha256, app_desc->idf_ver);
    }
    previous_us = now_us;
}
#endif

/* One line every five seconds: audio and link diagnostics from a serial capture. */

static void telemetry_task(void *arg)
{
    (void)arg;
#ifdef VOICE_VOICE_FRAME_PROFILE
    frame_profile_start();
    QueueHandle_t vad_queue = xQueueCreateWithCaps(VAD_PROFILE_QUEUE_SIZE, sizeof(vad_profile_window_t),
                                                  PSRAM_STACK_CAPS);
    if (vad_queue == NULL) ESP_LOGW(TAG, "VAD profiling unavailable: could not allocate the window queue");
    atomic_store_explicit(&s_vad_profile_queue, vad_queue, memory_order_release);
#endif
#ifdef VOICE_VOICE_TASK_PROFILE
    hotspot_profile_start();
#endif
    uint32_t up_frames = 0, up_bytes = 0, up_swb_fb_frames = 0, wifi_catchup_frames = 0;
    uint32_t down_frames = 0, down_received = 0, down_rejected_not_ready = 0;
    uint32_t down_rejected_tts_disabled = 0, down_rejected_capture = 0, down_invalid = 0;
    uint32_t down_idle = 0;
    uint32_t down_dropped = 0, speaker_errors = 0, encode_late = 0, work_late = 0;
    ble_voice_audio_drops_t ble_drops = {0};
    uint32_t mic_frames = 0, mic_errors = 0, mic_dropped = 0, rx_dma_overflows = 0;
    uint32_t enc_err = 0, send_err = 0, dec_err = 0, dec_lock_contentions = 0, dec_lock_waits = 0;
    int64_t window_start = esp_timer_get_time();

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        report_ble_playback_traces((uint32_t)(esp_timer_get_time() / 1000));

        const uint32_t cur_up = atomic_load_explicit(&s_up_frames, memory_order_relaxed);
        const uint32_t cur_bytes = atomic_load_explicit(&s_up_bytes, memory_order_relaxed);
        const uint32_t cur_swb_fb = atomic_load_explicit(&s_up_swb_fb_frames, memory_order_relaxed);
        const uint32_t cur_wifi_catchup = atomic_load_explicit(&s_wifi_catchup_frames, memory_order_relaxed);
        const uint32_t cur_down = atomic_load_explicit(&s_down_frames, memory_order_relaxed);
        const uint32_t cur_down_received = atomic_load_explicit(&s_down_received, memory_order_relaxed);
        const uint32_t cur_down_rejected_not_ready = atomic_load_explicit(&s_down_rejected_not_ready, memory_order_relaxed);
        const uint32_t cur_down_rejected_tts_disabled = atomic_load_explicit(&s_down_rejected_tts_disabled, memory_order_relaxed);
        const uint32_t cur_down_rejected_capture = atomic_load_explicit(&s_down_rejected_capture, memory_order_relaxed);
        const uint32_t cur_down_invalid = atomic_load_explicit(&s_down_invalid, memory_order_relaxed);
        const uint32_t cur_idle = atomic_load_explicit(&s_down_idle, memory_order_relaxed);
        const uint32_t cur_down_drop = atomic_load_explicit(&s_down_dropped, memory_order_relaxed);
        const uint32_t cur_speaker_errors = atomic_load_explicit(&s_speaker_errors, memory_order_relaxed);
        const uint32_t cur_encode_late = atomic_load_explicit(&s_encode_late, memory_order_relaxed);
        const uint32_t cur_work_late = atomic_load_explicit(&s_uplink_work_late, memory_order_relaxed);
        const ble_voice_audio_drops_t cur_ble_drops = ble_voice_audio_drops();
        const uint32_t cur_mic = atomic_load_explicit(&s_mic_frames, memory_order_relaxed);
        const uint32_t cur_mic_err = atomic_load_explicit(&s_mic_errors, memory_order_relaxed);
        const uint32_t cur_mic_drop = atomic_load_explicit(&s_mic_dropped, memory_order_relaxed);
        const uint32_t cur_rx_dma_overflows = board_audio_rx_overflows();
        const uint32_t cur_enc = atomic_load_explicit(&s_encode_errors, memory_order_relaxed);
        const uint32_t cur_send = atomic_load_explicit(&s_send_errors, memory_order_relaxed);
        const uint32_t cur_dec = atomic_load_explicit(&s_decode_errors, memory_order_relaxed);
        const uint32_t cur_dec_lock_contentions = atomic_load_explicit(&s_decode_lock_contentions, memory_order_relaxed);
        const uint32_t cur_dec_lock_waits = atomic_load_explicit(&s_decode_lock_waits, memory_order_relaxed);
        const int64_t now = esp_timer_get_time();
        const double secs = (now - window_start) / 1e6;
        if (secs <= 0.0) {
            continue;
        }

        uint64_t tts_sum_squares, tts_samples;
        uint32_t tts_frames, tts_48k_frames, tts_peak, tts_near_clip;
        portENTER_CRITICAL(&s_tts_telemetry_mux);
        const uint32_t rebuffers = s_tts_rebuffers;
        const uint32_t rebuffer_peak_us = s_tts_rebuffer_peak_us;
        s_tts_rebuffers = 0;
        s_tts_rebuffer_peak_us = 0;
        tts_sum_squares = s_tts_pcm_sum_squares;
        tts_samples = s_tts_pcm_samples;
        tts_frames = s_tts_pcm_frames;
        tts_48k_frames = s_tts_pcm_48k_frames;
        tts_peak = s_tts_pcm_peak;
        tts_near_clip = s_tts_pcm_near_clip;
        s_tts_pcm_sum_squares = 0;
        s_tts_pcm_samples = 0;
        s_tts_pcm_frames = 0;
        s_tts_pcm_48k_frames = 0;
        s_tts_pcm_peak = 0;
        s_tts_pcm_near_clip = 0;
        portEXIT_CRITICAL(&s_tts_telemetry_mux);
        const double tts_rms = tts_samples > 0 ? sqrt((double)tts_sum_squares / tts_samples) : 0.0;
        const double tts_rms_dbfs = tts_rms > 0.0 ? 20.0 * log10(tts_rms / 32768.0) : -120.0;
        const double tts_peak_dbfs = tts_peak > 0 ? 20.0 * log10((double)tts_peak / 32768.0) : -120.0;

        int rssi = 0, channel = 0;
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            rssi = ap.rssi;
            channel = ap.primary;
        }

        ESP_LOGI(TAG,
                 "telemetry: mic=%.1ffps mic_ring_drop=%u rx_dma_ovf=%u read_gap_peak=%ums err=%u rc=%d | "
                 "up=%.1ffps/%.1fkbps swb_fb=%u packet_peak=%uB queue_peak=%.2fms lock_peak=%.2fms "
                 "spatial_filter=board_wiener_48k encode_last=%.2fms encode_peak=%.2fms encode_late=%u "
                 "work_peak=%.2fms work_late=%u wifi_catchup=%u | "
                 "down_rx=%u not_ready=%u tts_off=%u capture_block=%u invalid=%u | "
                 "down=%.1ffps rebuffer=%u down_drop=%u idle=%u spk_err=%u dec_err=%u dec_busy=%u dec_lock_wait=%u "
                 "enc_err=%u send_err=%u rebuffer_peak_wait_ms=%.2f | "
                 "tts_decoded_frames=%u tts_48k_frames=%u samples=%llu peak=%u/%.1fdBFS rms=%.1fdBFS near_clip=%u | "
                 "ble_tx_drop=%u ble_rx_drop=%u ble_tx_admission_drop=%u ble_tx_retry=%u | "
                 "heap=%uK min=%uK dma_max=%uB psram=%uK | cpu_mhz=%d rssi=%d ch=%d mic_gain=%ddB vol=%d up=%llds",
                 (cur_mic - mic_frames) / secs, (unsigned)(cur_mic_drop - mic_dropped),
                 (unsigned)(cur_rx_dma_overflows - rx_dma_overflows),
                 atomic_load_explicit(&s_mic_gap_ms, memory_order_relaxed),
                 (unsigned)(cur_mic_err - mic_errors), atomic_load_explicit(&s_mic_last_error, memory_order_relaxed),
                 (cur_up - up_frames) / secs, (cur_bytes - up_bytes) * 8.0 / 1000.0 / secs,
                 (unsigned)(cur_swb_fb - up_swb_fb_frames), atomic_load_explicit(&s_up_packet_peak, memory_order_relaxed),
                 atomic_load_explicit(&s_up_queue_peak_us, memory_order_relaxed) / 1000.0,
                 atomic_load_explicit(&s_opus_lock_peak_us, memory_order_relaxed) / 1000.0,
                 atomic_load_explicit(&s_encode_us, memory_order_relaxed) / 1000.0,
                 atomic_load_explicit(&s_encode_peak_us, memory_order_relaxed) / 1000.0,
                 (unsigned)(cur_encode_late - encode_late),
                 atomic_load_explicit(&s_uplink_work_peak_us, memory_order_relaxed) / 1000.0,
                 (unsigned)(cur_work_late - work_late),
                 (unsigned)(cur_wifi_catchup - wifi_catchup_frames),
                 (unsigned)(cur_down_received - down_received),
                 (unsigned)(cur_down_rejected_not_ready - down_rejected_not_ready),
                 (unsigned)(cur_down_rejected_tts_disabled - down_rejected_tts_disabled),
                 (unsigned)(cur_down_rejected_capture - down_rejected_capture),
                 (unsigned)(cur_down_invalid - down_invalid),
                 (cur_down - down_frames) / secs, (unsigned)rebuffers,
                 (unsigned)(cur_down_drop - down_dropped), (unsigned)(cur_idle - down_idle),
                 (unsigned)(cur_speaker_errors - speaker_errors),
                 (unsigned)(cur_dec - dec_err), (unsigned)(cur_dec_lock_contentions - dec_lock_contentions),
                 (unsigned)(cur_dec_lock_waits - dec_lock_waits), (unsigned)(cur_enc - enc_err),
                 (unsigned)(cur_send - send_err), rebuffer_peak_us / 1000.0,
                 tts_frames, tts_48k_frames, (unsigned long long)tts_samples, (unsigned)tts_peak, tts_peak_dbfs, tts_rms_dbfs,
                 (unsigned)tts_near_clip,
                 (unsigned)(cur_ble_drops.tx - ble_drops.tx), (unsigned)(cur_ble_drops.rx - ble_drops.rx),
                 (unsigned)(cur_ble_drops.tx_admission_drops - ble_drops.tx_admission_drops),
                 (unsigned)(cur_ble_drops.tx_retries - ble_drops.tx_retries),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                 esp_clk_cpu_freq() / 1000000, rssi, channel,
                 atomic_load_explicit(&s_mic_gain_db, memory_order_relaxed), s_volume,
                 (long long)(now / 1000000));

        up_frames = cur_up; up_bytes = cur_bytes; up_swb_fb_frames = cur_swb_fb;
        wifi_catchup_frames = cur_wifi_catchup;
        down_frames = cur_down; down_received = cur_down_received;
        down_rejected_not_ready = cur_down_rejected_not_ready;
        down_rejected_tts_disabled = cur_down_rejected_tts_disabled;
        down_rejected_capture = cur_down_rejected_capture; down_invalid = cur_down_invalid;
        down_idle = cur_idle;
        down_dropped = cur_down_drop; speaker_errors = cur_speaker_errors;
        encode_late = cur_encode_late;
        work_late = cur_work_late;
        ble_drops = cur_ble_drops;
        mic_frames = cur_mic; mic_errors = cur_mic_err; mic_dropped = cur_mic_drop;
        rx_dma_overflows = cur_rx_dma_overflows;
        enc_err = cur_enc; send_err = cur_send; dec_err = cur_dec;
        dec_lock_contentions = cur_dec_lock_contentions; dec_lock_waits = cur_dec_lock_waits;
        window_start = now;
#ifdef VOICE_VOICE_FRAME_PROFILE
        frame_profile_drain();
        vad_profile_drain();
#endif
#ifdef VOICE_VOICE_TASK_PROFILE
        task_profile_report();
        hotspot_profile_drain();
#endif
    }
}


void local_voice_set_volume(int value)
{
    if (value < 0) value = 0;
    if (value > 100) value = 100;
    if (!s_audio_ready) return;

    xSemaphoreTake(s_volume_lock, portMAX_DELAY);
    if (s_volume != value) {
        const int rc = esp_codec_dev_set_out_vol(s_spk, value);
        if (rc == ESP_CODEC_DEV_OK) {
            s_volume = value;
        } else {
            ESP_LOGW(TAG, "speaker volume rc=%d", rc);
        }
    }
    xSemaphoreGive(s_volume_lock);
}

void local_voice_set_gain(int gain_db)
{
    if (gain_db < 0 || gain_db > 36 || !s_audio_ready) return;
    const float requested = gain_db == 33 ? 34.5f : (float)gain_db;
    const uint16_t channels = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0) | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1);
    xSemaphoreTake(s_volume_lock, portMAX_DELAY);
    /* An odd epoch also rejects a frame whose DMA read overlaps gain programming. */
    atomic_fetch_add(&s_wiener_gain_epoch, 1);
    const int rc = esp_codec_dev_set_in_channel_gain(s_mic, channels, requested);
    if (rc == ESP_CODEC_DEV_OK) atomic_store_explicit(&s_mic_gain_db, gain_db, memory_order_relaxed);
    atomic_fetch_add(&s_wiener_gain_epoch, 1);
    xSemaphoreGive(s_volume_lock);
    if (rc != ESP_CODEC_DEV_OK) ESP_LOGW(TAG, "microphone gain rc=%d", rc);
}

static void set_listening_locked(local_voice_listening_mode_t mode)
{
    if (atomic_exchange(&s_voice_listening_mode, mode) != (int)mode) {
        atomic_fetch_add(&s_voice_listening_epoch, 1);
        s_vad_ready_until_ms = 0;
        s_vad_listening = false;
    }
}

void local_voice_set_listening(local_voice_listening_mode_t mode)
{
    if (s_capture_lock == NULL) return;
    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    if (!s_ota_suspended && !s_capture_stopping) set_listening_locked(mode);
    xSemaphoreGive(s_capture_lock);
}

void local_voice_stop_capture(int wait_ms)
{
    atomic_store(&s_capture_stopping, true);
    if (s_capture_lock == NULL ||
        xSemaphoreTake(s_capture_lock, pdMS_TO_TICKS(wait_ms)) != pdTRUE) return;
    set_listening_locked(LOCAL_VOICE_LISTENING_OFF);
    if (s_talking) finish_capture_locked(CAPTURE_RELEASED);
    xSemaphoreGive(s_capture_lock);
}

bool local_voice_capture_stopping(void)
{
    return atomic_load(&s_capture_stopping);
}

void local_voice_cancel_capture_stop(void)
{
    atomic_store(&s_capture_stopping, false);
}

bool local_voice_suspend_for_ota(void)
{
    if (s_capture_lock == NULL) return !atomic_exchange(&s_ota_suspended, true);

    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    const bool idle = !s_capture_stopping && !s_ota_suspended && !s_talking && !s_release_pending &&
                      !local_voice_processing() && vad_speaker_quiet();
    if (idle) {
        atomic_store(&s_ota_suspended, true);
        set_listening_locked(LOCAL_VOICE_LISTENING_OFF);
        if (s_audio_ready) reset_downlink_audio();
    }
    xSemaphoreGive(s_capture_lock);
    return idle;
}

void local_voice_resume_after_ota(void)
{
    if (s_capture_lock == NULL) {
        atomic_store(&s_ota_suspended, false);
        return;
    }

    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    if (s_ota_suspended) {
        if (s_audio_ready) reset_downlink_audio();
        atomic_store_explicit(&s_pending_beep, SPEAKER_BEEP_NONE, memory_order_relaxed);
        atomic_store(&s_ota_suspended, false);
    }
    xSemaphoreGive(s_capture_lock);
}

void local_voice_set_tts(bool enabled)
{
    if (atomic_exchange(&s_tts_enabled, enabled) == enabled) return;
    if (!enabled) {
        if (s_audio_ready) reset_downlink_audio();
        else atomic_store(&s_readback_pending_ms, 0);
    }
    send_tts_state();
}

local_voice_assistant_provider_t local_voice_assistant_provider(void)
{
    return voice_link_up() ? (local_voice_assistant_provider_t)atomic_load(&s_assistant_provider) :
           LOCAL_VOICE_ASSISTANT_NONE;
}

local_voice_assistant_provider_t local_voice_selected_assistant(void)
{
    const local_voice_assistant_provider_t selected = atomic_load(&s_assistant_selected);
    return selected == local_voice_assistant_provider() ? selected : LOCAL_VOICE_ASSISTANT_NONE;
}

uint32_t local_voice_assistant_context(void)
{
    return atomic_load(&s_assistant_context);
}

static void set_assistant_selection_locked(local_voice_assistant_provider_t provider)
{
    end_assistant_wait_locked("selection_changed");
    atomic_store(&s_assistant_selected, provider);
    atomic_store(&s_assistant_control, 0);
    atomic_fetch_add(&s_voice_listening_epoch, 1);
    s_vad_ready_until_ms = 0;
    s_vad_listening = false;
    atomic_fetch_add(&s_assistant_context, 1);
}

static void cancel_assistant_capture_locked(void)
{
    if (s_capture_assistant == LOCAL_VOICE_ASSISTANT_NONE || (!s_talking && !s_release_pending)) return;
    const uint32_t capture_id = s_capture_id;
    const bool tagged = s_capture_tagged;
    const bool manual = s_capture_mode == CAPTURE_MANUAL;
    cancel_capture_locked();
    if (manual) send_capture_control("ptt_up", capture_id, tagged, false);
    else send_vad_capture_control("vad_end", capture_id, tagged, false);
}

void local_voice_select_assistant(local_voice_assistant_provider_t provider)
{
    if (s_capture_lock == NULL) return;
    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    const bool allowed = provider == LOCAL_VOICE_ASSISTANT_NONE ||
        (provider == local_voice_assistant_provider() && !s_ota_suspended && !s_talking && !s_release_pending);
    if (allowed && atomic_load(&s_assistant_selected) != (int)provider) {
        set_assistant_selection_locked(provider);
        if (provider == LOCAL_VOICE_ASSISTANT_NONE) cancel_assistant_capture_locked();
        if (voice_link_up() && s_voice_listening_mode != LOCAL_VOICE_LISTENING_OFF)
            send_ctrl(vad_status_command(auto_assistant()));
    }
    xSemaphoreGive(s_capture_lock);
}

bool local_voice_send_assistant_control(uint32_t ticket, uint32_t question, unsigned option)
{
    if (s_capture_lock == NULL || ticket == 0 || ticket > LOCAL_VOICE_ASSISTANT_TICKET_MAX || option >= 4) return false;
    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    if (local_voice_selected_assistant() == LOCAL_VOICE_ASSISTANT_NONE || s_ota_suspended) {
        xSemaphoreGive(s_capture_lock);
        return false;
    }
    if (atomic_load(&s_assistant_control) >> 2 != ticket) {
        atomic_store(&s_assistant_control, ticket << 2);
        s_assistant_choice_ticket = question != 0 ? ticket : 0;
    }
    char command[48];
    if (question == 0) {
        snprintf(command, sizeof(command), "assistant_reset2:%u", (unsigned)ticket);
    } else {
        snprintf(command, sizeof(command), "assistant_choice2:%u:%u:%u", (unsigned)ticket, (unsigned)question, option);
    }
    const bool sent = send_ctrl(command);
    if (sent && question == 0) end_assistant_wait_locked("conversation_reset");
    xSemaphoreGive(s_capture_lock);
    return sent;
}

local_voice_assistant_ack_t local_voice_assistant_ack(uint32_t ticket)
{
    const unsigned state = atomic_load(&s_assistant_control);
    return (state >> 2) == ticket ? (local_voice_assistant_ack_t)(state & 3) : LOCAL_VOICE_ASSISTANT_PENDING;
}

bool local_voice_connected(void)
{
    return voice_link_up();
}

bool local_voice_send_enter(void)
{
    if (!voice_link_up()) return false;
    const bool sent = send_ctrl("key_enter");
    ESP_LOGI(TAG, "keyboard Enter %s", sent ? "queued" : "send failed");
    return sent;
}

bool local_voice_wifi_connected(void)
{
    return !s_ble_link_up && wifi_voice_link_up();
}

bool local_voice_recording(void)
{
    return s_talking && !waiting_for_barge_grant();
}

bool local_voice_recording_automatically(void)
{
    return local_voice_recording() && s_capture_mode != CAPTURE_MANUAL;
}

bool local_voice_listening(void)
{
    return atomic_load(&s_vad_listening);
}

bool local_voice_listening_armed(void)
{
    return s_voice_listening_mode != LOCAL_VOICE_LISTENING_OFF && s_vad_available && voice_link_up();
}

bool local_voice_processing(void)
{
    const uint32_t now_ms = voice_now_ms();
    const uint32_t asr_started_ms = atomic_load(&s_asr_started_ms);
    const bool vad_result_pending = s_vad_result_pending &&
        recent_voice_activity(now_ms, s_vad_ended_ms, VOICE_ASR_LEASE_MS);
    return voice_link_up() && (s_release_pending || vad_result_pending ||
        assistant_waiting(now_ms) || readback_waiting(now_ms) ||
        recent_voice_activity(now_ms, asr_started_ms, VOICE_ASR_LEASE_MS));
}

bool local_voice_speaking(void)
{
    const uint32_t readback_ms = s_readback_active_ms;
    return s_tts_enabled && readback_ms != 0 && voice_now_ms() - readback_ms < 150;
}

float local_voice_playback_db(void)
{
    // A queue reset invalidates an older write even while the DMA task wakes up.
    if (!local_voice_speaking() || atomic_load_explicit(&s_volume, memory_order_relaxed) == 0 ||
        atomic_load_explicit(&s_readback_pcm_epoch, memory_order_acquire) != atomic_load(&s_down_epoch)) return -100.0f;
    const uint32_t power = atomic_load_explicit(&s_readback_pcm_power, memory_order_relaxed);
    return power > 0 ? 10.0f * log10f((float)power / (32768.0f * 32768.0f)) : -100.0f;
}

voice_mouth_pose_t local_voice_mouth_pose(bool playback)
{
    if (playback) {
        const unsigned epoch = atomic_load_explicit(&s_down_epoch, memory_order_relaxed);
        if (!local_voice_speaking() || atomic_load_explicit(&s_volume, memory_order_relaxed) == 0 ||
            atomic_load_explicit(&s_readback_pcm_epoch, memory_order_acquire) != epoch) return VOICE_MOUTH_CLOSED;
        return mouth_frame_pose(atomic_load_explicit(&s_readback_mouth_frame, memory_order_relaxed), epoch);
    }
    if (s_ota_suspended || !local_voice_recording()) return VOICE_MOUTH_CLOSED;
    const unsigned capture = atomic_load_explicit(&s_capture_id, memory_order_relaxed);
    return mouth_frame_pose(atomic_load_explicit(&s_mic_mouth_frame, memory_order_relaxed), capture);
}

local_voice_emotion_t local_voice_emotion(void)
{
    const uint32_t emotion_ms = s_voice_emotion_ms;
    if (voice_now_ms() - emotion_ms >= VOICE_EMOTION_HOLD_MS) return LOCAL_VOICE_EMOTION_NONE;
    return (local_voice_emotion_t)atomic_load(&s_voice_emotion);
}

bool local_voice_read_result(uint32_t after_revision, local_voice_result_t *out)
{
    if (voice_owner_blocked()) return false;
    const uint32_t available = atomic_load(&s_result_revision);
    if (available == 0 || available == after_revision) return false;
    xSemaphoreTake(s_result_lock, portMAX_DELAY);
    const bool updated = s_latest_result->revision != after_revision;
    if (updated) *out = *s_latest_result;
    xSemaphoreGive(s_result_lock);
    return updated;
}

void local_voice_set_monitor(bool enabled)
{
    atomic_store(&s_monitor_enabled, enabled);
    if (!enabled) atomic_store(&s_mic_level_centidb, -10000);
}

float local_voice_monitor_db(void)
{
    return !s_ota_suspended && (s_monitor_enabled || s_talking) ?
        (float)atomic_load(&s_mic_level_centidb) / 100.0f : -100.0f;
}

void local_voice_request_chirp(void)
{
    if (s_audio_ready && !s_ota_suspended && !s_talking && !s_release_pending)
        atomic_store_explicit(&s_pending_beep, SPEAKER_BEEP_START, memory_order_relaxed);
}

bool local_voice_pair(bool replace)
{
    if (!replace) return ble_voice_open_pairing();
    if (!local_voice_paired() && local_voice_reset_state() != LOCAL_VOICE_RESET_FAILED) return false;
    return voice_owner_request_replace();
}

bool local_voice_repair(void)
{
    return ble_voice_repair_pairing();
}

bool local_voice_retry(void)
{
    return ble_voice_retry_connection();
}

bool local_voice_paired(void)
{
    return ble_voice_has_saved_peer();
}

bool local_voice_pairing(void)
{
    return ble_voice_is_pairing();
}

bool local_voice_ble_connected(void)
{
    return ble_voice_is_connected();
}

/* ------------------------------------------------------------------ network */

static void publish_wifi_network_state(bool ready, bool ip_changed)
{
    unsigned state = atomic_load(&s_wifi_network_state);
    unsigned next;
    do {
        const bool was_ready = (state & WIFI_IP_READY) != 0;
        if (was_ready == ready && !ip_changed) return;
        next = ((state & ~WIFI_IP_READY) + WIFI_NETWORK_GENERATION_STEP) |
            (ready ? WIFI_IP_READY : 0u);
    } while (!atomic_compare_exchange_weak(&s_wifi_network_state, &state, next));
}

void local_voice_wifi_online(bool ip_changed)
{
    publish_wifi_network_state(true, ip_changed);
}

void local_voice_wifi_offline(void)
{
    publish_wifi_network_state(false, false);
}

static void drop_wifi_voice_peer(const char *reason)
{
    const bool had_wifi = atomic_exchange(&s_quic_link_up, false);
    voice_quic_reset();
    s_wifi_repair_request.count = 0;
    if (had_wifi && !atomic_load(&s_ble_link_up)) {
        const enum capture_transport transport = atomic_load(&s_capture_transport);
        if ((s_talking || s_release_pending) && is_wifi_transport(transport)) {
            ESP_LOGW(TAG, "Wi-Fi capture interrupted: reason=%s transport=%s id=%u",
                     reason, capture_transport_name(transport), (unsigned)s_capture_id);
        }
        reset_voice_audio();
        s_result_transfer.id = 0;
    }
}

/* The transmit lock excludes senders that resolved the old Wi-Fi generation. */
static void apply_wifi_network_state(void)
{
    const unsigned state = atomic_load(&s_wifi_network_state);
    if (state == atomic_load(&s_wifi_applied_state)) return;
    voice_quic_set_suspended(true);
    drop_wifi_voice_peer("station_ip_transition");
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    atomic_store(&s_wifi_applied_state, state);
    xSemaphoreGive(s_tx_lock);
    ESP_LOGI(TAG, "Wi-Fi voice network: generation=%u ip_ready=%d",
             state / WIFI_NETWORK_GENERATION_STEP, (state & WIFI_IP_READY) != 0);
}

static void clear_audio_ring(RingbufHandle_t ring)
{
    size_t size;
    void *item;
    while ((item = xRingbufferReceive(ring, &size, 0)) != NULL) {
#ifdef VOICE_VOICE_FRAME_PROFILE
        if (ring == s_up_ring) frame_profile_discard(item, size);
#endif
        vRingbufferReturnItem(ring, item);
    }
}

static void reset_voice_audio(void)
{
    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    s_peer_capture_ids = false;
    s_peer_pcm16_requested = false;
    atomic_store(&s_peer_archive, false);
    s_capture_tagged = false;
    s_capture_pcm16 = false;
    s_talking = false;
    s_release_pending = false;
    s_release_ready = false;
    s_wifi_report.deadline_ms = 0;
    s_wifi_repair_until_ms = 0;
    s_vad_ready_until_ms = 0;
    s_vad_result_pending = false;
    atomic_store(&s_assistant_provider, LOCAL_VOICE_ASSISTANT_NONE);
    set_assistant_selection_locked(LOCAL_VOICE_ASSISTANT_NONE);
    atomic_store(&s_asr_started_ms, 0);
    atomic_store(&s_readback_active_ms, 0);
    s_voice_emotion_capture = false;
    atomic_store(&s_voice_emotion, LOCAL_VOICE_EMOTION_NONE);
    atomic_fetch_add(&s_capture_epoch, 1);
    clear_audio_ring(s_up_ring);
    reset_downlink_audio();
    xSemaphoreGive(s_capture_lock);
}

static void cancel_capture_locked(void)
{
    if (s_talking || s_release_pending) end_assistant_wait_locked("capture_cancelled");
    if (atomic_exchange(&s_talking, false)) atomic_fetch_add(&s_capture_epoch, 1);
    s_vad_ready_until_ms = 0;
    s_vad_result_pending = false;
    s_vad_ended_ms = voice_now_ms();
    s_release_pending = false;
    s_release_ready = false;
    s_wifi_repair_until_ms = 0;
    s_voice_emotion_capture = false;
    atomic_store(&s_voice_emotion, LOCAL_VOICE_EMOTION_NONE);
}

static bool handle_vad_ack(const char *cmd)
{
    static const char start[] = "vad_capture_start:";
    static const char start_with_report[] = "vad_capture_start2:";
    static const char reject[] = "vad_capture_reject:";
    const bool accepted_report = strncmp(cmd, start_with_report, sizeof(start_with_report) - 1) == 0;
    const bool accepted = accepted_report || strncmp(cmd, start, sizeof(start) - 1) == 0;
    const char *id;
    if (accepted_report) id = cmd + sizeof(start_with_report) - 1;
    else if (accepted) id = cmd + sizeof(start) - 1;
    else if (strncmp(cmd, reject, sizeof(reject) - 1) == 0) id = cmd + sizeof(reject) - 1;
    else return false;

    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    const uint32_t received_ms = voice_now_ms();
    char capture_id[16];
    snprintf(capture_id, sizeof(capture_id), "%u", (unsigned)s_capture_id);
    if (s_capture_mode == CAPTURE_AUTO_WAITING && strcmp(id, capture_id) == 0) {
        const unsigned wait_ms = (unsigned)(received_ms - s_vad_started_ms);
        if (!s_talking || atomic_load(&s_capture_transport) != (int)current_transport() ||
            auto_capture_should_stop(CAPTURE_AUTO_WAITING, received_ms)) {
            if (accepted) ESP_LOGW(TAG, "VAD start grant ignored: id=%s wait_ms=%u", capture_id, wait_ms);
        } else if (!accepted) {
            ESP_LOGI(TAG, "VAD start rejected: id=%s wait_ms=%u attempts=%u", capture_id, wait_ms, s_vad_start_attempts);
            cancel_capture_locked();
        } else {
            atomic_store(&s_vad_grant_ms, received_ms);
            s_capture_report = accepted_report && !atomic_load(&s_ble_link_up);
            s_capture_mode = CAPTURE_AUTO;
            if (s_barge_capture) reset_downlink_audio();
            s_voice_emotion_capture = true;
            ESP_LOGI(TAG, "VAD start granted: id=%s wait_ms=%u attempts=%u", capture_id, wait_ms, s_vad_start_attempts);
        }
    }
    xSemaphoreGive(s_capture_lock);
    return true;
}

static void handle_vad_audio_ack(const char *cmd)
{
    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    const unsigned id = s_capture_id;
    const enum capture_transport transport = atomic_load(&s_capture_transport);
    const uint32_t grant_ms = atomic_load(&s_vad_grant_ms);
    char expected[32];
    snprintf(expected, sizeof(expected), "vad_audio_ack:%u", id);
    const bool accepted = s_capture_report && grant_ms != 0 && s_vad_first_audio_ack_ms == 0 &&
        transport == current_transport() && strcmp(cmd, expected) == 0;
    const uint32_t now = voice_now_ms();
    if (accepted) s_vad_first_audio_ack_ms = now;
    xSemaphoreGive(s_capture_lock);
    if (accepted) {
        ESP_LOGI(TAG, "VAD first audio confirmed: transport=%s id=%u grant_to_ack_ms=%u",
                 capture_transport_name(transport), id, (unsigned)(now - grant_ms));
    }
}

/* Finishing a granted recording drains its ordered tail before the report. */
static void handle_quic_capture_finish(const char *fields)
{
    unsigned id;
    if (!parse_repair_number(&fields, '\0', UINT32_MAX, &id)) return;

    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    if (s_talking && s_capture_mode == CAPTURE_AUTO && s_capture_tagged && s_capture_report &&
        s_capture_id == id && s_capture_transport == CAPTURE_TRANSPORT_QUIC &&
        current_transport() == CAPTURE_TRANSPORT_QUIC) {
        finish_capture_locked(CAPTURE_HOST_FINISH);
    }
    xSemaphoreGive(s_capture_lock);
}

static void apply_voice_emotion(const char *cmd)
{
    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    const uint32_t now = voice_now_ms();
    const uint32_t ended = s_vad_ended_ms;
    char prefix[24];
    const size_t length = (size_t)snprintf(prefix, sizeof(prefix), "emotion:%u:", (unsigned)s_capture_id);
    if (s_voice_emotion_capture &&
        (s_talking || s_release_pending || (ended != 0 && now - ended < VOICE_EMOTION_RESULT_MS)) &&
        strncmp(cmd, prefix, length) == 0 && cmd[length] >= '0' &&
        cmd[length] <= '0' + LOCAL_VOICE_EMOTION_ANGRY && cmd[length + 1] == '\0') {
        atomic_store(&s_voice_emotion_ms, now);
        atomic_store(&s_voice_emotion, cmd[length] - '0');
    }
    xSemaphoreGive(s_capture_lock);
}

static void handle_ctrl(const char *cmd)
{
    static const char assistant_ack[] = "assistant_ack2:";
    if (strncmp(cmd, assistant_ack, sizeof(assistant_ack) - 1) == 0) {
        const char *digits = cmd + sizeof(assistant_ack) - 1;
        char *end;
        const unsigned long ticket = strtoul(digits, &end, 10);
        if (*digits >= '0' && *digits <= '9' && ticket > 0 && ticket <= LOCAL_VOICE_ASSISTANT_TICKET_MAX &&
            end[0] == ':' && (end[1] == '0' || end[1] == '1') && end[2] == '\0') {
            unsigned expected = (unsigned)ticket << 2;
            const unsigned ack = end[1] == '1' ? LOCAL_VOICE_ASSISTANT_ACCEPTED : LOCAL_VOICE_ASSISTANT_REJECTED;
            xSemaphoreTake(s_capture_lock, portMAX_DELAY);
            if (atomic_compare_exchange_strong(&s_assistant_control, &expected, expected | ack) &&
                s_assistant_choice_ticket == (unsigned)ticket) {
                s_assistant_choice_ticket = 0;
                if (ack == LOCAL_VOICE_ASSISTANT_ACCEPTED && !s_talking && !s_release_pending)
                    start_assistant_wait_locked();
            }
            xSemaphoreGive(s_capture_lock);
        }
        return;
    }
    if (strcmp(cmd, "assistant_ready:2") == 0 || strcmp(cmd, "assistant_ready:3") == 0 ||
        strcmp(cmd, "assistant_ready:0") == 0) {
        const local_voice_assistant_provider_t provider = s_result_storage == NULL ? LOCAL_VOICE_ASSISTANT_NONE :
            (local_voice_assistant_provider_t)(cmd[16] - '0');
        xSemaphoreTake(s_capture_lock, portMAX_DELAY);
        if (atomic_load(&s_assistant_provider) != (int)provider) {
            set_assistant_selection_locked(LOCAL_VOICE_ASSISTANT_NONE);
            atomic_store(&s_assistant_provider, provider);
            cancel_assistant_capture_locked();
        }
        xSemaphoreGive(s_capture_lock);
        return;
    }
    if (strcmp(cmd, "asr:1") == 0) {
        const uint32_t now_ms = voice_now_ms();
        atomic_store(&s_asr_started_ms, now_ms == 0 ? 1 : now_ms);
        return;
    }
    if (strcmp(cmd, "asr:0") == 0) {
        atomic_store(&s_asr_started_ms, 0);
        atomic_store(&s_vad_result_pending, false);
        return;
    }
    if (strcmp(cmd, "readback_pending") == 0) {
        expect_readback(voice_now_ms());
        return;
    }
    if (strncmp(cmd, "vad_end_ack:", 12) == 0) {
        xSemaphoreTake(s_capture_lock, portMAX_DELAY);
        char expected[32];
        snprintf(expected, sizeof(expected), "vad_end_ack:%u", s_wifi_report.id);
        if (s_wifi_report.deadline_ms != 0 && strcmp(cmd, expected) == 0) {
            ESP_LOGI(TAG, "capture report: transport=quic id=%u state=acked offered=%u attempts=%u queued=%u",
                     s_wifi_report.id, (unsigned)s_wifi_report.delivery.offered_frames,
                     s_wifi_report.attempts, s_wifi_report.queued);
            s_wifi_report.deadline_ms = 0;
        }
        xSemaphoreGive(s_capture_lock);
        return;
    }
    if (strncmp(cmd, "vad_audio_ack:", sizeof("vad_audio_ack:") - 1) == 0) {
        handle_vad_audio_ack(cmd);
        return;
    }
    if (strncmp(cmd, "emotion:", 8) == 0) {
        apply_voice_emotion(cmd);
        return;
    }
    if (strcmp(cmd, "vad_ready") == 0 || strcmp(cmd, "vad_busy") == 0) {
        xSemaphoreTake(s_capture_lock, portMAX_DELAY);
        const uint32_t now_ms = voice_now_ms();
        const uint32_t ended_ms = s_vad_ended_ms;
        if (s_voice_listening_mode != LOCAL_VOICE_LISTENING_OFF && !s_talking && !s_release_pending &&
            (ended_ms == 0 || now_ms - ended_ms >= VAD_STATUS_POLL_MS)) {
            const bool ready = strcmp(cmd, "vad_ready") == 0;
            const uint32_t lease = atomic_load(&s_ble_link_up) ? VAD_BLE_STATUS_LEASE_MS : VAD_WIFI_STATUS_LEASE_MS;
            s_vad_ready_until_ms = ready ? now_ms + lease : 0;
            if (ready) s_vad_result_pending = false;
        }
        xSemaphoreGive(s_capture_lock);
        return;
    }
    if (handle_vad_ack(cmd)) return;
    if (strncmp(cmd, "volume:", 7) == 0) {
        // The host sends its default at startup and on reconnect. Use the watch's Sound setting.
        ESP_LOGI(TAG, "kept watch speaker volume=%d (PC volume request)", atomic_load(&s_volume));
        return;
    }
    ESP_LOGI(TAG, "<- %s", cmd);
    if (strcmp(cmd, "stop_playback") == 0) {
        reset_downlink_audio();
    } else if (strcmp(cmd, "capture_start") == 0) {
        xSemaphoreTake(s_capture_lock, portMAX_DELAY);
        if (s_audio_ready && !s_capture_stopping && !s_ota_suspended && !s_release_pending && !s_talking) {
            const bool tagged = s_peer_capture_ids;
            const enum capture_transport transport = current_transport();
            const bool pcm16 = peer_requests_pcm16(transport, tagged);
            if (!tagged || send_capture_control("capture_begin", s_capture_id + 1, true, pcm16)) {
                start_capture_locked(CAPTURE_MANUAL, LOCAL_VOICE_ASSISTANT_NONE, false, tagged, transport, pcm16);
            }
        }
        xSemaphoreGive(s_capture_lock);
    } else if (strcmp(cmd, "capture_stop") == 0) {
        xSemaphoreTake(s_capture_lock, portMAX_DELAY);
        cancel_capture_locked();
        xSemaphoreGive(s_capture_lock);
    }
}

static bool valid_voice_packet(const uint8_t *packet, size_t size)
{
    return size >= VOICE_FRAME_HEADER_BYTES && size <= BLE_VOICE_MAX_FRAME_BYTES &&
        voice_frame_size(packet, size) == size;
}

static bool handle_clock_sync(const uint8_t *payload, size_t length, bool from_ble)
{
    static const char prefix[] = "clock_sync:";
    const size_t prefix_length = sizeof(prefix) - 1;
    if (length < prefix_length || memcmp(payload, prefix, prefix_length) != 0) return false;
    if (!from_ble || length != prefix_length + 13) return true;

    uint64_t timestamp_ms = 0;
    for (size_t i = prefix_length; i < length; ++i) {
        if (payload[i] < '0' || payload[i] > '9') return true;
        timestamp_ms = timestamp_ms * 10 + (payload[i] - '0');
    }
    /* Match the watch face readiness threshold and reject dates from 2100 onwards. */
    if (timestamp_ms < UINT64_C(1700000000000) || timestamp_ms >= UINT64_C(4102444800000)) return true;
    const struct timeval time = {
        .tv_sec = (time_t)(timestamp_ms / 1000),
        .tv_usec = (suseconds_t)((timestamp_ms % 1000) * 1000),
    };
    if (settimeofday(&time, NULL) == 0) {
        ESP_LOGI(TAG, "clock synchronized over BLE");
    } else {
        ESP_LOGW(TAG, "BLE clock synchronization failed: %d", errno);
    }
    return true;
}

static bool is_valid_result_utf8(const uint8_t *text, size_t length, bool app_name)
{
    for (size_t i = 0; i < length;) {
        uint32_t codepoint = text[i++];
        if (codepoint < 0x80) {
            if (codepoint == 0 || (app_name && (codepoint < 0x20 || codepoint == 0x7f))) return false;
            continue;
        }

        unsigned continuation;
        uint32_t minimum;
        if ((codepoint & 0xe0) == 0xc0) {
            continuation = 1;
            minimum = 0x80;
            codepoint &= 0x1f;
        } else if ((codepoint & 0xf0) == 0xe0) {
            continuation = 2;
            minimum = 0x800;
            codepoint &= 0x0f;
        } else if ((codepoint & 0xf8) == 0xf0) {
            continuation = 3;
            minimum = 0x10000;
            codepoint &= 0x07;
        } else {
            return false;
        }
        if (continuation > length - i) return false;
        for (unsigned j = 0; j < continuation; ++j) {
            const uint8_t next = text[i++];
            if ((next & 0xc0) != 0x80) return false;
            codepoint = (codepoint << 6) | (next & 0x3f);
        }
        if (codepoint < minimum || codepoint > 0x10ffff ||
            (codepoint >= 0xd800 && codepoint <= 0xdfff) ||
            (app_name && codepoint >= 0x80 && codepoint <= 0x9f)) return false;
    }
    return true;
}

static void publish_transcript_result(void)
{
    s_staged_result->received_ms = voice_now_ms();
    if (strcmp(s_staged_result->app, "@assistant") == 0 || strcmp(s_staged_result->app, "@assistant.options") == 0) {
        xSemaphoreTake(s_capture_lock, portMAX_DELAY);
        if (!s_talking && !s_release_pending) {
            /* The final text reaches the watch before the first/next synthesized audio. */
            if (s_staged_result->status == LOCAL_VOICE_RESULT_WRITTEN)
                expect_readback(s_staged_result->received_ms);
            end_assistant_wait_locked("reply_received");
        }
        xSemaphoreGive(s_capture_lock);
    }
    xSemaphoreTake(s_result_lock, portMAX_DELAY);
    uint32_t revision = s_latest_result->revision + 1;
    if (revision == 0) revision = 1;
    s_staged_result->revision = revision;
    local_voice_result_t *previous = s_latest_result;
    s_latest_result = s_staged_result;
    s_staged_result = previous;
    atomic_store(&s_result_revision, revision);
    xSemaphoreGive(s_result_lock);
    voice_history_append(s_latest_result);
}

static void send_transcript_ack(void)
{
    char ack[40];
    snprintf(ack, sizeof(ack), "result_ack3:%llu:%u", (unsigned long long)s_result_transfer.id,
             (unsigned)s_result_transfer.received);
    send_ctrl(ack);
}

static void receive_transcript_chunk(const uint8_t *data, size_t length)
{
    /* After result3: the fields are ID, total bytes, offset, status and app length. */
    const size_t header_bytes = 14;
    if (s_staged_result == NULL || length <= header_bytes) return;
    uint64_t id = 0;
    for (unsigned i = 0; i < 8; ++i) id |= (uint64_t)data[i] << (8 * i);
    const uint16_t total = (uint16_t)(data[8] | data[9] << 8);
    const uint16_t offset = (uint16_t)(data[10] | data[11] << 8);
    const uint8_t status = data[12];
    const size_t app_bytes = data[13];
    if (id == 0 || total == 0 || total > LOCAL_VOICE_RESULT_TEXT_MAX || offset >= total ||
        status < LOCAL_VOICE_RESULT_WRITTEN || status > LOCAL_VOICE_RESULT_NOT_WRITTEN ||
        app_bytes > LOCAL_VOICE_RESULT_APP_MAX || (offset != 0 && app_bytes != 0) ||
        length <= header_bytes + app_bytes) return;
    const size_t chunk_bytes = length - header_bytes - app_bytes;
    if (chunk_bytes > TRANSCRIPT_CHUNK_BYTES || chunk_bytes > (size_t)(total - offset)) return;

    if (id != s_result_transfer.id) {
        if (offset != 0 || id < s_result_transfer.id ||
            !is_valid_result_utf8(data + header_bytes, app_bytes, true)) return;
        s_result_transfer.id = id;
        s_result_transfer.length = total;
        s_result_transfer.received = 0;
        s_staged_result->status = (local_voice_result_status_t)status;
        memcpy(s_staged_result->app, data + header_bytes, app_bytes);
        s_staged_result->app[app_bytes] = '\0';
    }
    if (total != s_result_transfer.length || offset > s_result_transfer.received) return;
    if (offset < s_result_transfer.received) {
        // The last ACK may have been lost, including after publication.
        send_transcript_ack();
        return;
    }
    if (status != s_staged_result->status) return;
    memcpy(s_staged_result->text + offset, data + header_bytes + app_bytes, chunk_bytes);
    const uint16_t received = (uint16_t)(offset + chunk_bytes);
    if (received == total) {
        if (!is_valid_result_utf8((const uint8_t *)s_staged_result->text, total, false)) return;
        s_staged_result->text[total] = '\0';
        publish_transcript_result();
        ESP_LOGI(TAG, "transcript result received: status=%u bytes=%u", (unsigned)status, (unsigned)total);
    }
    s_result_transfer.received = received;
    send_transcript_ack();
}

static bool receive_transcript_result(const uint8_t *payload, size_t length)
{
    static const char prefix[] = "result:";
    static const char app_prefix[] = "result2:";
    static const char chunk_prefix[] = "result3:";
    const size_t chunk_prefix_length = sizeof(chunk_prefix) - 1;
    if (length >= chunk_prefix_length && memcmp(payload, chunk_prefix, chunk_prefix_length) == 0) {
        receive_transcript_chunk(payload + chunk_prefix_length, length - chunk_prefix_length);
        return true;
    }
    const bool has_app = length >= sizeof(app_prefix) - 1 &&
        memcmp(payload, app_prefix, sizeof(app_prefix) - 1) == 0;
    const size_t prefix_length = has_app ? sizeof(app_prefix) - 1 : sizeof(prefix) - 1;
    if (!has_app && (length < prefix_length || memcmp(payload, prefix, prefix_length) != 0)) return false;

    size_t cursor = prefix_length + 2;
    if (length <= cursor || payload[prefix_length + 1] != ':') return true;
    const int status = payload[prefix_length] - '0';
    if (status < LOCAL_VOICE_RESULT_WRITTEN || status > LOCAL_VOICE_RESULT_NOT_WRITTEN) return true;

    size_t app_length = 0;
    if (has_app) {
        const size_t first_digit = cursor;
        while (cursor < length && cursor - first_digit < 2 &&
               payload[cursor] >= '0' && payload[cursor] <= '9') {
            app_length = app_length * 10 + (payload[cursor++] - '0');
        }
        if (cursor == first_digit || cursor >= length || payload[cursor] != ':' ||
            app_length > LOCAL_VOICE_RESULT_APP_MAX) return true;
        ++cursor;
    }
    if (app_length >= length - cursor) return true;
    const uint8_t *app = payload + cursor;
    const uint8_t *text = app + app_length;
    const size_t text_length = length - cursor - app_length;
    if (s_staged_result == NULL || text_length > TRANSCRIPT_CHUNK_BYTES || !is_valid_result_utf8(app, app_length, true) ||
        !is_valid_result_utf8(text, text_length, false)) return true;

    s_result_transfer.id = 0;
    s_staged_result->status = (local_voice_result_status_t)status;
    memcpy(s_staged_result->app, app, app_length);
    s_staged_result->app[app_length] = '\0';
    memcpy(s_staged_result->text, text, text_length);
    s_staged_result->text[text_length] = '\0';
    publish_transcript_result();
    ESP_LOGI(TAG, "transcript result received: status=%d app=%d bytes=%u", status, app_length != 0,
             (unsigned)text_length);
    return true;
}

static bool queue_playback_packet(const uint8_t *payload, size_t length, bool full_rate)
{
    void *item;
    if (xRingbufferSendAcquire(s_down_ring, &item, sizeof(playback_packet_t) + length, 0) != pdTRUE) return false;
    playback_packet_t *packet = item;
    packet->full_rate = full_rate;
    memcpy(packet->opus, payload, length);
    return xRingbufferSendComplete(s_down_ring, item) == pdTRUE;
}

static void receive_voice_packet(const uint8_t *packet, size_t size, bool from_ble)
{
    if (voice_owner_blocked() || (!from_ble && !wifi_network_current())) return;
    const uint8_t *payload = packet + VOICE_FRAME_HEADER_BYTES;
    const size_t length = size - VOICE_FRAME_HEADER_BYTES;
    const uint8_t type = voice_frame_type(packet);
    if (type == VOICE_FRAME_AUDIO_DOWN) {
        const bool full_rate = (voice_frame_flags(packet) & VOICE_AUDIO_DOWN_48K_FLAG) != 0;
        if (length == 0 || length > OPUS_MAX_PACKET ||
            (full_rate && (from_ble || !atomic_load(&s_quic_link_up) || s_dec_48k == NULL))) {
            atomic_fetch_add_explicit(&s_down_invalid, 1, memory_order_relaxed);
            return;
        }
        atomic_fetch_add_explicit(&s_down_received, 1, memory_order_relaxed);
        if (!s_audio_ready) {
            atomic_fetch_add_explicit(&s_down_rejected_not_ready, 1, memory_order_relaxed);
            return;
        }
        const unsigned epoch = atomic_load(&s_down_epoch);
        xSemaphoreTake(s_down_lock, portMAX_DELAY);
        bool admitted = false;
        if (epoch != atomic_load(&s_down_epoch)) {
            atomic_fetch_add_explicit(&s_down_dropped, 1, memory_order_relaxed);
        } else if (!s_tts_enabled) {
            atomic_fetch_add_explicit(&s_down_rejected_tts_disabled, 1, memory_order_relaxed);
        } else if (capture_blocks_playback()) {
            atomic_fetch_add_explicit(&s_down_rejected_capture, 1, memory_order_relaxed);
        } else if (queue_playback_packet(payload, length, full_rate)) {
            /* Block automatic capture during playback prefill as well as audible output. */
            admitted = true;
            atomic_store_explicit(&s_readback_pending_ms, 0, memory_order_relaxed);
            s_readback_queued_ms = voice_now_ms();
        } else {
            atomic_fetch_add_explicit(&s_down_dropped, 1, memory_order_relaxed);
        }
        if (from_ble && epoch == atomic_load(&s_down_epoch)) {
            const uint32_t id = (voice_frame_flags(packet) & BLE_PLAYBACK_TRACE_FLAG) != 0
                ? voice_frame_timestamp_ms(packet) : 0;
            note_ble_playback_rx(id, epoch, (uint32_t)(esp_timer_get_time() / 1000), admitted);
        }
        xSemaphoreGive(s_down_lock);
    } else if (type == VOICE_FRAME_CONTROL && length > 0) {
        const size_t archive_prefix = sizeof(VOICE_QUIC_ARCHIVE_REQUEST) - 1;
        if (!from_ble && length > archive_prefix && memcmp(payload, VOICE_QUIC_ARCHIVE_REQUEST, archive_prefix) == 0) {
            char fields[10 + 1 + VOICE_QUIC_ARCHIVE_MASK_DIGITS + 1];
            const size_t size = length - archive_prefix;
            if (size < sizeof(fields) && memchr(payload + archive_prefix, 0, size) == NULL) {
                memcpy(fields, payload + archive_prefix, size);
                fields[size] = '\0';
                handle_wifi_archive_request(fields);
            }
            return;
        }
        if (receive_transcript_result(payload, length) || length >= 64) return;
        if (handle_clock_sync(payload, length, from_ble)) return;
        char cmd[64];
        memcpy(cmd, payload, length);
        cmd[length] = '\0';
        // Keepalive also reports mode and serves as a return-path heartbeat.
        if (strcmp(cmd, "ping") == 0) {
            if (length == sizeof("ping") - 1) {
                const uint8_t flags = voice_frame_flags(packet);
                const bool tagged = (flags & VOICE_CAPTURE_ID_FLAG) != 0;
                s_peer_pcm16_requested = !from_ble && tagged && (flags & VOICE_PING_PCM16_UP_FLAG) != 0;
                s_peer_capture_ids = tagged;
            }
            send_tts_state();
            if (!from_ble) announce_quic_audio_features();
        } else if (!from_ble && strcmp(cmd, "backend_goodbye") == 0) {
            drop_wifi_voice_peer("backend_goodbye");
            ESP_LOGI(TAG, "Wi-Fi voice peer closed");
        } else if (!from_ble && strcmp(cmd, "wifi_diag_request") == 0 && strlen(cmd) == length) {
            char diagnostics[480];
            const size_t size = local_voice_wifi_diagnostics(diagnostics, sizeof(diagnostics));
            if (size != 0 && size < sizeof(diagnostics)) {
                send_frame(VOICE_FRAME_CONTROL, voice_capability_flags(), diagnostics, (uint16_t)size);
            }
        } else if (!from_ble && strncmp(cmd, "vad_audio_nack:", sizeof("vad_audio_nack:") - 1) == 0) {
            if (strlen(cmd) == length) handle_wifi_audio_nack(cmd + sizeof("vad_audio_nack:") - 1);
        } else if (!from_ble && strncmp(cmd, "vad_capture_finish:", sizeof("vad_capture_finish:") - 1) == 0) {
            if (strlen(cmd) == length) handle_quic_capture_finish(cmd + sizeof("vad_capture_finish:") - 1);
        } else if (!from_ble && strcmp(cmd, VOICE_QUIC_ARCHIVE_ENABLE) == 0 && strlen(cmd) == length) {
            atomic_store(&s_peer_archive, s_archive_buffer != NULL);
        } else {
            handle_ctrl(cmd);
        }
    }
}

static void send_hello(const char *transport)
{
    /* The wire rate describes host decode and the native-rate PCM16 option. */
    char hello[144];
    const int length = snprintf(hello, sizeof(hello),
        "{\"device\":\"amoled-1.75c\",\"rate\":%d,\"down_rate\":%d,\"ch\":%d,"
        "\"codec\":\"opus\",\"frame_ms\":%d,\"transport\":\"%s\"}",
        UPLINK_RATE, VOICE_RATE, CHANNELS, FRAME_MS, transport);
    s_result_transfer.id = 0;
    if (length > 0 && (size_t)length < sizeof(hello)) {
        uint8_t flags = strcmp(transport, "ble") != 0 ? CAPTURE_REPORT_FLAG : 0;
        flags |= voice_capability_flags();
        send_frame(VOICE_FRAME_HELLO, flags, hello, (uint16_t)length);
    }
    send_tts_state();
    announce_quic_audio_features();
    if (s_result_storage != NULL) send_ctrl("assistant_streaming:1");
}

static bool is_voice_ping(const uint8_t *packet, size_t size)
{
    static const char ping[] = "ping";
    return voice_frame_type(packet) == VOICE_FRAME_CONTROL && size == VOICE_FRAME_HEADER_BYTES + sizeof(ping) - 1 &&
        memcmp(packet + VOICE_FRAME_HEADER_BYTES, ping, sizeof(ping) - 1) == 0;
}

/* Only a live backend can claim BLE voice. The paired relay may set the clock
 * independently, and an active Wi-Fi turn keeps its transport until it ends. */
static void net_task(void *arg)
{
    if (!wait_for_audio_startup(arg)) {
        vTaskDelete(NULL);
        return;
    }
#ifdef VOICE_VOICE_TASK_PROFILE
    atomic_store(&s_profile_tasks[PROFILE_NET], xTaskGetCurrentTaskHandle());
#endif
    static uint8_t packet[BLE_VOICE_MAX_FRAME_BYTES];
    int64_t last_ble_rx_ms = 0;
    uint32_t last_vad_poll_ms = 0;

    while (1) {
        apply_wifi_network_state();
        if (voice_owner_blocked()) {
            voice_quic_set_suspended(true);
            vTaskDelay(pdMS_TO_TICKS(NET_IDLE_POLL_MS));
            continue;
        }
        const bool ble_connected = ble_voice_is_connected();
        // Wait for packets directly once BLE owns the session. The timeout
        // keeps control retries running even when the receive queue is empty.
        const TickType_t ble_wait = atomic_load(&s_ble_link_up) ? pdMS_TO_TICKS(BLE_ACTIVE_RX_WAIT_MS) : 0;
        size_t ble_size = 0;
        const bool got_ble_packet = ble_connected &&
            ble_voice_receive(packet, sizeof(packet), &ble_size, ble_wait) == ESP_OK &&
            valid_voice_packet(packet, ble_size);
        const int64_t now_ms = esp_timer_get_time() / 1000;
        expire_assistant_wait((uint32_t)now_ms);
        if (got_ble_packet && !s_ble_link_up) {
            const bool clock_sync = voice_frame_type(packet) == VOICE_FRAME_CONTROL &&
                handle_clock_sync(packet + VOICE_FRAME_HEADER_BYTES, ble_size - VOICE_FRAME_HEADER_BYTES, true);
            const bool wifi_busy = wifi_voice_link_up() &&
                (local_voice_recording() || local_voice_processing() || local_voice_speaking());
            if (!clock_sync && !wifi_busy && is_voice_ping(packet, ble_size)) {
                if (voice_link_up()) send_ctrl("link_lost");
                atomic_store(&s_quic_link_up, false);
                voice_quic_set_suspended(true);
                reset_voice_audio();
                s_peer_capture_ids = (voice_frame_flags(packet) & VOICE_CAPTURE_ID_FLAG) != 0;
                atomic_store(&s_ble_link_up, true);
                ESP_LOGI(TAG, "BLE voice peer connected");
                send_hello("ble");
            }
        }
        if (got_ble_packet && s_ble_link_up) {
            last_ble_rx_ms = now_ms;
            receive_voice_packet(packet, ble_size, true);
        } else if (atomic_load(&s_ble_link_up) &&
                   (!ble_connected || now_ms - last_ble_rx_ms > 10000)) {
            if (ble_connected) send_ctrl("link_lost");
            atomic_store(&s_ble_link_up, false);
            reset_voice_audio();
            ESP_LOGI(TAG, "BLE voice peer disconnected");
        }
        retry_vad_capture_start();
        retry_capture_release(now_ms);
        service_wifi_audio_repair();
        const uint32_t ended_ms = s_vad_ended_ms;
        if (local_voice_listening_armed() && !s_talking && !s_release_pending &&
            (uint32_t)now_ms - last_vad_poll_ms >= VAD_STATUS_POLL_MS &&
            (ended_ms == 0 || (uint32_t)now_ms - ended_ms >= VAD_STATUS_POLL_MS)) {
            last_vad_poll_ms = (uint32_t)now_ms;
            send_ctrl(vad_status_command(auto_assistant()));
        }

        if (atomic_load(&s_ble_link_up)) continue;

        if (!wifi_network_current()) {
            voice_quic_set_suspended(true);
            vTaskDelay(pdMS_TO_TICKS(NET_IDLE_POLL_MS));
            continue;
        }

        voice_quic_set_suspended(false);
        if (!voice_quic_connected()) {
            if (atomic_exchange(&s_quic_link_up, false)) {
                reset_voice_audio();
                ESP_LOGI(TAG, "QUIC voice peer disconnected");
            }
            vTaskDelay(pdMS_TO_TICKS(NET_IDLE_POLL_MS));
            continue;
        }

        size_t size;
        for (unsigned count = 0; count < 8; ++count) {
            if (voice_quic_receive(packet, sizeof(packet), &size) != ESP_OK || !wifi_network_current()) break;
            if (!atomic_exchange(&s_quic_link_up, true)) {
                ESP_LOGI(TAG, "QUIC voice peer connected");
                send_hello("quic");
            }
            receive_voice_packet(packet, size, false);
        }
        vTaskDelay(pdMS_TO_TICKS(QUIC_ACTIVE_POLL_MS));
    }
}

/* Micro-opus uses the shared pseudostack in this build. The workers keep
 * their task stacks in PSRAM and serialize codec calls with s_opus_lock. */
static bool start_opus_thread(void *(*fn)(void *), const char *name, int prio, EventGroupHandle_t startup)
{
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.stack_size = 8 * 1024;
    // The Opus workers do no flash writes. Keep their stacks in PSRAM so
    // audio and BLE controller DMA can share the internal memory pool.
    cfg.stack_alloc_caps = PSRAM_STACK_CAPS;
    cfg.prio = prio;
    cfg.thread_name = name;
    cfg.pin_to_core = AUDIO_CORE;
    const esp_err_t err = esp_pthread_set_cfg(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_pthread_set_cfg(%s): %s", name, esp_err_to_name(err));
        return false;
    }
    pthread_t thread;
    const int rc = pthread_create(&thread, NULL, fn, startup);
    if (rc != 0) {
        ESP_LOGE(TAG, "pthread_create(%s): %d", name, rc);
        return false;
    }
    pthread_detach(thread);
    return true;
}

static esp_err_t start_audio_devices(int gain_db)
{
    ESP_RETURN_ON_ERROR(board_audio_open(&s_spk, &s_mic), TAG, "board audio initialization");
    const uint16_t mic_channels = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0) | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1);
    const float gain = gain_db == 33 ? 34.5f : (float)gain_db;
    ESP_RETURN_ON_ERROR(esp_codec_dev_set_in_channel_gain(s_mic, mic_channels, gain),
                        TAG, "microphone gain");
    atomic_store_explicit(&s_mic_gain_db, gain_db, memory_order_relaxed);
    ESP_LOGI(TAG, "ES7210 stereo microphone gain: %.1f dB", (double)gain);
    s_opus_pcm = heap_caps_malloc(sizeof(*s_opus_pcm) * BOARD_AUDIO_CAPTURE_VALUES,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(s_opus_pcm != NULL, ESP_ERR_NO_MEM, TAG, "allocate stereo PCM16 workspace");
    s_uplink_wiener = heap_caps_malloc(sizeof(*s_uplink_wiener), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(s_uplink_wiener != NULL, ESP_ERR_NO_MEM, TAG, "allocate stereo Wiener workspace");
    stereo_wiener_48k_init(s_uplink_wiener);
    ESP_LOGI(TAG, "uplink: %d Hz PCM24 stereo, spatial_filter=board_wiener_48k; PCM16 stereo to sender", UPLINK_RATE);
    return opus_start();
}

/* A short startup capture checks the two microphones before mixing or
 * encoding. Audio stays in the existing scratch buffers and is discarded. */
static void log_microphone_self_test(void)
{
    if (board_audio_set_capture_active(true) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "microphone self-test could not start capture");
        return;
    }

    int64_t sum[2] = {0};
    int64_t square[2] = {0};
    int64_t cross = 0;
    unsigned peak[2] = {0};
    unsigned count = 0;
    uint32_t epoch;
    for (unsigned block = 0; block < VAD_RX_WARMUP_FRAMES + 8; ++block) {
        if (board_audio_read(s_mic_frame->pcm24, NULL, &epoch) != ESP_CODEC_DEV_OK) break;
        if (block < VAD_RX_WARMUP_FRAMES) continue;

        int16_t *samples = s_opus_pcm;
        board_audio_unpack_capture(s_mic_frame->pcm24, samples, UPLINK_SAMPLES);
        for (unsigned i = 0; i < UPLINK_SAMPLES; ++i) {
            const int left = samples[2 * i];
            const int right = samples[2 * i + 1];
            sum[0] += left;
            sum[1] += right;
            square[0] += left * left;
            square[1] += right * right;
            cross += left * right;
            if ((unsigned)abs(left) > peak[0]) peak[0] = (unsigned)abs(left);
            if ((unsigned)abs(right) > peak[1]) peak[1] = (unsigned)abs(right);
        }
        count += UPLINK_SAMPLES;
    }
    if (board_audio_set_capture_active(false) != ESP_CODEC_DEV_OK)
        ESP_LOGW(TAG, "microphone self-test could not pause capture");
    if (count == 0) {
        ESP_LOGW(TAG, "microphone self-test did not read a sample block");
        return;
    }

    const double dc_left = (double)sum[0] / count;
    const double dc_right = (double)sum[1] / count;
    const double var_left = (double)square[0] / count - dc_left * dc_left;
    const double var_right = (double)square[1] / count - dc_right * dc_right;
    const double cov = (double)cross / count - dc_left * dc_right;
    const double corr = var_left > 0 && var_right > 0 ? cov / sqrt(var_left * var_right) : 0.0;
    const double scale = (double)count * 32768.0 * 32768.0;
    const double level_left = square[0] > 0 ? 10.0 * log10((double)square[0] / scale) : -100.0;
    const double level_right = square[1] > 0 ? 10.0 * log10((double)square[1] / scale) : -100.0;
    ESP_LOGI(TAG, "microphone self-test: L %.1f dBFS peak %u dc %.1f, R %.1f dBFS peak %u dc %.1f, corr %.2f, %u frames",
             level_left, peak[0], dc_left, level_right, peak[1], dc_right, corr, count);
}

static bool start_audio_workers(void)
{
    /* The workers wait here until startup has either committed or failed. */
    static StaticEventGroup_t startup_storage;
    EventGroupHandle_t startup = xEventGroupCreateStatic(&startup_storage);
    bool ready = xTaskCreatePinnedToCore(net_task, "voice_net", 6144, startup, 6, NULL, 0) == pdPASS;
    if (!ready) ESP_LOGE(TAG, "could not start local voice network task");
    ready = ready && start_opus_thread(spk_task, "opus_spk", 7, startup) &&
            start_opus_thread(tx_task, "opus_tx", 6, startup);
    if (ready && xTaskCreatePinnedToCoreWithCaps(mic_task, "mic", 4096, startup, 8, NULL,
                                                 AUDIO_CORE, PSRAM_STACK_CAPS) != pdPASS) {
        ESP_LOGE(TAG, "could not start microphone task");
        ready = false;
    }
    if (ready) {
        xSemaphoreTake(s_volume_lock, portMAX_DELAY);
        const int rc = esp_codec_dev_set_out_vol(s_spk, s_volume);
        if (rc != ESP_CODEC_DEV_OK) ESP_LOGE(TAG, "initial speaker volume rc=%d", rc);
        ready = rc == ESP_CODEC_DEV_OK;
        s_audio_ready = ready;
        xSemaphoreGive(s_volume_lock);
    }
    xEventGroupSetBits(startup, AUDIO_STARTUP_DONE);
    return ready;
}

static void close_audio_devices(void)
{
    if (s_enc != NULL) opus_encoder_destroy(s_enc);
    if (s_dec != NULL) opus_decoder_destroy(s_dec);
    s_enc = NULL;
    s_dec = NULL;
    heap_caps_free(s_dec_48k);
    heap_caps_free(s_playback_48k_pcm);
    s_dec_48k = NULL;
    s_playback_48k_pcm = NULL;
    heap_caps_free(s_opus_pcm);
    s_opus_pcm = NULL;
    heap_caps_free(s_uplink_wiener);
    s_uplink_wiener = NULL;
    board_audio_close();
    s_spk = NULL;
    s_mic = NULL;
}

static void release_audio_buffers(void)
{
    heap_caps_free(s_archive_buffer);
    s_archive_buffer = NULL;
    s_archive_frame_sizes = NULL;
    if (s_archive_lock != NULL) {
        vSemaphoreDelete(s_archive_lock);
        s_archive_lock = NULL;
    }
    heap_caps_free(s_mic_frame);
    s_mic_frame = NULL;
    if (s_up_ring != NULL) {
        vRingbufferDeleteWithCaps(s_up_ring);
        s_up_ring = NULL;
    }
    if (s_down_ring != NULL) {
        vRingbufferDeleteWithCaps(s_down_ring);
        s_down_ring = NULL;
    }
    if (s_down_lock != NULL) {
        vSemaphoreDelete(s_down_lock);
        s_down_lock = NULL;
    }
    if (s_tx_lock != NULL) {
        vSemaphoreDelete(s_tx_lock);
        s_tx_lock = NULL;
    }
    if (s_capture_lock != NULL) {
        vSemaphoreDelete(s_capture_lock);
        s_capture_lock = NULL;
    }
    if (s_opus_lock != NULL) {
        vSemaphoreDelete(s_opus_lock);
        s_opus_lock = NULL;
    }
    heap_caps_free(s_wifi_repair_cache);
    s_wifi_repair_cache = NULL;
    if (s_wifi_repair_lock != NULL) {
        vSemaphoreDelete(s_wifi_repair_lock);
        s_wifi_repair_lock = NULL;
    }
    heap_caps_free(s_result_storage);
    s_result_storage = NULL;
    s_latest_result = NULL;
    s_staged_result = NULL;
}

esp_err_t local_voice_start(int volume, int mic_gain_db)
{
    if (s_audio_ready) return ESP_ERR_INVALID_STATE;
    if (volume < 0 || volume > 100 || mic_gain_db < 0 || mic_gain_db > 36)
        return ESP_ERR_INVALID_ARG;

    s_volume = volume;
    beep_init();
    // At INFO each notification can saturate the console on voice traffic.
    esp_log_level_set("NimBLE", ESP_LOG_WARN);
    static StaticSemaphore_t volume_lock_storage;
    s_volume_lock = xSemaphoreCreateMutexStatic(&volume_lock_storage);
    s_tx_lock = xSemaphoreCreateMutex();
    s_capture_lock = xSemaphoreCreateMutex();
    s_opus_lock = xSemaphoreCreateMutex();
    static StaticSemaphore_t result_lock_storage;
    s_result_lock = xSemaphoreCreateMutexStatic(&result_lock_storage);

    const UBaseType_t ring_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    const size_t archive_index_bytes = VOICE_QUIC_ARCHIVE_MAX_FRAMES * sizeof(*s_archive_frame_sizes);
    s_archive_buffer = heap_caps_malloc(VOICE_QUIC_ARCHIVE_MAX_BYTES + archive_index_bytes, ring_caps);
    if (s_archive_buffer != NULL) {
        s_archive_lock = xSemaphoreCreateMutex();
        if (s_archive_lock == NULL) {
            heap_caps_free(s_archive_buffer);
            s_archive_buffer = NULL;
        } else {
            s_archive_frame_sizes = (uint16_t *)(s_archive_buffer + VOICE_QUIC_ARCHIVE_MAX_BYTES);
        }
    }
    if (s_archive_buffer == NULL) ESP_LOGW(TAG, "reliable capture archive unavailable: could not allocate PSRAM");
    s_wifi_repair_cache = heap_caps_calloc(WIFI_REPAIR_CACHE_FRAMES, sizeof(*s_wifi_repair_cache), ring_caps);
    if (s_wifi_repair_cache != NULL) {
        s_wifi_repair_lock = xSemaphoreCreateMutex();
        if (s_wifi_repair_lock == NULL) {
            heap_caps_free(s_wifi_repair_cache);
            s_wifi_repair_cache = NULL;
        }
    }
    if (s_wifi_repair_cache == NULL) ESP_LOGW(TAG, "Wi-Fi audio repair unavailable: could not allocate cache");
    s_result_storage = heap_caps_calloc(2, sizeof(*s_result_storage), ring_caps);
    if (s_result_storage != NULL) {
        s_latest_result = &s_result_storage[0];
        s_staged_result = &s_result_storage[1];
    } else {
        ESP_LOGW(TAG, "transcript history unavailable: could not allocate PSRAM");
    }
    s_mic_frame = heap_caps_calloc(1, sizeof(*s_mic_frame), MIC_STORAGE_CAPS);
    s_up_ring = xRingbufferCreateWithCaps(sizeof(mic_frame_t) * 16, RINGBUF_TYPE_NOSPLIT, MIC_STORAGE_CAPS);
    s_down_ring = xRingbufferCreateWithCaps((sizeof(playback_packet_t) + OPUS_MAX_PACKET) * 16,
                                            RINGBUF_TYPE_NOSPLIT, ring_caps);
    s_down_lock = xSemaphoreCreateMutex();
    if (s_tx_lock == NULL || s_capture_lock == NULL || s_opus_lock == NULL ||
        s_mic_frame == NULL || s_up_ring == NULL || s_down_ring == NULL || s_down_lock == NULL) {
        ESP_LOGE(TAG, "could not allocate local voice resources");
        release_audio_buffers();
        return ESP_ERR_NO_MEM;
    }

    esp_err_t error = start_audio_devices(mic_gain_db);
    if (error == ESP_OK) {
        log_microphone_self_test();
#if defined(VOICE_VOICE_FRAME_PROFILE) && CONFIG_IDF_TARGET_ESP32S3
        board_audio_profile_fir();
#endif
        if (!start_audio_workers()) error = ESP_FAIL;
    }
    if (error != ESP_OK) {
        close_audio_devices();
        release_audio_buffers();
        return error;
    }

    const esp_err_t ble_error = ble_voice_init();
    if (ble_error != ESP_OK) {
        ESP_LOGW(TAG, "BLE voice unavailable: %s", esp_err_to_name(ble_error));
    }
    const esp_err_t quic_error = voice_quic_start();
    if (quic_error == ESP_ERR_NOT_SUPPORTED)
        ESP_LOGI(TAG, "QUIC support is built in; configure the local trust settings to use it");
    else if (quic_error != ESP_OK)
        ESP_LOGW(TAG, "QUIC voice unavailable: %s", esp_err_to_name(quic_error));
#ifdef VOICE_VOICE_FRAME_PROFILE
    const unsigned telemetry_stack_bytes = 6144;
#else
    const unsigned telemetry_stack_bytes = 4096;
#endif
    if (xTaskCreateWithCaps(telemetry_task, "voice_stats", telemetry_stack_bytes, NULL, 2, NULL, PSRAM_STACK_CAPS) != pdPASS)
        ESP_LOGW(TAG, "could not start local voice telemetry task");

    ESP_LOGI(TAG, "local voice started (BLE, Wi-Fi QUIC)");
    return ESP_OK;
}

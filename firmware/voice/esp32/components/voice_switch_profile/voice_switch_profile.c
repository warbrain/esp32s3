#include "voice_switch_profile.h"

#include <string.h>

#include "esp_attr.h"
#include "esp_timer.h"
#include "esp_trace_registry.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_trace_freertos_impl.h"

enum { PROFILE_CORE = configNUMBER_OF_CORES - 1 };

/* Index zero is reserved for unrecognized or absent peers. These are task
 * names from Voice and the ESP-IDF system tasks, never user-provided text. */
static const char *const s_peer_names[] = {
    "-", "mic", "opus_spk", "voice_net", "voice_quic", "voice_stats", "tcpip", "mdns",
    "wifi", "nimble_host", "esp_timer", "lcd_send", "lvgl", "ipc1", "IDLE1",
};
enum { PEER_IDS = sizeof(s_peer_names) / sizeof(s_peer_names[0]) };

/* Creation, deletion and context switches are serialized by the FreeRTOS
 * kernel lock. The cache-off switch hooks read only these pointers in DRAM. */
static DRAM_ATTR const void *s_known_peers[PEER_IDS];

typedef struct {
    const void *task;
    uint32_t started;
    uint32_t departed;
    uint32_t off_task_us;
    uint32_t switches;
    uint32_t irq_started;
    uint32_t irq_us;
    uint32_t irqs;
    uint32_t peer_since;
    uint32_t peer_slices;
    uint32_t peer_us[PEER_IDS];
    unsigned irq_depth;
    uint8_t peer_id;
    bool active;
    bool running;
    bool other_task;
    bool invalid;
} profile_span_t;

/* Hooks on other cores return before touching this core-local span. */
static DRAM_ATTR volatile profile_span_t s_span;

static esp_err_t init_encoder(esp_trace_encoder_t *encoder, const void *configuration)
{
    (void)encoder;
    (void)configuration;
    return ESP_OK;
}

static esp_err_t write_encoder(esp_trace_encoder_t *encoder, const void *data, size_t size, uint32_t timeout)
{
    (void)encoder;
    (void)data;
    (void)size;
    (void)timeout;
    return ESP_ERR_NOT_SUPPORTED;
}

/* ESP Trace early init requires a registered encoder. The timing hooks only
 * update the DRAM span and do not emit trace packets. */
static const esp_trace_encoder_vtable_t s_encoder = {
    .init = init_encoder,
    .write = write_encoder,
};
ESP_TRACE_REGISTER_ENCODER("ext", &s_encoder);

static inline __attribute__((always_inline)) uint32_t clock_us(void)
{
    return (uint32_t)esp_timer_get_time();
}

void voice_switch_profile_task_created(const void *task, const char *name)
{
    for (unsigned id = 1; id < PEER_IDS; ++id) {
        if (strcmp(name, s_peer_names[id]) == 0) {
            if (s_known_peers[id] == NULL) s_known_peers[id] = task;
            return;
        }
    }
}

void voice_switch_profile_task_deleted(const void *task)
{
    for (unsigned id = 1; id < PEER_IDS; ++id) {
        if (s_known_peers[id] == task) {
            s_known_peers[id] = NULL;
            return;
        }
    }
}

const char *voice_switch_profile_peer_name(uint8_t task_id)
{
    return s_peer_names[task_id < PEER_IDS ? task_id : 0];
}

void voice_switch_profile_begin(void)
{
    const UBaseType_t interrupt_state = portSET_INTERRUPT_MASK_FROM_ISR();
    if (portGET_CORE_ID() == PROFILE_CORE) {
        const void *task = xTaskGetCurrentTaskHandle();
        if (!s_span.active) {
            s_span = (profile_span_t){.task = task, .active = true, .running = true};
            s_span.started = clock_us();
        } else if (task == s_span.task) {
            s_span.invalid = true;
        }
    }
    portCLEAR_INTERRUPT_MASK_FROM_ISR(interrupt_state);
}

voice_switch_profile_sample_t voice_switch_profile_end(void)
{
    voice_switch_profile_sample_t sample = {0};
    uint32_t peer_us[PEER_IDS];
    const UBaseType_t interrupt_state = portSET_INTERRUPT_MASK_FROM_ISR();
    if (portGET_CORE_ID() == PROFILE_CORE && s_span.active && xTaskGetCurrentTaskHandle() == s_span.task) {
        sample.wall_us = clock_us() - s_span.started;
        s_span.active = false;
        sample.off_task_us = s_span.off_task_us;
        sample.switches = s_span.switches;
        sample.irq_us = s_span.irq_us;
        sample.irqs = s_span.irqs;
        sample.peer_slices = s_span.peer_slices;
        sample.valid = !s_span.invalid && s_span.running && s_span.irq_depth == 0 &&
            sample.off_task_us <= sample.wall_us && sample.irq_us <= sample.wall_us - sample.off_task_us;
        if (sample.valid) {
            for (unsigned id = 1; id < PEER_IDS; ++id) peer_us[id] = s_span.peer_us[id];
        }
    }
    portCLEAR_INTERRUPT_MASK_FROM_ISR(interrupt_state);
    if (!sample.valid) return sample;

    uint32_t known_us = 0;
    for (unsigned id = 1; id < PEER_IDS; ++id) {
        const uint32_t us = peer_us[id];
        known_us += us;
        if (us > sample.peers[0].scheduled_us) {
            sample.peers[1] = sample.peers[0];
            sample.peers[0] = (voice_switch_profile_peer_t){.task_id = id, .scheduled_us = us};
        } else if (us > sample.peers[1].scheduled_us) {
            sample.peers[1] = (voice_switch_profile_peer_t){.task_id = id, .scheduled_us = us};
        }
    }
    if (known_us > sample.off_task_us) {
        sample.valid = false;
        return sample;
    }
    sample.other_known_us = known_us - sample.peers[0].scheduled_us - sample.peers[1].scheduled_us;
    sample.unknown_us = sample.off_task_us - known_us;
    return sample;
}

void IRAM_ATTR voice_switch_profile_task_out(const void *task, int core)
{
    if (core != PROFILE_CORE || !s_span.active) return;
    if (!s_span.running) {
        if (s_span.peer_id != 0) {
            s_span.peer_us[s_span.peer_id] += clock_us() - s_span.peer_since;
            s_span.peer_id = 0;
        }
        return;
    }
    if (task != s_span.task) return;
    const uint32_t now = clock_us();
    if (s_span.irq_depth != 0) {
        /* A traced handler may yield directly to the scheduler. */
        s_span.irq_us += now - s_span.irq_started;
        s_span.irq_depth = 0;
    }
    s_span.departed = now;
    s_span.other_task = false;
    s_span.running = false;
}

void IRAM_ATTR voice_switch_profile_task_in(const void *task, int core)
{
    if (core != PROFILE_CORE || !s_span.active || s_span.running) return;
    if (task != s_span.task) {
        s_span.other_task = true;
        ++s_span.peer_slices;
        for (unsigned id = 1; id < PEER_IDS; ++id) {
            if (s_known_peers[id] == task) {
                s_span.peer_since = clock_us();
                s_span.peer_id = id;
                break;
            }
        }
        return;
    }
    if (s_span.other_task) {
        s_span.off_task_us += clock_us() - s_span.departed;
        ++s_span.switches;
    }
    s_span.running = true;
}

void IRAM_ATTR voice_switch_profile_irq_enter(int core)
{
    if (core != PROFILE_CORE || !s_span.active || !s_span.running) return;
    const UBaseType_t interrupt_state = portSET_INTERRUPT_MASK_FROM_ISR();
    if (s_span.irq_depth++ == 0) s_span.irq_started = clock_us();
    ++s_span.irqs;
    portCLEAR_INTERRUPT_MASK_FROM_ISR(interrupt_state);
}

void IRAM_ATTR voice_switch_profile_irq_exit(int core)
{
    if (core != PROFILE_CORE || !s_span.active || !s_span.running) return;
    const UBaseType_t interrupt_state = portSET_INTERRUPT_MASK_FROM_ISR();
    if (s_span.irq_depth != 0 && --s_span.irq_depth == 0) {
        s_span.irq_us += clock_us() - s_span.irq_started;
    }
    portCLEAR_INTERRUPT_MASK_FROM_ISR(interrupt_state);
}

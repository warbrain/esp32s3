#include "voice_history.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "voice_avatar.h"
#include "voice_settings.h"

enum { HISTORY_COUNT = 8, HISTORY_WRITE_STACK = 4096, DUPLICATE_WINDOW_MS = 1200 };
enum history_lifecycle { HISTORY_IDLE, HISTORY_ERASING, HISTORY_STARTED };
#define HISTORY_DIR "/files/.voice-history"
#define HISTORY_TEMP HISTORY_DIR "/pending"
#define HISTORY_MAGIC UINT32_C(0x31524856)
#define HISTORY_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

/* Store one compact record per file. The persistent serial restores order
 * after a reboot and rotates slot replacements on the wear-leveled partition. */
typedef struct {
    uint64_t serial;
    uint32_t magic;
    uint32_t checksum;
    uint32_t text_bytes;
    uint16_t app_bytes;
    uint16_t status;
} history_header_t;

typedef struct {
    history_header_t header;
    uint32_t revision;
    uint32_t received_ms;
    char app[LOCAL_VOICE_RESULT_APP_MAX + 1];
    char text[];
} history_entry_t;

_Static_assert(sizeof(history_header_t) == 24, "unexpected history file header");

static StaticSemaphore_t s_lock_storage;
static SemaphoreHandle_t s_lock;
static _Atomic(TaskHandle_t) s_writer;
static atomic_bool s_ready;
static atomic_bool s_blocked;
static atomic_int s_lifecycle;
static atomic_uint s_revision;
static history_entry_t *s_entries[HISTORY_COUNT];
static unsigned s_count;

static uint32_t next_revision(void)
{
    uint32_t revision = atomic_load(&s_revision) + 1;
    if (revision == 0) revision = 1;
    atomic_store(&s_revision, revision);
    return revision;
}

static uint32_t append_checksum(uint32_t hash, const void *data, size_t bytes)
{
    const uint8_t *sample = data;
    for (size_t i = 0; i < bytes; ++i) hash = (hash ^ sample[i]) * UINT32_C(16777619);
    return hash;
}

static uint32_t record_checksum(history_header_t header, const char *app, const char *text)
{
    header.checksum = 0;
    uint32_t hash = append_checksum(UINT32_C(2166136261), &header, sizeof(header));
    hash = append_checksum(hash, app, header.app_bytes);
    return append_checksum(hash, text, header.text_bytes);
}

static void record_path(char path[64], unsigned slot)
{
    snprintf(path, 64, HISTORY_DIR "/%u", slot);
}

void voice_history_set_blocked(bool blocked)
{
    atomic_store(&s_blocked, blocked);
}

static bool erase_record(const char *path)
{
    if (unlink(path) == 0 || errno == ENOENT) return true;
    ESP_LOGW("voice_history", "history erase failed: errno=%d", errno);
    return false;
}

bool voice_history_erase_at_boot(void)
{
    int expected = HISTORY_IDLE;
    if (!atomic_compare_exchange_strong(&s_lifecycle, &expected, HISTORY_ERASING)) return false;

    bool erased = voice_avatar_files_mount();
    if (erased) {
        for (unsigned slot = 0; slot < HISTORY_COUNT; ++slot) {
            char path[64];
            record_path(path, slot);
            if (!erase_record(path)) erased = false;
        }
        if (!erase_record(HISTORY_TEMP)) erased = false;
    }
    atomic_store(&s_lifecycle, HISTORY_IDLE);
    return erased;
}

static history_entry_t *load_record(unsigned slot)
{
    char path[64];
    record_path(path, slot);
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    history_header_t header;
    history_entry_t *entry = NULL;
    if (fread(&header, sizeof(header), 1, file) == 1 && header.magic == HISTORY_MAGIC &&
        header.serial != 0 && header.serial % HISTORY_COUNT == slot &&
        header.app_bytes <= LOCAL_VOICE_RESULT_APP_MAX && header.text_bytes > 0 &&
        header.text_bytes <= LOCAL_VOICE_RESULT_TEXT_MAX && header.status >= LOCAL_VOICE_RESULT_WRITTEN &&
        header.status <= LOCAL_VOICE_RESULT_NOT_WRITTEN) {
        entry = heap_caps_malloc(sizeof(*entry) + header.text_bytes + 1, HISTORY_CAPS);
        if (entry) {
            entry->header = header;
            entry->received_ms = 0;
            if (fread(entry->app, 1, header.app_bytes, file) != header.app_bytes ||
                fread(entry->text, 1, header.text_bytes, file) != header.text_bytes ||
                fgetc(file) != EOF || ferror(file) ||
                memchr(entry->app, '\0', header.app_bytes) || memchr(entry->text, '\0', header.text_bytes) ||
                record_checksum(header, entry->app, entry->text) != header.checksum) {
                free(entry);
                entry = NULL;
            } else {
                entry->app[header.app_bytes] = '\0';
                entry->text[header.text_bytes] = '\0';
            }
        }
    }
    fclose(file);
    return entry;
}

static bool save_record(history_header_t header, const char *app, const char *text)
{
    char path[64];
    record_path(path, header.serial % HISTORY_COUNT);
    header.checksum = record_checksum(header, app, text);
    FILE *file = fopen(HISTORY_TEMP, "wb");
    if (!file) return false;
    const bool written = fwrite(&header, sizeof(header), 1, file) == 1 &&
        fwrite(app, 1, header.app_bytes, file) == header.app_bytes &&
        fwrite(text, 1, header.text_bytes, file) == header.text_bytes;
    if (fclose(file) == 0 && written && rename(HISTORY_TEMP, path) == 0) return true;
    unlink(HISTORY_TEMP);
    return false;
}

static uint64_t load_history(void)
{
    history_entry_t *loaded[HISTORY_COUNT];
    unsigned count = 0;
    for (unsigned slot = 0; slot < HISTORY_COUNT; ++slot) {
        history_entry_t *entry = load_record(slot);
        if (!entry) continue;
        unsigned position = count++;
        while (position > 0 && loaded[position - 1]->header.serial < entry->header.serial) {
            loaded[position] = loaded[position - 1];
            --position;
        }
        loaded[position] = entry;
    }
    const uint64_t newest = count ? loaded[0]->header.serial : 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (unsigned i = 0; i < count; ++i) {
        if (atomic_load(&s_blocked) || s_count == HISTORY_COUNT) free(loaded[i]);
        else {
            loaded[i]->revision = next_revision();
            s_entries[s_count++] = loaded[i];
        }
    }
    xSemaphoreGive(s_lock);
    return newest;
}

static bool copy_pending(uint64_t *serial, history_header_t *header, char *app, char *text)
{
    bool copied = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (unsigned i = atomic_load(&s_blocked) ? 0 : s_count; i > 0; --i) {
        history_entry_t *entry = s_entries[i - 1];
        if (entry->header.serial != 0) continue;
        entry->header.serial = ++*serial;
        *header = entry->header;
        memcpy(app, entry->app, header->app_bytes);
        memcpy(text, entry->text, header->text_bytes);
        copied = true;
        break;
    }
    xSemaphoreGive(s_lock);
    return copied;
}

static void history_writer(void *arg)
{
    (void)arg;
    if (!voice_avatar_files_mount() || (mkdir(HISTORY_DIR, 0700) != 0 && errno != EEXIST)) {
        ESP_LOGW("voice_history", "history storage unavailable");
        for (;;) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
    uint64_t serial = load_history();
    char *text = heap_caps_malloc(LOCAL_VOICE_RESULT_TEXT_MAX, HISTORY_CAPS);
    if (!text) {
        ESP_LOGW("voice_history", "history writer has insufficient memory");
        for (;;) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
    unlink(HISTORY_TEMP);
    bool last_saved = true;
    for (;;) {
        history_header_t header;
        char app[LOCAL_VOICE_RESULT_APP_MAX];
        while (copy_pending(&serial, &header, app, text)) {
            const bool saved = save_record(header, app, text);
            if (last_saved && !saved) ESP_LOGW("voice_history", "could not save a history record");
            last_saved = saved;
            taskYIELD();
        }
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}

void voice_history_start(void)
{
    if (atomic_load(&s_ready) || atomic_load(&s_blocked)) return;
    int expected = HISTORY_IDLE;
    if (!atomic_compare_exchange_strong(&s_lifecycle, &expected, HISTORY_STARTED)) return;
    if (atomic_load(&s_blocked)) {
        atomic_store(&s_lifecycle, HISTORY_IDLE);
        return;
    }
    s_lock = xSemaphoreCreateMutexStatic(&s_lock_storage);
    if (!s_lock) {
        atomic_store(&s_lifecycle, HISTORY_IDLE);
        return;
    }
    TaskHandle_t writer = NULL;
    if (xTaskCreate(history_writer, "voice_history", HISTORY_WRITE_STACK, NULL, 2, &writer) != pdPASS) {
        ESP_LOGW("voice_history", "could not start history storage");
    } else {
        atomic_store(&s_writer, writer);
    }
    atomic_store(&s_ready, true);
}

static bool duplicate(const history_entry_t *previous, const history_entry_t *entry)
{
    return previous && previous->received_ms != 0 &&
        (uint32_t)(entry->received_ms - previous->received_ms) <= DUPLICATE_WINDOW_MS &&
        previous->header.status == entry->header.status && strcmp(previous->app, entry->app) == 0 &&
        strcmp(previous->text, entry->text) == 0;
}

void voice_history_append(const local_voice_result_t *result)
{
    if (atomic_load(&s_blocked) || !atomic_load(&s_ready) || !voice_settings_show_recent_transcript()) return;
    const char *app = result->app;
    const char *text = result->text;
    if (strcmp(app, "@assistant.partial") == 0) return;
    if (strncmp(app, "@assistant", sizeof("@assistant") - 1) == 0 &&
        result->status != LOCAL_VOICE_RESULT_WRITTEN) return;
    cJSON *options = NULL;
    if (strcmp(app, "@assistant.options") == 0) {
        options = cJSON_ParseWithOpts(text, NULL, true);
        const cJSON *question = cJSON_GetObjectItemCaseSensitive(options, "question");
        text = cJSON_GetStringValue(question);
        if (text && strnlen(text, 385) > 384) text = NULL;
        app = "@assistant";
    }
    const size_t bytes = text ? strnlen(text, LOCAL_VOICE_RESULT_TEXT_MAX + 1) : 0;
    const size_t app_bytes = strnlen(app, LOCAL_VOICE_RESULT_APP_MAX + 1);
    history_entry_t *entry = bytes > 0 && bytes <= LOCAL_VOICE_RESULT_TEXT_MAX &&
        app_bytes <= LOCAL_VOICE_RESULT_APP_MAX ?
        heap_caps_malloc(sizeof(*entry) + bytes + 1, HISTORY_CAPS) : NULL;
    if (entry) {
        entry->header = (history_header_t){.magic = HISTORY_MAGIC, .status = result->status,
            .app_bytes = app_bytes, .text_bytes = bytes};
        entry->received_ms = result->received_ms;
        memcpy(entry->app, app, app_bytes + 1);
        memcpy(entry->text, text, bytes + 1);
    }
    cJSON_Delete(options);
    if (!entry) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (atomic_load(&s_blocked) || duplicate(s_entries[0], entry)) {
        xSemaphoreGive(s_lock);
        free(entry);
        return;
    }
    if (s_count == HISTORY_COUNT) free(s_entries[--s_count]);
    memmove(s_entries + 1, s_entries, s_count * sizeof(*s_entries));
    s_entries[0] = entry;
    ++s_count;
    entry->revision = next_revision();
    xSemaphoreGive(s_lock);
    const TaskHandle_t writer = atomic_load(&s_writer);
    if (writer) xTaskNotifyGive(writer);
}

uint32_t voice_history_revision(void)
{
    return atomic_load(&s_blocked) ? 0 : atomic_load(&s_revision);
}

bool voice_history_read(uint32_t anchor, int step, local_voice_result_t *out,
                        unsigned *position, unsigned *total)
{
    if (atomic_load(&s_blocked) || !atomic_load(&s_ready)) return false;
    bool found = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!atomic_load(&s_blocked) && s_count) {
        unsigned index = 0;
        if (anchor) {
            while (index + 1 < s_count && s_entries[index]->revision != anchor) ++index;
        }
        if (step > 0 && index + 1 < s_count) ++index;
        if (step < 0 && index > 0) --index;
        const history_entry_t *entry = s_entries[index];
        out->revision = entry->revision;
        out->received_ms = entry->received_ms;
        out->status = (local_voice_result_status_t)entry->header.status;
        memcpy(out->app, entry->app, entry->header.app_bytes + 1);
        memcpy(out->text, entry->text, entry->header.text_bytes + 1);
        *position = index + 1;
        *total = s_count;
        found = true;
    }
    xSemaphoreGive(s_lock);
    return found;
}

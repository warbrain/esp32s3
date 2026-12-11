/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Keep LVGL widgets in PSRAM so Wi-Fi, I2S and display DMA can use internal RAM.
 */
#include <stdlib.h>

#include "esp_heap_caps.h"
#include "lvgl.h"
#include "sdkconfig.h"
#include "src/stdlib/lv_mem.h"
#if CONFIG_SPIRAM
#include "esp_memory_utils.h"
#include "esp_psram.h"
#endif

#define LV_PSRAM_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

#if CONFIG_SPIRAM
#define LV_INTERNAL_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT | MALLOC_CAP_8BIT)
#define LV_DMA_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT | MALLOC_CAP_DMA)

/* The 1.75C QUIC baseline had 28 KiB of internal heap at its low water mark.
 * Leave 16 KiB in the shared DMA-capable heap when LVGL falls back to it. */
enum { LV_INTERNAL_RESERVE_BYTES = 16 * 1024 };

static bool internal_has_room(size_t growth)
{
    if (growth == 0 || !esp_psram_is_initialized()) return true;

    const size_t available = heap_caps_get_free_size(LV_DMA_CAPS);
    return available >= LV_INTERNAL_RESERVE_BYTES &&
           growth <= available - LV_INTERNAL_RESERVE_BYTES;
}
#endif

void lv_mem_init(void)
{
}

void lv_mem_deinit(void)
{
}

lv_mem_pool_t lv_mem_add_pool(void *mem, size_t bytes)
{
    LV_UNUSED(mem);
    LV_UNUSED(bytes);
    return NULL;
}

void lv_mem_remove_pool(lv_mem_pool_t pool)
{
    LV_UNUSED(pool);
}

void *lv_malloc_core(size_t size)
{
    void *p = heap_caps_malloc(size, LV_PSRAM_CAPS);
#if CONFIG_SPIRAM
    if (!p && internal_has_room(size)) p = heap_caps_malloc(size, LV_INTERNAL_CAPS);
    return p;
#else
    return p ? p : malloc(size);
#endif
}

void *lv_realloc_core(void *p, size_t new_size)
{
    if (new_size == 0) {
        heap_caps_free(p);
        return NULL;
    }
    void *q = heap_caps_realloc(p, new_size, LV_PSRAM_CAPS);
#if CONFIG_SPIRAM
    if (q) return q;

    /* On failure the old block is still live. Only internal growth consumes
     * additional shared SRAM. An internal shrink is allowed under pressure. */
    const size_t old_size = p && esp_ptr_internal(p) ? heap_caps_get_allocated_size(p) : 0;
    const size_t growth = new_size > old_size ? new_size - old_size : 0;
    return internal_has_room(growth) ? heap_caps_realloc(p, new_size, LV_INTERNAL_CAPS) : NULL;
#else
    return q ? q : realloc(p, new_size);
#endif
}

void lv_free_core(void *p)
{
    heap_caps_free(p);
}

void lv_mem_monitor_core(lv_mem_monitor_t *mon_p)
{
    LV_UNUSED(mon_p);
}

lv_result_t lv_mem_test_core(void)
{
    return LV_RESULT_OK;
}

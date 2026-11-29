#pragma once
// ── PSRAM-preferred allocation helpers (safe fallback to internal SRAM) ───────
// Used for cold diagnostic/logging buffers and management-plane responses on
// ESP32-S3 (8 MB Octal PSRAM) while staying 100% safe when PSRAM is absent
// (CONFIG_SPIRAM_IGNORE_NOTFOUND=y) or on standard ESP32 without PSRAM.

#include <cstddef>
#include <cstdlib>

#if defined(ESP_PLATFORM)
#include <sdkconfig.h>
#include <esp_heap_caps.h>
#endif

namespace mem_alloc {

static inline void* psramPreferMalloc(size_t size) {
#if defined(ESP_PLATFORM) && defined(CONFIG_SPIRAM) && CONFIG_SPIRAM
    return heap_caps_malloc_prefer(size, 2,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    return malloc(size);
#endif
}

static inline void* psramPreferCalloc(size_t count, size_t size) {
#if defined(ESP_PLATFORM) && defined(CONFIG_SPIRAM) && CONFIG_SPIRAM
    return heap_caps_calloc_prefer(count, size, 2,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    return calloc(count, size);
#endif
}

static inline void* psramPreferRealloc(void* ptr, size_t size) {
#if defined(ESP_PLATFORM) && defined(CONFIG_SPIRAM) && CONFIG_SPIRAM
    return heap_caps_realloc_prefer(ptr, size, 2,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                    MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    return realloc(ptr, size);
#endif
}

static inline void psramPreferFree(void* ptr) {
#if defined(ESP_PLATFORM) && defined(CONFIG_SPIRAM) && CONFIG_SPIRAM
    heap_caps_free(ptr);
#else
    free(ptr);
#endif
}

}  // namespace mem_alloc

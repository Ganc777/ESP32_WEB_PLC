#include "shared.h"

#include <inttypes.h>

#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_system.h"

static const char *TAG = "shared";

static const char *model_name(esp_chip_model_t model)
{
    switch (model) {
    case CHIP_ESP32:
        return "ESP32";
    case CHIP_ESP32S2:
        return "ESP32-S2";
    case CHIP_ESP32S3:
        return "ESP32-S3";
    case CHIP_ESP32C3:
        return "ESP32-C3";
    case CHIP_ESP32C2:
        return "ESP32-C2";
    case CHIP_ESP32C6:
        return "ESP32-C6";
    case CHIP_ESP32H2:
        return "ESP32-H2";
    default:
        return "ESP32-family";
    }
}

void shared_print_env(void)
{
    esp_chip_info_t info;
    esp_chip_info(&info);

    uint32_t flash_size = 0;
    if (esp_flash_get_size(NULL, &flash_size) != ESP_OK) {
        flash_size = 0;
    }

    const size_t psram_size = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    const size_t heap_free = esp_get_free_heap_size();

    ESP_LOGI(TAG, "ESP-IDF %s", esp_get_idf_version());
    ESP_LOGI(TAG, "chip: %s rev v%d.%d, cores=%d", model_name(info.model),
             info.revision / 100, info.revision % 100, info.cores);
    ESP_LOGI(TAG, "flash: %" PRIu32 " MB", flash_size / (1024U * 1024U));
    if (psram_size > 0) {
        ESP_LOGI(TAG, "psram: %u KB, free heap: %u B", (unsigned)(psram_size / 1024U),
                 (unsigned)heap_free);
    } else {
        ESP_LOGI(TAG, "psram: none, free heap: %u B", (unsigned)heap_free);
    }
}

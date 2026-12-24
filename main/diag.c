/*
 * tcalldash — загрузочная диагностика в NVS (переживает потерю питания).
 */
#include "diag.h"

#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "diag";

static uint32_t s_boots;
static uint32_t s_alive;

static void load(void)
{
    nvs_handle_t h;
    if (nvs_open("diag", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    nvs_get_u32(h, "boots", &s_boots);
    nvs_get_u32(h, "alive", &s_alive);
    nvs_close(h);
}

void diag_init(void)
{
    nvs_handle_t h;
    if (nvs_open("diag", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "nvs open failed, boot counter disabled");
        return;
    }
    load();
    s_boots++;
    nvs_set_u32(h, "boots", s_boots);
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "boot #%u (last alive #%u, %u boots ago)",
             (unsigned)s_boots, (unsigned)s_alive,
             (unsigned)(s_boots > s_alive ? s_boots - s_alive - 1 : 0));
}

void diag_alive_mark(void)
{
    nvs_handle_t h;
    if (nvs_open("diag", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    s_alive = s_boots;
    nvs_set_u32(h, "alive", s_alive);
    nvs_commit(h);
    nvs_close(h);
}

uint32_t diag_boots(void)
{
    return s_boots;
}

uint32_t diag_alive(void)
{
    return s_alive;
}

uint32_t diag_boots_since_alive(void)
{
    return s_boots > s_alive ? s_boots - s_alive - 1 : 0;
}

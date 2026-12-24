//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : ota.c
//--------------------------------------------------------------
// Обновление прошивки по воздуху (OTA) из браузера.
//
// POST /api/ota, тело — бинарный .bin (application/octet-stream):
//   1. выбираем резервный OTA-раздел (esp_ota_get_next_update_partition);
//   2. esp_ota_begin → потоково читаем тело HTTP кусками по 4 КБ и
//      пишем в раздел (esp_ota_write);
//   3. esp_ota_end проверяет образ (магия/контрольная сумма); при ошибке
//      старая прошивка остаётся рабочей;
//   4. esp_ota_set_boot_partition + перезагрузка.
// Ответ: {"ok":true} при успехе, иначе {"ok":false,"error":"..."}.
//==============================================================
#include "ota.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "bt_dash.h"
#include "logic_engine.h"

static const char *TAG = "ota";

static void ota_reply(httpd_req_t *req, const char *status, const char *body)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, body);
}

esp_err_t ota_post(httpd_req_t *req)
{
    if (req->content_len <= 0) {
        ota_reply(req, "400 Bad Request", "{\"ok\":false,\"error\":\"нет файла прошивки\"}");
        return ESP_OK;
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        ota_reply(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"нет OTA-раздела\"}");
        return ESP_OK;
    }
    /* Буфер OTA — только внутренняя RAM: esp_ota_write пишет во flash,
     * на время записи кэш отключается, и чтение буфера из PSRAM приводило
     * к INT_WDT примерно на 14 % загрузки. */
    char *buf = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buf) {
        ota_reply(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"нет памяти\"}");
        return ESP_OK;
    }

    esp_ota_handle_t h = 0;
    /* BLE-сканирование/реклама отвлекает радио и прерывания во время
     * длительной записи flash. На время OTA временно выключаем BLE и
     * возвращаем прежнее состояние при ошибке/после ответа. */
    const bool bt_was = bt_is_enabled();
    if (bt_was) {
        bt_set_enabled(false);
        /* Не фиксированный таймер: ждём, пока отмена сканирования/подключения и разрыв
         * связей реально завершатся в колбэках NimBLE. */
        if (!bt_wait_quiescent(2500)) {
            ESP_LOGE(TAG, "BLE still active; OTA refused");
            logic_ota_pause(false);
            free(buf);
            if (bt_was) bt_set_enabled(true);
            ota_reply(req, "503 Service Unavailable",
                      "{\"ok\":false,\"error\":\"BLE не остановился — повторите обновление\"}");
            return ESP_OK;
        }
    }
    /* Логика работает каждые ~100 мс и пишет состояния/трассы в PSRAM.
     * На время записи flash полностью паркуем её (без освобождения выводов/NVS). */
    logic_ota_pause(true);
    if (!logic_ota_wait_idle(600)) {
        ESP_LOGW(TAG, "logic task did not report idle before OTA");
    }
    esp_err_t err = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h);
    if (err != ESP_OK) {
        logic_ota_pause(false);
        free(buf);
        if (bt_was) bt_set_enabled(true);
        ESP_LOGE(TAG, "ota_begin: %s", esp_err_to_name(err));
        char e[96];
        snprintf(e, sizeof(e), "{\"ok\":false,\"error\":\"%s\"}", esp_err_to_name(err));
        ota_reply(req, "500 Internal Server Error", e);
        return ESP_OK;
    }

    const int total = req->content_len;
    int remaining = total;
    int logged_chunk = -1;
    while (remaining > 0) {
        const size_t want = (size_t)(remaining > 4096 ? 4096 : remaining);
        const int r = httpd_req_recv(req, buf, want);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            err = ESP_FAIL;
            break;
        }
        err = esp_ota_write(h, buf, (size_t)r);
        if (err != ESP_OK) {
            break;
        }
        remaining -= r;
        const int chunk = (total - remaining) >> 15;   /* каждые 32 КБ */
        if (chunk != logged_chunk) {
            logged_chunk = chunk;
            ESP_LOGI(TAG, "OTA progress %d/%d", total - remaining, total);
        }
        /* Даём планировщику/сторожевым задачам шанс выполниться между
         * секторами flash — иначе длинный поток recv/write монополизирует процессор. */
        vTaskDelay(1);
    }
    if (err == ESP_OK) {
        err = esp_ota_end(h);
    } else {
        (void)esp_ota_abort(h);
    }
    if (err == ESP_OK) {
        err = esp_ota_set_boot_partition(part);
    }
    free(buf);
    if (err != ESP_OK) {
        logic_ota_pause(false);
        if (bt_was) bt_set_enabled(true);
        ESP_LOGE(TAG, "OTA failed: %s (%d of %d bytes)", esp_err_to_name(err), total - remaining, total);
        char e[96];
        snprintf(e, sizeof(e), "{\"ok\":false,\"error\":\"%s\"}", esp_err_to_name(err));
        ota_reply(req, "400 Bad Request", e);
        return ESP_OK;
    }
    ESP_LOGI(TAG, "OTA ok: %d bytes -> %s", total, part->label);
    ota_reply(req, "200 OK", "{\"ok\":true}");
    if (bt_was) bt_set_enabled(true);
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
    return ESP_OK;
}

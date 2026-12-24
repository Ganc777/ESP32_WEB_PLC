//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : time_sync.c
//--------------------------------------------------------------
// Часы: SNTP (NTP) держит системное время в UTC; выбранный пояс
// влияет только на локальное отображение. Флаг valid/stale/source.
//
// Важно:
//   - TZ всегда "UTC0" (setenv); локальное время считается вручную
//     через tz_offset_min — localtime_r() вернёт UTC, а не местное.
//   - stale = valid && (uptime - last_sync > 72 ч) — «время устарело».
//   - source: 0=нет, 1=NTP, 2=HTTP (модем). time_sync_apply_unix() — для HTTP.
//==============================================================
#include "time_sync.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "app_config.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_sntp.h"
#include "eventlog.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "settings.h"

static const char *TAG = "time";

static SemaphoreHandle_t s_lock;
static time_state_t s_state;
static volatile bool s_synced_once;
/* Журнал событий: ошибка синхронизации (один раз до восстановления) и срок
 * последней запущенной попытки. */
static bool s_sync_error;
static uint32_t s_ntp_due_s;

static uint32_t uptime_s(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000LL);
}

/* lwIP хранит имя сервера по указателю, поэтому строка вызывающего кода должна
 * жить дольше вызова: держим собственную копию. */
static void copy_server(char *dst, size_t dst_size, const char *src)
{
    size_t n = strlen(src ? src : "");
    if (n >= dst_size) {
        n = dst_size - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void ntp_cb(struct timeval *tv)
{
    (void)tv;
    const uint32_t up = uptime_s();
    s_synced_once = true;
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    s_state.valid = true;
    s_state.source = 1;      /* NTP: страница показывает «NTP», а не «HTTP» */
    s_state.manual = false;
    s_state.syncs++;
    s_state.last_sync_s = up;
    s_state.next_sync_s = up + (s_state.sync_min ? s_state.sync_min : CFG_NTP_SYNC_MIN) * 60U;
    char server[64];
    snprintf(server, sizeof(server), "%s", s_state.server);
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
    if (s_sync_error) {
        s_sync_error = false;
        eventlog_add(EVT_CONNECT, "время", "NTP", "ответ получен (NTP), синхронизация восстановлена", 0);
    } else {
        eventlog_add(EVT_CONNECT, "время", "NTP", "ответ получен (NTP)", 0);
    }
    /* Часы установлены: дальше сверяемся по расписанию syncMin, а не каждые
     * 15 минут (первичные попытки до установки времени). */
    sntp_set_sync_interval((s_state.sync_min ? s_state.sync_min : CFG_NTP_SYNC_MIN) * 60U * 1000U);
    ESP_LOGI(TAG, "%s: clock synchronised (UTC epoch %ld)", server, (long)tv->tv_sec);
}

/* UTC в разобранном виде + локальное настенное время по одному снимку настроек. */
static void refresh_now(void)
{
    sysdash_ntp_cfg_t ntp;
    settings_ntp(&ntp);

    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    s_state.enabled = ntp.enabled;
    s_state.tz_offset_min = ntp.tz_offset_min;
    s_state.sync_min = ntp.sync_min;
    snprintf(s_state.server, sizeof(s_state.server), "%s", ntp.server);
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }

    if (!s_synced_once) {
        return;
    }

    struct timeval tv = {0};
    gettimeofday(&tv, NULL);
    const time_t utc = tv.tv_sec;
    const time_t local = utc + (time_t)ntp.tz_offset_min * 60;

    struct tm tmv_utc;
    struct tm tmv_local;
    gmtime_r(&utc, &tmv_utc);
    gmtime_r(&local, &tmv_local);

    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    s_state.unix_utc = (uint32_t)utc;
    s_state.stale = s_state.valid &&
                    (s_state.manual || s_state.last_sync_s == 0 ||
                     (uptime_s() - s_state.last_sync_s > 72U * 3600U));
    s_state.year = (uint16_t)(tmv_utc.tm_year + 1900);
    s_state.month = (uint8_t)(tmv_utc.tm_mon + 1);
    s_state.day = (uint8_t)tmv_utc.tm_mday;
    s_state.local_hms = (uint32_t)(tmv_local.tm_hour * 3600 + tmv_local.tm_min * 60 + tmv_local.tm_sec);
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static void clock_task(void *arg)
{
    (void)arg;
    for (;;) {
        refresh_now();

        /* Настенные часы, уже выставленные SNTP-клиентом, можно проверить и без
         * обратного вызова: при успехе lwIP ставит статус COMPLETED, и он сохраняется,
         * даже если обратный вызов был пропущен. */
        if (!s_synced_once && s_state.enabled && sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
            struct timeval tv = {0};
            gettimeofday(&tv, NULL);
            if (tv.tv_sec > 1700000000) {
                s_synced_once = true;
                if (s_lock) {
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                }
                s_state.valid = true;
                s_state.source = 1;      /* NTP */
                s_state.manual = false;
                s_state.syncs++;
                s_state.last_sync_s = uptime_s();
                s_state.next_sync_s = s_state.last_sync_s +
                                      (s_state.sync_min ? s_state.sync_min : CFG_NTP_SYNC_MIN) * 60U;
                if (s_lock) {
                    xSemaphoreGive(s_lock);
                }
                sntp_set_sync_interval((s_state.sync_min ? s_state.sync_min : CFG_NTP_SYNC_MIN) * 60U * 1000U);
                if (s_sync_error) {
                    s_sync_error = false;
                    eventlog_add(EVT_CONNECT, "время", "NTP", "ответ получен (NTP), синхронизация восстановлена", 0);
                } else {
                    eventlog_add(EVT_CONNECT, "время", "NTP", "ответ получен (NTP)", 0);
                }
                ESP_LOGI(TAG, "clock synchronised (status poll)");
            }
        }

        /* Первичная синхронизация не удалась (NTP так и не ответил за 15-минутный
         * цикл повторов) — фиксируем ошибку один раз, до восстановления. */
        if (!s_synced_once && s_state.enabled && uptime_s() >= 16U * 60U && !s_sync_error) {
            s_sync_error = true;
            eventlog_add(EVT_ERROR, "время", "NTP", "ошибка синхронизации (NTP)", 0);
        }

        /* Период истёк: перезапускаем SNTP-клиент, чтобы следующий ответ пришёл
         * в ближайшем будущем, а не после долгого внутреннего таймера повторов lwIP. */
        if (s_synced_once && s_state.sync_min > 0) {
            const uint32_t up = uptime_s();
            const uint32_t due = s_state.next_sync_s;
            if (due != 0 && up >= due && s_state.enabled) {
                /* Если прошлый срок (попытка) не дал успеха — ошибка (один раз). */
                if (s_ntp_due_s != 0 && s_state.last_sync_s <= s_ntp_due_s) {
                    if (!s_sync_error) {
                        s_sync_error = true;
                        eventlog_add(EVT_ERROR, "время", "NTP", "ошибка синхронизации (NTP)", 0);
                    }
                }
                s_ntp_due_s = up;
                if (s_lock) {
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                }
                /* Даём сбойному серверу ещё целый период перед повтором, чтобы
                 * страница не мигала между "synced" и "syncing". */
                s_state.next_sync_s = up + (s_state.sync_min ? s_state.sync_min : CFG_NTP_SYNC_MIN) * 60U;
                if (s_lock) {
                    xSemaphoreGive(s_lock);
                }
                if (esp_sntp_enabled()) {
                    ESP_LOGI(TAG, "periodic sync: restarting SNTP");
                    sntp_restart();
                    eventlog_add(EVT_ACTION, "время", "NTP", "запрос времени (NTP)", 0);
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(CFG_TIME_TICK_MS));
    }
}

esp_err_t time_sync_apply(const sysdash_ntp_cfg_t *cfg_in)
{
    if (!cfg_in) {
        return ESP_ERR_INVALID_ARG;
    }
    sysdash_ntp_cfg_t cfg = *cfg_in;
    if (cfg.sync_min == 0) {
        cfg.sync_min = CFG_NTP_SYNC_MIN;
    }

    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }

    /* Обратный вызов читает период из состояния, поэтому публикуем его первым. */
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    s_state.sync_min = cfg.sync_min;
    s_state.enabled = cfg.enabled;
    s_state.tz_offset_min = cfg.tz_offset_min;
    snprintf(s_state.server, sizeof(s_state.server), "%s", cfg.server);
    if (s_synced_once) {
        s_state.next_sync_s = uptime_s() + cfg.sync_min * 60U;
    }
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }

    if (esp_sntp_enabled()) {
        esp_sntp_stop();
    }

    if (!cfg.enabled) {
        ESP_LOGI(TAG, "NTP disabled");
        return ESP_OK;
    }

    setenv("TZ", "UTC0", 1);
    tzset();

    /* Имя сервера копируется, так как lwIP хранит только указатель. */
    static char s_server_copy[64];
    copy_server(s_server_copy, sizeof(s_server_copy), cfg.server);
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, s_server_copy);
    sntp_set_sync_mode(SNTP_SYNC_MODE_IMMED);
    sntp_set_time_sync_notification_cb(ntp_cb);
    /* Пока время не установлено — первичные попытки каждые 15 мин; после
     * установки — по расписанию syncMin (см. ntp_cb и time_sync_set_manual). */
    sntp_set_sync_interval(s_synced_once
        ? (cfg.sync_min ? cfg.sync_min : CFG_NTP_SYNC_MIN) * 60U * 1000U
        : 15U * 60U * 1000U);
    esp_sntp_init();
    if (sntp_restart()) {
        ESP_LOGI(TAG, "SNTP restarted, first request in flight");
        eventlog_add(EVT_ACTION, "время", "NTP", "запрос времени (NTP)", 0);
    }
    ESP_LOGI(TAG, "NTP %s, every %u min, UTC%+d", cfg.server, (unsigned)cfg.sync_min,
             (int)cfg.tz_offset_min);
    return ESP_OK;
}

esp_err_t time_sync_now(void)
{
    sysdash_ntp_cfg_t cfg;
    settings_ntp(&cfg);
    if (!cfg.enabled) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!esp_sntp_enabled()) {
        return time_sync_apply(&cfg);
    }
    if (sntp_restart()) {
        ESP_LOGI(TAG, "manual sync requested");
        eventlog_add(EVT_ACTION, "время", "NTP", "запрос времени (NTP, вручную)", 0);
        return ESP_OK;
    }
    return ESP_FAIL;
}

esp_err_t time_sync_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    memset(&s_state, 0, sizeof(s_state));

    sysdash_ntp_cfg_t cfg;
    settings_ntp(&cfg);
    const esp_err_t err = time_sync_apply(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NTP not started: %s", esp_err_to_name(err));
    }
    xTaskCreate(clock_task, "clock", 3072, NULL, 3, NULL);
    return ESP_OK;
}

void time_get_state(time_state_t *out)
{
    if (!out) {
        return;
    }
    refresh_now();
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    *out = s_state;
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

/* Применяем настенное время из внешнего источника (NITZ модема). */
void time_sync_apply_unix(uint32_t unix_utc)
{
    if (unix_utc < 1600000000u) {   /* до ~2020: не настоящее настенное время */
        return;
    }
    struct timeval tv;
    tv.tv_sec = (time_t)unix_utc;
    tv.tv_usec = 0;
    settimeofday(&tv, NULL);
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    s_state.valid = true;
    s_state.source = 2;      /* HTTP (модем) / оператор */
    s_state.manual = false;
    s_state.stale = false;
    s_synced_once = true;
    const uint32_t up = uptime_s();
    s_state.last_sync_s = up;
    s_state.next_sync_s = up + (s_state.sync_min ? s_state.sync_min : CFG_NTP_SYNC_MIN) * 60U;
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
    if (s_sync_error) {
        s_sync_error = false;
        eventlog_add(EVT_CONNECT, "время", "HTTP", "синхронизация восстановлена (HTTP)", 0);
    }
    if (esp_sntp_enabled()) {
        sntp_set_sync_interval((s_state.sync_min ? s_state.sync_min : CFG_NTP_SYNC_MIN) * 60U * 1000U);
    }
    ESP_LOGI(TAG, "time set from operator: %u", (unsigned)unix_utc);
}

esp_err_t time_sync_set_manual(uint32_t unix_utc)
{
    if (unix_utc < 1600000000u) {   /* до ~2020: не настоящее настенное время */
        return ESP_ERR_INVALID_ARG;
    }
    struct timeval tv;
    tv.tv_sec = (time_t)unix_utc;
    tv.tv_usec = 0;
    settimeofday(&tv, NULL);
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    s_state.valid = true;
    s_state.source = 3;      /* вручную */
    s_state.manual = true;
    s_state.stale = true;    /* ручной ввод = «не синхронизировано более 72 ч» */
    s_synced_once = true;
    const uint32_t up = uptime_s();
    s_state.last_sync_s = 0;
    /* Следующая NTP-попытка — через syncMin; в карточке показываем отсчёт. */
    s_state.next_sync_s = up + (s_state.sync_min ? s_state.sync_min : CFG_NTP_SYNC_MIN) * 60U;
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
    if (esp_sntp_enabled()) {
        sntp_set_sync_interval((s_state.sync_min ? s_state.sync_min : CFG_NTP_SYNC_MIN) * 60U * 1000U);
    }
    /* Событие ручной установки времени (с местным временем). */
    {
        sysdash_ntp_cfg_t cfg;
        settings_ntp(&cfg);
        const time_t local = (time_t)unix_utc + (time_t)cfg.tz_offset_min * 60;
        struct tm tmv;
        gmtime_r(&local, &tmv);
        char evmsg[128];
        snprintf(evmsg, sizeof(evmsg), "установлено вручную: %02d.%02d.%04d %02d:%02d:%02d",
                 tmv.tm_mday, tmv.tm_mon + 1, tmv.tm_year + 1900,
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        eventlog_add(EVT_ACTION, "время", "вручную", evmsg, 0);
    }
    ESP_LOGI(TAG, "time set manually: %u", (unsigned)unix_utc);
    return ESP_OK;
}

#include "logbuf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

/* Кольцо живёт в PSRAM: 32 КиБ хранят несколько минут болтовни BLE (достаточно,
 * чтобы восстановить картину медленного просыпания), не трогая маленькую
 * внутреннюю RAM. */
#define LOGBUF_SIZE (32 * 1024)
#define LOGBUF_FALLBACK 4096

static char *s_buf;
static size_t s_cap;
static size_t s_len;
static SemaphoreHandle_t s_lock;
static vprintf_like_t s_prev;

/* --- хвост лога, переживающий перезагрузку ----------------------------------
 * Кольцо в RTC-памяти (RTC_NOINIT): сохраняется при WDT/панике/сбросе, теряется
 * только при пропадании питания. На старте хвост прошлого запуска выводится в
 * обычный лог (его видно в /api/logs и на консоли) — так после INT_WDT можно
 * понять, на какой операции плата зависла. 2 КиБ — это последние ~30–60 строк. */
#define RTC_LOG_SIZE 2048u
#define RTC_LOG_MAGIC 0x54434C47u   /* "TCLG" */

typedef struct {
    uint32_t magic;
    uint32_t head;          /* куда писать следующий байт */
    uint32_t filled;        /* сколько байт валидно (<= RTC_LOG_SIZE) */
    uint32_t reset_reason;  /* причина сброса, с которой стартовал этот лог */
    char ring[RTC_LOG_SIZE];
} rtc_log_t;

RTC_NOINIT_ATTR static rtc_log_t s_rtc_log;

static const char *reset_reason_name(int r)
{
    switch (r) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "INT_WDT";
    case ESP_RST_TASK_WDT:  return "TASK_WDT";
    case ESP_RST_WDT:       return "WDT";
    case ESP_RST_DEEPSLEEP: return "deep-sleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    default:                return "unknown";
    }
}

static void rtc_log_put(const char *text, size_t n)
{
    if (n == 0) {
        return;
    }
    if (n >= RTC_LOG_SIZE) {
        text += n - RTC_LOG_SIZE;
        n = RTC_LOG_SIZE;
    }
    uint32_t head = s_rtc_log.head;
    for (size_t i = 0; i < n; i++) {
        s_rtc_log.ring[head++] = text[i];
        if (head >= RTC_LOG_SIZE) {
            head = 0;
        }
    }
    s_rtc_log.head = head;
    s_rtc_log.filled += (uint32_t)n;
    if (s_rtc_log.filled > RTC_LOG_SIZE) {
        s_rtc_log.filled = RTC_LOG_SIZE;
    }
}

/* Хвост прошлого запуска: печатаем построчно (логбуфер режет строку до 255
 * символов), затем начинаем новое кольцо для уже текущего запуска. */
static void rtc_log_boot_dump(void)
{
    const bool was_valid = s_rtc_log.magic == RTC_LOG_MAGIC &&
                           s_rtc_log.filled <= RTC_LOG_SIZE &&
                           s_rtc_log.head < RTC_LOG_SIZE;
    const uint32_t prev_filled = was_valid ? s_rtc_log.filled : 0;
    char *snap = NULL;
    if (prev_filled > 0) {
        snap = malloc(prev_filled + 1);
        if (snap) {
            const uint32_t start = (s_rtc_log.head + RTC_LOG_SIZE - prev_filled) % RTC_LOG_SIZE;
            for (uint32_t i = 0; i < prev_filled; i++) {
                snap[i] = s_rtc_log.ring[(start + i) % RTC_LOG_SIZE];
            }
            snap[prev_filled] = '\0';
        }
    }
    /* Новое кольцо — для текущего запуска. */
    s_rtc_log.magic = RTC_LOG_MAGIC;
    s_rtc_log.head = 0;
    s_rtc_log.filled = 0;
    const esp_reset_reason_t rr = esp_reset_reason();
    s_rtc_log.reset_reason = (uint32_t)rr;

    if (prev_filled > 0 && snap) {
        ESP_LOGW("prevlog", "прошлый запуск: причина сброса %d (%s); хвост лога %u Б",
                 (int)rr, reset_reason_name((int)rr), (unsigned)prev_filled);
        char *line = snap;
        char *nl;
        while ((nl = strchr(line, '\n')) != NULL) {
            *nl = '\0';
            if (*line) {
                ESP_LOGW("prevlog", "%s", line);
            }
            line = nl + 1;
        }
        if (*line) {
            ESP_LOGW("prevlog", "%s", line);
        }
    } else if (rr != ESP_RST_POWERON) {
        ESP_LOGW("prevlog", "сброс %d (%s); сохранённого хвоста лога нет",
                 (int)rr, reset_reason_name((int)rr));
    }
    free(snap);
}

static void append(const char *text, size_t n)
{
    if (!s_lock || !s_buf) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_rtc_log.magic == RTC_LOG_MAGIC) {
        rtc_log_put(text, n);
    }
    if (n >= s_cap) {
        text += n - (s_cap - 1);
        n = s_cap - 1;
    }
    if (s_len + n > s_cap - 1) {
        const size_t drop = s_len + n - (s_cap - 1);
        memmove(s_buf, s_buf + drop, s_len - drop);
        s_len -= drop;
    }
    memcpy(s_buf + s_len, text, n);
    s_len += n;
    s_buf[s_len] = '\0';
    xSemaphoreGive(s_lock);
}

static int logbuf_vprintf(const char *fmt, va_list args)
{
    char line[256];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);
    if (n > 0) {
        append(line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
    }
    if (s_prev) {
        return s_prev(fmt, args);
    }
    return vprintf(fmt, args);
}

void logbuf_init(void)
{
    if (s_lock) {
        return;
    }
    s_cap = LOGBUF_SIZE;
    s_buf = heap_caps_calloc(1, s_cap, MALLOC_CAP_SPIRAM);
    if (!s_buf) {
        s_cap = LOGBUF_FALLBACK;
        s_buf = heap_caps_calloc(1, s_cap, MALLOC_CAP_INTERNAL);
    }
    if (!s_buf) {
        s_cap = 0;
        return;
    }
    s_lock = xSemaphoreCreateMutex();
    s_prev = esp_log_set_vprintf(logbuf_vprintf);
    rtc_log_boot_dump();
}

const char *logbuf_data(size_t *len)
{
    if (len) {
        *len = s_len;
    }
    return s_buf ? s_buf : "";
}

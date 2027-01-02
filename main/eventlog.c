//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : eventlog.c
//--------------------------------------------------------------
// Кольцевой журнал событий (PSRAM), JSON-сериализация.
//==============================================================

#include "eventlog.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

/* Мигание синим светодиодом реализовано в main.c: каждое залогированное событие даёт короткую вспышку. */
void led_flash_ms(uint32_t ms);

static const char *TAG = "eventlog";
uint32_t diag_boots(void);

/* Кольцо большое (CFG_BT_MAX_EVENTS записей, ~160 КБ), поэтому размещается в PSRAM;
 * во внутренней RAM хранится небольшой резерв на случай, если выделение не удастся. */
#define EVT_FALLBACK 64
/* Сколько последних событий может нести ответ /api/status. */
#define EVT_RENDER_MAX 32

static sysdash_event_t *s_ring;
static size_t s_cap;
static size_t s_head;      /* следующий слот для записи */
static size_t s_count;
static uint32_t s_next_id;
static SemaphoreHandle_t s_lock;

static const char *kind_name(event_kind_t kind)
{
    switch (kind) {
    case EVT_BUTTON:     return "button";
    case EVT_BATTERY:    return "battery";
    case EVT_CONNECT:    return "connect";
    case EVT_DISCONNECT: return "disconnect";
    case EVT_ACTION:     return "action";
    case EVT_ERROR:      return "error";
    case EVT_WARN:       return "warn";
    case EVT_INFO:       return "info";
    default:             return "event";
    }
}

void eventlog_init(void)
{
    if (s_lock) {
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
    }
    if (s_ring) {
        heap_caps_free(s_ring);
        s_ring = NULL;
    }
    s_cap = CFG_BT_MAX_EVENTS;
    s_ring = heap_caps_calloc(s_cap, sizeof(sysdash_event_t), MALLOC_CAP_SPIRAM);
    if (!s_ring) {
        s_cap = EVT_FALLBACK;
        s_ring = heap_caps_calloc(s_cap, sizeof(sysdash_event_t), MALLOC_CAP_INTERNAL);
        ESP_LOGW(TAG, "PSRAM ring unavailable, falling back to %u events", (unsigned)s_cap);
    }
    s_head = 0;
    s_count = 0;
    s_next_id = 1;
    s_lock = xSemaphoreCreateMutex();
    ESP_LOGI(TAG, "event ring: %u entries in %s", (unsigned)s_cap, s_cap > EVT_FALLBACK ? "PSRAM" : "RAM");
}

void eventlog_clear(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    if (s_ring) {
        memset(s_ring, 0, s_cap * sizeof(sysdash_event_t));
    }
    s_head = 0;
    s_count = 0;
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
    ESP_LOGI(TAG, "event ring cleared");
}

void eventlog_add(event_kind_t kind, const char *device, const char *source,
                  const char *message, int16_t value)
{
    if (!s_ring || !s_cap) {
        return;
    }
    sysdash_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = kind;
    ev.uptime_s = (uint32_t)(esp_timer_get_time() / 1000000LL);
    ev.uptime_ms = (uint16_t)((esp_timer_get_time() / 1000LL) % 1000);
    snprintf(ev.device, sizeof(ev.device), "%s", device ? device : "");
    snprintf(ev.source, sizeof(ev.source), "%s", source ? source : "");
    snprintf(ev.message, sizeof(ev.message), "%s", message ? message : "");
    ev.value = value;

    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    ev.id = s_next_id++;
    s_ring[s_head] = ev;
    s_head = (s_head + 1) % s_cap;
    if (s_count < s_cap) {
        s_count++;
    }
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }

    /* Дублируем в последовательный порт, чтобы событие было видно и на COM4. */
    ESP_LOGI(TAG, "%s from %s [%s]: %s (value %d)", kind_name(kind),
             ev.device, ev.source, ev.message, ev.value);

    /* Любое событие мигает синим светодиодом один раз; входящий звонок сохраняет быстрое мигание
     * через led_call_blink, которому контроллер светодиодов отдаёт приоритет. */
    led_flash_ms(60);
}

bool eventlog_add_nb(event_kind_t kind, const char *device, const char *source,
                     const char *message, int16_t value)
{
    if (!s_ring || !s_cap) {
        return false;
    }
    sysdash_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = kind;
    ev.uptime_s = (uint32_t)(esp_timer_get_time() / 1000000LL);
    ev.uptime_ms = (uint16_t)((esp_timer_get_time() / 1000LL) % 1000);
    snprintf(ev.device, sizeof(ev.device), "%s", device ? device : "");
    snprintf(ev.source, sizeof(ev.source), "%s", source ? source : "");
    snprintf(ev.message, sizeof(ev.message), "%s", message ? message : "");
    ev.value = value;
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(2)) != pdTRUE) {
        return false;   /* журнал занят — не задерживаем NimBLE callback */
    }
    ev.id = s_next_id++;
    s_ring[s_head] = ev;
    s_head = (s_head + 1) % s_cap;
    if (s_count < s_cap) {
        s_count++;
    }
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
    return true;
}

size_t eventlog_snapshot(sysdash_event_t *out, size_t max)
{
    if (!out || max == 0 || !s_ring || !s_cap) {
        return 0;
    }
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    size_t n = s_count < max ? s_count : max;
    for (size_t i = 0; i < n; i++) {
        size_t idx = (s_head + s_cap - 1 - i) % s_cap;
        out[i] = s_ring[idx];
    }
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
    return n;
}

bool eventlog_at(size_t index, sysdash_event_t *out)
{
    if (!out || !s_ring || !s_cap) {
        return false;
    }
    bool ok = false;
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    if (index < s_count) {
        const size_t idx = (s_head + s_cap - 1 - index) % s_cap;
        *out = s_ring[idx];
        ok = true;
    }
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
    return ok;
}

size_t eventlog_count(void)
{
    size_t n;
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    n = s_count;
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
    return n;
}

uint32_t eventlog_last_id(void)
{
    return s_next_id - 1;
}

int event_to_json(const sysdash_event_t *ev, char *dst, size_t dst_size)
{
    if (!ev || !dst || dst_size == 0) {
        return 0;
    }
    char device[96];
    char source[48];
    char message[192];
    json_escape_into(device, sizeof(device), ev->device);
    json_escape_into(source, sizeof(source), ev->source);
    json_escape_into(message, sizeof(message), ev->message);

    /* Время события в миллисекундах эпохи: wall_now_mc - (uptime_now - uptime_event).
     * Считается на плате, чтобы клиент не «дрожал» при перерисовке (uptime_ms
     * события и часы платы связаны жёстко). */
    struct timeval tv;
    gettimeofday(&tv, NULL);
    const int64_t wall_ms = (int64_t)tv.tv_sec * 1000 + (int64_t)(tv.tv_usec / 1000);
    const int64_t up_ms = esp_timer_get_time() / 1000;
    const int64_t ev_ms = (int64_t)ev->uptime_s * 1000 + ev->uptime_ms;
    const int64_t ts_ms = wall_ms - (up_ms - ev_ms);

    int n = snprintf(dst, dst_size,
                     "{\"id\":%u,\"boot\":%u,\"kind\":\"%s\",\"device\":\"%s\",\"source\":\"%s\","
                     "\"message\":\"%s\",\"value\":%d,\"uptime\":%u,\"ms\":%u,\"ts\":%lld}",
                     (unsigned)ev->id, (unsigned)diag_boots(),
                     event_kind_name((int)ev->kind), device, source, message,
                     (int)ev->value, (unsigned)ev->uptime_s, (unsigned)ev->uptime_ms,
                     (long long)ts_ms);
    if (n < 0 || (size_t)n >= dst_size) {
        return 0;
    }
    return n;
}

int eventlog_render_since(uint32_t since, char *dst, size_t dst_size)
{
    if (!dst || dst_size < 16) {
        return 0;
    }

    /* Копирует несколько событий; само кольцо при отрисовке не удерживается, чтобы
     * медленный клиент не мог заблокировать источники событий. Static, а не стек:
     * у HTTP-задачи, отрисовывающей это, маленький стек. */
    /* Только HTTP-обработчик: большой буфер снапшота держим в PSRAM. */
    EXT_RAM_BSS_ATTR static sysdash_event_t events[EVT_RENDER_MAX];
    const size_t cnt = eventlog_snapshot(events, EVT_RENDER_MAX);

    size_t used = 0;
    dst[used++] = '[';
    int first = 1;
    for (size_t i = 0; i < cnt; i++) {
        if (events[i].id <= since) {
            continue;
        }
        /* Худший случай для одного события: каждый текстовый байт экранирован как \uXXXX. */
        if (used + 3200 > dst_size) {
            break;
        }
        if (!first) {
            dst[used++] = ',';
        }
        const int n = event_to_json(&events[i], dst + used, dst_size - used);
        if (n <= 0) {
            break;
        }
        used += (size_t)n;
        first = 0;
    }
    dst[used++] = ']';
    dst[used] = '\0';
    return (int)used;
}

int json_escape_into(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0) {
        return 0;
    }
    size_t o = 0;
    const unsigned char *s = (const unsigned char *)(src ? src : "");
    for (; *s && o + 7 < dst_size; s++) {
        unsigned char c = *s;
        if (c == '"' || c == '\\') {
            dst[o++] = '\\';
            dst[o++] = (char)c;
        } else if (c < 0x20) {
            o += (size_t)snprintf(dst + o, dst_size - o, "\\u%04x", c);
        } else {
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
    return (int)o;
}

/* Предоставляется для API-слоя: сопоставляет тип с его стабильным именем. */
const char *event_kind_name(int kind)
{
    return kind_name((event_kind_t)kind);
}

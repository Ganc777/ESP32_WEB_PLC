//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : web_server.c
//--------------------------------------------------------------
// HTTP-роутер: раздаёт встроенную gzip-страницу и реализует JSON API
// (телеметрия, модем, логика, настройки, время, Bluetooth, события).
//
// Важно/ограничения:
//   - Крупные буферы ответов — EXT_RAM_BSS_ATTR (PSRAM), чтобы не
//     переполнить стек httpd-задачи (8 КБ).
//   - POST-парсер один на JSON и form (body_field()), чтобы не было
//     рассинхрона «страница шлёт JSON, сервер ждал form».
//   - Модемные действия ставятся в очередь и отвечают {"queued":1} —
//     медленный модем не блокирует HTTP.
//==============================================================
#include "web_server.h"
#include "logbuf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "app_config.h"
#include "bt_dash.h"
#include "cJSON.h"
#include "esp_attr.h"
#include "diag.h"
#include "gpio_test.h"
#include "logic_engine.h"
#include "power_ip5306.h"
#include "sysinfo.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_sleep.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "eventlog.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "modem_sim800.h"
#include "net_health.h"
#include "notify.h"
#include "backup.h"
#include "ota.h"
#include "settings.h"
#include "time_sync.h"
#include "wifi_net.h"

/* Сгенерировано tools\build-web.ps1 штатным механизмом CMake EMBED_FILES.
 * Страница хранится в gzip-виде: 30-40 КБ вместо ~150 КБ исходника. */
extern const uint8_t pinout_jpg_start[] asm("_binary_pinout_jpg_start");
extern const uint8_t pinout_jpg_end[] asm("_binary_pinout_jpg_end");
extern const uint8_t donate_qr_png_start[] asm("_binary_donate_qr_png_start");
extern const uint8_t donate_qr_png_end[] asm("_binary_donate_qr_png_end");

extern const uint8_t web_app_gz_start[] asm("_binary_web_app_html_gz_start");
extern const uint8_t web_app_gz_end[] asm("_binary_web_app_html_gz_end");

static const char *TAG = "web";

/* Ниже: SYS_CTL0 чипа IP5306 в виде JSON-фрагмента. */
static void ip5306_json(char *out, size_t n);
static httpd_handle_t s_server;

/* Хелперы разбора query-строки. Запросы несут UTF-8 значения в
 * percent-encoding ("%D0%A2" для кириллических имён), а страница передаёт
 * пробелы как "+". */
static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool query_param(const char *query, const char *key, char *out, size_t out_size)
{
    if (!query || !key || !out || out_size == 0) {
        return false;
    }
    const size_t key_len = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        const char *end = amp ? amp : p + strlen(p);
        const char *eq = memchr(p, '=', (size_t)(end - p));
        if (eq && (size_t)(eq - p) == key_len && strncmp(p, key, key_len) == 0) {
            size_t o = 0;
            for (const char *s = eq + 1; s < end && o + 1 < out_size; s++) {
                if (*s == '+') {
                    out[o++] = ' ';
                } else if (*s == '%' && s + 2 < end) {
                    const int hi = hex_value(s[1]);
                    const int lo = hex_value(s[2]);
                    if (hi >= 0 && lo >= 0) {
                        out[o++] = (char)((hi << 4) | lo);
                        s += 2;
                    } else {
                        out[o++] = *s;
                    }
                } else {
                    out[o++] = *s;
                }
            }
            out[o] = '\0';
            return true;
        }
        if (!amp) {
            break;
        }
        p = amp + 1;
    }
    out[0] = '\0';
    return false;
}

static void copy_query(httpd_req_t *req, char *dst, size_t dst_size)
{
    dst[0] = '\0';
    const size_t len = httpd_req_get_url_query_len(req);
    if (len == 0 || len >= dst_size) {
        return;
    }
    if (httpd_req_get_url_query_str(req, dst, dst_size) != ESP_OK) {
        dst[0] = '\0';
    }
}

/* Читает небольшое тело запроса (JSON или form) для POST-обработчиков. */
static int read_body(httpd_req_t *req, char *buf, size_t buf_size)
{
    if (req->content_len == 0) {
        buf[0] = '\0';
        return 0;
    }
    if (req->content_len >= buf_size) {
        return -2;   /* тело больше буфера */
    }
    int received = 0;
    while (received < (int)req->content_len) {
        const int r = httpd_req_recv(req, buf + received, req->content_len - received);
        if (r <= 0) {
            return -1;
        }
        received += r;
    }
    buf[received] = '\0';
    return received;
}

/* Строка параметров для POST-обработчиков, принимающих оба стиля: страница шлёт
 * "?ip=…&gw=…" в query, form-запросы несут те же пары в теле.
 * Чтение только одного из них делало каждое сохранение со страницы тихим бездействием (no-op). */
static void request_params(httpd_req_t *req, char *dst, size_t dst_size)
{
    dst[0] = '\0';
    copy_query(req, dst, dst_size);
    if (dst[0]) {
        return;
    }
    if (req->content_len > 0 && read_body(req, dst, dst_size) < 0) {
        dst[0] = '\0';
    }
}

/* ---- сторожевой таймер запросов --------------------------------------------------- */
/* Зависшая отправка (Wi-Fi, задавленный радио) навсегда блокирует обработчик.
 * По этой метке времени задача сторожевого таймера замечает проблему и перезагружает плату,
 * вместо того чтобы оставлять её недоступной на дни. */
static volatile int64_t s_req_busy_us;

void web_request_begin(void)
{
    if (s_req_busy_us == 0) {
        s_req_busy_us = esp_timer_get_time();
    }
}

void web_request_end(void)
{
    s_req_busy_us = 0;
}

int64_t web_request_busy_us(void)
{
    const int64_t started = s_req_busy_us;
    return started ? (esp_timer_get_time() - started) : 0;
}

static void send_json(httpd_req_t *req, const char *body, size_t len)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    /* ВСЕ JSON-ответы — keep-alive. Страница опрашивает не только status,
     * но и wifi/devices/time/sim; закрытие каждого такого запроса оставляло
     * TIME_WAIT, за минуты заполняло таблицу lwIP и отбирало ~15–20 КБ
     * внутренней RAM (Wi‑Fi писал «m f null», UI переставал открываться
     * после многочасовой работы). Браузер переиспользует 1–6 соединений. */
    httpd_resp_set_hdr(req, "Connection", "keep-alive");
    httpd_resp_send(req, body, (ssize_t)len);
    web_request_end();
}

/* Добавляет результат одного snprintf и удерживает `used` внутри буфера. Без
 * этой защиты усечённый элемент делал `used` больше буфера, и следующий вызов
 * получал отрицательный размер (переполнение size_t), портя память, пока
 * HTTP-сервер не падал с cache/MMU fault. */
static size_t json_append(size_t used, int n, size_t cap)
{
    if (n < 0) {
        return used;
    }
    if ((size_t)n >= cap - used) {
        return cap - 1;
    }
    return used + (size_t)n;
}

/* JSON-массив семи имён действий BLE-пульта: три системных + четыре общих
 * пользовательских имени из NVS (settings_bt_names_get). */
static void bt_names_json(char *out, size_t cap)
{
    EXT_RAM_BSS_ATTR static char names[BT_CMD_CUSTOM_COUNT][BT_CMD_NAME_LEN];
    EXT_RAM_BSS_ATTR static char esc[BT_CMD_CUSTOM_COUNT][192];
    settings_bt_names_get(names);
    for (int i = 0; i < BT_CMD_CUSTOM_COUNT; i++) {
        json_escape_into(esc[i], sizeof(esc[i]), names[i]);
    }
    snprintf(out, cap,
             "[\"ОТКРЫТЬ\",\"ЗАКРЫТЬ\",\"СТОП\",\"%s\",\"%s\",\"%s\",\"%s\"]",
             esc[0], esc[1], esc[2], esc[3]);
}

static void send_json_error(httpd_req_t *req, const char *status, const char *message)
{
    web_request_end();
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    char buf[192];
    char esc[128];
    json_escape_into(esc, sizeof(esc), message);
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"%s\"}", esc);
    httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

static void send_ok(httpd_req_t *req)
{
    send_json(req, "{\"ok\":true}", 11);
}

/* ---- Главная страница ---------------------------------------------------- */
static esp_err_t index_get(httpd_req_t *req)
{
    const size_t size = (size_t)(web_app_gz_end - web_app_gz_start);
    if (size == 0) {
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req,
                           "The dashboard page was not built.\n"
                           "Run projects\\sysdash\\tools\\build-web.ps1 and flash again.\n");
        return ESP_OK;
    }

    char encoding[16] = {0};
    if (httpd_req_get_hdr_value_str(req, "Accept-Encoding", encoding, sizeof(encoding)) == ESP_OK &&
        strcasestr(encoding, "gzip")) {
        httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    /* Страница не должна приходить из кэша браузера: после обновления прошивки
     * пользователь всё ещё видел старый UI и делал неверные выводы. */
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    httpd_resp_set_hdr(req, "Pragma", "no-cache");
    httpd_resp_set_hdr(req, "Expires", "0");
    httpd_resp_set_hdr(req, "X-Page-Version", CFG_FW_VERSION);
    /* Chunked намеренно: страница ~46 КиБ в gzip, а один
     * httpd_resp_send() упирается в буфер socket, поэтому браузер не получал
     * ответа вообще, хотя /api/status (несколько сотен байт) работал. */
    size_t off = 0;
    while (off < size) {
        size_t n = size - off;
        if (n > 4096) {
            n = 4096;
        }
        if (httpd_resp_send_chunk(req, (const char *)web_app_gz_start + off, n) != ESP_OK) {
            web_request_end();
            return ESP_FAIL;
        }
        off += n;
    }
    httpd_resp_send_chunk(req, NULL, 0);
    web_request_end();
    return ESP_OK;
}

/* Какой канал сейчас является основным маршрутом в интернет. Нужен для
 * голубого глобуса в плашке Wi-Fi/модема: он ровно один — default netif. */
static const char *primary_net_name(void)
{
    /* Не просто default netif/наличие IP: Wi-Fi может быть ассоциирован,
     * когда WAN роутера уже недоступен. net_health проверяет интернет. */
    return net_health_active_name();
}

/* ---- /api/status: состояние --------------------------------------------- */
static esp_err_t status_get(httpd_req_t *req)
{
    web_request_begin();
    char query[128];
    copy_query(req, query, sizeof(query));
    char since_str[16] = {0};
    query_param(query, "since", since_str, sizeof(since_str));
    /* Страница, пережившая перезагрузку платы, всё ещё шлёт старый, больший id;
     * с обнулённым счётчиком все события были бы отфильтрованы, поэтому такой
     * "будущий" курсор трактуем как "отдать всё". */
    uint32_t since = since_str[0] ? (uint32_t)strtoul(since_str, NULL, 10) : 0;
    if (since > eventlog_last_id()) {
        since = 0;
    }

    /* Оба буфера выделяются в куче: стек httpd-задачи 8 КиБ, и фрейм с
     * sys_info_t плюс 6-КиБ массив событий его переполнил бы. Явно
     * используем PSRAM — этот endpoint опрашивается каждые несколько секунд,
     * и выделение 17 КиБ из тесной DRAM каждый раз её фрагментирует (free
     * падал до ~12 КиБ за часы). */
    char *body = heap_caps_malloc(11264, MALLOC_CAP_SPIRAM);
    char *evbuf = heap_caps_malloc(6144, MALLOC_CAP_SPIRAM);
    if (!body) {
        body = malloc(11264);
    }
    if (!evbuf) {
        evbuf = malloc(6144);
    }
    if (!body || !evbuf) {
        free(body);
        free(evbuf);
        send_json_error(req, "500 Internal Server Error", "out of memory");
        return ESP_OK;
    }

    /* static намеренно: этот endpoint опрашивается каждые 400 мс, а
     * sys_info_t на стеке HTTP-задачи (плюс форматирование JSON) рискует
     * переполнить стек. */
    EXT_RAM_BSS_ATTR static sys_info_t info;
    telemetry_get(&info);

    /* telemetry_to_json уже закрывает документ '}', а light, events и
     * доля устройства вклеиваются в тот же объект до него. */
    const int n = telemetry_to_json(&info, body, 6200);
    if (n < 4 || body[n - 1] != '}') {
        free(body);
        free(evbuf);
        send_json_error(req, "500 Internal Server Error", "telemetry does not fit");
        return ESP_OK;
    }
    size_t used = (size_t)n - 1;

    eventlog_render_since(since, evbuf, 6144);
    bt_light_t light;
    bt_get_light(&light);
    char addr[40], dev[80];
    json_escape_into(addr, sizeof(addr), light.addr);
    json_escape_into(dev, sizeof(dev), light.device);
    char ipbuf[160];
    ip5306_json(ipbuf, sizeof(ipbuf));
    /* Статусы уведомлений (SMTP/Telegram/MQTT) — для плашек в шапке. */
    EXT_RAM_BSS_ATTR static char nst[1024];
    notify_status_json(nst, sizeof(nst));
    const char *primary = primary_net_name();
    const int m = snprintf(body + used, 11264 - used,
                           ",\"ms\":%u,\"ip5306\":%s,\"notify\":{%s},\"diag\":{\"boots\":%u,\"alive\":%u,\"missed\":%u},"
                           "\"light\":{\"action\":%u,\"matched\":%d,\"seq\":%u,\"at\":%u,"
        "\"addr\":\"%s\",\"device\":\"%s\"},\"net\":{\"primary\":\"%s\",\"wifi\":%d,\"gprs\":%d},"
                           "\"events\":%s}",
                           (unsigned)((esp_timer_get_time() / 1000LL) % 1000),
                           ipbuf, nst, (unsigned)diag_boots(), (unsigned)diag_alive(),
                           (unsigned)diag_boots_since_alive(),
                           (unsigned)light.action, light.matched ? 1 : 0, (unsigned)light.seq,
        (unsigned)light.uptime_s, addr, dev, primary,
        (int)net_health_wifi_ok(), (int)net_health_ppp_ok(), evbuf);
    free(evbuf);
    if (m < 0 || (size_t)m >= 11264 - used) {
        free(body);
        send_json_error(req, "500 Internal Server Error", "events do not fit");
        return ESP_OK;
    }
    used += (size_t)m;

    send_json(req, body, used);
    free(body);
    return ESP_OK;
}

/* /api/tasks — диагностика: счётчики времени выполнения задач (µs), стек и ядро.
 * Полезно искать, какая задача грузит CPU. */
static esp_err_t tasks_get(httpd_req_t *req)
{
    web_request_begin();
    const UBaseType_t nt = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *arr = (TaskStatus_t *)calloc(nt, sizeof(TaskStatus_t));
    if (!arr) {
        send_json_error(req, "500 Internal Server Error", "out of memory");
        return ESP_OK;
    }
    const UBaseType_t got = uxTaskGetSystemState(arr, nt, NULL);
    EXT_RAM_BSS_ATTR static char buf[4096];
    int used = snprintf(buf, sizeof(buf), "{\"now_us\":%lld,\"n\":%u,\"tasks\":[",
                        (long long)esp_timer_get_time(), (unsigned)got);
    for (UBaseType_t i = 0; i < got && used > 0 && used < (int)sizeof(buf) - 200; i++) {
        used += snprintf(buf + used, sizeof(buf) - (size_t)used,
                         "%s{\"name\":\"%s\",\"num\":%u,\"state\":%u,\"prio\":%u,"
                         "\"runtime_us\":%lu,\"stack_free\":%u}",
                         i ? "," : "", arr[i].pcTaskName, (unsigned)arr[i].xTaskNumber,
                         (unsigned)arr[i].eCurrentState, (unsigned)arr[i].uxCurrentPriority, (unsigned long)arr[i].ulRunTimeCounter,
                         (unsigned)arr[i].usStackHighWaterMark);
    }
    used += snprintf(buf + used, sizeof(buf) - (size_t)used, "]}");
    free(arr);
    send_json(req, buf, (size_t)used);
    return ESP_OK;
}
/* Компактные, по одному замеру, числа для графиков. */
static esp_err_t history_get(httpd_req_t *req)
{
    (void)req;
    EXT_RAM_BSS_ATTR static sys_info_t info;
    telemetry_get(&info);
    char body[640];
    int n = snprintf(body, sizeof(body),
                     "{\"cpu\":%.1f,\"heapFree\":%u,\"psramFree\":%u,\"temp\":%.1f,\"rssi\":%d,"
                     "\"uptime\":%u,\"timeValid\":%d,\"localHms\":%u}",
                     (double)info.load_total, (unsigned)info.heap_free,
                     (unsigned)info.psram_free, (double)info.temp_cpu, (int)info.wifi_rssi,
                     (unsigned)info.uptime_s, info.time_valid ? 1 : 0,
                     (unsigned)info.time_local_hms);
    send_json(req, body, (size_t)n);
    return ESP_OK;
}

/* ---- /api/wifi: настройки Wi-Fi ----------------------------------------- */
static esp_err_t wifi_get(httpd_req_t *req)
{
    wifi_stats_t w;
    wifi_get_stats(&w);
    bool ap_on = false;
    char ap_ssid[40] = {0}, ap_ip[16] = {0};
    wifi_get_ap_info(&ap_on, ap_ssid, sizeof(ap_ssid), ap_ip, sizeof(ap_ip));
    char ssid[80];
    char ap_ssid_json[80];
    json_escape_into(ssid, sizeof(ssid), w.ssid);
    json_escape_into(ap_ssid_json, sizeof(ap_ssid_json), ap_ssid);
    char body[900];
    int n = snprintf(body, sizeof(body),
                     "{\"connected\":%d,\"state\":%u,\"ssid\":\"%s\",\"ip\":\"%s\",\"gw\":\"%s\","
                     "\"mask\":\"%s\",\"mac\":\"%s\",\"bssid\":\"%s\",\"rssi\":%d,\"channel\":%u,"
                     "\"noise\":%d,\"staticIp\":%d,\"connects\":%u,\"disconnects\":%u,"
                     "\"apEnabled\":%d,\"apSsid\":\"%s\",\"apIp\":\"%s\"}",
                     w.connected ? 1 : 0, (unsigned)w.state, ssid, w.ip, w.gw, w.mask, w.mac,
                     w.bssid, (int)w.rssi, (unsigned)w.channel, (int)w.noise_floor,
                     w.static_ip ? 1 : 0, (unsigned)w.connect_count, (unsigned)w.disconnect_count,
                     ap_on ? 1 : 0, ap_ssid_json, ap_ip);
    send_json(req, body, (size_t)n);
    return ESP_OK;
}

/* ---- /api/settings: GET всего, дамп-обработчики по секциям -------------- */
static void render_ntp(char *dst, size_t size, const sysdash_ntp_cfg_t *ntp)
{
    char server[96];
    json_escape_into(server, sizeof(server), ntp->server);
    snprintf(dst, size,
             "{\"enabled\":%d,\"server\":\"%s\",\"tz\":%d,\"syncMin\":%u}",
             ntp->enabled ? 1 : 0, server, (int)ntp->tz_offset_min, (unsigned)ntp->sync_min);
}

static void render_wifi_cfg(char *dst, size_t size, const sysdash_wifi_cfg_t *w)
{
    char ssid[80], apssid[80], appass[80];
    json_escape_into(ssid, sizeof(ssid), w->ssid);
    json_escape_into(apssid, sizeof(apssid), w->ap_ssid);
    json_escape_into(appass, sizeof(appass), w->ap_pass);
    snprintf(dst, size,
             "{\"ssid\":\"%s\",\"pass\":\"%s\",\"dhcp\":%d,\"ip\":\"%s\",\"gw\":\"%s\","
             "\"mask\":\"%s\",\"dns\":\"%s\",\"ap\":{\"enabled\":%d,\"ssid\":\"%s\",\"pass\":\"%s\","
             "\"ip\":\"%s\"}}",
             ssid, w->pass, w->ip.dhcp ? 1 : 0, w->ip.addr, w->ip.gw, w->ip.mask, w->ip.dns,
             w->ap_enabled ? 1 : 0, apssid, appass, w->ap_ip);
}

static esp_err_t settings_get(httpd_req_t *req)
{
    sysdash_wifi_cfg_t wifi, wifi_def;
    sysdash_ntp_cfg_t ntp, ntp_def;
    settings_wifi(&wifi);
    settings_ntp(&ntp);
    settings_factory_wifi(&wifi_def);
    settings_factory_ntp(&ntp_def);

    char *body = malloc(2560);
    if (!body) {
        send_json_error(req, "500 Internal Server Error", "out of memory");
        return ESP_OK;
    }
    char w1[640], w2[640], n1[256], n2[256];
    render_wifi_cfg(w1, sizeof(w1), &wifi);
    render_wifi_cfg(w2, sizeof(w2), &wifi_def);
    render_ntp(n1, sizeof(n1), &ntp);
    render_ntp(n2, sizeof(n2), &ntp_def);
    int n = snprintf(body, 2560,
                     "{\"wifi\":%s,\"ntp\":%s,\"timeSource\":%u,\"defaults\":{\"wifi\":%s,\"ntp\":%s},"
                     "\"limits\":{\"tzMin\":-720,\"tzMax\":840,\"syncMinMin\":15,"
                     "\"syncMinMax\":1440}}",
                     w1, n1, (unsigned)settings_time_source(), w2, n2);
    send_json(req, body, (size_t)n);
    free(body);
    return ESP_OK;
}

/* Страница шлёт form-тело; каждое значение необязательно. */
/* Копирует значение с безопасным усечением: компилятор не пропускает простой
 * snprintf "%s" в меньшее поле, а усечение здесь — именно то, что нужно. */
static void copy_str(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0) {
        return;
    }
    size_t n = strlen(src ? src : "");
    if (n >= dst_size) {
        n = dst_size - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void form_str(const char *body, const char *key, char *out, size_t out_size)
{
    if (!query_param(body, key, out, out_size)) {
        out[0] = '\0';
    }
}

/* Читает одно поле из JSON-тела ({"key":"..."}) или из form-тела (key=...).
 * Для настроек и модемных endpoint'ов страница шлёт JSON. */
static bool json_field(const char *json, const char *key, char *out, size_t cap);

static void body_field(const char *body, const char *key, char *out, size_t out_size)
{
    if (body && body[0] == '{') {
        if (!json_field(body, key, out, out_size)) {
            out[0] = '\0';
        }
    } else {
        form_str(body, key, out, out_size);
    }
}

static esp_err_t settings_ntp_post(httpd_req_t *req)
{
    EXT_RAM_BSS_ATTR static char body[512];
    request_params(req, body, sizeof(body));    if (!body[0]) {
        /* Никогда не сообщать об успехе для сохранения без полей: так
         * случалось, когда клиент присылал значения в неподдерживаемом месте. */
        send_json_error(req, "400 Bad Request", "нет параметров запроса");
        return ESP_OK;
    }
    sysdash_ntp_cfg_t ntp;
    settings_ntp(&ntp);

    char v[128];
    form_str(body, "enabled", v, sizeof(v));
    if (v[0]) {
        ntp.enabled = strcmp(v, "0") != 0 && strcmp(v, "false") != 0;
    }
    form_str(body, "server", v, sizeof(v));
    if (v[0]) {
        copy_str(ntp.server, sizeof(ntp.server), v);
    }
    form_str(body, "tz", v, sizeof(v));
    if (v[0]) {
        ntp.tz_offset_min = (int16_t)atoi(v);
    }
    form_str(body, "syncMin", v, sizeof(v));
    if (v[0]) {
        long m = strtol(v, NULL, 10);
        ntp.sync_min = (uint32_t)m;
    }
    if (settings_set_ntp(&ntp) != ESP_OK) {
        send_json_error(req, "500 Internal Server Error", "nvs write failed");
        return ESP_OK;
    }
    time_sync_apply(&ntp);
    send_ok(req);
    return ESP_OK;
}

static esp_err_t settings_timesrc_post(httpd_req_t *req)
{
    char query[64];
    copy_query(req, query, sizeof(query));
    char src[8] = {0};
    query_param(query, "src", src, sizeof(src));
    settings_set_time_source((uint8_t)atoi(src));
    send_ok(req);
    return ESP_OK;
}

/* ---- /api/notify: настройки уведомлений (Telegram/почта/MQTT) ------------ */
static void send_queued(httpd_req_t *req);   /* определена ниже */
/* GET отдаёт все поля карточек и статусы каналов; пароли тоже возвращаются
 * (UI показывает их точками и раскрывает кнопкой-глазом — как в карточке Wi-Fi). */
static esp_err_t notify_get(httpd_req_t *req)
{
    notify_cfg_t c;
    notify_get_cfg(&c);
    EXT_RAM_BSS_ATTR static char body[4096];
    char pxhost[144], pxuser[112], pxpass[144];
    json_escape_into(pxhost, sizeof(pxhost), c.tg_proxy.host);
    json_escape_into(pxuser, sizeof(pxuser), c.tg_proxy.user);
    json_escape_into(pxpass, sizeof(pxpass), c.tg_proxy.pass);
    int n = 0;
    n += snprintf(body + n, sizeof(body) - (size_t)n,
        "{\"tg\":{\"enable\":%u,\"rx\":%u,\"link\":%u,\"period\":%u,\"events\":%u,\"token\":\"%s\",\"chat\":\"%s\"},"
        "\"proxy\":{\"mode\":%u,\"type\":%u,\"tls\":%u,\"host\":\"%s\",\"port\":%u,"
        "\"user\":\"%s\",\"pass\":\"%s\"},"
        "\"em\":{\"enable\":%u,\"link\":%u,\"period\":%u,\"events\":%u,\"host\":\"%s\",\"port\":%u,"
        "\"user\":\"%s\",\"pass\":\"%s\",\"from\":\"%s\",\"to\":\"%s\","
        "\"rx\":%u,\"imap_host\":\"%s\",\"imap_port\":%u,\"imap_period\":%u},"
        "\"mq\":{\"enable\":%u,\"link\":%u,\"events\":%u,\"period_s\":%u,\"host\":\"%s\",\"port\":%u,"
        "\"user\":\"%s\",\"pass\":\"%s\",\"client\":\"%s\",\"base\":\"%s\"},"
        "\"temp\":{\"high\":%u,\"low\":%u},",
        (unsigned)c.tg_enable, (unsigned)c.tg_rx, (unsigned)c.tg_link, (unsigned)c.tg_period, (unsigned)c.tg_events,
        c.tg_token, c.tg_chat,
        (unsigned)c.tg_proxy.mode, (unsigned)c.tg_proxy.type, (unsigned)c.tg_proxy.tls,
        pxhost, (unsigned)c.tg_proxy.port, pxuser, pxpass,
        (unsigned)c.em_enable, (unsigned)c.em_link, (unsigned)c.em_period, (unsigned)c.em_events,
        c.em_host, (unsigned)c.em_port, c.em_user, c.em_pass, c.em_from, c.em_to,
        (unsigned)c.em_rx, c.em_imap_host, (unsigned)c.em_imap_port,
        (unsigned)c.em_imap_period,
        (unsigned)c.mq_enable, (unsigned)c.mq_link, (unsigned)c.mq_events, (unsigned)c.mq_period_s,
        c.mq_host, (unsigned)c.mq_port, c.mq_user, c.mq_pass, c.mq_client, c.mq_base,
        (unsigned)c.temp_high, (unsigned)c.temp_low);
    /* Статусы каналов (отдельный фрагмент, чтобы не экранировать текст ошибок). */
    EXT_RAM_BSS_ATTR static char st[1024];
    notify_status_json(st, sizeof(st));
    n += snprintf(body + n, sizeof(body) - (size_t)n, "\"status\":{%s}}", st);
    if (n <= 0 || (size_t)n >= sizeof(body)) {
        send_json_error(req, "500 Internal Server Error", "notify json too large");
        return ESP_OK;
    }
    send_json(req, body, (size_t)n);
    return ESP_OK;
}

static esp_err_t notify_post(httpd_req_t *req)
{
    EXT_RAM_BSS_ATTR static char body[4096];
    const int n = read_body(req, body, sizeof(body) - 1);
    if (n <= 0) {
        send_json_error(req, "400 Bad Request", "нет тела запроса");
        return ESP_OK;
    }
    body[n] = '\0';
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_json_error(req, "400 Bad Request", "некорректный JSON");
        return ESP_OK;
    }
    notify_cfg_t c;
    notify_get_cfg(&c);
    cJSON *o;
    if ((o = cJSON_GetObjectItem(root, "tg"))) {
        c.tg_enable = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "enable"));
        c.tg_rx = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "rx"));
        c.tg_link = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "link"));
        c.tg_period = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "period"));
        c.tg_events = (uint16_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "events"));
        cJSON *s = cJSON_GetObjectItem(o, "token");
        if (cJSON_IsString(s)) {
            copy_str(c.tg_token, sizeof(c.tg_token), s->valuestring);
        }
        s = cJSON_GetObjectItem(o, "chat");
        if (cJSON_IsString(s)) {
            copy_str(c.tg_chat, sizeof(c.tg_chat), s->valuestring);
        }
    }
    if ((o = cJSON_GetObjectItem(root, "proxy"))) {
        cJSON *pm = cJSON_GetObjectItem(o, "mode");
        if (cJSON_IsNumber(pm)) {
            c.tg_proxy.mode = (uint8_t)pm->valuedouble;
        } else {
            cJSON *pe = cJSON_GetObjectItem(o, "enable");
            if (cJSON_IsNumber(pe)) {
                c.tg_proxy.mode = pe->valuedouble ? TG_PROXY_BOTH : TG_PROXY_OFF;
            }
        }
        c.tg_proxy.type = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "type"));
        c.tg_proxy.tls = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "tls"));
        c.tg_proxy.port = (uint16_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "port"));
        cJSON *s = cJSON_GetObjectItem(o, "host");
        if (cJSON_IsString(s)) {
            copy_str(c.tg_proxy.host, sizeof(c.tg_proxy.host), s->valuestring);
        }
        s = cJSON_GetObjectItem(o, "user");
        if (cJSON_IsString(s)) {
            copy_str(c.tg_proxy.user, sizeof(c.tg_proxy.user), s->valuestring);
        }
        s = cJSON_GetObjectItem(o, "pass");
        if (cJSON_IsString(s)) {
            copy_str(c.tg_proxy.pass, sizeof(c.tg_proxy.pass), s->valuestring);
        }
    }
    if ((o = cJSON_GetObjectItem(root, "em"))) {
        c.em_enable = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "enable"));
        c.em_link = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "link"));
        c.em_period = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "period"));
        c.em_events = (uint16_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "events"));
        c.em_port = (uint16_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "port"));
        c.em_rx = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "rx"));
        c.em_imap_port = (uint16_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "imap_port"));
        c.em_imap_period = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "imap_period"));
        cJSON *s = cJSON_GetObjectItem(o, "host");
        if (cJSON_IsString(s)) {
            copy_str(c.em_host, sizeof(c.em_host), s->valuestring);
        }
        s = cJSON_GetObjectItem(o, "user");
        if (cJSON_IsString(s)) {
            copy_str(c.em_user, sizeof(c.em_user), s->valuestring);
        }
        s = cJSON_GetObjectItem(o, "pass");
        if (cJSON_IsString(s)) {
            copy_str(c.em_pass, sizeof(c.em_pass), s->valuestring);
        }
        s = cJSON_GetObjectItem(o, "from");
        if (cJSON_IsString(s)) {
            copy_str(c.em_from, sizeof(c.em_from), s->valuestring);
        }
        s = cJSON_GetObjectItem(o, "to");
        if (cJSON_IsString(s)) {
            copy_str(c.em_to, sizeof(c.em_to), s->valuestring);
        }
        s = cJSON_GetObjectItem(o, "imap_host");
        if (cJSON_IsString(s)) {
            copy_str(c.em_imap_host, sizeof(c.em_imap_host), s->valuestring);
        }
    }
    if ((o = cJSON_GetObjectItem(root, "mq"))) {
        c.mq_enable = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "enable"));
        c.mq_link = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "link"));
        c.mq_events = (uint16_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "events"));
        c.mq_period_s = (uint16_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "period_s"));
        c.mq_port = (uint16_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "port"));
        cJSON *s = cJSON_GetObjectItem(o, "host");
        if (cJSON_IsString(s)) {
            copy_str(c.mq_host, sizeof(c.mq_host), s->valuestring);
        }
        s = cJSON_GetObjectItem(o, "user");
        if (cJSON_IsString(s)) {
            copy_str(c.mq_user, sizeof(c.mq_user), s->valuestring);
        }
        s = cJSON_GetObjectItem(o, "pass");
        if (cJSON_IsString(s)) {
            copy_str(c.mq_pass, sizeof(c.mq_pass), s->valuestring);
        }
        s = cJSON_GetObjectItem(o, "client");
        if (cJSON_IsString(s)) {
            copy_str(c.mq_client, sizeof(c.mq_client), s->valuestring);
        }
        s = cJSON_GetObjectItem(o, "base");
        if (cJSON_IsString(s)) {
            copy_str(c.mq_base, sizeof(c.mq_base), s->valuestring);
        }
    }
    if ((o = cJSON_GetObjectItem(root, "temp"))) {
        c.temp_high = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "high"));
        c.temp_low = (uint8_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "low"));
    }
    cJSON_Delete(root);
    if (notify_set_cfg(&c) != ESP_OK) {
        send_json_error(req, "500 Internal Server Error", "nvs write failed");
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

static esp_err_t notify_test_post(httpd_req_t *req)
{
    char query[32];
    copy_query(req, query, sizeof(query));
    char ch[8] = {0};
    query_param(query, "ch", ch, sizeof(ch));
    const uint8_t c = (uint8_t)(ch[0] == '0' ? NOTIFY_CH_TG : (ch[0] == '1' ? NOTIFY_CH_EM : NOTIFY_CH_MQ));
    const esp_err_t err = notify_test(c);
    if (err == ESP_ERR_INVALID_STATE) {
        send_json_error(req, "400 Bad Request", "канал отключён — включите «Отправка включена»");
    } else if (err != ESP_OK) {
        send_json_error(req, "400 Bad Request", "тест не поставлен");
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t notify_proxytest_post(httpd_req_t *req)
{
    const esp_err_t err = notify_proxy_test();
    if (err == ESP_ERR_INVALID_STATE) {
        send_json_error(req, "400 Bad Request", "прокси выключен — включите «Использовать прокси»");
    } else if (err != ESP_OK) {
        send_json_error(req, "400 Bad Request", "не заданы адрес и порт прокси");
    } else {
        send_ok(req);
    }
    return ESP_OK;
}

/* ---- /api/settings/ui (радиус петли разворота провода R) ---------------- */
static esp_err_t settings_ui_get(httpd_req_t *req)
{
    char body[96];
    int n = snprintf(body, sizeof(body), "{\"loopR\":%u,\"min\":5,\"max\":200,\"def\":%u}",
                     (unsigned)settings_wire_loop_r(), (unsigned)CFG_WIRE_LOOP_R_DEFAULT);
    send_json(req, body, (size_t)n);
    return ESP_OK;
}

static esp_err_t settings_ui_post(httpd_req_t *req)
{
    EXT_RAM_BSS_ATTR static char body[128];
    request_params(req, body, sizeof(body));
    char v[16] = {0};
    form_str(body, "loopR", v, sizeof(v));
    if (!v[0]) {
        send_json_error(req, "400 Bad Request", "нет loopR");
        return ESP_OK;
    }
    const long r = strtol(v, NULL, 10);
    if (r < 5 || r > 200) {
        send_json_error(req, "400 Bad Request", "R петли 5…200");
        return ESP_OK;
    }
    if (settings_set_wire_loop_r((uint16_t)r) != ESP_OK) {
        send_json_error(req, "500 Internal Server Error", "nvs write failed");
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

/* Повторное применение Wi-Fi конфигурации рвёт текущий линк, а вместе с ним и
 * HTTP-ответ, который мы собираемся отправить. Поэтому ответ уходит первым, а
 * новые настройки применяются чуть позже: страница знает, что сохранение
 * сработало, и может перейти на новый адрес. */
static void wifi_apply_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(600));
    wifi_apply();
    vTaskDelete(NULL);
}

static void wifi_apply_deferred(void)
{
    if (xTaskCreate(wifi_apply_task, "wifi_apply", 3072, NULL, 5, NULL) != pdPASS) {
        wifi_apply();
    }
}

static esp_err_t settings_wifi_post(httpd_req_t *req)
{
    EXT_RAM_BSS_ATTR static char body[640];
    request_params(req, body, sizeof(body));
    if (!body[0]) {
        /* Никогда не сообщать об успехе для сохранения без полей: так
         * случалось, когда клиент присылал значения в неподдерживаемом месте. */
        send_json_error(req, "400 Bad Request", "нет параметров запроса");
        return ESP_OK;
    }
    sysdash_wifi_cfg_t wifi;
    settings_wifi(&wifi);

    char v[128];
    form_str(body, "ssid", v, sizeof(v));
    if (v[0]) {
        copy_str(wifi.ssid, sizeof(wifi.ssid), v);
    }
    /* Пароль может быть законно очищен (открытая сеть). */
    char pass[80];
    if (query_param(body, "pass", pass, sizeof(pass))) {
        copy_str(wifi.pass, sizeof(wifi.pass), pass);
    }
    form_str(body, "dhcp", v, sizeof(v));
    if (v[0]) {
        wifi.ip.dhcp = strcmp(v, "1") == 0 || strcmp(v, "true") == 0;
    }
    form_str(body, "ip", v, sizeof(v));
    if (v[0]) {
        copy_str(wifi.ip.addr, sizeof(wifi.ip.addr), v);
    }
    form_str(body, "gw", v, sizeof(v));
    if (v[0]) {
        copy_str(wifi.ip.gw, sizeof(wifi.ip.gw), v);
    }
    form_str(body, "mask", v, sizeof(v));
    if (v[0]) {
        copy_str(wifi.ip.mask, sizeof(wifi.ip.mask), v);
    }
    form_str(body, "dns", v, sizeof(v));
    if (v[0]) {
        copy_str(wifi.ip.dns, sizeof(wifi.ip.dns), v);
    }
    form_str(body, "apEnabled", v, sizeof(v));
    if (v[0]) {
        wifi.ap_enabled = strcmp(v, "1") == 0 || strcmp(v, "true") == 0;
    }
    form_str(body, "apSsid", v, sizeof(v));
    if (v[0]) {
        copy_str(wifi.ap_ssid, sizeof(wifi.ap_ssid), v);
    }
    form_str(body, "apPass", v, sizeof(v));
    if (v[0]) {
        copy_str(wifi.ap_pass, sizeof(wifi.ap_pass), v);
    }
    form_str(body, "apIp", v, sizeof(v));
    if (v[0]) {
        copy_str(wifi.ap_ip, sizeof(wifi.ap_ip), v);
    }
    if (settings_set_wifi(&wifi) != ESP_OK) {
        send_json_error(req, "500 Internal Server Error", "nvs write failed");
        return ESP_OK;
    }
    send_ok(req);
    wifi_apply_deferred();
    return ESP_OK;
}

static esp_err_t settings_reset_post(httpd_req_t *req)
{
    settings_factory_reset();
    /* Таблицы больше нет, значит и сохранённые bond'ы должны уйти: bond без
     * строки — это устройство, которое нельзя ни использовать, ни спарить заново. */
    bt_wipe_bonds();
    sysdash_ntp_cfg_t ntp;
    settings_ntp(&ntp);
    time_sync_apply(&ntp);
    send_ok(req);
    wifi_apply_deferred();
    ESP_LOGW(TAG, "factory reset requested from the page");
    return ESP_OK;
}

/* ---- /api/time: часы ---------------------------------------------------- */
static esp_err_t time_get(httpd_req_t *req)
{
    time_state_t t;
    time_get_state(&t);
    char server[96];
    json_escape_into(server, sizeof(server), t.server);
    char body[512];
    int n = snprintf(body, sizeof(body),
                     "{\"valid\":%d,\"enabled\":%d,\"year\":%u,\"month\":%u,\"day\":%u,"
                     "\"hms\":%u,\"unix\":%u,\"tz\":%d,\"server\":\"%s\",\"syncMin\":%u,"
                     "\"lastSync\":%u,\"nextSync\":%u,\"syncs\":%u,\"source\":%u,"
                     "\"stale\":%d,\"manual\":%d}",
                     t.valid ? 1 : 0, t.enabled ? 1 : 0, (unsigned)t.year, (unsigned)t.month,
                     (unsigned)t.day, (unsigned)t.local_hms, (unsigned)t.unix_utc,
                     (int)t.tz_offset_min, server, (unsigned)t.sync_min,
                     (unsigned)t.last_sync_s, (unsigned)t.next_sync_s, (unsigned)t.syncs,
                     (unsigned)t.source, t.stale ? 1 : 0, t.manual ? 1 : 0);
    send_json(req, body, (size_t)n);
    return ESP_OK;
}

/* Ручная установка часов: POST /api/time/set?unix=... (или телом unix=...).
 * Время вводится, когда сервисы недоступны; считается «не синхронизировано
 * более 72 ч» (флаг stale выставляет time_sync_set_manual). */
static esp_err_t time_set_post(httpd_req_t *req)
{
    char body[256];
    /* Клиент присылает параметры в query строке (как и остальные POST-страницы). */
    request_params(req, body, sizeof(body));
    if (!body[0]) {
        send_json_error(req, "400 Bad Request", "нет параметров запроса");
        return ESP_OK;
    }
    char v[32];
    if (!query_param(body, "unix", v, sizeof(v))) {
        send_json_error(req, "400 Bad Request", "нет unix");
        return ESP_OK;
    }
    const long long unix = strtoll(v, NULL, 10);
    if (unix < 1600000000LL || unix > 4102444800LL) {   /* 2020 .. 2100 */
        send_json_error(req, "400 Bad Request", "некорректное время");
        return ESP_OK;
    }
    if (time_sync_set_manual((uint32_t)unix) != ESP_OK) {
        send_json_error(req, "500 Internal Server Error", "не удалось установить время");
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

static esp_err_t time_sync_post(httpd_req_t *req)
{
    const esp_err_t err = time_sync_now();
    if (err != ESP_OK) {
        send_json_error(req, "409 Conflict", esp_err_to_name(err));
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

/* ---- диагностика силового чипа ----------------------------------------- */
/* SYS_CTL0 чипа IP5306: бит 5 = boost enable, бит 1 = boost keep on. От
 * батареи именно эти два бита решают, выживает ли рейка 5 В. */
static void ip5306_json(char *out, size_t n)
{
    /* 0x70 бит3 = зарядка, 0x71 бит3 = заряд завершён. С полным элементом чип
     * перестаёт заряжать, поэтому "USB подключён" = зарядка ИЛИ завершён. */
    const int r70 = ip5306_read_reg(0x70);
    const int r71 = ip5306_read_reg(0x71);
    const int chg = r70 < 0 ? -1 : ((r70 >> 3) & 1);
    const int full = r71 < 0 ? -1 : ((r71 >> 3) & 1);
    int m = snprintf(out, n, "{\"present\":%d,\"ctl0\":%d,\"boost\":%d,\"keep\":%d,"
                     "\"reg70\":%d,\"reg71\":%d,\"chg\":%d,\"full\":%d,\"level\":%d}",
             ip5306_present() ? 1 : 0, ip5306_ctl0(),
             ip5306_boost_enabled(), ip5306_boost_keep_on(),
             r70, r71, chg, full, ip5306_battery_level());
    if (m < 0 || (size_t)m >= n) {
        /* Не влезло (все поля -1, чип не отвечает) — отдаём короткий, но
         * валидный фрагмент: усечённый JSON ломал страницу («нет связи»). */
        snprintf(out, n, "{\"present\":%d,\"level\":%d}",
                 ip5306_present() ? 1 : 0, ip5306_battery_level());
    }
}

/* ---- endpoint'ы /api/bt ------------------------------------------------ */
static esp_err_t bt_enable_post(httpd_req_t *req)
{
    char query[48];
    copy_query(req, query, sizeof(query));
    char on[8] = {0};
    query_param(query, "on", on, sizeof(on));
    bt_set_enabled(strcmp(on, "0") != 0);
    send_ok(req);
    return ESP_OK;
}
static esp_err_t bt_devices_get(httpd_req_t *req)
{
    web_request_begin();
    /* ~16 КиБ bt_device_info_t: держим в PSRAM, а не в тесной DRAM. */
    EXT_RAM_BSS_ATTR static bt_device_info_t devs[BT_MAX_ROWS];
    const size_t n = bt_list_devices(devs, BT_MAX_ROWS);
    bt_status_t st;
    bt_get_status(&st);
    bt_light_t light;
    bt_get_light(&light);

    EXT_RAM_BSS_ATTR static char body[20480];
    char own_name[64];
    json_escape_into(own_name, sizeof(own_name), st.name);
    EXT_RAM_BSS_ATTR static char action_names[1024];
    bt_names_json(action_names, sizeof(action_names));
    size_t used = (size_t)snprintf(
        body, sizeof(body),
        "{\"scanning\":%d,\"enabled\":%d,\"state\":%u,\"addr\":\"%s\",\"name\":\"%s\","
        "\"links\":%u,\"subs\":%u,\"txPower\":%d,\"classic\":false,"
        "\"heard\":%u,\"scanAge\":%u,"
        "\"actions\":[\"open\",\"close\",\"stop\",\"c1\",\"c2\",\"c3\",\"c4\"],"
        "\"actionNames\":%s,\"devices\":[",
        st.scanning ? 1 : 0, st.enabled ? 1 : 0, (unsigned)st.state, st.addr, own_name,
        (unsigned)st.links, (unsigned)st.subscribers, (int)st.tx_power,
        (unsigned)st.seen, (unsigned)st.scan_age_s, action_names);

    for (size_t i = 0; i < n; i++) {
        const bt_device_info_t *d = &devs[i];
        char name[96], adv[96], perr[96];
        EXT_RAM_BSS_ATTR static char cmds[CFG_ACT_COUNT][224];
        json_escape_into(name, sizeof(name), d->name);
        json_escape_into(adv, sizeof(adv), d->adv_name);
        for (int a = 0; a < CFG_ACT_COUNT; a++) {
            json_escape_into(cmds[a], sizeof(cmds[a]), d->cmd[a]);
        }
        json_escape_into(perr, sizeof(perr), d->pair_error);
        if (used + 2200 >= sizeof(body)) {
            break;
        }
        used = json_append(used, snprintf(
            body + used, sizeof(body) - used,
            "%s{\"addr\":\"%s\",\"name\":\"%s\",\"advName\":\"%s\",\"saved\":%d,"
            "\"bonded\":%d,\"confirmed\":%d,\"encrypted\":%d,\"legacyOnly\":%d,\"pairable\":%d,\"pairState\":%u,\"pairError\":\"%s\","
            "\"seen\":%d,\"connected\":%d,\"ble\":%d,"
            "\"rssi\":%d,\"advRssi\":%d,\"battery\":%d,\"hasBattery\":%d,"
            "\"cmds\":[\"%s\",\"%s\",\"%s\",\"%s\",\"%s\",\"%s\",\"%s\"],\"events\":%u,\"lastEvent\":%u}",
            i ? "," : "", d->addr, name, adv, d->saved ? 1 : 0, d->bonded ? 1 : 0,
            (d->confirmed || d->bonded) ? 1 : 0, d->encrypted ? 1 : 0,
            bt_is_legacy_only(d->addr) ? 1 : 0, d->pairable ? 1 : 0, (unsigned)d->pair_state, perr,
            d->seen ? 1 : 0, d->connected ? 1 : 0, d->is_ble ? 1 : 0,
            (int)d->rssi, (int)d->adv_rssi,
            d->has_battery ? (int)d->battery : -1, d->has_battery ? 1 : 0,
            cmds[0], cmds[1], cmds[2], cmds[3], cmds[4], cmds[5], cmds[6],
            (unsigned)d->events, (unsigned)d->last_event_s), sizeof(body));
    }
    used = json_append(used, snprintf(body + used, sizeof(body) - used, "]}"), sizeof(body));
    send_json(req, body, used);
    (void)light;
    return ESP_OK;
}

/* Одна группа — "07 F4 E1": байты из двух hex-цифр через один пробел. */
static bool hex_group_ok(const char *s, size_t len)
{
    size_t i = 0;
    int bytes = 0;
    while (i < len) {
        if (i + 1 >= len) {
            return false;
        }
        const char hi = s[i];
        const char lo = s[i + 1];
        const bool ok = ((hi >= '0' && hi <= '9') || (hi >= 'A' && hi <= 'F') || (hi >= 'a' && hi <= 'f')) &&
                        ((lo >= '0' && lo <= '9') || (lo >= 'A' && lo <= 'F') || (lo >= 'a' && lo <= 'f'));
        if (!ok) {
            return false;
        }
        bytes++;
        i += 2;
        if (i < len) {
            if (s[i] != ' ') {
                return false;
            }
            i++;
        }
    }
    return bytes > 0;
}

/* Выученная команда — набор hex-пейлоадов ("00 F4 E1 15|02 00"): при
 * сопоставлении каждый элемент сравнивается с hex каждого принятого
 * уведомления. */
static bool is_hex_payload(const char *s)
{
    if (!s || !s[0]) {
        return false;
    }
    size_t groups = 0;
    const char *p = s;
    while (p && *p) {
        const char *bar = strchr(p, '|');
        const size_t len = bar ? (size_t)(bar - p) : strlen(p);
        if (!hex_group_ok(p, len)) {
            return false;
        }
        groups++;
        p = bar ? bar + 1 : NULL;
    }
    return groups > 0;
}

/* Первые два байта пейлоада — стабильная часть внутри серии нажатий. */
static void payload_prefix(const char *s, char *out, size_t out_size)
{
    size_t n = 0;
    while (s && s[n] && n < 5 && n < out_size - 1) {
        out[n] = (char)((s[n] >= 'a' && s[n] <= 'f') ? s[n] - 32 : s[n]);
        n++;
    }
    out[n] = '\0';
}

/* Истина, когда какой-то элемент набора A совпадает по двухбайтовому префиксу
 * с элементом набора B: тогда плата не может различить две команды. */
static bool sets_share_prefix(const char *a, const char *b)
{
    char ta[64], tb[64];
    for (const char *pa = a; pa && *pa;) {
        const char *bar = strchr(pa, '|');
        size_t n = bar ? (size_t)(bar - pa) : strlen(pa);
        if (n >= sizeof(ta)) {
            n = sizeof(ta) - 1;
        }
        memcpy(ta, pa, n);
        ta[n] = '\0';
        char preA[8];
        payload_prefix(ta, preA, sizeof(preA));
        for (const char *pb = b; pb && *pb;) {
            const char *bar2 = strchr(pb, '|');
            size_t m = bar2 ? (size_t)(bar2 - pb) : strlen(pb);
            if (m >= sizeof(tb)) {
                m = sizeof(tb) - 1;
            }
            memcpy(tb, pb, m);
            tb[m] = '\0';
            char preB[8];
            payload_prefix(tb, preB, sizeof(preB));
            if (preA[0] && strcasecmp(preA, preB) == 0) {
                return true;
            }
            pb = bar2 ? bar2 + 1 : NULL;
        }
        pa = bar ? bar + 1 : NULL;
    }
    return false;
}
/* /api/bt/save — параметры приходят в query-строке или, поскольку три записанных
 * набора кодов не влезают в URL (414 URI Too Long), в form-encoded теле POST. */
static esp_err_t bt_save_post(httpd_req_t *req)
{
    EXT_RAM_BSS_ATTR static char params[4096];
    copy_query(req, params, sizeof(params));

    char addr[18] = {0};
    if (!query_param(params, "addr", addr, sizeof(addr)) || !addr[0]) {
        char *body = malloc(sizeof(params));
        if (!body) {
            send_json_error(req, "500 Internal Server Error", "out of memory");
            return ESP_OK;
        }
        const int n = read_body(req, body, sizeof(params));
        if (n < 0) {
            free(body);
            send_json_error(req, "413 Payload Too Large", "body too large");
            return ESP_OK;
        }
        memcpy(params, body, (size_t)n + 1);
        free(body);
        if (!query_param(params, "addr", addr, sizeof(addr)) || !addr[0]) {
            send_json_error(req, "400 Bad Request", "addr is required");
            return ESP_OK;
        }
    }

    /* Пир, меняющий MAC (мышь Logitech), сохраняется под своим bonded identity
     * адресом, чтобы строка переживала перезагрузки и повторное спаривание. */
    char stable[18];
    bt_preferred_addr(addr, stable, sizeof(stable));
    if (strcasecmp(stable, addr) != 0) {
        ESP_LOGI("web", "saving %s under identity address %s", addr, stable);
        snprintf(addr, sizeof(addr), "%s", stable);
    }

    sysdash_device_t dev;
    memset(&dev, 0, sizeof(dev));
    if (settings_find_device(addr, &dev) < 0) {
        memset(&dev, 0, sizeof(dev));
        snprintf(dev.addr, sizeof(dev.addr), "%s", addr);
        dev.transport_ble = true;   /* Только BLE: у S3 нет Classic */
    }
    EXT_RAM_BSS_ATTR static char v[320];
    if (query_param(params, "name", v, sizeof(v))) {
        copy_str(dev.name, sizeof(dev.name), v);
    }
    if (query_param(params, "adv", v, sizeof(v))) {
        copy_str(dev.adv_name, sizeof(dev.adv_name), v);
    }
    if (query_param(params, "open", v, sizeof(v))) {
        bt_cmd_parse(v, &dev.cmd[ACT_OPEN]);
    }
    if (query_param(params, "close", v, sizeof(v))) {
        bt_cmd_parse(v, &dev.cmd[ACT_CLOSE]);
    }
    if (query_param(params, "stop", v, sizeof(v))) {
        bt_cmd_parse(v, &dev.cmd[ACT_STOP]);
    }
    char new_names[BT_CMD_CUSTOM_COUNT][BT_CMD_NAME_LEN];
    settings_bt_names_get(new_names);
    bool names_changed = false;
    for (int ci = 0; ci < BT_CMD_CUSTOM_COUNT; ci++) {
        char code_key[4], name_key[4];
        snprintf(code_key, sizeof(code_key), "c%d", ci + 1);
        snprintf(name_key, sizeof(name_key), "n%d", ci + 1);
        if (query_param(params, code_key, v, sizeof(v))) {
            bt_cmd_parse(v, &dev.cmd[ACT_CUSTOM1 + ci]);
        }
        if (query_param(params, name_key, v, sizeof(v))) {
            copy_str(new_names[ci], sizeof(new_names[ci]), v);
            names_changed = true;
        }
    }

    /* Строка существует только после того, как радио реально спарилось и все
     * три команды были выучены с самого устройства. */
    if (dev.name[0] == 0 || strcasecmp(dev.name, dev.addr) == 0) {
        char label[40];
        bt_label_for(dev.addr, label, sizeof(label));
        if (label[0] && strcasecmp(label, dev.addr) != 0) {
            copy_str(dev.name, sizeof(dev.name), label);
        }
    }
    dev.addr_type = bt_addr_type(dev.addr);

    if (!bt_is_bonded(dev.addr)) {
        send_json_error(req, "409 Conflict", "устройство не сопряжено");
        return ESP_OK;
    }
    if (!bt_cmd_exists(&dev.cmd[ACT_OPEN]) || !bt_cmd_exists(&dev.cmd[ACT_CLOSE]) ||
        !bt_cmd_exists(&dev.cmd[ACT_STOP])) {
        send_json_error(req, "409 Conflict", "запишите все три команды");
        return ESP_OK;
    }

    const esp_err_t err = settings_save_device(&dev);
    if (err != ESP_OK) {
        send_json_error(req, err == ESP_ERR_NO_MEM ? "409 Conflict" : "500 Internal Server Error",
                        err == ESP_ERR_NO_MEM ? "device table is full" : esp_err_to_name(err));
        return ESP_OK;
    }
    if (names_changed) {
        settings_bt_names_set(new_names);
    }
    send_ok(req);
    return ESP_OK;
}

static bool require_addr(httpd_req_t *req, char *addr, size_t addr_size)
{
    char query[256];
    copy_query(req, query, sizeof(query));
    if (!query_param(query, "addr", addr, addr_size) || !addr[0]) {
        send_json_error(req, "400 Bad Request", "addr is required");
        return false;
    }
    return true;
}

/* Удаляет строку И bond: устройство забыто с обеих сторон. */
static esp_err_t bt_delete_post(httpd_req_t *req)
{
    char addr[18] = {0};
    if (!require_addr(req, addr, sizeof(addr))) {
        return ESP_OK;
    }
    bt_capture_cancel(addr);
    bt_unpair(addr);
    const esp_err_t err = settings_delete_device(addr);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        send_json_error(req, "500 Internal Server Error", esp_err_to_name(err));
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

/* /api/bt/forget?addr=.. — удалить строку таблицы, но сохранить bond, чтобы
 * коды можно было записать заново без нового спаривания. */
static esp_err_t bt_forget_post(httpd_req_t *req)
{
    char addr[18] = {0};
    if (!require_addr(req, addr, sizeof(addr))) {
        return ESP_OK;
    }
    const esp_err_t err = settings_delete_device(addr);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        send_json_error(req, "500 Internal Server Error", esp_err_to_name(err));
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}
/* /api/bt/candidates — устройства, которые можно спарить прямо сейчас. */
static esp_err_t bt_candidates_get(httpd_req_t *req)
{
    /* ~16 КиБ bt_device_info_t: держим в PSRAM, а не в тесной DRAM. */
    EXT_RAM_BSS_ATTR static bt_device_info_t list[BT_MAX_ROWS];
    const size_t n = bt_list_candidates(list, BT_MAX_ROWS);
    bt_status_t st;
    bt_get_status(&st);

    char *body = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    if (!body) {
        body = malloc(8192);
    }
    if (!body) {
        send_json_error(req, "500 Internal Server Error", "out of memory");
        return ESP_OK;
    }
    size_t used = (size_t)snprintf(body, 8192,
                                   "{\"scanning\":%d,\"bonded\":%u,\"heard\":%u,\"scanAge\":%u,"
                                   "\"devices\":[",
                                   st.scanning ? 1 : 0, (unsigned)st.bonded,
                                   /* "heard" должен быть живым счётчиком, а не
                                    * размером таблицы: страница показывала
                                    * "32 устройства за 5 с", когда список
                                    * эфира был пуст. */
                                   (unsigned)st.seen, (unsigned)st.scan_age_s);
    for (size_t i = 0; i < n; i++) {
        const bt_device_info_t *d = &list[i];
        char name[96], perr[96];
        json_escape_into(name, sizeof(name), d->name);
        json_escape_into(perr, sizeof(perr), d->pair_error);
        if (used + 400 >= 8192) {
            break;
        }
        used = json_append(used, snprintf(body + used, 8192 - used,
                                 "%s{\"addr\":\"%s\",\"name\":\"%s\",\"rssi\":%d,\"bonded\":%d,"
                                 "\"confirmed\":%d,\"encrypted\":%d,\"legacyOnly\":%d,"
                                 "\"pairState\":%u,\"pairError\":\"%s\"}",
                                 i ? "," : "", d->addr, name, (int)d->rssi,
                                 d->bonded ? 1 : 0, d->confirmed ? 1 : 0, d->encrypted ? 1 : 0,
                                 bt_is_legacy_only(d->addr) ? 1 : 0,
                                 (unsigned)d->pair_state, perr), 8192);
    }
    used = json_append(used, snprintf(body + used, 8192 - used, "]}"), 8192);
    send_json(req, body, used);
    free(body);
    return ESP_OK;
}

/* /api/bt/pair?addr=.. — подключение + SMP-спаривание (bond). */
static esp_err_t bt_pair_post(httpd_req_t *req)
{
    char addr[18] = {0};
    if (!require_addr(req, addr, sizeof(addr))) {
        return ESP_OK;
    }
    const esp_err_t err = bt_pair_start(addr);
    if (err != ESP_OK) {
        /* Страница показывает этот текст в диалоге спаривания: "SC-only"
         * должен читаться как объяснение, а не как ESP_ERR_NOT_SUPPORTED. */
        const char *msg = err == ESP_ERR_NOT_SUPPORTED
                              ? "пульт не поддерживает защищённое соединение (SC)"
                              : esp_err_to_name(err);
        send_json_error(req, err == ESP_ERR_INVALID_STATE ? "409 Conflict" : "500 Internal Server Error",
                        msg);
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

static esp_err_t bt_pair_status_get(httpd_req_t *req)
{
    char addr[18] = {0};
    if (!require_addr(req, addr, sizeof(addr))) {
        return ESP_OK;
    }
    char err[96] = {0};
    const bt_pair_state_t st = bt_pair_state(addr, err, sizeof(err));
    char esc[96];
    json_escape_into(esc, sizeof(esc), err);
    char body[192];
    const int n = snprintf(body, sizeof(body), "{\"state\":%u,\"error\":\"%s\",\"bonded\":%d}",
                           (unsigned)st, esc, bt_is_bonded(addr) ? 1 : 0);
    send_json(req, body, (size_t)n);
    return ESP_OK;
}

static esp_err_t bt_pair_cancel_post(httpd_req_t *req)
{
    char addr[18] = {0};
    if (!require_addr(req, addr, sizeof(addr))) {
        return ESP_OK;
    }
    bt_pair_cancel(addr);
    send_ok(req);
    return ESP_OK;
}

static esp_err_t bt_unpair_post(httpd_req_t *req)
{
    char addr[18] = {0};
    if (!require_addr(req, addr, sizeof(addr))) {
        return ESP_OK;
    }
    bt_unpair(addr);
    send_ok(req);
    return ESP_OK;
}

/* /api/bt/capture/arm?addr=.. — ждать следующее уведомление. */
static esp_err_t bt_capture_arm_post(httpd_req_t *req)
{
    char addr[18] = {0};
    if (!require_addr(req, addr, sizeof(addr))) {
        return ESP_OK;
    }
    const esp_err_t err = bt_capture_arm(addr);
    if (err != ESP_OK) {
        send_json_error(req, "409 Conflict", esp_err_to_name(err));
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

/* /api/bt/capture?addr=.. — state: 1 — взведён, 2 — готов, 3 — таймаут. */
static esp_err_t bt_capture_state_get(httpd_req_t *req)
{
    char addr[18] = {0};
    if (!require_addr(req, addr, sizeof(addr))) {
        return ESP_OK;
    }
    bt_capture_t cap;
    bt_capture_get(addr, &cap);
    char val[160], hex[260];
    json_escape_into(val, sizeof(val), cap.value);
    json_escape_into(hex, sizeof(hex), cap.hex);
    char body[512];
    const int n = snprintf(body, sizeof(body), "{\"state\":%u,\"value\":\"%s\",\"hex\":\"%s\"}",
                           (unsigned)cap.state, val, hex);
    send_json(req, body, (size_t)n);
    return ESP_OK;
}

/* Начало записи кнопки: этот пульт временно игнорируется как источник команд,
 * но его отчёты по-прежнему пишутся в /api/bt/last. Возвращаем seq, с которого
 * UI начинает чтение — так первые нажатия не теряются, пока идёт первый опрос. */
static esp_err_t bt_learn_start_post(httpd_req_t *req)
{
    char addr[18] = {0};
    if (!require_addr(req, addr, sizeof(addr))) {
        return ESP_OK;
    }
    bt_learn_begin(addr);
    char body[80];
    const int n = snprintf(body, sizeof(body), "{\"ok\":true,\"after\":%u}",
                           (unsigned)bt_last_seq());
    send_json(req, body, (size_t)n);
    return ESP_OK;
}

static esp_err_t bt_learn_stop_post(httpd_req_t *req)
{
    (void)req;
    bt_learn_end();
    send_ok(req);
    return ESP_OK;
}

static esp_err_t bt_connect_post(httpd_req_t *req)
{
    char query[192];
    copy_query(req, query, sizeof(query));
    char addr[18] = {0};
    if (!query_param(query, "addr", addr, sizeof(addr)) || !addr[0]) {
        send_json_error(req, "400 Bad Request", "addr is required");
        return ESP_OK;
    }
    const esp_err_t err = bt_connect(addr);
    if (err != ESP_OK) {
        send_json_error(req, "409 Conflict", esp_err_to_name(err));
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

static esp_err_t bt_disconnect_post(httpd_req_t *req)
{
    char query[192];
    copy_query(req, query, sizeof(query));
    char addr[18] = {0};
    if (!query_param(query, "addr", addr, sizeof(addr)) || !addr[0]) {
        send_json_error(req, "400 Bad Request", "addr is required");
        return ESP_OK;
    }
    const esp_err_t err = bt_disconnect(addr);
    if (err != ESP_OK) {
        send_json_error(req, "409 Conflict", esp_err_to_name(err));
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

static esp_err_t bt_scan_post(httpd_req_t *req)
{
    char query[128];
    copy_query(req, query, sizeof(query));
    char hold[8] = {0};
    char stop[8] = {0};
    query_param(query, "hold", hold, sizeof(hold));
    query_param(query, "stop", stop, sizeof(stop));
    if (stop[0] == '1') {
  /* Диалог добавления закрыт: выключаем и hold, и связанный force_scan;
   * автоматического фонового сканирования нет. */
        bt_scan_hold(false);
        send_ok(req);
        return ESP_OK;
    }
    if (hold[0] == '1') {
        /* Диалог открыт и хочет живой список, даже когда все сохранённые
         * устройства подключены: сканируем, пока диалог не закроется. */
        bt_scan_hold(true);
        bt_scan_start(60000);
        send_ok(req);
        return ESP_OK;
    }
    char dur[12] = {0};
    query_param(query, "ms", dur, sizeof(dur));
    const uint32_t ms = dur[0] ? (uint32_t)strtoul(dur, NULL, 10) : 10000;
    const esp_err_t err = bt_scan_start(ms > 60000 ? 60000 : ms);
    if (err != ESP_OK) {
        send_json_error(req, "409 Conflict", esp_err_to_name(err));
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

/* /api/bt/seen — диагностика: что плата реально услышала, и какие есть пары. */
static esp_err_t bt_seen_get(httpd_req_t *req)
{
    web_request_begin();
    /* Только HTTP-обработчики => безопасно во внешней PSRAM. */
    EXT_RAM_BSS_ATTR static bt_seen_t seen[32];
    EXT_RAM_BSS_ATTR static bt_bond_t bonds[8];
    EXT_RAM_BSS_ATTR static char body[4096];
    const size_t n = bt_dump_seen(seen, 32);
    const size_t nb = bt_dump_bonds(bonds, 8);
    const size_t cap = sizeof(body);
    size_t used = (size_t)snprintf(body, cap, "{\"seen\":[");
    if (used >= cap) {
        used = 0;
    }
    for (size_t i = 0; i < n; i++) {
        char name[64];
        json_escape_into(name, sizeof(name), seen[i].name);
        if (used + 240 >= cap) {
            break;
        }
        used = json_append(used, snprintf(body + used, cap - used,
                                 "%s{\"addr\":\"%s\",\"name\":\"%s\",\"rssi\":%d,"
                                 "\"type\":%u,\"connectable\":%d,\"bonded\":%d,"
                                 "\"appearance\":%u,\"hid\":%d,\"age\":%u}",
                                 i ? "," : "", seen[i].addr, name, (int)seen[i].rssi,
                                 (unsigned)seen[i].addr_type, seen[i].connectable ? 1 : 0,
                                 seen[i].bonded ? 1 : 0, (unsigned)seen[i].appearance,
                                 seen[i].hid ? 1 : 0, (unsigned)seen[i].age_s), cap);
    }
    used = json_append(used, snprintf(body + used, 9216 - used, "],\"bonds\":["), 9216);
    for (size_t i = 0; i < nb; i++) {
        used = json_append(used, snprintf(body + used, cap - used, "%s\"%s\"", i ? "," : "",
                                          bonds[i].addr), cap);
    }
    used = json_append(used, snprintf(body + used, cap - used, "]}"), cap);
    send_json(req, body, used);
    return ESP_OK;
}
/* /api/bt/diag — состояние менеджера безопасности (security manager) и хранилища пар. */
static esp_err_t bt_diag_get(httpd_req_t *req)
{
    char text[256];
    bt_diag(text, sizeof(text));
    char *body = malloc(512);
    if (!body) {
        send_json_error(req, "500 Internal Server Error", "out of memory");
        return ESP_OK;
    }
    const int n = snprintf(body, 512, "{\"diag\":\"%s\"}", text);
    send_json(req, body, (size_t)n);
    free(body);
    return ESP_OK;
}
/* /api/bt/last — последние принятые уведомления (сырые коды кнопок).
 * Статическое хранилище намеренно: этот endpoint опрашивается несколько раз в
 * секунду во время записи кода, и перерасход кучи (heap churn) там истощал аллокатор внутренней
 * оперативной памяти. */
static esp_err_t bt_last_get(httpd_req_t *req)
{
    char query[64];
    copy_query(req, query, sizeof(query));
    char lim[16];
    size_t limit = 16;   /* прежний ответ для страницы пультов */
    if (query_param(query, "limit", lim, sizeof(lim))) {
        const long v = strtol(lim, NULL, 10);
        if (v > 0) {
            limit = (size_t)v;
        }
    }
    if (limit > BT_LAST_PAYLOADS) {
        limit = BT_LAST_PAYLOADS;
    }
    EXT_RAM_BSS_ATTR static last_payload_t items[BT_LAST_PAYLOADS];
    EXT_RAM_BSS_ATTR static char body[196608];
    const size_t cap = sizeof(body);
    const size_t n = bt_last_payloads(items, limit);
    size_t used = (size_t)snprintf(body, cap, "{\"items\":[");
    for (size_t i = 0; i < n; i++) {
        char hex[80];
        json_escape_into(hex, sizeof(hex), items[i].hex);
        if (used + 300 >= cap) {
            break;
        }
        used = json_append(used, snprintf(body + used, cap - used,
                                 "%s{\"addr\":\"%s\",\"hex\":\"%s\",\"ms\":%u,\"seq\":%u,"
                                 "\"lead\":%u,\"cool\":%u,\"mapped\":%d,\"fired\":%d,\"len\":%u}",
                                 i ? "," : "", items[i].addr, hex,
                                 (unsigned)items[i].uptime_ms, (unsigned)items[i].seq,
                                 (unsigned)items[i].leading, (unsigned)items[i].cooled,
                                 (int)items[i].mapped, (int)items[i].fired,
                                 (unsigned)items[i].len), cap);
    }
    used = json_append(used, snprintf(body + used, cap - used, "]}"), cap);
    send_json(req, body, used);
    return ESP_OK;
}
/* /api/events?limit=N — сохранённое кольцо событий как JSON, новые первыми.
 * Отдаётся чанками, потому что кольцо хранит до тысячи записей, и построение
 * его в одном буфере потребовало бы ~200 КБ. */
static esp_err_t events_get(httpd_req_t *req)
{
    char query[96];
    copy_query(req, query, sizeof(query));
    char lim[16];
    size_t limit = 200;
    if (query_param(query, "limit", lim, sizeof(lim))) {
        const long v = strtol(lim, NULL, 10);
        if (v > 0) {
            limit = (size_t)v;
        }
    }
    if (limit > CFG_BT_MAX_EVENTS) {
        limit = CFG_BT_MAX_EVENTS;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    EXT_RAM_BSS_ATTR static char buf[4096];
    int used = snprintf(buf, sizeof(buf), "{\"total\":%u,\"items\":[", (unsigned)eventlog_count());
    sysdash_event_t ev;
    char one[512];
    bool first = true;
    for (size_t i = 0; i < limit && eventlog_at(i, &ev); i++) {
        const int n = event_to_json(&ev, one, sizeof(one));
        if (n <= 0) {
            continue;
        }
        if (used + n + 4 >= (int)sizeof(buf)) {
            if (httpd_resp_send_chunk(req, buf, used) != ESP_OK) {
                return ESP_FAIL;
            }
            used = 0;
        }
        if (!first) {
            buf[used++] = ',';
        }
        memcpy(buf + used, one, (size_t)n);
        used += n;
        first = false;
    }
    used += snprintf(buf + used, sizeof(buf) - (size_t)used, "]}");
    httpd_resp_send_chunk(req, buf, used);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* /api/events/clear — удалить все сохранённые события. */
static esp_err_t events_clear_post(httpd_req_t *req)
{
    (void)req;
    eventlog_clear();
    send_ok(req);
    return ESP_OK;
}

/* Копирует строку не длиннее dst_size-1 байт, не разрезая UTF-8-символ:
 * иначе обрезанное русское слово сделало бы JSON журнала невалидным. */
static void utf8_copy_bounded(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0) {
        return;
    }
    size_t n = strlen(src ? src : "");
    if (n >= dst_size) {
        n = dst_size - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* /api/events/add — добавить в журнал событие, показанное пользователю как
 * всплывающее сообщение (toast) веб-интерфейса:
 *   пример JSON: {"kind":"ok|warn|bad","title":"...","message":"..."}.
 * Запись ложится в общее кольцо /api/events, поэтому её видят обе копии
 * журнала (страницы «Система» и «Пульты») и другие клиенты. */
static esp_err_t events_add_post(httpd_req_t *req)
{
    web_request_begin();
    EXT_RAM_BSS_ATTR static char body[2048];
    const int n = read_body(req, body, sizeof(body) - 1);
    if (n <= 0) {
        send_json_error(req, "400 Bad Request", "нет тела запроса");
        return ESP_OK;
    }
    body[n] = '\0';
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_json_error(req, "400 Bad Request", "некорректный JSON");
        return ESP_OK;
    }
    const char *ks = "", *title = "", *message = "";
    cJSON *jk = cJSON_GetObjectItem(root, "kind");
    if (cJSON_IsString(jk) && jk->valuestring) {
        ks = jk->valuestring;
    }
    cJSON *jt = cJSON_GetObjectItem(root, "title");
    if (cJSON_IsString(jt) && jt->valuestring) {
        title = jt->valuestring;
    }
    cJSON *jm = cJSON_GetObjectItem(root, "message");
    if (cJSON_IsString(jm) && jm->valuestring) {
        message = jm->valuestring;
    }
    event_kind_t kind = EVT_INFO;
    if (strcmp(ks, "bad") == 0 || strcmp(ks, "error") == 0) {
        kind = EVT_ERROR;
    } else if (strcmp(ks, "warn") == 0) {
        kind = EVT_WARN;
    }
    char dev[32];
    char msg[96];
    utf8_copy_bounded(dev, sizeof(dev), title);
    utf8_copy_bounded(msg, sizeof(msg), message);
    if (dev[0] || msg[0]) {
        eventlog_add(kind, dev, "web", msg, 0);
    }
    cJSON_Delete(root);
    send_ok(req);
    return ESP_OK;
}
/* /api/logs — последние строки журнала платы (для диагностики BLE). */
static esp_err_t logs_get(httpd_req_t *req)
{
    web_request_begin();
    size_t len = 0;
    const char *data = logbuf_data(&len);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, data, (ssize_t)len);
}
/* ---- Обслуживание ------------------------------------------------------- */
static void reboot_task(void *arg)
{
    const bool keep_state = ((uintptr_t)arg) != 0;
    /* Выполняется после отправки HTTP-ответа: парковка логики может ждать
     * завершения текущей операции/NVS, поэтому не блокируем браузер. */
    logic_reboot_prepare(keep_state);
    vTaskDelay(pdMS_TO_TICKS(400));
    esp_restart();
}

static void power_off_task(void *arg)
{
    (void)arg;
    /* Даём HTTP-ответу первым покинуть сокет. */
    vTaskDelay(pdMS_TO_TICKS(700));
    modem_power_cut();      /* питание модема выключено: снижаем нагрузку */
    ip5306_power_off();     /* SYS_CTL0 0x35: boost keep-on выключен */
    bt_set_enabled(false);  /* выключаем BLE-радио */
    esp_wifi_stop();        /* выключаем Wi-Fi-радио */
    /* У IP5306 нет I2C-команды «выключить boost»: 0x35 снимает keep-on, и
     * boost гаснет сам, только когда нагрузка ниже порога (~45 мА) дольше
     * ~32 с. Поэтому ESP32 уходит в глубокий сон (единицы мкА) — иначе
     * контроллер продолжает работать, и детектор малой нагрузки не
     * срабатывает. Пробуждение — кнопка KEY/EN на плате (сбрасывает ESP32 и
     * поднимает boost); с USB плата остаётся запитана, но спит. */
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_deep_sleep_start();
}

/* POST /api/power/off — полностью выключить плату, отключив 5 В boost IP5306
 * (плата питается от этой рейки). Пробуждение: нажать кнопку на плате, точно
 * так же, как при включении устройства. */
static esp_err_t power_off_post(httpd_req_t *req)
{
    static const char body[] = "{\"ok\":1,\"poweroff\":1}";
    send_json(req, body, sizeof(body) - 1);
    xTaskCreate(power_off_task, "pwr_off", 3072, NULL, 5, NULL);
    return ESP_OK;
}

static esp_err_t reboot_post(httpd_req_t *req)
{
    char query[48];
    copy_query(req, query, sizeof(query));
    char keep[8] = {0};
    query_param(query, "keep", keep, sizeof(keep));
    const bool keep_state = keep[0] == '1';
    send_json(req, "{\"ok\":true,\"reboot\":true}", 26);
    eventlog_add(EVT_ACTION, "система", "web",
                 keep_state ? "команда перезагрузки (шаг сохранён)" :
                              "команда перезагрузки (выходы в GND)", 0);
    /* esp_restart() разматывает завершение подсистем — 2 КиБ давало
     * переполнение стека в задаче reboot (паника при перезагрузке). */
    /* Парковка логики/перевод выходов в GND и перезапуск — в задаче после
     * отправки ответа; keep_state=true сохранит шаг в RTC для продолжения. */
    xTaskCreate(reboot_task, "reboot", 4096, (void *)(uintptr_t)(keep_state ? 1 : 0), 5, NULL);
    return ESP_OK;
}

/* ---- модем SIM800L ------------------------------------------------------ */
/* /api/modem опрашивается раз в секунду: документ ~6 КиБ вместе со списком SMS
 * и хвостом AT, поэтому он рендерится в один статический буфер, а не выделяет
 * столько heap каждую секунду. Одна страница, один запрос за раз. */
static SemaphoreHandle_t s_modem_lock;

#define MODEM_JSON_SIZE 24576

/* snprintf с защитой: слишком длинное значение не должно выпускать `used` за
 * пределы буфера (тот же класс бага, что однажды повредил журнал событий). */
static size_t jf(char *dst, size_t cap, size_t used, const char *fmt, ...)
{
    if (!dst || used + 1 >= cap) {
        return cap ? cap - 1 : 0;
    }
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(dst + used, cap - used, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return used;
    }
    if ((size_t)n >= cap - used) {
        return cap - 1;
    }
    return used + (size_t)n;
}

static const char *ussd_state_text(uint8_t st)
{
    switch (st) {
    case 0: return "нет запроса";
    case 1: return "запрос отправлен";
    case 2: return "ответ получен";
    default: return "ошибка";
    }
}

static esp_err_t modem_status_get(httpd_req_t *req)
{
    web_request_begin();
    /* Оба помещаются в PSRAM: внутренняя DRAM ESP32 принадлежит радио. */
    EXT_RAM_BSS_ATTR static modem_info_t info;
    EXT_RAM_BSS_ATTR static char buf[MODEM_JSON_SIZE];
    if (!s_modem_lock) {
        send_json_error(req, "503 Service Unavailable", "модем не инициализирован");
        return ESP_OK;
    }
    xSemaphoreTake(s_modem_lock, portMAX_DELAY);
    modem_get_info(&info);

    /* Компактный ответ для чипа SIM в шапке. Полный /api/modem весит ~5.6 КБ
     * (лог AT, SMS, журнал звонков), а чипу нужны только состояние, SIM, сеть
     * и признак звонка. Это в ~20 раз меньше трафика при том же интервале. */
    if (strstr(req->uri, "brief=1")) {
        char st_text[128], sim_pin[48], op_name[96], call_num[48];
        json_escape_into(st_text, sizeof(st_text), info.state_text);
        json_escape_into(sim_pin, sizeof(sim_pin), info.sim_pin);
        json_escape_into(op_name, sizeof(op_name), info.operator_name);
        json_escape_into(call_num, sizeof(call_num), info.call_number);
        char small[640];
        const int n = snprintf(small, sizeof(small),
            "{\"state\":%u,\"stateText\":\"%s\",\"powered\":%d,"
            "\"pins\":{\"power\":%d,\"level\":{\"power\":%d}},"
            "\"sim\":{\"ready\":%d,\"pin\":\"%s\"},"
            "\"net\":{\"reg\":%d,\"csq\":%d,\"dbm\":%d,\"operator\":\"%s\"},"
            "\"call\":{\"state\":%u,\"number\":\"%s\"}}",
            (unsigned)info.state, st_text, info.powered ? 1 : 0,
            info.pin_rail, info.pin_rail,
            info.sim_ready ? 1 : 0, sim_pin,
            info.reg, info.csq, info.dbm, op_name,
            (unsigned)info.call_state, call_num);
        xSemaphoreGive(s_modem_lock);
        if (n > 0 && (size_t)n < sizeof(small)) {
            send_json(req, small, (size_t)n);
        } else {
            send_json_error(req, "500 Internal Server Error", "compact modem json overflow");
        }
        return ESP_OK;
    }

    char model[64], fw[96], imei[32], pin[32], iccid[48], imsi[32];
    char op[64], regtxt[64], lac[24], cid[24];
    char apn[96], apn_user[48], gprs_ip[32], gprs_text[96];
    char state_text[96], sms_text[128], call_text[64], call_num[32];
    char ussd_text[256];
    char at_cmd[96], at_resp[200];
    json_escape_into(state_text, sizeof(state_text), info.state_text);
    json_escape_into(model, sizeof(model), info.model);
    json_escape_into(fw, sizeof(fw), info.fw);
    json_escape_into(imei, sizeof(imei), info.imei);
    json_escape_into(pin, sizeof(pin), info.sim_pin);
    json_escape_into(iccid, sizeof(iccid), info.iccid);
    json_escape_into(imsi, sizeof(imsi), info.imsi);
    json_escape_into(op, sizeof(op), info.operator_name);
    json_escape_into(regtxt, sizeof(regtxt), info.reg_text);
    json_escape_into(lac, sizeof(lac), info.lac);
    json_escape_into(cid, sizeof(cid), info.cid);
    json_escape_into(apn, sizeof(apn), info.apn);
    json_escape_into(apn_user, sizeof(apn_user), info.apn_user);
    json_escape_into(gprs_ip, sizeof(gprs_ip), info.gprs_ip);
    json_escape_into(gprs_text, sizeof(gprs_text), info.gprs_state_text);
    json_escape_into(sms_text, sizeof(sms_text), info.sms_state_text);
    json_escape_into(call_text, sizeof(call_text), info.call_state_text);
    json_escape_into(call_num, sizeof(call_num), info.call_number);
    json_escape_into(ussd_text, sizeof(ussd_text), info.ussd_text);

    /* Последний обмен — для строки "last AT" карточки диагностики. */
    at_cmd[0] = at_resp[0] = '\0';
    /* Поля AT заполняются драйвером для каждой команды (at_cmd()), так что
     * консоль показывает реальный ответ, включая пустой при таймауте. */
    json_escape_into(at_cmd, sizeof(at_cmd), info.at_cmd);
    json_escape_into(at_resp, sizeof(at_resp), info.at_resp);

    uint16_t bat_mv = 0;
    uint8_t bat_pct = 0;
    bool bat_valid = false;
    telemetry_battery(&bat_mv, &bat_pct, &bat_valid);

    size_t used = 0;
    used = jf(buf, sizeof(buf), used,
              "{\"ts\":%u,\"state\":%u,\"stateText\":\"%s\",\"busy\":%d,\"powered\":%d,"
              "\"poweredAt\":%u,"
              "\"bat\":{\"mv\":%u,\"pct\":%u,\"valid\":%d},"
              "\"uart\":{\"baud\":%u,\"rxIdle\":%d},"
              "\"ip5306\":{\"present\":%d,\"level\":%d},"
              "\"pins\":{\"power\":%d,\"pwrkey\":%d,\"rst\":%d,\"tx\":%d,\"rx\":%d,\"bat\":%d,"
              "\"level\":{\"power\":%d,\"pwrkey\":%d,\"rst\":%d,\"dtr\":%d}},",
              (unsigned)(esp_timer_get_time() / 1000000LL), (unsigned)info.state, state_text,
              info.busy ? 1 : 0, info.powered ? 1 : 0, (unsigned)info.powered_at_s,
              (unsigned)bat_mv, (unsigned)bat_pct, bat_valid ? 1 : 0,
              (unsigned)info.uart_baud, info.uart_rx_idle,
              ip5306_present() ? 1 : 0, ip5306_battery_level(),
              CFG_MODEM_POWER_GPIO, CFG_MODEM_PWRKEY_GPIO, CFG_MODEM_RST_GPIO,
              info.uart_tx, info.uart_rx, CFG_ADC_BAT_GPIO,
              info.pin_rail, info.pin_pwrkey, info.pin_rst, info.pin_dtr);
    used = jf(buf, sizeof(buf), used,
              "\"hw\":{\"model\":\"%s\",\"fw\":\"%s\",\"imei\":\"%s\"},"
              "\"sim\":{\"ready\":%d,\"pin\":\"%s\",\"iccid\":\"%s\",\"imsi\":\"%s\"},",
              model, fw, imei, info.sim_ready ? 1 : 0, pin, iccid, imsi);
    used = jf(buf, sizeof(buf), used,
              "\"net\":{\"csq\":%d,\"ber\":%d,\"dbm\":%d,\"bars\":%d,\"reg\":%d,"
              "\"regText\":\"%s\",\"lac\":\"%s\",\"cid\":\"%s\",\"gprs\":%d,"
              "\"operator\":\"%s\",\"roaming\":%d,\"tech\":\"2G\"},",
              info.csq, info.ber, info.dbm, info.bars, info.reg, regtxt, lac, cid,
              info.gprs_reg, op, info.roaming ? 1 : 0);
    used = jf(buf, sizeof(buf), used,
              "\"gprs\":{\"apn\":\"%s\",\"user\":\"%s\",\"attached\":%d,\"ip\":\"%s\","
              "\"connected\":%d,\"state\":%u,\"stateText\":\"%s\"},",
              apn, apn_user, info.gprs_attached ? 1 : 0, gprs_ip,
              info.gprs_attached ? 1 : 0, (unsigned)info.gprs_state, gprs_text);

    used = jf(buf, sizeof(buf), used,
              "\"sms\":{\"used\":%d,\"total\":%d,\"keep\":%u,\"unread\":%d,\"state\":%u,"
              "\"stateText\":\"%s\",\"items\":[",
              info.sms_used, info.sms_total, (unsigned)CFG_SMS_KEEP, info.sms_unread,
              (unsigned)info.sms_state, sms_text);
    for (int i = 0; i < info.sms_count && used + 700 < sizeof(buf); i++) {
        char st[40], from[48], ts[40], txt[700];
        json_escape_into(st, sizeof(st), info.sms[i].status);
        json_escape_into(from, sizeof(from), info.sms[i].from);
        json_escape_into(ts, sizeof(ts), info.sms[i].ts);
        json_escape_into(txt, sizeof(txt), info.sms[i].text);
        used = jf(buf, sizeof(buf), used,
                  "%s{\"index\":%d,\"status\":\"%s\",\"from\":\"%s\",\"ts\":\"%s\",\"text\":\"%s\"}",
                  i ? "," : "", info.sms[i].index, st, from, ts, txt);
    }
    used = jf(buf, sizeof(buf), used, "]},");

    used = jf(buf, sizeof(buf), used,
              "\"call\":{\"state\":%u,\"stateText\":\"%s\",\"number\":\"%s\","
              "\"since\":%u,\"sec\":%u},",
              (unsigned)info.call_state, call_text, call_num,
              (unsigned)info.call_since_s, (unsigned)info.call_sec);

    used = jf(buf, sizeof(buf), used, "\"calls\":[");
    EXT_RAM_BSS_ATTR static sysdash_call_t calls[SYS_MAX_CALLS];
    int call_count = 0;
    settings_calls(calls, &call_count);
    for (int i = 0; i < call_count && used + 130 < sizeof(buf); i++) {
        char cnum[48], cts[40];
        json_escape_into(cnum, sizeof(cnum), calls[i].number);
        json_escape_into(cts, sizeof(cts), calls[i].ts);
        used = jf(buf, sizeof(buf), used,
                  "%s{\"dir\":%u,\"number\":\"%s\",\"ts\":\"%s\",\"dur\":%u}",
                  i ? "," : "", (unsigned)calls[i].dir, cnum, cts,
                  (unsigned)calls[i].dur_s);
    }
    used = jf(buf, sizeof(buf), used, "],");

    used = jf(buf, sizeof(buf), used,
              "\"ussd\":{\"state\":%u,\"stateText\":\"%s\",\"text\":\"%s\",\"ts\":%u},",
              (unsigned)info.ussd_state, ussd_state_text((uint8_t)info.ussd_state),
              ussd_text, (unsigned)info.ussd_ts);
    used = jf(buf, sizeof(buf), used,
              "\"at\":{\"cmd\":\"%s\",\"resp\":\"%s\",\"ok\":%d,\"ms\":%u},"
              "\"counters\":{\"cmds\":%u,\"errors\":%u,\"timeouts\":%u,\"restarts\":%u},",
              at_cmd, at_resp, info.at_ok ? 1 : 0, (unsigned)info.at_ms,
              (unsigned)info.cmds, (unsigned)info.errors,
              (unsigned)info.timeouts, (unsigned)info.restarts);

    used = jf(buf, sizeof(buf), used, "\"logSeq\":%u,\"log\":[", (unsigned)info.log_seq);
    for (uint16_t i = 0; i < info.log_count && used + 260 < sizeof(buf); i++) {
        char line[240];
        json_escape_into(line, sizeof(line), info.log[i].line);
        used = jf(buf, sizeof(buf), used, "%s{\"ts\":\"%s\",\"d\":\"%s\",\"s\":\"%s\"}",
                  i ? "," : "", info.log[i].ts, info.log[i].dir ? "rx" : "tx", line);
    }
    used = jf(buf, sizeof(buf), used, "]}");
    xSemaphoreGive(s_modem_lock);

    if (used >= sizeof(buf) - 1) {
        send_json_error(req, "500 Internal Server Error", "документ модема не поместился");
        return ESP_OK;
    }
    send_json(req, buf, used);
    return ESP_OK;
}

static void send_queued(httpd_req_t *req)
{
    static const char body[] = "{\"ok\":1,\"queued\":1}";
    send_json(req, body, sizeof(body) - 1);
}

static void send_queue_error(httpd_req_t *req, esp_err_t err)
{
    if (err == ESP_ERR_INVALID_ARG) {
        send_json_error(req, "400 Bad Request", "не хватает параметров");
    } else if (err == ESP_ERR_TIMEOUT) {
        send_json_error(req, "503 Service Unavailable", "модем занят, повторите через секунду");
    } else {
        send_json_error(req, "500 Internal Server Error", "модем не инициализирован");
    }
}

/* Минимальный читатель строковых полей JSON: страница шлёт {"to":"…","text":"…"}.
 * Полный парсинг JSON не стоит кода: два плоских строковых поля с экранированием
 * \" и \n — весь контракт. */
static bool json_field(const char *json, const char *key, char *out, size_t cap)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p || cap == 0) {
        return false;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':') {
        p++;
    }
    if (*p != '"') {
        return false;
    }
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': out[o++] = '\n'; break;
            case 'r': out[o++] = '\r'; break;
            case 't': out[o++] = '\t'; break;
            default: out[o++] = *p; break;
            }
            p++;
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = '\0';
    return true;
}

static esp_err_t modem_action_post(httpd_req_t *req)
{
    char query[128];
    copy_query(req, query, sizeof(query));
    char action[32] = {0};
    query_param(query, "action", action, sizeof(action));
    esp_err_t err;
    if (strcmp(action, "up") == 0) {
        char apn[64] = {0}, user[32] = {0}, pass[32] = {0};
        const bool has_apn = query_param(query, "apn", apn, sizeof(apn));
        const bool has_user = query_param(query, "user", user, sizeof(user));
        const bool has_pass = query_param(query, "pass", pass, sizeof(pass));
        sysdash_apn_cfg_t saved;
        settings_apn(&saved);
        if (has_apn || has_user || has_pass) {
            /* Кнопка «Подключить GPRS» запоминает APN/логин/пароль в NVS (как и
             * «Сохранить APN»): после перезагрузки автоподключение пойдёт с ними. */
            sysdash_apn_cfg_t cfg = saved;
            if (has_apn && apn[0]) {
                copy_str(cfg.apn, sizeof(cfg.apn), apn);
            }
            if (has_user) {
                copy_str(cfg.user, sizeof(cfg.user), user);
            }
            if (has_pass) {
                copy_str(cfg.pass, sizeof(cfg.pass), pass);
            }
            if (strcmp(cfg.apn, saved.apn) != 0 ||
                strcmp(cfg.user, saved.user) != 0 ||
                strcmp(cfg.pass, saved.pass) != 0) {
                settings_set_apn(&cfg);
            }
            snprintf(apn, sizeof(apn), "%s", cfg.apn);
            snprintf(user, sizeof(user), "%s", cfg.user);
            snprintf(pass, sizeof(pass), "%s", cfg.pass);
        } else {
            snprintf(apn, sizeof(apn), "%s", saved.apn);
            snprintf(user, sizeof(user), "%s", saved.user);
            snprintf(pass, sizeof(pass), "%s", saved.pass);
        }
        err = modem_gprs_up(apn, user, pass);
    } else if (strcmp(action, "down") == 0) {
        err = modem_gprs_down();
    } else {
        send_json_error(req, "400 Bad Request", "action=up|down");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t modem_power_post(httpd_req_t *req)
{
    char query[64];
    copy_query(req, query, sizeof(query));
    char on[16] = {0};
    query_param(query, "on", on, sizeof(on));
    esp_err_t err;
    if (strcmp(on, "2") == 0 || strcmp(on, "cycle") == 0) {
        err = modem_power_cycle();
    } else {
        err = modem_power(strcmp(on, "0") != 0);
    }
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t modem_simple_post(httpd_req_t *req)
{
    (void)req;
    const esp_err_t err = modem_refresh();
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t modem_setpin_post(httpd_req_t *req)
{
    char query[64];
    copy_query(req, query, sizeof(query));
    char pin_s[8] = {0}, lvl_s[8] = {0};
    query_param(query, "pin", pin_s, sizeof(pin_s));
    query_param(query, "level", lvl_s, sizeof(lvl_s));
    const esp_err_t err = modem_set_pin(atoi(pin_s), atoi(lvl_s));
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t modem_probe_post(httpd_req_t *req)
{
    (void)req;
    const esp_err_t err = modem_probe_now();
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}
static esp_err_t modem_pulse_post(httpd_req_t *req)
{
    char query[64];
    copy_query(req, query, sizeof(query));
    char v[8] = {0};
    char ms_s[8] = {0};
    query_param(query, "pin", v, sizeof(v));
    query_param(query, "ms", ms_s, sizeof(ms_s));
    const int pin = atoi(v);
    const int ms = ms_s[0] ? atoi(ms_s) : 1500;
    const esp_err_t err = modem_pulse_pin_ms(pin, ms);
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}
static esp_err_t modem_at_post(httpd_req_t *req)
{
    char query[256];
    copy_query(req, query, sizeof(query));
    char cmd[160] = {0};
    query_param(query, "cmd", cmd, sizeof(cmd));
    const esp_err_t err = modem_at(cmd);
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t modem_raw_post(httpd_req_t *req)
{
    char query[192];
    copy_query(req, query, sizeof(query));
    char cmd[96] = {0}, ms_s[12] = {0}, baud_s[12] = {0};
    query_param(query, "cmd", cmd, sizeof(cmd));
    query_param(query, "ms", ms_s, sizeof(ms_s));
    query_param(query, "baud", baud_s, sizeof(baud_s));
    const int ms = ms_s[0] ? atoi(ms_s) : 1500;
    const int baud = baud_s[0] ? atoi(baud_s) : 0;
    const esp_err_t err = modem_raw(ms, cmd, baud);
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t modem_vendorboot_post(httpd_req_t *req)
{
    (void)req;
    const esp_err_t err = modem_vendor_boot();
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t modem_passthrough_post(httpd_req_t *req)
{
    (void)req;
    const esp_err_t err = modem_passthrough_start(115200);
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_ok(req);
    }
    return ESP_OK;
}

static esp_err_t modem_sniff_post(httpd_req_t *req)
{
    char query[96];
    copy_query(req, query, sizeof(query));
    char baud_s[12] = {0};
    query_param(query, "baud", baud_s, sizeof(baud_s));
    const esp_err_t err = modem_sniff_now(baud_s[0] ? atoi(baud_s) : 115200);
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t modem_reset_post(httpd_req_t *req)
{
    (void)req;
    const esp_err_t err = modem_reset();
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t modem_sms_refresh_post(httpd_req_t *req)
{
    (void)req;
    const esp_err_t err = modem_sms_refresh();
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

/* Тело — JSON; query-параметры принимаются для тестирования через curl. */
static esp_err_t modem_sms_send_post(httpd_req_t *req)
{
    char body[768];
    const int n = read_body(req, body, sizeof(body));
    char to[24] = {0}, text[192] = {0};
    if (n > 0 && body[0] == '{') {
        json_field(body, "to", to, sizeof(to));
        json_field(body, "text", text, sizeof(text));
    } else {
        char query[768];
        copy_query(req, query, sizeof(query));
        query_param(query, "to", to, sizeof(to));
        query_param(query, "text", text, sizeof(text));
    }
    if (!to[0]) {
        send_json_error(req, "400 Bad Request", "не задан номер получателя");
        return ESP_OK;
    }
    if (!text[0]) {
        send_json_error(req, "400 Bad Request", "пустой текст SMS");
        return ESP_OK;
    }
    const esp_err_t err = modem_sms_send(to, text);
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t modem_sms_read_post(httpd_req_t *req)
{
    char query[64];
    copy_query(req, query, sizeof(query));
    char v[16] = {0};
    query_param(query, "index", v, sizeof(v));
    const esp_err_t err = modem_sms_read(atoi(v));
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t modem_sms_delete_post(httpd_req_t *req)
{
    char query[64];
    copy_query(req, query, sizeof(query));
    char v[16] = {0};
    query_param(query, "index", v, sizeof(v));
    const esp_err_t err = modem_sms_delete(atoi(v));
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t modem_call_post(httpd_req_t *req)
{
    char query[128];
    copy_query(req, query, sizeof(query));
    char action[16] = {0};
    query_param(query, "action", action, sizeof(action));
    esp_err_t err;
    if (strcmp(action, "dial") == 0) {
        char number[24] = {0};
        query_param(query, "number", number, sizeof(number));
        err = modem_call_dial(number);
    } else if (strcmp(action, "answer") == 0) {
        err = modem_call_answer();
    } else if (strcmp(action, "hangup") == 0) {
        err = modem_call_hangup();
    } else {
        send_json_error(req, "400 Bad Request", "action=dial|answer|hangup");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

static esp_err_t modem_ussd_post(httpd_req_t *req)
{
    char query[128];
    copy_query(req, query, sizeof(query));
    char code[32] = {0};
    query_param(query, "code", code, sizeof(code));
    if (!code[0]) {
        send_json_error(req, "400 Bad Request", "не задан USSD-код");
        return ESP_OK;
    }
    const esp_err_t err = modem_ussd(code);
    if (err != ESP_OK) {
        send_queue_error(req, err);
    } else {
        send_queued(req);
    }
    return ESP_OK;
}

/* ---- /api/settings/apn: параметры APN ---------------------------------- */
static esp_err_t settings_apn_get(httpd_req_t *req)
{
    sysdash_apn_cfg_t apn, def;
    settings_apn(&apn);
    settings_factory_apn(&def);
    char a[96], u[48], pw[48], fa[96], fu[48], fp[48];
    json_escape_into(a, sizeof(a), apn.apn);
    json_escape_into(u, sizeof(u), apn.user);
    json_escape_into(pw, sizeof(pw), apn.pass);
    json_escape_into(fa, sizeof(fa), def.apn);
    json_escape_into(fu, sizeof(fu), def.user);
    json_escape_into(fp, sizeof(fp), def.pass);
    /* Плоские поля, как ожидает страница: {"apn":"…","user":"…","pass":"…"} */
    char buf[640];
    const int n = snprintf(buf, sizeof(buf),
                           "{\"apn\":\"%s\",\"user\":\"%s\",\"pass\":\"%s\","
                           "\"factory\":{\"apn\":\"%s\",\"user\":\"%s\",\"pass\":\"%s\"}}",
                           a, u, pw, fa, fu, fp);
    send_json(req, buf, (size_t)n);
    return ESP_OK;
}

static esp_err_t settings_apn_post(httpd_req_t *req)
{
    EXT_RAM_BSS_ATTR static char body[512];
    request_params(req, body, sizeof(body));
    sysdash_apn_cfg_t apn;
    settings_apn(&apn);
    char v[96];
    body_field(body, "apn", v, sizeof(v));
    copy_str(apn.apn, sizeof(apn.apn), v);
    body_field(body, "user", v, sizeof(v));
    copy_str(apn.user, sizeof(apn.user), v);
    body_field(body, "pass", v, sizeof(v));
    copy_str(apn.pass, sizeof(apn.pass), v);
    if (settings_set_apn(&apn) != ESP_OK) {
        send_json_error(req, "500 Internal Server Error", "nvs write failed");
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

/* ---- /api/settings/inputs: входы ---------------------------------------- */
static esp_err_t settings_inputs_get(httpd_req_t *req)
{
    sysdash_inputs_t in;
    settings_inputs(&in);
    char dial[48], ussd[64], sms_to[48];
    json_escape_into(dial, sizeof(dial), in.dial);
    json_escape_into(ussd, sizeof(ussd), in.ussd);
    json_escape_into(sms_to, sizeof(sms_to), in.sms_to);
    char buf[256];
    const int n = snprintf(buf, sizeof(buf),
                           "{\"dial\":\"%s\",\"ussd\":\"%s\",\"smsTo\":\"%s\"}",
                           dial, ussd, sms_to);
    send_json(req, buf, (size_t)n);
    return ESP_OK;
}

static esp_err_t settings_inputs_post(httpd_req_t *req)
{
    EXT_RAM_BSS_ATTR static char body[512];
    request_params(req, body, sizeof(body));
    sysdash_inputs_t in;
    settings_inputs(&in);
    char v[96];
    body_field(body, "dial", v, sizeof(v));
    copy_str(in.dial, sizeof(in.dial), v);
    body_field(body, "ussd", v, sizeof(v));
    copy_str(in.ussd, sizeof(in.ussd), v);
    body_field(body, "smsTo", v, sizeof(v));
    copy_str(in.sms_to, sizeof(in.sms_to), v);
    if (settings_set_inputs(&in) != ESP_OK) {
        send_json_error(req, "500 Internal Server Error", "nvs write failed");
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}
/* ---- GPIO-стенд --------------------------------------------------------- */
static esp_err_t pinout_jpg_get(httpd_req_t *req)
{
    /* Картинка 64 КиБ, отправленная одним httpd_resp_send(), обрывалась раньше
     * времени (socket не принимал весь буфер), поэтому уходит чанками по 4 КиБ. */
    const size_t size = (size_t)(pinout_jpg_end - pinout_jpg_start);
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=3600");
    size_t off = 0;
    while (off < size) {
        size_t n = size - off;
        if (n > 4096) {
            n = 4096;
        }
        if (httpd_resp_send_chunk(req, (const char *)pinout_jpg_start + off, n) != ESP_OK) {
            return ESP_FAIL;
        }
        off += n;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t donate_qr_png_get(httpd_req_t *req)
{
    const size_t size = (size_t)(donate_qr_png_end - donate_qr_png_start);
    httpd_resp_set_type(req, "image/png");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=3600");
    size_t off = 0;
    while (off < size) {
        size_t n = size - off;
        if (n > 4096) {
            n = 4096;
        }
        if (httpd_resp_send_chunk(req, (const char *)donate_qr_png_start + off, n) != ESP_OK) {
            return ESP_FAIL;
        }
        off += n;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t gpio_get(httpd_req_t *req)
{
    web_request_begin();
    gpio_test_info_t pins[GPIO_TEST_MAX];
    const int n = gpio_test_snapshot(pins, GPIO_TEST_MAX);
    EXT_RAM_BSS_ATTR static char buf[4096];
    size_t used = jf(buf, sizeof(buf), 0, "{\"pins\":[");
    for (int i = 0; i < n; i++) {
        char name[48], note[96];
        json_escape_into(name, sizeof(name), pins[i].name);
        json_escape_into(note, sizeof(note), pins[i].note);
        used = jf(buf, sizeof(buf), used,
                  "%s{\"pin\":%u,\"name\":\"%s\",\"note\":\"%s\",\"mode\":%u,\"level\":%u,\"out\":%u}",
                  i ? "," : "", (unsigned)pins[i].pin, name, note, (unsigned)pins[i].mode,
                  (unsigned)pins[i].level, (unsigned)pins[i].output_ok);
    }
    char ipbuf[160];
    ip5306_json(ipbuf, sizeof(ipbuf));
    /* Измерение батареи: GPIO35 стоит за делителем 1:2, поэтому напряжение
     * элемента вдвое больше напряжения пина. Шлются оба, чтобы страница
     * показала расчёт. */
    uint16_t bmv = 0;
    uint8_t bpct = 0;
    bool bvalid = false;
    telemetry_battery(&bmv, &bpct, &bvalid);
    used = jf(buf, sizeof(buf), used,
              "],\"battery\":{\"valid\":%d,\"pin_mv\":%u,\"cell_mv\":%u,\"pct\":%u,\"divider\":%d},"
              "\"ip5306\":%s}",
              bvalid ? 1 : 0, (unsigned)(bmv / 2), (unsigned)bmv, (unsigned)bpct, 2, ipbuf);
    send_json(req, buf, used);
    return ESP_OK;
}

static esp_err_t gpio_set_post(httpd_req_t *req)
{
    char query[64];
    copy_query(req, query, sizeof(query));
    char pin_s[8] = {0}, lvl_s[8] = {0};
    query_param(query, "pin", pin_s, sizeof(pin_s));
    query_param(query, "level", lvl_s, sizeof(lvl_s));
    const esp_err_t err = gpio_test_set(atoi(pin_s), atoi(lvl_s));
    if (err != ESP_OK) {
        send_json_error(req, "400 Bad Request", "этот пин нельзя вести (только вход)");
    } else {
        send_ok(req);
    }
    return ESP_OK;
}

static esp_err_t gpio_pulse_post(httpd_req_t *req)
{
    /* Импульс блокирует HTTP-задачу лишь ненадолго: страница использует <= 1.5 с. */
    char query[64];
    copy_query(req, query, sizeof(query));
    char pin_s[8] = {0}, ms_s[8] = {0};
    query_param(query, "pin", pin_s, sizeof(pin_s));
    query_param(query, "ms", ms_s, sizeof(ms_s));
    const esp_err_t err = gpio_test_pulse(atoi(pin_s), ms_s[0] ? atoi(ms_s) : 500);
    if (err != ESP_OK) {
        send_json_error(req, "400 Bad Request", "импульс невозможен для этого пина");
    } else {
        send_ok(req);
    }
    return ESP_OK;
}

static esp_err_t gpio_in_post(httpd_req_t *req)
{
    char query[64];
    copy_query(req, query, sizeof(query));
    char pin_s[8] = {0};
    query_param(query, "pin", pin_s, sizeof(pin_s));
    const esp_err_t err = gpio_test_input(atoi(pin_s));
    if (err != ESP_OK) {
        send_json_error(req, "400 Bad Request", "пин не найден");
    } else {
        send_ok(req);
    }
    return ESP_OK;
}
/* ---- /api/logic: логика ------------------------------------------------- */
static int json_int(const cJSON *obj, const char *key, int def)
{
    const cJSON *it = cJSON_GetObjectItem(obj, key);
    return (it && cJSON_IsNumber(it)) ? it->valueint : def;
}

static void json_str(const cJSON *obj, const char *key, char *out, size_t cap)
{
    out[0] = '\0';
    const cJSON *it = cJSON_GetObjectItem(obj, key);
    if (it && cJSON_IsString(it) && it->valuestring) {
        size_t n = strlen(it->valuestring);
        if (n >= cap) {
            n = cap - 1;
        }
        memcpy(out, it->valuestring, n);
        out[n] = '\0';
    }
}

/* Разбор блока логики из JSON (общий для /api/logic и /api/logic/live). */
static void parse_logic_block(const cJSON *it, logic_block_t *b)
{
    memset(b, 0, sizeof(*b));
    b->type = (uint8_t)json_int(it, "type", LG_TYPE_MAX);
    b->x = (int16_t)json_int(it, "x", 0);
    b->y = (int16_t)json_int(it, "y", 0);
    b->a = json_int(it, "a", 0);
    b->b = json_int(it, "b", 0);
    b->c = json_int(it, "c", 0);
    b->d = (uint8_t)json_int(it, "d", 0);
    b->e = json_int(it, "e", 1000);
    json_str(it, "name", b->name, sizeof(b->name));
    json_str(it, "s1", b->str1, sizeof(b->str1));
    json_str(it, "s2", b->str2, sizeof(b->str2));
    json_str(it, "s3", b->str3, sizeof(b->str3));
    json_str(it, "s4", b->str4, sizeof(b->str4));
}

static esp_err_t logic_get(httpd_req_t *req)
{
    web_request_begin();
    EXT_RAM_BSS_ATTR static logic_block_t blocks[LOGIC_MAX_BLOCKS];
    EXT_RAM_BSS_ATTR static logic_wire_t  wires[LOGIC_MAX_WIRES];
    EXT_RAM_BSS_ATTR static char body[131072];
    EXT_RAM_BSS_ATTR static logic_live_t live;
    logic_snapshot(blocks, wires, &live);

    EXT_RAM_BSS_ATTR static char dtmf_rx[64];
    EXT_RAM_BSS_ATTR static char dtmf_esc[128];
    EXT_RAM_BSS_ATTR static char cmt_raw[LG_COMMENT_MAX_BYTES + 1];
    EXT_RAM_BSS_ATTR static char cmt_esc[9000];
    logic_dtmf_text(dtmf_rx, sizeof(dtmf_rx));
    json_escape_into(dtmf_esc, sizeof(dtmf_esc), dtmf_rx);
    int used = snprintf(body, sizeof(body),
                        "{\"running\":%d,\"eval_us\":%u,\"dtmf\":\"%s\",\"blocks\":[",
                        live.running ? 1 : 0, (unsigned)live.eval_us, dtmf_esc);
    for (int i = 0; i < live.block_count && used + 10000 < (int)sizeof(body); i++) {
        char nm[48], s1[96], s2[192], s3[80], s4[80];
        json_escape_into(nm, sizeof(nm), blocks[i].name);
        json_escape_into(s1, sizeof(s1), blocks[i].str1);
        json_escape_into(s2, sizeof(s2), blocks[i].str2);
        json_escape_into(s3, sizeof(s3), blocks[i].str3);
        json_escape_into(s4, sizeof(s4), blocks[i].str4);
        cmt_raw[0] = '\0';
        if (blocks[i].type == LG_COMMENT) {
            logic_comment_text_get(i, cmt_raw, sizeof(cmt_raw));
        }
        json_escape_into(cmt_esc, sizeof(cmt_esc), cmt_raw);
        int at_state = 0, at_fail = 0;
        logic_autotune_status(i, &at_state, &at_fail);
        used += snprintf(body + used, sizeof(body) - used,
                         "%s{\"id\":%d,\"type\":%u,\"x\":%d,\"y\":%d,"
                         "\"a\":%d,\"b\":%d,\"c\":%d,\"d\":%u,\"e\":%d,\"at\":%d,\"atFail\":%d,"
                         "\"name\":\"%s\",\"s1\":\"%s\",\"s2\":\"%s\",\"s3\":\"%s\",\"s4\":\"%s\",\"cmt\":\"%s\","
                         "\"out\":[",
                         i ? "," : "", i, (unsigned)blocks[i].type,
                         (int)blocks[i].x, (int)blocks[i].y, (int)blocks[i].a,
                         (int)blocks[i].b, (int)blocks[i].c, (unsigned)blocks[i].d,
                         (int)blocks[i].e, at_state, at_fail,
                         nm, s1, s2, s3, s4, cmt_esc);
        const int nout = logic_block_outputs_of(&blocks[i]);
        for (int k = 0; k < nout; k++) {
            used += snprintf(body + used, sizeof(body) - used, "%s%u",
                             k ? "," : "", (unsigned)live.out[i][k]);
        }
        used += snprintf(body + used, sizeof(body) - used, "],\"pk\":[");
        for (int k = 0; k < nout; k++) {
            used += snprintf(body + used, sizeof(body) - used, "%s%u",
                             k ? "," : "", (unsigned)live.peaked[i][k]);
        }
        used += snprintf(body + used, sizeof(body) - used, "],\"mv\":[");
        for (int k = 0; k < nout; k++) {
            used += snprintf(body + used, sizeof(body) - used, "%s%u",
                             k ? "," : "", (unsigned)live.out_mv[i][k]);
        }
        used += snprintf(body + used, sizeof(body) - used, "]}");
    }
    used += snprintf(body + used, sizeof(body) - used, "],\"wires\":[");
    for (int i = 0; i < live.wire_count && used + 80 < (int)sizeof(body); i++) {
        used += snprintf(body + used, sizeof(body) - used,
                         "%s{\"from\":%u,\"fromPort\":%u,\"to\":%u,\"toPort\":%u}",
                         i ? "," : "", (unsigned)wires[i].from_blk,
                         (unsigned)wires[i].from_port, (unsigned)wires[i].to_blk,
                         (unsigned)wires[i].to_port);
    }
    EXT_RAM_BSS_ATTR static char bt_names[1024];
    bt_names_json(bt_names, sizeof(bt_names));
    used += snprintf(body + used, sizeof(body) - used, "],\"btNames\":%s}", bt_names);
    send_json(req, body, (size_t)used);
    return ESP_OK;
}

/* Рабочие буферы трасс — статически в PSRAM: их нет в куче запросов,
 * поэтому опрос не фрагментирует внутреннюю RAM. HTTPD обслуживает
 * запросы последовательно, общие массивы безопасны для обоих обработчиков. */
EXT_RAM_BSS_ATTR static int16_t s_trace_ch1[LG_TRACE_MAX];
EXT_RAM_BSS_ATTR static int16_t s_trace_ch2[LG_TRACE_MAX];
EXT_RAM_BSS_ATTR static uint8_t s_trace_dig[LG_TRACE_MAX];

/* Трасса прибора: /api/logic/trace?b=<индекс>&n=<отсчётов>.
 * Бинарный ответ: uint16 count, затем int16 ch1[count], int16 ch2[count]
 * (осциллограф) или uint8 dig[count] (анализатор). Так страница забирает
 * готовый буфер с платы (20 мс/отсчёт) и не теряет короткие импульсы. */
static esp_err_t logic_trace_dump(httpd_req_t *req)
{
    web_request_begin();
    char qs[64] = {0};
    int idx = -1, n = 0;
    if (httpd_req_get_url_query_str(req, qs, sizeof(qs)) == ESP_OK) {
        char v[16] = {0};
        if (httpd_query_key_value(qs, "b", v, sizeof(v)) == ESP_OK) {
            idx = atoi(v);
        }
        if (httpd_query_key_value(qs, "n", v, sizeof(v)) == ESP_OK) {
            n = atoi(v);
        }
    }
    if (idx < 0 || n <= 0) {
        send_json_error(req, "400 Bad Request", "нужен индекс блока и число отсчётов");
        return ESP_OK;
    }
    if (n > LG_TRACE_MAX) {
        n = LG_TRACE_MAX;
    }
    const uint8_t type = logic_trace_type(idx);
    if (type != LG_SCOPE && type != LG_ANALYZER) {
        send_json_error(req, "404 Not Found", "блок не осциллограф/анализатор");
        return ESP_OK;
    }
    const int got = logic_trace_get(idx, n, s_trace_ch1, s_trace_ch2, s_trace_dig);
    if (got <= 0) {
        send_json_error(req, "204 No Content", "трасса пуста");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const uint8_t hdr[2] = { (uint8_t)(got & 0xFF), (uint8_t)((got >> 8) & 0xFF) };
    httpd_resp_send_chunk(req, (const char *)hdr, sizeof(hdr));
    if (type == LG_SCOPE) {
        httpd_resp_send_chunk(req, (const char *)s_trace_ch1, (size_t)got * sizeof(int16_t));
        httpd_resp_send_chunk(req, (const char *)s_trace_ch2, (size_t)got * sizeof(int16_t));
    } else {
        httpd_resp_send_chunk(req, (const char *)s_trace_dig, (size_t)got);
    }
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* Пакет всех трасс одним запросом раз в секунду. Это ключевая часть правила
 * обновления интерфейса: число HTTP-соединений не зависит от числа приборов.
 * Формат (little-endian):
 *   54 01 <count u16>
 *   для каждого прибора: <index u8><type u8><decim u8><0><samples u16><0,0>
 *   затем для LG_SCOPE: samples × int16 ch1, samples × int16 ch2;
 *   для LG_ANALYZER: samples × uint8 (4 бита каналов).
 * decim — шаг прореживания: отсчёты идут через decim интервалов TRACE_MS.
 * Суммарный объём отсчётов ограничен TRACE_BATCH_BUDGET, поэтому память и
 * трафик не растут с числом/длиной окон приборов; все приборы при этом
 * присутствуют в одном ответе и обновляются раз в секунду. */
#define TRACE_BATCH_BUDGET 24576
#define TRACE_BATCH_MAGIC 0x54
#define TRACE_BATCH_VERSION 1

static esp_err_t logic_traces_dump(httpd_req_t *req)
{
    web_request_begin();
    const int nb = logic_block_count();
    int full_idx = -1;
    {
        char qs[64] = {0};
        if (httpd_req_get_url_query_str(req, qs, sizeof(qs)) == ESP_OK) {
            char v[16] = {0};
            if (httpd_query_key_value(qs, "full", v, sizeof(v)) == ESP_OK) {
                full_idx = atoi(v);
            }
        }
    }
    /* `?full=<index>` — одноразовый снимок ВСЕГО кольца прибора для
     * прокрутки остановленного графика; обычный поток по-прежнему отдаёт
     * только окно текущей шкалы. Снимок одного scope весит до60 КБ. */
    const int budget = full_idx >= 0 ? 65536 : TRACE_BATCH_BUDGET;
    int count = 0;
    int64_t total_bytes = 0;
    for (int i = 0; i < nb; i++) {
        uint8_t type;
        int n, stopped;
        if (!logic_trace_plan(i, &type, &n, &stopped)) {
            continue;
        }
        if (full_idx >= 0) {
            if (i != full_idx) {
                continue;
            }
            n = LG_TRACE_MAX;   /* вся накопленная история, с учётом acq-decim */
        } else if (stopped) {
            continue;
        }
        count++;
        total_bytes += (int64_t)n * (type == LG_SCOPE ? 4 : 1);
    }
    int decim = 1;
    if (total_bytes > budget) {
        decim = (int)((total_bytes + budget - 1) / budget);
        if (decim < 1) {
            decim = 1;
        }
        if (decim > 255) {
            decim = 255;
        }
    }

    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    uint8_t start[4] = { TRACE_BATCH_MAGIC, TRACE_BATCH_VERSION,
                         (uint8_t)(count & 0xFF), (uint8_t)((count >> 8) & 0xFF) };
    if (httpd_resp_send_chunk(req, (const char *)start, sizeof(start)) != ESP_OK) {
        return ESP_OK;
    }

    for (int i = 0; i < nb; i++) {
        uint8_t type;
        int n, stopped;
        if (!logic_trace_plan(i, &type, &n, &stopped)) {
            continue;
        }
        if (full_idx >= 0) {
            if (i != full_idx) {
                continue;
            }
            n = LG_TRACE_MAX;
        } else if (stopped) {
            continue;
        }
        const int got = logic_trace_get(i, n, s_trace_ch1, s_trace_ch2, s_trace_dig);
        int ret = got > 0 ? (got + decim - 1) / decim : 0;
        /* decim в пакете — суммарный шаг относительно LG_TRACE_MS:
         * шаг записи (для 10мин/дел это 6) × пакетное прореживание. */
        int acq_decim = logic_trace_decim(i);
        int total_decim = acq_decim * decim;
        if (total_decim > 255) {
            total_decim = 255;
        }
        if (ret > 0 && decim > 1) {
            for (int k = 0; k < ret; k++) {
                const int src = got - 1 - (ret - 1 - k) * decim;
                s_trace_ch1[k] = s_trace_ch1[src];
                s_trace_ch2[k] = s_trace_ch2[src];
                s_trace_dig[k] = s_trace_dig[src];
            }
        }
        uint8_t meta[8] = { (uint8_t)i, type, (uint8_t)total_decim, 0,
                            (uint8_t)(ret & 0xFF), (uint8_t)((ret >> 8) & 0xFF), 0, 0 };
        if (httpd_resp_send_chunk(req, (const char *)meta, sizeof(meta)) != ESP_OK) {
            return ESP_OK;
        }
        if (ret <= 0) {
            continue;
        }
        if (type == LG_SCOPE) {
            if (httpd_resp_send_chunk(req, (const char *)s_trace_ch1,
                                      (size_t)ret * sizeof(int16_t)) != ESP_OK ||
                httpd_resp_send_chunk(req, (const char *)s_trace_ch2,
                                      (size_t)ret * sizeof(int16_t)) != ESP_OK) {
                return ESP_OK;
            }
        } else if (httpd_resp_send_chunk(req, (const char *)s_trace_dig,
                                         (size_t)ret) != ESP_OK) {
            return ESP_OK;
        }
    }
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t logic_post(httpd_req_t *req)
{
    web_request_begin();
    EXT_RAM_BSS_ATTR static char body[131072];
    const int n = read_body(req, body, sizeof(body) - 1);
    if (n <= 0) {
        send_json_error(req, n == -2 ? "413 Payload Too Large" : "400 Bad Request",
                        n == -2 ? "слишком большое тело запроса" : "нет тела запроса");
        return ESP_OK;
    }
    body[n] = '\0';

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_json_error(req, "400 Bad Request", "некорректный JSON");
        return ESP_OK;
    }

    EXT_RAM_BSS_ATTR static logic_block_t blocks[LOGIC_MAX_BLOCKS];
    EXT_RAM_BSS_ATTR static logic_wire_t  wires[LOGIC_MAX_WIRES];
    int nb = 0, nw = 0;
    bool running = false;

    cJSON *run = cJSON_GetObjectItem(root, "running");
    if (cJSON_IsBool(run)) {
        running = cJSON_IsTrue(run);
    }

    cJSON *bs = cJSON_GetObjectItem(root, "blocks");
    if (cJSON_IsArray(bs)) {
        cJSON *it;
        cJSON_ArrayForEach(it, bs) {
            if (nb >= LOGIC_MAX_BLOCKS) {
                break;
            }
            parse_logic_block(it, &blocks[nb]);
            nb++;
        }
    }

    cJSON *ws = cJSON_GetObjectItem(root, "wires");
    if (cJSON_IsArray(ws)) {
        cJSON *it;
        cJSON_ArrayForEach(it, ws) {
            if (nw >= LOGIC_MAX_WIRES) {
                break;
            }
            wires[nw].from_blk = (uint8_t)json_int(it, "from", 0);
            wires[nw].from_port = (uint8_t)json_int(it, "fromPort", 0);
            wires[nw].to_blk = (uint8_t)json_int(it, "to", 0);
            wires[nw].to_port = (uint8_t)json_int(it, "toPort", 0);
            nw++;
        }
    }
    const esp_err_t save_err = logic_save(blocks, nb, wires, nw, running);
    if (save_err == ESP_ERR_INVALID_ARG) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "некорректная схема (пин/тип/связь)");
        return ESP_OK;
    }
    if (save_err != ESP_OK) {
        /* Схема уже применена в RAM, но сохранить её во flash не удалось
         * (например, NVS переполнен). Не выдаём это за ошибку валидации. */
        char emsg[160];
        snprintf(emsg, sizeof(emsg),
                 "схема применена, но не сохранена во flash: %s",
                 esp_err_to_name(save_err));
        eventlog_add(EVT_ERROR, "логика", "сохранение", emsg, -1);
        cJSON_Delete(root);
        send_json_error(req, "500 Internal Server Error", emsg);
        return ESP_OK;
    }
    /* Полный текст комментария (до1000 символов) хранится отдельно от
     * legacy s1..s4; после сохранения схемы переносим cmt из JSON в NVS cNNN. */
    if (cJSON_IsArray(bs)) {
        cJSON *it;
        int ci = 0;
        cJSON_ArrayForEach(it, bs) {
            if (ci >= nb) {
                break;
            }
            if (blocks[ci].type == LG_COMMENT) {
                cJSON *cm = cJSON_GetObjectItem(it, "cmt");
                if (cJSON_IsString(cm)) {
                    logic_comment_set_text(ci, cm->valuestring);
                }
            }
            ci++;
        }
    }
    cJSON_Delete(root);
    send_ok(req);
    return ESP_OK;
}

/* Живая правка блоков на остановленной/запущенной программе:
 * пример JSON: {"blocks":[{id,type,x,y,a,b,c,d,e,name,s1,s2}, ...]}.
 * Применяется на месте и пишется в NVS без сброса состояния блоков и без
 * перенастройки GPIO; тип, пин и подтяжку менять нельзя (400). Сначала
 * проверяется весь пакет, затем он применяется — частичного применения нет. */
static esp_err_t logic_live_post(httpd_req_t *req)
{
    web_request_begin();
    EXT_RAM_BSS_ATTR static char body[65536];
    const int n = read_body(req, body, sizeof(body) - 1);
    if (n <= 0) {
        send_json_error(req, n == -2 ? "413 Payload Too Large" : "400 Bad Request",
                        n == -2 ? "слишком большое тело запроса" : "нет тела запроса");
        return ESP_OK;
    }
    body[n] = '\0';
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_json_error(req, "400 Bad Request", "некорректный JSON");
        return ESP_OK;
    }
    cJSON *bs = cJSON_GetObjectItem(root, "blocks");
    if (!cJSON_IsArray(bs)) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "нужен массив blocks");
        return ESP_OK;
    }
    EXT_RAM_BSS_ATTR static logic_block_t blocks[LOGIC_MAX_BLOCKS];
    EXT_RAM_BSS_ATTR static int ids[LOGIC_MAX_BLOCKS];
    int cnt = 0;
    cJSON *it;
    cJSON_ArrayForEach(it, bs) {
        if (cnt >= LOGIC_MAX_BLOCKS) {
            break;
        }
        ids[cnt] = json_int(it, "id", -1);
        parse_logic_block(it, &blocks[cnt]);
        cnt++;
    }
    if (cnt == 0) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "пустой список блоков");
        return ESP_OK;
    }
    for (int i = 0; i < cnt; i++) {
        if (logic_live_check(ids[i], &blocks[i]) != ESP_OK) {
            cJSON_Delete(root);
            send_json_error(req, "400 Bad Request",
                            "на ходу нельзя менять тип, пин или подтяжку блока");
            return ESP_OK;
        }
    }
    for (int i = 0; i < cnt; i++) {
        if (logic_live_update(ids[i], &blocks[i]) != ESP_OK) {
            cJSON_Delete(root);
            send_json_error(req, "400 Bad Request", "не удалось применить блок");
            return ESP_OK;
        }
    }
    /* cmt комментария идёт отдельным длинным хранилищем cNNN (не влезает в
     * legacy s1..s4). Блок уже применён; текст обновляем после проверки
     * всего пакета, чтобы не было частичного применения при ошибке. */
    int ci = 0;
    cJSON_ArrayForEach(it, bs) {
        if (ci >= cnt) {
            break;
        }
        if (blocks[ci].type == LG_COMMENT && ids[ci] >= 0) {
            cJSON *cm = cJSON_GetObjectItem(it, "cmt");
            if (cJSON_IsString(cm)) {
                logic_comment_set_text(ids[ci], cm->valuestring);
            }
        }
        ci++;
    }
    cJSON_Delete(root);
    send_ok(req);
    return ESP_OK;
}

/* Добавление/удаление комментария на работающей логике. Комментарий не
 * участвует в вычислениях, поэтому делаем это без остановки и без сброса
 * состояний остальных блоков (см. logic_live_comment_*). */
static esp_err_t logic_live_comment_add_post(httpd_req_t *req)
{
    web_request_begin();
    EXT_RAM_BSS_ATTR static char body[16384];
    const int n = read_body(req, body, sizeof(body) - 1);
    if (n <= 0) {
        send_json_error(req, "400 Bad Request", n == -2 ? "413 Payload Too Large" : "нет тела запроса");
        return ESP_OK;
    }
    body[n] = '\0';
    cJSON *root = cJSON_Parse(body);
    cJSON *bo = root ? cJSON_GetObjectItem(root, "block") : NULL;
    if (!root || !cJSON_IsObject(bo)) {
        if (root) {
            cJSON_Delete(root);
        }
        send_json_error(req, "400 Bad Request", "нужен объект block");
        return ESP_OK;
    }
    logic_block_t blk;
    parse_logic_block(bo, &blk);
    if (blk.type != LG_COMMENT) {
        cJSON_Delete(root);
        send_json_error(req, "400 Bad Request", "так можно добавить только комментарий");
        return ESP_OK;
    }
    cJSON *cm = cJSON_GetObjectItem(bo, "cmt");
    const char *cmt = cJSON_IsString(cm) ? cm->valuestring : NULL;
    const esp_err_t err = logic_live_comment_add(&blk, cmt);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        send_json_error(req, "400 Bad Request", err == ESP_ERR_NO_MEM ? "нет места для блока" : "не удалось добавить комментарий");
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

static esp_err_t logic_live_comment_delete_post(httpd_req_t *req)
{
    web_request_begin();
    char body[512];
    const int n = read_body(req, body, sizeof(body) - 1);
    if (n <= 0) {
        send_json_error(req, "400 Bad Request", "нет тела запроса");
        return ESP_OK;
    }
    body[n] = '\0';
    cJSON *root = cJSON_Parse(body);
    const int id = root ? json_int(root, "id", -1) : -1;
    if (!root) {
        send_json_error(req, "400 Bad Request", "некорректный JSON");
        return ESP_OK;
    }
    cJSON_Delete(root);
    if (id < 0 || logic_live_comment_delete(id) != ESP_OK) {
        send_json_error(req, "400 Bad Request", "можно удалить только комментарий");
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

static esp_err_t logic_autotune_post(httpd_req_t *req)
{
    web_request_begin();
    char body[512];
    const int n = read_body(req, body, sizeof(body) - 1);
    if (n <= 0) {
        send_json_error(req, "400 Bad Request", "нет тела запроса");
        return ESP_OK;
    }
    body[n] = '\0';
    cJSON *root = cJSON_Parse(body);
    const int id = root ? json_int(root, "block", -1) : -1;
    const bool cancel = root && cJSON_IsTrue(cJSON_GetObjectItem(root, "cancel"));
    if (!root) {
        send_json_error(req, "400 Bad Request", "некорректный JSON");
        return ESP_OK;
    }
    cJSON_Delete(root);
    if (cancel) {
        logic_autotune_cancel(id);
        send_ok(req);
        return ESP_OK;
    }
    const esp_err_t err = logic_autotune_start(id);
    if (err != ESP_OK) {
        send_json_error(req, "400 Bad Request",
                        err == ESP_ERR_INVALID_ARG
                            ? "автоподбор доступен только для ПИ-регуляторов"
                            : "Нужно: программа запущена, Enable=1 (или не подключён), подключены вход и выход ПИ; другой автоподбор не должен идти");
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

static esp_err_t logic_run_post(httpd_req_t *req)
{
    web_request_begin();
    logic_set_running(true);
    eventlog_add(EVT_ACTION, "логика", "web", "программа запущена", 0);
    send_ok(req);
    return ESP_OK;
}

static esp_err_t logic_stop_post(httpd_req_t *req)
{
    web_request_begin();
    logic_set_running(false);
    eventlog_add(EVT_ACTION, "логика", "web", "программа остановлена", -1);
    send_ok(req);
    return ESP_OK;
}

/* Вторая функция кнопки «Пуск» на запущенной программе: сброс рабочих
 * состояний (ПИ, защёлки, пульты, сохраняемые устройства) в исходное без
 * остановки схемы. */
static esp_err_t logic_reset_post(httpd_req_t *req)
{
    web_request_begin();
    if (logic_reset_state() != ESP_OK) {
        send_json_error(req, "500 Internal Server Error", "не удалось сбросить состояние");
        return ESP_OK;
    }
    eventlog_add(EVT_ACTION, "логика", "web", "сброс состояний (ПИ, защёлки, пульты)", 0);
    send_ok(req);
    return ESP_OK;
}

static esp_err_t logic_clear_post(httpd_req_t *req)
{
    web_request_begin();
    if (logic_clear() != ESP_OK) {
        send_json_error(req, "500 Internal Server Error", "nvs write failed");
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}

static esp_err_t logic_calib_post(httpd_req_t *req)
{
    web_request_begin();
    EXT_RAM_BSS_ATTR static char body[256];
    const int n = read_body(req, body, sizeof(body) - 1);
    body[n > 0 ? n : 0] = '\0';
    int block = -1, measured = 0;
    if (body[0] == '{') {
        cJSON *root = cJSON_Parse(body);
        if (root) {
            block = json_int(root, "block", -1);
            measured = json_int(root, "measured", 0);
            cJSON_Delete(root);
        }
    } else {
        char v[32];
        if (query_param(body, "block", v, sizeof(v))) {
            block = atoi(v);
        }
        if (query_param(body, "measured", v, sizeof(v))) {
            measured = atoi(v);
        }
    }
    if (block < 0 || measured <= 0 || logic_calibrate(block, (uint32_t)measured) != ESP_OK) {
        send_json_error(req, "400 Bad Request", "не удалось рассчитать калибровку");
        return ESP_OK;
    }
    send_ok(req);
    return ESP_OK;
}
/* ---- Настройка сервера --------------------------------------------------- */
/* Все обработчики идут через эту обёртку: web_request_begin() в начале и
 * web_request_end() после возврата. Раньше begin/end стояли вручную только в
 * части обработчиков, и успешные ответы /api/logic/trace, /api/logs и
 * /api/backup оставляли метку busy выставленной: через 30 с web_watchdog
 * считал запрос зависшим и перезагружал плату (ложные перезагрузки 2.51.5).
 * /api/ota не оборачиваем: загрузка ~1.5 МБ может идти дольше 30 с. */
static esp_err_t guarded_handler(httpd_req_t *req)
{
    esp_err_t (*fn)(httpd_req_t *) = (esp_err_t (*)(httpd_req_t *))req->user_ctx;
    if (!fn) {
        return ESP_FAIL;
    }
    const bool track = strcmp(req->uri, "/api/ota") != 0;
    const int64_t started_us = esp_timer_get_time();
    if (track) {
        web_request_begin();
    }
    const esp_err_t err = fn(req);
    if (track) {
        web_request_end();
    }
    const int64_t dur_ms = (esp_timer_get_time() - started_us) / 1000LL;
    if (dur_ms >= 300) {
        /* Диагностика замираний: видно, какой именно обработчик держал
         * единственную задачу httpd. Query-часть URI не печатаем. */
        const char *q = strchr(req->uri, '?');
        const int plen = q ? (int)(q - req->uri) : (int)strlen(req->uri);
        const char *method = req->method == HTTP_GET ? "GET" :
                             (req->method == HTTP_POST ? "POST" : "HTTP");
        ESP_LOGW("httpd_slow", "%s %.*s: %lld ms", method, plen, req->uri,
                 (long long)dur_ms);
    }
    return err;
}

static void add_method(httpd_handle_t srv, const char *uri, httpd_method_t method,
                       esp_err_t (*fn)(httpd_req_t *))
{
    httpd_uri_t u = {
        .uri = uri,
        .method = method,
        .handler = guarded_handler,
        .user_ctx = (void *)fn,
    };
    const esp_err_t err = httpd_register_uri_handler(srv, &u);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register %s: %s", uri, esp_err_to_name(err));
    }
}

esp_err_t web_server_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = CFG_HTTP_PORT;
    cfg.max_uri_handlers = 128;
    /* CONFIG_LWIP_MAX_SOCKETS=24 (больше не поднимаем: на 32 внутренняя RAM
     * падала до ~25 КБ, Wi‑Fi начинал писать «m f null» и тормозить).
     * max_open_sockets=14: httpd резервирует 3 служебных сокета, остаётся
     * 7 для net_health (редкий TCP PPP), SNTP/TLS и новых подключений.
     * lru_purge освобождает давно не используемые сессии. */
    cfg.max_open_sockets = 10;
    cfg.lru_purge_enable = true;
  /* Core dump v3.4.132 снова показал stack overflow в httpd при 10 КиБ
  * (кнопка ВКЛ-ОТКЛ на чёрном пульте запускает цепочку уведомлений и
  * параллельных запросов дашборда). 16 КиБ дают запас на самые глубокие
  * JSON-обработчики (/api/logic, /api/bt, /api/events, /api/notify). */
  cfg.stack_size = 16384;
  /* Один медленный/застрявший клиент не должен монополизировать единственную
   * задачу HTTPD: раньше 2×8 с ожидания давали httpd_slow ~16,9 с и все
   * запросы дашборда вставали в очередь. Нормальные ответы укладываются в
   * сотни мс; 1 с на send и 2 с на recv отсекают только действительно
   * застрявшие сокеты, сохраняя обновление дашборда не реже 1 раза/с. */
  cfg.recv_wait_timeout = 2;
  cfg.send_wait_timeout = 1;

    const esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd start: %s", esp_err_to_name(err));
        return err;
    }

    /* Один рендер /api/modem за раз: документ собирается в статическом буфере, и
     * два одновременных опроса перемешались бы в битый JSON. */
    if (!s_modem_lock) {
        s_modem_lock = xSemaphoreCreateMutex();
    }

    add_method(s_server, "/", HTTP_GET, index_get);
    add_method(s_server, "/index.html", HTTP_GET, index_get);
    add_method(s_server, "/api/status", HTTP_GET, status_get);
    add_method(s_server, "/api/tasks", HTTP_GET, tasks_get);
    add_method(s_server, "/api/history", HTTP_GET, history_get);
    add_method(s_server, "/api/wifi", HTTP_GET, wifi_get);
    add_method(s_server, "/api/settings", HTTP_GET, settings_get);
    add_method(s_server, "/api/logic", HTTP_GET, logic_get);
    add_method(s_server, "/api/logic", HTTP_POST, logic_post);
    add_method(s_server, "/api/logic/live", HTTP_POST, logic_live_post);
    add_method(s_server, "/api/logic/live/comment/add", HTTP_POST, logic_live_comment_add_post);
    add_method(s_server, "/api/logic/live/comment/delete", HTTP_POST, logic_live_comment_delete_post);
    add_method(s_server, "/api/logic/autotune", HTTP_POST, logic_autotune_post);
    add_method(s_server, "/api/logic/run", HTTP_POST, logic_run_post);
    add_method(s_server, "/api/logic/reset", HTTP_POST, logic_reset_post);
    add_method(s_server, "/api/logic/stop", HTTP_POST, logic_stop_post);
    add_method(s_server, "/api/logic/clear", HTTP_POST, logic_clear_post);
    add_method(s_server, "/api/logic/calib", HTTP_POST, logic_calib_post);
    add_method(s_server, "/api/logic/trace", HTTP_GET, logic_trace_dump);
    add_method(s_server, "/api/logic/traces", HTTP_GET, logic_traces_dump);
    add_method(s_server, "/api/settings/ntp", HTTP_POST, settings_ntp_post);
    add_method(s_server, "/api/settings/timesrc", HTTP_POST, settings_timesrc_post);
    add_method(s_server, "/api/notify", HTTP_GET, notify_get);
    add_method(s_server, "/api/notify", HTTP_POST, notify_post);
    add_method(s_server, "/api/notify/test", HTTP_POST, notify_test_post);
    add_method(s_server, "/api/notify/proxytest", HTTP_POST, notify_proxytest_post);
    add_method(s_server, "/api/backup", HTTP_GET, backup_get);
    add_method(s_server, "/api/backup", HTTP_POST, backup_post);
    add_method(s_server, "/api/ota", HTTP_POST, ota_post);
    add_method(s_server, "/api/settings/ui", HTTP_GET, settings_ui_get);
    add_method(s_server, "/api/settings/ui", HTTP_POST, settings_ui_post);
    add_method(s_server, "/api/settings/wifi", HTTP_POST, settings_wifi_post);
    add_method(s_server, "/api/settings/reset", HTTP_POST, settings_reset_post);
    add_method(s_server, "/api/time", HTTP_GET, time_get);
    add_method(s_server, "/api/time/sync", HTTP_POST, time_sync_post);
    add_method(s_server, "/api/time/set", HTTP_POST, time_set_post);
    add_method(s_server, "/api/bt/devices", HTTP_GET, bt_devices_get);
    add_method(s_server, "/api/bt/candidates", HTTP_GET, bt_candidates_get);
    add_method(s_server, "/api/bt/seen", HTTP_GET, bt_seen_get);
    add_method(s_server, "/api/logs", HTTP_GET, logs_get);
    add_method(s_server, "/api/events", HTTP_GET, events_get);
    add_method(s_server, "/api/events/add", HTTP_POST, events_add_post);
    add_method(s_server, "/api/events/clear", HTTP_POST, events_clear_post);
    add_method(s_server, "/api/bt/diag", HTTP_GET, bt_diag_get);
    add_method(s_server, "/api/bt/last", HTTP_GET, bt_last_get);
    add_method(s_server, "/api/bt/pair", HTTP_POST, bt_pair_post);
    add_method(s_server, "/api/bt/pair/status", HTTP_GET, bt_pair_status_get);
    add_method(s_server, "/api/bt/pair/cancel", HTTP_POST, bt_pair_cancel_post);
    add_method(s_server, "/api/bt/unpair", HTTP_POST, bt_unpair_post);
    add_method(s_server, "/api/bt/capture/arm", HTTP_POST, bt_capture_arm_post);
    add_method(s_server, "/api/bt/capture", HTTP_GET, bt_capture_state_get);
    add_method(s_server, "/api/bt/learn/start", HTTP_POST, bt_learn_start_post);
    add_method(s_server, "/api/bt/learn/stop", HTTP_POST, bt_learn_stop_post);
    add_method(s_server, "/api/bt/save", HTTP_POST, bt_save_post);
    add_method(s_server, "/api/bt/delete", HTTP_POST, bt_delete_post);
    add_method(s_server, "/api/bt/forget", HTTP_POST, bt_forget_post);
    add_method(s_server, "/api/bt/connect", HTTP_POST, bt_connect_post);
    add_method(s_server, "/api/bt/disconnect", HTTP_POST, bt_disconnect_post);
    add_method(s_server, "/api/bt/scan", HTTP_POST, bt_scan_post);
    add_method(s_server, "/api/bt/enable", HTTP_POST, bt_enable_post);
    add_method(s_server, "/api/reboot", HTTP_POST, reboot_post);
    add_method(s_server, "/api/power/off", HTTP_POST, power_off_post);

    /* Модем SIM800L и APN, нужный ему для мобильных данных. */
    add_method(s_server, "/api/modem", HTTP_GET, modem_status_get);
    add_method(s_server, "/api/modem/refresh", HTTP_POST, modem_simple_post);
    add_method(s_server, "/api/modem/power", HTTP_POST, modem_power_post);
    add_method(s_server, "/api/modem/reset", HTTP_POST, modem_reset_post);
    add_method(s_server, "/api/modem/pulse", HTTP_POST, modem_pulse_post);
    add_method(s_server, "/api/modem/setpin", HTTP_POST, modem_setpin_post);
    add_method(s_server, "/api/modem/probe", HTTP_POST, modem_probe_post);
    add_method(s_server, "/api/modem/at", HTTP_POST, modem_at_post);
    add_method(s_server, "/api/modem/raw", HTTP_POST, modem_raw_post);
    add_method(s_server, "/api/modem/sniff", HTTP_POST, modem_sniff_post);
    add_method(s_server, "/api/modem/vendorboot", HTTP_POST, modem_vendorboot_post);
    add_method(s_server, "/api/modem/passthrough", HTTP_POST, modem_passthrough_post);

    /* GPIO-стенд: фото, состояния пинов, ручное управление. */
    add_method(s_server, "/assets/pinout-v2.jpg", HTTP_GET, pinout_jpg_get);
    add_method(s_server, "/assets/donate-qr.png", HTTP_GET, donate_qr_png_get);
    add_method(s_server, "/api/gpio", HTTP_GET, gpio_get);
    add_method(s_server, "/api/gpio/set", HTTP_POST, gpio_set_post);
    add_method(s_server, "/api/gpio/pulse", HTTP_POST, gpio_pulse_post);
    add_method(s_server, "/api/gpio/in", HTTP_POST, gpio_in_post);
    add_method(s_server, "/api/modem/sms/refresh", HTTP_POST, modem_sms_refresh_post);
    add_method(s_server, "/api/modem/sms/send", HTTP_POST, modem_sms_send_post);
    add_method(s_server, "/api/modem/sms/read", HTTP_POST, modem_sms_read_post);
    add_method(s_server, "/api/modem/sms/delete", HTTP_POST, modem_sms_delete_post);
    add_method(s_server, "/api/modem/call", HTTP_POST, modem_call_post);
    add_method(s_server, "/api/modem/ussd", HTTP_POST, modem_ussd_post);
    add_method(s_server, "/api/modem/gprs", HTTP_POST, modem_action_post);
    add_method(s_server, "/api/settings/apn", HTTP_GET, settings_apn_get);
    add_method(s_server, "/api/settings/apn", HTTP_POST, settings_apn_post);
    add_method(s_server, "/api/settings/inputs", HTTP_GET, settings_inputs_get);
    add_method(s_server, "/api/settings/inputs", HTTP_POST, settings_inputs_post);

    ESP_LOGI(TAG, "dashboard on the station interface (port %d)", CFG_HTTP_PORT);
    return ESP_OK;
}

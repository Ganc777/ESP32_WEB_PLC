//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : tg_remote.c
//--------------------------------------------------------------
// Приём команд Telegram-бота (getUpdates, только Wi-Fi) для блока «Пульт TG».
// Опрос идёт короткими запросами из notify_task (там уже есть стек под TLS),
// поэтому отдельной задачи и второго одновременного TLS-сеанса нет.
//==============================================================
#include "tg_remote.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"
#include "eventlog.h"
#include "logic_engine.h"
#include "modem_sim800.h"
#include "net_health.h"
#include "wifi_net.h"
#include "lwip/sockets.h"

static const char *TAG = "tg_rx";
static volatile bool s_online;
static volatile bool s_checked;   /* был хотя бы один фактический запрос getUpdates */

#define TG_RX_BUF 4096
EXT_RAM_BSS_ATTR static char s_rxbuf[TG_RX_BUF];

/* Состояние опроса (только одна задача — tg_rx_task). */
static bool     s_seen_init;
static uint8_t  s_seen_rx;
EXT_RAM_BSS_ATTR static char     s_seen_token[96];
EXT_RAM_BSS_ATTR static char     s_seen_chat[24];
EXT_RAM_BSS_ATTR static tg_proxy_cfg_t s_seen_proxy;
static bool     s_skip = true;      /* первый запрос после старта/смены настроек — не выполнять накопившиеся обновления */
static long long s_offset;          /* следующий ожидаемый update_id */
static int64_t  s_next_ms;
static int64_t  s_last_err_log_ms;

bool tg_remote_online(void)
{
    return s_online;
}

bool tg_remote_checked(void)
{
    return s_checked;
}

void tg_remote_network_changed(void)
{
    /* Маршрут сменился: старый результат/таймаут уже не относится к
     * текущему каналу. Следующий getUpdates пробуем сразу. */
    s_online = false;
    s_checked = false;
    s_next_ms = 0;
}

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} tg_acc_t;

static esp_err_t tg_http_event(esp_http_client_event_t *ev)
{
    if (ev->event_id == HTTP_EVENT_ON_DATA && ev->data && ev->data_len > 0) {
        tg_acc_t *a = (tg_acc_t *)ev->user_data;
        if (a && a->cap > 0 && a->len + 1 < a->cap) {
            size_t n = (size_t)ev->data_len;
            if (n > a->cap - 1 - a->len) {
                n = a->cap - 1 - a->len;
            }
            memcpy(a->buf + a->len, ev->data, n);
            a->len += n;
            a->buf[a->len] = '\0';
        }
    }
    return ESP_OK;
}

/* Один getUpdates. offset=-1 — только последнее обновление (для пропуска накопившихся обновлений). */
static bool tg_get_updates(const char *token, long long offset, int timeout_s, int *http_code,
                           const struct ifreq *ifr, const tg_proxy_cfg_t *px)
{
    char url[512];
    const int n = snprintf(url, sizeof(url),
                           "https://api.telegram.org/bot%s/getUpdates?offset=%lld&timeout=%d&limit=1",
                           token, offset, timeout_s);
    if (n <= 0 || (size_t)n >= sizeof(url)) {
        if (http_code) {
            *http_code = 0;
        }
        return false;
    }
    s_rxbuf[0] = '\0';
    tg_acc_t acc = { s_rxbuf, sizeof(s_rxbuf), 0 };
    if (px && px->mode != TG_PROXY_OFF) {
        char path[520];
        const int pn = snprintf(path, sizeof(path),
                                "/bot%s/getUpdates?offset=%lld&timeout=%d&limit=1",
                                token, offset, timeout_s);
        if (pn <= 0 || (size_t)pn >= sizeof(path)) {
            if (http_code) {
                *http_code = 0;
            }
            return false;
        }
        char perr[96] = "";
        size_t rlen = 0;
        /* Короткий getUpdates (timeout=0) не должен на 30 с удерживать
         * задачу, которая также отправляет очередь Telegram. */
        const int timeout_ms = (timeout_s > 0 ? timeout_s + 15 : 8) * 1000;
        const int code = tg_https_request(px, ifr, path, false, NULL, timeout_ms,
                                          s_rxbuf, sizeof(s_rxbuf), &rlen, perr, sizeof(perr));
        acc.len = rlen;
        if (http_code) {
            *http_code = code > 0 ? code : 0;
        }
        return code == 200 && rlen > 0;
    }
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = (timeout_s > 0 ? timeout_s + 15 : 8) * 1000,
        .skip_cert_common_name_check = true,
        .buffer_size = 1024,
        .buffer_size_tx = 512,
        .event_handler = tg_http_event,
        .user_data = &acc,
        .if_name = (struct ifreq *)ifr,
    };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) {
        if (http_code) {
            *http_code = 0;
        }
        return false;
    }
    esp_http_client_set_header(h, "Accept", "application/json");
    const esp_err_t e = esp_http_client_perform(h);
    const int code = esp_http_client_get_status_code(h);
    esp_http_client_cleanup(h);
    if (http_code) {
        *http_code = code;
    }
    return e == ESP_OK && code == 200 && acc.len > 0;
}

/* Небольшой POST в Bot API (например sendMessage с клавиатурой). */
static bool tg_post_json(const char *token, const char *method, const char *json,
                         const struct ifreq *ifr, const tg_proxy_cfg_t *px)
{
    char url[400];
    const int n = snprintf(url, sizeof(url), "https://api.telegram.org/bot%s/%s", token, method);
    if (n <= 0 || (size_t)n >= sizeof(url)) {
        return false;
    }
    char rbuf[256];
    rbuf[0] = '\0';
    tg_acc_t acc = { rbuf, sizeof(rbuf), 0 };
    if (px && px->mode != TG_PROXY_OFF) {
        char path[300];
        const int pn = snprintf(path, sizeof(path), "/bot%s/%s", token, method);
        if (pn <= 0 || (size_t)pn >= sizeof(path)) {
            return false;
        }
        char perr[96] = "";
        size_t rlen = 0;
        const int code = tg_https_request(px, ifr, path, true, json, 30000,
                                          rbuf, sizeof(rbuf), &rlen, perr, sizeof(perr));
        if (code != 200) {
            ESP_LOGW(TAG, "%s proxy failed: HTTP %d %s", method, code, perr);
            return false;
        }
        return true;
    }
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 30000,
        .skip_cert_common_name_check = true,
        .buffer_size = 512,
        .buffer_size_tx = 1024,
        .event_handler = tg_http_event,
        .user_data = &acc,
        .if_name = (struct ifreq *)ifr,
    };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) {
        return false;
    }
    esp_http_client_set_header(h, "Content-Type", "application/json");
    esp_http_client_set_post_field(h, json, (int)strlen(json));
    const esp_err_t e = esp_http_client_perform(h);
    const int code = esp_http_client_get_status_code(h);
    esp_http_client_cleanup(h);
    if (e != ESP_OK || code != 200) {
        ESP_LOGW(TAG, "%s failed: %s, HTTP %d", method, esp_err_to_name(e), code);
        return false;
    }
    return true;
}

/* Постоянная клавиатура с тремя кнопками (ReplyKeyboard): нажатие присылает
 * обычный текст ОТКРЫТЬ / ЗАКРЫТЬ / СТОП. Отправляется по /start или /menu. */
static void tg_send_keyboard(const char *token, const char *chat_id, const struct ifreq *ifr,
                             const tg_proxy_cfg_t *px)
{
    char body[640];
    const int n = snprintf(body, sizeof(body),
        "{\"chat_id\":\"%s\",\"text\":\"Пульт: выберите команду\","
        "\"reply_markup\":{\"keyboard\":[[{\"text\":\"ОТКРЫТЬ\"},{\"text\":\"ЗАКРЫТЬ\"},{\"text\":\"СТОП\"}]],"
        "\"resize_keyboard\":true,\"is_persistent\":true}}", chat_id);
    if (n <= 0 || (size_t)n >= sizeof(body)) {
        return;
    }
    if (!tg_post_json(token, "sendMessage", body, ifr, px)) {
        ESP_LOGW(TAG, "keyboard not sent");
    }
}

/* Нижний регистр (UTF-8 кириллица + ASCII), обрезка пробелов по краям. */
void tg_text_normalize(const char *src, char *dst, size_t cap)
{
    if (!dst || cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }
    const unsigned char *p = (const unsigned char *)src;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    size_t o = 0;
    while (*p && o + 3 < cap) {
        if (p[0] == 0xD0 && p[1] >= 0x90 && p[1] <= 0x9F) {
            dst[o++] = (char)0xD0;
            dst[o++] = (char)(p[1] + 0x20);
            p += 2;
            continue;
        }
        if (p[0] == 0xD0 && p[1] >= 0xA0 && p[1] <= 0xAF) {
            dst[o++] = (char)0xD1;
            dst[o++] = (char)(p[1] - 0x20);
            p += 2;
            continue;
        }
        if (p[0] == 0xD0 && p[1] == 0x81) {   /* Ё -> ё */
            dst[o++] = (char)0xD1;
            dst[o++] = (char)0x91;
            p += 2;
            continue;
        }
        if (*p >= 'A' && *p <= 'Z') {
            dst[o++] = (char)(*p + 32);
            p++;
            continue;
        }
        dst[o++] = (char)*p++;
    }
    dst[o] = '\0';
    while (o > 0 && (dst[o - 1] == ' ' || dst[o - 1] == '\t' || dst[o - 1] == '\r' || dst[o - 1] == '\n')) {
        dst[--o] = '\0';
    }
}

static int tg_action_from_text(const char *t)
{
    if (strcmp(t, "открыть") == 0 || strcmp(t, "/открыть") == 0 ||
        strcmp(t, "open") == 0 || strcmp(t, "/open") == 0) {
        return 0;
    }
    if (strcmp(t, "закрыть") == 0 || strcmp(t, "/закрыть") == 0 ||
        strcmp(t, "close") == 0 || strcmp(t, "/close") == 0) {
        return 1;
    }
    if (strcmp(t, "стоп") == 0 || strcmp(t, "/стоп") == 0 ||
        strcmp(t, "stop") == 0 || strcmp(t, "/stop") == 0) {
        return 2;
    }
    return -1;
}

static bool tg_is_menu_text(const char *t)
{
    return strcmp(t, "/start") == 0 || strcmp(t, "start") == 0 ||
           strcmp(t, "/menu") == 0 || strcmp(t, "menu") == 0 ||
           strcmp(t, "/меню") == 0 || strcmp(t, "меню") == 0;
}

static bool tg_chat_matches(const char *configured, cJSON *chat)
{
    if (!configured || !configured[0]) {
        return false;
    }
    cJSON *jid = cJSON_GetObjectItem(chat, "id");
    if (!cJSON_IsNumber(jid)) {
        return false;
    }
    char *end = NULL;
    const long long want = strtoll(configured, &end, 10);
    while (end && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')) {
        end++;
    }
    if (end == configured || !end || *end != '\0') {
        return false;   /* id чата должен быть числом (для группы — отрицательным) */
    }
    return (long long)cJSON_GetNumberValue(jid) == want;
}

static void tg_handle_message(const notify_cfg_t *c, cJSON *msg, const char *token,
                              const struct ifreq *ifr, const tg_proxy_cfg_t *px)
{
    cJSON *chat = cJSON_GetObjectItem(msg, "chat");
    if (!cJSON_IsObject(chat) || !tg_chat_matches(c->tg_chat, chat)) {
        return;
    }
    cJSON *jt = cJSON_GetObjectItem(msg, "text");
    if (!cJSON_IsString(jt) || !jt->valuestring) {
        return;
    }
    char low[96];
    tg_text_normalize(jt->valuestring, low, sizeof(low));
    if (tg_is_menu_text(low)) {
        cJSON *jid = cJSON_GetObjectItem(chat, "id");
        char chatid[40];
        snprintf(chatid, sizeof(chatid), "%.0f", cJSON_GetNumberValue(jid));
        tg_send_keyboard(token, chatid, ifr, px);
        return;
    }
    const int action = tg_action_from_text(low);
    bool hit = false;
    if (action >= 0) {
        logic_telegram_event((uint8_t)action);
        hit = true;
    }
    if (logic_telegram_custom(low)) {
        hit = true;
    }
    if (!hit) {
        return;   /* текст не подходит ни одному блоку — молча игнорируем */
    }
    static const char *const names[3] = { "ОТКРЫТЬ", "ЗАКРЫТЬ", "СТОП" };
    char emsg[80];
    if (action >= 0) {
        snprintf(emsg, sizeof(emsg), "команда %s", names[action]);
    } else {
        snprintf(emsg, sizeof(emsg), "команда (свой текст)");
    }
    eventlog_add(EVT_ACTION, "Telegram", "TG", emsg, (int16_t)(action >= 0 ? action : 3));
}
static void tg_log_err_throttled(const char *what, int code)
{
    const int64_t now = esp_timer_get_time() / 1000LL;
    if (now - s_last_err_log_ms >= 60000) {
        s_last_err_log_ms = now;
        ESP_LOGW(TAG, "%s (HTTP %d)", what, code);
    }
}

static bool tg_ppp_ifreq(struct ifreq *ifr)
{
    char nm[16];
    if (!modem_ppp_get_ifname(nm, sizeof(nm))) {
        return false;
    }
    memset(ifr, 0, sizeof(*ifr));
    strncpy(ifr->ifr_name, nm, sizeof(ifr->ifr_name) - 1);
    return true;
}

/* Вызывается из notify_task раз в оборот цикла (∼400 мс). Сам решает, пора ли
 * делать запрос (не чаще ~1.5 с), и не создаёт отдельных TLS-сессий. */
void tg_remote_poll(const notify_cfg_t *c)
{
    if (!c) {
        return;
    }
    if (!s_seen_init || c->tg_rx != s_seen_rx ||
        strcmp(c->tg_token, s_seen_token) != 0 || strcmp(c->tg_chat, s_seen_chat) != 0 ||
        memcmp(&c->tg_proxy, &s_seen_proxy, sizeof(s_seen_proxy)) != 0) {
        s_seen_init = true;
        s_seen_rx = c->tg_rx;
        snprintf(s_seen_token, sizeof(s_seen_token), "%s", c->tg_token);
        snprintf(s_seen_chat, sizeof(s_seen_chat), "%s", c->tg_chat);
        s_seen_proxy = c->tg_proxy;
        s_skip = true;          /* новые настройки — снова пропустить старые команды */
        s_offset = 0;
        s_online = false;
        s_checked = false;
        s_next_ms = 0;
    }
    if (!c->tg_rx || !c->tg_token[0] || !c->tg_chat[0]) {
        s_online = false;
        return;
    }
    struct ifreq ifr;
    bool use_ppp = false;
    const net_health_primary_t route = net_health_active();
    if (route == NET_HEALTH_PPP) {
        if (!tg_ppp_ifreq(&ifr)) {
            s_online = false;
            return;
        }
        use_ppp = true;
    } else if (route != NET_HEALTH_WIFI) {
        s_online = false;
        return;
    }
    const struct ifreq *ifr_p = use_ppp ? &ifr : NULL;
    const tg_proxy_cfg_t *px = tg_proxy_applies(&c->tg_proxy, use_ppp)
        ? &c->tg_proxy : NULL;
    const int64_t now = esp_timer_get_time() / 1000LL;
    if (now < s_next_ms) {
        return;
    }

    int code = 0;
    if (s_skip) {
        /* offset=-1 отдаёт только последнее обновление: запоминаем его id и
         * начинаем со следующего, ничего не выполняя (накопившиеся команды не исполняются). */
        s_checked = true;
        if (!tg_get_updates(c->tg_token, -1, 0, &code, ifr_p, px)) {
            s_online = false;
            tg_log_err_throttled("getUpdates(skip) failed", code);
            s_next_ms = esp_timer_get_time() / 1000LL + 3000;
            return;
        }
        cJSON *root = cJSON_Parse(s_rxbuf);
        if (!root) {
            s_online = false;
            s_next_ms = esp_timer_get_time() / 1000LL + 3000;
            return;
        }
        cJSON *ok = cJSON_GetObjectItem(root, "ok");
        cJSON *res = cJSON_GetObjectItem(root, "result");
        if (!cJSON_IsTrue(ok) || !cJSON_IsArray(res)) {
            cJSON_Delete(root);
            s_online = false;
            tg_log_err_throttled("getUpdates(skip) bad reply", code);
            s_next_ms = esp_timer_get_time() / 1000LL + 3000;
            return;
        }
        long long last = -1;
        cJSON *u;
        cJSON_ArrayForEach(u, res) {
            const long long uid = (long long)cJSON_GetNumberValue(cJSON_GetObjectItem(u, "update_id"));
            if (uid > last) {
                last = uid;
            }
        }
        s_offset = last >= 0 ? last + 1 : 0;
        cJSON_Delete(root);
        s_skip = false;
        s_online = true;
        s_next_ms = esp_timer_get_time() / 1000LL + 300;
        return;
    }

    s_checked = true;
    if (!tg_get_updates(c->tg_token, s_offset, 0, &code, ifr_p, px)) {
        s_online = false;
        tg_log_err_throttled("getUpdates failed", code);
        s_next_ms = esp_timer_get_time() / 1000LL + 3000;
        return;
    }
    cJSON *root = cJSON_Parse(s_rxbuf);
    if (!root) {
        s_online = false;
        s_next_ms = esp_timer_get_time() / 1000LL + 3000;
        return;
    }
    cJSON *ok = cJSON_GetObjectItem(root, "ok");
    if (!cJSON_IsTrue(ok)) {
        cJSON_Delete(root);
        s_online = false;
        tg_log_err_throttled("getUpdates not ok", code);
        s_next_ms = esp_timer_get_time() / 1000LL + 3000;
        return;
    }
    s_online = true;
    cJSON *res = cJSON_GetObjectItem(root, "result");
    if (cJSON_IsArray(res)) {
        cJSON *u;
        cJSON_ArrayForEach(u, res) {
            const long long uid = (long long)cJSON_GetNumberValue(cJSON_GetObjectItem(u, "update_id"));
            if (uid < s_offset) {
                continue;
            }
            cJSON *msg = cJSON_GetObjectItem(u, "message");
            if (cJSON_IsObject(msg)) {
                tg_handle_message(c, msg, c->tg_token, ifr_p, px);
            }
            s_offset = uid + 1;
        }
    }
    cJSON_Delete(root);
    s_next_ms = esp_timer_get_time() / 1000LL + 1500;
}

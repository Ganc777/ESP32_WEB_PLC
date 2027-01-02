//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : notify.c
//--------------------------------------------------------------
// Уведомления (Telegram-бот, почта SMTP, MQTT-клиент).
//
// Концепция (по образцу проекта SNMP_UPS_ESP32_WEB):
//   * три канала, у каждого — свои поля и своя маска событий;
//   * события — те же состояния, что у блока логики «Событие» (питание USB,
//     заряд АКБ, время не установлено/устарело, перезагрузка, Wi-Fi,
//     батарея ниже 3 В, модем, GPRS, SIM готова/зарегистрирована) + температура
//     чипа (порог события и порог возврата задаются в карточках);
//   * уведомление уходит при ЛЮБОМ изменении состояния (появилось/пропало);
//   * оформление — заголовок с эмодзи события и ✅/❌, затем блок состояния
//     (10 строк, как в примере, но с данными нашей платы);
//   * в Telegram — HTML-разметка (<b>), в почту — HTML-письмо;
//   * плюс периодический отчёт (день/неделя/месяц в 12:00) и отчёт о
//     перезагрузке (через 3 с после старта) — как в примере;
//   * всё (поля, чекбоксы, интерфейс отправки, пороги) хранится в NVS.
//
// ВАЖНО: отправка идёт фоновой задачей через очередь — сетевые вызовы не
// тормозят остальные задачи (HTTP-сервер, логика, модем).
//==============================================================
#include "notify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_config.h"
#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_tls.h"
#include "esp_timer.h"
#include "eventlog.h"
#include "logic_engine.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "modem_sim800.h"
#include "net_health.h"
#include "nvs.h"
#include "power_ip5306.h"
#include "sysinfo.h"
#include "time_sync.h"
#include "wifi_net.h"
#include "tg_remote.h"
#include "em_remote.h"

static const char *TAG = "notify";

#define NVS_NS          "notify"
#define NOTIFY_QUEUE    4
#define NOTIFY_MSG_MAX  1500

/* ------------------------------------------------------------ конфигурация */
EXT_RAM_BSS_ATTR static notify_cfg_t s_cfg;
static bool s_cfg_ready;
static SemaphoreHandle_t s_lock;
EXT_RAM_BSS_ATTR static notify_status_t s_st[NOTIFY_CH_COUNT];
static volatile bool s_em_online;   /* доступность почты по последнему IMAP-опросу */
static volatile bool s_em_checked;  /* уже была хотя бы одна попытка IMAP */
/* Последняя реальная попытка MQTT (периодика, событие или тест). В отличие от
 * Telegram/почты, раньше здесь не было проверки брокера: refresh_status ставил
 * «Активен» при любом интернете и скрывал ошибку отправки. */
static volatile bool s_mq_checked;
static volatile bool s_mq_online;
EXT_RAM_BSS_ATTR static char s_mq_text[96];
static volatile bool s_proxy_test_pending;
static QueueHandle_t s_q[NOTIFY_CH_COUNT];

typedef struct {
    uint8_t ch;                 /* NOTIFY_CH_* */
    uint16_t ev;                /* NOTE_* */
    bool    test;               /* тестовое сообщение */
    uint8_t block_idx;          /* индекс блока логики «Текст в TG/EML», 0xFF — не блок */
    char    title[128];         /* заголовок события */
    char    body[NOTIFY_MSG_MAX]; /* готовое тело (10 строк) */
} nmsg_t;

static void lock(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static void copy_s(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) {
        return;
    }
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) {
        n = cap - 1;
        /* Не разрезаем многобайтовый UTF-8 символ: иначе в конце строки
         * остаётся «половинка» (0xC0..0xFF без продолжений) и Telegram
         * отклоняет сообщение как не-UTF-8. */
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    if (n) {
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

static void mq_note_result(bool ok, const char *err)
{
    lock();
    s_mq_checked = true;
    s_mq_online = ok;
    copy_s(s_mq_text, sizeof(s_mq_text), ok ? "Активен" :
           ((err && err[0]) ? err : "Нет связи с брокером"));
    s_st[NOTIFY_CH_MQ].state = ok ? 2 : 3;
    copy_s(s_st[NOTIFY_CH_MQ].text, sizeof(s_st[NOTIFY_CH_MQ].text), s_mq_text);
    unlock();
}

/* Заводские значения. Пароли и адреса пустые — их вводят в карточках. */
static void cfg_defaults(notify_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->tg_rx = 0;                      /* приём команд Telegram выключен по умолчанию */
    c->tg_link = NOTE_LINK_WIFI;
    c->tg_period = NOTE_PERIOD_NONE;
    c->tg_events = NOTE_EVENTS_ALL;      /* все события включены по умолчанию */
    c->em_link = NOTE_LINK_WIFI;
    c->em_period = NOTE_PERIOD_NONE;
    c->em_events = NOTE_EVENTS_ALL;
    c->em_port = 465;                    /* SSL (неявный TLS), как в примере */
    c->em_imap_port = 993;               /* IMAP поверх TLS */
    c->em_imap_period = 1;               /* проверка почты раз в минуту */
    c->mq_link = NOTE_LINK_WIFI;
    c->mq_events = NOTE_EVENTS_ALL;
    c->mq_port = 1883;
    c->mq_period_s = 60;                 /* статус раз в минуту (0 — только по событию) */
    copy_s(c->mq_client, sizeof(c->mq_client), "tcalldash");
    copy_s(c->mq_base, sizeof(c->mq_base), "tcalldash");
    c->temp_high = 75;                   /* порог события, °C */
    c->temp_low = 70;                    /* порог возврата, °C */
}

static void proxy_normalize(tg_proxy_cfg_t *p)
{
    if (p->mode > TG_PROXY_GPRS_ONLY) p->mode = TG_PROXY_OFF;
    if (p->type > TG_PROXY_HTTP_CONNECT) p->type = TG_PROXY_SOCKS5;
    if (p->tls > 1) p->tls = 0;
    if (p->port == 0 && p->host[0]) {
        /* Типовые порты: SOCKS5 1080/1081, HTTP CONNECT 3128/3129. */
        p->port = p->type == TG_PROXY_SOCKS5
            ? (p->tls ? 1081 : 1080) : (p->tls ? 3129 : 3128);
    }
}

static void cfg_load(void)
{
    notify_cfg_t c;
    cfg_defaults(&c);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "tg_en", &c.tg_enable);
        nvs_get_u8(h, "tg_rx", &c.tg_rx);
        nvs_get_u8(h, "tg_link", &c.tg_link);
        nvs_get_u8(h, "tg_per", &c.tg_period);
        nvs_get_u16(h, "tg_ev", &c.tg_events);
        nvs_get_u8(h, "em_en", &c.em_enable);
        nvs_get_u8(h, "em_link", &c.em_link);
        nvs_get_u8(h, "em_per", &c.em_period);
        nvs_get_u16(h, "em_ev", &c.em_events);
        nvs_get_u16(h, "em_port", &c.em_port);
        nvs_get_u8(h, "em_rx", &c.em_rx);
        nvs_get_u16(h, "em_iport", &c.em_imap_port);
        nvs_get_u8(h, "em_iper", &c.em_imap_period);
        nvs_get_u8(h, "mq_en", &c.mq_enable);
        nvs_get_u8(h, "mq_link", &c.mq_link);
        nvs_get_u16(h, "mq_ev", &c.mq_events);
        nvs_get_u16(h, "mq_per", &c.mq_period_s);
        nvs_get_u16(h, "mq_port", &c.mq_port);
        nvs_get_u8(h, "th_hi", &c.temp_high);
        nvs_get_u8(h, "th_lo", &c.temp_low);
        size_t len = sizeof(c.tg_token);
        nvs_get_str(h, "tg_tok", c.tg_token, &len);
        len = sizeof(c.tg_chat);    nvs_get_str(h, "tg_chat", c.tg_chat, &len);
        uint8_t pxmode = 0, pxen = 0;
        if (nvs_get_u8(h, "px_mode", &pxmode) == ESP_OK) {
            c.tg_proxy.mode = pxmode;
        } else if (nvs_get_u8(h, "px_en", &pxen) == ESP_OK && pxen) {
            /* Совместимость с 3.2.0: старое «да» = «оба канала». */
            c.tg_proxy.mode = TG_PROXY_BOTH;
        }
        nvs_get_u8(h, "px_type", &c.tg_proxy.type);
        nvs_get_u8(h, "px_tls", &c.tg_proxy.tls);
        nvs_get_u16(h, "px_port", &c.tg_proxy.port);
        len = sizeof(c.tg_proxy.host); nvs_get_str(h, "px_host", c.tg_proxy.host, &len);
        len = sizeof(c.tg_proxy.user); nvs_get_str(h, "px_user", c.tg_proxy.user, &len);
        len = sizeof(c.tg_proxy.pass); nvs_get_str(h, "px_pass", c.tg_proxy.pass, &len);
        len = sizeof(c.em_host);    nvs_get_str(h, "em_host", c.em_host, &len);
        len = sizeof(c.em_user);    nvs_get_str(h, "em_user", c.em_user, &len);
        len = sizeof(c.em_pass);    nvs_get_str(h, "em_pass", c.em_pass, &len);
        len = sizeof(c.em_from);    nvs_get_str(h, "em_from", c.em_from, &len);
        len = sizeof(c.em_to);      nvs_get_str(h, "em_to", c.em_to, &len);
        len = sizeof(c.em_imap_host); nvs_get_str(h, "em_imap", c.em_imap_host, &len);
        len = sizeof(c.mq_host);    nvs_get_str(h, "mq_host", c.mq_host, &len);
        len = sizeof(c.mq_user);    nvs_get_str(h, "mq_user", c.mq_user, &len);
        len = sizeof(c.mq_pass);    nvs_get_str(h, "mq_pass", c.mq_pass, &len);
        len = sizeof(c.mq_client);  nvs_get_str(h, "mq_client", c.mq_client, &len);
        len = sizeof(c.mq_base);    nvs_get_str(h, "mq_base", c.mq_base, &len);
        nvs_close(h);
    }
    /* Подстраховка от мусора в NVS: интерфейс и период — только допустимые. */
    if (c.tg_link > NOTE_LINK_GPRS) c.tg_link = NOTE_LINK_WIFI;
    if (c.tg_rx > 1) c.tg_rx = 1;
    proxy_normalize(&c.tg_proxy);
    if (c.em_link > NOTE_LINK_GPRS) c.em_link = NOTE_LINK_WIFI;
    if (c.mq_link > NOTE_LINK_GPRS) c.mq_link = NOTE_LINK_WIFI;
    if (c.tg_period > NOTE_PERIOD_MONTH) c.tg_period = NOTE_PERIOD_NONE;
    if (c.em_period > NOTE_PERIOD_MONTH) c.em_period = NOTE_PERIOD_NONE;
    if (c.temp_high < 20) c.temp_high = 20;
    if (c.temp_high > 120) c.temp_high = 120;
    if (c.temp_low >= c.temp_high) c.temp_low = c.temp_high - 1;
    if (c.em_port == 0) c.em_port = 465;
    if (c.em_imap_port == 0) c.em_imap_port = 993;
    if (c.em_imap_period == 0) c.em_imap_period = 1;
    if (c.em_imap_period > 60) c.em_imap_period = 60;
    if (c.em_imap_port == 0) c.em_imap_port = 993;
    if (c.em_imap_period == 0) c.em_imap_period = 1;
    if (c.em_imap_period > 60) c.em_imap_period = 60;
    if (c.mq_port == 0) c.mq_port = 1883;
    if (!c.mq_client[0]) copy_s(c.mq_client, sizeof(c.mq_client), "tcalldash");
    if (!c.mq_base[0]) copy_s(c.mq_base, sizeof(c.mq_base), "tcalldash");
    lock();
    s_cfg = c;
    s_cfg_ready = true;
    unlock();
    tg_proxy_status_config(&c.tg_proxy);
}

static esp_err_t cfg_save(const notify_cfg_t *c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    nvs_set_u8(h, "tg_en", c->tg_enable);
    nvs_set_u8(h, "tg_rx", c->tg_rx);
    nvs_set_u8(h, "tg_link", c->tg_link);
    nvs_set_u8(h, "tg_per", c->tg_period);
    nvs_set_u16(h, "tg_ev", c->tg_events);
    nvs_set_u8(h, "px_mode", c->tg_proxy.mode);
    nvs_set_u8(h, "px_en", c->tg_proxy.mode != TG_PROXY_OFF ? 1 : 0);
    nvs_set_u8(h, "px_type", c->tg_proxy.type);
    nvs_set_u8(h, "px_tls", c->tg_proxy.tls);
    nvs_set_u16(h, "px_port", c->tg_proxy.port);
    nvs_set_str(h, "px_host", c->tg_proxy.host);
    nvs_set_str(h, "px_user", c->tg_proxy.user);
    nvs_set_str(h, "px_pass", c->tg_proxy.pass);
    nvs_set_u8(h, "em_en", c->em_enable);
    nvs_set_u8(h, "em_link", c->em_link);
    nvs_set_u8(h, "em_per", c->em_period);
    nvs_set_u16(h, "em_ev", c->em_events);
    nvs_set_u16(h, "em_port", c->em_port);
    nvs_set_u8(h, "em_rx", c->em_rx);
    nvs_set_u16(h, "em_iport", c->em_imap_port);
    nvs_set_u8(h, "em_iper", c->em_imap_period);
    nvs_set_u8(h, "mq_en", c->mq_enable);
    nvs_set_u8(h, "mq_link", c->mq_link);
    nvs_set_u16(h, "mq_ev", c->mq_events);
    nvs_set_u16(h, "mq_per", c->mq_period_s);
    nvs_set_u16(h, "mq_port", c->mq_port);
    nvs_set_u8(h, "th_hi", c->temp_high);
    nvs_set_u8(h, "th_lo", c->temp_low);
    nvs_set_str(h, "tg_tok", c->tg_token);
    nvs_set_str(h, "tg_chat", c->tg_chat);
    nvs_set_str(h, "em_host", c->em_host);
    nvs_set_str(h, "em_user", c->em_user);
    nvs_set_str(h, "em_pass", c->em_pass);
    nvs_set_str(h, "em_from", c->em_from);
    nvs_set_str(h, "em_to", c->em_to);
    nvs_set_str(h, "em_imap", c->em_imap_host);
    nvs_set_str(h, "mq_host", c->mq_host);
    nvs_set_str(h, "mq_user", c->mq_user);
    nvs_set_str(h, "mq_pass", c->mq_pass);
    nvs_set_str(h, "mq_client", c->mq_client);
    nvs_set_str(h, "mq_base", c->mq_base);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

void notify_get_cfg(notify_cfg_t *out)
{
    if (!out) {
        return;
    }
    lock();
    *out = s_cfg;
    unlock();
}

esp_err_t notify_set_cfg(const notify_cfg_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    notify_cfg_t c = *cfg;
    /* Нормализация (защита от «кривых» значений из UI). */
    if (c.tg_link > NOTE_LINK_GPRS) c.tg_link = NOTE_LINK_WIFI;
    if (c.tg_rx > 1) c.tg_rx = 1;
    proxy_normalize(&c.tg_proxy);
    if (c.em_link > NOTE_LINK_GPRS) c.em_link = NOTE_LINK_WIFI;
    if (c.mq_link > NOTE_LINK_GPRS) c.mq_link = NOTE_LINK_WIFI;
    if (c.tg_period > NOTE_PERIOD_MONTH) c.tg_period = NOTE_PERIOD_NONE;
    if (c.em_period > NOTE_PERIOD_MONTH) c.em_period = NOTE_PERIOD_NONE;
    if (c.temp_high < 20) c.temp_high = 20;
    if (c.temp_high > 120) c.temp_high = 120;
    if (c.temp_low >= c.temp_high) c.temp_low = c.temp_high - 1;
    if (c.em_port == 0) c.em_port = 465;
    if (c.mq_port == 0) c.mq_port = 1883;
    const esp_err_t err = cfg_save(&c);
    if (err != ESP_OK) {
        return err;
    }
    lock();
    s_cfg = c;
    /* Новая конфигурация — снимаем «залипшую» ошибку отправки: статус канала
     * пересчитается из новых настроек (refresh_status в фоновой задаче). */
    for (uint8_t ch = 0; ch < NOTIFY_CH_COUNT; ch++) {
        if (s_st[ch].state == 3) {
            s_st[ch].state = 0;
            copy_s(s_st[ch].text, sizeof(s_st[ch].text), "Проверка");
        }
    }
    unlock();
    tg_proxy_status_config(&c.tg_proxy);
    s_em_checked = false;
    return ESP_OK;
}

void notify_factory_reset(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    lock();
    cfg_defaults(&s_cfg);
    unlock();
    tg_proxy_status_config(&s_cfg.tg_proxy);
}

/* --------------------------------------------------------------- статусы */
static void set_status(uint8_t ch, uint8_t state, const char *text)
{
    if (ch >= NOTIFY_CH_COUNT) {
        return;
    }
    lock();
    s_st[ch].state = state;
    if (text) {
        copy_s(s_st[ch].text, sizeof(s_st[ch].text), text);
    }
    unlock();
}

/* Заполняет статусы по конфигурации и РЕАЛЬНОЙ доступности серверов:
 * нет интернета / сервер не отвечает -> красный чип, даже если отправок
 * ещё не было. Зелёный означает, что канал включён/настроен и проверка
 * соединения прошла (или ещё ни разу не проваливалась). */
static void refresh_status(void)
{
    notify_cfg_t c;
    lock();
    c = s_cfg;
    unlock();
    for (uint8_t ch = 0; ch < NOTIFY_CH_COUNT; ch++) {
        bool en = ch == NOTIFY_CH_TG ? c.tg_enable : (ch == NOTIFY_CH_EM ? c.em_enable : c.mq_enable);
        bool set = false;
        if (ch == NOTIFY_CH_TG) {
            set = c.tg_token[0] && c.tg_chat[0];
        } else if (ch == NOTIFY_CH_EM) {
            set = c.em_host[0] && c.em_user[0] && c.em_pass[0] && c.em_to[0];
        } else {
            set = c.mq_host[0];
        }
        if (!en) {
            set_status(ch, 0, "Отключён");
        } else if (!set) {
            set_status(ch, 1, "Не настроен");
        } else if (net_health_active() == NET_HEALTH_NONE) {
            set_status(ch, 3, "Нет доступа в интернет");
        } else if (ch == NOTIFY_CH_TG) {
            if (c.tg_rx && tg_remote_checked() &&
                (!tg_remote_online() || tg_remote_last_ok_age_s() > 120)) {
                const bool use_ppp = net_health_active() == NET_HEALTH_PPP;
                const bool proxy_active = c.tg_proxy.mode != TG_PROXY_OFF &&
                                          c.tg_proxy.host[0] && c.tg_proxy.port &&
                                          tg_proxy_applies(&c.tg_proxy, use_ppp);
                if (proxy_active) {
                    set_status(ch, 3, "Сервер Telegram недоступен");
                } else {
                    /* Интернет есть, но прямое подключение к Telegram не проходит.
                     * Это типичный признак сетевой блокировки — показываем
                     * жёлтое предупреждение (state1), а не красную ошибку. */
                    set_status(ch, 1, "Блокировка? Включите прокси");
                }
            } else {
                set_status(ch, 2, "Активен");
            }
        } else if (ch == NOTIFY_CH_EM) {
            if (s_em_checked && !s_em_online) {
                set_status(ch, 3, "IMAP-сервер недоступен");
            } else {
                set_status(ch, 2, "Активен");
            }
        } else if (ch == NOTIFY_CH_MQ) {
            bool checked, online;
            char text[96];
            lock();
            checked = s_mq_checked;
            online = s_mq_online;
            copy_s(text, sizeof(text), s_mq_text);
            unlock();
            if (checked && !online) {
                set_status(ch, 3, text[0] ? text : "Нет связи с брокером");
            } else {
                set_status(ch, 2, "Активен");
            }
        } else {
            set_status(ch, 2, "Активен");
        }
    }
}

bool notify_em_online(void)
{
    return s_em_online;
}

void notify_get_status(notify_status_t out[NOTIFY_CH_COUNT])
{
    if (!out) {
        return;
    }
    lock();
    for (int i = 0; i < NOTIFY_CH_COUNT; i++) {
        out[i] = s_st[i];
    }
    unlock();
}

static void json_esc(const char *src, char *dst, size_t cap);

void notify_status_json(char *out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    notify_status_t st[NOTIFY_CH_COUNT];
    notify_get_status(st);
    tg_proxy_state_t px;
    tg_proxy_get_state(&px);
    char pxt[240];
    json_esc(px.text, pxt, sizeof(pxt));
    notify_cfg_t nc;
    lock();
    nc = s_cfg;
    unlock();
    unsigned imap_state = 0;
    const char *imap_text = "Отключён";
    if (nc.em_rx) {
        if (!nc.em_imap_host[0] || !nc.em_user[0] || !nc.em_pass[0]) {
            imap_state = 1;
            imap_text = "Не настроен";
        } else if (net_health_active() == NET_HEALTH_NONE) {
            imap_state = 3;
            imap_text = "Нет доступа в интернет";
        } else if (!em_remote_checked()) {
            imap_state = 1;
            imap_text = "Ожидание проверки";
        } else if (em_remote_online()) {
            imap_state = 2;
            imap_text = "Активен";
        } else {
            imap_state = 3;
            const char *e = em_remote_error();
            imap_text = (e && e[0]) ? e : "Нет связи с IMAP";
        }
    }
    char imt[320];
    json_esc(imap_text, imt, sizeof(imt));
    em_remote_diag_t ed;
    em_remote_get_diag(&ed);
    tg_remote_diag_t td;
    tg_remote_get_diag(&td);
    uint32_t tg_stage_age = 0;
    const uint8_t tg_stage = tg_proxy_last_stage(&tg_stage_age);
    snprintf(out, cap,
             "\"tg\":{\"state\":%u,\"text\":\"%s\",\"sent\":%lu},"
             "\"em\":{\"state\":%u,\"text\":\"%s\",\"sent\":%lu},"
             "\"mq\":{\"state\":%u,\"text\":\"%s\",\"sent\":%lu},"
             "\"proxy\":{\"state\":%u,\"text\":\"%s\",\"ok\":%lu,\"fail\":%lu,\"ms\":%lu},"
             "\"imap\":{\"enabled\":%u,\"state\":%u,\"text\":\"%s\","
             "\"uidvalid\":%lu,\"lastUid\":%lu,\"uidnext\":%lu,"
             "\"polls\":%lu,\"okPolls\":%lu,\"newUids\":%lu,"
             "\"lastNew\":%lu,\"skip\":%u},"
             "\"tgDiag\":{\"stage\":%u,\"stageAge\":%lu,\"okAge\":%lu,"
             "\"pollAge\":%lu,\"http\":%d}",
             (unsigned)st[0].state, st[0].text, (unsigned long)st[0].sent,
             (unsigned)st[1].state, st[1].text, (unsigned long)st[1].sent,
             (unsigned)st[2].state, st[2].text, (unsigned long)st[2].sent,
             (unsigned)px.state, pxt, (unsigned long)px.ok,
             (unsigned long)px.fail, (unsigned long)px.ms,
             (unsigned)(nc.em_rx ? 1 : 0), imap_state, imt,
             (unsigned long)ed.uidvalidity, (unsigned long)ed.last_uid,
             (unsigned long)ed.uidnext, (unsigned long)ed.polls,
             (unsigned long)ed.ok_polls, (unsigned long)ed.new_uids,
             (unsigned long)ed.last_new, (unsigned)(ed.skip ? 1 : 0),
             (unsigned)tg_stage, (unsigned long)tg_stage_age,
             (unsigned long)td.last_ok_age_s,
             (unsigned long)td.last_poll_age_s, td.last_http);
}

/* ------------------------------------------------------- состояния событий */
typedef struct {
    uint8_t usb, charge, time_valid, time_stale, wifi, batt_low;
    uint8_t modem, gprs, sim_ready, sim_reg, temp;
} ev_states_t;

static ev_states_t s_prev;
static bool s_prev_init;
static bool s_temp_on;            /* температура «выше порога» (с гистерезисом) */
static uint64_t s_boot_ms;        /* время старта (для усадки/перезагрузки) */
/* По биту на канал: отчёт о перезагрузке считается отправленным только после
 * успешной постановки в очередь. Раньше один bool ставился до enqueue_msg(),
 * и при полной очереди отчёт терялся навсегда. */
static uint8_t s_boot_sent_mask;
/* Троттлинг предупреждения о переполнении очереди уведомлений. */
static int64_t s_enq_fail_log_ms[NOTIFY_CH_COUNT];

/* Температура чипа: состояние «выше порога» с гистерезисом (порог возврата). */
static bool temp_state(bool valid, float t)
{
    if (!valid) {
        return s_temp_on;
    }
    notify_cfg_t c;
    lock();
    const uint8_t hi = s_cfg.temp_high, lo = s_cfg.temp_low;
    unlock();
    if (!s_temp_on && t >= (float)hi) {
        s_temp_on = true;
    } else if (s_temp_on && t <= (float)lo) {
        s_temp_on = false;
    }
    return s_temp_on;
}

static void read_states(ev_states_t *s)
{
    memset(s, 0, sizeof(*s));
    const int usb = ip5306_usb_present();
    s->usb = (usb == 1);
    const int r70 = ip5306_read_reg(0x70);
    s->charge = r70 >= 0 && (((r70 >> 3) & 1) == 1);
    time_state_t t;
    time_get_state(&t);
    s->time_valid = t.valid;
    s->time_stale = t.stale;
    wifi_stats_t w;
    wifi_get_stats(&w);
    s->wifi = w.connected;
    uint16_t mv = 0;
    uint8_t pc = 0;
    bool v = false;
    telemetry_battery(&mv, &pc, &v);
    s->batt_low = v && mv < 3000;
    s->modem = modem_is_powered();
    s->gprs = modem_is_gprs_connected();
    s->sim_ready = modem_is_sim_ready();
    s->sim_reg = modem_is_sim_registered();
    sys_info_t info;
    telemetry_get(&info);
    s->temp = temp_state(info.temp_valid, info.temp_cpu);
}

/* --------------------------------------------------- текст блока состояния */
static void build_status_block(char *out, size_t cap)
{
    uint16_t mv = 0;
    uint8_t pct = 0;
    bool bv = false;
    telemetry_battery(&mv, &pct, &bv);
    wifi_stats_t w;
    wifi_get_stats(&w);
    time_state_t t;
    time_get_state(&t);
    sys_info_t info;
    telemetry_get(&info);
    const uint32_t up = (uint32_t)(esp_timer_get_time() / 1000000LL);

    char wifi[64];
    if (w.connected) {
        snprintf(wifi, sizeof(wifi), "%s (%d dBm)", w.ssid[0] ? w.ssid : "Wi-Fi", (int)w.rssi);
    } else {
        copy_s(wifi, sizeof(wifi), "нет связи");
    }
    char tm[64];
    if (!t.valid) {
        copy_s(tm, sizeof(tm), "не установлено");
    } else if (t.stale) {
        copy_s(tm, sizeof(tm), "не синхронизировано");
    } else {
        copy_s(tm, sizeof(tm), "синхронизировано");
    }
    char batt[40];
    if (bv) {
        snprintf(batt, sizeof(batt), "%u.%02u В (%u%%)", (unsigned)(mv / 1000), (unsigned)((mv % 1000) / 10), (unsigned)pct);
    } else {
        copy_s(batt, sizeof(batt), "—");
    }
    char mstat[96];
    const bool mp = modem_is_powered();
    copy_s(mstat, sizeof(mstat), mp ? "включён" : "выключен");
    if (mp && modem_is_sim_ready()) {
        strncat(mstat, ", SIM готова", sizeof(mstat) - strlen(mstat) - 1);
    }
    if (mp && modem_is_sim_registered()) {
        strncat(mstat, ", сеть есть", sizeof(mstat) - strlen(mstat) - 1);
    }
    if (mp && modem_is_gprs_connected()) {
        strncat(mstat, ", GPRS", sizeof(mstat) - strlen(mstat) - 1);
    }

    char tline[64];
    if (info.temp_valid) {
        snprintf(tline, sizeof(tline), "%.1f °C", (double)info.temp_cpu);
    } else {
        copy_s(tline, sizeof(tline), "—");
    }
    char usbl[16], chgl[16];
    const int ub = ip5306_usb_present();
    copy_s(usbl, sizeof(usbl), ub == 1 ? "вкл" : (ub == 0 ? "выкл" : "—"));
    const int r70 = ip5306_read_reg(0x70);
    copy_s(chgl, sizeof(chgl), (r70 >= 0 && (((r70 >> 3) & 1) == 1)) ? "идёт" : "нет");

    snprintf(out, cap,
             "🔋 Батарея: %s\n"
             "🔌 USB: %s\n"
             "⚡️ Заряд АКБ: %s\n"
             "📶 Wi-Fi: %s\n"
             "☎️ Модем: %s\n"
             "🕐 Время: %s\n"
             "🌡️ Температура чипа: %s\n"
             "⏱ Uptime: %ud %02u:%02u:%02u\n"
             "🌐 IP: %s\n"
             "📦 Версия: %s",
             batt, usbl, chgl, wifi, mstat, tm, tline,
             (unsigned)(up / 86400), (unsigned)((up / 3600) % 24),
             (unsigned)((up / 60) % 60), (unsigned)(up % 60),
             w.ip[0] ? w.ip : "—",
             CFG_FW_VERSION);
}

/* ------------------------------------------------------------- отправка --- */
/* Простейший base64 (нужен для SMTP AUTH PLAIN и темы письма). */
static size_t b64_encode(const uint8_t *in, size_t len, char *out, size_t cap)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    size_t i = 0;
    while (i + 3 <= len && o + 5 < cap) {
        const uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = tbl[(v >> 6) & 63];
        out[o++] = tbl[v & 63];
        i += 3;
    }
    const size_t rem = len - i;
    if (rem == 1 && o + 5 < cap) {
        const uint32_t v = (uint32_t)in[i] << 16;
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = '=';
        out[o++] = '=';
    } else if (rem == 2 && o + 5 < cap) {
        const uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8);
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = tbl[(v >> 6) & 63];
        out[o++] = '=';
    }
    if (o < cap) {
        out[o] = '\0';
    }
    return o;
}

/* Буфер ответа HTTP (тело читается в обработчике событий: esp_http_client_perform
 * сам вычитывает тело, и esp_http_client_read после него уже ничего не вернёт). */
typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} tg_resp_t;

static esp_err_t tg_http_ev(esp_http_client_event_t *ev)
{
    if (ev->event_id == HTTP_EVENT_ON_DATA && ev->data && ev->data_len > 0) {
        tg_resp_t *r = (tg_resp_t *)ev->user_data;
        if (r && r->len + 1 < r->cap) {
            size_t n = (size_t)ev->data_len;
            if (n > r->cap - 1 - r->len) {
                n = r->cap - 1 - r->len;
            }
            memcpy(r->buf + r->len, ev->data, n);
            r->len += n;
            r->buf[r->len] = '\0';
        }
    }
    return ESP_OK;
}

/* Экранирование строки для ручной сборки JSON (кавычки, слэши, переводы
 * строк и управляющие символы); остальные байты (UTF-8, эмодзи) как есть. */
static void json_esc(const char *src, char *dst, size_t cap)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && o + 7 < cap; p++) {
        const unsigned char c = *p;
        if (c == '"' || c == '\\') {
            dst[o++] = '\\';
            dst[o++] = (char)c;
        } else if (c == '\n') {
            dst[o++] = '\\';
            dst[o++] = 'n';
        } else if (c == '\r') {
            dst[o++] = '\\';
            dst[o++] = 'r';
        } else if (c == '\t') {
            dst[o++] = '\\';
            dst[o++] = 't';
        } else if (c < 0x20) {
            o += (size_t)snprintf(dst + o, cap - o, "\\u%04x", c);
        } else {
            dst[o++] = (char)c;
        }
    }
    dst[o] = '\0';
}

/* --- Telegram: Bot API HTTPS POST. С прокси — через SOCKS5/HTTP CONNECT,
 * без прокси — прежний esp_http_client (Wi-Fi или if_name PPP). */
static bool tg_http(const notify_cfg_t *c, const char *text, char *err, size_t cap,
                    const struct ifreq *ifr)
{
    const char *token = c->tg_token;
    const char *chat = c->tg_chat;
    if (!token[0] || !chat[0]) {
        snprintf(err, cap, "не заданы токен/chat id");
        return false;
    }
    char url[256];
    snprintf(url, sizeof(url), "https://api.telegram.org/bot%s/sendMessage", token);
    /* JSON собираем вручную: cJSON с длинным UTF-8 текстом давал битое тело
     * (Telegram отвечал «strings must be encoded in UTF-8»). */
    EXT_RAM_BSS_ATTR static char esc[NOTIFY_MSG_MAX * 2 + 256];
    char esc_chat[80];
    json_esc(chat, esc_chat, sizeof(esc_chat));
    json_esc(text, esc, sizeof(esc));
    EXT_RAM_BSS_ATTR static char jbuf[NOTIFY_MSG_MAX * 2 + 512];
    const int jn = snprintf(jbuf, sizeof(jbuf),
                            "{\"chat_id\":\"%s\",\"text\":\"%s\"}", esc_chat, esc);
    if (jn <= 0 || (size_t)jn >= sizeof(jbuf)) {
        snprintf(err, cap, "текст не поместился в JSON");
        return false;
    }
    if (tg_proxy_applies(&c->tg_proxy, ifr != NULL)) {
        char path[256];
        const int pn = snprintf(path, sizeof(path), "/bot%s/sendMessage", token);
        if (pn <= 0 || (size_t)pn >= sizeof(path)) {
            snprintf(err, cap, "URL не поместился");
            return false;
        }
        char rbuf[320] = "";
        char perr[96] = "";
        size_t rlen = 0;
        const int code = tg_https_request(&c->tg_proxy, ifr, path, true, jbuf, 20000,
                                          rbuf, sizeof(rbuf), &rlen, perr, sizeof(perr));
        if (code < 0) {
            snprintf(err, cap, "прокси/TLS: %.70s", perr[0] ? perr : "ошибка");
            return false;
        }
        if (code != 200) {
            char desc[64] = "";
            const char *d = strstr(rbuf, "\"description\":\"");
            if (d) {
                d += 15;
                size_t k = 0;
                while (d[k] && d[k] != '"' && k + 1 < sizeof(desc)) {
                    desc[k] = d[k];
                    k++;
                }
                desc[k] = '\0';
            }
            if (desc[0]) {
                snprintf(err, cap, "Telegram HTTP %d: %s", code, desc);
            } else {
                snprintf(err, cap, "Telegram ответил HTTP %d", code);
            }
            return false;
        }
        return true;
    }
    char *body = jbuf;
    char rbuf[320] = "";
    tg_resp_t rb = { rbuf, sizeof(rbuf), 0 };
    esp_http_client_config_t hc = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 8000,
        .skip_cert_common_name_check = true,
        .buffer_size = 512,
        .buffer_size_tx = 1024,
        .event_handler = tg_http_ev,
        .user_data = &rb,
        .if_name = (struct ifreq *)ifr,
    };
    esp_http_client_handle_t h = esp_http_client_init(&hc);
    if (!h) {
        snprintf(err, cap, "HTTP-клиент не создан");
        return false;
    }
    esp_http_client_set_header(h, "Content-Type", "application/json");
    esp_http_client_set_post_field(h, body, (int)strlen(body));
    const esp_err_t e = esp_http_client_perform(h);
    const int code = esp_http_client_get_status_code(h);
    esp_http_client_cleanup(h);
    if (e != ESP_OK) {
        snprintf(err, cap, "сеть/TLS: %s", esp_err_to_name(e));
        return false;
    }
    if (code != 200) {
        char desc[64] = "";
        const char *d = strstr(rbuf, "\"description\":\"");
        if (d) {
            d += 15;
            size_t k = 0;
            while (d[k] && d[k] != '"' && k + 1 < sizeof(desc)) {
                desc[k] = d[k];
                k++;
            }
            desc[k] = '\0';
        }
        if (desc[0]) {
            snprintf(err, cap, "Telegram HTTP %d: %s", code, desc);
        } else {
            snprintf(err, cap, "Telegram ответил HTTP %d", code);
        }
        return false;
    }
    return true;
}

/* --- Почта через Wi-Fi: SMTP поверх TLS (неявный TLS, порт 465). */
static int smtp_line(esp_tls_t *tls, char *line, size_t cap, uint32_t timeout_ms)
{
    size_t used = 0;
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    char c;
    while (esp_timer_get_time() < deadline) {
        const int r = esp_tls_conn_read(tls, &c, 1);
        if (r <= 0) {
            if (r == 0) {
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            break;
        }
        if (used + 1 < cap) {
            line[used++] = c;
        }
        if (c == '\n') {
            break;
        }
    }
    line[used] = '\0';
    return used > 0 ? 1 : 0;
}

static bool smtp_cmd(esp_tls_t *tls, const char *cmd, const char *expect, char *err, size_t cap)
{
    if (cmd) {
        char buf[320];
        const int n = snprintf(buf, sizeof(buf), "%s\r\n", cmd);
        if (n > 0 && esp_tls_conn_write(tls, buf, (size_t)n) != n) {
            snprintf(err, cap, "SMTP: запись не удалась");
            return false;
        }
    }
    char line[300];
    for (int i = 0; i < 8; i++) {
        line[0] = '\0';
        if (!smtp_line(tls, line, sizeof(line), 12000)) {
            snprintf(err, cap, "SMTP: нет ответа");
            return false;
        }
        if (expect && strncmp(line, expect, strlen(expect)) == 0) {
            return true;
        }
        /* многострочный ответ: «250-...» → продолжаем, «250 ...» — последняя */
        if (line[0] == expect[0] && line[1] == expect[1] && line[2] == expect[2] && line[3] == ' ') {
            return true;
        }
    }
    snprintf(err, cap, "SMTP: неожиданный ответ");
    return false;
}

static bool em_smtp(const notify_cfg_t *c, const char *subject, const char *html, char *err, size_t cap,
                    const struct ifreq *ifr)
{
    if (!c->em_host[0] || !c->em_user[0] || !c->em_pass[0] || !c->em_to[0]) {
        snprintf(err, cap, "не заданы SMTP-поля");
        return false;
    }
    esp_tls_cfg_t tc = { 0 };
    tc.skip_common_name = true;
    tc.timeout_ms = 12000;
    tc.if_name = (struct ifreq *)ifr;
    esp_tls_t *tls = esp_tls_init();
    if (!tls) {
        snprintf(err, cap, "нет памяти (TLS)");
        return false;
    }
    if (esp_tls_conn_new_sync(c->em_host, (int)strlen(c->em_host), c->em_port, &tc, tls) != 1) {
        esp_tls_conn_destroy(tls);
        snprintf(err, cap, "TLS-соединение не установлено");
        return false;
    }
    bool ok = false;
    char line[300];
    if (!smtp_line(tls, line, sizeof(line), 12000) || strncmp(line, "220", 3) != 0) {
        snprintf(err, cap, "SMTP: нет приветствия");
        goto out;
    }
    if (!smtp_cmd(tls, "EHLO tcalldash", "250", err, cap)) {
        goto out;
    }
    /* AUTH PLAIN: base64(0 + пользователь + 0 + пароль) */
    {
        uint8_t raw[200];
        const size_t ul = strlen(c->em_user), pl = strlen(c->em_pass);
        if (1 + ul + 1 + pl >= sizeof(raw)) {
            snprintf(err, cap, "SMTP: слишком длинный логин");
            goto out;
        }
        raw[0] = 0;
        memcpy(raw + 1, c->em_user, ul);
        raw[1 + ul] = 0;
        memcpy(raw + 2 + ul, c->em_pass, pl);
        char b64[320];
        b64_encode(raw, 2 + ul + pl, b64, sizeof(b64));
        char cmd[400];
        snprintf(cmd, sizeof(cmd), "AUTH PLAIN %s", b64);
        if (!smtp_cmd(tls, cmd, "235", err, cap)) {
            goto out;
        }
    }
    {
        char cmd[300];
        snprintf(cmd, sizeof(cmd), "MAIL FROM:<%s>", c->em_from[0] ? c->em_from : c->em_user);
        if (!smtp_cmd(tls, cmd, "250", err, cap)) {
            goto out;
        }
        snprintf(cmd, sizeof(cmd), "RCPT TO:<%s>", c->em_to);
        if (!smtp_cmd(tls, cmd, "250", err, cap)) {
            goto out;
        }
        if (!smtp_cmd(tls, "DATA", "354", err, cap)) {
            goto out;
        }
    }
    {
        /* Письмо: заголовки + HTML-тело (UTF-8); тема в base64 (RFC 2047).
         * Тело — 10 строк состояния, как в примере: каждая строка отдельным
         * <div> (в HTML обычные переводы строк не видны и всё слипалось в одну
         * строку). HTML-спецсимволы экранируем. */
        char sb[256] = "";
        b64_encode((const uint8_t *)subject, strlen(subject), sb, sizeof(sb));
        EXT_RAM_BSS_ATTR static char hbody[NOTIFY_MSG_MAX * 2];
        size_t hb = 0;
        hbody[hb++] = '<';
        hbody[hb++] = 'd';
        hbody[hb++] = 'i';
        hbody[hb++] = 'v';
        hbody[hb++] = '>';
        for (const char *p = html; *p && hb + 12 < sizeof(hbody); p++) {
            const unsigned char ch = (unsigned char)*p;
            if (ch == '\n') {
                memcpy(hbody + hb, "</div><div>", 11);
                hb += 11;
            } else if (ch == '&') {
                memcpy(hbody + hb, "&amp;", 5);
                hb += 5;
            } else if (ch == '<') {
                memcpy(hbody + hb, "&lt;", 4);
                hb += 4;
            } else if (ch == '>') {
                memcpy(hbody + hb, "&gt;", 4);
                hb += 4;
            } else if (ch != '\r') {
                hbody[hb++] = (char)ch;
            }
        }
        memcpy(hbody + hb, "</div>", 7);
        hb += 6;
        hbody[hb] = '\0';
        EXT_RAM_BSS_ATTR static char msg[NOTIFY_MSG_MAX * 2 + 420];
        const int n = snprintf(msg, sizeof(msg),
                         "From: <%s>\r\nTo: <%s>\r\nSubject: =?UTF-8?B?%s?=\r\n"
                         "MIME-Version: 1.0\r\nContent-Type: text/html; charset=UTF-8\r\n"
                         "Content-Transfer-Encoding: 8bit\r\n\r\n%s\r\n.\r\n",
                         c->em_from[0] ? c->em_from : c->em_user, c->em_to, sb, hbody);
        if (n <= 0 || (size_t)n >= sizeof(msg)) {
            snprintf(err, cap, "SMTP: письмо не собрано");
            goto out;
        }
        if (esp_tls_conn_write(tls, msg, (size_t)strlen(msg)) != (int)strlen(msg)) {
            snprintf(err, cap, "SMTP: тело не отправлено");
            goto out;
        }
        if (!smtp_cmd(tls, NULL, "250", err, cap)) {
            goto out;
        }
        ok = true;
    }
out:
    esp_tls_conn_destroy(tls);
    return ok;
}

/* --- MQTT через Wi-Fi: минимальный MQTT 3.1.1 по TCP (подключение → публикация → отключение). */
static void mq_str(uint8_t *b, size_t *pos, size_t cap, const char *s)
{
    const size_t n = s ? strlen(s) : 0;
    if (*pos + 2 + n > cap) {
        return;
    }
    b[(*pos)++] = (uint8_t)(n >> 8);
    b[(*pos)++] = (uint8_t)(n & 0xFF);
    if (n) {
        memcpy(b + *pos, s, n);
        *pos += n;
    }
}

static size_t mq_remaining(uint8_t *b, size_t pos, size_t len)
{
    do {
        uint8_t x = (uint8_t)(len % 128);
        len /= 128;
        if (len > 0) {
            x |= 0x80;
        }
        b[pos++] = x;
    } while (len > 0);
    return pos;
}

static bool mq_tcp(const notify_cfg_t *c, const char *topic, const char *payload, bool retain,
                   const struct ifreq *ifr, char *err, size_t cap)
{
    if (!c->mq_host[0]) {
        snprintf(err, cap, "не задан брокер");
        return false;
    }
    char host[72];
    copy_s(host, sizeof(host), c->mq_host);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(c->mq_port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        struct hostent *he = gethostbyname(host);
        if (!he || !he->h_addr_list[0]) {
            snprintf(err, cap, "брокер не найден");
            return false;
        }
        memcpy(&sa.sin_addr, he->h_addr_list[0], sizeof(sa.sin_addr));
    }
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        snprintf(err, cap, "сокет не создан");
        return false;
    }
    if (ifr) {
        if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, ifr, sizeof(*ifr)) != 0) {
            close(fd);
            snprintf(err, cap, "MQTT: не удалось привязать сокет к PPP");
            return false;
        }
    }
    struct timeval tv = { .tv_sec = 6, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        snprintf(err, cap, "нет связи с брокером");
        return false;
    }

    uint8_t buf[512];
    size_t p = 0;
    uint8_t flags = 0x02;   /* чистая сессия */
    const bool has_user = c->mq_user[0] != '\0';
    const bool has_pass = c->mq_pass[0] != '\0';
    if (has_user) flags |= 0x80;
    if (has_pass) flags |= 0x40;
    /* LWT: <base>/availability = offline (retain) — как в примере. */
    char wt[80], wm[16];
    snprintf(wt, sizeof(wt), "%s/availability", c->mq_base);
    copy_s(wm, sizeof(wm), "offline");
    flags |= 0x04 | 0x20;
    buf[p++] = 0x10;         /* CONNECT */
    const size_t rh = p;
    p += 4;                  /* резерв под оставшуюся длину (remaining length, 1–4 байта) */
    /* Переменный заголовок MQTT. */
    buf[p++] = 0; buf[p++] = 4;
    memcpy(buf + p, "MQTT", 4); p += 4;
    buf[p++] = 4;            /* уровень протокола 4 (3.1.1) */
    buf[p++] = flags;
    buf[p++] = 0; buf[p++] = 60;   /* время удержания соединения (keepalive) — 60 с */
    mq_str(buf, &p, sizeof(buf), c->mq_client[0] ? c->mq_client : "tcalldash");
    mq_str(buf, &p, sizeof(buf), wt);
    mq_str(buf, &p, sizeof(buf), wm);
    if (has_user) mq_str(buf, &p, sizeof(buf), c->mq_user);
    if (has_pass) mq_str(buf, &p, sizeof(buf), c->mq_pass);
    /* Длина CONNECT: оставшаяся длина (remaining length) — переменная (1–4 байта, MQTT 3.1.1). */
    size_t ctotal;
    {
        const size_t rest = p - (rh + 4);
        uint8_t rl[4];
        size_t rn = 0, x = rest;
        do {
            uint8_t b = (uint8_t)(x % 128);
            x /= 128;
            if (x > 0) b |= 0x80;
            rl[rn++] = b;
        } while (x > 0);
        memmove(buf + rh + rn, buf + rh + 4, rest);
        memcpy(buf + rh, rl, rn);
        ctotal = p - 4 + rn;
    }
    if (send(fd, buf, (int)ctotal, 0) != (int)ctotal) {
        close(fd);
        snprintf(err, cap, "MQTT: CONNECT не отправлен");
        return false;
    }
    uint8_t rx[8];
    if (recv(fd, rx, sizeof(rx), 0) < 4 || rx[0] != 0x20 || rx[3] != 0) {
        close(fd);
        snprintf(err, cap, "MQTT: брокер не ответил CONNACK");
        return false;
    }
    /* PUBLISH: тема (topic) + полезная нагрузка (payload). Остаточная длина MQTT — переменная (1–4 байта):
     * сообщение состояния (~400 байт) в один байт не влезает. */
    {
        uint8_t pb[600];
        size_t q = 0;
        pb[q++] = (uint8_t)(0x30 | (retain ? 0x01 : 0x00));
        const size_t rh2 = q;
        q += 4;                 /* резерв под оставшуюся длину */
        const size_t pl = payload ? strlen(payload) : 0;
        mq_str(pb, &q, sizeof(pb), topic);
        if (q + pl + 1 > sizeof(pb)) {
            close(fd);
            snprintf(err, cap, "MQTT: сообщение велико");
            return false;
        }
        memcpy(pb + q, payload ? payload : "", pl);
        q += pl;
        const size_t rest = q - (rh2 + 4);
        uint8_t rl[4];
        size_t rn = 0, x = rest;
        do {
            uint8_t b = (uint8_t)(x % 128);
            x /= 128;
            if (x > 0) b |= 0x80;
            rl[rn++] = b;
        } while (x > 0);
        memmove(pb + rh2 + rn, pb + rh2 + 4, rest);
        memcpy(pb + rh2, rl, rn);
        const size_t total = q - 4 + rn;
        if (send(fd, pb, (int)total, 0) != (int)total) {
            close(fd);
            snprintf(err, cap, "MQTT: PUBLISH не отправлен");
            return false;
        }
    }
    /* DISCONNECT (чистое закрытие — LWT не срабатывает). */
    {
        const uint8_t disc[2] = { 0xE0, 0x00 };
        send(fd, disc, 2, 0);
    }
    close(fd);
    return true;
}

/* --- Telegram через GPRS (HTTP-стек SIM800L) — резерв при отказе Wi-Fi. */
static bool tg_gprs(const char *token, const char *chat, const char *text, char *err, size_t cap)
{
    (void)token;
    (void)chat;
    (void)text;
    snprintf(err, cap, "GPRS-резерв для Telegram ещё не готов");
    return false;
}

static bool notify_ppp_ifreq(struct ifreq *ifr)
{
    if (!ifr) {
        return false;
    }
    memset(ifr, 0, sizeof(*ifr));
    char name[16];
    if (!modem_ppp_get_ifname(name, sizeof(name))) {
        return false;
    }
    strncpy(ifr->ifr_name, name, sizeof(ifr->ifr_name) - 1);
    ifr->ifr_name[sizeof(ifr->ifr_name) - 1] = '\0';
    return true;
}
/* --- Общий отправщик: канал выбирает net_health по реальной доступности
 * интернета (Wi-Fi приоритетнее, PPP — резерв), а не по факту ассоциации. */
static bool chan_send(uint8_t ch, const notify_cfg_t *c, const char *subject, const char *html, char *err, size_t cap)
{
    /* В Telegram — заголовок события и блок состояния (в почту заголовок
     * уходит темой письма, а тело — HTML-строками). */
    EXT_RAM_BSS_ATTR static char full[NOTIFY_MSG_MAX + 256];
    if (ch == NOTIFY_CH_TG) {
        snprintf(full, sizeof(full), "%s\n\n%s", subject, html);
    }
    struct ifreq ifr;
    const struct ifreq *ifr_p = NULL;
    const net_health_primary_t route = net_health_active();
    if (route == NET_HEALTH_PPP) {
        if (!notify_ppp_ifreq(&ifr)) {
            snprintf(err, cap, "Нет Wi-Fi, GPRS (PPP) не поднят");
            return false;
        }
        ifr_p = &ifr;
    } else if (route != NET_HEALTH_WIFI) {
        snprintf(err, cap, "Нет доступа в интернет");
        return false;
    }
    if (ch == NOTIFY_CH_TG) {
        return tg_http(c, full, err, cap, ifr_p);
    }
    if (ch == NOTIFY_CH_EM) {
        return em_smtp(c, subject, html, err, cap, ifr_p);
    }
    {
        const bool ok = mq_tcp(c, c->mq_base[0] ? c->mq_base : "tcalldash",
                               html, true, ifr_p, err, cap);
        mq_note_result(ok, err);
        return ok;
    }
}
/* ------------------------------------------------------------- обработчик */
static void notify_send_one(uint8_t ch, const char *subject, const char *html, bool test)
{
    notify_cfg_t c;
    lock();
    c = s_cfg;
    unlock();
    char err[96] = "";
    const bool ok = chan_send(ch, &c, subject, html, err, sizeof(err));
    lock();
    if (ok) {
        s_st[ch].sent++;
        s_st[ch].state = 2;
        copy_s(s_st[ch].text, sizeof(s_st[ch].text), "Активен");
    } else {
        s_st[ch].state = 3;
        copy_s(s_st[ch].text, sizeof(s_st[ch].text), err[0] ? err : "ошибка отправки");
    }
    unlock();
    if (test) {
        /* Для теста статус после ответа не затираем сообщением «Активен» сразу. */
    }
    ESP_LOGI(TAG, "ch=%u %s: %s", (unsigned)ch, ok ? "OK" : "FAIL", ok ? "" : err);
    if (!ok) {
        eventlog_add(EVT_ERROR, "уведомления", "notify", err, (int16_t)ch);
    }
}

/* Отправка текста из логического блока «Текст в TG/EML» (выполняется в
 * фоновой задаче): флаг «Отправка включена» не проверяется — блок отправляет
 * всегда; если обязательные поля канала пусты — возвращаем «не настроен».
 * Результат: NOTIFY_RES_*. */
static uint8_t notify_block_send(uint8_t ch, const char *text)
{
    if (ch != NOTIFY_CH_TG && ch != NOTIFY_CH_EM) {
        return NOTIFY_RES_NOCONF;
    }
    notify_cfg_t c;
    lock();
    c = s_cfg;
    unlock();
    const bool configured = (ch == NOTIFY_CH_TG)
        ? (c.tg_token[0] && c.tg_chat[0])
        : (c.em_host[0] && c.em_user[0] && c.em_pass[0] && c.em_to[0]);
    if (!configured) {
        return NOTIFY_RES_NOCONF;
    }
    char err[96] = "";
    const bool ok = chan_send(ch, &c, "✉️ T-Call: Сообщение", text, err, sizeof(err));
    lock();
    if (ok) {
        s_st[ch].sent++;
        s_st[ch].state = 2;
        copy_s(s_st[ch].text, sizeof(s_st[ch].text), "Активен");
    } else {
        s_st[ch].state = 3;
        copy_s(s_st[ch].text, sizeof(s_st[ch].text), err[0] ? err : "ошибка отправки");
    }
    unlock();
    ESP_LOGI(TAG, "блок логики ch=%u %s: %s", (unsigned)ch, ok ? "OK" : "FAIL", ok ? "" : err);
    if (!ok) {
        eventlog_add(EVT_ERROR, "уведомления", "логика", err, (int16_t)ch);
    }
    return ok ? NOTIFY_RES_OK : NOTIFY_RES_ERR;
}

/* Запрос из блока логики (из задачи логики в задачу уведомлений). */
bool notify_block_request(uint8_t ch, const char *text, uint8_t idx)
{
    if (ch >= NOTIFY_CH_COUNT || !s_q[ch] || !text ||
        (ch != NOTIFY_CH_TG && ch != NOTIFY_CH_EM)) {
        return false;
    }
    nmsg_t *m = calloc(1, sizeof(nmsg_t));
    if (!m) {
        return false;
    }
    m->ch = ch;
    m->test = false;
    m->block_idx = idx;
    copy_s(m->body, sizeof(m->body), text);
    if (xQueueSend(s_q[ch], &m, 0) != pdTRUE) {
        free(m);
        return false;
    }
    return true;
}

static void enqueue_failed(uint8_t ch, uint16_t ev, const char *why)
{
    const int64_t now = esp_timer_get_time() / 1000LL;
    if (now - s_enq_fail_log_ms[ch] >= 5000LL) {
        s_enq_fail_log_ms[ch] = now;
        ESP_LOGW(TAG, "enqueue ch=%u ev=%u failed: %s", (unsigned)ch, (unsigned)ev, why);
    }
}

/* Ставит сообщение в очередь (не блокирует вызывающего). */
static bool enqueue_msg(uint8_t ch, uint16_t ev, bool test, const char *title, const char *body)
{
    if (ch >= NOTIFY_CH_COUNT || !s_q[ch]) {
        return false;
    }
    nmsg_t *m = calloc(1, sizeof(nmsg_t));
    if (!m) {
        enqueue_failed(ch, ev, "no memory");
        return false;
    }
    m->ch = ch;
    m->ev = ev;
    m->test = test;
    m->block_idx = 0xFF;
    copy_s(m->title, sizeof(m->title), title);
    copy_s(m->body, sizeof(m->body), body);
    if (xQueueSend(s_q[ch], &m, 0) != pdTRUE) {
        free(m);   /* очередь полна — сообщение теряется (как и в примере при переполнении) */
        enqueue_failed(ch, ev, "queue full");
        return false;
    }
    return true;
}

/* ------------------------------------------------------ события и отчёты */
static const char *ev_emoji(uint16_t ev)
{
    switch (ev) {
    case NOTE_USB: return "🔌";
    case NOTE_CHARGE: return "⚡️";
    case NOTE_TIME_INVALID: case NOTE_TIME_STALE: return "🕐";
    case NOTE_REBOOT: return "🔄";
    case NOTE_WIFI: return "📶";
    case NOTE_BAT_LOW: return "🔋";
    case NOTE_MODEM: return "☎️";
    case NOTE_GPRS: return "🌐";
    case NOTE_SIM_READY: case NOTE_SIM_REG: return "☎️";
    case NOTE_TEMP: return "🌡️";
    default: return "ℹ️";
    }
}

/* Название события для чекбокса и заголовка. */
static const char *ev_name(uint16_t ev)
{
    switch (ev) {
    case NOTE_USB: return "Питание от USB";
    case NOTE_CHARGE: return "Заряд АКБ";
    case NOTE_TIME_INVALID: return "Время не установлено";
    case NOTE_TIME_STALE: return "Время не синхронизировано";
    case NOTE_REBOOT: return "Перезагрузка";
    case NOTE_WIFI: return "WiFi соединение";
    case NOTE_BAT_LOW: return "Батарея ниже 3В";
    case NOTE_MODEM: return "Модем питание";
    case NOTE_GPRS: return "GPRS подключен";
    case NOTE_SIM_READY: return "SIM готова";
    case NOTE_SIM_REG: return "SIM зарегистрирована";
    case NOTE_TEMP: return "Температура чипа";
    default: return "Событие";
    }
}

/* «Хорошее» ли состояние (для ✅/❌): восстановление — ✅, проблема — ❌. */
static bool ev_good(uint16_t ev, bool on)
{
    switch (ev) {
    case NOTE_USB: case NOTE_CHARGE: case NOTE_WIFI: case NOTE_MODEM:
    case NOTE_GPRS: case NOTE_SIM_READY: case NOTE_SIM_REG:
        return on;
    case NOTE_TIME_INVALID: case NOTE_TIME_STALE: case NOTE_BAT_LOW: case NOTE_TEMP:
        return !on;
    default:
        return true;
    }
}

static void ev_state_text(uint16_t ev, bool on, char *out, size_t cap)
{
    switch (ev) {
    case NOTE_USB: copy_s(out, cap, on ? "подключено" : "отключено"); break;
    case NOTE_CHARGE: copy_s(out, cap, on ? "идёт" : "нет"); break;
    case NOTE_TIME_INVALID: copy_s(out, cap, on ? "да" : "нет"); break;
    case NOTE_TIME_STALE: copy_s(out, cap, on ? "да" : "нет"); break;
    case NOTE_WIFI: copy_s(out, cap, on ? "подключено" : "потеряно"); break;
    case NOTE_BAT_LOW: copy_s(out, cap, on ? "да" : "нет"); break;
    case NOTE_MODEM: copy_s(out, cap, on ? "включён" : "выключен"); break;
    case NOTE_GPRS: copy_s(out, cap, on ? "подключён" : "отключён"); break;
    case NOTE_SIM_READY: copy_s(out, cap, on ? "готова" : "нет"); break;
    case NOTE_SIM_REG: copy_s(out, cap, on ? "зарегистрирована" : "нет"); break;
    case NOTE_TEMP: copy_s(out, cap, on ? "выше порога" : "норма"); break;
    default: copy_s(out, cap, on ? "да" : "нет"); break;
    }
}

/* Отправляет событие во включённые каналы, у которых бит в маске. */
static void emit_event(uint16_t ev, bool on)
{
    char title[160];
    char st[40];
    ev_state_text(ev, on, st, sizeof(st));
    snprintf(title, sizeof(title), "%s %s: %s — %s",
             ev_emoji(ev), ev_good(ev, on) ? "✅" : "❌", ev_name(ev), st);
    EXT_RAM_BSS_ATTR static char body[NOTIFY_MSG_MAX];
    build_status_block(body, sizeof(body));
    notify_cfg_t c;
    lock();
    c = s_cfg;
    unlock();
    const uint8_t en[NOTIFY_CH_COUNT] = { c.tg_enable, c.em_enable, c.mq_enable };
    const uint16_t masks[NOTIFY_CH_COUNT] = { c.tg_events, c.em_events, c.mq_events };
    for (uint8_t ch = 0; ch < NOTIFY_CH_COUNT; ch++) {
        if (!en[ch] || (masks[ch] & ev) == 0) {
            continue;
        }
        enqueue_msg(ch, ev, false, title, body);
    }
}

/* Периодический отчёт (день/неделя/месяц) — один раз в сутки в 12:00. */
static void check_periodic(void)
{
    time_state_t t;
    time_get_state(&t);
    if (!t.valid || !t.local_hms) {
        return;
    }
    const bool noon = t.local_hms >= 12 * 3600 && t.local_hms < 12 * 3600 + 60;
    static int8_t last_day = -1;
    if (!noon) {
        last_day = -1;
        return;
    }
    if (last_day == (int8_t)t.day) {
        return;
    }
    last_day = (int8_t)t.day;
    notify_cfg_t c;
    lock();
    c = s_cfg;
    unlock();
    const uint8_t en[NOTIFY_CH_COUNT] = { c.tg_enable, c.em_enable, c.mq_enable };
    const uint8_t per[NOTIFY_CH_COUNT] = { c.tg_period, c.em_period, NOTE_PERIOD_NONE };
    /* День недели: time_t из UTC + смещение (локальное время). */
    time_t lt = (time_t)t.unix_utc + (time_t)t.tz_offset_min * 60;
    struct tm tm;
    gmtime_r(&lt, &tm);
    char title[160];
    snprintf(title, sizeof(title), "📊 %s: Периодический отчёт", "T-Call");
    EXT_RAM_BSS_ATTR static char body[NOTIFY_MSG_MAX];
    build_status_block(body, sizeof(body));
    for (uint8_t ch = 0; ch < NOTIFY_CH_COUNT; ch++) {
        if (!en[ch] || per[ch] == NOTE_PERIOD_NONE) {
            continue;
        }
        bool due = false;
        if (per[ch] == NOTE_PERIOD_DAY) {
            due = true;
        } else if (per[ch] == NOTE_PERIOD_WEEK) {
            due = (tm.tm_wday == 1);   /* понедельник */
        } else if (per[ch] == NOTE_PERIOD_MONTH) {
            due = (tm.tm_mday == 1);
        }
        if (due) {
            enqueue_msg(ch, 0, false, title, body);
        }
    }
}

/* Отчёт о перезагрузке: один раз через 3 минуты после старта (а не через 3 с,
 * как в примере: за это время успевают подняться Wi-Fi и устойчивое TLS). */
static void check_boot_report(void)
{
    const uint8_t all = (uint8_t)((1u << NOTIFY_CH_COUNT) - 1u);
    if (s_boot_sent_mask == all) {
        return;
    }
    const uint64_t up = (uint64_t)(esp_timer_get_time() / 1000LL) - s_boot_ms;
    if (up < 180000) {
        return;
    }
    notify_cfg_t c;
    lock();
    c = s_cfg;
    unlock();
    const uint8_t en[NOTIFY_CH_COUNT] = { c.tg_enable, c.em_enable, c.mq_enable };
    const uint16_t masks[NOTIFY_CH_COUNT] = { c.tg_events, c.em_events, c.mq_events };
    char title[160];
    snprintf(title, sizeof(title), "🔄 %s: Перезагрузка", "T-Call");
    EXT_RAM_BSS_ATTR static char body[NOTIFY_MSG_MAX];
    build_status_block(body, sizeof(body));
    for (uint8_t ch = 0; ch < NOTIFY_CH_COUNT; ch++) {
        const uint8_t bit = (uint8_t)(1u << ch);
        if (s_boot_sent_mask & bit) {
            continue;
        }
        if (en[ch] && (masks[ch] & NOTE_REBOOT)) {
            /* Повторяем раз в секунду, пока очередь занята: отчёт о
             * перезагрузке нельзя потерять из-за временного переполнения. */
            if (enqueue_msg(ch, NOTE_REBOOT, false, title, body)) {
                s_boot_sent_mask |= bit;
            }
        } else {
            s_boot_sent_mask |= bit;   /* канал/событие выключены — больше не ждём */
        }
    }
}

/* Опрос состояний раз в секунду: переходы → уведомления. */
static void notify_poll(void)
{
    ev_states_t cur;
    read_states(&cur);
    if (!s_prev_init) {
        s_prev = cur;
        s_prev_init = true;
        return;
    }
    /* «Усадка» после старта: события времени/модема не считаем, пока стек не поднялся. */
    const uint64_t uptime_ms = (uint64_t)(esp_timer_get_time() / 1000LL) - s_boot_ms;
    const bool settle = uptime_ms >= 180000;

    struct { uint16_t ev; uint8_t now, was; bool maybe; } chg[] = {
        { NOTE_USB, cur.usb, s_prev.usb, true },
        { NOTE_CHARGE, cur.charge, s_prev.charge, true },
        { NOTE_TIME_INVALID, cur.time_valid ? 0 : 1, s_prev.time_valid ? 0 : 1, settle },
        { NOTE_TIME_STALE, cur.time_stale, s_prev.time_stale, settle },
        { NOTE_WIFI, cur.wifi, s_prev.wifi, true },
        { NOTE_BAT_LOW, cur.batt_low, s_prev.batt_low, true },
        { NOTE_MODEM, cur.modem, s_prev.modem, true },
        { NOTE_GPRS, cur.gprs, s_prev.gprs, true },
        { NOTE_SIM_READY, cur.sim_ready, s_prev.sim_ready, true },
        { NOTE_SIM_REG, cur.sim_reg, s_prev.sim_reg, true },
        { NOTE_TEMP, cur.temp, s_prev.temp, true },
    };
    for (size_t i = 0; i < sizeof(chg) / sizeof(chg[0]); i++) {
        if (chg[i].maybe && chg[i].now != chg[i].was) {
            emit_event(chg[i].ev, chg[i].now != 0);
        }
    }
    s_prev = cur;
}

/* Проверка выбранного прокси из notify_task: сначала открываем туннель до
 * api.telegram.org (с TLS до прокси, если включён), затем TLS до Telegram.
 * Проверка ничего не отправляет в Telegram и не требует токена. */
static void proxy_test_run(void)
{
    notify_cfg_t c;
    lock();
    c = s_cfg;
    unlock();
    if (c.tg_proxy.mode == TG_PROXY_OFF) {
        tg_proxy_status_error("Прокси выключен");
        return;
    }
    if (!c.tg_proxy.host[0] || !c.tg_proxy.port) {
        tg_proxy_status_error("Не заданы адрес/порт прокси");
        return;
    }
    wifi_stats_t w;
    wifi_get_stats(&w);
    struct ifreq ifr;
    const struct ifreq *ifr_p = NULL;
    if (c.tg_proxy.mode == TG_PROXY_GPRS_ONLY) {
        /* «Только GPRS» проверяем именно через PPP — даже если Wi-Fi сейчас
         * есть; иначе кнопка проверяла бы не тот путь, где прокси работает. */
        if (!notify_ppp_ifreq(&ifr)) {
            tg_proxy_status_error("GPRS (PPP) не поднят");
            return;
        }
        ifr_p = &ifr;
    } else if (c.tg_proxy.mode == TG_PROXY_WIFI_ONLY) {
        if (!w.connected) {
            tg_proxy_status_error("Wi-Fi нет связи");
            return;
        }
    } else {
        /* «Оба канала» — проверяем тот, который net_health сейчас ведёт в
         * интернет. Иначе при живом Wi-Fi без WAN кнопка проверяла бы
         * заведомо нерабочий путь вместо активного PPP. */
        const net_health_primary_t route = net_health_active();
        if (route == NET_HEALTH_PPP) {
            if (!notify_ppp_ifreq(&ifr)) {
                tg_proxy_status_error("GPRS (PPP) не поднят");
                return;
            }
            ifr_p = &ifr;
        } else if (route != NET_HEALTH_WIFI) {
            tg_proxy_status_error("Нет доступа в интернет");
            return;
        }
    }
    char err[96] = "";
    uint32_t ms = 0;
    if (tg_proxy_probe(&c.tg_proxy, ifr_p, 45000, err, sizeof(err), &ms)) {
        ESP_LOGI(TAG, "proxy test OK: %lu ms", (unsigned long)ms);
    } else {
        ESP_LOGW(TAG, "proxy test failed: %s", err);
    }
}

esp_err_t notify_proxy_test(void)
{
    notify_cfg_t c;
    lock();
    c = s_cfg;
    unlock();
    if (c.tg_proxy.mode == TG_PROXY_OFF) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!c.tg_proxy.host[0] || !c.tg_proxy.port) {
        return ESP_ERR_INVALID_ARG;
    }
    s_proxy_test_pending = true;
    tg_proxy_status_testing(&c.tg_proxy);
    return ESP_OK;
}

/* Обработка одного сообщения очереди канала. */
static void notify_handle_message(uint8_t ch, nmsg_t *m)
{
    (void)ch;
    if (!m) {
        return;
    }
    if (m->block_idx != 0xFF) {
        const uint8_t res = notify_block_send(m->ch, m->body);
        logic_notify_done(m->block_idx, res);
    } else if (m->test) {
        notify_send_one(m->ch, m->title, m->body, true);
    } else {
        notify_send_one(m->ch, m->title, m->body, false);
    }
    free(m);
}

/* MQTT: периодический статус и очередь сообщений отдельной задачей.
 * Медленная сеть или зависший сокет здесь больше не останавливают TG/EML. */
static void mq_tx_task(void *arg)
{
    (void)arg;
    int64_t next_mq_status = 0;
    uint32_t mq_seq = 0;
    for (;;) {
        notify_cfg_t c;
        lock();
        c = s_cfg;
        unlock();
        const int64_t now = esp_timer_get_time() / 1000LL;
        struct ifreq mqifr;
        const struct ifreq *mqifr_p = NULL;
        bool mqchan = true;
        const net_health_primary_t mq_route = net_health_active();
        if (mq_route == NET_HEALTH_PPP) {
            if (notify_ppp_ifreq(&mqifr)) {
                mqifr_p = &mqifr;
            } else {
                mqchan = false;
            }
        } else if (mq_route != NET_HEALTH_WIFI) {
            mqchan = false;
        }
        if (c.mq_enable && c.mq_period_s > 0 && c.mq_host[0] && mqchan) {
            if (next_mq_status == 0) {
                next_mq_status = now + 3000;
            }
            if (now >= next_mq_status) {
                next_mq_status = now + (int64_t)c.mq_period_s * 1000;
                char body[NOTIFY_MSG_MAX];
                build_status_block(body, sizeof(body));
                /* JSON состояния: краткий и машинный (для Home Assistant и т.п.). */
                char json[768];
                wifi_stats_t w;
                wifi_get_stats(&w);
                uint16_t mv = 0; uint8_t pct = 0; bool bv = false;
                telemetry_battery(&mv, &pct, &bv);
                sys_info_t info;
                telemetry_get(&info);
                snprintf(json, sizeof(json),
                         "{\"uptime\":%lu,\"battery_mv\":%u,\"battery_pct\":%u,"
                         "\"wifi\":%s,\"rssi\":%d,\"temp\":%.1f,\"ip\":\"%s\","
                         "\"modem\":%s,\"sim\":%s,\"gprs\":%s,\"version\":\"%s\",\"seq\":%lu}",
                         (unsigned long)(esp_timer_get_time() / 1000000LL),
                         (unsigned)mv, (unsigned)pct,
                         w.connected ? "true" : "false", (int)w.rssi,
                         info.temp_valid ? (double)info.temp_cpu : 0.0,
                         w.ip[0] ? w.ip : "",
                         modem_is_powered() ? "true" : "false",
                         modem_is_sim_ready() ? "true" : "false",
                         modem_is_gprs_connected() ? "true" : "false",
                         CFG_FW_VERSION, (unsigned long)++mq_seq);
                (void)body;
                char err[96];
                const bool mqok = mq_tcp(&c, c.mq_base[0] ? c.mq_base : "tcalldash",
                                         json, true, mqifr_p, err, sizeof(err));
                mq_note_result(mqok, err);
                if (mqok) {
                    lock(); s_st[NOTIFY_CH_MQ].sent++; unlock();
                } else {
                    /* Быстрее восстанавливаем зелёную плашку после возврата
                     * сети/брокера: повтор через 15 с, затем обычный период. */
                    next_mq_status = now + 15000;
                }
            }
        } else {
            next_mq_status = 0;
        }
        nmsg_t *m = NULL;
        if (xQueueReceive(s_q[NOTIFY_CH_MQ], &m, pdMS_TO_TICKS(200)) == pdTRUE && m) {
            notify_handle_message(NOTIFY_CH_MQ, m);
        }
    }
}

/* Координатор: статусы, события и периодические отчёты. Никаких сетевых
 * вызовов здесь нет — только постановка сообщений в очереди каналов. */
static void notify_task(void *arg)
{
    (void)arg;
    s_boot_ms = (uint64_t)(esp_timer_get_time() / 1000LL);
    int64_t next_poll = 0;
    int64_t next_periodic = 0;
    net_health_primary_t last_route = NET_HEALTH_NONE;
    bool last_route_valid = false;
    for (;;) {
        if (s_proxy_test_pending) {
            s_proxy_test_pending = false;
            proxy_test_run();
        }
        const int64_t now = esp_timer_get_time() / 1000LL;
        if (now >= next_poll) {
            next_poll = now + 1000;
            refresh_status();
            check_boot_report();
            notify_poll();
        }
        if (now >= next_periodic) {
            next_periodic = now + 30000;
            check_periodic();
        }
        const net_health_primary_t route_now = net_health_active();
        if (!last_route_valid || route_now != last_route) {
            last_route = route_now;
            last_route_valid = true;
            /* Новый канал — старые результаты SMTP/getUpdates к нему не
             * относятся: проверяем заново, не дожидаясь периода. */
            s_em_checked = false;
            s_em_online = false;
            tg_remote_network_changed();
            em_remote_network_changed();
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void drain_tg_queue(void)
{
    nmsg_t *m = NULL;
    while (xQueueReceive(s_q[NOTIFY_CH_TG], &m, 0) == pdTRUE && m) {
        notify_handle_message(NOTIFY_CH_TG, m);
    }
}

/* tg_rx: приём Telegram-команд и отправка очереди Telegram в одном канале.
 * Исходящую очередь разбираем ДО getUpdates, чтобы долгий опрос не задерживал
 * отправку и она не переполнялась (так терялся отчёт о перезагрузке).
 * em_rx: приём IMAP и отправка почты. Задачи независимы друг от друга и от MQTT. */
static void tg_rx_task(void *arg)
{
    (void)arg;
    for (;;) {
        drain_tg_queue();
        notify_cfg_t c;
        lock();
        c = s_cfg;
        unlock();
        tg_remote_poll(&c);
        drain_tg_queue();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void em_rx_task(void *arg)
{
    (void)arg;
    for (;;) {
        notify_cfg_t c;
        lock();
        c = s_cfg;
        unlock();
        em_remote_poll(&c);
        s_em_online = em_remote_online();
        s_em_checked = em_remote_checked();
        nmsg_t *m = NULL;
        while (xQueueReceive(s_q[NOTIFY_CH_EM], &m, 0) == pdTRUE && m) {
            notify_handle_message(NOTIFY_CH_EM, m);
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void notify_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    cfg_load();
    for (uint8_t i = 0; i < NOTIFY_CH_COUNT; i++) {
        if (!s_q[i]) {
            s_q[i] = xQueueCreate(NOTIFY_QUEUE, sizeof(nmsg_t *));
        }
    }
    for (int i = 0; i < NOTIFY_CH_COUNT; i++) {
        s_st[i].state = 0;
        copy_s(s_st[i].text, sizeof(s_st[i].text), "Отключён");
    }
    refresh_status();
    /* Стековый бюджет: координатор без сети — 6 КБ, каналы TG/EML с TLS —
     * по 8 КБ, MQTT — 12 КБ (JSON и тело статуса собираются на его стеке). */
    xTaskCreate(notify_task, "notify", 6144, NULL, 2, NULL);
    if (xTaskCreate(tg_rx_task, "tg_rx", 8192, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "tg_rx task not created");
    }
    if (xTaskCreate(em_rx_task, "em_rx", 8192, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "em_rx task not created");
    }
    if (xTaskCreate(mq_tx_task, "mq_tx", 12288, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "mq_tx task not created");
    }
}

/* Тест канала из карточки: заголовок 🧪 ✅, тело — блок состояния. */
esp_err_t notify_test(uint8_t ch)
{
    if (ch >= NOTIFY_CH_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    char title[160];
    snprintf(title, sizeof(title), "🧪 ✅ T-Call: Тест связи");
    EXT_RAM_BSS_ATTR static char body[NOTIFY_MSG_MAX];
    build_status_block(body, sizeof(body));
    notify_cfg_t c;
    lock();
    c = s_cfg;
    unlock();
    const bool en = ch == NOTIFY_CH_TG ? c.tg_enable : (ch == NOTIFY_CH_EM ? c.em_enable : c.mq_enable);
    if (!en) {
        return ESP_ERR_INVALID_STATE;
    }
    enqueue_msg(ch, 0, true, title, body);
    return ESP_OK;
}

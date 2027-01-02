//==============================================================
// ESP32_WEB_PLC — транспорт прокси Telegram
//--------------------------------------------------------------
// HTTPS Bot API через SOCKS5 или HTTP CONNECT, с опциональным
// TLS до самого прокси (включая самоподписанные сертификаты).
//==============================================================
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct ifreq;

#define TG_PROXY_SOCKS5        0
#define TG_PROXY_HTTP_CONNECT  1
#define TG_PROXY_OFF           0   /* прокси не используется */
#define TG_PROXY_BOTH          1   /* прокси в обоих каналах (Wi-Fi и PPP) */
#define TG_PROXY_WIFI_ONLY     2   /* прокси только в Wi-Fi */
#define TG_PROXY_GPRS_ONLY     3   /* прокси только в GPRS/PPP */

typedef struct {
    uint8_t  mode;       /* TG_PROXY_OFF / BOTH / WIFI_ONLY / GPRS_ONLY */
    uint8_t  type;       /* TG_PROXY_SOCKS5 / TG_PROXY_HTTP_CONNECT */
    uint8_t  tls;        /* TLS до прокси (1081 / 3129) */
    uint16_t port;
    char     host[64];
    char     user[48];
    char     pass[64];
} tg_proxy_cfg_t;

typedef struct {
    uint8_t  state;      /* 0 выкл, 1 настроен/не проверен, 2 OK, 3 ошибка, 4 проверка */
    char     text[120];  /* краткий результат последней попытки */
    uint32_t ok;
    uint32_t fail;
    uint32_t ms;
} tg_proxy_state_t;

/* Нужно ли использовать прокси для текущего канала (over_ppp=true — GPRS/PPP). */
bool tg_proxy_applies(const tg_proxy_cfg_t *px, bool over_ppp);

/* Результат последнего обращения к прокси (для карточки Telegram). */
void tg_proxy_get_state(tg_proxy_state_t *out);
/* Сбросить/пересчитать статус после смены настроек. */
void tg_proxy_status_config(const tg_proxy_cfg_t *px);
void tg_proxy_status_testing(const tg_proxy_cfg_t *px);
void tg_proxy_status_error(const char *text);

/* HTTPS-запрос к api.telegram.org через уже настроенный прокси.
 * path — например "/bot<token>/sendMessage". Возвращает HTTP-код (>=100)
 * или -1 при сетевой/протокольной ошибке (текст ошибки в err). */
int tg_https_request(const tg_proxy_cfg_t *px, const struct ifreq *ifr,
                     const char *path, bool post, const char *body,
                     int timeout_ms, char *resp, size_t resp_cap, size_t *resp_len,
                     char *err, size_t err_cap);

/* То же напрямую к api.telegram.org по TLS, без прокси. Используется, когда
 * прокси не применяется к текущему каналу (например, настроен только GPRS). */
int tg_direct_https_request(const struct ifreq *ifr, const char *path,
                            bool post, const char *body, int timeout_ms,
                            char *resp, size_t resp_cap, size_t *resp_len,
                            char *err, size_t err_cap);

/* Этап последнего HTTPS-запроса (1 TCP, 2 TLS прокси, 3 прокси, 4 TLS
 * Telegram, 5 отправка HTTP, 6 чтение ответа) и его возраст в мс. */
uint8_t tg_proxy_last_stage(uint32_t *age_ms);

/* Если глобальный этап TLS(4) не меняется дольше max_stage_age_ms, разбудить
 * его сокеты через shutdown (watchdog из notify_task). Возвращает true, если
 * признак зависания был обнаружен (сокеты могли быть уже закрыты). */
bool tg_proxy_recover_stalled(uint32_t max_stage_age_ms);

/* Проверка выбранного прокси: TCP -> (TLS до прокси) -> CONNECT ->
 * TLS до api.telegram.org. Без отправки HTTP-запроса. */
bool tg_proxy_probe(const tg_proxy_cfg_t *px, const struct ifreq *ifr,
                    int timeout_ms, char *err, size_t err_cap, uint32_t *elapsed_ms);

//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : notify.h
//--------------------------------------------------------------
// Уведомления: Telegram-бот, почта (SMTP) и MQTT-клиент.
// Конфигурация (поля, чекбоксы событий, интерфейс отправки) хранится в NVS.
// События — те же состояния, что у блока логики «Событие», плюс температура
// чипа. Уведомление уходит при любом изменении состояния (появилось/пропало).
//==============================================================
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "tg_proxy.h"

#define NOTIFY_CH_TG   0   /* Telegram-бот */
#define NOTIFY_CH_EM   1   /* почта (SMTP) */
#define NOTIFY_CH_MQ   2   /* MQTT-клиент */
#define NOTIFY_CH_COUNT 3

/* Биты маски событий: первые 11 — в порядке блока «Событие», 12-й — температура. */
#define NOTE_USB          (1u << 0)   /* питание от USB */
#define NOTE_CHARGE       (1u << 1)   /* заряд АКБ */
#define NOTE_TIME_INVALID (1u << 2)   /* время не установлено */
#define NOTE_TIME_STALE   (1u << 3)   /* время не синхронизировано */
#define NOTE_REBOOT       (1u << 4)   /* перезагрузка */
#define NOTE_WIFI         (1u << 5)   /* WiFi соединение */
#define NOTE_BAT_LOW      (1u << 6)   /* батарея ниже 3 В */
#define NOTE_MODEM        (1u << 7)   /* модем питание */
#define NOTE_GPRS         (1u << 8)   /* GPRS подключен */
#define NOTE_SIM_READY    (1u << 9)   /* SIM готова */
#define NOTE_SIM_REG      (1u << 10)  /* SIM зарегистрирована */
#define NOTE_TEMP         (1u << 11)  /* температура чипа выше порога */
#define NOTE_EVENTS_ALL   0x0FFFu
#define NOTE_EVENTS_COUNT 12

/* Интерфейс отправки (выбор в каждой карточке). */
#define NOTE_LINK_WIFI       0   /* только Wi-Fi */
#define NOTE_LINK_WIFI_GPRS  1   /* Wi-Fi, при отказе — резерв GPRS */
#define NOTE_LINK_GPRS       2   /* только GPRS (модем SIM800L) */

/* Периодический отчёт. */
#define NOTE_PERIOD_NONE   0
#define NOTE_PERIOD_DAY    1
#define NOTE_PERIOD_WEEK   2
#define NOTE_PERIOD_MONTH  3

/* Состояние канала для карточки (кратко). */
typedef struct {
    uint8_t state;    /* 0 — выключен, 1 — не настроен, 2 — активен, 3 — ошибка */
    char    text[64]; /* «Отключён» / «Не настроен» / «Активен» / ошибка */
    uint32_t sent;    /* отправлено сообщений */
} notify_status_t;

typedef struct {
    /* ---- Настройки Telegram ---- */
    uint8_t  tg_enable;
    uint8_t  tg_rx;          /* 1 — принимать команды Telegram (пульт) */
    uint8_t  tg_link;        /* NOTE_LINK_* */
    uint8_t  tg_period;      /* NOTE_PERIOD_* */
    uint16_t tg_events;      /* маска NOTE_* */
    char     tg_token[96];
    char     tg_chat[24];
    /* ---- Прокси только для Telegram Bot API ---- */
    tg_proxy_cfg_t tg_proxy;

    /* ---- Почта (SMTP) ---- */
    uint8_t  em_enable;
    uint8_t  em_link;
    uint8_t  em_period;
    uint16_t em_events;
    char     em_host[64];
    uint16_t em_port;
    char     em_user[64];
    char     em_pass[64];
    char     em_from[64];
    char     em_to[64];
    /* Приём команд «Пульт EML»: IMAP поверх TLS, тот же логин/пароль. */
    uint8_t  em_rx;
    char     em_imap_host[64];
    uint16_t em_imap_port;
    uint8_t  em_imap_period;   /* период проверки почты, минуты (1,2,3,5,10,30,60) */

    /* ---- Настройки MQTT ---- */
    uint8_t  mq_enable;
    uint8_t  mq_link;
    uint16_t mq_events;
    uint16_t mq_period_s;    /* период публикации статуса, с; 0 — только события */
    char     mq_host[64];
    uint16_t mq_port;
    char     mq_user[64];
    char     mq_pass[64];
    char     mq_client[40];
    char     mq_base[48];

    /* ---- Температура чипа: порог события и возврата, °C ---- */
    uint8_t  temp_high;
    uint8_t  temp_low;
} notify_cfg_t;

void        notify_init(void);
void        notify_get_cfg(notify_cfg_t *out);
esp_err_t   notify_set_cfg(const notify_cfg_t *cfg);
void        notify_factory_reset(void);
esp_err_t   notify_test(uint8_t ch);
/* Поставить проверку выбранного прокси в очередь notify_task. */
esp_err_t   notify_proxy_test(void);

/* Результаты отправки из логических блоков «Текст в TG/EML». */
#define NOTIFY_RES_OK      0   /* отправлено */
#define NOTIFY_RES_ERR     1   /* ошибка отправки */
#define NOTIFY_RES_NOCONF  2   /* сервис не настроен (не заполнены поля) */
/* Запрос отправки текста из логического блока (ch = NOTIFY_CH_TG/EM,
 * idx — индекс блока в схеме). Ставит сообщение в очередь фоновой задачи
 * (TLS требует больше стека, чем у задачи логики); результат приходит через
 * logic_notify_done(idx, NOTIFY_RES_*). Флаг «Отправка включена» не проверяется.
 * true — запрос принят в очередь. */
bool        notify_block_request(uint8_t ch, const char *text, uint8_t idx);
void        notify_get_status(notify_status_t out[NOTIFY_CH_COUNT]);
/* Связь с почтовым сервером (TLS+220), для выхода логического блока «Текст в EML». */
bool        notify_em_online(void);
/* JSON-фрагмент статусов для /api/notify (без фигурных скобок). */
void        notify_status_json(char *out, size_t cap);

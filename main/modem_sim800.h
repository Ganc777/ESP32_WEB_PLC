//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// File    : modem_sim800.h
//--------------------------------------------------------------
// API драйвера SIM800L (состояния, jobs, GPRS).
//==============================================================
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define MODEM_SMS_MAX   13
#define MODEM_AT_LOG    64

typedef enum {
    MODEM_OFF = 0,   /* питание выключено / модем не отвечает */
    MODEM_POWERING,  /* импульс PWRKEY, ожидание UART */
    MODEM_INIT,      /* AT-рукопожатие и идентификация */
    MODEM_READY,     /* зарегистрирован, SIM готова */
    MODEM_NO_SIM,    /* нет SIM или требуется PIN */
    MODEM_NO_NET,    /* SIM в порядке, но не зарегистрирован (нет 2G / нет антенны) */
    MODEM_ERROR,     /* модем отвечает, но инициализация не удалась */
} modem_state_t;

typedef enum {
    MODEM_GPRS_OFF = 0,
    MODEM_GPRS_CONNECTING,
    MODEM_GPRS_CONNECTED,
    MODEM_GPRS_ERROR,
} modem_gprs_state_t;

typedef enum {
    MODEM_SMS_IDLE = 0,
    MODEM_SMS_LOADING,
    MODEM_SMS_LOADED,
    MODEM_SMS_ERROR,
    MODEM_SMS_SENDING,
    MODEM_SMS_SENT,
    MODEM_SMS_SEND_FAIL,
} modem_sms_state_t;

typedef enum {
    MODEM_CALL_NONE = 0,
    MODEM_CALL_DIALING,
    MODEM_CALL_INCOMING,
    MODEM_CALL_ACTIVE,
    MODEM_CALL_ENDED,
} modem_call_state_t;

typedef enum {
    MODEM_USSD_IDLE = 0,
    MODEM_USSD_PENDING,
    MODEM_USSD_READY,
    MODEM_USSD_ERROR,
} modem_ussd_state_t;

typedef enum {
    MODEM_HTTP_IDLE = 0,
    MODEM_HTTP_RUNNING,
    MODEM_HTTP_DONE,
    MODEM_HTTP_ERROR,
} modem_http_state_t;

typedef struct {
    int index;
    char status[20];
    char from[24];
    char ts[24];
    char text[161];
} modem_sms_item_t;

typedef struct {
    uint8_t dir;      /* 0 = tx (к модему), 1 = rx */
    char ts[13];      /* локальное настенное время "HH:MM:SS.mmm" */
    char line[78];
} modem_at_line_t;

/* Всё, что показывает страница, в одном снимке. */
typedef struct {
    modem_state_t state;
    bool busy;
    bool powered;
    uint32_t powered_at_s;
    uint32_t uart_baud;    /* скорость, на которой модуль реально отвечает */
    int      uart_tx;      /* порядок пинов, на которых модуль реально отвечает */
    int      uart_rx;
    int      uart_rx_idle; /* уровень RX при отпущенной подтяжке: 1 = модуль жив */
    int      pin_rail;     /* текущие уровни четырёх управляющих линий модема */
    int      pin_pwrkey;
    int      pin_rst;
    int      pin_dtr;
    char state_text[64];

    char model[32];
    char fw[64];
    char imei[20];

    bool sim_ready;
    char sim_pin[12];
    char iccid[24];
    char imsi[20];

    int csq;
    int ber;
    int dbm;
    int bars;
    int reg;
    int gprs_reg;
    bool roaming;
    char reg_text[40];
    char lac[12];
    char cid[12];
    char operator_name[40];

    bool gprs_attached;
    char apn[64];
    char apn_user[32];
    char gprs_ip[20];
    modem_gprs_state_t gprs_state;
    char gprs_state_text[64];

    modem_sms_item_t sms[MODEM_SMS_MAX];
    int sms_count;
    int sms_used;
    int sms_total;
    int sms_unread;
    modem_sms_state_t sms_state;
    char sms_state_text[96];

    modem_call_state_t call_state;
    char call_state_text[48];
    char call_number[24];
    uint32_t call_since_s;
    uint32_t call_sec;
    uint8_t call_dir;        /* 0 = исходящий, 1 = входящий (текущий звонок) */
    uint32_t call_answer_s;  /* аптайм при ответе, 0 = никогда не соединялся */

    modem_ussd_state_t ussd_state;
    char ussd_code[32];
    char ussd_text[161];
    uint32_t ussd_ts;

    modem_http_state_t http_state;
    int http_code;
    uint32_t http_bytes;
    uint32_t http_ms;       /* затраченные мс последней HTTP-транзакции */
    uint32_t http_kbps;     /* пропускная способность загрузки, кбит/с */
    char http_url[128];
    char http_body[512];
    char http_state_text[48];

    char at_cmd[64];
    char at_resp[161];
    bool at_ok;
    uint32_t at_ms;

    uint32_t cmds;
    uint32_t errors;
    uint32_t timeouts;
    uint32_t restarts;

    uint32_t log_seq;
    uint16_t log_count;
    modem_at_line_t log[MODEM_AT_LOG];  /* сначала самые старые */
} modem_info_t;

/* Создаёт задачу и (опционально) включает питание модуля. */
void modem_init(void);

/* Снимок для HTTP API; безопасен из любой задачи. */
void modem_get_info(modem_info_t *out);

/* Быстрые флаги для блока «Событие» в логике (без полного снимка). */
bool modem_is_powered(void);
bool modem_is_gprs_connected(void);
/* lwIP name of the PPP interface (e.g. "pp3") while PPP has an IP. */
bool modem_ppp_get_ifname(char *out, size_t cap);
bool modem_is_sim_ready(void);
/* Готовность к SMS/звонку: запитан, SIM готова, сеть зарегистрирована. */
bool modem_is_ready(void);
/* SIM зарегистрирована в сети (домашняя или роуминг). */
bool modem_is_sim_registered(void);
/* Текущее состояние звонка и признак «последний исходящий — BUSY». */
modem_call_state_t modem_call_state(void);
bool modem_call_busy(void);
/* Итог последнего действия логики (1 = SMS, 2 = звонок). */
uint32_t modem_act_seq(void);
void modem_get_action(uint32_t *seq, uint8_t *kind, bool *ok);

/* Действия: проверяют аргументы, ставят в очередь один job и сразу возвращаются.
 * Результат появляется в следующем modem_get_info(). */
esp_err_t modem_power(bool on);
esp_err_t modem_power_cycle(void);
esp_err_t modem_reset(void);
esp_err_t modem_refresh(void);
/* Ручной низкий импульс 1,5 с на пине: используется для поиска PWRKEY на неизвестном клоне. */
esp_err_t modem_pulse_pin(int pin);
esp_err_t modem_pulse_pin_ms(int pin, int ms);
esp_err_t modem_set_pin(int pin, int level);
esp_err_t modem_probe_now(void);
/* Ручная AT-команда со страницы (в очереди; ответ попадает в at.cmd/at.resp). */
esp_err_t modem_at(const char *cmd);
/* Сырой захват UART для диагностики (hex-дамп ответа в at.resp). */
esp_err_t modem_raw(int ms, const char *cmd, int baud);
/* Сниффер загрузки: цикл питания + PWRKEY, затем захват загрузочного текста модуля. */
esp_err_t modem_sniff_now(int baud);
/* Детерминированная загрузка в стиле вендора: цикл питания + PWRKEY 100/1000 мс + AT 115200. */
esp_err_t modem_vendor_boot(void);
/* UART-мост ПК <-> модем для официального обновления прошивки SIM800. */
esp_err_t modem_passthrough_start(int baud);
/* Немедленно отключает питание модема (без AT). */
void modem_power_cut(void);

esp_err_t modem_sms_refresh(void);
esp_err_t modem_sms_send(const char *to, const char *text);
esp_err_t modem_sms_read(int index);
esp_err_t modem_sms_delete(int index);   /* index 0 = удалить все */

esp_err_t modem_call_dial(const char *number);
esp_err_t modem_call_answer(void);
esp_err_t modem_call_hangup(void);
esp_err_t modem_ussd(const char *code);

esp_err_t modem_gprs_up(const char *apn, const char *user, const char *pass);
esp_err_t modem_gprs_down(void);
esp_err_t modem_http(const char *url, bool post, const char *body);
esp_err_t modem_http_time(void);
const char *modem_http_time_last(void);

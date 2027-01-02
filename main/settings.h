/*
 * sysdash — сохраняемые настройки: Wi-Fi-станция, NTP и устройства Bluetooth.
 *
 * Значения, заданные при компиляции в app_config.h, — заводские значения по
 * умолчанию. При первой загрузке они копируются в NVS; затем страница пишет
 * в NVS, а «сброс к заводским» возвращает значения, заданные при компиляции.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Так назван, чтобы не конфликтовать с локальными переменными `ip_info` из lwIP. */
typedef struct {
    bool dhcp;
    char addr[16];
    char gw[16];
    char mask[16];
    char dns[16];
} sysdash_ip_info_t;

typedef struct {
    char ssid[33];
    char pass[65];
    sysdash_ip_info_t ip;
    bool ap_enabled;       /* запустить SoftAP, чтобы телефон подключался напрямую */
    char ap_ssid[33];
    char ap_pass[65];
    char ap_ip[16];        /* Адрес SoftAP = адрес DHCP-сервера, например 192.168.4.1 */
} sysdash_wifi_cfg_t;

/* Каждое поле ограничено прошивкой; значения вне диапазона обрезаются. */
typedef struct {
    bool enabled;
    char server[64];
    int16_t tz_offset_min;  /* UTC + минуты, -720 .. +840 */
    uint32_t sync_min;      /* период, 15 .. 1440 минут */
} sysdash_ntp_cfg_t;

/* Мобильные данные: APN, который требует оператор SIM. Пусто = нет данных. */
typedef struct {
    char apn[64];
    char user[32];
    char pass[32];
} sysdash_apn_cfg_t;

/* Последние введённые значения для полей ввода SIM-карты (дозвон, USSD, SMS). */
typedef struct {
    char dial[24];
    char ussd[32];
    char sms_to[24];
} sysdash_inputs_t;

/* Один завершённый вызов, сначала новые, сохраняется в NVS. */
#define SYS_MAX_CALLS 10
typedef struct {
    uint8_t dir;      /* 0 = исходящий, 1 = входящий */
    char number[24];
    char ts[24];      /* локальное "DD.MM.YYYY HH:MM" */
    uint32_t dur_s;   /* секунды разговора, 0 = без ответа */
} sysdash_call_t;

/* Три действия, которые может отправить сопряжённое устройство. */
typedef enum {
    ACT_OPEN = 0,
    ACT_CLOSE = 1,
    ACT_STOP = 2,
    ACT_CUSTOM1 = 3,
    ACT_CUSTOM2 = 4,
    ACT_CUSTOM3 = 5,
    ACT_CUSTOM4 = 6,
    ACT_COUNT = 7,
} bt_action_t;

/* Глобальные имена четырёх пользовательских кнопок: общие для всех пультов,
 * ПИ-блоков «Пульт BT» и плашек светофора. */
#define BT_CMD_CUSTOM_COUNT 4
#define BT_CMD_NAME_LEN    64

#define SYS_MAX_BT_DEVICES 12
/* Команды хранятся сырыми байтами, а не строками: BLE-отчёт занимает не более 16
 * байт, а одно физическое нажатие кнопки могут описывать до четырёх отчётов. */
#define SYS_CODE_MAX       16
#define SYS_CODES_PER_ACTION 4

typedef struct {
    uint8_t len[SYS_CODES_PER_ACTION];               /* 0 = свободный слот */
    uint8_t data[SYS_CODES_PER_ACTION][SYS_CODE_MAX];
} sysdash_action_t;

typedef struct {
    char addr[18];        /* "AA:BB:CC:DD:EE:FF", всегда хранится в верхнем регистре */
    char name[32];        /* пользовательская метка; пусто = рекламируемое имя */
    char adv_name[24];    /* последнее рекламируемое имя */
    sysdash_action_t cmd[ACT_COUNT];  /* полезные нагрузки, означающие открыть/закрыть/стоп */
    uint8_t addr_type;    /* тип BLE-адреса, с которым рекламируется пир */
    bool transport_ble;   /* true: LE-связь, false: BR/EDR */
} sysdash_device_t;

/* Загружает NVS в RAM, применяя заводские значения при первом запуске. */
esp_err_t settings_init(void);

/* Снимки; безопасны из любой задачи. */
void settings_wifi(sysdash_wifi_cfg_t *out);
void settings_ntp(sysdash_ntp_cfg_t *out);
void settings_apn(sysdash_apn_cfg_t *out);
uint8_t settings_gprs_auto(void);
esp_err_t settings_set_gprs_auto(uint8_t on);
uint8_t settings_time_source(void);   /* 0=NTP, 1=NITZ, 2=оба (приоритет NTP) */
esp_err_t settings_set_time_source(uint8_t src);
uint16_t settings_wire_loop_r(void);
esp_err_t settings_set_wire_loop_r(uint16_t r);
void settings_inputs(sysdash_inputs_t *out);
void settings_calls(sysdash_call_t *out, int *count);
size_t settings_devices(sysdash_device_t *out, size_t max);
void settings_bt_names_get(char out[BT_CMD_CUSTOM_COUNT][BT_CMD_NAME_LEN]);
esp_err_t settings_bt_names_set(char names[BT_CMD_CUSTOM_COUNT][BT_CMD_NAME_LEN]);

/* Проверяет, сохраняет в RAM и фиксирует в NVS. */
esp_err_t settings_set_wifi(const sysdash_wifi_cfg_t *cfg);
esp_err_t settings_set_ntp(const sysdash_ntp_cfg_t *cfg);
esp_err_t settings_set_apn(const sysdash_apn_cfg_t *cfg);
esp_err_t settings_set_inputs(const sysdash_inputs_t *cfg);
esp_err_t settings_add_call(const sysdash_call_t *call);

/* Заменяет устройство компактно; для нового адреса нужен свободный слот. */
esp_err_t settings_save_device(const sysdash_device_t *dev);
esp_err_t settings_delete_device(const char *addr);
/* Индекс устройства или -1; заполняет `out`, если он передан. */
int       settings_find_device(const char *addr, sysdash_device_t *out);

/* Записывает значения по умолчанию, заданные при компиляции, обратно в NVS. */
esp_err_t settings_factory_reset(void);

/* Заводские значения, доступные API для отчёта. */
void settings_factory_wifi(sysdash_wifi_cfg_t *out);
void settings_factory_ntp(sysdash_ntp_cfg_t *out);
void settings_factory_apn(sysdash_apn_cfg_t *out);

/* Приводит "aa:bb:cc:dd:ee:ff" к верхнему регистру в `out`. */
bool settings_normalize_addr(const char *addr, char *out, size_t out_size);

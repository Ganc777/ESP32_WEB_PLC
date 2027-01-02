/*
 * sysdash — Bluetooth LE: таблица устройств, настоящее сопряжение (связывание),
 * захват полезной нагрузки для трёх команд и светофор.
 *
 * Сборка для ESP32-S3 поддерживает только BLE (в ESP-IDF нет поддержки
 * Classic для этой цели), поэтому здесь всё на NimBLE: рекламируется наш
 * собственный сервис дашборда, сохранённые устройства подключаются как
 * GATT-клиенты, а каждое их уведомление сопоставляется с выученными командами.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_config.h"
#include "esp_err.h"
#include "settings.h"

#define BT_MAX_ROWS (SYS_MAX_BT_DEVICES + 16)

/* Ход сопряжения для одного адреса, передаваемый на страницу. */
typedef enum {
    BT_PAIR_IDLE = 0,
    BT_PAIR_CONNECTING,
    BT_PAIR_SECURING,
    BT_PAIR_PAIRED,
    BT_PAIR_FAILED,
} bt_pair_state_t;

/* Одна строка таблицы Bluetooth. */
typedef struct {
    char addr[18];
    char name[36];
    char adv_name[24];
    bool saved;                /* сохраняется в NVS вместе со всеми тремя командами */
    bool bonded;               /* в стеке есть связка для этого пира */
    bool confirmed;            /* связь сейчас установлена и зашифрована */
    bool encrypted;            /* эта связь зашифрована (стек только с SC: значит, SC) */
    bool pairable;             /* подключаемый рекламодатель, ещё не связан */
    bool seen;                 /* слышен во время последнего сканирования */
    bool connected;
    uint8_t addr_type;         /* тип BLE-адреса (публичный/случайный) */
    bool is_ble;               /* здесь всегда true; оставлено для интерфейса */
    int8_t rssi;
    int8_t adv_rssi;
    bool has_battery;
    uint8_t battery;
    /* Представление сохранённых команд в виде строк ("07 F4 E1 15|02 00"); само
     * сохранённое значение — сырые байты в настройках. */
    char cmd[CFG_ACT_COUNT][96];
    uint32_t events;
    uint32_t last_event_s;
    bt_pair_state_t pair_state;
    char pair_error[96];
} bt_device_info_t;

typedef struct {
    bool enabled;
    uint8_t state;      /* 0 — выкл., 1 — запуск, 2 — сканирование, 3 — готово */
    char addr[18];
    char name[32];
    uint8_t subscribers;  /* телефоны, подписанные на наш поток дашборда */
    uint8_t links;        /* исходящие связи с устройствами */
    uint8_t bonded;       /* связки, сохранённые в NVS */
    int8_t tx_power;
    bool scanning;        /* радио сейчас слушает */
    uint16_t seen;        /* устройства, слышанные недавно */
    uint16_t scan_age_s;  /* секунд с последней рекламы */
} bt_status_t;

/* Последнее событие светофора. Страница на мгновение мигает панелью при
 * каждом новом `seq`, поэтому светофор по замыслу кратковременный. */
typedef struct {
    uint8_t action;     /* CFG_ACT_* */
    bool matched;
    uint32_t seq;
    uint32_t uptime_s;
    char addr[18];
    char device[40];
} bt_light_t;

/* Одно захваченное уведомление (этап «выучить команду»). */
typedef struct {
    uint8_t state;      /* 0 — ожидание, 1 — взведено (ждём), 2 — готово, 3 — таймаут */
    char value[65];     /* печатная форма */
    char hex[3 * 65];
} bt_capture_t;

void     bt_init(void);
void     bt_get_status(bt_status_t *out);

/* Строки таблицы: сначала сохранённые устройства, затем живые находки. */
size_t   bt_list_devices(bt_device_info_t *out, size_t max);

/* Устройства, которые можно спарить прямо сейчас (подключаемые, не связаны, не сохранены). */
size_t   bt_list_candidates(bt_device_info_t *out, size_t max);

esp_err_t bt_scan_start(uint32_t duration_ms);
/* Сканировать непрерывно до выключения: используется, пока открыт диалог «добавить
 * устройство», чтобы список был живым, даже когда все сохранённые устройства уже подключены. */
void bt_scan_hold(bool on);
/* Полное включение/выключение радио со страницы: выключение освобождает эфир для Wi-Fi. */
void      bt_set_enabled(bool on);
bool      bt_is_enabled(void);
/* OTA: дождаться фактической остановки BLE (scan/connect/links закрыты). */
bool      bt_wait_quiescent(uint32_t timeout_ms);
/* Пир ничего не ответил при обмене ключами SC: пульт только с устаревшим сопряжением (legacy). */
bool      bt_is_legacy_only(const char *addr);
bool      bt_is_scanning(void);
/* Сколько рекламодателей последнее сканирование реально услышало (диагностика). */
size_t    bt_seen_count(void);

/* Настоящее сопряжение: подключиться, выполнить SMP (Just Works), сохранить связку в NVS. */
esp_err_t bt_pair_start(const char *addr);
void      bt_pair_cancel(const char *addr);
/* Ход сопряжения для конкретного адреса (BT_PAIR_IDLE, когда ничего не выполняется). */
bt_pair_state_t bt_pair_state(const char *addr, char *err, size_t err_size);

/* Удаляет связку (и связь) для адреса. */
esp_err_t bt_unpair(const char *addr);

/* Забывает все сохранённые связки (заводской сброс). Выполняется задачей BLE. */
void      bt_wipe_bonds(void);
bool      bt_is_bonded(const char *addr);

esp_err_t bt_connect(const char *addr);
esp_err_t bt_disconnect(const char *addr);
bool      bt_is_connected(const char *addr);
/* Тип адреса, с которым рекламируется пир (0 — публичный, 1 — случайный, ...). */
uint8_t   bt_addr_type(const char *addr);

/* Обучение командам: взвести окно, затем опрашивать полезную нагрузку. */
esp_err_t bt_capture_arm(const char *addr);
void      bt_capture_cancel(const char *addr);
void      bt_capture_get(const char *addr, bt_capture_t *out);

/* Запись кода в UI: на время обучения старые команды этого пульта не выполняются. */
void      bt_learn_begin(const char *addr);
void      bt_learn_end(void);
uint32_t  bt_last_seq(void);

void      bt_get_light(bt_light_t *out);
/* Человеческое имя адреса (сохранённое имя, рекламируемое имя или сам адрес). */
void      bt_label_for(const char *addr, char *out, size_t out_size);

/* Адрес, под которым нужно сохранить устройство (identity-адрес, когда пир
 * использует вращающийся приватный адрес); иначе — заданный адрес. */
void      bt_preferred_addr(const char *addr, char *out, size_t out_size);

/* Помощники хранения команд: сырые байты <-> представление "07 F4 E1 15|02 00". */
bool      bt_cmd_exists(const sysdash_action_t *act);
void      bt_cmd_to_text(const sysdash_action_t *act, char *out, size_t out_size);
int       bt_cmd_parse(const char *text, sysdash_action_t *act);

typedef struct {
    char addr[18];
    char name[24];
    int8_t rssi;
    uint8_t addr_type;
    bool connectable;
    bool bonded;
    uint16_t appearance;   /* 0x03C2 = мышь; переживает смену адреса */
    bool hid;              /* рекламирует службу HID */
    uint32_t age_s;
} bt_seen_t;

typedef struct {
    char addr[18];
    uint8_t addr_type;
} bt_bond_t;

#define BT_LAST_PAYLOADS 1024

typedef struct {
    char addr[18];
    char hex[65];      /* печатная форма; текст не хранится (мало памяти) */
    uint32_t uptime_ms;
    uint32_t seq;
    int8_t   mapped;   /* action по сохранённым кодам без фильтра; -1 = нет */
    int8_t   fired;    /* action, реально прошедший фильтр; -1 = нет */
    uint8_t  leading;  /* прошёл бы фильтр начала серии */
    uint8_t  cooled;   /* прошёл бы фильтр повторного срабатывания */
    uint8_t  len;      /* длина payload в байтах */
} last_payload_t;

/* Сырые уведомления, реально принятые радио (последние в конце). */
size_t bt_last_payloads(last_payload_t *out, size_t max);

/* Диагностика: всё, что услышал сканер, и сохранённые связки. */
size_t bt_dump_seen(bt_seen_t *out, size_t max);
size_t bt_dump_bonds(bt_bond_t *out, size_t max);
int bt_diag(char *out, size_t out_size);

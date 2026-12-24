//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : sysinfo.h
//--------------------------------------------------------------
// Структуры телеметрии (sys_info_t).
//==============================================================
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    TEL_SRC_NONE = 0,
    TEL_SRC_ADC_BATTERY,
} tel_source_t;

typedef struct {
    uint32_t uptime_s;
    uint16_t uptime_ms;      /* 0..999: доля текущей секунды (для точного времени событий) */
    uint32_t boot_count;
    uint8_t  reset_reason;   /* индекс в таблицу причин сброса в UI */

    /* Процессор */
    uint8_t  cores;
    uint16_t cpu_mhz;
    float    load_total;   /* проценты 0..100 за последнее окно выборки */
    float    load[2];      /* по ядрам */

    /* Память */
    uint32_t heap_free, heap_min_free, heap_total;
    uint32_t inner_free, inner_total, inner_largest;
    uint32_t psram_free, psram_total, psram_largest;
    uint32_t psram_chip;   /* физический объём PSRAM (чип), байты */
    float    heap_frag;

    /* Флэш + прошивка */
    uint32_t flash_size;
    char     app_version[32];
    char     idf_version[32];

    /* Температура */
    float    temp_cpu;
    bool     temp_valid;

    /* Питание: делитель батареи T-Call, в милливольтах и процентах */
    tel_source_t sensor_source;
    bool     sensor_valid;
    float    bus_voltage;      /* напряжение батареи, В */
    uint16_t battery_mv;       /* напряжение батареи, мВ (0 = нет показаний) */
    uint8_t  battery_pct;      /* оценка 0..100 для Li-ion элемента */
    float    current_ma;       /* на этой плате всегда 0 */
    float    power_mw;         /* на этой плате всегда 0 */

    /* Соединение Wi-Fi */
    bool     wifi_connected;
    int8_t   wifi_rssi;
    uint8_t  wifi_channel;
    int8_t   wifi_noise;
    char     wifi_ssid[33];
    char     wifi_ip[16];

    /* Состояние Bluetooth */
    uint8_t  bt_state;
    uint8_t  bt_links;
    uint8_t  bt_subs;

    /* Часы: состояние NTP и локальное настенное время */
    bool     time_valid;
    uint16_t time_year;
    uint8_t  time_month;
    uint8_t  time_day;
    uint32_t time_local_hms;   /* секунды с локальной полуночи */
    int16_t  time_tz_min;
    uint32_t time_last_sync_s; /* аптайм последней синхронизации, 0 = никогда */
    uint32_t time_next_sync_s;
    uint8_t  time_source;      /* 0=нет, 1=NTP, 2=HTTP (модем/оператор) */
    bool     time_stale;       /* valid, но с последней синхронизации > 72 ч */
    char     time_server[64];  /* текущий NTP-сервер (для карточки синхронизации) */

    /* Задачи */
    uint16_t task_count;
    uint16_t task_running;
} sys_info_t;

esp_err_t telemetry_init(void);
void      telemetry_get(sys_info_t *out);

/* Только батарея, без выборки нагрузки ЦП, которую выполняет telemetry_get():
 * страница SIM опрашивает её каждую секунду рядом с /api/status. */
void      telemetry_battery(uint16_t *mv, uint8_t *pct, bool *valid);

/* Сырое чтение ADC1 свободного GPIO (34/35/36/39) в милливольтах, усреднённое; -1 при
 * ошибке. Общий с аналоговыми входными блоками логического движка. */
int       telemetry_adc1_mv(int gpio);

/* Формирует документ состояния, используемый /api/status и BLE-потоком.
 * Возвращает длину или -1, если буфер слишком мал. */
int       telemetry_to_json(const sys_info_t *info, char *dst, size_t dst_size);

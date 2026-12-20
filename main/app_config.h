//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// File    : app_config.h
//--------------------------------------------------------------
// Заводские конфиги: пины, UUID BLE, APN, версия, лимиты.
//==============================================================
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Wi-Fi станция: заводские значения по умолчанию, используемые при первой
 * загрузке и командой «сброс к заводским». Текущие значения живут в NVS (settings.c). ---- */
#define CFG_WIFI_SSID        "YOUR_WIFI_SSID"
#define CFG_WIFI_PASSWORD    "YOUR_WIFI_PASSWORD"
#define CFG_WIFI_MAX_RETRY   8
#define CFG_NET_WDT_SEC       600  /* сторож сети: Wi‑Fi нет дольше — программный esp_restart */
#define CFG_WIFI_USE_DHCP    0      /* 0: статический адрес, дашборд держит один IP */

/* ---- Статический IPv4 по умолчанию. .153, а не .152 у sysdash: оба дашборда
 * могут жить в одной сети, не воюя за один адрес. ---- */
#define CFG_IP_ADDR          "192.168.1.153"
#define CFG_IP_GW            "192.168.1.1"
#define CFG_IP_NETMASK       "255.255.255.0"
#define CFG_IP_DNS_MAIN      "192.168.1.1"
#define CFG_IP_DNS_BACKUP    "8.8.8.8"

/* ---- Точка доступа (SoftAP): адрес точки = адрес DHCP-сервера. Телефон
 * подключается напрямую и открывает http://CFG_AP_IP. ---- */
#define CFG_AP_IP            "192.168.4.1"

#define CFG_HTTP_PORT        80

/* ---- Время: SNTP из пула, отображается с настраиваемым смещением UTC ---- */
#define CFG_NTP_ENABLED        1
#define CFG_NTP_SERVER         "pool.ntp.org"
#define CFG_NTP_TZ_OFFSET_MIN  180        /* Европа/Москва = UTC+3 */
#define CFG_NTP_SYNC_MIN       60         /* период повторной синхронизации, минуты */

/* Период задачи часов: перерисовывает дисплей и переустанавливает SNTP по расписанию. */
#define CFG_TIME_TICK_MS       1000

/* ---- Идентификация ---- */
#define CFG_DEVICE_NAME      "tcalldash"
#define CFG_FW_VERSION       "2.51.3"
#define CFG_BLE_NAME_PREFIX  "TCALL-"  /* полное имя: TCALL-<6 hex MAC-адреса> */
#define CFG_BT_ID_RADIO      "TCALL-000000"  /* запасной вариант, когда MAC неизвестен */

/* ---- Системная телеметрия ---- */
#define CFG_TELEMETRY_MS     1000   /* период выборки JSON */
#define CFG_HISTORY_LEN      300    /* выборок, хранимых в RAM для графиков */

/* ---- Измерение батареи ----------------------------------------------------
 * T-Call V1.4 подаёт ячейку 18650/LiPo через делитель 100к/100к на GPIO35
 * (ADC1, канал 7). У ESP32 нет встроенного датчика температуры, поэтому
 * страница System показывает «—» вместо того, чтобы выдумывать значение. */
#define CFG_ADC_BAT_UNIT       0    /* 0 = ADC_UNIT_1; 1 означал бы ADC2 (GPIO27, непригоден при Wi-Fi) */
#define CFG_ADC_BAT_CHANNEL    7
#define CFG_ADC_BAT_GPIO       35
#define CFG_ADC_BAT_ATTEN      3    /* adc_atten_t: 3 = 12 дБ, 0..3,1 В на выводе */
#define CFG_BAT_DIVIDER        2.0f
/* Одноточечная калибровка по мультиметру: дашборд показывал 4,28 В при
 * фактических 4,18 В (+2,4 %), поэтому вычисленное напряжение масштабируется вниз. */
#define CFG_BAT_CAL            0.9766f
#define CFG_BAT_FULL_MV        4200
#define CFG_BAT_EMPTY_MV       3300

/* ---- Менеджер питания IP5306 (T-Call V1.4): заряжает ячейку, буст 5 В ----
 * Микросхема висит на I2C по адресу 0x75; её буст нужно держать включённым,
 * иначе при падении нагрузки она отключится и SIM800L умрёт посреди сессии. */
#define CFG_IP5306_I2C_PORT    0
#define CFG_IP5306_SDA_GPIO    21
#define CFG_IP5306_SCL_GPIO    22
#define CFG_IP5306_ADDR        0x75
#define CFG_IP5306_REG_CTL0    0x00
#define CFG_IP5306_REG_LEVEL   0x78

/* Синий светодиод: GND -> LED -> R19 2К -> GPIO13, поэтому уровень 1 зажигает его. */
#define CFG_LED_GPIO           13

/* ---- ЦАП (ESP32 DAC, GPIO25) ----
 * 8-битный DAC не rail-to-rail и не точен: при коде 255 фактическое напряжение
 * на выходе ниже 3,3 В (зависит от VDD3P3_RTC и нагрузки). Чтобы блок «ЦАП»
 * отдавал заявленные мВ, укажите здесь измеренное напряжение полной шкалы:
 * поставьте 3300 мВ, измерьте выход мультиметром и впишите измеренное значение.
 * Например, если при 3300 мВ на выходе ~2500 мВ — поставьте 2500. */
#define CFG_DAC_FULLSCALE_MV    3300

/* ---- Модем SIM800L (распиновка T-Call V1.4) -------------------------------
 * Собственное питание модуля коммутируется линией POWER (GPIO23); PWRKEY —
 * активный низкий, нужен импульс ~1,2 с; RST — активный низкий. UART 115200 8N1.
 * GPIO32/33 (DTR/RI) намеренно не трогаем: высокий DTR держит модем
 * бодрствующим, что и нужно постоянно включённому дашборду. */
#ifndef CFG_MODEM_UART
#define CFG_MODEM_UART          1
#endif
/* Этот комплект — клон (ANTS MAKE AM-036 "TTGO T-Call V1.4"): его UART SIM800L
 * разведён наоборот по сравнению со схемой LilyGO. TX=27 / RX=26 — то, на что
 * модуль реально отвечает; драйвер всё равно пробует противоположный порядок
 * как запасной вариант для оригинальных плат LilyGO. */
#define CFG_MODEM_TX_GPIO       27   /* ESP32 -> RXD SIM800L (разводка клона) */
#define CFG_MODEM_RX_GPIO       26   /* TXD SIM800L -> ESP32 (разводка клона) */
#define CFG_MODEM_POWER_GPIO    23   /* высокий = модуль запитан */
#define CFG_MODEM_PWRKEY_GPIO   4    /* активный низкий, импульс 1,2 с */
#define CFG_MODEM_RST_GPIO      5    /* активный низкий */
#define CFG_MODEM_DTR_GPIO      32   /* низкий держит модуль бодрствующим */
#define CFG_MODEM_BAUD          115200
/* Включать модем при загрузке. Теперь безопасно, так как на шине 5 В стоит
 * электролит 1000 мкФ: пусковой ток SIM800L (~2 А) раньше срабатывал у IP5306
 * и ронял всю шину на батарею. */
#define CFG_MODEM_AUTO_POWER    1
/* Задержка перед первым автовключением: сначала устаканиваются буст и
 * конденсатор, поэтому пусковой ток поглощает конденсатор, а не IP5306. */
#define CFG_MODEM_POWER_DELAY_MS 3000
#define CFG_MODEM_POLL_MS       5000 /* фоновое обновление: CSQ, регистрация, батарея */
/* Сколько SMS держим в памяти SIM: при заполнении (~15–20) новые перестают
 * приходить, поэтому лишние (самые старые) удаляем автоматически. */
#define CFG_SMS_KEEP            13
#define CFG_MODEM_BOOT_WAIT_MS  3500 /* после импульса PWRKEY, перед AT */
#define CFG_MODEM_APN_DEFAULT   "internet"   /* APN по умолчанию MegaFon GPRS/EDGE */
#define CFG_MODEM_APN_USER_DEFAULT ""   /* логин APN (пусто — без авторизации) */
#define CFG_MODEM_APN_PASS_DEFAULT ""   /* пароль APN */
#define CFG_SPEED_URL_DEFAULT   "http://example.com/"  /* ссылка проверки скорости через модем */
/* Период проверки живости GPRS-bearer'а (AT+SAPBR=2,1), минут; 1…1440. */
#define CFG_GPRS_CHECK_MIN_DEFAULT 5
/* Радиус петли разворота провода в редакторе логики, px (и порог петли |ΔY|<R). */
#define CFG_WIRE_LOOP_R_DEFAULT 30

/* ---- Bluetooth (только BLE: переиспользуются UI SysDash и стек NimBLE) ---- */
#define CFG_BT_MAX_SUBSCRIBERS  2
#define CFG_BT_MAX_BONDS        8
#define CFG_BT_MAX_CONNECTIONS  6
#define CFG_BT_MAX_EVENTS       1000
#define CFG_BT_TX_POWER         3
#define CFG_ACT_COUNT           3

/* У ESP32 есть аппаратный Bluetooth Classic, но эта прошивка оставляет
 * только BLE-стек NimBLE из SysDash: один радио-стек, проверенное поведение. */
#define CFG_NUS_SVC_UUID        "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define CFG_NUS_RX_UUID         "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
#define CFG_NUS_TX_UUID         "6e400003-b5a3-f393-e0a9-e50e24dcca9e"

/* ---- Журнал событий ---- */
typedef enum {
    EVT_BUTTON,
    EVT_BATTERY,
    EVT_CONNECT,
    EVT_DISCONNECT,
    EVT_ACTION,
    EVT_ERROR,     /* ошибка: например, не удалась синхронизация времени */
} event_kind_t;

/* Именованный sysdash_event_t: простой `event_t` конфликтует с typedef из lwIP. */
typedef struct {
    uint32_t id;
    event_kind_t kind;
    uint32_t uptime_s;
    uint16_t uptime_ms;   /* 0..999: сотые доли для таблицы событий */
    char device[32];
    char source[24];
    char message[96];
    int16_t value;
} sysdash_event_t;

/* Сохраняемая запись устройства — sysdash_device_t из settings.h (та же раскладка,
 * что и в SysDash: адрес, метка, три выученные полезные нагрузки). */

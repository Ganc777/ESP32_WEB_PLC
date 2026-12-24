//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : wifi_net.h
//--------------------------------------------------------------
// Программный интерфейс Wi-Fi.
//==============================================================
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define WIFI_STATE_OFF        0
#define WIFI_STATE_CONNECTING 1
#define WIFI_STATE_CONNECTED  2
#define WIFI_STATE_FAILED     3

typedef struct {
    bool connected;
    char ssid[33];
    char ip[16];
    char gw[16];
    char mask[16];
    char mac[18];
    char bssid[18];
    int8_t rssi;
    int8_t noise_floor;
    uint8_t channel;
    bool static_ip;
    uint8_t state;  /* WIFI_STATE_* */
    uint32_t connect_count;
    uint32_t disconnect_count;
} wifi_stats_t;

/* Запускает станцию с сохранённой конфигурацией. */
esp_err_t wifi_start(void);

/* Заполняет `out` текущим снимком. Потокобезопасно. */
void wifi_get_stats(wifi_stats_t *out);

/* Точка доступа: включена ли, её SSID и IP (например, 192.168.4.1).
 * Нужно странице, чтобы подсказать адрес для прямого подключения с телефона. */
void wifi_get_ap_info(bool *enabled, char *ssid, size_t ssid_cap, char *ip, size_t ip_cap);

/* Применяет сохранённую конфигурацию к работающему драйверу: задаёт SSID и
 * пароль, а при статическом режиме повторно применяет адрес, затем переподключается. */
esp_err_t wifi_apply(void);

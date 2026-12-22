//==============================================================
// ESP32_WEB_PLC — доступность интернета по Wi-Fi и PPP
//--------------------------------------------------------------
// Проверяет TCP-соединением до внешних адресов через КАЖДЫЙ канал
// отдельно (SO_BINDTODEVICE) и выбирает основной канал не по факту
// ассоциации Wi-Fi, а по реальной доступности интернета.
//==============================================================
#pragma once

#include <stdbool.h>

typedef enum {
    NET_HEALTH_NONE = 0,
    NET_HEALTH_WIFI = 1,
    NET_HEALTH_PPP  = 2,
} net_health_primary_t;

void net_health_init(void);

/* Текущий канал с подтверждённым интернетом (Wi-Fi приоритетнее PPP).
 * NET_HEALTH_NONE — интернета нет ни по одному каналу. */
net_health_primary_t net_health_active(void);
const char *net_health_active_name(void);
bool net_health_wifi_ok(void);
bool net_health_ppp_ok(void);

/* Разбудить проверку немедленно (после получения/потери IP на PPP). */
void net_health_wake(void);

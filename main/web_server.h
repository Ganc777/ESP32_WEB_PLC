/*
 * sysdash — HTTP API and the embedded dashboard page.
 */
#pragma once

#include "esp_err.h"

/* Registers every handler and starts the server on CFG_HTTP_PORT. */
esp_err_t web_server_start(void);

/* How long the current request has been running, in microseconds (0 = idle).
 * Used by the watchdog: a request that never finishes means the server is stuck
 * (typically the radio starving Wi-Fi), and only a restart brings it back. */
int64_t web_request_busy_us(void);

/* Отметить начало/конец HTTP-запроса для сторожа (web_watchdog): пока запрос
 * не завершён дольше 30 с, плата перезагружается. Нужно вызывать в начале
 * обработчиков, которые могут ждать мьютексы (логика, бэкап). */
void web_request_begin(void);
void web_request_end(void);
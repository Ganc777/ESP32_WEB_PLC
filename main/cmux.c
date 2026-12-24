//==============================================================
// Проект tcalldash — ESP32_WEB_PLC
// Файл    : cmux.c
//--------------------------------------------------------------
// Базовый мультиплексор GSM 07.10 (SIM800 AT+CMUX=0).
// Кадр: F9 | адрес | управление | длина | данные | FCS | F9
//   адрес: EA=1, CR=1 для команды DTE->DCE, CR=0 для ответа DCE->DTE
//   FCS : CRC-8 (отражённый полином 0xE0), начальное значение 0xFF, передаётся как 0xFF - crc
//   прозрачного экранирования в базовом варианте нет (проверено на SIM800 R14.18).
// Задача RX владеет входом UART; DLCI1 идёт в буфер AT-потока, DLCI2 идёт
// в колбэк данных PPP.
//==============================================================
#include "cmux.h"

#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "driver/uart.h"
#include "app_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"

static const char *TAG = "cmux";

#define CMUX_UART  ((uart_port_t)CFG_MODEM_UART)
#define CMUX_FLAG  0xF9
#define CMUX_UIH   0xEF
#define CMUX_SABM  0x2F
#define CMUX_UA    0x63
#define CMUX_PF    0x10
#define CMUX_AT_FIFO 1536

static bool s_initialized;
static volatile bool s_active;
static volatile bool s_task_idle;
static StreamBufferHandle_t s_at_rx;
static SemaphoreHandle_t s_tx_mutex;
static EventGroupHandle_t s_events;
static cmux_data_cb_t s_data_cb;
static bool s_ppp_route;

/* Состояние парсера (принадлежит задаче RX, сбрасывается в cmux_activate). */
enum {
    RX_WAIT_FLAG = 0,   /* игнорировать до первого F9 */
    RX_AFTER_FLAG,      /* F9 увиден; следующий не-F9 — адрес */
    RX_CTRL,
    RX_LEN1,
    RX_LEN2,
    RX_DATA,
    RX_FCS,
    RX_CLOSE,
};
static int s_rx_state = RX_WAIT_FLAG;
static uint8_t s_rx_addr, s_rx_ctrl, s_rx_len1, s_rx_fcs;
static size_t s_rx_len, s_rx_got;
static uint8_t s_rx_data[320];

static uint8_t cmux_fcs(const uint8_t hdr[4])
{
    uint8_t crc = 0xFF;
    for (int i = 1; i < 4; i++) {
        crc ^= hdr[i];
        for (int j = 0; j < 8; j++) {
            crc = (crc & 1) ? (uint8_t)((crc >> 1) ^ 0xE0) : (uint8_t)(crc >> 1);
        }
    }
    return (uint8_t)(0xFF - crc);
}

/* Отправить один короткий кадр (len <= 127). addr уже содержит EA/CR/DLCI. */
static void cmux_send_frame_addr(uint8_t addr, uint8_t ctrl, const uint8_t *data, size_t len)
{
    if (len > 127) {
        len = 127;
    }
    uint8_t hdr[4] = { CMUX_FLAG, addr, ctrl, (uint8_t)((len << 1) | 1) };
    uint8_t tail[2] = { cmux_fcs(hdr), CMUX_FLAG };
    if (s_tx_mutex) {
        xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    }
    uart_write_bytes(CMUX_UART, hdr, sizeof(hdr));
    if (len > 0) {
        uart_write_bytes(CMUX_UART, data, len);
    }
    uart_write_bytes(CMUX_UART, tail, sizeof(tail));
    if (s_tx_mutex) {
        xSemaphoreGive(s_tx_mutex);
    }
}

void cmux_send_data(uint8_t dlci, const uint8_t *data, size_t len)
{
    if (!s_active || !data) {
        return;
    }
    const uint8_t addr = (uint8_t)((dlci << 2) | 0x03);
    size_t off = 0;
    while (off < len) {
        size_t n = len - off;
        if (n > 127) {
            n = 127;
        }
        cmux_send_frame_addr(addr, CMUX_UIH, data + off, n);
        off += n;
    }
}

void cmux_set_data_callback(cmux_data_cb_t cb)
{
    s_data_cb = cb;
}

static void cmux_dispatch(uint8_t addr, uint8_t ctrl, const uint8_t *data, size_t len)
{
    const uint8_t dlci = addr >> 2;
    /* SABM от модема (DCE) — ответить UA с адресом ответа (CR=0). */
    if ((ctrl & 0xEF) == CMUX_SABM && len == 0) {
        cmux_send_frame_addr((uint8_t)((dlci << 2) | 0x01), (uint8_t)(CMUX_UA | CMUX_PF), NULL, 0);
        return;
    }
    /* UA (с PF или без) для нашего SABM. */
    if ((ctrl == 0x73 || ctrl == 0x63) && len == 0) {
        if (dlci < 24 && s_events) {
            xEventGroupSetBits(s_events, (EventBits_t)(1u << dlci));
        }
        return;
    }
    if ((ctrl & 0xEF) != CMUX_UIH) {
        return;   /* RR/RNR/REJ/MSC/... мы не используем */
    }
    if (s_ppp_route) {
        /* После ATD*99# SIM800 отдаёт PPP на DLCI1 (большой буфер 16K),
         * а AT-команды и URC — на DLCI2. */
        if (dlci == 1) {
            if (len > 0 && s_data_cb) {
                s_data_cb(data, len);
            }
        } else if (dlci == 2) {
            if (len > 0 && s_at_rx) {
                xStreamBufferSend(s_at_rx, data, len, pdMS_TO_TICKS(20));
            }
        }
        return;
    }
    if (dlci == 1) {
        if (len > 0 && s_at_rx) {
            xStreamBufferSend(s_at_rx, data, len, pdMS_TO_TICKS(20));
        }
    }
    /* В обычном AT-режиме DLCI2 может дублировать URC — игнорируем. */
}

static void cmux_rx_byte(uint8_t b)
{
    switch (s_rx_state) {
    case RX_WAIT_FLAG:
        if (b == CMUX_FLAG) {
            s_rx_state = RX_AFTER_FLAG;
        }
        break;
    case RX_AFTER_FLAG:
        if (b == CMUX_FLAG) {
            break;   /* повторный флаг */
        }
        if ((b & 0x01) == 0) {
            s_rx_state = RX_WAIT_FLAG;
            break;
        }
        s_rx_addr = b;
        s_rx_state = RX_CTRL;
        break;
    case RX_CTRL:
        s_rx_ctrl = b;
        s_rx_state = RX_LEN1;
        break;
    case RX_LEN1:
        s_rx_len1 = b;
        if (b & 0x01) {
            s_rx_len = (size_t)(b >> 1);
            s_rx_got = 0;
            s_rx_state = s_rx_len ? RX_DATA : RX_FCS;
        } else {
            s_rx_state = RX_LEN2;
        }
        break;
    case RX_LEN2:
        if ((b & 0x01) == 0) {
            s_rx_state = RX_WAIT_FLAG;
            break;
        }
        s_rx_len = (size_t)(s_rx_len1 >> 1) | ((size_t)b << 7);
        s_rx_got = 0;
        s_rx_state = s_rx_len ? RX_DATA : RX_FCS;
        break;
    case RX_DATA:
        if (s_rx_got < sizeof(s_rx_data)) {
            s_rx_data[s_rx_got] = b;
        }
        s_rx_got++;
        if (s_rx_got >= s_rx_len) {
            s_rx_state = RX_FCS;
        }
        break;
    case RX_FCS:
        s_rx_fcs = b;
        s_rx_state = RX_CLOSE;
        break;
    case RX_CLOSE:
        if (b == CMUX_FLAG) {
            if (s_rx_len <= sizeof(s_rx_data)) {
                cmux_dispatch(s_rx_addr, s_rx_ctrl, s_rx_data, s_rx_len);
            }
            s_rx_state = RX_AFTER_FLAG;
        } else {
            s_rx_state = RX_WAIT_FLAG;
        }
        break;
    default:
        s_rx_state = RX_WAIT_FLAG;
        break;
    }
}

static void cmux_rx_task(void *arg)
{
    (void)arg;
    uint8_t buf[256];
    for (;;) {
        if (!s_active) {
            s_task_idle = true;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        s_task_idle = false;
        const int n = uart_read_bytes(CMUX_UART, buf, sizeof(buf), pdMS_TO_TICKS(100));
        if (n <= 0) {
            continue;
        }
        for (int i = 0; i < n; i++) {
            if (!s_active) {
                break;
            }
            cmux_rx_byte(buf[i]);
        }
    }
}

void cmux_init(void)
{
    if (s_initialized) {
        return;
    }
    s_tx_mutex = xSemaphoreCreateMutex();
    s_at_rx = xStreamBufferCreate(CMUX_AT_FIFO, 1);
    s_events = xEventGroupCreate();
    if (!s_tx_mutex || !s_at_rx || !s_events) {
        ESP_LOGE(TAG, "no memory for CMUX state");
        return;
    }
    s_task_idle = true;
    if (xTaskCreate(cmux_rx_task, "cmux", 3072, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no task for CMUX");
        return;
    }
    s_initialized = true;
}

bool cmux_is_active(void)
{
    return s_active;
}

void cmux_activate(void)
{
    if (!s_initialized) {
        return;
    }
    s_rx_state = RX_WAIT_FLAG;
    s_rx_len = s_rx_got = 0;
    s_ppp_route = false;
    s_task_idle = false;
    if (s_at_rx) {
        xStreamBufferReset(s_at_rx);
    }
    s_active = true;
}

void cmux_stop(void)
{
    if (!s_active) {
        return;
    }
    s_active = false;
    const int64_t deadline = esp_timer_get_time() + 1500000LL;
    while (!s_task_idle && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!s_task_idle) {
        ESP_LOGW(TAG, "RX task did not park in time");
    }
}

bool cmux_open(uint8_t dlci, uint32_t timeout_ms)
{
    if (!s_active || !s_events) {
        return false;
    }
    const EventBits_t bit = (EventBits_t)(1u << dlci);
    xEventGroupClearBits(s_events, bit);
    cmux_send_frame_addr((uint8_t)((dlci << 2) | 0x03), (uint8_t)(CMUX_SABM | CMUX_PF), NULL, 0);
    const EventBits_t got = xEventGroupWaitBits(s_events, bit, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    return (got & bit) != 0;
}

size_t cmux_at_read(uint8_t *dst, size_t max, uint32_t timeout_ms)
{
    if (!s_active || !s_at_rx || !dst || max == 0) {
        return 0;
    }
    TickType_t ticks = pdMS_TO_TICKS(timeout_ms);
    if (timeout_ms > 0 && ticks == 0) {
        ticks = 1;
    }
    return xStreamBufferReceive(s_at_rx, dst, max, ticks);
}

void cmux_at_write(const uint8_t *data, size_t len)
{
    if (s_active && data && len) {
        cmux_send_data(s_ppp_route ? 2 : 1, data, len);
    }
}

void cmux_set_ppp_route(bool ppp)
{
    s_ppp_route = ppp;
}

void cmux_ppp_write(const uint8_t *data, size_t len)
{
    if (s_active && s_ppp_route && data && len) {
        cmux_send_data(1, data, len);
    }
}

void cmux_at_flush(void)
{
    if (s_active && s_at_rx) {
        xStreamBufferReset(s_at_rx);
    }
}

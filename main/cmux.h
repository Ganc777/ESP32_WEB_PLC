//==============================================================
// Проект tcalldash — ESP32_WEB_PLC
// Файл    : cmux.h
//--------------------------------------------------------------
// Базовый мультиплексор GSM 07.10 для SIM800L (AT+CMUX=0).
// DLCI1 = канал AT-команд/URC, DLCI2 = канал данных PPP.
//==============================================================
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Создаёт задачу RX, потоковый буфер, мьютекс и группу событий (один раз, после uart_init). */
void cmux_init(void);

bool cmux_is_active(void);

/* После того как вызывающий получил OK на AT+CMUX=0 и очистил сырой UART:
 * начать диспетчеризацию кадров. Затем DLCI нужно открыть через cmux_open(). */
void cmux_activate(void);

/* Остановить диспетчеризацию, дождаться простоя задачи RX (сырой UART снова безопасен).
 * НИЧЕГО не отправляет модему (модем остаётся в режиме CMUX до сброса). */
void cmux_stop(void);

/* Рукопожатие SABM -> UA на одном DLCI. Возвращает true, если UA получен. */
bool cmux_open(uint8_t dlci, uint32_t timeout_ms);

/* Байтовый поток AT-канала (DLCI1), используемый AT-драйвером modem_sim800.c. */
size_t cmux_at_read(uint8_t *dst, size_t max, uint32_t timeout_ms);
void   cmux_at_write(const uint8_t *data, size_t len);
void   cmux_at_flush(void);

/* Сырые данные UIH на любом DLCI (например, кадры PPP на DLCI2). */
void cmux_send_data(uint8_t dlci, const uint8_t *data, size_t len);

/* Раскладка каналов SIM800 после ATD*99#: DLCI1 (буфер 16K) несёт PPP,
 * DLCI2 несёт AT-команды/URC. До PPP: DLCI1=AT, DLCI2 не используется. */
void cmux_set_ppp_route(bool ppp);
void cmux_ppp_write(const uint8_t *data, size_t len);

/* Колбэк для данных DLCI2 (вход PPP). Вызывается из задачи RX CMUX. */
typedef void (*cmux_data_cb_t)(const uint8_t *data, size_t len);
void cmux_set_data_callback(cmux_data_cb_t cb);

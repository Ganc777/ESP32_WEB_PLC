//==============================================================
// tcalldash — ESP32_WEB_PLC
// File    : cmux.h
//--------------------------------------------------------------
// GSM 07.10 basic-option multiplexer for SIM800L (AT+CMUX=0).
// DLCI1 = AT command/URC channel, DLCI2 = PPP data channel.
//==============================================================
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Creates RX task, stream buffer, mutex and event group (once, after uart_init). */
void cmux_init(void);

bool cmux_is_active(void);

/* After the caller received OK for AT+CMUX=0 and flushed the raw UART:
 * start dispatching frames. DLCIs must then be opened with cmux_open(). */
void cmux_activate(void);

/* Stop dispatching, wait until the RX task is idle (raw UART is safe again).
 * Does NOT send anything to the modem (the modem stays in CMUX mode until reset). */
void cmux_stop(void);

/* SABM -> UA handshake on one DLCI. Returns true if UA was received. */
bool cmux_open(uint8_t dlci, uint32_t timeout_ms);

/* AT channel (DLCI1) byte stream used by modem_sim800.c AT driver. */
size_t cmux_at_read(uint8_t *dst, size_t max, uint32_t timeout_ms);
void   cmux_at_write(const uint8_t *data, size_t len);
void   cmux_at_flush(void);

/* Raw UIH data on any DLCI (e.g. PPP frames on DLCI2). */
void cmux_send_data(uint8_t dlci, const uint8_t *data, size_t len);

/* SIM800 channel layout after ATD*99#: DLCI1 (16K buffer) carries PPP and
 * DLCI2 carries AT commands/URCs. Before PPP: DLCI1=AT, DLCI2 unused. */
void cmux_set_ppp_route(bool ppp);
void cmux_ppp_write(const uint8_t *data, size_t len);

/* Callback for DLCI2 payload (PPP input). Called from the CMUX RX task. */
typedef void (*cmux_data_cb_t)(const uint8_t *data, size_t len);
void cmux_set_data_callback(cmux_data_cb_t cb);

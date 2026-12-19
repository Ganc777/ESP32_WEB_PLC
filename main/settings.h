/*
 * sysdash — persisted settings: Wi-Fi station, NTP, and the Bluetooth devices.
 *
 * The compile-time values in app_config.h are the factory defaults. The first
 * boot copies them into NVS; from then on the page writes NVS, and "сброс к
 * заводским" writes the compile-time values back.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Named so it cannot collide with lwIP's `ip_info` local variables. */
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
    bool ap_enabled;       /* run a SoftAP so a phone connects directly */
    char ap_ssid[33];
    char ap_pass[65];
    char ap_ip[16];        /* SoftAP address = DHCP server address, e.g. 192.168.4.1 */
} sysdash_wifi_cfg_t;

/* Every field is capped by the firmware; out-of-range values are clamped. */
typedef struct {
    bool enabled;
    char server[64];
    int16_t tz_offset_min;  /* UTC + minutes, -720 .. +840 */
    uint32_t sync_min;      /* period, 15 .. 1440 minutes */
} sysdash_ntp_cfg_t;

/* Mobile data: the APN the SIM operator requires. Empty = no data. */
typedef struct {
    char apn[64];
    char user[32];
    char pass[32];
} sysdash_apn_cfg_t;

/* Last-entered values for the SIM card input fields (dial, USSD, SMS). */
typedef struct {
    char dial[24];
    char ussd[32];
    char sms_to[24];
} sysdash_inputs_t;

/* One finished call, newest first, persisted in NVS. */
#define SYS_MAX_CALLS 10
typedef struct {
    uint8_t dir;      /* 0 = out, 1 = in */
    char number[24];
    char ts[24];      /* local "DD.MM.YYYY HH:MM" */
    uint32_t dur_s;   /* talk seconds, 0 = no answer */
} sysdash_call_t;

/* The three actions a paired device can send. */
typedef enum {
    ACT_OPEN = 0,
    ACT_CLOSE = 1,
    ACT_STOP = 2,
    ACT_COUNT = 3,
} bt_action_t;

#define SYS_MAX_BT_DEVICES 12
/* Commands are stored as raw bytes, not strings: a BLE report is at most 16
 * bytes, and up to four reports may describe one physical button press. */
#define SYS_CODE_MAX       16
#define SYS_CODES_PER_ACTION 4

typedef struct {
    uint8_t len[SYS_CODES_PER_ACTION];               /* 0 = free slot */
    uint8_t data[SYS_CODES_PER_ACTION][SYS_CODE_MAX];
} sysdash_action_t;

typedef struct {
    char addr[18];        /* "AA:BB:CC:DD:EE:FF", always stored upper case */
    char name[32];        /* user label; empty = advertised name */
    char adv_name[24];    /* last advertised name */
    sysdash_action_t cmd[ACT_COUNT];  /* payloads that mean open/close/stop */
    uint8_t addr_type;    /* BLE address type the peer advertises with */
    bool transport_ble;   /* true: LE link, false: BR/EDR */
} sysdash_device_t;

/* Loads NVS into RAM, applying factory values on first boot. */
esp_err_t settings_init(void);

/* Snapshots; safe from any task. */
void settings_wifi(sysdash_wifi_cfg_t *out);
void settings_ntp(sysdash_ntp_cfg_t *out);
void settings_apn(sysdash_apn_cfg_t *out);
uint8_t settings_gprs_auto(void);
esp_err_t settings_set_gprs_auto(uint8_t on);
uint8_t settings_time_source(void);   /* 0=NTP, 1=NITZ, 2=both (NTP priority) */
esp_err_t settings_set_time_source(uint8_t src);
void settings_http_time(char *out, size_t cap);
esp_err_t settings_set_http_time(const char *url);
void settings_speed_url(char *out, size_t cap);
esp_err_t settings_set_speed_url(const char *url);
uint16_t settings_gprs_check_min(void);
esp_err_t settings_set_gprs_check_min(uint16_t min);
uint16_t settings_wire_loop_r(void);
esp_err_t settings_set_wire_loop_r(uint16_t r);
void settings_inputs(sysdash_inputs_t *out);
void settings_calls(sysdash_call_t *out, int *count);
size_t settings_devices(sysdash_device_t *out, size_t max);

/* Validates, stores in RAM and commits to NVS. */
esp_err_t settings_set_wifi(const sysdash_wifi_cfg_t *cfg);
esp_err_t settings_set_ntp(const sysdash_ntp_cfg_t *cfg);
esp_err_t settings_set_apn(const sysdash_apn_cfg_t *cfg);
esp_err_t settings_set_inputs(const sysdash_inputs_t *cfg);
esp_err_t settings_add_call(const sysdash_call_t *call);

/* Replaces the device compactly; a new address needs a free slot. */
esp_err_t settings_save_device(const sysdash_device_t *dev);
esp_err_t settings_delete_device(const char *addr);
/* Index of the device, or -1; fills `out` when given. */
int       settings_find_device(const char *addr, sysdash_device_t *out);

/* Writes the compile-time defaults back to NVS. */
esp_err_t settings_factory_reset(void);

/* Factory values, exposed so the API can report them. */
void settings_factory_wifi(sysdash_wifi_cfg_t *out);
void settings_factory_ntp(sysdash_ntp_cfg_t *out);
void settings_factory_apn(sysdash_apn_cfg_t *out);

/* Normalises "aa:bb:cc:dd:ee:ff" to upper case into `out`. */
bool settings_normalize_addr(const char *addr, char *out, size_t out_size);

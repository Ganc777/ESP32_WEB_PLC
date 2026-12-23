/*
 * sysdash — Bluetooth LE: the device table, real pairing (bonding), payload
 * capture for the three commands, and the traffic light.
 *
 * The ESP32-S3 build is BLE-only (ESP-IDF has no Classic support for this
 * target), so everything here is NimBLE: our own dashboard service is
 * advertised, saved devices are connected as GATT clients, and every
 * notification they send is matched against the learned commands.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_config.h"
#include "esp_err.h"
#include "settings.h"

#define BT_MAX_ROWS (SYS_MAX_BT_DEVICES + 16)

/* Pairing progress for one address, reported to the page. */
typedef enum {
    BT_PAIR_IDLE = 0,
    BT_PAIR_CONNECTING,
    BT_PAIR_SECURING,
    BT_PAIR_PAIRED,
    BT_PAIR_FAILED,
} bt_pair_state_t;

/* One row of the Bluetooth table. */
typedef struct {
    char addr[18];
    char name[36];
    char adv_name[24];
    bool saved;                /* stored in NVS with all three commands */
    bool bonded;               /* the stack holds a bond for this peer */
    bool confirmed;            /* the link is up and encrypted right now */
    bool encrypted;            /* this link is encrypted (SC-only stack: means SC) */
    bool pairable;             /* connectable advertiser, not bonded yet */
    bool seen;                 /* heard during the last scan */
    bool connected;
    uint8_t addr_type;         /* BLE address type (public/random) */
    bool is_ble;               /* always true here; kept for the UI */
    int8_t rssi;
    int8_t adv_rssi;
    bool has_battery;
    uint8_t battery;
    /* Display form of the stored commands ("07 F4 E1 15|02 00"); the stored
     * form itself is raw bytes in settings. */
    char cmd[CFG_ACT_COUNT][96];
    uint32_t events;
    uint32_t last_event_s;
    bt_pair_state_t pair_state;
    char pair_error[96];
} bt_device_info_t;

typedef struct {
    bool enabled;
    uint8_t state;      /* 0 off, 1 starting, 2 scanning, 3 ready */
    char addr[18];
    char name[32];
    uint8_t subscribers;  /* phones subscribed to our dashboard stream */
    uint8_t links;        /* outgoing links to devices */
    uint8_t bonded;       /* bonds stored in NVS */
    int8_t tx_power;
    bool scanning;        /* radio is listening right now */
    uint16_t seen;        /* devices heard recently */
    uint16_t scan_age_s;  /* seconds since the last advertisement */
} bt_status_t;

/* The last traffic-light event. The page flashes the panel for a moment on
 * every new `seq`, so the light is momentary by design. */
typedef struct {
    uint8_t action;     /* CFG_ACT_* */
    bool matched;
    uint32_t seq;
    uint32_t uptime_s;
    char addr[18];
    char device[40];
} bt_light_t;

/* One captured notification (the "learn command" step). */
typedef struct {
    uint8_t state;      /* 0 idle, 1 armed (waiting), 2 ready, 3 timeout */
    char value[65];     /* printable form */
    char hex[3 * 65];
} bt_capture_t;

void     bt_init(void);
void     bt_get_status(bt_status_t *out);

/* Table rows: saved devices first, then live discoveries. */
size_t   bt_list_devices(bt_device_info_t *out, size_t max);

/* Devices that can be paired right now (connectable, not bonded, not saved). */
size_t   bt_list_candidates(bt_device_info_t *out, size_t max);

esp_err_t bt_scan_start(uint32_t duration_ms);
/* Keep scanning until switched off: used while the "add device" dialog is open,
 * so the list is live even when every saved device is already connected. */
void bt_scan_hold(bool on);
/* Whole radio on/off from the page: off releases the air for Wi-Fi. */
void      bt_set_enabled(bool on);
bool      bt_is_enabled(void);
/* OTA: дождаться фактической остановки BLE (scan/connect/links закрыты). */
bool      bt_wait_quiescent(uint32_t timeout_ms);
/* Peer answered nothing during SC key exchange: legacy-only remote. */
bool      bt_is_legacy_only(const char *addr);
bool      bt_is_scanning(void);
/* How many advertisers the last scan actually heard (diagnostics). */
size_t    bt_seen_count(void);

/* Real pairing: connect, run SMP (just works), keep the bond in NVS. */
esp_err_t bt_pair_start(const char *addr);
void      bt_pair_cancel(const char *addr);
/* Progress for a specific address (BT_PAIR_IDLE when nothing is running). */
bt_pair_state_t bt_pair_state(const char *addr, char *err, size_t err_size);

/* Removes the bond (and the link) for an address. */
esp_err_t bt_unpair(const char *addr);

/* Forgets every stored bond (factory reset). Executed by the BLE task. */
void      bt_wipe_bonds(void);
bool      bt_is_bonded(const char *addr);

esp_err_t bt_connect(const char *addr);
esp_err_t bt_disconnect(const char *addr);
bool      bt_is_connected(const char *addr);
/* Address type the peer advertises with (0 public, 1 random, ...). */
uint8_t   bt_addr_type(const char *addr);

/* Command learning: arm a window, then poll for the payload. */
esp_err_t bt_capture_arm(const char *addr);
void      bt_capture_cancel(const char *addr);
void      bt_capture_get(const char *addr, bt_capture_t *out);

void      bt_get_light(bt_light_t *out);
/* Human name for an address (saved name, advertised name, or the address). */
void      bt_label_for(const char *addr, char *out, size_t out_size);

/* Address a device should be stored under (identity address when the peer uses
 * a rotating private address); falls back to the given address. */
void      bt_preferred_addr(const char *addr, char *out, size_t out_size);

/* Command storage helpers: raw bytes <-> "07 F4 E1 15|02 00" display form. */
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
    uint16_t appearance;   /* 0x03C2 = mouse; survives an address change */
    bool hid;              /* advertises the HID service */
    uint32_t age_s;
} bt_seen_t;

typedef struct {
    char addr[18];
    uint8_t addr_type;
} bt_bond_t;

typedef struct {
    char addr[18];
    char hex[65];      /* display form; text is not kept (memory is tight) */
    uint32_t uptime_ms;
    uint32_t seq;
    uint8_t leading;   /* first report of a burst: the only one that can fire */
} last_payload_t;

/* Raw notifications the radio actually received (newest last). */
size_t bt_last_payloads(last_payload_t *out, size_t max);

/* Diagnostics: everything the scanner heard, and the stored bonds. */
size_t bt_dump_seen(bt_seen_t *out, size_t max);
size_t bt_dump_bonds(bt_bond_t *out, size_t max);
int bt_diag(char *out, size_t out_size);

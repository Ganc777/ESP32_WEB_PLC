/*
 * sysdash — clock: SNTP with a selectable UTC offset and sync period, persisted
 * in NVS. The zone is applied to the displayed local time only; the system
 * clock itself always stays in UTC.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "settings.h"

typedef struct {
    bool valid;          /* время установлено (NTP/HTTP/вручную) */
    bool stale;          /* «не синхронизировано более 72 ч» (или введено вручную) */
    bool manual;         /* время введено вручную — считается несинхронизированным */
    uint8_t source;      /* 0 = нет, 1 = NTP, 2 = HTTP (модем), 3 = вручную */
    bool enabled;        /* NTP enabled in settings */
    uint32_t unix_utc;   /* epoch seconds, 0 before the first sync */
    uint32_t local_hms;  /* seconds since local midnight */
    uint16_t year;
    uint8_t month;
    uint8_t day;
    int16_t tz_offset_min;
    char server[64];
    uint32_t sync_min;
    uint32_t last_sync_s;  /* uptime seconds of the last successful sync, 0 = never */
    uint32_t next_sync_s;  /* uptime seconds of the next scheduled attempt, 0 = none */
    uint32_t syncs;        /* successful syncs since boot */
} time_state_t;

esp_err_t time_sync_init(void);

/* Re-arms SNTP after the settings changed (server, period, on/off). */
esp_err_t time_sync_apply(const sysdash_ntp_cfg_t *cfg);

/* Forces a sync right now, even before the next period is due. */
esp_err_t time_sync_now(void);

void time_get_state(time_state_t *out);

/* Apply a wall-clock time from the mobile operator (NITZ) or the HTTP fallback. */
void time_sync_apply_unix(uint32_t unix_utc);

/* Ручная установка часов (если сервисы времени недоступны). Считается как
 * «время не синхронизировано более 72 ч» — флаг stale взводится сразу. */
esp_err_t time_sync_set_manual(uint32_t unix_utc);

/*
 * sysdash — часы: SNTP с выбираемым смещением UTC и периодом синхронизации,
 * сохраняемыми в NVS. Смещение применяется только к отображаемому местному
 * времени; системные часы всегда остаются в UTC.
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
    bool enabled;        /* NTP включён в настройках */
    uint32_t unix_utc;   /* секунды эпохи, 0 до первой синхронизации */
    uint32_t local_hms;  /* секунды с местной полуночи */
    uint16_t year;
    uint8_t month;
    uint8_t day;
    int16_t tz_offset_min;
    char server[64];
    uint32_t sync_min;
    uint32_t last_sync_s;  /* значение uptime при последней успешной синхронизации, 0 = никогда */
    uint32_t next_sync_s;  /* значение uptime следующей запланированной попытки, 0 = нет */
    uint32_t syncs;        /* успешных синхронизаций с момента загрузки */
} time_state_t;

esp_err_t time_sync_init(void);

/* Перевзводит SNTP после изменения настроек (сервер, период, вкл/выкл). */
esp_err_t time_sync_apply(const sysdash_ntp_cfg_t *cfg);

/* Принудительно синхронизирует прямо сейчас, даже до наступления следующего периода. */
esp_err_t time_sync_now(void);

void time_get_state(time_state_t *out);

/* Применить время от мобильного оператора (NITZ) или резервного HTTP-канала. */
void time_sync_apply_unix(uint32_t unix_utc);

/* Ручная установка часов (если сервисы времени недоступны). Считается как
 * «время не синхронизировано более 72 ч» — флаг stale взводится сразу. */
esp_err_t time_sync_set_manual(uint32_t unix_utc);

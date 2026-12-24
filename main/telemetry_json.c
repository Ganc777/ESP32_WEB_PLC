//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : telemetry_json.c
//--------------------------------------------------------------
// Сериализация sys_info_t в JSON для /api/status.
//==============================================================

#include "sysinfo.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/*
 * JSON-документ формируется с помощью snprintf в фиксированный буфер. Размер
 * буфера рассчитан на худший случай: 6 КиБ покрывают строку типа (48 Б имён),
 * каждое числовое поле на полную ширину и все строки в кавычках; эмпирически
 * измерено ~1,4 КиБ для обычной выборки.
 */
#define JSON_BUF_SIZE 6144

int telemetry_to_json(const sys_info_t *info, char *dst, size_t dst_size)
{
    if (!info || !dst || dst_size < 256) {
        return -1;
    }

    static const char *const type_names[] = {
        "\"none\"", "\"battery\"",
    };
    const char *sensor_type = type_names[0];
    if (info->sensor_source <= TEL_SRC_ADC_BATTERY) {
        sensor_type = type_names[info->sensor_source];
    }

    uint32_t total_ram = info->heap_total;
    float heap_used_pct = total_ram ? 100.0f * (float)(total_ram - info->heap_free) / (float)total_ram : 0.0f;

    int n = snprintf(
        dst, dst_size,
        "{"
        "\"type\":\"status\","
        "\"uptime\":%u,"
        "\"ms\":%u,"
        "\"boots\":%u,"
        "\"reset\":%u,"
        "\"cpu\":{\"cores\":%u,\"mhz\":%u,\"load\":%.1f,\"core\":[%.1f,%.1f]},"
        "\"mem\":{"
            "\"total\":%u,\"free\":%u,\"minFree\":%u,\"used\":%u,\"usedPct\":%.1f,\"frag\":%.1f,"
            "\"inner\":{\"total\":%u,\"free\":%u,\"largest\":%u},"
            "\"psram\":{\"total\":%u,\"free\":%u,\"largest\":%u,\"chip\":%u}"
        "},"
        "\"temp\":{\"cpu\":%.1f,\"valid\":%d},"
        "\"power\":{\"source\":%s,\"valid\":%d,\"voltage\":%.2f,\"mv\":%u,\"pct\":%u,"
            "\"current\":%.1f,\"power\":%.0f},"
        "\"wifi\":{\"connected\":%d,\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":%d,\"channel\":%u,\"noise\":%d},"
        "\"bt\":{\"state\":%u,\"links\":%u,\"subs\":%u},"
        "\"time\":{\"valid\":%d,\"year\":%u,\"month\":%u,\"day\":%u,\"hms\":%u,"
            "\"tz\":%d,\"lastSync\":%u,\"nextSync\":%u,\"source\":%u,\"stale\":%d,"
            "\"server\":\"%s\"},"
        "\"tasks\":{\"total\":%u,\"running\":%u},"
        "\"flash\":{\"size\":%u,\"version\":\"%s\",\"idf\":\"%s\"}"
        "}",
        (unsigned)info->uptime_s, (unsigned)info->uptime_ms, (unsigned)info->boot_count, (unsigned)info->reset_reason,
        (unsigned)info->cores, (unsigned)info->cpu_mhz, (double)info->load_total,
        (double)info->load[0], (double)info->load[1], (unsigned)info->heap_total,
        (unsigned)info->heap_free, (unsigned)info->heap_min_free,
        (unsigned)(info->heap_total - info->heap_free), (double)heap_used_pct,
        (double)info->heap_frag, (unsigned)info->inner_total, (unsigned)info->inner_free,
        (unsigned)info->inner_largest, (unsigned)info->psram_total, (unsigned)info->psram_free,
        (unsigned)info->psram_largest, (unsigned)info->psram_chip, (double)info->temp_cpu, info->temp_valid ? 1 : 0,
        sensor_type, info->sensor_valid ? 1 : 0, (double)info->bus_voltage,
        (unsigned)info->battery_mv, (unsigned)info->battery_pct,
        (double)info->current_ma, (double)info->power_mw, info->wifi_connected ? 1 : 0,
        info->wifi_ssid, info->wifi_ip, (int)info->wifi_rssi, (unsigned)info->wifi_channel,
        (int)info->wifi_noise, (unsigned)info->bt_state, (unsigned)info->bt_links,
        (unsigned)info->bt_subs, info->time_valid ? 1 : 0, (unsigned)info->time_year,
        (unsigned)info->time_month, (unsigned)info->time_day, (unsigned)info->time_local_hms,
        (int)info->time_tz_min, (unsigned)info->time_last_sync_s, (unsigned)info->time_next_sync_s,
        (unsigned)info->time_source, info->time_stale ? 1 : 0, info->time_server,
        (unsigned)info->task_count, (unsigned)info->task_running,
        (unsigned)info->flash_size, info->app_version, info->idf_version);

    if (n >= (int)dst_size) {
        return -1;
    }

    return n;
}

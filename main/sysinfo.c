//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : sysinfo.c
//--------------------------------------------------------------
// Телеметрия: АЦП батареи GPIO35 (делитель 1:2), температура ЦП, Wi-Fi, таблица задач.
//==============================================================

#include "sysinfo.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* FreeRTOS.h должен подключаться первым: порт выбирает свою конфигурацию в
 * зависимости от того, что подключено до него (configNUMBER_OF_CORES / portmacro.h). */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_config.h"
#include "bt_dash.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "soc/soc_caps.h"
#include "time_sync.h"
#include "wifi_net.h"

#if SOC_TEMP_SENSOR_SUPPORTED
#include "driver/temperature_sensor.h"
#endif

static const char *TAG = "sysinfo";

#define NVS_NS_BOOT  "sysdash"

#define N_CORES (SOC_CPU_CORES_NUM > 0 ? SOC_CPU_CORES_NUM : 1)

/* ---- Загрузка ЦП ----------------------------------------------------------
 * Часы статистики времени выполнения — esp_timer
 * (CONFIG_FREERTOS_RUN_TIME_STATS_CLK), поэтому счётчики по задачам —
 * микросекунды. Задача idle ядра выполняется только когда на это ядро больше
 * никто не претендует, поэтому busy = 1 - idle_us / wall_us. */
static uint64_t s_idle_prev[N_CORES];
static int64_t  s_prev_us;
static float    s_load_total;
static float    s_load[N_CORES];
static bool     s_load_primed;

/* /api/status, /api/history и MQTT-статус зовут telemetry_get() с разной
 * частотой (браузер — сотни миллисекунд, MQTT — обычно раз в минуту).
 * Короткое окно в несколько миллисекунд, когда IDLE не успевал получить
 * управление, давало ложные 100 %. Обновляем загрузку только по окну не
 * короче 1 с; более частые вызовы возвращают предыдущее честное значение.
 * Счётчик run-time — U64 (sdkconfig), поэтому долгий простой без опроса
 * тоже не переполняет его. */
#define CPU_LOAD_MIN_WINDOW_US 1000000LL

static void cpu_load_sample(void)
{
    const int64_t now_us = esp_timer_get_time();
    if (!s_load_primed) {
        for (int c = 0; c < N_CORES; c++) {
            s_idle_prev[c] = (uint64_t)ulTaskGetIdleRunTimeCounterForCore(c);
        }
        s_prev_us = now_us;
        s_load_primed = true;
        return;
    }

    const uint64_t wall_us = (uint64_t)(now_us - s_prev_us);
    if (wall_us < (uint64_t)CPU_LOAD_MIN_WINDOW_US) {
        return;
    }

    float sum = 0.0f;
    for (int c = 0; c < N_CORES; c++) {
        const uint64_t idle = (uint64_t)ulTaskGetIdleRunTimeCounterForCore(c);
        const uint64_t delta = idle - s_idle_prev[c];
        s_idle_prev[c] = idle;
        float busy = 1.0f - (float)((double)delta / (double)wall_us);
        if (busy < 0.0f) busy = 0.0f;
        if (busy > 1.0f) busy = 1.0f;
        s_load[c] = busy * 100.0f;
        sum += s_load[c];
    }
    s_load_total = sum / (float)N_CORES;
    s_prev_us = now_us;
}
/* Классический ESP32: в IDF 5.x для него нет драйвера температуры (новый требует
 * SOC_TEMP_SENSOR_SUPPORTED, который не задан, а PHY API вырезан при компиляции).
 * Однако библиотека PHY по-прежнему экспортирует ROM-помощник, который использует
 * temperatureRead() из Arduino: он возвращает ФАРЕНГЕЙТ, поэтому нужна конвертация.
 * Датчик по задумке упирается в потолок около 53 °C — это особенность чипа, а не кода. */
#if CONFIG_IDF_TARGET_ESP32
extern uint8_t temprature_sens_read(void);
#define TCALL_TEMP_ROM 1
#endif

#if SOC_TEMP_SENSOR_SUPPORTED
static temperature_sensor_handle_t s_temp;
#endif
static float s_cpu_temp;
static bool  s_temp_valid;
/* Сглаживание: медиана последних 9 отсчётов, как в эталонном проекте. */
#define TEMP_WINDOW 9
static float s_temp_hist[TEMP_WINDOW];
static int   s_temp_n;

static void temperature_start(void)
{
#if TCALL_TEMP_ROM
    ESP_LOGI(TAG, "on-chip temperature via PHY temprature_sens_read (ESP32)");
#elif SOC_TEMP_SENSOR_SUPPORTED
    temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    esp_err_t err = temperature_sensor_install(&cfg, &s_temp);
    if (err == ESP_OK) {
        err = temperature_sensor_enable(s_temp);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "temperature sensor unavailable: %s", esp_err_to_name(err));
        s_temp = NULL;
    } else {
        ESP_LOGI(TAG, "on-chip temperature sensor ready");
    }
#endif
}

static float temp_median(float v)
{
    if (s_temp_n < TEMP_WINDOW) {
        s_temp_hist[s_temp_n++] = v;
    } else {
        for (int i = 1; i < TEMP_WINDOW; i++) {
            s_temp_hist[i - 1] = s_temp_hist[i];
        }
        s_temp_hist[TEMP_WINDOW - 1] = v;
    }
    float sorted[TEMP_WINDOW];
    const int n = s_temp_n;
    for (int i = 0; i < n; i++) {
        sorted[i] = s_temp_hist[i];
    }
    for (int i = 1; i < n; i++) {
        const float key = sorted[i];
        int j = i - 1;
        while (j >= 0 && sorted[j] > key) {
            sorted[j + 1] = sorted[j];
            j--;
        }
        sorted[j + 1] = key;
    }
    return sorted[n / 2];
}

static void temperature_read(void)
{
#if TCALL_TEMP_ROM
    const float f = (float)temprature_sens_read();
    /* Проверка на разумность: помощник возвращает 32..255 F. Нулевое/0xFF
     * значение означает, что PHY ещё не запитал датчик. */
    if (f > 20.0f && f < 260.0f) {
        s_cpu_temp = temp_median((f - 32.0f) / 1.8f);
        s_temp_valid = true;
    }
#elif SOC_TEMP_SENSOR_SUPPORTED
    float v = 0.0f;
    if (s_temp && temperature_sensor_get_celsius(s_temp, &v) == ESP_OK) {
        s_cpu_temp = temp_median(v);
        s_temp_valid = true;
    }
#endif
}

/* ---- Измерение батареи ----------------------------------------------------
 * В T-Call V1.4 нет INA226: напряжение аккумулятора поступает через делитель
 * 100k/100k на GPIO35 (канал 7 ADC1). Модем потребляет импульсами до 2 А, поэтому
 * один отсчёт зашумлён: усредняется восемь считываний, а когда чип её предоставляет,
 * используется калибровка eFuse. */
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t         s_adc_cali;
static bool                      s_adc_cali_ok;
static tel_source_t s_sensor_source = TEL_SRC_NONE;
static bool     s_sensor_valid;
static float    s_bus_voltage;
static uint16_t s_battery_mv;
static uint8_t  s_battery_pct;
static float    s_current_ma;
static float    s_power_mw;

/* Кривая разряда Li-ion; значения между точками интерполируются. */
static const struct {
    uint16_t mv;
    uint8_t  pct;
} s_bat_curve[] = {
    {4200, 100}, {4100, 95}, {4000, 85}, {3900, 72}, {3800, 55},
    {3700, 35},  {3600, 18}, {3500, 8},  {3400, 3},  {3300, 0},
};

static uint8_t battery_pct_from_mv(uint16_t mv)
{
    const size_t n = sizeof(s_bat_curve) / sizeof(s_bat_curve[0]);
    if (mv >= s_bat_curve[0].mv) {
        return 100;
    }
    if (mv <= s_bat_curve[n - 1].mv) {
        return 0;
    }
    for (size_t i = 1; i < n; i++) {
        if (mv >= s_bat_curve[i].mv) {
            const uint16_t hi = s_bat_curve[i - 1].mv, lo = s_bat_curve[i].mv;
            const uint8_t ph = s_bat_curve[i - 1].pct, pl = s_bat_curve[i].pct;
            const uint32_t span = (uint32_t)(hi - lo);
            const uint32_t pos = (uint32_t)(mv - lo);
            return (uint8_t)(pl + (uint32_t)(ph - pl) * pos / (span ? span : 1));
        }
    }
    return 0;
}

static bool adc_calibrate(adc_unit_t unit, adc_channel_t chan, adc_atten_t atten,
                          adc_bitwidth_t width, adc_cali_handle_t *out)
{
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cfg = {
        .unit_id = unit,
        .chan = chan,
        .atten = atten,
        .bitwidth = width,
    };
    if (adc_cali_create_scheme_curve_fitting(&cfg, out) == ESP_OK) {
        return true;
    }
#endif
#if ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_line_fitting_config_t lcfg = {
        .unit_id = unit,
        .atten = atten,
        .bitwidth = width,
    };
    if (adc_cali_create_scheme_line_fitting(&lcfg, out) == ESP_OK) {
        return true;
    }
#endif
    (void)unit;
    (void)chan;
    (void)atten;
    (void)width;
    (void)out;
    return false;
}

static void battery_sense_probe(void)
{
    const adc_unit_t unit = (adc_unit_t)CFG_ADC_BAT_UNIT;
    const adc_channel_t chan = (adc_channel_t)CFG_ADC_BAT_CHANNEL;
    const adc_atten_t atten = (adc_atten_t)CFG_ADC_BAT_ATTEN;

    adc_oneshot_unit_init_cfg_t unit_cfg = { .unit_id = unit };
    esp_err_t err = adc_oneshot_new_unit(&unit_cfg, &s_adc);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "battery ADC unit unavailable: %s", esp_err_to_name(err));
        s_sensor_source = TEL_SRC_NONE;
        return;
    }

    adc_oneshot_chan_cfg_t chan_cfg = { .atten = atten, .bitwidth = ADC_BITWIDTH_DEFAULT };
    err = adc_oneshot_config_channel(s_adc, chan, &chan_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "battery ADC channel %d unavailable: %s", CFG_ADC_BAT_CHANNEL,
                 esp_err_to_name(err));
        adc_oneshot_del_unit(s_adc);
        s_adc = NULL;
        s_sensor_source = TEL_SRC_NONE;
        return;
    }

    s_adc_cali_ok = adc_calibrate(unit, chan, atten, ADC_BITWIDTH_DEFAULT, &s_adc_cali);
    s_sensor_source = TEL_SRC_ADC_BATTERY;
    ESP_LOGI(TAG, "battery sense on GPIO%d (ADC1 ch%d, /%.1f divider%s)", CFG_ADC_BAT_GPIO,
             CFG_ADC_BAT_CHANNEL, (double)CFG_BAT_DIVIDER, s_adc_cali_ok ? ", calibrated" : "");
}

static void battery_sense_read(void)
{
    if (s_sensor_source != TEL_SRC_ADC_BATTERY || !s_adc) {
        return;
    }
    const adc_channel_t chan = (adc_channel_t)CFG_ADC_BAT_CHANNEL;
    int sum = 0, n = 0;
    for (int i = 0; i < 8; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc, chan, &raw) == ESP_OK) {
            sum += raw;
            n++;
        }
    }
    if (n == 0) {
        /* Кратковременный сбой АЦП (импульс передачи модема / конфликт на шине):
         * сохраняем последнее корректное значение, чтобы не мигало "нет данных". */
        return;
    }
    const int raw = sum / n;
    int mv = 0;
    if (!s_adc_cali_ok || adc_cali_raw_to_voltage(s_adc_cali, raw, &mv) != ESP_OK) {
        /* Ослабление 12 дБ: около 3,1 В на выводе на всём 12-битном диапазоне. */
        mv = raw * 3100 / 4095;
    }
    const float cell_mv = (float)mv * CFG_BAT_DIVIDER * CFG_BAT_CAL;
    s_battery_mv = (uint16_t)(cell_mv + 0.5f);
    s_bus_voltage = cell_mv / 1000.0f;
    s_battery_pct = battery_pct_from_mv(s_battery_mv);
    s_current_ma = 0.0f;
    s_power_mw = 0.0f;
    s_sensor_valid = true;
}
/* ---- Счётчик загрузок --------------------------------------------------- */
static uint32_t s_boot_count;
static esp_reset_reason_t s_reset_reason;

static uint32_t boot_count_bump(void)
{
    nvs_handle_t h;
    uint32_t n = 0;
    if (nvs_open(NVS_NS_BOOT, NVS_READWRITE, &h) != ESP_OK) {
        return 0;
    }
    if (nvs_get_u32(h, "boot", &n) != ESP_OK) {
        n = 0;
    }
    n++;
    nvs_set_u32(h, "boot", n);
    nvs_commit(h);
    nvs_close(h);
    return n;
}

/* ---- Таблица задач ------------------------------------------------------ */
static void task_counts(uint16_t *total, uint16_t *running)
{
    const UBaseType_t n = uxTaskGetNumberOfTasks();
    *total = (uint16_t)n;
    *running = 0;
    if (n == 0) {
        return;
    }
    TaskStatus_t *arr = (TaskStatus_t *)calloc(n, sizeof(TaskStatus_t));
    if (!arr) {
        return;
    }
    const UBaseType_t got = uxTaskGetSystemState(arr, n, NULL);
    for (UBaseType_t i = 0; i < got; i++) {
        if (arr[i].eCurrentState == eRunning) {
            (*running)++;
        }
    }
    free(arr);
}

esp_err_t telemetry_init(void)
{
    temperature_start();
    battery_sense_probe();
    s_boot_count = boot_count_bump();
    s_reset_reason = esp_reset_reason();
    return ESP_OK;
}

void telemetry_battery(uint16_t *mv, uint8_t *pct, bool *valid)
{
    battery_sense_read();
    if (mv) {
        *mv = s_battery_mv;
    }
    if (pct) {
        *pct = s_battery_pct;
    }
    if (valid) {
        *valid = s_sensor_valid;
    }
}

int telemetry_adc1_mv(int gpio)
{
    if (!s_adc) {
        return -1;
    }
    adc_channel_t chan;
    switch (gpio) {
    case 36: chan = ADC_CHANNEL_0; break;
    case 37: chan = ADC_CHANNEL_1; break;
    case 38: chan = ADC_CHANNEL_2; break;
    case 39: chan = ADC_CHANNEL_3; break;
    case 32: chan = ADC_CHANNEL_4; break;
    case 33: chan = ADC_CHANNEL_5; break;
    case 34: chan = ADC_CHANNEL_6; break;
    case 35: chan = ADC_CHANNEL_7; break;
    default: return -1;
    }
    adc_oneshot_chan_cfg_t cfg = { .atten = ADC_ATTEN_DB_11, .bitwidth = ADC_BITWIDTH_DEFAULT };
    adc_oneshot_config_channel(s_adc, chan, &cfg);
    int sum = 0, n = 0;
    for (int i = 0; i < 8; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc, chan, &raw) == ESP_OK) {
            sum += raw;
            n++;
        }
    }
    if (n == 0) {
        return -1;
    }
    return (sum / n) * 3100 / 4095;
}

void telemetry_get(sys_info_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));

    const int64_t up_us = esp_timer_get_time();
    out->uptime_s = (uint32_t)(up_us / 1000000LL);
    out->uptime_ms = (uint16_t)((up_us / 1000LL) % 1000);
    out->boot_count = s_boot_count;
    out->reset_reason =
        s_reset_reason == ESP_RST_POWERON    ? 1 :
        s_reset_reason == ESP_RST_EXT        ? 2 :
        s_reset_reason == ESP_RST_SW         ? 3 :
        s_reset_reason == ESP_RST_PANIC      ? 4 :
        s_reset_reason == ESP_RST_INT_WDT    ? 5 :
        s_reset_reason == ESP_RST_TASK_WDT   ? 6 :
        s_reset_reason == ESP_RST_WDT        ? 7 :
        s_reset_reason == ESP_RST_BROWNOUT   ? 8 :
        s_reset_reason == ESP_RST_DEEPSLEEP  ? 9 : 0;

    out->cores = N_CORES;
    cpu_load_sample();
    out->cpu_mhz = (uint16_t)esp_rom_get_cpu_ticks_per_us();
    out->load_total = s_load_total;
    out->load[0] = s_load[0];
#if N_CORES > 1
    out->load[1] = s_load[1];
#endif

    out->heap_free = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    out->heap_min_free = esp_get_minimum_free_heap_size();
    out->heap_total = heap_caps_get_total_size(MALLOC_CAP_DEFAULT);
    out->inner_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
    out->inner_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    out->inner_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    out->psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    out->psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    out->psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    out->psram_chip = (uint32_t)esp_psram_get_size();

    multi_heap_info_t heap_info;
    heap_caps_get_info(&heap_info, MALLOC_CAP_DEFAULT);
    if (heap_info.total_free_bytes > 0) {
        out->heap_frag = 100.0f * (1.0f - (float)heap_info.largest_free_block /
                                             (float)heap_info.total_free_bytes);
    }

    uint32_t flash = 0;
    if (esp_flash_get_size(NULL, &flash) != ESP_OK) {
        flash = 0;
    }
    out->flash_size = flash;

    /* Версию берём из app_config.h (CFG_FW_VERSION) — тот же источник, что и
     * зелёная плашка в меню. esp_app_get_description() отдаёт
     * CONFIG_APP_PROJECT_VER («1.0.0») и на странице выглядел устаревшим. */
    snprintf(out->app_version, sizeof(out->app_version), "%s", CFG_FW_VERSION);
    snprintf(out->idf_version, sizeof(out->idf_version), "%s", esp_get_idf_version());

    temperature_read();
    out->temp_cpu = s_cpu_temp;
    out->temp_valid = s_temp_valid;

    battery_sense_read();
    out->sensor_source = s_sensor_source;
    out->sensor_valid = s_sensor_valid;
    out->bus_voltage = s_bus_voltage;
    out->battery_mv = s_battery_mv;
    out->battery_pct = s_battery_pct;
    out->current_ma = s_current_ma;
    out->power_mw = s_power_mw;

    wifi_stats_t w;
    wifi_get_stats(&w);
    out->wifi_connected = w.connected;
    out->wifi_rssi = w.rssi;
    out->wifi_channel = w.channel;
    out->wifi_noise = w.noise_floor;
    snprintf(out->wifi_ssid, sizeof(out->wifi_ssid), "%s", w.ssid);
    snprintf(out->wifi_ip, sizeof(out->wifi_ip), "%s", w.ip);

    bt_status_t bt;
    bt_get_status(&bt);
    out->bt_state = bt.state;
    out->bt_links = bt.links;
    out->bt_subs = bt.subscribers;

    time_state_t time;
    time_get_state(&time);
    out->time_valid = time.valid;
    out->time_year = time.year;
    out->time_month = time.month;
    out->time_day = time.day;
    out->time_local_hms = time.local_hms;
    out->time_tz_min = time.tz_offset_min;
    out->time_last_sync_s = time.last_sync_s;
    out->time_next_sync_s = time.next_sync_s;
    out->time_source = time.source;
    out->time_stale = time.stale;
    snprintf(out->time_server, sizeof(out->time_server), "%s", time.server);

    task_counts(&out->task_count, &out->task_running);
}

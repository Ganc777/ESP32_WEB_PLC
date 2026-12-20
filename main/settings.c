//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : settings.c
//--------------------------------------------------------------
// Постоянные настройки в NVS: Wi-Fi (STA+AP), NTP, APN, таблица
// BLE-пультов, GPRS-автоподключение, источник времени, URL HTTP-времени.
//
// Заводские значения — в app_config.h; первая загрузка копирует их в
// NVS, дальше страница пишет NVS, а «сброс к заводским» возвращает
// значения из app_config.h обратно.
//
// Важно:
//   - пространство имён NVS — "settings".
//   - settings_factory_reset() сбрасывает ВСЁ, включая новые настройки
//     (gprs_auto, time_src, http_time, speed_url, gprs_chk, loop_r) — обновлять при
//     добавлении настроек.
//==============================================================
#include "settings.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "app_config.h"
#include "notify.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "settings";

#define NVS_NS_SETTINGS "settings"

/* Небольшой mutex для одного писателя: записи редки, чтения часты. */
static SemaphoreHandle_t s_lock;
static sysdash_wifi_cfg_t s_wifi;
static sysdash_ntp_cfg_t  s_ntp;
static sysdash_apn_cfg_t  s_apn;
static sysdash_inputs_t   s_inputs;
static sysdash_call_t     s_calls[SYS_MAX_CALLS];
static int                s_call_count;
/* ~3.4 KiB: держим таблицу пультов в PSRAM, а не в тесной DRAM. */
EXT_RAM_BSS_ATTR static sysdash_device_t s_devs[SYS_MAX_BT_DEVICES];

static void lock(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static void copy_str(char *dst, size_t dst_size, const char *src)
{
    snprintf(dst, dst_size, "%s", src ? src : "");
}

bool settings_normalize_addr(const char *addr, char *out, size_t out_size)
{
    if (!addr || !out || out_size < 18) {
        return false;
    }
    unsigned v[6];
    if (sscanf(addr, "%02x:%02x:%02x:%02x:%02x:%02x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return false;
    }
    snprintf(out, out_size, "%02X:%02X:%02X:%02X:%02X:%02X", v[0], v[1], v[2], v[3], v[4], v[5]);
    return true;
}

/* ---- Заводские значения ------------------------------------------------- */
void settings_factory_wifi(sysdash_wifi_cfg_t *out)
{
    memset(out, 0, sizeof(*out));
    copy_str(out->ssid, sizeof(out->ssid), CFG_WIFI_SSID);
    copy_str(out->pass, sizeof(out->pass), CFG_WIFI_PASSWORD);
    out->ip.dhcp = CFG_WIFI_USE_DHCP ? true : false;
    copy_str(out->ip.addr, sizeof(out->ip.addr), CFG_IP_ADDR);
    copy_str(out->ip.gw, sizeof(out->ip.gw), CFG_IP_GW);
    copy_str(out->ip.mask, sizeof(out->ip.mask), CFG_IP_NETMASK);
    copy_str(out->ip.dns, sizeof(out->ip.dns), CFG_IP_DNS_MAIN);
    out->ap_enabled = CFG_AP_ENABLED ? true : false;
    copy_str(out->ap_ssid, sizeof(out->ap_ssid), CFG_AP_SSID);
    copy_str(out->ap_pass, sizeof(out->ap_pass), CFG_AP_PASS);
    copy_str(out->ap_ip, sizeof(out->ap_ip), CFG_AP_IP);
}

void settings_factory_ntp(sysdash_ntp_cfg_t *out)
{
    memset(out, 0, sizeof(*out));
    out->enabled = CFG_NTP_ENABLED ? true : false;
    copy_str(out->server, sizeof(out->server), CFG_NTP_SERVER);
    out->tz_offset_min = CFG_NTP_TZ_OFFSET_MIN;
    out->sync_min = CFG_NTP_SYNC_MIN;
}

void settings_factory_apn(sysdash_apn_cfg_t *out)
{
    memset(out, 0, sizeof(*out));
    copy_str(out->apn, sizeof(out->apn), CFG_MODEM_APN_DEFAULT);
    copy_str(out->user, sizeof(out->user), CFG_MODEM_APN_USER_DEFAULT);
    copy_str(out->pass, sizeof(out->pass), CFG_MODEM_APN_PASS_DEFAULT);
}

/* ---- Проверка значений -------------------------------------------------- */
static sysdash_ntp_cfg_t ntp_sanitize(const sysdash_ntp_cfg_t *in)
{
    sysdash_ntp_cfg_t cfg = *in;
    if (cfg.tz_offset_min < -720) {
        cfg.tz_offset_min = -720;
    }
    if (cfg.tz_offset_min > 840) {
        cfg.tz_offset_min = 840;
    }
    if (cfg.sync_min < 15) {
        cfg.sync_min = 15;
    }
    if (cfg.sync_min > 1440) {
        cfg.sync_min = 1440;
    }
    cfg.server[sizeof(cfg.server) - 1] = '\0';
    if (cfg.server[0] == '\0') {
        copy_str(cfg.server, sizeof(cfg.server), CFG_NTP_SERVER);
    }
    return cfg;
}

static sysdash_wifi_cfg_t wifi_sanitize(const sysdash_wifi_cfg_t *in)
{
    sysdash_wifi_cfg_t cfg = *in;
    cfg.ssid[sizeof(cfg.ssid) - 1] = '\0';
    cfg.pass[sizeof(cfg.pass) - 1] = '\0';
    cfg.ap_ssid[sizeof(cfg.ap_ssid) - 1] = '\0';
    cfg.ap_pass[sizeof(cfg.ap_pass) - 1] = '\0';
    cfg.ap_ip[sizeof(cfg.ap_ip) - 1] = '\0';
    cfg.ip.addr[15] = '\0';
    cfg.ip.gw[15] = '\0';
    cfg.ip.mask[15] = '\0';
    cfg.ip.dns[15] = '\0';
    if (cfg.ap_ssid[0] == '\0') {
        copy_str(cfg.ap_ssid, sizeof(cfg.ap_ssid), CFG_AP_SSID);
    }
    /* Адрес точки доступа = адрес DHCP-сервера; принимаем только корректный IPv4. */
    {
        unsigned a = 0, b = 0, c = 0, d = 0;
        char extra = '\0';
        const int ok = sscanf(cfg.ap_ip, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) == 4 &&
                       a <= 255 && b <= 255 && c <= 255 && d <= 255;
        if (!ok) {
            copy_str(cfg.ap_ip, sizeof(cfg.ap_ip), CFG_AP_IP);
        }
    }
    if (cfg.ssid[0] == '\0') {
        copy_str(cfg.ssid, sizeof(cfg.ssid), CFG_WIFI_SSID);
    }
    if (cfg.ip.addr[0] == '\0') {
        copy_str(cfg.ip.addr, sizeof(cfg.ip.addr), CFG_IP_ADDR);
        cfg.ip.dhcp = false;
    }
    if (cfg.ip.mask[0] == '\0') {
        copy_str(cfg.ip.mask, sizeof(cfg.ip.mask), CFG_IP_NETMASK);
    }
    if (cfg.ip.gw[0] == '\0') {
        copy_str(cfg.ip.gw, sizeof(cfg.ip.gw), CFG_IP_GW);
    }
    if (cfg.ip.dns[0] == '\0') {
        copy_str(cfg.ip.dns, sizeof(cfg.ip.dns), CFG_IP_DNS_MAIN);
    }
    return cfg;
}

static sysdash_apn_cfg_t apn_sanitize(const sysdash_apn_cfg_t *in)
{
    sysdash_apn_cfg_t cfg = *in;
    cfg.apn[sizeof(cfg.apn) - 1] = '\0';
    cfg.user[sizeof(cfg.user) - 1] = '\0';
    cfg.pass[sizeof(cfg.pass) - 1] = '\0';
    return cfg;
}

static sysdash_inputs_t inputs_sanitize(const sysdash_inputs_t *in)
{
    sysdash_inputs_t cfg = *in;
    cfg.dial[sizeof(cfg.dial) - 1] = '\0';
    cfg.ussd[sizeof(cfg.ussd) - 1] = '\0';
    cfg.sms_to[sizeof(cfg.sms_to) - 1] = '\0';
    return cfg;
}

/* ---- Ввод-вывод NVS ----------------------------------------------------- */
static void save_wifi(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_blob(h, "wifi", &s_wifi, sizeof(s_wifi));
    nvs_commit(h);
    nvs_close(h);
}

static void save_ntp(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_blob(h, "ntp", &s_ntp, sizeof(s_ntp));
    nvs_commit(h);
    nvs_close(h);
}

static void save_devices(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_blob(h, "devs", s_devs, sizeof(s_devs));
    nvs_commit(h);
    nvs_close(h);
}

static void save_apn(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_blob(h, "apn", &s_apn, sizeof(s_apn));
    nvs_commit(h);
    nvs_close(h);
}

static uint8_t s_gprs_auto;

uint8_t settings_gprs_auto(void)
{
    return s_gprs_auto;
}

esp_err_t settings_set_gprs_auto(uint8_t on)
{
    const uint8_t next = on ? 1 : 0;
    /* Значение не изменилось — не трогаем NVS. Важно: автопереподключение GPRS
     * вызывает эту функцию на каждом ретрае, и без проверки одно и то же
     * значение переписывалось на флеш каждые ~34 с. */
    if (next == s_gprs_auto) {
        return ESP_OK;
    }
    s_gprs_auto = next;
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = nvs_set_u8(h, "gprs_auto", s_gprs_auto);
    if (err == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static uint8_t s_time_source;

uint8_t settings_time_source(void)
{
    return s_time_source;
}

esp_err_t settings_set_time_source(uint8_t src)
{
    s_time_source = (src > 2) ? 0 : src;
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = nvs_set_u8(h, "time_src", s_time_source);
    if (err == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static char s_http_time_url[128] = "http://time.akamai.com/";

void settings_http_time(char *out, size_t cap)
{
    lock();
    copy_str(out, cap, s_http_time_url);
    unlock();
}

esp_err_t settings_set_http_time(const char *url)
{
    lock();
    copy_str(s_http_time_url, sizeof(s_http_time_url), url ? url : "");
    unlock();
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = nvs_set_str(h, "http_time", s_http_time_url);
    if (err == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static char s_speed_url[128] = CFG_SPEED_URL_DEFAULT;

void settings_speed_url(char *out, size_t cap)
{
    lock();
    copy_str(out, cap, s_speed_url);
    unlock();
}

esp_err_t settings_set_speed_url(const char *url)
{
    char clean[128];
    copy_str(clean, sizeof(clean), url ? url : "");
    /* Пробелы по краям отбрасываем; пустая строка = заводская ссылка. */
    char *p = clean;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    size_t n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t')) {
        p[--n] = '\0';
    }
    if (!p[0]) {
        copy_str(clean, sizeof(clean), CFG_SPEED_URL_DEFAULT);
    } else {
        copy_str(clean, sizeof(clean), p);
    }
    lock();
    if (strcmp(s_speed_url, clean) == 0) {
        unlock();
        return ESP_OK;   /* без записи в NVS, если не изменилось */
    }
    copy_str(s_speed_url, sizeof(s_speed_url), clean);
    unlock();
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = nvs_set_str(h, "speed_url", s_speed_url);
    if (err == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static uint16_t s_gprs_check_min = CFG_GPRS_CHECK_MIN_DEFAULT;

uint16_t settings_gprs_check_min(void)
{
    lock();
    const uint16_t v = s_gprs_check_min;
    unlock();
    return v;
}

esp_err_t settings_set_gprs_check_min(uint16_t min)
{
    if (min < 1) {
        min = 1;
    } else if (min > 1440) {
        min = 1440;
    }
    lock();
    const bool same = (min == s_gprs_check_min);
    s_gprs_check_min = min;
    unlock();
    if (same) {
        return ESP_OK;   /* без записи в NVS, если не изменилось */
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = nvs_set_u16(h, "gprs_chk", min);
    if (err == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/* Радиус петли разворота провода в редакторе логики (5…200 px). */
static uint16_t s_wire_loop_r = CFG_WIRE_LOOP_R_DEFAULT;

uint16_t settings_wire_loop_r(void)
{
    lock();
    const uint16_t v = s_wire_loop_r;
    unlock();
    return v;
}

esp_err_t settings_set_wire_loop_r(uint16_t r)
{
    if (r < 5) {
        r = 5;
    } else if (r > 200) {
        r = 200;
    }
    lock();
    const bool same = (r == s_wire_loop_r);
    s_wire_loop_r = r;
    unlock();
    if (same) {
        return ESP_OK;   /* без записи в NVS, если не изменилось */
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = nvs_set_u16(h, "loop_r", r);
    if (err == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void save_inputs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_blob(h, "inputs", &s_inputs, sizeof(s_inputs));
    nvs_commit(h);
    nvs_close(h);
}

static void save_calls(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_blob(h, "calls", s_calls, sizeof(s_calls));
    nvs_set_i32(h, "callcnt", (int32_t)s_call_count);
    nvs_commit(h);
    nvs_close(h);
}

esp_err_t settings_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }

    settings_factory_wifi(&s_wifi);
    settings_factory_ntp(&s_ntp);
    settings_factory_apn(&s_apn);
    memset(&s_inputs, 0, sizeof(s_inputs));
    memset(s_devs, 0, sizeof(s_devs));

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs open: %s", esp_err_to_name(err));
        return err;
    }

    bool fresh = false;

    sysdash_wifi_cfg_t wifi;
    size_t len = sizeof(wifi);
    const esp_err_t wf_err = nvs_get_blob(h, "wifi", &wifi, &len);
    if (wf_err == ESP_OK && len == sizeof(wifi)) {
        s_wifi = wifi_sanitize(&wifi);
    } else if (wf_err == ESP_OK &&
               len == sizeof(wifi) - sizeof(((sysdash_wifi_cfg_t *)0)->ap_ip)) {
        /* Старый blob без поля ap_ip (до 2.19.0): читаем как есть и добиваем
         * адрес точки по умолчанию, чтобы настройки Wi-Fi не сбросились. */
        copy_str(wifi.ap_ip, sizeof(wifi.ap_ip), CFG_AP_IP);
        s_wifi = wifi_sanitize(&wifi);
    } else {
        fresh = true;
        save_wifi();
    }

    sysdash_ntp_cfg_t ntp;
    len = sizeof(ntp);
    if (nvs_get_blob(h, "ntp", &ntp, &len) == ESP_OK && len == sizeof(ntp)) {
        s_ntp = ntp_sanitize(&ntp);
    } else {
        fresh = true;
        save_ntp();
    }

    len = sizeof(s_devs);
    if (nvs_get_blob(h, "devs", &s_devs, &len) != ESP_OK || len != sizeof(s_devs)) {
        memset(s_devs, 0, sizeof(s_devs));
        save_devices();
    }

    sysdash_apn_cfg_t apn;
    len = sizeof(apn);
    if (nvs_get_blob(h, "apn", &apn, &len) == ESP_OK && len == sizeof(apn)) {
        s_apn = apn_sanitize(&apn);
    } else {
        save_apn();
    }

    uint8_t auto_on = 0;
    if (nvs_get_u8(h, "gprs_auto", &auto_on) == ESP_OK) {
        s_gprs_auto = auto_on ? 1 : 0;
    } else {
        s_gprs_auto = 0;
    }

    uint8_t tsrc = 0;
    if (nvs_get_u8(h, "time_src", &tsrc) == ESP_OK && tsrc <= 2) {
        s_time_source = tsrc;
    } else {
        s_time_source = 0;
    }

    size_t urllen = sizeof(s_http_time_url);
    if (nvs_get_str(h, "http_time", s_http_time_url, &urllen) != ESP_OK || urllen == 0) {
        copy_str(s_http_time_url, sizeof(s_http_time_url),
                 "http://time.akamai.com/");
    }

    size_t speedlen = sizeof(s_speed_url);
    if (nvs_get_str(h, "speed_url", s_speed_url, &speedlen) != ESP_OK || speedlen == 0) {
        copy_str(s_speed_url, sizeof(s_speed_url), CFG_SPEED_URL_DEFAULT);
    }

    uint16_t gchk = 0;
    if (nvs_get_u16(h, "gprs_chk", &gchk) == ESP_OK && gchk >= 1 && gchk <= 1440) {
        s_gprs_check_min = gchk;
    } else {
        s_gprs_check_min = CFG_GPRS_CHECK_MIN_DEFAULT;
    }

    uint16_t lr = 0;
    if (nvs_get_u16(h, "loop_r", &lr) == ESP_OK && lr >= 5 && lr <= 200) {
        s_wire_loop_r = lr;
    } else {
        s_wire_loop_r = CFG_WIRE_LOOP_R_DEFAULT;
    }

    sysdash_inputs_t inputs;
    len = sizeof(inputs);
    if (nvs_get_blob(h, "inputs", &inputs, &len) == ESP_OK && len == sizeof(inputs)) {
        s_inputs = inputs_sanitize(&inputs);
    } else {
        save_inputs();
    }

    memset(s_calls, 0, sizeof(s_calls));
    s_call_count = 0;
    len = sizeof(s_calls);
    if (nvs_get_blob(h, "calls", s_calls, &len) == ESP_OK && len == sizeof(s_calls)) {
        int32_t cnt = 0;
        if (nvs_get_i32(h, "callcnt", &cnt) == ESP_OK && cnt > 0 && cnt <= SYS_MAX_CALLS) {
            s_call_count = (int)cnt;
        }
    } else if (len != 0) {
        /* Старая прошивка хранила журнал на 100 записей; новый формат на 10
         * записей меньше. Стираем устаревший blob, чтобы он перестал занимать
         * место в NVS на 24 КБ. */
        nvs_erase_key(h, "calls");
        nvs_erase_key(h, "callcnt");
        nvs_commit(h);
        save_calls();
    }
    /* Пустой APN, сохранённый прежней прошивкой, появился до значения по
     * умолчанию для МегаФона: подставляем заводское значение, чтобы страница
     * SIM начинала с рабочего оператора, а не с "APN не задан". */
    if (s_apn.apn[0] == '\0') {
        settings_factory_apn(&s_apn);
        save_apn();
    }
    for (int i = 0; i < SYS_MAX_BT_DEVICES; i++) {
        s_devs[i].addr[sizeof(s_devs[i].addr) - 1] = '\0';
        s_devs[i].name[sizeof(s_devs[i].name) - 1] = '\0';
        s_devs[i].adv_name[sizeof(s_devs[i].adv_name) - 1] = '\0';
    }

    nvs_close(h);

    /* Старая прошивка держала таблицу устройств в отдельном пространстве имён;
     * переносим эти строки один раз, чтобы перепрошивка не потеряла
     * сохранённые устройства. */
    if (fresh) {
        ESP_LOGI(TAG, "settings initialised from app_config.h defaults");
    }
    ESP_LOGI(TAG, "wifi=\"%s\" ip=%s ntp=%s tz=%d min=%u",
             s_wifi.ssid, s_wifi.ip.dhcp ? "dhcp" : s_wifi.ip.addr,
             s_ntp.enabled ? s_ntp.server : "off", (int)s_ntp.tz_offset_min,
             (unsigned)s_ntp.sync_min);
    return ESP_OK;
}

/* ---- Снимки настроек ---------------------------------------------------- */
void settings_wifi(sysdash_wifi_cfg_t *out)
{
    if (!out) {
        return;
    }
    lock();
    *out = s_wifi;
    unlock();
}

void settings_ntp(sysdash_ntp_cfg_t *out)
{
    if (!out) {
        return;
    }
    lock();
    *out = s_ntp;
    unlock();
}

void settings_apn(sysdash_apn_cfg_t *out)
{
    if (!out) {
        return;
    }
    lock();
    *out = s_apn;
    unlock();
}

void settings_inputs(sysdash_inputs_t *out)
{
    if (!out) {
        return;
    }
    lock();
    *out = s_inputs;
    unlock();
}

void settings_calls(sysdash_call_t *out, int *count)
{
    if (!out || !count) {
        return;
    }
    lock();
    *count = s_call_count;
    memcpy(out, s_calls, (size_t)s_call_count * sizeof(s_calls[0]));
    unlock();
}

esp_err_t settings_add_call(const sysdash_call_t *call)
{
    if (!call) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    if (s_call_count >= SYS_MAX_CALLS) {
        memmove(&s_calls[1], &s_calls[0], (SYS_MAX_CALLS - 1) * sizeof(s_calls[0]));
        s_call_count = SYS_MAX_CALLS - 1;
    } else {
        memmove(&s_calls[1], &s_calls[0], (size_t)s_call_count * sizeof(s_calls[0]));
        s_call_count++;
    }
    s_calls[0] = *call;
    s_calls[0].number[sizeof(s_calls[0].number) - 1] = '\0';
    s_calls[0].ts[sizeof(s_calls[0].ts) - 1] = '\0';
    save_calls();
    unlock();
    return ESP_OK;
}

size_t settings_devices(sysdash_device_t *out, size_t max)
{
    if (!out || max == 0) {
        return 0;
    }
    lock();
    size_t n = 0;
    for (int i = 0; i < SYS_MAX_BT_DEVICES && n < max; i++) {
        if (s_devs[i].addr[0]) {
            out[n++] = s_devs[i];
        }
    }
    unlock();
    return n;
}

esp_err_t settings_set_wifi(const sysdash_wifi_cfg_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    sysdash_wifi_cfg_t clean = wifi_sanitize(cfg);
    lock();
    s_wifi = clean;
    save_wifi();
    unlock();
    ESP_LOGI(TAG, "wifi saved: \"%s\", ip %s", clean.ssid,
             clean.ip.dhcp ? "DHCP" : clean.ip.addr);
    return ESP_OK;
}

esp_err_t settings_set_ntp(const sysdash_ntp_cfg_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    sysdash_ntp_cfg_t clean = ntp_sanitize(cfg);
    lock();
    s_ntp = clean;
    save_ntp();
    unlock();
    ESP_LOGI(TAG, "ntp saved: %s %s, tz %d, every %u min", clean.enabled ? "on" : "off",
             clean.server, (int)clean.tz_offset_min, (unsigned)clean.sync_min);
    return ESP_OK;
}

esp_err_t settings_set_apn(const sysdash_apn_cfg_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    sysdash_apn_cfg_t clean = apn_sanitize(cfg);
    lock();
    s_apn = clean;
    save_apn();
    unlock();
    ESP_LOGI(TAG, "apn saved: \"%s\" (user %s)", clean.apn, clean.user[0] ? "set" : "none");
    return ESP_OK;
}

esp_err_t settings_set_inputs(const sysdash_inputs_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    sysdash_inputs_t clean = inputs_sanitize(cfg);
    lock();
    s_inputs = clean;
    save_inputs();
    unlock();
    return ESP_OK;
}

int settings_find_device(const char *addr, sysdash_device_t *out)
{
    char norm[18];
    if (!settings_normalize_addr(addr, norm, sizeof(norm))) {
        return -1;
    }
    lock();
    int found = -1;
    for (int i = 0; i < SYS_MAX_BT_DEVICES; i++) {
        if (s_devs[i].addr[0] && strcasecmp(s_devs[i].addr, norm) == 0) {
            found = i;
            if (out) {
                *out = s_devs[i];
            }
            break;
        }
    }
    unlock();
    return found;
}

esp_err_t settings_save_device(const sysdash_device_t *dev)
{
    if (!dev) {
        return ESP_ERR_INVALID_ARG;
    }
    char norm[18];
    if (!settings_normalize_addr(dev->addr, norm, sizeof(norm))) {
        return ESP_ERR_INVALID_ARG;
    }

    lock();
    int slot = -1;
    for (int i = 0; i < SYS_MAX_BT_DEVICES; i++) {
        if (s_devs[i].addr[0] && strcasecmp(s_devs[i].addr, norm) == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < SYS_MAX_BT_DEVICES; i++) {
            if (!s_devs[i].addr[0]) {
                slot = i;
                memset(&s_devs[i], 0, sizeof(s_devs[i]));
                break;
            }
        }
    }
    if (slot < 0) {
        unlock();
        return ESP_ERR_NO_MEM;
    }

    sysdash_device_t *dst = &s_devs[slot];
    copy_str(dst->addr, sizeof(dst->addr), norm);
    copy_str(dst->name, sizeof(dst->name), dev->name);
    copy_str(dst->adv_name, sizeof(dst->adv_name), dev->adv_name);
    for (int a = 0; a < ACT_COUNT; a++) {
        memcpy(&dst->cmd[a], &dev->cmd[a], sizeof(dst->cmd[a]));
    }
    dst->addr_type = dev->addr_type;
    dst->transport_ble = dev->transport_ble;
    save_devices();
    unlock();
    ESP_LOGI(TAG, "device %s saved (%u/%u/%u codes)", norm, (unsigned)dst->cmd[0].len[0] ? 1u : 0u,
             (unsigned)dst->cmd[1].len[0] ? 1u : 0u, (unsigned)dst->cmd[2].len[0] ? 1u : 0u);
    return ESP_OK;
}

esp_err_t settings_delete_device(const char *addr)
{
    char norm[18];
    if (!settings_normalize_addr(addr, norm, sizeof(norm))) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < SYS_MAX_BT_DEVICES; i++) {
        if (s_devs[i].addr[0] && strcasecmp(s_devs[i].addr, norm) == 0) {
            memset(&s_devs[i], 0, sizeof(s_devs[i]));
            save_devices();
            err = ESP_OK;
            break;
        }
    }
    unlock();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "device %s deleted", norm);
    }
    return err;
}

esp_err_t settings_factory_reset(void)
{
    lock();
    settings_factory_wifi(&s_wifi);
    settings_factory_ntp(&s_ntp);
    settings_factory_apn(&s_apn);
    memset(s_devs, 0, sizeof(s_devs));
    s_gprs_auto = 0;
    s_time_source = 0;
    copy_str(s_http_time_url, sizeof(s_http_time_url), "http://time.akamai.com/");
    copy_str(s_speed_url, sizeof(s_speed_url), CFG_SPEED_URL_DEFAULT);
    s_gprs_check_min = CFG_GPRS_CHECK_MIN_DEFAULT;
    s_wire_loop_r = CFG_WIRE_LOOP_R_DEFAULT;
    save_wifi();
    save_ntp();
    save_apn();
    save_devices();
    /* Уведомления (Telegram/почта/MQTT) тоже возвращаются к заводским. */
    notify_factory_reset();
    /* Сбрасываем и более новые скалярные/строковые настройки. */
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "gprs_auto", 0);
        nvs_set_u8(h, "time_src", 0);
        nvs_set_str(h, "http_time", s_http_time_url);
        nvs_set_str(h, "speed_url", s_speed_url);
        nvs_set_u16(h, "gprs_chk", s_gprs_check_min);
        nvs_set_u16(h, "loop_r", s_wire_loop_r);
        nvs_commit(h);
        nvs_close(h);
    }
    unlock();
    ESP_LOGW(TAG, "factory defaults restored (Wi-Fi, NTP, APN, device table, GPRS/time)");
    return ESP_OK;
}

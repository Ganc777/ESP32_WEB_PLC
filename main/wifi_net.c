//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : wifi_net.c
//--------------------------------------------------------------
// Wi-Fi STA: подключение, ретраи, статистика.
//==============================================================

#include "wifi_net.h"

#include <stdio.h>
#include <string.h>

#include "app_config.h"
#include "esp_event.h"
#include "esp_coexist.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "eventlog.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "settings.h"

static const char *TAG = "wifi";

static wifi_stats_t s_stats;
static SemaphoreHandle_t s_lock;
static esp_netif_t *s_netif;
static esp_netif_t *s_ap_netif;
static volatile int s_retries;
static volatile bool s_started;
/* Была ли связь (получен IP) — для событий журнала «потеряна/подключено». */
static volatile bool s_link_up;
static esp_timer_handle_t s_retry_timer;

static void stats_lock(void);
static void stats_unlock(void);

/* После того как драйвер сдаётся (достигнут максимум ретраев), продолжаем
 * «подталкивать» его каждые 30 с, чтобы длительный сбой роутера/интернета не
 * оставил плату навсегда вне сети. */
static void wifi_retry_timer_cb(void *arg)
{
    (void)arg;
    stats_lock();
    const bool failed = (s_stats.state == WIFI_STATE_FAILED);
    stats_unlock();
    if (!failed) {
        return;
    }
    ESP_LOGW(TAG, "periodic retry after giving up");
    s_retries = 0;
    stats_lock();
    s_stats.state = WIFI_STATE_CONNECTING;
    stats_unlock();
    esp_wifi_connect();
}

/* Ограниченное копирование: массивы драйвера имеют фиксированный размер, а в
 * настройках может оказаться более длинный текст, поэтому усечение (с
 * завершающим нулём) — это ожидаемый результат. */
static void copy_field(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0) {
        return;
    }
    size_t n = strlen(src ? src : "");
    if (n >= dst_size) {
        n = dst_size - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void format_ip(esp_ip4_addr_t *ip, char *out, size_t out_size)
{
    snprintf(out, out_size, IPSTR, IP2STR(ip));
}

static void stats_lock(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void stats_unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static void apply_ap_record(wifi_ap_record_t *ap)
{
    stats_lock();
    s_stats.rssi = ap->rssi;
    s_stats.channel = ap->primary;
    /* Общая запись AP не содержит уровня шума; сообщаем 0, чтобы интерфейс
     * показал «не измерено» вместо выдуманного числа. */
    s_stats.noise_floor = 0;
    snprintf(s_stats.bssid, sizeof(s_stats.bssid), "%02X:%02X:%02X:%02X:%02X:%02X",
             ap->bssid[0], ap->bssid[1], ap->bssid[2], ap->bssid[3], ap->bssid[4], ap->bssid[5]);
    stats_unlock();
}

static void apply_ip_config(const sysdash_wifi_cfg_t *cfg)
{
    if (!s_netif || !cfg) {
        return;
    }
    if (cfg->ip.dhcp) {
        /* Возвращаемся к аренде, которую выдаёт роутер. */
        esp_netif_dhcpc_start(s_netif);
        stats_lock();
        s_stats.static_ip = false;
        snprintf(s_stats.ip, sizeof(s_stats.ip), "%s", "");
        stats_unlock();
        ESP_LOGI(TAG, "address from DHCP");
        return;
    }

    esp_netif_ip_info_t ip_info;
    memset(&ip_info, 0, sizeof(ip_info));
    ip_info.ip.addr = esp_ip4addr_aton(cfg->ip.addr);
    ip_info.gw.addr = esp_ip4addr_aton(cfg->ip.gw);
    ip_info.netmask.addr = esp_ip4addr_aton(cfg->ip.mask);
    esp_err_t err = esp_netif_dhcpc_stop(s_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGW(TAG, "dhcpc stop: %s", esp_err_to_name(err));
    }
    err = esp_netif_set_ip_info(s_netif, &ip_info);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "static IP %s not applied: %s", cfg->ip.addr, esp_err_to_name(err));
        return;
    }
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = esp_ip4addr_aton(cfg->ip.dns[0] ? cfg->ip.dns : CFG_IP_DNS_MAIN);
    esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &dns);
    dns.ip.u_addr.ip4.addr = esp_ip4addr_aton(CFG_IP_DNS_BACKUP);
    esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_BACKUP, &dns);
    stats_lock();
    s_stats.static_ip = true;
    stats_unlock();
    ESP_LOGI(TAG, "static IP %s/%s, gateway %s", cfg->ip.addr, cfg->ip.mask, cfg->ip.gw);
}

static void apply_ap_config(const sysdash_wifi_cfg_t *cfg)
{
    wifi_config_t ap_cfg;
    memset(&ap_cfg, 0, sizeof(ap_cfg));
    copy_field((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid), cfg->ap_ssid);
    copy_field((char *)ap_cfg.ap.password, sizeof(ap_cfg.ap.password), cfg->ap_pass);
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = cfg->ap_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    ap_cfg.ap.channel = 6;
    esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);

    /* Адрес точки доступа = адрес DHCP-сервера. Меняем его до запуска AP; при
     * смене на лету DHCP перезапускается, и телефон получает адрес из новой
     * подсети (поэтому после смены нужно переподключить телефон). */
    if (s_ap_netif && cfg->ap_ip[0]) {
        esp_netif_ip_info_t info;
        memset(&info, 0, sizeof(info));
        info.ip.addr = esp_ip4addr_aton(cfg->ap_ip);
        info.gw.addr = info.ip.addr;
        info.netmask.addr = esp_ip4addr_aton("255.255.255.0");
        if (info.ip.addr) {
            esp_netif_dhcps_stop(s_ap_netif);
            const esp_err_t ip_err = esp_netif_set_ip_info(s_ap_netif, &info);
            esp_netif_dhcps_start(s_ap_netif);
            if (ip_err != ESP_OK) {
                ESP_LOGW(TAG, "SoftAP address %s not applied: %s", cfg->ap_ip,
                         esp_err_to_name(ip_err));
            } else {
                ESP_LOGI(TAG, "SoftAP address %s", cfg->ap_ip);
            }
        }
    }
    ESP_LOGI(TAG, "SoftAP \"%s\" (%s)", cfg->ap_ssid,
             cfg->ap_pass[0] ? "WPA2" : "open");
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        wifi_ap_record_t ap = {0};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            apply_ap_record(&ap);
            ESP_LOGI(TAG, "associated with \"%.*s\"", 32, (const char *)ap.ssid);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
        stats_lock();
        s_stats.connected = false;
        s_stats.state = WIFI_STATE_CONNECTING;
        s_stats.disconnect_count++;
        stats_unlock();
        /* Событие «связь потеряна» — один раз на обрыв (roaming-переключение
         * не считаем потерей и не пишем в журнал). */
        if (ev->reason != WIFI_REASON_ROAMING && s_link_up) {
            s_link_up = false;
            char msg[64];
            snprintf(msg, sizeof(msg), "связь потеряна (reason %d)", ev->reason);
            eventlog_add(EVT_DISCONNECT, "Wi-Fi", "сеть", msg, ev->reason);
        }
        if (s_retries < CFG_WIFI_MAX_RETRY) {
            s_retries++;
            /* Причина динамического отключения возникает при каждой
             * перезагрузке, пока AP перевыпускает ключи; это не сбой, достойный
             * логирования на уровне WARN. */
            if (ev->reason != WIFI_REASON_ROAMING) {
                ESP_LOGW(TAG, "disconnected (reason %d), retry %d/%d", ev->reason, s_retries,
                         CFG_WIFI_MAX_RETRY);
            }
            esp_wifi_connect();
        } else {
            ESP_LOGE(TAG, "giving up after %d retries (reason %d)", CFG_WIFI_MAX_RETRY,
                     ev->reason);
            stats_lock();
            s_stats.state = WIFI_STATE_FAILED;
            stats_unlock();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        char ip[16];
        format_ip(&ev->ip_info.ip, ip, sizeof(ip));
        ESP_LOGI(TAG, "got IP %s", ip);
        stats_lock();
        s_stats.connected = true;
        s_stats.state = WIFI_STATE_CONNECTED;
        s_stats.connect_count++;
        snprintf(s_stats.ip, sizeof(s_stats.ip), "%s", ip);
        format_ip(&ev->ip_info.gw, s_stats.gw, sizeof(s_stats.gw));
        format_ip(&ev->ip_info.netmask, s_stats.mask, sizeof(s_stats.mask));
        stats_unlock();
        if (!s_link_up) {
            s_link_up = true;
            char msg[64];
            snprintf(msg, sizeof(msg), "подключено, IP %s", ip);
            eventlog_add(EVT_CONNECT, "Wi-Fi", "сеть", msg, 0);
        }
        s_retries = 0;
    }
}

esp_err_t wifi_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();

    sysdash_wifi_cfg_t cfg;
    settings_wifi(&cfg);

    memset(&s_stats, 0, sizeof(s_stats));
    s_stats.state = WIFI_STATE_CONNECTING;
    snprintf(s_stats.ssid, sizeof(s_stats.ssid), "%s", cfg.ssid);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_netif = esp_netif_create_default_wifi_sta();
    if (!s_netif) {
        return ESP_FAIL;
    }
    /* SoftAP netif всегда создаётся, чтобы режим можно было переключать во время
     * выполнения. */
    s_ap_netif = esp_netif_create_default_wifi_ap();

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        wifi_event_handler, NULL, NULL));

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    wifi_config_t wifi_cfg;
    memset(&wifi_cfg, 0, sizeof(wifi_cfg));
    copy_field((char *)wifi_cfg.sta.ssid, sizeof(wifi_cfg.sta.ssid), cfg.ssid);
    copy_field((char *)wifi_cfg.sta.password, sizeof(wifi_cfg.sta.password), cfg.pass);
    wifi_cfg.sta.threshold.authmode = cfg.pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wifi_cfg.sta.pmf_cfg.capable = true;
    wifi_cfg.sta.pmf_cfg.required = false;
    wifi_cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wifi_cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    /* Драйвер не хранит собственную копию: NVS — единственный источник истины. */
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(cfg.ap_enabled ? WIFI_MODE_APSTA : WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    if (cfg.ap_enabled) {
        apply_ap_config(&cfg);
    }

    uint8_t mac[6] = {0};
    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_STA, mac));
    snprintf(s_stats.mac, sizeof(s_stats.mac), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1],
             mac[2], mac[3], mac[4], mac[5]);

    /* Энергосбережение даёт задержку ~100 мс–1 с перед первым ответом
     * простаивающему клиенту, что дашборд воспринимает как неудачный опрос.
     * Монитору, питающемуся от сети, оно не нужно. */
    esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ps_err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi power save config: %s", esp_err_to_name(ps_err));
    } else {
        ESP_LOGI(TAG, "Wi-Fi power save disabled (low latency mode)");
    }

    ESP_LOGI(TAG, "connecting to \"%s\" (MAC %s)", cfg.ssid, s_stats.mac);
    ESP_ERROR_CHECK(esp_wifi_start());
    /* 2,4 ГГц диапазон занят соседними сетями: 40 МГц в каналах 5–13
     * ловит больше помех и даёт потери пакетов/джиттер. Для дашборда
     * пропускной способности HT20 с большим запасом, а устойчивость выше. */
    esp_err_t bw_err = esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    ESP_LOGI(TAG, "Wi-Fi bandwidth HT20: %s", esp_err_to_name(bw_err));
    /* Фоновый BLE-скан пультов не должен отбирать эфир у HTTP-дашборда:
     * Wi-Fi получает приоритет радио, BLE-связи и скан продолжают работать. */
    esp_err_t coex_err = esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
    ESP_LOGI(TAG, "radio preference Wi-Fi: %s", esp_err_to_name(coex_err));
    apply_ip_config(&cfg);
    const esp_timer_create_args_t retry_args = {
        .callback = wifi_retry_timer_cb,
        .name = "wifi_retry",
    };
    ESP_ERROR_CHECK(esp_timer_create(&retry_args, &s_retry_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_retry_timer, 30 * 1000000LL));
    s_started = true;
    return ESP_OK;
}

void wifi_get_stats(wifi_stats_t *out)
{
    if (!out) {
        return;
    }
    stats_lock();
    *out = s_stats;
    bool connected = s_stats.connected;
    stats_unlock();

    /* Обновляем живые значения канала по требованию: RSSI меняется с каждым
     * маяком. */
    if (connected) {
        wifi_ap_record_t ap = {0};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            apply_ap_record(&ap);
            stats_lock();
            *out = s_stats;
            stats_unlock();
        }
    }
}

void wifi_get_ap_info(bool *enabled, char *ssid, size_t ssid_cap, char *ip, size_t ip_cap)
{
    if (enabled) {
        *enabled = false;
    }
    if (ssid && ssid_cap) {
        ssid[0] = '\0';
    }
    if (ip && ip_cap) {
        ip[0] = '\0';
    }
    if (!s_ap_netif) {
        return;
    }
    wifi_mode_t mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&mode) != ESP_OK ||
        (mode != WIFI_MODE_AP && mode != WIFI_MODE_APSTA)) {
        return;
    }
    if (enabled) {
        *enabled = true;
    }
    wifi_config_t ap_cfg;
    memset(&ap_cfg, 0, sizeof(ap_cfg));
    if (ssid && esp_wifi_get_config(WIFI_IF_AP, &ap_cfg) == ESP_OK) {
        snprintf(ssid, ssid_cap, "%s", (const char *)ap_cfg.ap.ssid);
    }
    esp_netif_ip_info_t info;
    memset(&info, 0, sizeof(info));
    if (ip && esp_netif_get_ip_info(s_ap_netif, &info) == ESP_OK) {
        format_ip(&info.ip, ip, ip_cap);
    }
}

esp_err_t wifi_apply(void)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    sysdash_wifi_cfg_t cfg;
    settings_wifi(&cfg);

    /* Изменение конфигурации станции разрывает текущее соединение; обработчик
     * STA_START / DISCONNECTED переподключается с новыми учётными данными. */
    s_retries = 0;
    stats_lock();
    s_stats.state = WIFI_STATE_CONNECTING;
    snprintf(s_stats.ssid, sizeof(s_stats.ssid), "%s", cfg.ssid);
    stats_unlock();

    esp_wifi_disconnect();

    wifi_config_t wifi_cfg;
    memset(&wifi_cfg, 0, sizeof(wifi_cfg));
    copy_field((char *)wifi_cfg.sta.ssid, sizeof(wifi_cfg.sta.ssid), cfg.ssid);
    copy_field((char *)wifi_cfg.sta.password, sizeof(wifi_cfg.sta.password), cfg.pass);
    wifi_cfg.sta.threshold.authmode = cfg.pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wifi_cfg.sta.pmf_cfg.capable = true;
    wifi_cfg.sta.pmf_cfg.required = false;
    wifi_cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wifi_cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_config: %s", esp_err_to_name(err));
        return err;
    }
    esp_wifi_set_mode(cfg.ap_enabled ? WIFI_MODE_APSTA : WIFI_MODE_STA);
    if (cfg.ap_enabled) {
        apply_ap_config(&cfg);
    }
    apply_ip_config(&cfg);
    esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    esp_wifi_connect();
    ESP_LOGI(TAG, "applied \"%s\" (%s)", cfg.ssid,
             cfg.ip.dhcp ? "DHCP" : cfg.ip.addr);
    return ESP_OK;
}

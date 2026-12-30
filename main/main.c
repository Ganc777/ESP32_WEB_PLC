//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : main.c
//--------------------------------------------------------------
// Точка входа и инициализация: NVS, IP5306 (повышение и удержание включения), Wi-Fi,
// HTTP-сервер, SNTP, BLE, модем, логика. Также — контроллер синего
// светодиода GPIO13 (базовый уровень + вспышки по событиям).
//
// Важно:
//   - Первым делом «захватываем» питание: SYS_CTL0=0x37, иначе IP5306
//     снимет выход через несколько секунд.
//   - Таймаут вспышки светодиода — int64_t (мкс): 32-битный счётчик
//     обернулся бы через ~71 мин.
//==============================================================
#include <stdio.h>
#include <string.h>

#include "app_config.h"
#include "logbuf.h"
#include "bt_dash.h"
#include "modem_sim800.h"
#include "diag.h"
#include "notify.h"
#include "net_health.h"
#include "power_ip5306.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_coexist.h"
#include "eventlog.h"
#include "gpio_test.h"
#include "logic_engine.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "settings.h"
#include "shared.h"
#include "sysinfo.h"
#include "time_sync.h"
#include "thermo1820.h"
#include "web_server.h"
#include "wifi_net.h"

static const char *TAG = "main";

/* Питание на батарейной шине держится только пока «защёлкнут» boost IP5306:
 * это контроллер повербанка, и он снимает выход через несколько секунд после
 * включения, если не видит достаточной нагрузки. Поэтому самое первое действие
 * после сброса — запись по I2C, и только потом включается светодиод. Горящий
 * светодиод означает «попытка защёлки сделана», а не просто «CPU работает».
 *
 * Светодиод (GPIO13, активный высокий через R19) — только индикатор, он не
 * может удержать шину. */
static void power_hold_early(void)
{
    uint8_t before = 0, after = 0;
    const esp_err_t err = ip5306_boost_hold(&before, &after);

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << CFG_LED_GPIO,
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level((gpio_num_t)CFG_LED_GPIO, 1);

    if (err == ESP_OK) {
        ESP_LOGW(TAG, "power: IP5306 latched, SYS_CTL0 0x%02X -> 0x%02X (bit5 boost=%d, bit1 keep=%d)",
                 before, after, ip5306_boost_enabled(), ip5306_boost_keep_on());
    } else {
        ESP_LOGW(TAG, "power: IP5306 latch FAILED (%s), SYS_CTL0 read 0x%02X", esp_err_to_name(err), before);
    }
}

/* ---------- синий светодиод (GPIO13): индикатор событий ---------- */
static volatile int64_t s_led_flash_until_us;
static volatile bool     s_led_call_blink;
static volatile bool     s_led_base;      /* постоянный уровень (выход логики / ручной) */

void led_flash_ms(uint32_t ms)
{
    s_led_flash_until_us = esp_timer_get_time() + (int64_t)ms * 1000;
}

void led_call_blink(bool on)
{
    s_led_call_blink = on;
}

void led_set_base(bool on)
{
    s_led_base = on;
}

void led_set_manual(bool on)
{
    s_led_base = on;
}

static void led_task(void *arg)
{
    (void)arg;
    for (;;) {
        bool on;
        if (s_led_call_blink) {
            /* Быстрое мигание ~150 мс вкл / 150 мс выкл, пока звенит телефон. */
            on = ((esp_timer_get_time() / 150000LL) & 1) == 0;
        } else if (esp_timer_get_time() < s_led_flash_until_us) {
            /* Инвертируем постоянный уровень, чтобы событие было видно и когда
             * светодиод уже горит, и когда погашен, затем возвращаем прежнее. */
            on = !s_led_base;
        } else {
            on = s_led_base;   /* возврат к прежнему постоянному состоянию */
        }
        gpio_set_level((gpio_num_t)CFG_LED_GPIO, on ? 1 : 0);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* Через пять секунд после загрузки: шина либо удержалась, либо нет. Погасив
 * здесь светодиод (а не сразу), мы делаем разницу видимой без UART: при
 * неисправном питании светодиод гаснет вместе с питанием на ~3 с, а при
 * исправной батарее — на 5 с. */
static void power_indicator_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(5000));
    gpio_set_level((gpio_num_t)CFG_LED_GPIO, 0);
    diag_alive_mark();
    ESP_LOGI(TAG, "power: 5 s alive on boot #%u", (unsigned)diag_boots());
    /* Дальше светодиодом управляет задача индикации вызова/команд. */
    xTaskCreate(led_task, "led", 2048, NULL, 3, NULL);
    vTaskDelete(NULL);
}

static void nvs_boot(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

/* Радиомодуль может так загрузить Wi-Fi, что отправка HTTP никогда не
 * завершится: обработчик останется заблокированным, сокет — открытым, и через
 * некоторое время плата станет недоступной, тогда как Bluetooth продолжит
 * работать. В такой ситуации спасёт только перезапуск, и он должен произойти
 * без участия человека. */
static void web_watchdog_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        const int64_t busy = web_request_busy_us();
        if (busy > 30LL * 1000 * 1000) {
            ESP_LOGE(TAG, "HTTP request stuck for %lld s — restarting the board",
                     (long long)(busy / 1000000));
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
        }
    }
}

/* Сетевой сторож: Wi‑Fi пропал и не вернулся за CFG_NET_WDT_SEC — программный
 * esp_restart(). При программном сбросе хвост лога (prevlog) остаётся в RTC,
 * а после старта приходит уведомление «Перезагрузка». Сторож вооружается только
 * после первой удачной связи: плата без настроенных Wi‑Fi-учёток не будет
 * перезагружаться по кругу. */
static void net_watchdog_task(void *arg)
{
    (void)arg;
    bool armed = false;
    int64_t lost_us = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        wifi_stats_t st;
        wifi_get_stats(&st);
        if (st.connected) {
            if (!armed) {
                ESP_LOGI(TAG, "net watchdog armed: limit %d s", CFG_NET_WDT_SEC);
            }
            armed = true;
            lost_us = 0;
            continue;
        }
        if (!armed) {
            continue;
        }
        const int64_t now = esp_timer_get_time();
        if (lost_us == 0) {
            lost_us = now;
            ESP_LOGW(TAG, "net watchdog: Wi-Fi lost, waiting %d s before restart",
                     CFG_NET_WDT_SEC);
        } else if (now - lost_us >= (int64_t)CFG_NET_WDT_SEC * 1000000LL) {
            ESP_LOGE(TAG, "net watchdog: no Wi-Fi for %d s — restarting the board",
                     CFG_NET_WDT_SEC);
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
        }
    }
}

/* Читает состояние кнопки «самотест», если она есть на плате, и превращает
 * нажатие в событие, чтобы плитка работала без телефона. */
static void self_test_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        ESP_LOGD(TAG, "uptime %u s, free heap %u", (unsigned)(xTaskGetTickCount() / 1000U),
                 (unsigned)esp_get_free_heap_size());
    }
}

void app_main(void)
{
    /* Захватываем лог в память раньше всего остального, чтобы проблемы BLE
     * можно было прочитать из /api/logs, даже если монитор UART не подключён. */
    logbuf_init();
    shared_print_env();
    /* Физический объём PSRAM (чип) против доступного heap: на ESP32 адресуемо
     * не больше 4 МБ, а часть PSRAM занята статикой (EXT_RAM_BSS_ATTR). */
    ESP_LOGI(TAG, "psram chip: %u KB, heap total: %u KB",
             (unsigned)(esp_psram_get_size() / 1024U),
             (unsigned)(heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024U));
    ESP_LOGI(TAG, "sysdash %s starting", CFG_FW_VERSION);

    /* Сначала батарея: без этого IP5306 отключит шину 5 В примерно через 3 с. */
    power_hold_early();

    /* USB-UART (CH9102) питается от USB-кабеля. Когда кабель отключён, его
     * линия TX может «просесть» до уровня break/low; держим GPIO3 высоким,
     * чтобы консольный RX не «плавал» и не ловил помехи.
     *
     * НЕ вызываем здесь uart_disable_rx_intr(UART_NUM_0): консоль использует
     * ROM-драйвер, p_uart_obj[0] == NULL, и uart_disable_intr_mask() паникует
     * (LoadProhibited в uart.c:498) — это уводило плату в цикл перезагрузок. */
    gpio_set_pull_mode(GPIO_NUM_3, GPIO_PULLUP_ONLY);

    nvs_boot();
    diag_init();
    /* Сначала настройки: Wi-Fi-учётки, NTP-сервер и таблица устройств живут в
     * NVS, а app_config.h — заводские значения по умолчанию. */
    ESP_ERROR_CHECK(settings_init());
    eventlog_init();
    ESP_ERROR_CHECK(telemetry_init());

    ESP_ERROR_CHECK(wifi_start());

    /* HTTP-сервер привязывается к интерфейсу станции; запускать его до
     * поднятия линка можно — соединения придут, когда появится адрес. */
    ESP_ERROR_CHECK(web_server_start());

    /* SNTP сам повторяет попытки, поэтому может стартовать до поднятия линка. */
    ESP_ERROR_CHECK(time_sync_init());

    bt_init();
    /* BLE-контроллер инициализируется после Wi-Fi и в некоторых сборках
     * переписывает preference; подтверждаем приоритет Wi-Fi ещё раз. */
    {
        const esp_err_t coex_err = esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
        if (coex_err == ESP_OK) {
            ESP_LOGI(TAG, "radio preference Wi-Fi after BLE: ESP_OK");
        } else {
            ESP_LOGW(TAG, "radio preference Wi-Fi after BLE: %s", esp_err_to_name(coex_err));
        }
    }

    /* IP5306 был инициализирован и защёлкнут в самом начале (power_hold_early). */

    /* Модем поднимает свою задачу и включается в фоне: дашборд должен
     * работать даже без SIM или антенны. */
    gpio_test_init();
    modem_init();

    /* Логический граф на свободных выводах GPIO (страница «Логика»). */
    logic_engine_init();
    thermo1820_init();
    logic_set_sms_sender(modem_sms_send);
    logic_set_call_senders(modem_call_dial, modem_call_hangup);
    /* Уведомления (Telegram/почта/MQTT): фоновая задача, конфиг в NVS. */
    notify_init();
    /* Доступность интернета определяется TCP-проверкой через каждый канал
     * отдельно; именно она переключает default netif Wi-Fi <-> PPP. */
    net_health_init();
    /* Блоки логики «Текст в TG/EML» отправляют через очередь уведомлений
     * (TLS не помещается в стек задачи логики). */
    logic_set_notify_sender(notify_block_request);

    /* Без события загрузки: одна строка на каждый ребут превращала таблицу
     * событий в кучу «dashboard started» после нескольких перезапусков.
     * Время работы и причина сброса на странице «Система» и так говорят,
     * когда плата стартовала. */
    ESP_LOGI(TAG, "open http://%s/ after the board joins the configured network",
             CFG_IP_ADDR);

    xTaskCreate(self_test_task, "self_test", 3072, NULL, 2, NULL);
    /* 4 КиБ: diag_alive_mark() пишет в NVS, а цепочка вызовов NVS не
     * помещается в 2 КиБ — переполнение стека здесь перезагружало плату
     * каждые 5 с. */
    xTaskCreate(power_indicator_task, "pwr_led", 4096, NULL, 2, NULL);
    xTaskCreate(web_watchdog_task, "web_wdt", 2048, NULL, 2, NULL);
    xTaskCreate(net_watchdog_task, "net_wdt", 3072, NULL, 2, NULL);
}

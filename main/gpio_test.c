#include "gpio_test.h"

#include <stdio.h>
#include <string.h>

#include "app_config.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* Контроллер синего LED в main.c: события (вызов/команда) и ручная защёлка. */
void led_set_manual(bool on);
void led_flash_ms(uint32_t ms);

static const char *TAG = "gpio";

typedef struct {
    uint8_t pin;
    uint8_t output_ok;
    const char *name;
    const char *note;
} pin_desc_t;

/* Выводные пины платы AM-036 в том порядке, в котором их перечисляет страница.
 * Пины Flash (6-11), PSRAM (16/17) и UART0 (1/3) намеренно отсутствуют.
 * output_ok = 0 означает "управляется прошивкой или только вход": страница
 * показывает текущий уровень, но без переключателя, чтобы переключение не
 * нарушило работу модема/Wi-Fi/I2C. */
static const pin_desc_t s_desc[] = {
    {4, 0, "PWRKEY", "модем: управляется прошивкой"},
    {5, 0, "RST",    "MODEM RST (управляется прошивкой)"},
    {13, 1, "LED",   "программно: вызов и команды пультов"},
    {21, 0, "SDA",   "I2C IP5306 (прошивка)"},
    {22, 0, "SCL",   "I2C IP5306 (прошивка)"},
    {23, 0, "POWER", "питание модема (прошивка)"},
    {26, 0, "RX модема", "UART модема (прошивка)"},
    {27, 0, "TX модема", "UART модема (прошивка)"},
    {32, 0, "GPIO32", "DTR модема (прошивка)"},
    {33, 0, "GPIO33", "RI модема (прошивка)"},
    {2,  1, "GPIO2",  "strapping"},
    {14, 1, "GPIO14", ""},
    {15, 1, "GPIO15", "strapping"},
    {18, 1, "GPIO18", ""},
    {19, 1, "GPIO19", ""},
    {25, 1, "GPIO25", ""},
    {34, 0, "GPIO34", "только вход"},
    {35, 0, "VBAT",   "АЦП: АКБ через R42/R43 100k, Uакб = Uпина x2,0"},
    {36, 0, "VP",     "только вход"},
    {39, 0, "VN",     "только вход"},
};

typedef struct {
    uint8_t configured;
    uint8_t mode;
    uint8_t level;
} pin_state_t;

static pin_state_t s_state[sizeof(s_desc) / sizeof(s_desc[0])];

static int index_of(int pin)
{
    for (int i = 0; i < (int)(sizeof(s_desc) / sizeof(s_desc[0])); i++) {
        if (s_desc[i].pin == pin) {
            return i;
        }
    }
    return -1;
}

void gpio_test_init(void)
{
    memset(s_state, 0, sizeof(s_state));
    ESP_LOGI(TAG, "gpio bench ready (%d pins, nothing driven)", (int)(sizeof(s_desc) / sizeof(s_desc[0])));
}

int gpio_test_snapshot(gpio_test_info_t *out, int max)
{
    if (!out || max <= 0) {
        return 0;
    }
    int n = 0;
    for (int i = 0; i < (int)(sizeof(s_desc) / sizeof(s_desc[0])) && n < max; i++) {
        gpio_test_info_t *o = &out[n++];
        memset(o, 0, sizeof(*o));
        o->pin = s_desc[i].pin;
        o->output_ok = s_desc[i].output_ok;
        o->mode = s_state[i].mode;
        /* Всегда ФИЗИЧЕСКИЙ уровень, в том числе для выходов: страница
         * показывает точку по реальному чтению пина, поэтому видно
         * "переключатель включён, а пин остаётся 0" (КЗ или линия,
         * удерживаемая извне). */
        o->level = (uint8_t)(gpio_get_level((gpio_num_t)s_desc[i].pin) ? 1 : 0);
        snprintf(o->name, sizeof(o->name), "%s", s_desc[i].name);
        snprintf(o->note, sizeof(o->note), "%s", s_desc[i].note);
    }
    return n;
}

esp_err_t gpio_test_set(int pin, int level)
{
    const int i = index_of(pin);
    if (i < 0 || !s_desc[i].output_ok) {
        return ESP_ERR_INVALID_ARG;
    }
    if (pin == CFG_LED_GPIO) {
        led_set_manual(level ? true : false);
        return ESP_OK;
    }
    /* INPUT_OUTPUT намеренно: при простом GPIO_MODE_OUTPUT ESP32 отключает
     * input buffer, gpio_get_level() всегда возвращает 0, и страница не может
     * показать реальное состояние пина (а переключатель никогда бы не
     * переключался). */
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << pin),
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    const esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        return err;
    }
    gpio_set_level((gpio_num_t)pin, level ? 1 : 0);
    s_state[i].configured = 1;
    s_state[i].mode = 1;
    s_state[i].level = level ? 1 : 0;
    ESP_LOGW(TAG, "GPIO%d (%s) = %d", pin, s_desc[i].name, level ? 1 : 0);
    return ESP_OK;
}

esp_err_t gpio_test_pulse(int pin, int ms)
{
    const int i = index_of(pin);
    if (i < 0 || !s_desc[i].output_ok) {
        return ESP_ERR_INVALID_ARG;
    }
    if (pin == CFG_LED_GPIO) {
        if (ms <= 0) {
            ms = 500;
        }
        if (ms > 5000) {
            ms = 5000;
        }
        led_flash_ms((uint32_t)ms);
        return ESP_OK;
    }
    if (ms <= 0) {
        ms = 500;
    }
    if (ms > 5000) {
        ms = 5000;
    }
    /* Инвертировать ТЕКУЩИЙ выход на `ms`, затем восстановить: именно это
     * означает "импульс" для PWRKEY (низкий импульс при высоком уровне покоя)
     * и для любого пина, который проверяет пользователь. */
    const int cur = s_state[i].configured ? s_state[i].level : 0;
    esp_err_t err = gpio_test_set(pin, cur ? 0 : 1);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(ms));
    return gpio_test_set(pin, cur);
}

esp_err_t gpio_test_input(int pin)
{
    const int i = index_of(pin);
    if (i < 0 || !s_desc[i].output_ok) {
        return ESP_ERR_INVALID_ARG;
    }
    if (pin == CFG_LED_GPIO) {
        led_set_manual(false);
        return ESP_OK;
    }
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << pin),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    const esp_err_t err = gpio_config(&io);
    if (err == ESP_OK) {
        s_state[i].configured = 1;
        s_state[i].mode = 0;
        s_state[i].level = (uint8_t)(gpio_get_level((gpio_num_t)pin) ? 1 : 0);
    }
    return err;
}

int gpio_test_level(int pin)
{
    const int i = index_of(pin);
    if (i < 0) {
        return -1;
    }
    return gpio_get_level((gpio_num_t)pin) ? 1 : 0;
}

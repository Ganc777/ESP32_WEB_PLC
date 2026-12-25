#include "thermo1820.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "logic_engine.h"

static const char *TAG = "thermo1820";
static portMUX_TYPE s_ow_mux = portMUX_INITIALIZER_UNLOCKED;

#define OW_SKIP_ROM      0xCC
#define OW_READ_ROM      0x33
#define OW_CONVERT_T     0x44
#define OW_READ_SCRATCH  0xBE
#define OW_FAMILY_S20    0x10
#define OW_FAMILY_B20    0x28
#define OW_MAX_PINS      6

static void ow_release(int pin)
{
    gpio_set_level((gpio_num_t)pin, 1);   /* open-drain: 1 — отпустить шину */
}

static void ow_config(int pin)
{
    gpio_config_t io = { 0 };
    io.pin_bit_mask = 1ULL << pin;
    io.mode = GPIO_MODE_INPUT_OUTPUT_OD;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io);
    ow_release(pin);
}

static bool ow_reset(int pin)
{
    bool present;
    portENTER_CRITICAL(&s_ow_mux);
    gpio_set_level((gpio_num_t)pin, 0);
    esp_rom_delay_us(480);
    ow_release(pin);
    esp_rom_delay_us(70);
    present = gpio_get_level((gpio_num_t)pin) == 0;
    esp_rom_delay_us(410);
    portEXIT_CRITICAL(&s_ow_mux);
    return present;
}

static void ow_write_bit(int pin, uint8_t bit)
{
    portENTER_CRITICAL(&s_ow_mux);
    gpio_set_level((gpio_num_t)pin, 0);
    if (bit) {
        esp_rom_delay_us(2);
        ow_release(pin);
        esp_rom_delay_us(60);
    } else {
        esp_rom_delay_us(60);
        ow_release(pin);
        esp_rom_delay_us(5);
    }
    portEXIT_CRITICAL(&s_ow_mux);
}

static uint8_t ow_read_bit(int pin)
{
    portENTER_CRITICAL(&s_ow_mux);
    gpio_set_level((gpio_num_t)pin, 0);
    esp_rom_delay_us(2);
    ow_release(pin);
    esp_rom_delay_us(10);
    uint8_t v = gpio_get_level((gpio_num_t)pin) ? 1 : 0;
    esp_rom_delay_us(53);
    portEXIT_CRITICAL(&s_ow_mux);
    return v;
}

static void ow_write_byte(int pin, uint8_t v)
{
    for (int i = 0; i < 8; i++) {
        ow_write_bit(pin, (uint8_t)(v >> i) & 1u);
    }
}

static uint8_t ow_read_byte(int pin)
{
    uint8_t v = 0;
    for (int i = 0; i < 8; i++) {
        if (ow_read_bit(pin)) {
            v |= (uint8_t)(1u << i);
        }
    }
    return v;
}

static uint8_t ow_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1u) ? (uint8_t)((crc >> 1) ^ 0x8C) : (uint8_t)(crc >> 1);
        }
    }
    return crc;
}

/* Читает ROM одного устройства на линии: по семейству выбирается формат
 * температуры (DS18B20 — 12-bit scratchpad, DS18S20/DS1820 — 9-bit). */
static uint8_t ow_family(int pin)
{
    if (!ow_reset(pin)) {
        return 0;
    }
    ow_write_byte(pin, OW_READ_ROM);
    uint8_t rom[8];
    for (int i = 0; i < 8; i++) {
        rom[i] = ow_read_byte(pin);
    }
    if (ow_crc8(rom, 7) != rom[7]) {
        return 0;
    }
    if (rom[0] == OW_FAMILY_B20 || rom[0] == OW_FAMILY_S20) {
        return rom[0];
    }
    ESP_LOGW(TAG, "неизвестное семейство 1-Wire: %02X", (unsigned)rom[0]);
    return 0;
}

static bool ow_start_convert(int pin)
{
    if (!ow_reset(pin)) {
        return false;
    }
    ow_write_byte(pin, OW_SKIP_ROM);
    ow_write_byte(pin, OW_CONVERT_T);
    return true;
}

/* Читает scratchpad и возвращает температуру в десятых °C.
 * tenths — округлённое значение со знаком; negative — знак исходного
 * значения (даже если после округления tenths == 0). */
static bool ow_read_temp(int pin, uint8_t family, int16_t *tenths, bool *negative)
{
    if (!ow_reset(pin)) {
        return false;
    }
    ow_write_byte(pin, OW_SKIP_ROM);
    ow_write_byte(pin, OW_READ_SCRATCH);
    uint8_t sp[9];
    for (int i = 0; i < 9; i++) {
        sp[i] = ow_read_byte(pin);
    }
    if (ow_crc8(sp, 8) != sp[8]) {
        return false;
    }
    const int16_t raw = (int16_t)((uint16_t)sp[0] | ((uint16_t)sp[1] << 8));
    const float c = (family == OW_FAMILY_B20) ? ((float)raw * 0.0625f)
                                             : ((float)raw * 0.5f);
    const bool neg = c < 0.0f;
    const float abs_c = fabsf(c);
    const int32_t a10 = (int32_t)(abs_c * 10.0f + 0.5f);
    *tenths = (int16_t)(neg ? -a10 : a10);
    *negative = neg;
    return true;
}

typedef struct {
    uint8_t pin;
    uint8_t family;
} thermo_pin_t;

static void thermo_task(void *arg)
{
    (void)arg;
    uint8_t indices[LOGIC_MAX_BLOCKS];
    uint8_t pins[LOGIC_MAX_BLOCKS];
    for (;;) {
        if (!logic_is_running()) {
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }
        int n = logic_thermo_list(indices, pins, LOGIC_MAX_BLOCKS);
        if (n <= 0) {
            vTaskDelay(pdMS_TO_TICKS(400));
            continue;
        }
        thermo_pin_t work[OW_MAX_PINS];
        int nw = 0;
        for (int i = 0; i < n; i++) {
            bool seen = false;
            for (int w = 0; w < nw; w++) {
                if (work[w].pin == pins[i]) {
                    seen = true;
                    break;
                }
            }
            if (!seen && nw < OW_MAX_PINS) {
                work[nw].pin = pins[i];
                work[nw].family = 0;
                nw++;
            }
        }

        /* Преобразование запускаем сразу на всех шинах, затем ждём 12-битное
         * время преобразования. Чтение каждого scratchpad занимает ~5 мс. */
        for (int w = 0; w < nw; w++) {
            ow_config(work[w].pin);
            uint8_t family = ow_family(work[w].pin);
            if (family && ow_start_convert(work[w].pin)) {
                work[w].family = family;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(800));

        for (int w = 0; w < nw; w++) {
            int16_t tenths = 0;
            bool neg = false;
            bool valid = work[w].family &&
                         ow_read_temp(work[w].pin, work[w].family, &tenths, &neg);
            for (int i = 0; i < n; i++) {
                if (pins[i] == work[w].pin) {
                    logic_thermo_publish(indices[i], tenths, neg, valid);
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void thermo1820_init(void)
{
    if (xTaskCreate(thermo_task, "thermo", 4096, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "задача термометра не создана");
    }
}

/*
 * tcalldash — GPIO bench: drive and read the header pins from the browser.
 *
 * The page shows the board photo with a switch on each side and a table of the
 * pins that matter for the modem/power diagnosis. Nothing is configured until
 * the user flips a switch, so the feature cannot disturb the boot sequence.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define GPIO_TEST_MAX 20

typedef struct {
    uint8_t pin;
    uint8_t mode;      /* 0 = input, 1 = output */
    uint8_t level;     /* driven level (output) or read level (input) */
    uint8_t output_ok; /* false for input-only pins */
    char name[24];
    char note[64];
} gpio_test_info_t;

void gpio_test_init(void);

/* Snapshot for the API; returns the number of rows. */
int gpio_test_snapshot(gpio_test_info_t *out, int max);

/* Configures the pin as an output and drives it. Refuses input-only pins. */
esp_err_t gpio_test_set(int pin, int level);

/* Low pulse of `ms`, then high (the PWRKEY/KEY shape). */
esp_err_t gpio_test_pulse(int pin, int ms);

/* Back to a high-impedance input with a pull-up. */
esp_err_t gpio_test_input(int pin);

int gpio_test_level(int pin);

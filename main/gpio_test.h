/*
 * tcalldash — стенд GPIO: управление выводами разъёма и чтение их из браузера.
 *
 * Страница показывает фото платы с переключателем на каждом контакте и таблицу
 * пинов, важных для диагностики модема/питания. Ничего не настраивается, пока
 * пользователь не переключит тумблер, поэтому функция не мешает загрузке.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define GPIO_TEST_MAX 20

typedef struct {
    uint8_t pin;
    uint8_t mode;      /* 0 = вход, 1 = выход */
    uint8_t level;     /* выдаваемый уровень (выход) или читаемый уровень (вход) */
    uint8_t output_ok; /* false для выводов «только вход» */
    char name[24];
    char note[64];
} gpio_test_info_t;

void gpio_test_init(void);

/* Снимок для API; возвращает число строк. */
int gpio_test_snapshot(gpio_test_info_t *out, int max);

/* Настраивает вывод как выход и задаёт уровень. Отказывается от выводов «только вход». */
esp_err_t gpio_test_set(int pin, int level);

/* Низкий импульс на `ms`, затем высокий (форма PWRKEY/KEY). */
esp_err_t gpio_test_pulse(int pin, int ms);

/* Назад в высокоимпедансный вход с подтяжкой вверх. */
esp_err_t gpio_test_input(int pin);

int gpio_test_level(int pin);

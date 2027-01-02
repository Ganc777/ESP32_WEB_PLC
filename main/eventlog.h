//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : eventlog.h
//--------------------------------------------------------------
// API журнала событий.
//==============================================================
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_config.h"

void eventlog_init(void);

/* Добавляет событие. Потокобезопасно. Возвращает сохранённое событие. */
void eventlog_add(event_kind_t kind, const char *device, const char *source,
                  const char *message, int16_t value);

/* Неблокирующая запись для BLE-callback: без ESP_LOGI/UART и без ожидания
 * мьютекса дольше 2 мс. Возвращает false, если запись пропущена. */
bool eventlog_add_nb(event_kind_t kind, const char *device, const char *source,
                     const char *message, int16_t value);

/* Копирует не более `max` новейших событий, начиная с самого нового. Возвращает количество скопированных. */
size_t eventlog_snapshot(sysdash_event_t *out, size_t max);

/* Произвольный доступ по «индексу от новейшего» (0 = новейшее) для страницы событий. */
bool eventlog_at(size_t index, sysdash_event_t *out);

/* Количество событий, хранящихся в данный момент. */
size_t eventlog_count(void);

/* Удаляет все хранящиеся события (идентификаторы продолжают расти, клиенты остаются синхронизированы). */
void eventlog_clear(void);

/* Максимальный выданный на данный момент идентификатор; позволяет клиенту запрашивать только более новые события. */
uint32_t eventlog_last_id(void);

/* Формирует события новее `since` в виде JSON-массива в dst, начиная
 * с самого нового. Возвращает записанную длину (всегда корректный массив),
 * но не больше dst_size. Буфер должен быть не менее 4 КиБ для нескольких событий. */
int eventlog_render_since(uint32_t since, char *dst, size_t dst_size);

/* Формирует одно событие в виде JSON. Возвращает длину или 0, если оно не помещается. */
int event_to_json(const sysdash_event_t *ev, char *dst, size_t dst_size);

/* Вспомогательные функции JSON-кодирования, общие для обработчиков API. */
int json_escape_into(char *dst, size_t dst_size, const char *src);
const char *event_kind_name(int kind);

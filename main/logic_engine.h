//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : logic_engine.h
//--------------------------------------------------------------
// Движок визуальной логики: граф блоков, исполняемый синхронно
// каждые LOGIC_TICK_MS (5 мс). Схема хранится в NVS (переживает
// перезагрузку), пуск/стоп запоминаются.
//
// Сигналы — 0/1. Фронт определяется внутри блока по предыдущему
// входу, поэтому триггерные входы несут параметр «фронт». Обратные
// связи допустимы: сигнал распространяется на один тик позже.
//
// Важно/ограничения:
//   - 128 блоков (LOGIC_MAX_BLOCKS), 256 связей (LOGIC_MAX_WIRES).
//   - Вентиль до 8 входов (LG_MAX_IN), обычный блок до 4 выходов,
//     «Счётчик» до 10 выходов (LG_MAX_OUT = 10).
//   - Защёлки (Пульт/RS/счётчик/компаратор/ПИД) сохраняются в NVS.
//   - Длинные задержки «Задержки таймер» — битовое кольцо (секунды, до 24 ч).
//==============================================================
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define LOGIC_MAX_BLOCKS 128
#define LOGIC_MAX_WIRES  256
#define LOGIC_TICK_MS    5
#define LOGIC_PULSE_MIN_MS 50
#define LOGIC_MAX_DELAY_MS 3600000
#define LOGIC_MAX_TIMER_S 86400  /* таймер задержки: до 24 ч */
#define LG_MAX_IN   8
#define LG_MAX_OUT  11
#define LG_COUNTER_OUT_MAX 10
#define LG_COMMENT_MAX_CHARS 1000u   /* символов Unicode (code points) */
#define LG_COMMENT_MAX_BYTES 4000u   /* максимум UTF-8 для 1000 символов (4 байта/символ) */

/* «Виртуальный» пин блока «Выход»: GPIO не занимается, сигнал проходит сквозь
 * блок (с возможной инверсией) — для цепочек/преобразователей, когда свободных
 * выходов нет. Не должен совпадать с реальными номерами GPIO. */
#define LG_PIN_VIRTUAL 100

/* Трасса приборов (осциллограф/анализатор): кольцевой буфер отсчётов на
 * плате. Движок пишет в него каждые LG_TRACE_MS, поэтому короткие импульсы
 * (100 мс) не теряются, а страница забирает готовый буфер пачкой — не нужно
 * часто опрашивать /api/logic. LG_TRACE_MAX при 20 мс = 120 с. */
#define LG_TRACE_MS    40
#define LG_TRACE_MAX   15000         /* отсчётов на блок; при длинных шкалах шаг записи увеличивается (240 мс для 10мин/дел) */
#define LG_TRACE_BLOCKS 8            /* сколько приборов трассируем одновременно */

typedef enum {
    LG_INPUT = 0,   /* цифровой вход -> уровень (a=пин, b=подтяжка, c=инверсия) */
    LG_OUTPUT,      /* уровень -> цифровой выход (a=пин, c=инверсия) */
    LG_CONST,       /* константа 0/1 (a=значение) */
    LG_AND,
    LG_OR,
    LG_NOT,
    LG_XOR,
    LG_NAND,
    LG_NOR,
    LG_DELAY,       /* линия задержки (a=мс, d=инверсия) */
    LG_SR,          /* триггер set/reset (входы: set, reset) */
    LG_COUNTER,     /* считает фронты до N (a=N, d=фронт) */
    LG_GENERATOR,   /* меандр / серия импульсов (a=период, b=импульс, c=число, d=режим/фронт) */
    LG_SEQUENCER,   /* бегущие огни (a=число выходов, b=шаг, c=цикл/режим, d=фронт) */
    LG_REMOTE,      /* команда BLE-пульта (a=действие, b=поведение, c=импульс в мс) */
    LG_SMS_IN,      /* входящая SMS -> импульс (str1 = номер, str2 = текст) */
    LG_SMS_OUT,     /* фронт входа -> отправить SMS (str1 = номер, str2 = текст) */
    LG_CALL_IN,     /* входящий вызов -> импульс (str1 = номер, a = принять/отклонить, b = завершение через с (0 = сразу),
                       str2 = ожидаемый DTMF-код; in0 = фронт завершения вызова; out0 = вызов, out1 = DTMF совпал) */
    LG_CALL_OUT,    /* фронт входа -> набрать номер (str1 = номер, a = длительность в мс) */
    LG_ADC_IN,      /* аналоговый вход: АЦП + делитель -> мВ (a=пин, b=верхний резистор, c=нижний резистор) */
    LG_COMP,        /* компаратор: аналоговый вход -> цифровой выход (a=низкий мВ, b=высокий мВ) */
    LG_ANALOG_OUT,  /* цифровой вход -> ЦАП 0/мВ (a=пин, b=мВ при 1) — "Дискр. в ЦАП 2 Бит" */
    LG_DAC8,        /* 8 цифровых входов -> 8-битный ЦАП (a=пин) — "Дискр. в ЦАП 8 Бит" */
    LG_ANALOG_CONST,/* постоянное аналоговое напряжение (a=мВ) — "Аналог. константа" */
    LG_ANALOG_RAW,  /* аналоговый вход в мВ -> ЦАП (a=пин) — "Аналоговый выход" */
    LG_ANALOG_MATH, /* аналоговая математика (a=оп: 0 сумма, 1 вычитание, 2 умножение, 3 деление) */
    LG_CONST_DEC,   /* десятичная константа (a=значение) — "Значение десятичное" */
    LG_PID,         /* ПИ с ШИМ: вход0 — значение, вход1 — Enable (1/не подключён = работать) */
    LG_CALENDAR,    /* календарь/будильник (a=поведение, b=день недели, c=минуты, d=импульс в мс) */
    LG_DELAY_TIMER, /* таймер задержки в секундах (a=секунды, b=режим, d=инверсия) */
    LG_EVENT,       /* системное событие (a=событие, b=режим, c=проверка в мс, d=импульс в мс) */
    LG_GRAPH,       /* таблица/график: аналоговый X -> Y по точкам (a=число точек, b=режим,
                     * str2 = "x1,y1;x2,y2;..." мВ; выход 0 = Y, выход 1 = ошибка) */
    LG_SCOPE,       /* осциллограф: 2 аналог. входа, без выходов (отображение). */
    LG_PID_A,       /* ПИ с аналоговым выходом: как LG_PID, но выход = простое значение 0…10000. */
    LG_LPF,         /* инерционный фильтр (ФНЧ): a = время инерции, мс. */
    LG_ANALYZER,    /* анализатор: 4 цифровых входа, без выходов (отображение). */
    LG_TG_OUT,      /* текст в Telegram: вход «запуск» → отправка по фронту;
                     * выходы: «отправлено», «ошибка», «сервис не настроен» */
    LG_EML_OUT,     /* текст в почту: то же, канал SMTP */
    LG_SWITCH,      /* коммутатор: 2 аналоговых входа, 1 аналоговый выход;
                     * a = 0 — выход = большее из двух, 1 — меньшее */
    LG_SWITCH_D,    /* коммутатор дискретный: 2 аналоговых входа + 3-й
                     * дискретный; вход 0 → аналог. вход 1, вход 1 → вход 2 */
    LG_REMOTE_TG,   /* пульт по командам Telegram: как LG_REMOTE + выход 1 — связь с ботом (1/0) */
    LG_REMOTE_EM,   /* пульт по командам из тела письма (IMAP): как LG_REMOTE_TG, выход 1 — связь с IMAP (1/0) */
    LG_INDICATOR,   /* аналоговый вход → крупный цифровой индикатор на блоке; выходов нет */
    LG_THERMO,      /* DS18B20/DS18S20: 0 — K×10, 1 — |°C|×10, 2 — знак °C, 3 — обмен установлен */
    LG_COMMENT,     /* текстовый комментарий: a=ширина, b=высота, c=размер шрифта,
                     * d=шрифт, e=упаковка фона/цвета; текст в str1..str4 */
    LG_TYPE_MAX
} logic_type_t;

/* Селекторы фронта для входов триггеров. */
#define LG_EDGE_RISE 0
#define LG_EDGE_FALL 1
#define LG_EDGE_ANY  2

/* Поведение пульта (b): установить / сбросить / переключить / импульс. */
#define LG_REM_SET    0
#define LG_REM_CLEAR  1
#define LG_REM_TOGGLE 2
#define LG_REM_PULSE  3

/* Действия при вызове (a в LG_CALL_IN). */
#define LG_CALL_REJECT 0
#define LG_CALL_ANSWER 1

/* Флаги d генератора: бит0 = режим (0 непрерывный, 1 серия), биты 1-2 = фронт. */
#define LG_GEN_CONT   0
#define LG_GEN_BURST  1
#define LG_GEN_MODE(x)  ((x) & 1)
#define LG_GEN_EDGE(x)  (((x) >> 1) & 3)

/* Флаги c секвенсора: бит0 = цикл (0 вперёд, 1 туда-обратно), бит1 = режим
 * (0 работает, пока start=1, 1 переключение по фронту). d = фронт (режим переключения). */
#define LG_SEQ_LOOP(x)   ((x) & 1)
#define LG_SEQ_TOGGLE(x) (((x) >> 1) & 1)
#define LG_SEQ_EFFECT(x) ((((x) >> 2) & 7) >= 2 ? (((x) >> 2) & 7) : ((x) & 1))

typedef struct {
    uint8_t type;
    int16_t x, y;          /* позиция в редакторе */
    int32_t a, b, c;       /* параметры для каждого типа */
    uint8_t d;             /* флаги для каждого типа (фронт, режим, инверсия, делитель) */
    int32_t e;             /* калибровка АЦП, промилле (1000 = 1.000) */
  char name[16];         /* необязательная пользовательская метка */
  char str1[32];         /* номер телефона / текст для совпадения SMS */
  char str2[64];         /* текст SMS */
  char str3[24];         /* текст «добавить» для дискретного входа = 1 (по умолчанию ДА) */
  char str4[24];         /* текст «добавить» для дискретного входа = 0 (по умолчанию НЕТ) */
  } logic_block_t;

typedef struct {
    uint8_t from_blk, from_port;   /* выход источника */
    uint8_t to_blk,   to_port;     /* вход назначения */
} logic_wire_t;

/* Живой снимок для страницы: уровни выходов/входов по блокам + пики импульсов. */
typedef struct {
    bool running;
    int  block_count;
    int  wire_count;
    uint32_t eval_us;   /* длительность последнего evaluate_tick, микросекунды */
    uint8_t out[LOGIC_MAX_BLOCKS][LG_MAX_OUT];
    uint8_t in[LOGIC_MAX_BLOCKS][LG_MAX_IN];
    uint8_t peaked[LOGIC_MAX_BLOCKS][LG_MAX_OUT];   /* защёлкнута в 1 с последнего опроса */
    uint32_t out_mv[LOGIC_MAX_BLOCKS][LG_MAX_OUT];  /* аналог в мВ (0 = цифровой) */
} logic_live_t;

void logic_engine_init(void);

int  logic_block_inputs(uint8_t type);
int  logic_block_inputs_of(const logic_block_t *b);
int  logic_block_outputs(uint8_t type);
int  logic_block_outputs_of(const logic_block_t *b);
bool logic_thermo_pin_valid(int pin);
int  logic_thermo_list(uint8_t *indices, uint8_t *pins, int cap);
void logic_thermo_publish(int index, int16_t tenths, bool negative, bool valid);
const char *logic_type_name(uint8_t type);

/* Заменить всю схему и зафиксировать её в NVS. */
esp_err_t logic_save(const logic_block_t *blocks, int nb,
                     const logic_wire_t *wires, int nw, bool running);
esp_err_t logic_clear(void);
void logic_set_running(bool on);
bool logic_is_running(void);
/* Перезагрузка: припарковать логику, прижать выходы к GND и (keep_state=true)
 * сохранить шаг в RTC для продолжения после старта. */
esp_err_t logic_reboot_prepare(bool keep_state);
/* OTA: временно полностью паркует задачу логики (PSRAM недоступна при записи flash). */
void logic_ota_pause(bool on);
bool logic_ota_wait_idle(uint32_t timeout_ms);
/* Калибровка АЦП: измерить сырое значение АЦП, задать coeff = измеренное/сырое (промилле). */
esp_err_t logic_calibrate(int index, uint32_t measured_mv);
/* Живая правка блока на запущенной программе: параметры/имя/позиция меняются на
 * месте и пишутся в NVS без сброса состояния блоков и без перенастройки GPIO.
 * Тип блока и GPIO-настройки (пин/подтяжка) менять нельзя — только с остановкой
 * (logic_live_check вернёт ESP_ERR_INVALID_STATE). */
esp_err_t logic_live_check(int index, const logic_block_t *blk);
esp_err_t logic_live_update(int index, const logic_block_t *blk);
esp_err_t logic_live_comment_add(const logic_block_t *blk, const char *text);
esp_err_t logic_live_comment_delete(int index);
int logic_comment_text_get(int index, char *dst, size_t cap);
esp_err_t logic_comment_set_text(int index, const char *text);
esp_err_t logic_autotune_start(int index);
int logic_autotune_status(int index, int *state, int *fail);
void logic_autotune_cancel(int index);
/* Сброс рабочих состояний блоков в исходное (без остановки программы):
 * ПИ-интеграторы, таймеры, счётчики, защёлки (SR), пульты (REMOTE), календарь
 * и сохранённые в NVS состояния. Настройки блоков и связи не меняются. */
esp_err_t logic_reset_state(void);

/* Связанный пульт сработал: открыть/закрыть/стоп (0/1/2). */
void logic_remote_event(uint8_t action);
/* Telegram-команда пульта: 0 открыть, 1 закрыть, 2 стоп (для блоков LG_REMOTE_TG). */
void logic_telegram_event(uint8_t action);
/* Применить «свой текст» (блоки LG_REMOTE_TG с Команда=3): сравнение без учёта регистра. */
bool logic_telegram_custom(const char *text);
/* EML-команда пульта: 0 открыть, 1 закрыть, 2 стоп (LG_REMOTE_EM). */
bool logic_email_event(const char *sender, uint8_t action);
bool logic_email_custom(const char *sender, const char *text);
/* Список строк для IMAP SEARCH BODY: алиасы встроенных команд и свои тексты
 * блоков LG_REMOTE_EM. Возвращает количество строк. */
int  logic_email_command_count(void);
bool logic_email_command_get(int idx, char *out, size_t cap);

/* События модема. */
void logic_sms_incoming(const char *from, const char *text);
bool logic_call_incoming(const char *number, int *action, uint32_t *duration_s);
/* Принят DTMF-код из линии (URC +DTMF): накапливается в текущем звонке и
 * сравнивается с ожидаемым кодом (str2) у блоков CALL_IN «принять». */
void logic_dtmf_incoming(char digit);
/* Принятые DTMF-коды текущего звонка (для страницы). Возвращает длину. */
int logic_dtmf_text(char *out, size_t cap);
/* Модем регистрирует отправителя для блоков LG_SMS_OUT. */
typedef esp_err_t (*logic_sms_sender_t)(const char *number, const char *text);
void logic_set_sms_sender(logic_sms_sender_t fn);

/* Модем регистрирует набор/сброс для блоков LG_CALL_OUT. */
typedef esp_err_t (*logic_call_sender_t)(const char *number);
typedef esp_err_t (*logic_hangup_sender_t)(void);
void logic_set_call_senders(logic_call_sender_t dial, logic_hangup_sender_t hangup);

/* Отправка текста в Telegram/почту из блоков LG_TG_OUT/LG_EML_OUT.
 * ch: 0 — Telegram, 1 — почта; idx — индекс блока в схеме.
 * Функция ставит запрос в очередь (TLS требует больше стека, чем у задачи
 * логики), поэтому результат приходит позже через logic_notify_done().
 * true — запрос принят. Флаг «Отправка включена» в карточке не проверяется. */
typedef bool (*logic_notify_sender_t)(uint8_t ch, const char *text, uint8_t idx);
void logic_set_notify_sender(logic_notify_sender_t fn);
/* Результат отправки для блока idx: 0 — отправлено, 1 — ошибка, 2 — сервис не настроен. */
void logic_notify_done(uint8_t idx, uint8_t result);

/* Потокобезопасный снимок для API. Возвращает 0 при успехе. */
esp_err_t logic_snapshot(logic_block_t *blocks, logic_wire_t *wires,
                         logic_live_t *live);

/* Снимок трассы прибора (LG_SCOPE/LG_ANALYZER). Копирует последние n отсчётов:
 * для осциллографа — в ch1/ch2 (мВ), для анализатора — в dig (4 бита на канал).
 * Возвращает число скопированных отсчётов (0, если блок не прибор). */
int logic_trace_get(int index, int n, int16_t *ch1, int16_t *ch2, uint8_t *dig);

/* Тип трассируемого блока: LG_SCOPE / LG_ANALYZER или 0. */
uint8_t logic_trace_type(int index);

/* Число блоков в работающей схеме и план одной трассы для пакетного опроса:
 * type — LG_SCOPE/LG_ANALYZER, n — сколько последних отсчётов нужно окну
 * графика, stopped — 1 для прибора в режиме «стоп». Возвращает 0, если
 * блок не является активной трассой. */
int logic_block_count(void);
int logic_trace_plan(int index, uint8_t *type, int *n, int *stopped);
int logic_trace_decim(int index);

/* Допустимые свободные выводы. Возвращает true, если вывод можно использовать в блоке. */
bool logic_pin_valid(int pin, bool for_output);

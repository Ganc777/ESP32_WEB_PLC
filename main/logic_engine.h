//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// File    : logic_engine.h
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
//   - Вентиль до 8 входов (LG_MAX_IN), блок до 4 выходов (LG_MAX_OUT).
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
#define LOGIC_MAX_DELAY_MS 2000
#define LOGIC_MAX_TIMER_S 86400  /* delay timer: up to 24 h */
#define LG_MAX_IN   8
#define LG_MAX_OUT  4

/* «Виртуальный» пин блока «Выход»: GPIO не занимается, сигнал проходит сквозь
 * блок (с возможной инверсией) — для цепочек/преобразователей, когда свободных
 * выходов нет. Не должен совпадать с реальными номерами GPIO. */
#define LG_PIN_VIRTUAL 100

/* Трасса приборов (осциллограф/анализатор): кольцевой буфер отсчётов на
 * плате. Движок пишет в него каждые LG_TRACE_MS, поэтому короткие импульсы
 * (100 мс) не теряются, а страница забирает готовый буфер пачкой — не нужно
 * часто опрашивать /api/logic. LG_TRACE_MAX при 20 мс = 120 с. */
#define LG_TRACE_MS    40
#define LG_TRACE_MAX   3000          /* отсчётов на блок (120 с при 40 мс) */
#define LG_TRACE_BLOCKS 8            /* сколько приборов трассируем одновременно */

typedef enum {
    LG_INPUT = 0,   /* digital input pin -> level (a=pin, b=pull, c=invert) */
    LG_OUTPUT,      /* level -> digital output pin (a=pin, c=invert) */
    LG_CONST,       /* constant 0/1 (a=value) */
    LG_AND,
    LG_OR,
    LG_NOT,
    LG_XOR,
    LG_NAND,
    LG_NOR,
    LG_DELAY,       /* delay line (a=ms, d=invert) */
    LG_SR,          /* set/reset latch (in: set, reset) */
    LG_COUNTER,     /* count edges to N (a=N, d=edge) */
    LG_GENERATOR,   /* square wave / burst (a=period, b=pulse, c=count, d=mode/edge) */
    LG_SEQUENCER,   /* running lights (a=n out, b=step, c=loop/mode, d=edge) */
    LG_REMOTE,      /* BLE remote command (a=action, b=behavior, c=pulse ms) */
    LG_SMS_IN,      /* incoming SMS -> pulse (str1 = number, str2 = text) */
    LG_SMS_OUT,     /* input edge -> send SMS (str1 = number, str2 = text) */
    LG_CALL_IN,     /* incoming call -> pulse (str1 = number, a = answer/reject, b = hangup s (0 = now),
                       str2 = expected DTMF code; in0 = hangup edge; out0 = call, out1 = DTMF matched) */
    LG_CALL_OUT,    /* input edge -> dial (str1 = number, a = duration ms) */
    LG_ADC_IN,      /* analog input: ADC + divider -> mV (a=pin, b=Rtop, c=Rbot) */
    LG_COMP,        /* comparator: analog in -> digital out (a=low mV, b=high mV) */
    LG_ANALOG_OUT,  /* digital in -> DAC 0/mV (a=pin, b=mV when 1) — "Дискр. в ЦАП 2 Бит" */
    LG_DAC8,        /* 8 digital in -> 8-bit DAC (a=pin) — "Дискр. в ЦАП 8 Бит" */
    LG_ANALOG_CONST,/* constant analog mV (a=mV) — "Аналог. константа" */
    LG_ANALOG_RAW,  /* analog mV in -> DAC (a=pin) — "Аналоговый выход" */
    LG_ANALOG_MATH, /* analog math (a=op: 0 sum, 1 sub, 2 mul, 3 div) */
    LG_CONST_DEC,   /* decimal constant (a=value) — "Значение десятичное" */
    LG_PID,         /* thermostat PID (a=setpoint mV, b=hysteresis mV) */
    LG_CALENDAR,    /* calendar/alarm (a=behavior, b=dow, c=minutes, d=pulse ms) */
    LG_DELAY_TIMER, /* delay timer in seconds (a=seconds, b=mode, d=invert) */
    LG_EVENT,       /* system event (a=event, b=mode, c=verify ms, d=pulse ms) */
    LG_GRAPH,       /* lookup/graph: analog X -> Y по точкам (a=число точек, b=режим,
                     * str2 = "x1,y1;x2,y2;..." мВ; выход 0 = Y, выход 1 = ошибка) */
    LG_SCOPE,       /* осциллограф: 2 аналог. входа, без выходов (отображение). */
    LG_PID_A,       /* ПИ с аналоговым выходом: как LG_PID, но выход = 0/3300 мВ. */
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
    LG_REMOTE_EM,   /* пульт по командам из тела email (IMAP): как LG_REMOTE_TG, выход 1 — связь с IMAP (1/0) */
    LG_INDICATOR,   /* аналоговый вход → крупный цифровой индикатор на блоке; выходов нет */
    LG_TYPE_MAX
} logic_type_t;

/* Edge selectors for trigger inputs. */
#define LG_EDGE_RISE 0
#define LG_EDGE_FALL 1
#define LG_EDGE_ANY  2

/* Remote behaviors (b): set / clear / toggle / pulse. */
#define LG_REM_SET    0
#define LG_REM_CLEAR  1
#define LG_REM_TOGGLE 2
#define LG_REM_PULSE  3

/* Call actions (a of LG_CALL_IN). */
#define LG_CALL_REJECT 0
#define LG_CALL_ANSWER 1

/* Generator d-flags: bit0 = mode (0 continuous, 1 burst), bits 1-2 = edge. */
#define LG_GEN_CONT   0
#define LG_GEN_BURST  1
#define LG_GEN_MODE(x)  ((x) & 1)
#define LG_GEN_EDGE(x)  (((x) >> 1) & 3)

/* Sequencer c-flags: bit0 = loop (0 forward, 1 ping-pong), bit1 = mode
 * (0 run while start=1, 1 toggle on edge). d = edge (toggle mode). */
#define LG_SEQ_LOOP(x)   ((x) & 1)
#define LG_SEQ_TOGGLE(x) (((x) >> 1) & 1)

typedef struct {
    uint8_t type;
    int16_t x, y;          /* editor position */
    int32_t a, b, c;       /* per-type parameters */
    uint8_t d;             /* per-type flags (edge, mode, invert, divider) */
    int32_t e;             /* ADC calibration, permille (1000 = 1.000) */
  char name[16];         /* optional user label */
  char str1[32];         /* phone number / SMS match text */
  char str2[64];         /* SMS body text */
  char str3[24];         /* текст «добавить» для дискретного входа = 1 (по умолчанию ДА) */
  char str4[24];         /* текст «добавить» для дискретного входа = 0 (по умолчанию НЕТ) */
  } logic_block_t;

typedef struct {
    uint8_t from_blk, from_port;   /* source output */
    uint8_t to_blk,   to_port;     /* destination input */
} logic_wire_t;

/* Live snapshot for the page: output/input levels per block + pulse peaks. */
typedef struct {
    bool running;
    int  block_count;
    int  wire_count;
    uint32_t eval_us;   /* duration of the last evaluate_tick, microseconds */
    uint8_t out[LOGIC_MAX_BLOCKS][LG_MAX_OUT];
    uint8_t in[LOGIC_MAX_BLOCKS][LG_MAX_IN];
    uint8_t peaked[LOGIC_MAX_BLOCKS][LG_MAX_OUT];   /* latched 1 since last poll */
    uint32_t out_mv[LOGIC_MAX_BLOCKS][LG_MAX_OUT];  /* analog mV (0 = digital) */
} logic_live_t;

void logic_engine_init(void);

int  logic_block_inputs(uint8_t type);
int  logic_block_inputs_of(const logic_block_t *b);
int  logic_block_outputs(uint8_t type);
const char *logic_type_name(uint8_t type);

/* Replace the whole graph and commit it to NVS. */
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
/* ADC calibration: measure the raw ADC, set coeff = measured/raw (permille). */
esp_err_t logic_calibrate(int index, uint32_t measured_mv);
/* Живая правка блока на запущенной программе: параметры/имя/позиция меняются на
 * месте и пишутся в NVS без сброса состояния блоков и без перенастройки GPIO.
 * Тип блока и GPIO-настройки (пин/подтяжка) менять нельзя — только с остановкой
 * (logic_live_check вернёт ESP_ERR_INVALID_STATE). */
esp_err_t logic_live_check(int index, const logic_block_t *blk);
esp_err_t logic_live_update(int index, const logic_block_t *blk);
/* Сброс рабочих состояний блоков в исходное (без остановки программы):
 * ПИ-интеграторы, таймеры, счётчики, защёлки (SR), пульты (REMOTE), календарь
 * и сохранённые в NVS состояния. Настройки блоков и связи не меняются. */
esp_err_t logic_reset_state(void);

/* A paired remote fired open/close/stop (0/1/2). */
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

/* Modem events. */
void logic_sms_incoming(const char *from, const char *text);
bool logic_call_incoming(const char *number, int *action, uint32_t *duration_s);
/* Принят DTMF-код из линии (URC +DTMF): накапливается в текущем звонке и
 * сравнивается с ожидаемым кодом (str2) у блоков CALL_IN «принять». */
void logic_dtmf_incoming(char digit);
/* Принятые DTMF-коды текущего звонка (для страницы). Возвращает длину. */
int logic_dtmf_text(char *out, size_t cap);
/* The modem registers a sender for LG_SMS_OUT blocks. */
typedef esp_err_t (*logic_sms_sender_t)(const char *number, const char *text);
void logic_set_sms_sender(logic_sms_sender_t fn);

/* The modem registers dial/hangup for LG_CALL_OUT blocks. */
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

/* Thread-safe snapshot for the API. Returns 0 on success. */
esp_err_t logic_snapshot(logic_block_t *blocks, logic_wire_t *wires,
                         logic_live_t *live);

/* Снимок трассы прибора (LG_SCOPE/LG_ANALYZER). Копирует последние n отсчётов:
 * для осциллографа — в ch1/ch2 (мВ), для анализатора — в dig (4 бита на канал).
 * Возвращает число скопированных отсчётов (0, если блок не прибор). */
int logic_trace_get(int index, int n, int16_t *ch1, int16_t *ch2, uint8_t *dig);

/* Тип трассируемого блока: LG_SCOPE / LG_ANALYZER или 0. */
uint8_t logic_trace_type(int index);

/* Valid free pins. Returns true if the pin may be used by a block. */
bool logic_pin_valid(int pin, bool for_output);

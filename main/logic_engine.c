//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : logic_engine.c
//--------------------------------------------------------------
// Движок логики: evaluate_tick, все блоки, persist.
//==============================================================
#include "logic_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "app_config.h"
#include "driver/gpio.h"
#include "driver/dac_oneshot.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "eventlog.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "power_ip5306.h"
#include "sysinfo.h"
#include "modem_sim800.h"
#include "time_sync.h"
#include "wifi_net.h"
#include "tg_remote.h"
#include "em_remote.h"
#include "notify.h"
#include <math.h>

/* Контроллер синего светодиода находится в main.c; блоки OUTPUT на GPIO13 управляют им. */
void led_set_base(bool on);

static const char *TAG = "logic";

#define NVS_NS        "logic"
#define TIMER_WORDS   ((LOGIC_MAX_TIMER_S + 63) / 64)        /* 1351 x 64 бит: кольцо таймера */
/* Верхняя граница «простых значений» блоков компаратора, арифметики,
 * графика, фильтра и ПИ-регуляторов (раньше было 3300 мВ). */
#define LG_VALUE_MAX  10000u

/* История задержки — это битовое кольцо: один бит на тик вместо одного байта. */
static inline void delay_put(uint64_t *hist, uint16_t idx, uint8_t v)
{
    const uint16_t w = (uint16_t)(idx >> 6);
    const uint16_t bit = (uint16_t)(idx & 63);
    if (v) {
        hist[w] |= (1ULL << bit);
    } else {
        hist[w] &= ~(1ULL << bit);
    }
}

static inline uint8_t delay_get(const uint64_t *hist, uint16_t idx)
{
    return (uint8_t)((hist[idx >> 6] >> (idx & 63)) & 1ULL);
}

typedef struct {
    logic_block_t blk;
    uint8_t out[LG_MAX_OUT];
    uint8_t in[LG_MAX_IN];
    uint8_t prev_in[LG_MAX_IN];
    uint8_t in_wired[LG_MAX_IN];
    uint8_t peaked[LG_MAX_OUT];
    uint32_t out_mv[LG_MAX_OUT];
    uint32_t in_mv[LG_MAX_IN];
    uint32_t smooth_mv;   /* сглаженное EMA значение АЦП для LG_ADC_IN */
    uint8_t comp_state;
    /* состояние по типам */
    uint8_t  sr_q;
    uint32_t counter;
    uint16_t delay_head;    /* LG_DELAY: индекс чтения очереди фронтов */
    uint32_t delay_acc_us;  /* LG_DELAY_TIMER: накопление до секундной ячейки */
    uint64_t timer_hist[TIMER_WORDS];
    uint16_t timer_head;
    uint16_t timer_tick;
    uint8_t  gen_running;
    uint32_t gen_phase;
    uint32_t gen_count;
    uint8_t  seq_running;
    uint8_t  seq_step;
    uint8_t  seq_dir;
    uint32_t seq_phase;
    int64_t rem_until_ms;
    uint8_t  rem_state;
    uint8_t  rem_pending;   /* импульс команды ещё не был обработан тиком логики */
    int64_t hangup_at_ms;
    int64_t dtmf_until_ms;   /* CALL_IN: импульс «код DTMF совпал» */
    /* Действия модема из логики (SMS_OUT / CALL_OUT). */
    uint8_t  act_state;      /* 0 idle, 1 ждём готовности, 2 ждём результат, 3 ждём ответа, 4 пауза повтора */
    uint8_t  act_kind;       /* 1 = SMS, 2 = звонок */
    uint8_t  act_tries;      /* осталось попыток */
    int64_t  act_deadline_ms;
    uint32_t act_seq;        /* счётчик действий модема на момент запроса */
    int64_t  act_retry_ms;   /* время следующей попытки */
    int64_t  err_until_ms;   /* импульс «ошибка» */
    int64_t  ok_until_ms;    /* импульс успеха (СМС отправлена / вызов состоялся) */
    int64_t  nfn_until_ms;   /* импульс «сервис не настроен» (Текст в TG/EML) */
    int64_t  rej_until_ms;   /* импульс «вызов отклонен» */
    int64_t verify_at_ms;   /* крайний срок проверки LG_EVENT */
    int64_t pid_integral;   /* интегральная сумма ПИД-аналогового (мВ·тик) */
    int64_t lpf_state;      /* сглаженное значение фильтра инерции (×65536) */
    uint32_t pid_bal_ticks; /* ПИД: миллисекунд подряд в балансе (для антиспама журнала) */
    uint8_t  pid_balanced;  /* защёлка «достигнут баланс» (асимметричный вход/выход) */
    uint32_t pid_out_ticks; /* мс подряд вне широкой зоны ±hysteresis */
    /* Автоподбор ПИ (relay feedback): состояние не сохраняется в NVS. */
    uint8_t  at_state;      /* 0 idle, 1 active, 2 success, 3 failure */
    uint8_t  at_fail;       /* 1 таймаут,2 нет колебаний,3 Kp вне,4 время вне,5 прерван */
    uint8_t  at_relay_high;
    uint8_t  at_edges;      /* число полных периодов колебаний */
    uint32_t at_start_ms;
    uint32_t at_last_rise_ms;
    uint32_t at_tu_ms_sum;
    int32_t  at_min_in;
    int32_t  at_max_in;
    int16_t thermo_tenths;  /* последняя температура °C, десятые доли (со знаком) */
    uint8_t thermo_negative;/* знак исходной температуры °C */
    uint8_t thermo_valid;   /* датчик прочитан и CRC верен */
} bstate_t;

/* --- снимок шага для «мягкой» перезагрузки ---------------------------------
 * RTC slow memory сохраняется при esp_restart()/кнопке RESET, пока есть питание.
 * Полный bstate_t (до ~11 КБ на блок из-за истории таймера) в 8 КиБ RTC не влезет,
 * поэтому храним компактное ядро исполнения: шаг/фазу/направление секвенсора,
 * генератор, счётчик, защёлку, компаратор, состояние пульта и остаток импульса.
 * Этого достаточно, чтобы после перезагрузки программа продолжила с того же шага. */
#define LOGIC_RESUME_MAGIC   0x4C52534Du   /* 'LRSM' */
#define LOGIC_RESUME_VERSION 6u
typedef struct {
    uint32_t counter;
    uint32_t seq_phase;
    uint32_t gen_phase;
    uint32_t gen_count;
    uint32_t rem_ms;
    uint8_t  seq_running;
    uint8_t  seq_step;
    uint8_t  seq_dir;
    uint8_t  gen_running;
    uint8_t  sr_q;
    uint8_t  comp_state;
    uint8_t  rem_state;
    uint8_t  prev_in;       /* битовая маска prev_in[0..LG_MAX_IN-1] */
    uint16_t out;           /* битовая маска выходов out[0..LG_MAX_OUT-1] */
} logic_resume_block_t;
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t nb;
    uint32_t gen;
    uint8_t  keep_state;
    uint8_t  was_running;
    uint8_t  reserved[2];
    logic_resume_block_t b[LOGIC_MAX_BLOCKS];
} logic_resume_t;
static RTC_NOINIT_ATTR logic_resume_t s_resume;
static void logic_resume_restore_locked(void);

static EXT_RAM_BSS_ATTR bstate_t      s_b[LOGIC_MAX_BLOCKS];
static EXT_RAM_BSS_ATTR logic_wire_t  s_w[LOGIC_MAX_WIRES];
static EXT_RAM_BSS_ATTR uint32_t      s_persist[LOGIC_MAX_BLOCKS];
static volatile uint32_t s_eval_us;   /* длительность последнего evaluate_tick */
static uint32_t s_tick_us = LOGIC_TICK_MS * 1000u; /* фактический интервал между тиками */
static int64_t s_last_eval_us;         /* начало предыдущего evaluate_tick */
static char s_call_dtmf[24];          /* принятые DTMF-коды текущего звонка */
static volatile bool s_persist_dirty; /* состояние пульта/защёлки/календаря изменилось */
static int64_t s_persist_last_us;     /* когда состояние последний раз писали в NVS */
static EXT_RAM_BSS_ATTR uint32_t s_persist_obs[LOGIC_MAX_BLOCKS]; /* последние наблюдённые значения */
/* Длинный текст комментариев (до1000 символов) храним отдельно от
 * logic_block_t, чтобы не раздувать NVS-блоб всех128 блоков. Буфер
 * выделяется только для реальных COMMENT-блоков (PSRAM), NVS-ключ cNNN. */
static EXT_RAM_BSS_ATTR char *s_comment_text[LOGIC_MAX_BLOCKS];
static int64_t s_persist_chg_us;      /* когда состояние последний раз изменилось */
static bool s_persist_chg_seen;       /* было ли уже изменение (для интервала) */
static bool s_persist_blocked;        /* запись в NVS приостановлена (частые изменения) */
static int s_persist_bad_blk = -1;    /* блок, из-за которого запись приостановлена */
static bool s_cfg_dirty;              /* live-правка блоков ждёт записи в NVS */
static int64_t s_cfg_dirty_us;        /* время последней live-правки блоков */
/* Какие блоки ждут записи в NVS по отдельности (бит на блок): live-правка
 * пишет только изменённый блок (~140 Б), а не весь массив (~4,5 КБ). */
static uint8_t s_cfg_dirty_mask[(LOGIC_MAX_BLOCKS + 7) / 8];
/* Поколение полного снимка конфигурации в NVS. Полное сохранение (save_cfg)
 * пишет «blk»/связи/счётчики и увеличивает gen. Live-правка блока кладёт в
 * ключ bNNN обёртку с этим gen; при загрузке применяются только обёртки
 * текущего поколения, старые — игнорируются. */
static uint32_t s_cfg_gen;
typedef struct {
    uint32_t gen;
    logic_block_t blk;
} logic_blk_ovl_t;
/* Снимок live-правок для записи в NVS ВНЕ блокировки логики: иначе erase/commit
 * флеша останавливает httpd на /api/logic и весь интерфейс на секунды.
 * Только задача логики заполняет и пишет этот буфер. */
EXT_RAM_BSS_ATTR static logic_block_t s_live_batch[LOGIC_MAX_BLOCKS];
static uint8_t s_live_batch_mask[(LOGIC_MAX_BLOCKS + 7) / 8];
static uint32_t s_live_batch_gen;
static int s_live_batch_nb;
static bool s_boot_flag = true;       /* устанавливается один раз за загрузку, для LG_EVENT "reboot" */
static int s_nb;
static int s_nw;
static volatile bool s_running;
/* На время OTA задача логики полностью паркуется (без оценок, GPIO, трасс и
 * записи NVS): во время стирания flash кэш PSRAM недоступен, а s_b/s_trace
 * лежат в PSRAM. */
static volatile bool s_ota_paused;
static volatile bool s_ota_idle;
static SemaphoreHandle_t s_lock;
static logic_sms_sender_t s_sms_sender;
static logic_call_sender_t s_call_sender;
static logic_hangup_sender_t s_hangup_sender;
static logic_notify_sender_t s_notify_sender;
static dac_oneshot_handle_t s_dac;
/* BLE-команды не применяем прямо в NimBLE callback: он бы ждал мьютекс логики
 * (иногда на время NVS-записи) и использовал его стек. Складываем действие
 * в очередь, а logic_task обрабатывает под своим lock в ближайшем такте. */
#define LG_BT_ACTION_QUEUE_LEN 64
static volatile uint8_t s_bt_action_q[LG_BT_ACTION_QUEUE_LEN];
static volatile uint8_t s_bt_action_head;
static volatile uint8_t s_bt_action_tail;
static TaskHandle_t s_logic_task;
static void remote_apply_behavior(int i, int64_t now_ms);

/* ---- трасса приборов (осциллограф/анализатор) -------------------------- */
static void lock(void);
static void unlock(void);

typedef struct {
    uint8_t  active;
    uint8_t  type;          /* LG_SCOPE или LG_ANALYZER */
    uint16_t head;          /* куда писать следующий отсчёт */
    uint16_t count;         /* сколько уже накоплено (<= LG_TRACE_MAX) */
    uint16_t decim;         /* шаг записи: 1 при 40мс, 6 для 10мин/дел (240мс) */
    uint16_t phase;         /* фаза прореживания при записи */
    int16_t *ch1;           /* осциллограф: канал 1 (мВ), PSRAM */
    int16_t *ch2;           /* осциллограф: канал 2 (мВ), PSRAM */
    uint8_t *dig;           /* анализатор: 4 бита на канал, PSRAM */
} trace_t;

/* Заголовки трасс (сами буферы каналов уже в PSRAM) не используются из ISR. */
static EXT_RAM_BSS_ATTR trace_t s_trace[LOGIC_MAX_BLOCKS];
static uint32_t s_trace_acc_us; /* накопленное время для отсчётов трассы раз в LG_TRACE_MS */

/* Сколько 40-мс тиков приходится на одно деление при данной шкале.
 * Длинные шкалы (10мин/дел → вся шкала60мин =90000 тиков) не влезают
 * в буфер15000, поэтому храним каждый N-й отсчёт; время на деление и
 * полная длительность шкалы при этом не меняются. */
static int trace_decim_for_perdiv(int per_div)
{
    if (per_div <= 0) {
        per_div = 20;
    }
    const int64_t full_ms = (int64_t)per_div * 6 * 1000;
    const int64_t ticks = (full_ms + LG_TRACE_MS / 2) / LG_TRACE_MS;
    int decim = (int)((ticks + LG_TRACE_MAX - 1) / LG_TRACE_MAX);
    if (decim < 1) {
        decim = 1;
    }
    if (decim > 255) {
        decim = 255;
    }
    return decim;
}

static void trace_free(void)
{
    for (int i = 0; i < LOGIC_MAX_BLOCKS; i++) {
        if (s_trace[i].ch1) {
            free(s_trace[i].ch1);
        }
        if (s_trace[i].ch2) {
            free(s_trace[i].ch2);
        }
        if (s_trace[i].dig) {
            free(s_trace[i].dig);
        }
        memset(&s_trace[i], 0, sizeof(s_trace[i]));
    }
}

static void trace_alloc(void)
{
    trace_free();
    int traced = 0;
    for (int i = 0; i < s_nb && traced < LG_TRACE_BLOCKS; i++) {
        const uint8_t t = s_b[i].blk.type;
        if (t == LG_SCOPE) {
            s_trace[i].ch1 = heap_caps_malloc(LG_TRACE_MAX * sizeof(int16_t), MALLOC_CAP_SPIRAM);
            s_trace[i].ch2 = heap_caps_malloc(LG_TRACE_MAX * sizeof(int16_t), MALLOC_CAP_SPIRAM);
            if (!s_trace[i].ch1 || !s_trace[i].ch2) {
                free(s_trace[i].ch1);
                free(s_trace[i].ch2);
                memset(&s_trace[i], 0, sizeof(s_trace[i]));
                continue;
            }
            s_trace[i].type = LG_SCOPE;
            s_trace[i].active = 1;
            traced++;
        } else if (t == LG_ANALYZER) {
            s_trace[i].dig = heap_caps_malloc(LG_TRACE_MAX, MALLOC_CAP_SPIRAM);
            if (!s_trace[i].dig) {
                memset(&s_trace[i], 0, sizeof(s_trace[i]));
                continue;
            }
            s_trace[i].type = LG_ANALYZER;
            s_trace[i].active = 1;
            traced++;
        }
    }
    s_trace_acc_us = 0;
    if (traced) {
        ESP_LOGI(TAG, "trace: %d прибор(ов) по %d отсчётов", traced, LG_TRACE_MAX);
    }
}

/* Добавить отсчёт к трассе блока i (вызывается из evaluate_tick). */
static void trace_append(int i)
{
    trace_t *tr = &s_trace[i];
    if (!tr->active) {
        return;
    }
    const int per_div = s_b[i].blk.c > 0 ? (int)s_b[i].blk.c : 20;
    const uint16_t want_decim = (uint16_t)trace_decim_for_perdiv(per_div);
    if (tr->decim != want_decim) {
        /* Сменилась длинная шкала — старая история записана с другим шагом. */
        tr->decim = want_decim;
        tr->head = 0;
        tr->count = 0;
        tr->phase = 0;
    }
    if (tr->phase != 0) {
        tr->phase++;
        if (tr->phase >= tr->decim) {
            tr->phase = 0;
        }
        return;
    }
    if (tr->type == LG_SCOPE) {
        uint32_t a = s_b[i].in_mv[0];
        uint32_t b = s_b[i].in_mv[1];
        tr->ch1[tr->head] = (int16_t)(a > 32767 ? 32767 : a);
        tr->ch2[tr->head] = (int16_t)(b > 32767 ? 32767 : b);
    } else {
        uint8_t v = 0;
        for (int p = 0; p < 4; p++) {
            if (s_b[i].in[p]) {
                v |= (uint8_t)(1u << p);
            }
        }
        tr->dig[tr->head] = v;
    }
    tr->head = (uint16_t)((tr->head + 1) % LG_TRACE_MAX);
    if (tr->count < LG_TRACE_MAX) {
        tr->count++;
    }
    tr->phase = tr->decim > 1 ? 1 : 0;
}

int logic_trace_get(int index, int n, int16_t *ch1, int16_t *ch2, uint8_t *dig)
{
    if (index < 0 || index >= s_nb || n <= 0) {
        return 0;
    }
    int got = 0;
    lock();
    trace_t *tr = &s_trace[index];
    if (tr->active && tr->count) {
        if (n > tr->count) {
            n = tr->count;
        }
        if (n > LG_TRACE_MAX) {
            n = LG_TRACE_MAX;
        }
        /* Кольцо: последние n отсчётов заканчиваются на head-1. */
        int start = (tr->head - n + LG_TRACE_MAX) % LG_TRACE_MAX;
        for (int k = 0; k < n; k++) {
            int pos = (start + k) % LG_TRACE_MAX;
            if (tr->type == LG_SCOPE) {
                if (ch1) {
                    ch1[k] = tr->ch1[pos];
                }
                if (ch2) {
                    ch2[k] = tr->ch2[pos];
                }
            } else {
                if (dig) {
                    dig[k] = tr->dig[pos];
                }
            }
        }
        got = n;
    }
    unlock();
    return got;
}

uint8_t logic_trace_type(int index)
{
    if (index < 0 || index >= s_nb) {
        return 0;
    }
    lock();
    const uint8_t t = (s_trace[index].active ? s_trace[index].type : 0);
    unlock();
    return t;
}

int logic_block_count(void)
{
    lock();
    const int n = s_nb;
    unlock();
    return n;
}

int logic_trace_plan(int index, uint8_t *type, int *n, int *stopped)
{
    if (!type || !n || !stopped) {
        return 0;
    }
    int ok = 0;
    lock();
    if (index >= 0 && index < s_nb && s_trace[index].active) {
        const logic_block_t *b = &s_b[index].blk;
        if (b->type == LG_SCOPE || b->type == LG_ANALYZER) {
            /* c — секунд НА ОДНО ДЕЛЕНИЕ; вся шкала = c×6 секунд.
             * Для длинных шкал acquisition-decimation подбирается так, чтобы
             * 15000 отсчётов покрывали всю шкалу (10мин/дел → 60мин, шаг240мс). */
            const int per_div = b->c > 0 ? (int)b->c : 20;
            const int64_t full_ms = (int64_t)per_div * 6 * 1000;
            const int64_t ticks = (full_ms + LG_TRACE_MS / 2) / LG_TRACE_MS;
            const int acq_decim = trace_decim_for_perdiv(per_div);
            int64_t cnt = ticks > 0 ? (ticks + acq_decim - 1) / acq_decim : 1;
            if (cnt < 1) {
                cnt = 1;
            }
            if (cnt > LG_TRACE_MAX) {
                cnt = LG_TRACE_MAX;
            }
            *type = b->type;
            *n = (int)cnt;
            *stopped = b->d ? 1 : 0;
            ok = 1;
        }
    }
    unlock();
    return ok;
}

int logic_trace_decim(int index)
{
    int decim = 1;
    lock();
    if (index >= 0 && index < s_nb && s_trace[index].active) {
        const logic_block_t *b = &s_b[index].blk;
        if (b->type == LG_SCOPE || b->type == LG_ANALYZER) {
            decim = trace_decim_for_perdiv(b->c > 0 ? (int)b->c : 20);
        }
    }
    unlock();
    return decim;
}

typedef struct {
    int32_t nb, nw;
    int32_t running;
    logic_block_t blocks[LOGIC_MAX_BLOCKS];
    logic_wire_t  wires[LOGIC_MAX_WIRES];
} logic_cfg_t;

/* ------------------------------------------------------------ вспомогательные функции типов */
int logic_block_inputs(uint8_t type)
{
    switch (type) {
    case LG_INPUT: case LG_OUTPUT: case LG_DELAY: case LG_NOT:
    case LG_SEQUENCER: case LG_COMP: case LG_ANALOG_OUT:
    case LG_CALL_OUT: case LG_CALL_IN: case LG_ANALOG_RAW: case LG_DELAY_TIMER:
    case LG_GRAPH: case LG_LPF:
        return 1;
    case LG_PID: case LG_PID_A:
        return 2;   /* значение + дискретный Enable */
    case LG_SMS_OUT:
    case LG_TG_OUT:
    case LG_EML_OUT:
        return 3;   /* запуск, дискретный вход (ДА/НЕТ), аналоговый вход */
    case LG_INDICATOR:
        return 2;   /* вход, мВ + дискретный знак минус */
    case LG_SCOPE:
        return 2;   /* два аналоговых входа */
    case LG_ANALYZER:
        return 4;   /* четыре цифровых входа */
    case LG_AND: case LG_OR: case LG_XOR: case LG_NAND: case LG_NOR:
    case LG_SR: case LG_COUNTER: case LG_GENERATOR:
        return 2;
    case LG_ANALOG_MATH:
        return 2;
    case LG_SWITCH:
        return 2;   /* два аналоговых входа */
    case LG_SWITCH_D:
        return 3;   /* два аналоговых входа + дискретный выбор */
    case LG_DAC8:
        return 8;
    default:
        return 0;
    }
}

int logic_block_inputs_of(const logic_block_t *b)
{
    if (!b) {
        return 0;
    }
    if (b->type == LG_AND || b->type == LG_OR || b->type == LG_XOR ||
        b->type == LG_NAND || b->type == LG_NOR) {
        int n = (int)b->a;
        if (n < 2) {
            n = 2;
        }
        if (n > LG_MAX_IN) {
            n = LG_MAX_IN;
        }
        return n;
    }
    return logic_block_inputs(b->type);
}

int logic_block_outputs(uint8_t type)
{
    if (type == LG_SEQUENCER) {
        return 4;
    }
    if (type == LG_PID) {
        return 3;   /* нагрев, ошибка, сбалансирован */
    }
    if (type == LG_PID_A) {
        return 3;   /* нагрев (аналог 0/3300), ошибка, сбалансирован */
    }
    if (type == LG_CALENDAR) {
        return 3;   /* сигнал, время не установлено, время устарело */
    }
    if (type == LG_GRAPH) {
        return 2;   /* Y (аналог), ошибка (цифра) */
    }
    if (type == LG_CALL_IN) {
        return 2;   /* звонок, код DTMF совпал */
    }
    if (type == LG_SMS_OUT) {
        return 3;   /* СМС отправлена, ошибка, SIM зарегистрирована */
    }
    if (type == LG_CALL_OUT) {
        return 4;   /* вызов состоялся, ошибка вызова, SIM зарегистрирована, вызов отклонен */
    }
    if (type == LG_TG_OUT || type == LG_EML_OUT) {
        return 3;   /* отправлено, ошибка, сервис не настроен */
    }
    if (type == LG_REMOTE_TG || type == LG_REMOTE_EM) {
        return 2;   /* сигнал пульта, связь с Telegram-ботом */
    }
    if (type == LG_SCOPE || type == LG_ANALYZER) {
        return 0;
    }
    if (type == LG_INDICATOR) {
        return 0;
    }
    if (type == LG_COMMENT) {
        return 0;   /* комментарий только отображается на холсте */
    }
    if (type == LG_THERMO) {
        return 4;   /* K×10, |°C|×10, знак, «обмен установлен» */
    }
    return 1;   /* в т.ч. Дискр. в ЦАП 2 Бит / 8 Бит / Аналоговый выход: выход дублирует выставленное мВ */
}

int logic_block_outputs_of(const logic_block_t *b)
{
    if (!b) {
        return 0;
    }
    if (b->type == LG_COUNTER) {
        const int n = (int)b->a;
        if (n >= 1 && n <= LG_COUNTER_OUT_MAX) {
            return n + 1;   /* порт 0 — аналог, порты 1…N — цифровые */
        }
        return 2;           /* N > 10: аналог + один выход достижения N */
    }
    return logic_block_outputs(b->type);
}

const char *logic_type_name(uint8_t type)
{
    static const char *const names[] = {
        "Дискр. вход", "Дискр. выход", "Значение бинарное", "И", "ИЛИ", "НЕ", "ИСКЛ-ИЛИ",
        "И-НЕ", "ИЛИ-НЕ", "Задержка", "Защёлка", "Счётчик",
        "Генератор", "Бегущий огонь", "Пульт BT", "Пульт SMS", "Текст в SMS", "Вызов вх.",
        "Вызов исх.", "Аналог. вход", "Компаратор", "Дискр. в ЦАП 2 Бит", "Дискр. в ЦАП 8 Бит",
        "Значение аналоговое", "Аналог. выход", "Арифметика", "Значение десятичное",
        "ПИ дискретный", "Календарь", "Задержка таймер", "Событие", "График", "Осциллограф", "ПИ аналоговый", "Фильтр инерц.", "Анализатор 4 канала",
        "Текст в TG", "Текст в EML", "Коммутатор", "Коммутатор дискр.", "Пульт TG",
        "Пульт EML", "Индикатор", "Термометр DS1820"
    };
    if (type >= LG_TYPE_MAX) {
        return "?";
    }
    return names[type];
}

bool logic_pin_valid(int pin, bool for_output)
{
    static const int out_pins[] = { 2, 13, 14, 15, 18, 19, 25 };
    static const int in_pins[]  = { 2, 14, 15, 18, 19, 25, 34, 35, 36, 39 };
    const int *p = for_output ? out_pins : in_pins;
    const int n = for_output ? (int)(sizeof(out_pins) / sizeof(out_pins[0]))
                             : (int)(sizeof(in_pins) / sizeof(in_pins[0]));
    for (int i = 0; i < n; i++) {
        if (pin == p[i]) {
            return true;
        }
    }
    return false;
}

bool logic_thermo_pin_valid(int pin)
{
    static const int pins[] = { 2, 14, 15, 18, 19, 25 };
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        if (pin == pins[i]) {
            return true;
        }
    }
    return false;
}

/* Минимальная длительность импульса для всех блоков, где она задаётся.
 * Старые схемы с меньшими значениями поднимаются при загрузке и сохранении. */
static void normalize_block_pulse(logic_block_t *b)
{
    if (!b) {
        return;
    }
    switch (b->type) {
    case LG_COUNTER:
        /* У счётчика только два режима: по фронту и по спаду. Старые схемы
         * с «любым» фронтом (2) переводим в счёт по фронту. */
        if (b->d != LG_EDGE_RISE && b->d != LG_EDGE_FALL) {
            b->d = LG_EDGE_RISE;
        }
        break;
    case LG_REMOTE:
    case LG_REMOTE_TG:
    case LG_REMOTE_EM:
        if (b->c < LOGIC_PULSE_MIN_MS) {
            b->c = LOGIC_PULSE_MIN_MS;
        }
        break;
    case LG_GENERATOR:
        if (b->a < LOGIC_PULSE_MIN_MS) {
            b->a = LOGIC_PULSE_MIN_MS;
        }
        if (b->b < LOGIC_PULSE_MIN_MS) {
            b->b = LOGIC_PULSE_MIN_MS;
        }
        if (b->b > b->a) {
            b->b = b->a;
        }
        break;
    case LG_CALENDAR:
    case LG_EVENT:
        if (b->d < LOGIC_PULSE_MIN_MS) {
            b->d = LOGIC_PULSE_MIN_MS;
        }
        break;
    default:
        break;
    }
}

/* GPIO, который занимает блок логики (для проверки пересечений пинов).
 * Возвращает -1, если блок не занимает GPIO (виртуальный пин, выходы без пина и т.п.). */
static int block_gpio_pin(const logic_block_t *b)
{
    if (!b) {
        return -1;
    }
    switch (b->type) {
    case LG_INPUT:
    case LG_OUTPUT:
    case LG_ADC_IN:
    case LG_ANALOG_OUT:
    case LG_DAC8:
    case LG_ANALOG_RAW:
    case LG_THERMO:
        if (b->a >= 0 && b->a < 40) {
            return (int)b->a;   /* LG_PIN_VIRTUAL (100) — не GPIO */
        }
        break;
    default:
        break;
    }
    return -1;
}

/* DAC_CHAN_0 занимает GPIO25. Раньше канал создавался всегда при старте,
 * даже если в схеме нет физического аналогового выхода — драйвер переводил
 * GPIO25 в аналоговый режим и обычный цифровой OUTPUT на нём не работал.
 * Создаём DAC только когда в схеме действительно есть АНАЛОГОВЫЙ ВЫХОД /
 * ЦАП8 / ANALOG_RAW, привязанный к GPIO25 (не «Виртуальный»). */
static bool dac_pin25_needed_locked(void)
{
    for (int i = 0; i < s_nb; i++) {
        const logic_block_t *b = &s_b[i].blk;
        if ((b->type == LG_ANALOG_OUT || b->type == LG_DAC8 ||
             b->type == LG_ANALOG_RAW) && block_gpio_pin(b) == 25) {
            return true;
        }
    }
    return false;
}

static void dac_ensure_locked(void)
{
    if (s_dac || !dac_pin25_needed_locked()) {
        return;
    }
    dac_oneshot_config_t dac_cfg = { .chan_id = DAC_CHAN_0 };
    if (dac_oneshot_new_channel(&dac_cfg, &s_dac) == ESP_OK) {
        ESP_LOGI(TAG, "DAC ready on GPIO25 (used by schema)");
    } else {
        s_dac = NULL;
        ESP_LOGW(TAG, "DAC channel unavailable");
    }
}

/* Возвращает true, если канал был удалён (нужно заново настроить GPIO25). */
static bool dac_release_if_unneeded_locked(void)
{
    if (!s_dac || dac_pin25_needed_locked()) {
        return false;
    }
    dac_oneshot_del_channel(s_dac);
    s_dac = NULL;
    ESP_LOGI(TAG, "DAC released: GPIO25 returned to GPIO use");
    return true;
}

/* ------------------------------------------------------------------- блокировка */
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

/* -------------------------------------------------------------- проверка фронта */
static bool edge_detect(uint8_t prev, uint8_t cur, uint8_t edge)
{
    if (edge == LG_EDGE_RISE) {
        return prev == 0 && cur == 1;
    }
    if (edge == LG_EDGE_FALL) {
        return prev == 1 && cur == 0;
    }
    return prev != cur;
}

/* Комбинационный вентиль по подключённым входам. режим: 0=И, 1=ИЛИ, 2=ИСКЛ-ИЛИ. */
static uint8_t gate_eval(const bstate_t *b, uint8_t mode)
{
    const int n = logic_block_inputs_of(&b->blk);
    uint8_t acc = (mode == 0) ? 1 : 0;
    for (int p = 0; p < n; p++) {
        if (!b->in_wired[p]) {
            continue;
        }
        const uint8_t v = b->in[p];
        if (mode == 0) {
            acc &= v;
        } else if (mode == 1) {
            acc |= v;
        } else {
            acc ^= v;
        }
    }
    return acc;
}

/* --------------------------------------------------------------- ввод-вывод NVS */
/* Конфигурация хранится в виде двух блобов (блоки + связи) плюс счётчики, так что
 * записывается только используемая часть — полная структура заняла бы ~4,5 КБ и
 * переполнила бы раздел NVS на 24 КБ. Всё защищено мьютексом логики. */
static EXT_RAM_BSS_ATTR logic_cfg_t s_cfg;

/* Состояние, которое должно пережить перезагрузку. По решению пользователя
 * сохраняются только три типа: пульт (LG_REMOTE), защёлка (LG_SR) и календарь
 * (LG_CALENDAR). Хранится по одному uint32 на блок, индексируется как s_b.
 * У календаря в одно слово упакованы защёлкнутое состояние (бит 0) и день
 * последнего срабатывания (старшие биты) — иначе импульс повторялся бы после
 * каждой перезагрузки в тот же день. */
static uint32_t persist_value_of(int i)
{
    const bstate_t *b = &s_b[i];
    if (!b->blk.e) {
        return 0u;   /* чекбокс «Сохранять» снят — состояние в NVS не пишем */
    }
    switch (b->blk.type) {
    case LG_REMOTE: case LG_REMOTE_TG: case LG_REMOTE_EM: return b->rem_state ? 1u : 0u;
    case LG_SR:       return b->sr_q ? 1u : 0u;
    case LG_CALENDAR: return (uint32_t)(b->rem_state ? 1u : 0u) | (b->smooth_mv << 1);
    default:          return 0u;
    }
}

static void persist_capture(void)
{
    for (int i = 0; i < s_nb; i++) {
        s_persist[i] = persist_value_of(i);
    }
    for (int i = s_nb; i < LOGIC_MAX_BLOCKS; i++) {
        s_persist[i] = 0;
    }
}

static void persist_restore(void)
{
    for (int i = 0; i < s_nb; i++) {
        if (!s_b[i].blk.e) {
            continue;   /* «Сохранять» снят — не восстанавливаем */
        }
        const uint32_t v = s_persist[i];
        switch (s_b[i].blk.type) {
        case LG_REMOTE: case LG_REMOTE_TG: case LG_REMOTE_EM: s_b[i].rem_state = (uint8_t)(v & 1u); break;
        case LG_SR:       s_b[i].sr_q = (uint8_t)(v & 1u); break;
        case LG_CALENDAR:
            s_b[i].rem_state = (uint8_t)(v & 1u);
            s_b[i].smooth_mv = v >> 1;
            break;
        default: break;
        }
    }
}

static void persist_save(void)
{
    persist_capture();
    for (int i = 0; i < s_nb; i++) {
        s_persist_obs[i] = s_persist[i];
    }
    s_persist_last_us = esp_timer_get_time();
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    /* Блоб всегда одного размера: при росте схемы (72→79 блоков) старый
     * короткий блоб больше не считается «несовместимым» и не теряется. */
    nvs_set_blob(h, "persist", s_persist, sizeof(s_persist));
    nvs_commit(h);
    nvs_close(h);
}

static void persist_load(void)
{
    memset(s_persist, 0, sizeof(s_persist));
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(s_persist);
    if (nvs_get_blob(h, "persist", s_persist, &len) == ESP_OK &&
        len > 0 && len <= sizeof(s_persist) && (len % sizeof(uint32_t)) == 0) {
        persist_restore();
        ESP_LOGI(TAG, "persist: restored (nb=%d, stored %u bytes)",
                 (int)s_nb, (unsigned)len);
    } else {
        ESP_LOGW(TAG, "persist: not restored (nb=%d, len=%u)", (int)s_nb, (unsigned)len);
    }
    nvs_close(h);
}

/* Ключ NVS для одного блока: "b000".."b127" (NVS: до 15 символов). */
static void blk_key(int i, char *out, size_t cap)
{
    snprintf(out, cap, "b%03d", i);
}

static void comment_key(int i, char *out, size_t cap)
{
    snprintf(out, cap, "c%03d", i);
}

/* Копирует не более LG_COMMENT_MAX_CHARS кодовых точек UTF-8 и не более
 * LG_COMMENT_MAX_BYTES байт. Битые последовательности пропускаются. */
static void comment_copy_clamped(char *dst, const char *src)
{
    if (!dst) {
        return;
    }
    const unsigned char *p = (const unsigned char *)(src ? src : "");
    size_t o = 0;
    int chars = 0;
    while (*p && chars < (int)LG_COMMENT_MAX_CHARS) {
        const unsigned char c = *p;
        int n = 1;
        if ((c & 0xE0) == 0xC0) {
            n = 2;
        } else if ((c & 0xF0) == 0xE0) {
            n = 3;
        } else if ((c & 0xF8) == 0xF0) {
            n = 4;
        } else if (c >= 0x80) {
            p++;
            continue;
        }
        bool valid = true;
        for (int j = 1; j < n; j++) {
            if ((p[j] & 0xC0) != 0x80) {
                valid = false;
                break;
            }
        }
        if (!valid) {
            p++;
            continue;
        }
        if (o + (size_t)n > LG_COMMENT_MAX_BYTES) {
            break;
        }
        memcpy(dst + o, p, (size_t)n);
        o += (size_t)n;
        p += n;
        chars++;
    }
    dst[o] = '\0';
}

static char *comment_alloc(void)
{
    char *p = (char *)heap_caps_calloc(1, LG_COMMENT_MAX_BYTES + 1, MALLOC_CAP_SPIRAM);
    if (!p) {
        p = (char *)calloc(1, LG_COMMENT_MAX_BYTES + 1);
    }
    return p;
}

static void comment_free_all(void)
{
    for (int i = 0; i < LOGIC_MAX_BLOCKS; i++) {
        if (s_comment_text[i]) {
            free(s_comment_text[i]);
            s_comment_text[i] = NULL;
        }
    }
}

static void comment_from_legacy(const logic_block_t *b, char *dst)
{
    if (!dst) {
        return;
    }
    char legacy[sizeof(b->str1) + sizeof(b->str2) + sizeof(b->str3) + sizeof(b->str4)];
    snprintf(legacy, sizeof(legacy), "%s%s%s%s", b->str1, b->str2, b->str3, b->str4);
    comment_copy_clamped(dst, legacy);
}

/* Полная загрузка схемы (logic_save) начинает текст комментария с короткого
 * legacy-поля; web_server затем подставляет полный cmt из JSON (если есть). */
static void comment_rebuild_from_legacy_locked(void)
{
    comment_free_all();
    for (int i = 0; i < s_nb; i++) {
        if (s_b[i].blk.type == LG_COMMENT) {
            s_comment_text[i] = comment_alloc();
            if (s_comment_text[i]) {
                comment_from_legacy(&s_b[i].blk, s_comment_text[i]);
            }
        }
    }
}

static esp_err_t save_cfg(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    /* s_b — это массив bstate_t, а не logic_block_t[]: копируем поле за полем. */
    for (int i = 0; i < s_nb; i++) {
        s_cfg.blocks[i] = s_b[i].blk;
    }
    memcpy(s_cfg.wires, s_w, (size_t)s_nw * sizeof(logic_wire_t));

    /* Полное сохранение пишет ТОЛЬКО цельный снимок: «blk» (nb блоков),
     * связи, счётчики и новое поколение gen. Отдельные ключи bNNN сюда не
     * пишем — их обновляют лишь live-правки (save_live_batch). Раньше здесь
     * было ещё nb записей по одному блоку; на 38 блоках это ~10,7 КБ флеш-
     * записей за раз — NVS заполнялся и при очистке страниц срабатывал
     * INT_WDT (сброс посреди сохранения). Теперь записей вдвое меньше. */
    err = nvs_set_blob(h, "blk", s_cfg.blocks, (size_t)s_nb * sizeof(logic_block_t));
    if (err == ESP_OK) {
        err = nvs_set_blob(h, "wires", s_cfg.wires, (size_t)s_nw * sizeof(logic_wire_t));
    }
    if (err == ESP_OK) {
        err = nvs_set_i32(h, "nb", (int32_t)s_nb);
    }
    if (err == ESP_OK) {
        err = nvs_set_i32(h, "nw", (int32_t)s_nw);
    }
    if (err == ESP_OK) {
        err = nvs_set_i32(h, "run", s_running ? 1 : 0);
    }
    /* Длинные тексты комментариев — отдельные ключи cNNN; пишем только для
     * реальных COMMENT-блоков (обычно их единицы), не раздувая блоб blocks. */
    for (int i = 0; i < s_nb && err == ESP_OK; i++) {
        if (s_b[i].blk.type == LG_COMMENT) {
            char ck[16];
            comment_key(i, ck, sizeof(ck));
            err = nvs_set_str(h, ck, s_comment_text[i] ? s_comment_text[i] : "");
        }
    }
    const uint32_t next_gen = s_cfg_gen + 1u;
    if (err == ESP_OK) {
        err = nvs_set_u32(h, "gen", next_gen);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "nvs_commit failed: %s", esp_err_to_name(err));
        }
    } else {
        ESP_LOGW(TAG, "nvs write failed: %s", esp_err_to_name(err));
    }
    nvs_close(h);
    if (err == ESP_OK) {
        s_cfg_gen = next_gen;
    }
    return err;
}

/* Старт/останов программы меняет только один флаг. Полную схему (79 блоков,
 * 98 связей ≈ 16 КБ) при этом переписывать нельзя: NVS быстро заполнялся,
 * сборка мусора/стирание страницы занимали > 2 с с запрещёнными прерываниями
 * и давали INT_WDT (сброс платы). */
static esp_err_t save_run_flag(bool on)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_i32(h, "run", on ? 1 : 0);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/* Запись заранее снятого снимка live-правок. Вызывается без удержания
 * s_lock: пока идёт флеш-операция, HTTP-обработчики могут читать состояние
 * и принимать новые правки (они останутся dirty до следующего снимка). */
static esp_err_t save_live_batch(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    int wrote = 0;
    for (int i = 0; i < s_live_batch_nb && err == ESP_OK; i++) {
        if (!(s_live_batch_mask[i >> 3] & (uint8_t)(1u << (i & 7)))) {
            continue;
        }
        char key[16];
        blk_key(i, key, sizeof(key));
        logic_blk_ovl_t ov;
        ov.gen = s_live_batch_gen;
        ov.blk = s_live_batch[i];
        err = nvs_set_blob(h, key, &ov, sizeof(ov));
        wrote++;
    }
    if (err == ESP_OK && wrote > 0) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/* Вызывать только под s_lock(). Копирует dirty-блоки в PSRAM-снимок и
 * освобождает биты для следующих live-правок. */
static int live_batch_prepare_locked(void)
{
    s_live_batch_nb = s_nb;
    s_live_batch_gen = s_cfg_gen;
    memcpy(s_live_batch_mask, s_cfg_dirty_mask, sizeof(s_live_batch_mask));
    int cnt = 0;
    for (int i = 0; i < s_nb; i++) {
        if (s_live_batch_mask[i >> 3] & (uint8_t)(1u << (i & 7))) {
            s_live_batch[i] = s_b[i].blk;
            cnt++;
        }
    }
    memset(s_cfg_dirty_mask, 0, sizeof(s_cfg_dirty_mask));
    s_cfg_dirty = false;
    return cnt;
}

/* --- отложенное сохранение live-правок (один коммит после паузы) --- */

/* Освобождение/безопасная парковка выводов при остановке, сохранении новой
 * схемы и очистке. Выходы, задействованные в программе, НЕ оставляем
 * плавающими: уровень 0 + внутренняя подтяжка вниз. Это же действует для
 * аналоговых DAC-выходов (код 0). Входы и 1-Wire освобождаются как раньше. */
static void release_pins(void)
{
    bool any_dac = false;
    for (int i = 0; i < s_nb; i++) {
        const logic_block_t *blk = &s_b[i].blk;
        const int pin = (int)blk->a;
        if (blk->type == LG_OUTPUT && logic_pin_valid(pin, true)) {
            if (pin == CFG_LED_GPIO) {
                led_set_base(false);   /* вернуть светодиод в постоянно выключенное состояние */
            } else {
                gpio_config_t io = { 0 };
                io.pin_bit_mask = 1ULL << pin;
                io.mode = GPIO_MODE_INPUT_OUTPUT;  /* input buffer нужен для чтения уровня в /api/gpio */
                io.pull_up_en = GPIO_PULLUP_DISABLE;
                io.pull_down_en = GPIO_PULLDOWN_ENABLE;
                io.intr_type = GPIO_INTR_DISABLE;
                gpio_config(&io);
                gpio_set_level((gpio_num_t)pin, 0);
            }
        } else if (blk->type == LG_INPUT && logic_pin_valid(pin, false)) {
            gpio_reset_pin((gpio_num_t)pin);
        } else if (blk->type == LG_THERMO && logic_thermo_pin_valid(pin)) {
            gpio_reset_pin((gpio_num_t)pin);
        } else if (blk->type == LG_ANALOG_OUT || blk->type == LG_DAC8 ||
                   blk->type == LG_ANALOG_RAW) {
            any_dac = true;
        }
    }
    if (any_dac && s_dac) {
        dac_oneshot_output_voltage(s_dac, 0);
    }
}

static void configure_thermo_input(const logic_block_t *b)
{
    const int pin = (int)b->a;
    if (b->type != LG_THERMO || !logic_thermo_pin_valid(pin)) {
        return;
    }
    /* Подтяжка включается сразу при выборе пина — датчик можно подключать
     * напрямую, без внешнего резистора. Во время чтения задача термометра
     * переключит пин в open-drain, сохранив подтяжку. */
    gpio_config_t io = { 0 };
    io.pin_bit_mask = 1ULL << pin;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io);
}

static void configure_pins(void)
{
    for (int i = 0; i < s_nb; i++) {
        const logic_block_t *b = &s_b[i].blk;
        const int pin = (int)b->a;
        if (b->type == LG_INPUT && logic_pin_valid(pin, false)) {
            gpio_config_t io = { 0 };
            io.pin_bit_mask = 1ULL << pin;
            io.mode = GPIO_MODE_INPUT;
            io.pull_up_en = (b->b == 1) ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE;
            io.pull_down_en = (b->b == 2) ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE;
            io.intr_type = GPIO_INTR_DISABLE;
            gpio_config(&io);
        } else if (b->type == LG_OUTPUT && logic_pin_valid(pin, true)) {
            if (pin == CFG_LED_GPIO) {
                /* Контроллер светодиода владеет GPIO13; при остановке
                 * гарантируем выключенный базовый уровень. */
                if (!s_running) {
                    led_set_base(false);
                }
                continue;
            }
            gpio_config_t io = { 0 };
            io.pin_bit_mask = 1ULL << pin;
            io.mode = GPIO_MODE_INPUT_OUTPUT;
            io.pull_up_en = GPIO_PULLUP_DISABLE;
            /* Остановленная программа: выход в 0 и подтянут вниз. При пуске
             * активный выход ведёт себя как обычный push-pull (pull-down off). */
            io.pull_down_en = s_running ? GPIO_PULLDOWN_DISABLE : GPIO_PULLDOWN_ENABLE;
            io.intr_type = GPIO_INTR_DISABLE;
            gpio_config(&io);
            gpio_set_level((gpio_num_t)pin, 0);
        } else if (b->type == LG_THERMO) {
            configure_thermo_input(b);
        }
    }
}

/* ------------------------------------------------------------- вычисление */
/* Событие блока логики в журнал: «блок №i «имя»: текст» — чтобы было видно,
 * от какого блока пришло уведомление (нумерация — как в редакторе, №i). */
static void logic_block_event(int idx, const char *src, const char *what, int16_t value)
{
    char msg[96];
    const logic_block_t *blk = &s_b[idx].blk;
    if (blk && blk->name[0]) {
        snprintf(msg, sizeof(msg), "блок №%d «%s»: %s", idx, blk->name, what);
    } else {
        snprintf(msg, sizeof(msg), "блок №%d: %s", idx, what);
    }
    eventlog_add(EVT_ACTION, "логика", src, msg, value);
}

/* Событие о сохранении состояния в NVS: «блок №i: текст». Имя блока не
 * добавляем — сообщение должно уместиться в поле 96 байт (UTF-8 кириллица). */
static void persist_event(int idx, event_kind_t kind, const char *what)
{
    char msg[96];
    if (idx >= 0 && idx < s_nb) {
        snprintf(msg, sizeof(msg), "блок №%d: %s", idx, what);
    } else {
        snprintf(msg, sizeof(msg), "%s", what);
    }
    eventlog_add(kind, "логика", "NVS", msg, 0);
}

/* Действие модема из логики (SMS_OUT — kind 1, CALL_OUT — kind 2): проверка
 * готовности перед командой. Если модем не запитан — включаем; ждём готовности
 * до 180 с, затем сообщаем «пора выполнять». Ждём результат до 60 с (звонок —
 * затем ответ/завершение до 120 с). При сбое — повтор через 5 с, пока есть
 * попытки (b, по умолчанию 1). Коды результата шага:
 *   ACT_S_RUN — выполнить команду сейчас,
 *   ACT_S_OK  — успех (СМС отправлена / вызов состоялся),
 *   ACT_S_BUSY — звонок отклонён (BUSY),
 *   ACT_S_FAIL — ошибка (попытки исчерпаны). */
enum {
    ACT_S_NONE = 0,
    ACT_S_RUN,
    ACT_S_OK,
    ACT_S_BUSY,
    ACT_S_FAIL,
};

static int action_retry_or_fail(bstate_t *b, int64_t now_ms)
{
    if (b->act_tries > 1) {
        b->act_tries--;
        b->act_state = 4;
        b->act_retry_ms = now_ms + 5000;
        return ACT_S_NONE;
    }
    b->act_state = 0;
    return ACT_S_FAIL;
}

static int modem_action_step(bstate_t *b, uint8_t kind, bool edge, int64_t now_ms)
{
    if (edge && b->act_state == 0) {
        uint8_t tries = (uint8_t)b->blk.b;
        if (tries < 1) {
            tries = 1;
        }
        b->act_tries = tries;
        b->act_kind = kind;
        if (!modem_is_powered()) {
            modem_power(true);
        }
        if (modem_is_ready()) {
            b->act_state = 2;
            b->act_seq = modem_act_seq();
            b->act_deadline_ms = now_ms + 60000;
            return ACT_S_RUN;
        }
        b->act_state = 1;
        b->act_deadline_ms = now_ms + 180000;
        return ACT_S_NONE;
    }
    if (b->act_state == 4) {   /* пауза перед повтором */
        if (now_ms >= b->act_retry_ms) {
            if (!modem_is_powered()) {
                modem_power(true);
            }
            if (modem_is_ready()) {
                b->act_state = 2;
                b->act_seq = modem_act_seq();
                b->act_deadline_ms = now_ms + 60000;
                return ACT_S_RUN;
            }
            b->act_state = 1;
            b->act_deadline_ms = now_ms + 180000;
        }
        return ACT_S_NONE;
    }
    if (b->act_state == 1) {
        if (modem_is_ready()) {
            b->act_state = 2;
            b->act_seq = modem_act_seq();
            b->act_deadline_ms = now_ms + 60000;
            return ACT_S_RUN;
        }
        if (now_ms >= b->act_deadline_ms) {
            return action_retry_or_fail(b, now_ms);
        }
        return ACT_S_NONE;
    }
    if (b->act_state == 2) {
        uint32_t seq = 0;
        uint8_t k = 0;
        bool ok = false;
        modem_get_action(&seq, &k, &ok);
        if (seq != b->act_seq && k == b->act_kind) {
            if (ok) {
                if (kind == 2) {
                    b->act_state = 3;   /* звонок: ждём ответ/завершение */
                    b->act_deadline_ms = now_ms + 120000;
                    return ACT_S_NONE;
                }
                b->act_state = 0;
                return ACT_S_OK;
            }
            return action_retry_or_fail(b, now_ms);
        }
        if (now_ms >= b->act_deadline_ms) {
            return action_retry_or_fail(b, now_ms);
        }
        return ACT_S_NONE;
    }
    if (b->act_state == 3) {
        const modem_call_state_t cs = modem_call_state();
        if (cs == MODEM_CALL_ACTIVE) {
            b->act_state = 0;
            return ACT_S_OK;   /* вызов состоялся (собеседник ответил) */
        }
        if (cs == MODEM_CALL_ENDED || cs == MODEM_CALL_NONE) {
            if (modem_call_busy()) {
                if (b->act_tries > 1) {
                    b->act_tries--;
                    b->act_state = 4;
                    b->act_retry_ms = now_ms + 5000;
                } else {
                    b->act_state = 0;
                }
                return ACT_S_BUSY;   /* вызов отклонён */
            }
            return action_retry_or_fail(b, now_ms);
        }
        if (now_ms >= b->act_deadline_ms) {
            return action_retry_or_fail(b, now_ms);
        }
        return ACT_S_NONE;
    }
    return ACT_S_NONE;
}

/* Только ASCII: SIM800L в текстовом режиме не отправляет кириллицу. */
static bool text_ascii_only(const char *s)
{
    if (!s) {
        return true;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p > 0x7F) {
            return false;
        }
    }
    return true;
}

/* Текст для SMS/TG/EML с необязательными значениями входов.
 * Порт 1 — дискретный (1 => str3, 0 => str4; пусто => ДА/НЕТ), порт 2 — аналоговый (мВ).
 * Формат: "<текст><ДА|НЕТ><значение> <единица>" — БЕЗ автоматических
 * разделителей ": " или пробелов между полями; пользователь сам пишет
 * нужные пробелы/разделители в полях дополнительных значений и текста.
 * При двух галочках сначала идёт дискретное значение, затем аналоговое. Формат (e): #### / ###.# /
 * ##.## / #.### — число знаков и неявный делитель 1/10/100/1000; единица (d)
 * только подписывается (для SMS — латиницей). */
static void build_text_message(const logic_block_t *blk, const bstate_t *b,
                               char *out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    snprintf(out, cap, "%s", blk->str2);
    if (blk->a) {
        size_t n = strlen(out);
        if (n < cap) {
            const bool sms = blk->type == LG_SMS_OUT;
            const char *on = (blk->str3[0] && (!sms || text_ascii_only(blk->str3)))
                                 ? blk->str3 : (sms ? "Yes" : "ДА");
            const char *off = (blk->str4[0] && (!sms || text_ascii_only(blk->str4)))
                                  ? blk->str4 : (sms ? "No" : "НЕТ");
            snprintf(out + n, cap - n, "%s", b->in[1] ? on : off);
        }
    }
    if (blk->c) {
        size_t n = strlen(out);
        if (n < cap) {
            const uint32_t mv = b->in_mv[2];
            int fmt = blk->e;
            /* d = 8 + индекс новой единицы; старые d=0..4 (без мА)
             * мигрируются: 2(A)→3, 3(%)→4, 4(°C)→5. Для старой схемы
             * формат подбираем по единице: V/A → #.###, °C → ###.#. */
            uint8_t d = blk->d;
            if (d < 8) {
                fmt = (d == 1 || d == 2) ? 3 : (d == 4 ? 1 : 0);
            }
            if (fmt < 0 || fmt > 3) {
                fmt = 0;
            }
            uint8_t unit = 0;
            if (d >= 8 && d <= 13) {
                unit = (uint8_t)(d - 8);
            } else if (d == 1) {
                unit = 1;
            } else if (d == 2) {
                unit = 3;
            } else if (d == 3) {
                unit = 4;
            } else if (d == 4) {
                unit = 5;
            }
            const bool sms = blk->type == LG_SMS_OUT;
            static const char *sms_units[] = { "mV", "V", "mA", "A", "%", "C" };
            static const char *ru_units[]  = { "мВ", "В", "мА", "А", "%", "°C" };
            const char *uname = (sms ? sms_units : ru_units)[unit];
            static const uint32_t divs[] = { 1, 10, 100, 1000 };
            static const uint32_t int_max[] = { 9999, 999, 99, 9 };
            const uint32_t ip = mv / divs[fmt];
            if (ip > int_max[fmt]) {
                snprintf(out + n, cap - n, "---- %s", uname);
            } else if (fmt == 1) {
                snprintf(out + n, cap - n, "%lu,%lu %s",
                         (unsigned long)ip, (unsigned long)(mv % 10u), uname);
            } else if (fmt == 2) {
                snprintf(out + n, cap - n, "%lu,%02lu %s",
                         (unsigned long)ip, (unsigned long)(mv % 100u), uname);
            } else if (fmt == 3) {
                snprintf(out + n, cap - n, "%lu,%03lu %s",
                         (unsigned long)ip, (unsigned long)(mv % 1000u), uname);
            } else {
                snprintf(out + n, cap - n, "%lu %s", (unsigned long)ip, uname);
            }
        }
    }
}

static uint32_t autotune_timeout_s(const logic_block_t *blk)
{
    const int m = atoi(blk->str3);
    const int mins = (m == 5 || m == 10 || m == 30) ? m : 10;
    return (uint32_t)mins * 60u;
}

static void pid_autotune_reset_runtime(bstate_t *b)
{
    b->out[0] = 0;
    b->out[1] = 0;
    b->out[2] = 0;
    b->out_mv[0] = 0;
    b->pid_integral = 0;
    b->pid_bal_ticks = 0;
    b->pid_balanced = 0;
    b->pid_out_ticks = 0;
    b->counter = 0;
    b->gen_phase = 0;
}

static void pid_autotune_fail(bstate_t *b, uint8_t code)
{
    b->at_state = 3;
    b->at_fail = code;
    pid_autotune_reset_runtime(b);
}

/* Один такт relay-feedback автоподбора. max_out — верхний предел выхода
 * (для PID_A из поля «Максимум выхода», для PID — из «Максимум ШИМ, %»).
 * Возвращает true, пока такт полностью обслужен автоподбором. */
static bool pid_autotune_step(int index, bstate_t *b, uint32_t max_out,
                              uint32_t setpoint, int32_t in, uint32_t tick_ms)
{
    (void)tick_ms;
    if (b->at_state != 1) {
        return false;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (now_ms - (int64_t)b->at_start_ms >= (int64_t)autotune_timeout_s(&b->blk) * 1000LL) {
        pid_autotune_fail(b, 1);
        return true;
    }
    if (in < b->at_min_in) {
        b->at_min_in = in;
    }
    if (in > b->at_max_in) {
        b->at_max_in = in;
    }
    const int32_t err = b->blk.e ? (in - (int32_t)setpoint)
                                 : ((int32_t)setpoint - in);
    int32_t band = b->blk.b;
    if (band < 2) {
        band = 2;
    }
    if (!b->at_relay_high) {
        if (err >= band) {
            b->at_relay_high = 1;
            const uint32_t now32 = (uint32_t)now_ms;
            if (b->at_last_rise_ms) {
                b->at_tu_ms_sum += now32 - b->at_last_rise_ms;
                b->at_edges++;
                b->at_last_rise_ms = now32;
                if (b->at_edges >= 3) {
                    /* Три полных периода. Амплитуда входа — полуразмах;
                     * relay amplitude d=max_out/2, Ku=4d/(pi*a). */
                    const float amp = ((float)b->at_max_in - (float)b->at_min_in) / 2.0f;
                    if (amp < 1.0f) {
                        pid_autotune_fail(b, 2);
                        return true;
                    }
                    const float tu_s = ((float)b->at_tu_ms_sum / (float)b->at_edges) / 1000.0f;
                    const float ku = (2.0f * (float)max_out) / (3.14159265f * amp);
                    /* Tyreus–Luyben для PI: Kp=Ku/3.2, Ti=2.2*Tu.
                     * В текущем ПИ эффективное Ti = c/5, поэтому c=11*Tu. */
                    const int32_t new_kp = (int32_t)(ku / 3.2f + 0.5f);
                    const int32_t new_c = (int32_t)(tu_s * 2.2f * 5.0f + 0.5f);
                    if (new_kp < 1 || new_kp > 100) {
                        pid_autotune_fail(b, 3);
                        return true;
                    }
                    if (new_c < 1 || new_c > 3600) {
                        pid_autotune_fail(b, 4);
                        return true;
                    }
                    b->blk.d = new_kp;
                    b->blk.c = new_c;
                    b->at_state = 2;
                    b->at_fail = 0;
                    pid_autotune_reset_runtime(b);
                    /* Результат должен сохраниться как live-правка блока. */
                    s_cfg_dirty = true;
                    s_cfg_dirty_us = esp_timer_get_time();
                    s_cfg_dirty_mask[index >> 3] |= (uint8_t)(1u << (index & 7));
                    return true;
                }
            } else {
                b->at_last_rise_ms = now32;
            }
        }
    } else if (err <= -band) {
        b->at_relay_high = 0;
    }
    b->out_mv[0] = b->at_relay_high ? max_out : 0;
    b->out[0] = 0;
    b->out[1] = 0;
    b->out[2] = 0;
    return true;
}

/* «Достигнут баланс»: вход в узкую зону ±hysteresis/2 должен продержаться
 * больше delay_ms; выход из баланса — только после выхода за широкую зону
 * ±hysteresis и удержания вне неё дольше delay_ms. Обе выдержки задаются
 * одним полем «Время баланса, с» (s4: 1..3600 с, по умолчанию 1 с;
 * асимметричный гистерезис без дребезга на границе). */
static bool pid_balance_update(bstate_t *b, int32_t in, uint32_t setpoint,
                               uint32_t dead, uint32_t tick_ms, uint32_t delay_ms)
{
    const uint32_t half = dead / 2u;
    const int32_t diff = in - (int32_t)setpoint;
    const bool inner = diff >= -(int32_t)half && diff <= (int32_t)half;
    const bool outer = diff >= -(int32_t)dead && diff <= (int32_t)dead;
    if (!b->pid_balanced) {
        b->pid_out_ticks = 0;
        if (inner) {
            if (b->pid_bal_ticks <= 0xFFFFFFFFu - tick_ms) {
                b->pid_bal_ticks += tick_ms;
            }
            if (b->pid_bal_ticks > delay_ms) {
                b->pid_balanced = 1;
            }
        } else {
            b->pid_bal_ticks = 0;
        }
    } else if (outer) {
        b->pid_out_ticks = 0;
    } else {
        if (b->pid_out_ticks <= 0xFFFFFFFFu - tick_ms) {
            b->pid_out_ticks += tick_ms;
        }
        if (b->pid_out_ticks > delay_ms) {
            b->pid_balanced = 0;
            b->pid_bal_ticks = 0;
            b->pid_out_ticks = 0;
        }
    }
    return b->pid_balanced != 0;
}

static uint32_t pid_balance_time_ms(const logic_block_t *blk)
{
    int s = atoi(blk->str4);
    if (s < 1) {
        s = 1;
    }
    if (s > 3600) {
        s = 3600;
    }
    return (uint32_t)s * 1000u;
}

static void evaluate_tick(void)
{
    const uint32_t tick_ms = s_tick_us / 1000u;
    /* 1. собрать входы из связей (источник = предыдущий выход). */
    for (int i = 0; i < s_nb; i++) {
        for (int p = 0; p < LG_MAX_IN; p++) {
            s_b[i].in[p] = 0;
            s_b[i].in_wired[p] = 0;
        }
    }
    for (int i = 0; i < s_nw; i++) {
        const int fb = s_w[i].from_blk, fp = s_w[i].from_port;
        const int tb = s_w[i].to_blk,   tp = s_w[i].to_port;
        if (fb >= 0 && fb < s_nb && tb >= 0 && tb < s_nb &&
            fp < LG_MAX_OUT && tp < LG_MAX_IN) {
            s_b[tb].in[tp] = s_b[fb].out[fp] ? 1 : 0;
            s_b[tb].in_mv[tp] = s_b[fb].out_mv[fp];
            s_b[tb].in_wired[tp] = 1;
        }
    }

    /* 2. вычислить каждый блок. */
    for (int i = 0; i < s_nb; i++) {
        bstate_t *b = &s_b[i];
        const logic_block_t *blk = &b->blk;
        const uint8_t i0 = b->in[0] ? 1 : 0;
        const uint8_t i1 = b->in[1] ? 1 : 0;
        const int64_t now_us = esp_timer_get_time();

        switch (blk->type) {
        case LG_INPUT: {
            if (b->in_wired[0]) {
                b->out[0] = i0;   /* повторитель: пропускаем входящий сигнал */
            } else {
                const int pin = (int)blk->a;
                /* Виртуальный (заглушка) не читает GPIO: исходный уровень 0.
                 * Инверсия остаётся рабочей, само чтение безопасно без железа. */
                uint8_t lv = 0;
                if (pin != LG_PIN_VIRTUAL) {
                    lv = gpio_get_level((gpio_num_t)pin) ? 1 : 0;
                }
                b->out[0] = (blk->c & 1) ? (lv ^ 1) : lv;
            }
            break;
        }
        case LG_REMOTE:
        case LG_REMOTE_TG:
        case LG_REMOTE_EM: {
            if (blk->b == LG_REM_PULSE) {
                /* Команда могла прийти между тиками, а её импульс короче
                 * периода оценки. Гарантируем хотя бы один тик с уровнем 1. */
                if (b->rem_pending) {
                    b->rem_pending = 0;
                    b->out[0] = 1;
                } else {
                    b->out[0] = (now_us < (int64_t)b->rem_until_ms * 1000) ? 1 : 0;
                }
            } else {
                b->out[0] = b->rem_state;
            }
            if (blk->type == LG_REMOTE_TG) {
                b->out[1] = tg_remote_online() ? 1 : 0;   /* выход 2: связь с ботом */
            }
            if (blk->type == LG_REMOTE_EM) {
                b->out[1] = em_remote_online() ? 1 : 0;   /* выход 2: связь с IMAP */
            }
            break;
        }
        case LG_SMS_IN:
            b->out[0] = (now_us < (int64_t)b->rem_until_ms * 1000) ? 1 : 0;
            break;
        case LG_CALL_IN: {
            b->out[0] = (now_us < (int64_t)b->rem_until_ms * 1000) ? 1 : 0;
            b->out[1] = (now_us < (int64_t)b->dtmf_until_ms * 1000) ? 1 : 0;
            /* Внешний вход отбоя (фронт 0→1): принудительно положить трубку. */
            if (edge_detect(b->prev_in[0], i0, LG_EDGE_RISE) && s_hangup_sender) {
                s_hangup_sender();
            }
            break;
        }
        case LG_SMS_OUT: {
            const int64_t now_ms = now_us / 1000LL;
            const bool edge = edge_detect(b->prev_in[0], i0, LG_EDGE_RISE);
            int rc = modem_action_step(b, 1, edge && b->act_state == 0, now_ms);
            if (rc == ACT_S_RUN) {
                char text[160];
                build_text_message(blk, b, text, sizeof(text));
                if (!text_ascii_only(text)) {
                    /* Кириллица/любые не-ASCII в SMS не отправляются. */
                    b->act_state = 0;
                    rc = ACT_S_FAIL;
                } else if (!(s_sms_sender && blk->str1[0]) ||
                    s_sms_sender(blk->str1, text) != ESP_OK) {
                    rc = action_retry_or_fail(b, now_ms);
                }
            }
            if (rc == ACT_S_OK) {
                b->ok_until_ms = now_ms + 500;    /* SMS отправлена */
            } else if (rc == ACT_S_FAIL) {
                b->err_until_ms = now_ms + 500;   /* ошибка (попытки исчерпаны) */
            }
            b->out[0] = (now_ms < b->ok_until_ms) ? 1 : 0;
            b->out[1] = (now_ms < b->err_until_ms) ? 1 : 0;
            b->out[2] = modem_is_sim_registered() ? 1 : 0;
            break;
        }
        case LG_TG_OUT:
        case LG_EML_OUT: {
            const int64_t now_ms = now_us / 1000LL;
            if (edge_detect(b->prev_in[0], i0, LG_EDGE_RISE)) {
                const uint8_t ch = (blk->type == LG_TG_OUT) ? 0 : 1;
                char text[160];
                build_text_message(blk, b, text, sizeof(text));
                if (!s_notify_sender) {
                    b->nfn_until_ms = now_ms + 500;   /* модуль уведомлений не подключён */
                } else if (!s_notify_sender(ch, text, (uint8_t)i)) {
                    b->err_until_ms = now_ms + 500;   /* очередь уведомлений заполнена */
                }
            }
            b->out[0] = (now_ms < b->ok_until_ms) ? 1 : 0;
            b->out[1] = (now_ms < b->err_until_ms) ? 1 : 0;
            /* Выход 3: связь с ботом Telegram / почтовым сервером (1 — есть, 0 — нет). */
            b->out[2] = (blk->type == LG_TG_OUT) ? (tg_remote_online() ? 1 : 0) : (notify_em_online() ? 1 : 0);
            break;
        }
        case LG_CONST:
            b->out[0] = blk->a ? 1 : 0;
            break;
        case LG_AND:
            b->out[0] = gate_eval(b, 0);
            break;
        case LG_OR:
            b->out[0] = gate_eval(b, 1);
            break;
        case LG_NOT:
            b->out[0] = i0 ^ 1;
            break;
        case LG_XOR:
            b->out[0] = gate_eval(b, 2);
            break;
        case LG_NAND:
            b->out[0] = gate_eval(b, 0) ^ 1;
            break;
        case LG_NOR:
            b->out[0] = gate_eval(b, 1) ^ 1;
            break;
        case LG_DELAY: {
            uint32_t dms = (uint32_t)blk->a;
            if (dms > LOGIC_MAX_DELAY_MS) {
                dms = LOGIC_MAX_DELAY_MS;
            }
            const uint8_t mode = blk->b & 0x3;   /* 0 оба, 1 вкл, 2 выкл */
            const uint8_t inv = blk->d & 1;
            uint8_t out;
            if (mode == 1) {
                /* задерживаем только передний фронт */
                const int64_t now_ms = esp_timer_get_time() / 1000LL;
                if (i0 && !b->prev_in[0]) {
                    b->rem_until_ms = now_ms + (int64_t)dms;
                }
                out = (i0 && now_ms >= b->rem_until_ms) ? 1 : 0;
            } else if (mode == 2) {
                /* задерживаем только задний фронт */
                const int64_t now_ms = esp_timer_get_time() / 1000LL;
                if (!i0 && b->prev_in[0]) {
                    b->rem_until_ms = now_ms + (int64_t)dms;
                }
                out = (i0 || now_ms < b->rem_until_ms) ? 1 : 0;
            } else {
                /* Оба фронта: очередь событий с метками реального времени.
                 * Раньше кольцо на 5мс ограничивало задержку двумя секундами
                 * (поле UI до часа молча обрезалось). Очередь хранит только
                 * моменты изменения входа и поддерживает любую задержку до
                 * LOGIC_MAX_DELAY_MS; timer_hist этого типа не занят таймером. */
                const uint16_t qcap = (uint16_t)(sizeof(b->timer_hist) /
                                                  sizeof(b->timer_hist[0]));
                uint16_t qhead = b->timer_head;
                uint16_t qtail = b->delay_head;
                uint16_t qcount = b->timer_tick;
                const uint32_t now_ms = (uint32_t)(now_us / 1000LL);
                out = b->out[0] ^ inv;   /* предыдущее неинвертированное значение */
                if (i0 != b->prev_in[0]) {
                    if (qcount >= qcap) {
                        /* Переполнение возможно только при тысячах фронтов
                         * внутри одного окна; теряем самый старый фронт. */
                        qtail = (uint16_t)((qtail + 1) % qcap);
                        qcount--;
                    }
                    b->timer_hist[qhead] = ((uint64_t)now_ms << 32) | (uint64_t)i0;
                    qhead = (uint16_t)((qhead + 1) % qcap);
                    qcount++;
                }
                while (qcount > 0) {
                    const uint64_t ev = b->timer_hist[qtail];
                    const uint32_t at = (uint32_t)(ev >> 32);
                    const uint8_t level = (uint8_t)(ev & 1u);
                    if ((int32_t)(now_ms - at) < (int32_t)dms) {
                        break;
                    }
                    out = level;
                    qtail = (uint16_t)((qtail + 1) % qcap);
                    qcount--;
                }
                b->timer_head = qhead;
                b->delay_head = qtail;
                b->timer_tick = qcount;
            }
            b->out[0] = out ^ inv;
            break;
        }
        case LG_DELAY_TIMER: {
            uint32_t sec = (uint32_t)blk->a;
            if (sec > LOGIC_MAX_TIMER_S) {
                sec = LOGIC_MAX_TIMER_S;
            }
            const uint8_t mode = blk->b & 0x3;   /* 0 оба, 1 вкл, 2 выкл */
            const uint8_t inv = blk->d & 1;
            uint8_t out;
            if (mode == 1) {
                const int64_t now_ms = esp_timer_get_time() / 1000LL;
                if (i0 && !b->prev_in[0]) {
                    b->rem_until_ms = now_ms + (int64_t)sec * 1000;
                }
                out = (i0 && now_ms >= b->rem_until_ms) ? 1 : 0;
            } else if (mode == 2) {
                const int64_t now_ms = esp_timer_get_time() / 1000LL;
                if (!i0 && b->prev_in[0]) {
                    b->rem_until_ms = now_ms + (int64_t)sec * 1000;
                }
                out = (i0 || now_ms < b->rem_until_ms) ? 1 : 0;
            } else {
                /* оба фронта: битовое кольцо с разрешением в одну секунду,
                 * сдвигаем его по фактически прошедшему времени. */
                b->delay_acc_us += s_tick_us;
                while (b->delay_acc_us >= 1000000u) {
                    b->delay_acc_us -= 1000000u;
                    delay_put(b->timer_hist, b->timer_head, i0);
                    b->timer_head = (uint16_t)((b->timer_head + 1) % LOGIC_MAX_TIMER_S);
                }
                uint16_t want = (uint16_t)sec;
                if (want < 1) {
                    want = 1;
                }
                const uint16_t idx = (uint16_t)((b->timer_head + LOGIC_MAX_TIMER_S - want) % LOGIC_MAX_TIMER_S);
                out = delay_get(b->timer_hist, idx);
            }
            b->out[0] = out ^ inv;
            break;
        }
        case LG_SR:
            if (i1) {
                b->sr_q = 0;
            } else if (i0) {
                b->sr_q = 1;
            }
            b->out[0] = b->sr_q;
            break;
        case LG_COUNTER: {
            uint32_t n = (uint32_t)blk->a;
            if (n < 1) {
                n = 1;
            }
            const uint8_t count_edge = (blk->d == LG_EDGE_FALL) ? LG_EDGE_FALL : LG_EDGE_RISE;
            if (i1) {
                b->counter = 0;
            } else if (edge_detect(b->prev_in[0], i0, count_edge)) {
                if (b->counter < n) {
                    b->counter++;
                } else {
                    /* Перенос с последнего разряда на первый: циклический
                     * счёт 1…N; N-й импульс показывает N, следующий — снова
                     * первый выход. Внешний сброс (i1) выше обнуляет в 0. */
                    b->counter = 1;
                }
            }
            if (b->counter > n) {
                b->counter = n;
            }
            for (int k = 0; k < LG_MAX_OUT; k++) {
                b->out[k] = 0;
                b->out_mv[k] = 0;
            }
            b->out_mv[0] = b->counter;   /* порт 0 — аналоговое значение счёта, мВ */
            if (n <= (uint32_t)LG_COUNTER_OUT_MAX) {
                if (b->counter >= 1) {
                    b->out[b->counter] = 1;   /* порт 0 — аналог, порты 1…N — счёт */
                }
            } else if (b->counter >= n) {
                b->out[1] = 1;                    /* один цифровой выход достижения N */
            }
            break;
        }
        case LG_GENERATOR: {
            uint32_t period = (uint32_t)blk->a;
            if (period < LOGIC_TICK_MS) {
                period = LOGIC_TICK_MS;
            }
            uint32_t pulse = (uint32_t)blk->b;
            if (pulse <= 0) {
                pulse = period / 2;
            }
            if (pulse > period) {
                pulse = period;
            }
            const uint32_t count = (uint32_t)blk->c;
            const uint8_t mode = LG_GEN_MODE(blk->d);
            const uint8_t edge = LG_GEN_EDGE(blk->d);

            if (mode == LG_GEN_CONT) {
                b->gen_running = i0 ? 1 : 0;
                if (!b->gen_running) {
                    b->gen_phase = 0;
                }
            } else {
                if (edge_detect(b->prev_in[1], i1, edge)) {
                    b->gen_running = 1;
                    b->gen_phase = 0;
                    b->gen_count = 0;
                }
                if (!i0) {
                    b->gen_running = 0;
                    b->gen_phase = 0;
                }
                if (b->gen_running && count > 0 && b->gen_count >= count) {
                    b->gen_running = 0;
                }
            }

            if (b->gen_running) {
                const uint32_t period_us = period * 1000u;
                const uint32_t pulse_us = pulse * 1000u;
                b->gen_phase += s_tick_us;
                if (b->gen_phase >= period_us) {
                    const uint32_t crossings = b->gen_phase / period_us;
                    b->gen_phase %= period_us;
                    if (mode == LG_GEN_BURST) {
                        b->gen_count += crossings;
                    }
                }
                b->out[0] = (b->gen_phase < pulse_us) ? 1 : 0;
            } else {
                b->out[0] = 0;
            }
            break;
        }
        case LG_SEQUENCER: {
            uint32_t n_out = (uint32_t)blk->a;
            if (n_out < 1) {
                n_out = 1;
            }
            if (n_out > 4) {
                n_out = 4;
            }
            const uint32_t step = (uint32_t)blk->b > 0 ? (uint32_t)blk->b : 500;
            const uint8_t toggle = LG_SEQ_TOGGLE(blk->c);
            const uint8_t effect = LG_SEQ_EFFECT(blk->c);
            const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
            const bool was_running = b->seq_running != 0;
            const uint32_t step_us = step * 1000u;

            if (toggle) {
                if (edge_detect(b->prev_in[0], i0, blk->d)) {
                    b->seq_running = (uint8_t)(b->seq_running ? 0 : 1);
                    if (b->seq_running) {
                        b->seq_step = 0;
                        b->seq_phase = 0;
                        b->seq_dir = 0;
                        b->counter = now_ms | 1u;
                    }
                }
            } else {
                b->seq_running = i0;
                if (!b->seq_running) {
                    b->seq_step = 0;
                    b->seq_phase = 0;
                    b->seq_dir = 0;
                }
                if (!was_running && b->seq_running) {
                    b->counter = now_ms | 1u;
                }
            }

            for (int k = 0; k < LG_MAX_OUT; k++) {
                b->out[k] = 0;
            }
            if (b->seq_running) {
                b->seq_phase += s_tick_us;
                if (b->seq_phase >= step_us) {
                    b->seq_phase %= step_us;
                    switch (effect) {
                    case 0:   /* по кругу */
                        b->seq_step = (uint8_t)((b->seq_step + 1) % n_out);
                        break;
                    case 1:   /* качание */
                        if (b->seq_dir == 0) {
                            if (b->seq_step + 1 >= n_out) {
                                b->seq_dir = 1;
                                b->seq_step = (b->seq_step > 0) ? (uint8_t)(b->seq_step - 1) : 0;
                            } else {
                                b->seq_step++;
                            }
                        } else if (b->seq_step == 0) {
                            b->seq_dir = 0;
                            b->seq_step = (n_out > 1) ? 1 : 0;
                        } else {
                            b->seq_step--;
                        }
                        break;
                    case 2:   /* встречная волна */
                        b->seq_step = (uint8_t)((b->seq_step + 1) % n_out);
                        break;
                    case 3:   /* заливка */
                        b->seq_step = (uint8_t)((b->seq_step + 1) % (n_out + 1));
                        break;
                    case 4:   /* мигание парами */
                    case 7:   /* мигание всех */
                        b->seq_step = (uint8_t)((b->seq_step + 1) % 2);
                        break;
                    case 5: { /* случайный огонь */
                        b->counter = b->counter * 1664525u + 1013904223u;
                        uint8_t r = (uint8_t)((b->counter >> 16) % n_out);
                        if (n_out > 1 && r == b->seq_dir) {
                            r = (uint8_t)((r + 1) % n_out);
                        }
                        b->seq_dir = r;
                        b->seq_step = r;
                        break;
                    }
                    case 6:   /* случайное мерцание */
                        b->counter = b->counter * 1664525u + 1013904223u;
                        b->seq_step = (uint8_t)((b->counter >> 16) & 0xFFu);
                        break;
                    default:
                        break;
                    }
                }
                uint16_t mask = 0;
                switch (effect) {
                case 0:
                case 1:
                case 5:
                    if (b->seq_step < n_out) {
                        mask = (uint16_t)(1u << b->seq_step);
                    }
                    break;
                case 2:
                    if (b->seq_step < n_out) {
                        mask = (uint16_t)((1u << b->seq_step) |
                                          (1u << (n_out - 1 - b->seq_step)));
                    }
                    break;
                case 3:
                    if (b->seq_step < n_out) {
                        for (uint32_t k = 0; k <= b->seq_step && k < n_out; k++) {
                            mask |= (uint16_t)(1u << k);
                        }
                    }
                    break;
                case 4:
                    for (uint32_t k = 0; k < n_out; k++) {
                        if ((k & 1u) == (uint32_t)b->seq_step) {
                            mask |= (uint16_t)(1u << k);
                        }
                    }
                    break;
                case 7:
                    if (b->seq_step == 0) {
                        mask = (uint16_t)((1u << n_out) - 1u);
                    }
                    break;
                case 6:
                    for (uint32_t k = 0; k < n_out; k++) {
                        if ((b->counter >> (12 + k)) & 1u) {
                            mask |= (uint16_t)(1u << k);
                        }
                    }
                    break;
                default:
                    break;
                }
                for (uint32_t k = 0; k < n_out; k++) {
                    b->out[k] = (mask >> k) & 1u;
                }
            }
            break;
        }
        case LG_OUTPUT: {
            const int pin = (int)blk->a;
            const uint8_t lvl = (blk->c & 1) ? (i0 ^ 1) : i0;
            if (pin == CFG_LED_GPIO) {
                led_set_base(lvl ? true : false);   /* Контроллер светодиода владеет GPIO13 */
            } else if (logic_pin_valid(pin, true)) {
                gpio_set_level((gpio_num_t)pin, lvl);
            }
            b->out[0] = i0;   /* сквозная передача, чтобы выходы можно было соединять цепочкой */
            break;
        }
        case LG_CALL_OUT: {
            const int64_t now_ms = now_us / 1000LL;
            const bool edge = edge_detect(b->prev_in[0], i0, LG_EDGE_RISE);
            int rc = modem_action_step(b, 2, edge && b->act_state == 0, now_ms);
            if (rc == ACT_S_RUN) {
                b->hangup_at_ms = 0;   /* отбой — только после ответа собеседника */
                if (!(s_call_sender && blk->str1[0]) ||
                    s_call_sender(blk->str1) != ESP_OK) {
                    rc = action_retry_or_fail(b, now_ms);
                }
            }
            if (rc == ACT_S_OK) {
                b->ok_until_ms = now_ms + 500;      /* вызов состоялся */
                const uint32_t dur = (uint32_t)blk->a;   /* длительность, секунды */
                b->hangup_at_ms = dur > 0 ? now_ms + (int64_t)dur * 1000 : 0;
            } else if (rc == ACT_S_BUSY) {
                b->rej_until_ms = now_ms + 500;     /* вызов отклонен */
                b->hangup_at_ms = 0;
            } else if (rc == ACT_S_FAIL) {
                b->err_until_ms = now_ms + 500;     /* ошибка вызова */
                b->hangup_at_ms = 0;
            }
            if (b->hangup_at_ms && now_us >= (int64_t)b->hangup_at_ms * 1000) {
                b->hangup_at_ms = 0;
                if (s_hangup_sender) {
                    s_hangup_sender();
                }
            }
            b->out[0] = (now_ms < b->ok_until_ms) ? 1 : 0;
            b->out[1] = (now_ms < b->err_until_ms) ? 1 : 0;
            b->out[2] = (now_ms < b->rej_until_ms) ? 1 : 0;   /* вызов отклонен */
            b->out[3] = modem_is_sim_registered() ? 1 : 0;    /* SIM зарегистрирована */
            break;
        }
        case LG_ADC_IN: {
            const int pin = (int)blk->a;
            if (pin == LG_PIN_VIRTUAL) {
                b->out_mv[0] = 0;
                b->out[0] = 0;
                break;   /* заглушка: не трогаем АЦП, вход = 0 мВ */
            }
            int raw_mv = telemetry_adc1_mv(pin);
            if (raw_mv < 0) {
                raw_mv = 0;
            }
            /* Экспоненциальное скользящее среднее (коэффициент 1/8): сглаживает дрожание АЦП
             * без лишних тиков — O(1) на отсчёт. */
            if (b->smooth_mv == 0) {
                b->smooth_mv = (uint32_t)raw_mv;
            } else {
                const int32_t d = raw_mv - (int32_t)b->smooth_mv;
                b->smooth_mv = (uint32_t)((int32_t)b->smooth_mv + d / 8);
            }
            const uint32_t calib = (uint32_t)blk->e > 0 ? (uint32_t)blk->e : 1000;
            uint32_t val = (uint32_t)((uint64_t)b->smooth_mv * calib / 1000);
            if (blk->d & 1) {
                /* включён резистивный делитель: умножаем на (Rверх+Rниз)/Rниз */
                const uint32_t rtop = (uint32_t)blk->b > 0 ? (uint32_t)blk->b : 100000;
                const uint32_t rbot = (uint32_t)blk->c > 0 ? (uint32_t)blk->c : 100000;
                val = (uint32_t)((uint64_t)val * (rtop + rbot) / rbot);
            }
            b->out_mv[0] = val;
            b->out[0] = 0;
            break;
        }
        case LG_COMP: {
            /* a = «Нижний порог», b = «Верхний порог».
             * Прямое направление (нагрев; по умолчанию, также если задан только один
             * порог или оба равны): выше «Верхнего» → 0, ниже «Нижнего» → 1.
             * Обратные значения (оба заданы, «Нижний» > «Верхний») — режим
             * охлаждения: выше «Нижнего» → 1, ниже «Верхнего» → 0.
             * Между порогами состояние не меняется (гистерезис). */
            uint32_t lower = (uint32_t)blk->a;   /* «Нижний порог» */
            uint32_t upper = (uint32_t)blk->b;   /* «Верхний порог» */
            if (lower > LG_VALUE_MAX) {
                lower = LG_VALUE_MAX;
            }
            if (upper > LG_VALUE_MAX) {
                upper = LG_VALUE_MAX;
            }
            if (upper == 0) {
                upper = lower;   /* введён только «Нижний» — один порог */
            }
            if (lower == 0) {
                lower = upper;   /* введён только «Верхний» — один порог */
            }
            const uint32_t mv = b->in_mv[0];
            if (lower > upper) {
                /* обратные пороги — охлаждение: выше «Нижнего» → 1, ниже «Верхнего» → 0 */
                if (mv > lower) {
                    b->comp_state = 1;
                } else if (mv < upper) {
                    b->comp_state = 0;
                }
            } else {
                /* прямое направление (нагрев): выше «Верхнего» → 0, ниже «Нижнего» → 1 */
                if (mv > upper) {
                    b->comp_state = 0;
                } else if (mv < lower) {
                    b->comp_state = 1;
                }
            }
            b->out[0] = b->comp_state;
            break;
        }
        case LG_ANALOG_OUT: {
            const uint32_t full = (blk->e >= 500) ? (uint32_t)blk->e : CFG_DAC_FULLSCALE_MV;
            uint32_t mv1 = (uint32_t)blk->b;
            if (mv1 > full) {
                mv1 = full;
            }
            const uint8_t dac_val = i0 ? (uint8_t)(mv1 * 255 / full) : 0;
            if (s_dac && blk->a != LG_PIN_VIRTUAL) {
                dac_oneshot_output_voltage(s_dac, dac_val);
            }
            b->out_mv[0] = i0 ? mv1 : 0;
            b->out[0] = i0;
            break;
        }
        case LG_DAC8: {
            uint8_t code = 0;
            for (int p = 0; p < 8; p++) {
                if (b->in[p]) {
                    code |= (uint8_t)(1 << p);
                }
            }
            if (s_dac && blk->a != LG_PIN_VIRTUAL) {
                dac_oneshot_output_voltage(s_dac, code);
            }
            b->out_mv[0] = (uint32_t)code * ((blk->e >= 500) ? (uint32_t)blk->e : CFG_DAC_FULLSCALE_MV) / 255;
            break;
        }
        case LG_ANALOG_CONST: {
            uint32_t mv = (uint32_t)blk->a;
            if (mv > 3300) {
                mv = 3300;
            }
            b->out_mv[0] = mv;
            b->out[0] = 0;
            break;
        }
        case LG_ANALOG_RAW: {
            const uint32_t full = (blk->e >= 500) ? (uint32_t)blk->e : CFG_DAC_FULLSCALE_MV;
            uint32_t mv = b->in_mv[0];
            if (mv > full) {
                mv = full;
            }
            const uint8_t dac_val = (uint8_t)(mv * 255 / full);
            if (s_dac && blk->a != LG_PIN_VIRTUAL) {
                dac_oneshot_output_voltage(s_dac, dac_val);
            }
            b->out_mv[0] = mv;
            break;
        }
        case LG_ANALOG_MATH: {
            const uint64_t x = b->in_mv[0], y = b->in_mv[1];
            uint64_t r = 0;
            switch (blk->a) {
            case 1: r = (x >= y) ? (x - y) : 0; break;
            case 2: r = x * y; break;
            case 3: r = x / (y > 0 ? y : 1); break;   /* деление на 0 -> наименьший делитель */
            case 0:
            default: r = x + y; break;
            }
            if (r > LG_VALUE_MAX) {
                r = LG_VALUE_MAX;
            }
            b->out_mv[0] = (uint32_t)r;
            b->out[0] = 0;
            break;
        }
        case LG_SWITCH: {
            /* Коммутатор: на выход идёт большее (a=0) или меньшее (a=1) из двух входов. */
            const uint32_t x = b->in_mv[0], y = b->in_mv[1];
            b->out_mv[0] = (blk->a == 1) ? (x < y ? x : y) : (x > y ? x : y);
            b->out[0] = 0;
            break;
        }
        case LG_SWITCH_D: {
            /* Дискретный коммутатор: 0 на входе 3 → вход 1, 1 → вход 2. */
            b->out_mv[0] = b->in[2] ? b->in_mv[1] : b->in_mv[0];
            b->out[0] = 0;
            break;
        }
        case LG_CONST_DEC: {
            b->out_mv[0] = (uint32_t)(blk->a > 0 ? blk->a : 0);
            b->out[0] = 0;
            break;
        }
        case LG_PID: {
            /* ПИ-регулятор с ДИСКРЕТНЫМ выходом (времяпропорциональное ШИМ).
             * a = уставка, b = гистерезис (зона нечувствительности), c = время
             * регулирования, с, d = Kp, e = режим (0 нагрев, 1 охлаждение),
             * str1 = период ШИМ, с (по умолч. 10). Выход вкл на долю out/LG_VALUE_MAX
             * периода — как аналоговый ПИ, но реле/нагрузка включается дискретно. */
            const uint32_t setpoint = (uint32_t)blk->a;
            const uint32_t dead = (uint32_t)blk->b;
            const uint32_t settle_s = (uint32_t)blk->c > 0 ? (uint32_t)blk->c : 6;
            const uint32_t kp = (uint32_t)blk->d > 0 ? (uint32_t)blk->d : 10;
            const uint8_t cool = (uint8_t)blk->e;
            /* «Максимум ШИМ, %» (str2): 1…100, пусто/некорректно →100%. */
            int32_t pct = atoi(blk->str2);
            if (pct < 1 || pct > 100) {
                pct = 100;
            }
            const uint32_t pwm_limit = LG_VALUE_MAX * (uint32_t)pct / 100u;
            const uint32_t half = dead / 2;
            const uint32_t in = b->in_mv[0];
            /* Enable: вход1; неподключённый вход разрешает работу. Низкий
             * уровень на подключённом входе выключает регулятор и сбрасывает
             * интегратор/таймеры, чтобы не копить состояние в паузе. */
            const bool enabled = !b->in_wired[1] || i1 != 0;
            if (!enabled) {
                if (b->at_state == 1) {
                    b->at_state = 3;
                    b->at_fail = 5;
                }
                b->out[0] = 0;
                b->out[1] = 0;
                b->out[2] = 0;
                b->out_mv[0] = 0;
                b->pid_integral = 0;
                b->pid_bal_ticks = 0;
                b->pid_balanced = 0;
                b->pid_out_ticks = 0;
                b->counter = 0;
                b->gen_phase = 0;
                break;
            }
            /* Времяпропорциональное ШИМ: период из str1 (не меняется
             * автоподбором). */
            const uint32_t pwm_s = (uint32_t)atoi(blk->str1);
            const uint32_t period_us = (pwm_s > 0 ? pwm_s : 10) * 1000000u;
            if (pid_autotune_step(i, b, pwm_limit, setpoint, (int32_t)in, tick_ms)) {
                b->gen_phase += s_tick_us;
                if (b->gen_phase >= period_us) {
                    b->gen_phase %= period_us;
                }
                const uint32_t at_out = b->out_mv[0];
                const uint32_t at_duty = (uint32_t)((uint64_t)at_out * period_us / LG_VALUE_MAX);
                b->out[0] = (b->gen_phase < at_duty) ? 1 : 0;
                break;
            }
            const int32_t err = cool ? (int32_t)in - (int32_t)setpoint
                                     : (int32_t)setpoint - (int32_t)in;

            int32_t e = err;
            if (e > (int32_t)half) {
                e -= (int32_t)half;
            } else if (e < -(int32_t)half) {
                e += (int32_t)half;
            } else {
                e = 0;
            }

            const int32_t P = (int32_t)((int64_t)e * kp);
            int64_t I = 0;
            if (settle_s > 0) {
                b->pid_integral += (int64_t)e * (int64_t)s_tick_us;
                I = b->pid_integral * kp / ((int64_t)settle_s * 200000);
                const int64_t lim = (int64_t)pwm_limit * settle_s * 200000 / kp;
                if (b->pid_integral > lim) {
                    b->pid_integral = lim;
                } else if (b->pid_integral < -lim) {
                    b->pid_integral = -lim;
                }
            }
            int32_t out = P + (int32_t)I;
            if (out < 0) {
                out = 0;
            }
            if (out > (int32_t)pwm_limit) {
                out = (int32_t)pwm_limit;
            }

            /* Времяпропорциональное ШИМ: период из str1, вкл долю out/LG_VALUE_MAX. */
            b->gen_phase += s_tick_us;
            if (b->gen_phase >= period_us) {
                b->gen_phase %= period_us;
            }
            const uint32_t duty_us = (uint32_t)((uint64_t)out * period_us / LG_VALUE_MAX);
            b->out[0] = (b->gen_phase < duty_us) ? 1 : 0;
            b->out_mv[0] = (uint32_t)out;   /* просто значение 0..LG_VALUE_MAX */

            /* Баланс: вход ±hysteresis/2 >1 с; выход только после ±hysteresis >1 с. */
            const bool balanced = pid_balance_update(b, (int32_t)in, setpoint, dead, tick_ms, pid_balance_time_ms(blk));
            if (balanced) {
                b->counter = 0;
            } else if (b->counter < 0xFFFFFFFFu - tick_ms) {
                b->counter += tick_ms;
            }
            const bool was_err = b->out[1] != 0;
            const bool was_bal = b->out[2] != 0;
            uint32_t err_ms = settle_s * 5000u;
            if (err_ms < 30000u) {
                err_ms = 30000u;
            }
            b->out[1] = (b->counter > err_ms) ? 1 : 0;
            /* Баланс — латч с асимметричной зоной входа/выхода (см. pid_balance_update). */
            b->out[2] = b->pid_balanced ? 1 : 0;
            if (b->out[1] && !was_err) {
                logic_block_event(i, "ПИ", "ошибка регулирования", -1);
            }
            if (b->out[2] && !was_bal) {
                logic_block_event(i, "ПИ", "достигнут баланс", 0);
            }
            break;
        }
        case LG_PID_A: {
            /* ПИ-регулятор с плавным выходом 0..max_out (простое значение).
             * a = уставка, b = гистерезис (зона нечувствительности), c = время
             * регулирования (выход на уставку), с, d = усиление Kp (по умолч. 10),
             * e = режим (0 нагрев, 1 охлаждение). Интеграл убирает статическую
             * ошибку; его постоянная = c/5, чтобы за c секунд выход доходил. */
            const uint32_t setpoint = (uint32_t)blk->a;
            const uint32_t dead = (uint32_t)blk->b;
            const uint32_t settle_s = (uint32_t)blk->c;
            const uint32_t kp = (uint32_t)blk->d > 0 ? (uint32_t)blk->d : 10;
            /* str1 — поле «Максимум выхода» (1..10000, по умолчанию 3300;
             * пустая/некорректная строка у старых схем даёт3300). */
            int32_t mo = atoi(blk->str1);
            if (mo <= 0) {
                mo = 3300;
            }
            if (mo > (int32_t)LG_VALUE_MAX) {
                mo = (int32_t)LG_VALUE_MAX;
            }
            const uint32_t max_out = (uint32_t)mo;
            const uint8_t cool = (uint8_t)blk->e;
            const uint32_t half = dead / 2;
            const uint32_t in = b->in_mv[0];
            const bool enabled = !b->in_wired[1] || i1 != 0;
            if (!enabled) {
                if (b->at_state == 1) {
                    b->at_state = 3;
                    b->at_fail = 5;
                }
                b->out[0] = 0;
                b->out[1] = 0;
                b->out[2] = 0;
                b->out_mv[0] = 0;
                b->pid_integral = 0;
                b->pid_bal_ticks = 0;
                b->pid_balanced = 0;
                b->pid_out_ticks = 0;
                b->counter = 0;
                break;
            }
            if (pid_autotune_step(i, b, max_out, setpoint, (int32_t)in, tick_ms)) {
                break;
            }
            /* нагрев: выход растёт при входе ниже уставки; охлаждение — наоборот. */
            const int32_t err = cool ? (int32_t)in - (int32_t)setpoint
                                     : (int32_t)setpoint - (int32_t)in;

            /* Зона нечувствительности: внутри ±half ошибка = 0. */
            int32_t e = err;
            if (e > (int32_t)half) {
                e -= (int32_t)half;
            } else if (e < -(int32_t)half) {
                e += (int32_t)half;
            } else {
                e = 0;
            }

            /* Пропорциональная часть: выход = ошибка × Kp. */
            const int32_t P = (int32_t)((int64_t)e * kp);

            /* Интегральная часть по фактическому времени. Постоянная времени
             * равна settle_s/5; I = Kp · ∫e dt / (settle_s·200000 мкс). */
            int64_t I = 0;
            if (settle_s > 0) {
                b->pid_integral += (int64_t)e * (int64_t)s_tick_us;
                I = b->pid_integral * kp / ((int64_t)settle_s * 200000);
                const int64_t lim = (int64_t)max_out * settle_s * 200000 / kp;
                if (b->pid_integral > lim) {
                    b->pid_integral = lim;
                } else if (b->pid_integral < -lim) {
                    b->pid_integral = -lim;
                }
            }

            int32_t out = P + (int32_t)I;
            if (out < 0) {
                out = 0;
            }
            if (out > (int32_t)max_out) {
                out = (int32_t)max_out;
            }
            b->out_mv[0] = (uint32_t)out;

            const bool balanced = pid_balance_update(b, (int32_t)in, setpoint, dead, tick_ms, pid_balance_time_ms(blk));
            if (balanced) {
                b->counter = 0;
            } else if (b->counter < 0xFFFFFFFFu - tick_ms) {
                b->counter += tick_ms;
            }
            const bool was_err = b->out[1] != 0;
            const bool was_bal = b->out[2] != 0;
            /* Ошибка: вне баланса дольше 5×время регулирования (мин. 30 с). */
            uint32_t err_ms = settle_s * 5000u;
            if (err_ms < 30000u) {
                err_ms = 30000u;
            }
            b->out[1] = (b->counter > err_ms) ? 1 : 0;
            /* Баланс — латч с асимметричной зоной входа/выхода (см. pid_balance_update). */
            b->out[2] = b->pid_balanced ? 1 : 0;
            if (b->out[1] && !was_err) {
                logic_block_event(i, "ПИ", "ошибка регулирования", -1);
            }
            if (b->out[2] && !was_bal) {
                logic_block_event(i, "ПИ", "достигнут баланс", 0);
            }
            break;
        }
        case LG_CALENDAR: {
            time_state_t ts;
            time_get_state(&ts);
            const uint8_t behavior = (uint8_t)blk->a;
            b->out[1] = ts.valid ? 0 : 1;    /* время не установлено: расписание отключено */
            b->out[2] = ts.stale ? 1 : 0;    /* время устарело (>72 ч): расписание всё ещё работает */

            if (!ts.valid) {
                /* Часов ещё нет: сохраняем последнее защёлкнутое состояние, без срабатывания. */
                b->out[0] = (behavior == 2) ? 0 : b->rem_state;
                break;
            }
            time_t now_t = time(NULL);
            struct tm tmv;
            localtime_r(&now_t, &tmv);
            const uint32_t day_ord = (uint32_t)(now_t / 86400);
            const uint8_t wday = (uint8_t)tmv.tm_wday;   /* 0=Вс..6=Сб */
            const uint8_t day_bit = (wday == 0) ? 6 : (uint8_t)(wday - 1);
            const uint32_t min_of_day = (uint32_t)(tmv.tm_hour * 60 + tmv.tm_min);

            bool match = false;
            if (blk->str1[0]) {
                char datebuf[24];
                snprintf(datebuf, sizeof(datebuf), "%04u-%02u-%02u",
                         (unsigned)(tmv.tm_year + 1900),
                         (unsigned)(tmv.tm_mon + 1),
                         (unsigned)tmv.tm_mday);
                match = (strcmp(blk->str1, datebuf) == 0);
            } else {
                match = (blk->b == 0) || ((blk->b & (1U << day_bit)) != 0);
            }
            if (match && min_of_day >= (uint32_t)blk->c && b->smooth_mv != day_ord) {
                b->smooth_mv = day_ord;   /* сработать один раз за наступление */
                if (behavior == 0) {
                    b->rem_state = 1;     /* вкл (старые схемы) */
                } else if (behavior == 1) {
                    b->rem_state = 0;     /* откл (старые схемы) */
                } else if (behavior == 3) {
                    b->rem_state = (uint8_t)(b->rem_state ? 0 : 1);   /* переключить */
                } else {
                    const uint32_t dur = (uint32_t)blk->d > 0 ? (uint32_t)blk->d : 500;
                    b->rem_until_ms = (esp_timer_get_time() / 1000) + (int64_t)dur;
                }
            }
            if (behavior == 2) {
                b->out[0] = (esp_timer_get_time() / 1000 < b->rem_until_ms) ? 1 : 0;
            } else {
                b->out[0] = b->rem_state;
            }
            break;
        }
        case LG_EVENT: {
            const uint8_t ev = (uint8_t)blk->a;
            const uint8_t mode = (uint8_t)blk->b;   /* 0 факт наличия, 1 импульс */
            /* перезагрузка — всегда только импульс */
            const uint8_t out_mode = (ev == 4) ? 1 : mode;
            const uint32_t pulse_ms = (uint32_t)blk->d;
            const int64_t now_ms = esp_timer_get_time() / 1000LL;
            /* 3-минутная усадка: загрузка модема + регистрация (до ~2 мин) плюс
             * круговой обмен HTTP-запроса времени, прежде чем состоянию часов можно доверять. */
            const bool settle = now_ms >= 180000;

            bool cond = false;
            switch (ev) {
            case 0: cond = (ip5306_usb_present() == 1); break;                  /* Питание от USB */
            case 1: cond = ((ip5306_read_reg(0x70) >> 3) & 1) == 1; break;      /* Заряд АКБ */
            case 2: { time_state_t t; time_get_state(&t); cond = settle && !t.valid; } break;
            case 3: { time_state_t t; time_get_state(&t); cond = settle && t.stale; } break;
            case 4: cond = settle; break;                                       /* перезагрузка (2 мин) */
            case 5: { wifi_stats_t w; wifi_get_stats(&w); cond = w.connected; } break; /* WiFi соединение */
            case 6: { uint16_t mv = 0; uint8_t pc = 0; bool v = false;
                      telemetry_battery(&mv, &pc, &v); cond = v && mv < 3000; } break;
            case 7: cond = modem_is_powered(); break;        /* Модем: питание */
            case 8: cond = modem_is_gprs_connected(); break; /* GPRS подключён */
            case 9: cond = modem_is_sim_ready(); break;      /* SIM готова */
            case 10: cond = modem_is_sim_registered(); break; /* SIM зарегистрирована */
            default: break;
            }

            b->rem_state = cond ? 1 : 0;
            const bool fire = (b->rem_state && !b->counter);
            if (out_mode == 0) {
                b->out[0] = b->rem_state;                 /* факт наличия */
            } else {
                if (fire) {
                    b->rem_until_ms = now_ms + (int64_t)(pulse_ms > 0 ? pulse_ms : 500);
                }
                b->out[0] = (now_ms < b->rem_until_ms) ? 1 : 0;
            }
            b->counter = b->rem_state;
            break;
        }
        case LG_GRAPH: {
            /* Парсим точки "x1,y1;x2,y2;..." (до 8 пар). Без привязки к 3300:
             * график работает со своими значениями, ограничения — на входах/выходах. */
            const int64_t x_in = (int64_t)b->in_mv[0];
            int32_t xs[8], ys[8];
            int n = 0;
            bool bad = false;
            const char *p = blk->str2;
            while (p && *p && n < 8) {
                int x = 0, y = 0;
                if (sscanf(p, "%d,%d", &x, &y) != 2) {
                    bad = true;
                    break;
                }
                xs[n] = x;
                ys[n] = y;
                n++;
                const char *semi = strchr(p, ';');
                if (!semi) {
                    break;
                }
                p = semi + 1;
            }
            if (n < 2) {
                bad = true;
            }
            for (int k = 1; k < n && !bad; k++) {
                if (xs[k] <= xs[k - 1]) {
                    bad = true;   /* X должны идти по возрастанию */
                }
            }
            b->out[1] = bad ? 1 : 0;
            if (bad) {
                b->out_mv[0] = 0;
                break;
            }
            const bool step_mode = ((blk->b & 1) != 0);
            const bool extend = ((blk->c & 1) != 0);
            int64_t y_out = 0;
            if (x_in <= xs[0]) {
                if (extend && n >= 2) {
                    const int64_t dx = (int64_t)xs[1] - xs[0];
                    const int64_t dy = (int64_t)ys[1] - ys[0];
                    y_out = ys[0] + (dx ? (x_in - xs[0]) * dy / dx : 0);
                } else {
                    y_out = ys[0];
                }
            } else if (x_in >= xs[n - 1]) {
                if (extend && n >= 2) {
                    const int64_t dx = (int64_t)xs[n - 1] - xs[n - 2];
                    const int64_t dy = (int64_t)ys[n - 1] - ys[n - 2];
                    y_out = ys[n - 1] + (dx ? (x_in - xs[n - 1]) * dy / dx : 0);
                } else {
                    y_out = ys[n - 1];
                }
            } else {
                for (int k = 0; k < n - 1; k++) {
                    if (x_in >= xs[k] && x_in <= xs[k + 1]) {
                        if (step_mode) {
                            y_out = ys[k];
                        } else {
                            const int64_t dx = (int64_t)xs[k + 1] - xs[k];
                            const int64_t dy = (int64_t)ys[k + 1] - ys[k];
                            y_out = ys[k] + (dx ? (x_in - xs[k]) * dy / dx : 0);
                        }
                        break;
                    }
                }
            }
            if (y_out > (int64_t)LG_VALUE_MAX) {
                y_out = LG_VALUE_MAX;
            }
            b->out_mv[0] = y_out > 0 ? (uint32_t)y_out : 0;
            break;
        }
        case LG_LPF: {
            /* Инерционный фильтр (ФНЧ первого порядка). a = время инерции, мс.
             * «Время инерции» трактуем как время достижения ~99% значения,
             * поэтому постоянная времени (63%) = a/5 — иначе поле ощущалось
             * бы в ~10 раз дольше (хвост экспоненты). dt — фактическое время. */
            uint32_t x = b->in_mv[0];
            if (x > LG_VALUE_MAX) {
                x = LG_VALUE_MAX;
            }
            const uint32_t settle = (uint32_t)blk->a > 0 ? (uint32_t)blk->a : 1000;
            const uint64_t tau_us = (uint64_t)settle * 200u;   /* settle/5 мс в микросекундах */
            int64_t yf = b->lpf_state;
            const int64_t xf = (int64_t)x * 65536;
            const uint64_t denom = tau_us + s_tick_us;
            yf += (xf - yf) * (int64_t)s_tick_us / (int64_t)denom;
            b->lpf_state = yf;
            uint32_t lpf_out = (uint32_t)(yf / 65536);
            if (lpf_out > LG_VALUE_MAX) {
                lpf_out = LG_VALUE_MAX;
            }
            b->out_mv[0] = lpf_out;
            break;
        }
        case LG_THERMO: {
            for (int k = 0; k < LG_MAX_OUT; k++) {
                b->out[k] = 0;
                b->out_mv[k] = 0;
            }
            if (b->thermo_valid) {
                const int32_t c10 = b->thermo_tenths;
                b->out_mv[0] = (uint32_t)(c10 + 2732);       /* K×10, 2732 = 0 °C */
                b->out_mv[1] = (uint32_t)(c10 < 0 ? -c10 : c10); /* |°C|×10 */
                b->out[2] = b->thermo_negative ? 1 : 0;      /* знак исходной °C */
                b->out[3] = 1;                              /* обмен установлен: есть валидное чтение */
            }
            break;
        }
        default:
            break;
        }
        /* запоминаем пик «видел 1», чтобы импульс длиной в один тик оставался видимым
         * до следующего опроса; сбрасывается в logic_snapshot. */
        for (int k = 0; k < LG_MAX_OUT; k++) {
            if (b->out[k]) {
                b->peaked[k] = 1;
            }
        }
    }

    /* 2b. трасса приборов: отсчёт по фактическому времени раз в LG_TRACE_MS. */
    s_trace_acc_us += s_tick_us;
    while (s_trace_acc_us >= (uint32_t)LG_TRACE_MS * 1000u) {
        s_trace_acc_us -= (uint32_t)LG_TRACE_MS * 1000u;
        for (int i = 0; i < s_nb; i++) {
            trace_append(i);
        }
    }

    /* 3. запомнить входы для определения фронтов на следующем тике. */
    for (int i = 0; i < s_nb; i++) {
        for (int p = 0; p < LG_MAX_IN; p++) {
            s_b[i].prev_in[p] = s_b[i].in[p];
        }
    }
}

/* ------------------------------------------------------------------- задача */
static void logic_task(void *arg)
{
    (void)arg;
    for (;;) {
        /* Обычно ждём до следующего такта, но BLE-действие будит задачу сразу. */
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(LOGIC_TICK_MS));
        if (s_ota_paused) {
            s_ota_idle = true;
            continue;
        }
        s_ota_idle = false;
        lock();
        while (s_bt_action_tail != s_bt_action_head) {
            const uint8_t act = s_bt_action_q[s_bt_action_tail];
            s_bt_action_tail = (uint8_t)((s_bt_action_tail + 1) % LG_BT_ACTION_QUEUE_LEN);
            const int64_t rem_now_ms = esp_timer_get_time() / 1000LL;
            for (int i = 0; i < s_nb; i++) {
                if (s_b[i].blk.type == LG_REMOTE && s_b[i].blk.a == act) {
                    remote_apply_behavior(i, rem_now_ms);
                }
            }
        }
        if (s_running && s_nb > 0) {
            const int64_t t0 = esp_timer_get_time();
            uint32_t dt_us = s_last_eval_us ? (uint32_t)(t0 - s_last_eval_us)
                                            : (uint32_t)(LOGIC_TICK_MS * 1000);
            if (dt_us < (uint32_t)(LOGIC_TICK_MS * 1000)) {
                dt_us = (uint32_t)(LOGIC_TICK_MS * 1000);
            }
            if (dt_us > 1000000u) {
                dt_us = 1000000u;
            }
            s_tick_us = dt_us;
            s_last_eval_us = t0;
            evaluate_tick();
            s_eval_us = (uint32_t)(esp_timer_get_time() - t0);
        } else {
            s_last_eval_us = 0;
            s_tick_us = LOGIC_TICK_MS * 1000u;
        }
        /* Сохранение только по событию: наблюдаем за состоянием сохраняемых
         * типов (пульт, защёлка, календарь — с чекбоксом «Сохранять»).
         * Запись в NVS идёт, когда состояние простояло без изменений ≥ 1 с.
         * Если изменения идут чаще раза в секунду — запись приостанавливается
         * с событием в журнал (защита флеша), возобновляется при успокоении.
         * Работает и на остановленной схеме (состояние изменил пульт). */
        {
            bool chg = false;
            int chg_blk = -1;
            for (int i = 0; i < s_nb; i++) {
                const uint32_t v = persist_value_of(i);
                if (v != s_persist_obs[i]) {
                    s_persist_obs[i] = v;
                    if (!chg) {
                        chg_blk = i;
                    }
                    chg = true;
                }
                if (v != s_persist[i]) {
                    s_persist_dirty = true;
                }
            }
            const int64_t now = esp_timer_get_time();
            if (chg) {
                if (s_persist_chg_seen && (now - s_persist_chg_us) < 1000000LL &&
                    !s_persist_blocked) {
                    s_persist_blocked = true;
                    s_persist_bad_blk = chg_blk;
                    persist_event(chg_blk, EVT_ERROR,
                                  "изменения чаще 1/с — запись в NVS пауза");
                }
                s_persist_chg_us = now;
                s_persist_chg_seen = true;
            } else if (s_persist_blocked && (now - s_persist_chg_us) >= 1000000LL) {
                s_persist_blocked = false;
                persist_event(s_persist_bad_blk, EVT_ACTION,
                              "состояние устоялось — запись в NVS идёт");
            }
        }
        /* В остановленном состоянии не трогаем свободные выводы, чтобы страница GPIO
         * могла ими управлять. */
        unlock();
        /* Запись — только когда состояние стабильно ≥ 1 с и запись не
         * приостановлена (иначе NVS писалась бы каждый тик / каждую секунду). */
        if (s_persist_dirty && !s_persist_blocked &&
            (esp_timer_get_time() - s_persist_chg_us) >= 1000000LL) {
            lock();
            persist_save();
            unlock();
            s_persist_dirty = false;
        }
        /* Live-правка параметров блока: пишем в NVS один раз после паузы
         * ≥ 1.5 с, а не на каждое изменение поля. Самую флеш-запись делаем
         * ПОСЛЕ unlock: иначе httpd на /api/logic ждёт мьютекс и все запросы
         * страницы встают колонной на время erase/commit. */
        if (s_cfg_dirty && (esp_timer_get_time() - s_cfg_dirty_us) >= 1500000LL) {
            int batch = 0;
            lock();
            if (s_cfg_dirty &&
                (esp_timer_get_time() - s_cfg_dirty_us) >= 1500000LL) {
                batch = live_batch_prepare_locked();
            }
            unlock();
            if (batch > 0) {
                const int64_t save_t0 = esp_timer_get_time();
                const esp_err_t save_err = save_live_batch();
                const int64_t save_ms = (esp_timer_get_time() - save_t0) / 1000LL;
                if (save_err != ESP_OK) {
                    ESP_LOGW(TAG, "live save failed: %s (%d blocks, %lld ms)",
                             esp_err_to_name(save_err), batch, (long long)save_ms);
                } else if (save_ms >= 50) {
                    ESP_LOGI(TAG, "live save: %d blocks, %lld ms", batch,
                             (long long)save_ms);
                }
            }
        }
    }
}

/* ------------------------------------------------------------- публичный API */
void logic_engine_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_nb = 0;
    s_nw = 0;
    s_running = false;
    s_sms_sender = NULL;
    s_notify_sender = NULL;
    memset(s_b, 0, sizeof(s_b));
    memset(s_w, 0, sizeof(s_w));

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        /* Миграция: старая прошивка хранила всю конфигурацию в одном блобе «cfg»
         * (~4,5 КБ), который расходует большую часть раздела NVS на 24 КБ. Удаляем его
         * один раз, чтобы он перестал вызывать ESP_ERR_NVS_NOT_ENOUGH_SPACE. */
        if (nvs_erase_key(h, "cfg") == ESP_OK) {
            nvs_commit(h);
            ESP_LOGI(TAG, "logic: erased legacy single-blob config");
        }
        size_t blk_len = sizeof(s_cfg.blocks);
        size_t wire_len = sizeof(s_cfg.wires);
        int32_t nb = 0, nw = 0, run = 0;
        nvs_get_i32(h, "nb", &nb);
        nvs_get_i32(h, "nw", &nw);
        nvs_get_i32(h, "run", &run);
        uint32_t gen = 0;
        const bool gen_ok = nvs_get_u32(h, "gen", &gen) == ESP_OK;
        s_cfg_gen = gen_ok ? gen : 0;
        int32_t cfg_ver = 0;
        if (nvs_get_i32(h, "cver", &cfg_ver) != ESP_OK) {
            cfg_ver = 0;
        }
        /* v3.4.19 и раньше: logic_block_t = 140 байт; в 3.4.20 добавлены
         * str3/str4 (24+24). Старые блобы «blk» и обёртки bNNN читаем и
         * расширяем на месте, чтобы обновление не стирало схемы. */
        const size_t old_block_size = sizeof(logic_block_t) - sizeof(((logic_block_t *)0)->str3)
                                      - sizeof(((logic_block_t *)0)->str4);
        bool blob_ok = false;
        const esp_err_t blk_err = nvs_get_blob(h, "blk", s_cfg.blocks, &blk_len);
        if (blk_err == ESP_OK && nb >= 0 && nb <= LOGIC_MAX_BLOCKS) {
            const size_t nb_sz = (size_t)nb;
            if (blk_len == nb_sz * sizeof(logic_block_t)) {
                blob_ok = true;
            } else if (nb_sz > 0 && blk_len == nb_sz * old_block_size) {
                unsigned char *base = (unsigned char *)s_cfg.blocks;
                for (int i = nb - 1; i >= 0; i--) {
                    unsigned char *src = base + (size_t)i * old_block_size;
                    unsigned char *dst = base + (size_t)i * sizeof(logic_block_t);
                    memmove(dst, src, old_block_size);
                    memset(dst + old_block_size, 0, sizeof(logic_block_t) - old_block_size);
                }
                blob_ok = true;
                ESP_LOGW(TAG, "logic: migrated NVS block layout %u -> %u bytes",
                         (unsigned)old_block_size, (unsigned)sizeof(logic_block_t));
            }
        }
        const bool wire_ok = nvs_get_blob(h, "wires", s_cfg.wires, &wire_len) == ESP_OK &&
                              wire_len == (size_t)nw * sizeof(logic_wire_t);
        /* Поверх общего блоба — отдельные блоки, их обновляют live-правки.
         * В новом формате (есть ключ gen) это обёртки {gen, block}, и берутся
         * только записи текущего поколения. Старый формат (gen нет) — просто
         * logic_block_t в ключах bNNN (совместимость при обновлении прошивки). */
        bool all_keys = nb > 0;
        if (!blob_ok) {
            memset(s_cfg.blocks, 0, sizeof(s_cfg.blocks));
        }
        if (nb > 0 && nb <= LOGIC_MAX_BLOCKS) {
            for (int i = 0; i < nb; i++) {
                char key[16];
                blk_key(i, key, sizeof(key));
                if (gen_ok) {
                    logic_blk_ovl_t ov;
                    memset(&ov, 0, sizeof(ov));
                    size_t len = sizeof(ov);
                    if (nvs_get_blob(h, key, &ov, &len) == ESP_OK) {
                        const size_t old_ov_len = sizeof(uint32_t) + old_block_size;
                        if (len == old_ov_len) {
                            memset((unsigned char *)&ov + len, 0, sizeof(ov) - len);
                        }
                        if ((len == sizeof(ov) || len == old_ov_len) &&
                            ov.gen == gen && ov.blk.type < LG_TYPE_MAX) {
                            s_cfg.blocks[i] = ov.blk;
                        }
                    }
                } else {
                    logic_block_t tmp;
                    memset(&tmp, 0, sizeof(tmp));
                    size_t len = sizeof(tmp);
                    if (nvs_get_blob(h, key, &tmp, &len) == ESP_OK) {
                        if (len == old_block_size) {
                            memset((unsigned char *)&tmp + len, 0, sizeof(tmp) - len);
                        }
                        if ((len == sizeof(tmp) || len == old_block_size) && tmp.type < LG_TYPE_MAX) {
                            s_cfg.blocks[i] = tmp;
                        } else {
                            all_keys = false;
                        }
                    } else {
                        all_keys = false;
                    }
                }
            }
        }
        /* Однократная миграция старых схем: у счётчика раньше был один
         * выход «счёт достигнут N». Теперь при N ≤ 10 выходы 1…N, поэтому
         * старую связь с порта 0 переносим на последний выход N. */
        if (cfg_ver < 1 && wire_ok && nb >= 0 && nb <= LOGIC_MAX_BLOCKS) {
            for (int i = 0; i < nw; i++) {
                const int fb = s_cfg.wires[i].from_blk;
                if (fb >= 0 && fb < nb && s_cfg.blocks[fb].type == LG_COUNTER &&
                    s_cfg.blocks[fb].a >= 2 && s_cfg.blocks[fb].a <= 10 &&
                    s_cfg.wires[i].from_port == 0) {
                    s_cfg.wires[i].from_port = (uint8_t)(s_cfg.blocks[fb].a - 1);
                }
            }
        }
        /* Формат 2: у счётчика появился верхний аналоговый выход, поэтому
         * все прежние цифровые выходы сдвигаются на один порт вниз. */
        if (cfg_ver < 2 && wire_ok && nb >= 0 && nb <= LOGIC_MAX_BLOCKS) {
            for (int i = 0; i < nw; i++) {
                const int fb = s_cfg.wires[i].from_blk;
                if (fb >= 0 && fb < nb && s_cfg.blocks[fb].type == LG_COUNTER &&
                    s_cfg.wires[i].from_port < (uint8_t)(LG_MAX_OUT - 1)) {
                    s_cfg.wires[i].from_port++;
                }
            }
        }
        const bool blk_ok = gen_ok ? blob_ok : (blob_ok || all_keys);
        bool valid = nb >= 0 && nb <= LOGIC_MAX_BLOCKS && nw >= 0 && nw <= LOGIC_MAX_WIRES &&
                     blk_ok && wire_ok;
        for (int i = 0; i < nb && valid; i++) {
            if (s_cfg.blocks[i].type >= LG_TYPE_MAX) {
                valid = false;
            }
        }
        for (int i = 0; i < nw && valid; i++) {
            if (s_cfg.wires[i].from_blk >= (uint8_t)nb || s_cfg.wires[i].to_blk >= (uint8_t)nb ||
                s_cfg.wires[i].from_port >= (uint8_t)logic_block_outputs_of(&s_cfg.blocks[s_cfg.wires[i].from_blk]) ||
                s_cfg.wires[i].to_port >= (uint8_t)logic_block_inputs_of(&s_cfg.blocks[s_cfg.wires[i].to_blk])) {
                valid = false;
            }
        }
        if (valid) {
            for (int i = 0; i < nb; i++) {
                normalize_block_pulse(&s_cfg.blocks[i]);
                s_b[i].blk = s_cfg.blocks[i];
            }
            for (int i = 0; i < nw; i++) {
                s_w[i] = s_cfg.wires[i];
            }
            s_nb = nb;
            s_nw = nw;
            s_running = run != 0;
            /* Длинный текст комментариев: ключ cNNN, иначе — миграция из
             * старых s1..s4 (до140 байт) без потери существующих схем. */
            comment_free_all();
            for (int i = 0; i < nb; i++) {
                if (s_b[i].blk.type != LG_COMMENT) {
                    continue;
                }
                char *ct = comment_alloc();
                if (!ct) {
                    ESP_LOGW(TAG, "comment text alloc failed at block %d", i);
                    continue;
                }
                char ck[16];
                comment_key(i, ck, sizeof(ck));
                size_t clen = LG_COMMENT_MAX_BYTES + 1;
                if (nvs_get_str(h, ck, ct, &clen) != ESP_OK) {
                    comment_from_legacy(&s_b[i].blk, ct);
                } else {
                    ct[LG_COMMENT_MAX_BYTES] = '\0';
                }
                s_comment_text[i] = ct;
            }
            persist_load();
            /* Снимок шага из RTC после нашей перезагрузки (кнопка REBOOT).
             * Проверяем поколение конфигурации: после изменения схемы старый
             * снимок не должен применяться к другому набору блоков. */
            if (s_resume.magic == LOGIC_RESUME_MAGIC &&
                s_resume.version == LOGIC_RESUME_VERSION &&
                s_resume.nb == (uint16_t)nb && s_resume.gen == s_cfg_gen) {
                s_running = s_resume.was_running != 0;
                if (s_resume.keep_state) {
                    logic_resume_restore_locked();
                    ESP_LOGI(TAG, "reboot resume: step/state restored (%d blocks)", (int)nb);
                } else {
                    ESP_LOGI(TAG, "reboot: fresh start (was_running=%d)", (int)s_resume.was_running);
                }
            }
            s_resume.magic = 0;   /* снимок одноразовый */
            trace_alloc();   /* буферы трассы для осциллографа/анализатора */
        } else {
            ESP_LOGW(TAG, "discard logic cfg (nb=%d nw=%d blk=%u wire=%u; blob_ok=%d wire_ok=%d all=%d gen=%u)",
                     (int)nb, (int)nw, (unsigned)blk_len, (unsigned)wire_len,
                     (int)blob_ok, (int)wire_ok, (int)all_keys, (unsigned)s_cfg_gen);
            nvs_erase_all(h);   /* освободить место от старой/повреждённой конфигурации */
        }
        if (cfg_ver < 2) {
            if (valid && wire_ok) {
                nvs_set_blob(h, "wires", s_cfg.wires, (size_t)nw * sizeof(logic_wire_t));
            }
            nvs_set_i32(h, "cver", 2);
            nvs_commit(h);
        }
        nvs_close(h);
    }

    configure_pins();

    dac_ensure_locked();

    ESP_LOGI(TAG, "logic engine ready: %d blocks, %d wires, %s", s_nb, s_nw,
             s_running ? "running" : "stopped");
    /* Приоритет выше httpd(5): постоянный опрос /api/logic не должен задерживать
     * применение BLE-команд. Задача всё равно спит до5мс между тактами. */
    xTaskCreate(logic_task, "logic", 4096, NULL, 6, &s_logic_task);
}

esp_err_t logic_save(const logic_block_t *blocks, int nb,
                     const logic_wire_t *wires, int nw, bool running)
{
    if (nb < 0 || nb > LOGIC_MAX_BLOCKS || nw < 0 || nw > LOGIC_MAX_WIRES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (nb > 0 && !blocks) {
        return ESP_ERR_INVALID_ARG;
    }
    if (nw > 0 && !wires) {
        return ESP_ERR_INVALID_ARG;
    }
    for (int i = 0; i < nb; i++) {
        if (blocks[i].type >= LG_TYPE_MAX) {
            return ESP_ERR_INVALID_ARG;
        }
        if (blocks[i].type == LG_OUTPUT && !logic_pin_valid((int)blocks[i].a, true) &&
            blocks[i].a != LG_PIN_VIRTUAL) {
            return ESP_ERR_INVALID_ARG;
        }
        if (blocks[i].type == LG_INPUT && !logic_pin_valid((int)blocks[i].a, false) &&
            blocks[i].a != LG_PIN_VIRTUAL) {
            return ESP_ERR_INVALID_ARG;
        }
        if (blocks[i].type == LG_THERMO && !logic_thermo_pin_valid((int)blocks[i].a) &&
            blocks[i].a != LG_PIN_VIRTUAL) {
            return ESP_ERR_INVALID_ARG;
        }
        if (blocks[i].type == LG_ADC_IN) {
            const int pin = (int)blocks[i].a;
            if (pin != 34 && pin != 35 && pin != 36 && pin != 39 &&
                pin != LG_PIN_VIRTUAL) {
                return ESP_ERR_INVALID_ARG;
            }
        }
        if (blocks[i].type == LG_ANALOG_OUT || blocks[i].type == LG_DAC8 ||
            blocks[i].type == LG_ANALOG_RAW) {
            if (blocks[i].a != 25 && blocks[i].a != LG_PIN_VIRTUAL) {
                return ESP_ERR_INVALID_ARG;
            }
        }
    }

    /* Проверка пересечений: один GPIO-пин не должен использоваться несколькими
     * блоками — ни среди выходов, ни среди входов/АЦП/ЦАП. Виртуальный пин
     * (LG_PIN_VIRTUAL) GPIO не занимает и в проверке не участвует. Особый
     * случай — цифровой выход и ЦАП на одном пине (не будут работать). */
    {
        uint8_t used[40] = {0};
        bool dac25 = false, out25 = false;
        for (int i = 0; i < nb; i++) {
            const int t = blocks[i].type;
            const int pin = block_gpio_pin(&blocks[i]);
            if (pin >= 0) {
                used[pin]++;
            }
            if (pin == 25) {
                if (t == LG_OUTPUT) {
                    out25 = true;
                } else if (t == LG_ANALOG_OUT || t == LG_ANALOG_RAW || t == LG_DAC8) {
                    dac25 = true;
                }
            }
        }
        for (int pin = 0; pin < 40; pin++) {
            if (used[pin] > 1) {
                char msg[96];
                int t = snprintf(msg, sizeof(msg), "пин GPIO%d используется %d блоками: №", pin, used[pin]);
                if (t < 0 || t >= (int)sizeof(msg)) {
                    t = (int)sizeof(msg) - 1;
                }
                int shown = 0;
                for (int i = 0; i < nb && t < (int)sizeof(msg) - 8; i++) {
                    if (block_gpio_pin(&blocks[i]) == pin) {
                        const int w = snprintf(msg + t, sizeof(msg) - (size_t)t, "%s%d",
                                               shown ? ", №" : "", i);
                        if (w > 0 && t + w < (int)sizeof(msg)) {
                            t += w;
                            shown++;
                        }
                    }
                }
                eventlog_add(EVT_ACTION, "логика", "проверка", msg, -1);
                ESP_LOGW(TAG, "%s", msg);
            }
        }
        if (dac25 && out25) {
            eventlog_add(EVT_ACTION, "логика", "проверка",
                         "цифровой выход и ЦАП на GPIO25 — работать не будет", -1);
            ESP_LOGW(TAG, "digital output and DAC share GPIO25");
        }
    }
    for (int i = 0; i < nw; i++) {
        if (wires[i].from_blk >= (uint8_t)nb || wires[i].to_blk >= (uint8_t)nb) {
            return ESP_ERR_INVALID_ARG;
        }
        if (wires[i].from_port >= (uint8_t)logic_block_outputs_of(&blocks[wires[i].from_blk])) {
            return ESP_ERR_INVALID_ARG;
        }
        if (wires[i].to_port >= (uint8_t)logic_block_inputs_of(&blocks[wires[i].to_blk])) {
            return ESP_ERR_INVALID_ARG;
        }
        /* В один вход можно подключить только один выход. */
        for (int j = 0; j < i; j++) {
            if (wires[j].to_blk == wires[i].to_blk && wires[j].to_port == wires[i].to_port) {
                return ESP_ERR_INVALID_ARG;
            }
        }
    }

    lock();
    release_pins();
    memset(s_b, 0, sizeof(s_b));
    memset(s_w, 0, sizeof(s_w));
    for (int i = 0; i < nb; i++) {
        s_b[i].blk = blocks[i];
        normalize_block_pulse(&s_b[i].blk);
    }
    for (int i = 0; i < nw; i++) {
        s_w[i] = wires[i];
    }
    s_nb = nb;
    s_nw = nw;
    s_running = running;
    /* Полный текст комментариев web_server передаст сразу после logic_save
     * через logic_comment_set_text(); пока берём legacy-префикс из s1..s4,
     * чтобы прямая загрузка backup не оставила текст старого комментария. */
    comment_rebuild_from_legacy_locked();
    /* Новая схема — состояния свежие: сбрасываем наблюдение и защиту от
     * частой записи; устаревший блоб persist перезапишется по тику. */
    memset(s_persist_obs, 0, sizeof(s_persist_obs));
    s_persist_dirty = false;
    s_persist_blocked = false;
    s_persist_chg_seen = false;
    s_persist_chg_us = esp_timer_get_time();
    s_cfg_dirty = false;
    memset(s_cfg_dirty_mask, 0, sizeof(s_cfg_dirty_mask));
    trace_alloc();   /* пересоздать буферы трассы под новую схему */
    configure_pins();
    if (dac_release_if_unneeded_locked()) {
        configure_pins();   /* вернуть GPIO25 цифровому OUTPUT, если он есть */
    } else {
        dac_ensure_locked();   /* создать DAC при появлении реального выхода */
    }
    const esp_err_t err = save_cfg();
    unlock();

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "saved %d blocks, %d wires (%s)", nb, nw, running ? "run" : "stop");
    } else {
        ESP_LOGW(TAG, "schema applied but not persisted (%d blocks, %d wires): %s",
                 nb, nw, esp_err_to_name(err));
    }
    return err;
}

esp_err_t logic_clear(void)
{
    lock();
    release_pins();
    if (s_dac) {
        dac_oneshot_del_channel(s_dac);
        s_dac = NULL;
    }
    trace_free();
    s_nb = 0;
    s_nw = 0;
    s_running = false;
    memset(s_b, 0, sizeof(s_b));
    memset(s_w, 0, sizeof(s_w));
    comment_free_all();
    memset(s_persist, 0, sizeof(s_persist));
    memset(s_persist_obs, 0, sizeof(s_persist_obs));
    s_persist_dirty = false;
    s_persist_blocked = false;
    s_persist_chg_seen = false;
    s_cfg_dirty = false;
    memset(s_cfg_dirty_mask, 0, sizeof(s_cfg_dirty_mask));
    esp_err_t err = ESP_OK;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        err = nvs_erase_all(h);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    unlock();
    ESP_LOGI(TAG, "logic cleared");
    return err;
}

void logic_set_running(bool on)
{
    lock();
      s_running = on;
      if (on) {
          for (int i = 0; i < s_nb; i++) {
              if (s_b[i].blk.type == LG_THERMO) {
                  s_b[i].thermo_valid = 0;
              }
          }
          configure_pins();
    } else {
        for (int i = 0; i < s_nb; i++) {
            s_b[i].rem_pending = 0;
            if (s_b[i].at_state == 1) {
                s_b[i].at_state = 3;
                s_b[i].at_fail = 5;   /* тест прерван остановкой программы */
                pid_autotune_reset_runtime(&s_b[i]);
            }
        }
          release_pins();   /* освободить выходные выводы для страницы GPIO */
          /* Термометр остаётся в режиме входа с подтяжкой, даже когда
           * программа остановлена: выбранный пин подготовлен к датчику. */
          for (int i = 0; i < s_nb; i++) {
              if (s_b[i].blk.type == LG_THERMO) {
                  configure_thermo_input(&s_b[i].blk);
              }
          }
          persist_save();   /* запомнить защёлки при остановке */
    }
    /* Пишем только флаг run. Несохранённые live-правки остаются в dirty-
     * очереди и будут записаны штатным save_live_batch() после паузы. */
    const esp_err_t err = save_run_flag(on);
    unlock();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "running flag not persisted: %s", esp_err_to_name(err));
    }
}

/* OTA: приостановить оценку/трассы/запись NVS, не меняя s_running и не трогая
 * выходы. После успешной прошивки плата перезагрузится с прежним running;
 * после ошибки вызвать logic_ota_pause(false). */
void logic_ota_pause(bool on)
{
    s_ota_paused = on;
    if (!on) {
        s_ota_idle = false;
    }
}

bool logic_ota_wait_idle(uint32_t timeout_ms)
{
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (!s_ota_idle && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return s_ota_idle;
}

/* Перезагрузка: все цифровые выходы, задействованные в программе, принудительно
 * прижимаем к GND (уровень 0 + pull-down). Аналоговые DAC-выходы — код 0.
 * Вызывается под lock() и только когда задача логики уже припаркована. */
static void reboot_outputs_low_locked(void)
{
    bool any_dac = false;
    for (int i = 0; i < s_nb; i++) {
        const logic_block_t *b = &s_b[i].blk;
        if (b->type == LG_OUTPUT && logic_pin_valid((int)b->a, true)) {
            const int pin = (int)b->a;
            if (pin == CFG_LED_GPIO) {
                led_set_base(false);
                continue;
            }
            gpio_config_t io = { 0 };
            io.pin_bit_mask = 1ULL << pin;
            io.mode = GPIO_MODE_INPUT_OUTPUT;
            io.pull_up_en = GPIO_PULLUP_DISABLE;
            io.pull_down_en = GPIO_PULLDOWN_ENABLE;
            io.intr_type = GPIO_INTR_DISABLE;
            gpio_config(&io);
            gpio_set_level((gpio_num_t)pin, 0);
        } else if (b->type == LG_ANALOG_OUT || b->type == LG_DAC8 ||
                   b->type == LG_ANALOG_RAW) {
            any_dac = true;
        }
    }
    if (any_dac && s_dac) {
        dac_oneshot_output_voltage(s_dac, 0);
    }
}

static void logic_resume_capture_locked(bool was_running)
{
    memset(&s_resume, 0, sizeof(s_resume));
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    for (int i = 0; i < s_nb; i++) {
        const bstate_t *b = &s_b[i];
        logic_resume_block_t *r = &s_resume.b[i];
        r->counter = b->counter;
        r->seq_phase = b->seq_phase;
        r->gen_phase = b->gen_phase;
        r->gen_count = b->gen_count;
        r->seq_running = b->seq_running;
        r->seq_step = b->seq_step;
        r->seq_dir = b->seq_dir;
        r->gen_running = b->gen_running;
        r->sr_q = b->sr_q;
        r->comp_state = b->comp_state;
        r->rem_state = b->rem_state;
        if (b->rem_until_ms > now_ms) {
            int64_t rem = b->rem_until_ms - now_ms;
            r->rem_ms = rem > 0xFFFFFFFFLL ? 0xFFFFFFFFu : (uint32_t)rem;
        }
        for (int p = 0; p < LG_MAX_IN; p++) {
            if (b->prev_in[p]) {
                r->prev_in |= (uint8_t)(1u << p);
            }
        }
        for (int p = 0; p < LG_MAX_OUT; p++) {
            if (b->out[p]) {
                r->out |= (uint16_t)(1u << p);
            }
        }
        if (b->blk.type == LG_SEQUENCER && b->seq_running) {
            ESP_LOGI(TAG, "resume capture: seq[%d] step=%u phase=%u dir=%u",
                     i, (unsigned)b->seq_step, (unsigned)b->seq_phase, (unsigned)b->seq_dir);
        }
    }
    s_resume.version = LOGIC_RESUME_VERSION;
    s_resume.nb = (uint16_t)s_nb;
    s_resume.gen = s_cfg_gen;
    s_resume.keep_state = 1;
    s_resume.was_running = was_running ? 1 : 0;
    s_resume.magic = LOGIC_RESUME_MAGIC;   /* последним: признак валидности */
}

static void logic_resume_restore_locked(void)
{
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    for (int i = 0; i < s_nb; i++) {
        bstate_t *b = &s_b[i];
        const logic_resume_block_t *r = &s_resume.b[i];
        b->counter = r->counter;
        b->seq_phase = r->seq_phase;
        b->gen_phase = r->gen_phase;
        b->gen_count = r->gen_count;
        b->seq_running = r->seq_running;
        b->seq_step = r->seq_step;
        b->seq_dir = r->seq_dir;
        b->gen_running = r->gen_running;
        b->sr_q = r->sr_q;
        b->comp_state = r->comp_state;
        b->rem_state = r->rem_state;
        b->rem_until_ms = r->rem_ms ? now_ms + (int64_t)r->rem_ms : 0;
        for (int p = 0; p < LG_MAX_IN; p++) {
            b->prev_in[p] = (r->prev_in & (1u << p)) ? 1 : 0;
        }
        for (int p = 0; p < LG_MAX_OUT; p++) {
            b->out[p] = (r->out & (1u << p)) ? 1 : 0;
        }
        if (b->blk.type == LG_SEQUENCER && b->seq_running) {
            ESP_LOGI(TAG, "resume restore: seq[%d] step=%u phase=%u dir=%u",
                     i, (unsigned)b->seq_step, (unsigned)b->seq_phase, (unsigned)b->seq_dir);
        }
    }
}

/* Вызывается из обработчика перезагрузки до esp_restart(). keep_state=true —
 * сохранить шаг/состояние в RTC и продолжить после загрузки; false — сбросить
 * снимок и запустить программу заново (если она была запущена). В обоих
 * случаях задача паркуется, выходы переводятся в 0/GND. */
esp_err_t logic_reboot_prepare(bool keep_state)
{
    logic_ota_pause(true);
    if (!logic_ota_wait_idle(500)) {
        ESP_LOGW(TAG, "reboot: logic task did not become idle");
    }
    lock();
    const bool was_running = s_running;
    if (keep_state) {
        logic_resume_capture_locked(was_running);
    } else {
        s_resume.magic = 0;   /* обычный старт с исходного шага */
    }
    s_running = false;
    reboot_outputs_low_locked();
    unlock();
    ESP_LOGI(TAG, "reboot prepare: keep_state=%d was_running=%d outputs=GND",
             keep_state ? 1 : 0, was_running ? 1 : 0);
    return ESP_OK;
}

bool logic_is_running(void)
{
    return s_running;
}

/* Нельзя уменьшать число входов/выходов блока, если к отключаемым портам
 * ещё подключены связи: иначе провода останутся в несуществующих портах. */
static bool logic_live_port_conflict(int index, const logic_block_t *next)
{
    const logic_block_t *cur = &s_b[index].blk;
    const int old_in = logic_block_inputs_of(cur);
    const int new_in = logic_block_inputs_of(next);
    const int old_out = logic_block_outputs_of(cur);
    const int new_out = logic_block_outputs_of(next);
    if (cur->type == LG_COUNTER) {
        const bool old_small = cur->a >= 1 && cur->a <= LG_COUNTER_OUT_MAX;
        const bool new_small = next->a >= 1 && next->a <= LG_COUNTER_OUT_MAX;
        if (old_small != new_small) {
            for (int i = 0; i < s_nw; i++) {
                if (s_w[i].from_blk == (uint8_t)index && s_w[i].from_port >= 1) {
                    return true;   /* у цифрового выхода меняется смысл; аналог порт 0 не меняется */
                }
            }
        }
    }
    if (new_in < old_in) {
        for (int i = 0; i < s_nw; i++) {
            if (s_w[i].to_blk == (uint8_t)index && s_w[i].to_port >= (uint8_t)new_in) {
                return true;
            }
        }
    }
    if (new_out < old_out) {
        for (int i = 0; i < s_nw; i++) {
            if (s_w[i].from_blk == (uint8_t)index && s_w[i].from_port >= (uint8_t)new_out) {
                return true;
            }
        }
    }
    return false;
}

esp_err_t logic_live_check(int index, const logic_block_t *blk)
{
    if (!blk) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    bool bad = (index < 0 || index >= s_nb) ||
               (blk->type != s_b[index].blk.type) ||
               (((s_b[index].blk.type == LG_INPUT || s_b[index].blk.type == LG_OUTPUT ||
                  s_b[index].blk.type == LG_ADC_IN || s_b[index].blk.type == LG_ANALOG_OUT ||
                  s_b[index].blk.type == LG_DAC8 || s_b[index].blk.type == LG_ANALOG_RAW) &&
                 blk->a != s_b[index].blk.a) ||
               (s_b[index].blk.type == LG_THERMO && blk->a != s_b[index].blk.a) ||
               (s_b[index].blk.type == LG_INPUT && blk->b != s_b[index].blk.b));
    if (!bad) {
        bad = logic_live_port_conflict(index, blk);
    }
    unlock();
    return bad ? ESP_ERR_INVALID_STATE : ESP_OK;
}

esp_err_t logic_live_update(int index, const logic_block_t *blk)
{
    if (!blk) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    if (index < 0 || index >= s_nb) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (logic_live_port_conflict(index, blk)) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    const logic_block_t *cur = &s_b[index].blk;
    if (blk->type != cur->type ||
        ((cur->type == LG_INPUT || cur->type == LG_OUTPUT || cur->type == LG_ADC_IN ||
          cur->type == LG_ANALOG_OUT || cur->type == LG_DAC8 ||
          cur->type == LG_ANALOG_RAW) && blk->a != cur->a) ||
        (cur->type == LG_THERMO && blk->a != cur->a) ||
        (cur->type == LG_INPUT && blk->b != cur->b)) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    /* Состояние блока (bstate_t) не трогаем: таймеры, ПИ, счётчики и защёлки
     * продолжают работать; меняется только конфигурация и NVS.
     * Запись в NVS отложена: логика сохранит блоки одним коммитом после
     * паузы (см. logic_task) — на каждое изменение поля flash не стираем. */
    logic_block_t next = *blk;
    normalize_block_pulse(&next);
    s_b[index].blk = next;
    s_cfg_dirty = true;
    s_cfg_dirty_us = esp_timer_get_time();
    s_cfg_dirty_mask[index >> 3] |= (uint8_t)(1u << (index & 7));
    unlock();
    return ESP_OK;
}

/* Комментарий не участвует в вычислениях, поэтому его можно добавлять и
 * удалять на работающей схеме. Остальные блоки/состояния (включая ПИ,
 * таймеры и трассы) сохраняем; при удалении сдвигаем индексы и провода. */
esp_err_t logic_live_comment_add(const logic_block_t *blk, const char *text)
{
    if (!blk || blk->type != LG_COMMENT) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    if (s_nb >= LOGIC_MAX_BLOCKS) {
        unlock();
        return ESP_ERR_NO_MEM;
    }
    const int idx = s_nb;
    memset(&s_b[idx], 0, sizeof(s_b[idx]));
    s_b[idx].blk = *blk;
    memset(&s_trace[idx], 0, sizeof(s_trace[idx]));
    memset(&s_persist[idx], 0, sizeof(s_persist[idx]));
    memset(&s_persist_obs[idx], 0, sizeof(s_persist_obs[idx]));
    char *ct = comment_alloc();
    if (!ct) {
        unlock();
        return ESP_ERR_NO_MEM;
    }
    if (text) {
        comment_copy_clamped(ct, text);
    } else {
        comment_from_legacy(blk, ct);
    }
    s_comment_text[idx] = ct;
    s_nb++;
    /* Структура изменилась — пишем цельный снимок и гасим старые per-block
     * live-обёртки (их поколение устареет после save_cfg). */
    s_cfg_dirty = false;
    memset(s_cfg_dirty_mask, 0, sizeof(s_cfg_dirty_mask));
    const esp_err_t err = save_cfg();
    unlock();
    return err;
}

esp_err_t logic_live_comment_delete(int index)
{
    lock();
    if (index < 0 || index >= s_nb || s_b[index].blk.type != LG_COMMENT) {
        unlock();
        return ESP_ERR_INVALID_ARG;
    }
    const int move = s_nb - index - 1;
    char *removed = s_comment_text[index];
    if (move > 0) {
        memmove(&s_b[index], &s_b[index + 1], (size_t)move * sizeof(s_b[0]));
        memmove(&s_trace[index], &s_trace[index + 1], (size_t)move * sizeof(s_trace[0]));
        memmove(&s_persist[index], &s_persist[index + 1], (size_t)move * sizeof(s_persist[0]));
        memmove(&s_persist_obs[index], &s_persist_obs[index + 1],
                (size_t)move * sizeof(s_persist_obs[0]));
        memmove(&s_comment_text[index], &s_comment_text[index + 1],
                (size_t)move * sizeof(s_comment_text[0]));
    }
    s_comment_text[s_nb - 1] = NULL;
    if (removed) {
        free(removed);
    }
    s_nb--;
    memset(&s_b[s_nb], 0, sizeof(s_b[s_nb]));
    memset(&s_trace[s_nb], 0, sizeof(s_trace[s_nb]));
    s_persist[s_nb] = 0;
    s_persist_obs[s_nb] = 0;
    /* Комментарии не имеют портов; на всякий случай убираем возможные
     * провода с этим индексом и перенумеровываем остальные. */
    int nw = 0;
    for (int i = 0; i < s_nw; i++) {
        logic_wire_t w = s_w[i];
        if (w.from_blk == index || w.to_blk == index) {
            continue;
        }
        if (w.from_blk > index) {
            w.from_blk--;
        }
        if (w.to_blk > index) {
            w.to_blk--;
        }
        s_w[nw++] = w;
    }
    s_nw = nw;
    s_cfg_dirty = false;
    memset(s_cfg_dirty_mask, 0, sizeof(s_cfg_dirty_mask));
    const esp_err_t err = save_cfg();
    unlock();
    return err;
}

int logic_comment_text_get(int index, char *dst, size_t cap)
{
    if (!dst || cap == 0) {
        return 0;
    }
    dst[0] = '\0';
    int ok = 0;
    lock();
    if (index >= 0 && index < s_nb && s_b[index].blk.type == LG_COMMENT &&
        s_comment_text[index]) {
        snprintf(dst, cap, "%s", s_comment_text[index]);
        ok = 1;
    }
    unlock();
    return ok;
}

/* Live-правка длинного текста комментария. Пишем cNNN сразу (вызывается
 * после паузы ввода ~0.3 с), чтобы текст не потерялся; остальные поля блока
 * идут обычной deferred live-записью. */
esp_err_t logic_comment_set_text(int index, const char *text)
{
    lock();
    if (index < 0 || index >= s_nb || s_b[index].blk.type != LG_COMMENT) {
        unlock();
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_comment_text[index]) {
        s_comment_text[index] = comment_alloc();
        if (!s_comment_text[index]) {
            unlock();
            return ESP_ERR_NO_MEM;
        }
    }
    char *dst = s_comment_text[index];
    if (strcmp(dst, text ? text : "") != 0) {
        comment_copy_clamped(dst, text ? text : "");
        char ck[16];
        comment_key(index, ck, sizeof(ck));
        nvs_handle_t h;
        esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_str(h, ck, dst);
            if (err == ESP_OK) {
                err = nvs_commit(h);
            }
            nvs_close(h);
        }
        unlock();
        return err;
    }
    unlock();
    return ESP_OK;
}

esp_err_t logic_autotune_start(int index)
{
    lock();
    if (index < 0 || index >= s_nb ||
        (s_b[index].blk.type != LG_PID && s_b[index].blk.type != LG_PID_A)) {
        unlock();
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_running) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    for (int i = 0; i < s_nb; i++) {
        if (s_b[i].at_state == 1) {
            unlock();
            return ESP_ERR_INVALID_STATE;   /* одновременно только один тест */
        }
    }
    bstate_t *b = &s_b[index];
    if (!b->in_wired[0]) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (b->in_wired[1] && !b->in[1]) {
        unlock();
        return ESP_ERR_INVALID_STATE;   /* Enable = 0 */
    }
    bool out_wired = false;
    for (int i = 0; i < s_nw; i++) {
        if (s_w[i].from_blk == (uint8_t)index && s_w[i].from_port == 0) {
            out_wired = true;
            break;
        }
    }
    if (!out_wired) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    b->at_state = 1;
    b->at_fail = 0;
    b->at_relay_high = 0;
    b->at_edges = 0;
    b->at_tu_ms_sum = 0;
    b->at_last_rise_ms = 0;
    b->at_start_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
    b->at_min_in = 2147483647;
    b->at_max_in = (-2147483647 - 1);
    pid_autotune_reset_runtime(b);
    unlock();
    return ESP_OK;
}

int logic_autotune_status(int index, int *state, int *fail)
{
    if (state) {
        *state = 0;
    }
    if (fail) {
        *fail = 0;
    }
    lock();
    int ok = 0;
    if (index >= 0 && index < s_nb) {
        if (state) {
            *state = (int)s_b[index].at_state;
        }
        if (fail) {
            *fail = (int)s_b[index].at_fail;
        }
        ok = 1;
    }
    unlock();
    return ok;
}

void logic_autotune_cancel(int index)
{
    lock();
    if (index >= 0 && index < s_nb) {
        if (s_b[index].at_state == 1) {
            s_b[index].at_state = 3;
            s_b[index].at_fail = 5;
            pid_autotune_reset_runtime(&s_b[index]);
        } else if (s_b[index].at_state == 2 || s_b[index].at_state == 3) {
            /* Явное подтверждение/очистка завершённого статуса. */
            s_b[index].at_state = 0;
            s_b[index].at_fail = 0;
        }
    }
    unlock();
}

esp_err_t logic_reset_state(void)
{
    lock();
    /* Состояние блоков (кроме конфигурации blk) — как при свежем старте;
     * программа при этом продолжает работать. */
    for (int i = 0; i < s_nb; i++) {
        logic_block_t keep = s_b[i].blk;
        memset(&s_b[i], 0, sizeof(s_b[i]));
        s_b[i].blk = keep;
    }
    /* Защёлки/пульты/календарь, хранимые в NVS, тоже в исходное. */
    memset(s_persist, 0, sizeof(s_persist));
    persist_save();
    s_persist_dirty = false;
    s_persist_blocked = false;
    s_persist_chg_seen = false;
    unlock();
    ESP_LOGI(TAG, "state reset (blocks=%d)", (int)s_nb);
    return ESP_OK;
}

esp_err_t logic_calibrate(int index, uint32_t measured_mv)
{
    if (index < 0 || index >= s_nb || measured_mv == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    const uint8_t btype = s_b[index].blk.type;
    if (btype == LG_ANALOG_OUT || btype == LG_ANALOG_RAW || btype == LG_DAC8) {
        /* Калибровка ЦАП: шкала = измеренное * 3300 / текущий выход.
     * Для «Дискр. в ЦАП 2 Бит» берём статический b (не зависит от входа/пуска);
         * для RAW/DAC8 — текущий выход (программа должна быть запущена). */
        uint32_t requested = s_b[index].out_mv[0];
        if (btype == LG_ANALOG_OUT) {
            requested = (uint32_t)s_b[index].blk.b;
        }
        if (requested == 0) {
            unlock();
            return ESP_ERR_INVALID_STATE;
        }
        /* Шкала = измеренное × текущая_шкала ÷ текущий выход. */
        const uint32_t full_current = (s_b[index].blk.e >= 500) ? (uint32_t)s_b[index].blk.e
                                                                 : CFG_DAC_FULLSCALE_MV;
        uint32_t fs = (uint32_t)((uint64_t)measured_mv * full_current / requested);
        if (fs < 500) {
            fs = 500;
        }
        if (fs > 10000) {
            fs = 10000;
        }
        s_b[index].blk.e = (int32_t)fs;
        const esp_err_t err = save_cfg();
        unlock();
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "DAC calib block %d: requested=%u measured=%u -> fullscale %u mV",
                     index, (unsigned)requested, (unsigned)measured_mv, (unsigned)fs);
        }
        return err;
    }
    if (btype != LG_ADC_IN) {
        unlock();
        return ESP_ERR_INVALID_ARG;
    }
    const int pin = (int)s_b[index].blk.a;
    if (pin == LG_PIN_VIRTUAL) {
        unlock();
        return ESP_ERR_INVALID_STATE;   /* у виртуального входа нет АЦП для калибровки */
    }
    const int raw = telemetry_adc1_mv(pin);
    if (raw <= 0) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    /* Калибруем по напряжению ДО делителя: измеренное значение — это
     * напряжение источника, поэтому сначала убираем коэффициент делителя. */
    uint32_t pre = (uint32_t)raw;
    if (s_b[index].blk.d & 1) {
        const uint32_t rtop = (uint32_t)s_b[index].blk.b > 0 ? (uint32_t)s_b[index].blk.b : 100000;
        const uint32_t rbot = (uint32_t)s_b[index].blk.c > 0 ? (uint32_t)s_b[index].blk.c : 100000;
        pre = (uint32_t)((uint64_t)pre * (rtop + rbot) / rbot);
    }
    uint32_t coeff = (uint32_t)((uint64_t)measured_mv * 1000 / pre);
    if (coeff < 100) {
        coeff = 100;
    }
    if (coeff > 10000) {
        coeff = 10000;
    }
    s_b[index].blk.e = (int32_t)coeff;
    const esp_err_t err = save_cfg();
    unlock();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "ADC calib block %d: raw=%d measured=%u -> coeff %u%%%",
                 index, raw, (unsigned)measured_mv, (unsigned)coeff);
    }
    return err;
}

/* Общая часть «Пульт»/«Пульт TG»: применить пришедшую команду action (0/1/2)
 * ко всем блокам указанного типа с такой же настройкой «Команда». */
static void remote_apply_behavior(int i, int64_t now_ms)
{
    const uint8_t behavior = s_b[i].blk.b;
    const uint32_t dur = (uint32_t)s_b[i].blk.c > 0 ? (uint32_t)s_b[i].blk.c : 200;
    if (behavior == LG_REM_SET) {
        s_b[i].rem_state = 1;
        s_b[i].rem_pending = 0;
    } else if (behavior == LG_REM_CLEAR) {
        s_b[i].rem_state = 0;
        s_b[i].rem_pending = 0;
    } else if (behavior == LG_REM_TOGGLE) {
        s_b[i].rem_state = (uint8_t)(s_b[i].rem_state ? 0 : 1);
        s_b[i].rem_pending = 0;
    } else {
        s_b[i].rem_until_ms = now_ms + dur;
        /* Пока логика работает, команда обязана попасть хотя бы в один тик
         * оценки — иначе короткий импульс (например, 15 мс) теряется при
         * загруженной задаче логики. На остановленной логике не копим. */
        s_b[i].rem_pending = s_running ? 1 : 0;
    }
}

/* Общая часть «Пульт»/«Пульт TG»: применить пришедшую команду action
 * (BT: 0..6, TG: 0..2; «свой текст» TG обрабатывается отдельно) ко всем
 * блокам указанного типа с такой же настройкой «Команда». */
static void remote_event_dispatch(uint8_t wanted_type, uint8_t action)
{
    if (action > 6) {
        return;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    lock();
    for (int i = 0; i < s_nb; i++) {
        if (s_b[i].blk.type == wanted_type && s_b[i].blk.a == action) {
            remote_apply_behavior(i, now_ms);
        }
    }
    unlock();
}

void logic_remote_event(uint8_t action)
{
    if (action > 6) {
        return;
    }
    const uint8_t head = s_bt_action_head;
    const bool was_empty = (head == s_bt_action_tail);
    const uint8_t next = (uint8_t)((head + 1) % LG_BT_ACTION_QUEUE_LEN);
    if (next == s_bt_action_tail) {
        return;   /* очередь переполнена — действие пропущено */
    }
    s_bt_action_q[head] = action;
    s_bt_action_head = next;
    if (was_empty && s_logic_task) {
        xTaskNotifyGive(s_logic_task);   /* применить не дожидаясь 5-мс такта */
    }
}

void logic_telegram_event(uint8_t action)
{
    remote_event_dispatch(LG_REMOTE_TG, action);
}

/* «Свой текст» в блоке «Пульт TG» (Команда=3): совпадение без учёта регистра.
 * Текст приходит уже нормализованным снизу, но нормализуем оба — на случай
 * вызова из другого места. Возвращает true, если хотя бы один блок сработал. */
bool logic_telegram_custom(const char *text)
{
    if (!text || !text[0]) {
        return false;
    }
    char low[96];
    tg_text_normalize(text, low, sizeof(low));
    if (!low[0]) {
        return false;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    bool hit = false;
    lock();
    for (int i = 0; i < s_nb; i++) {
        if (s_b[i].blk.type != LG_REMOTE_TG || s_b[i].blk.a != 3) {
            continue;
        }
        char own[96];
        tg_text_normalize(s_b[i].blk.str2, own, sizeof(own));
        if (own[0] && strcmp(own, low) == 0) {
            remote_apply_behavior(i, now_ms);
            hit = true;
        }
    }
    unlock();
    return hit;
}

/* Адрес отправителя из письма уже выделен из заголовка From. Пустой str1
 * («От кого» не заполнено) разрешает команду от любого отправителя;
 * заполненное поле требует точного совпадения адреса без учёта регистра. */
static bool email_sender_allowed(const logic_block_t *blk, const char *sender)
{
    if (!blk || !blk->str1[0]) {
        return true;
    }
    char rule[sizeof(blk->str1)];
    size_t n = strlen(blk->str1);
    if (n >= sizeof(rule)) n = sizeof(rule) - 1;
    size_t a = 0;
    while (n > 0 && (blk->str1[n - 1] == ' ' || blk->str1[n - 1] == '\t')) n--;
    while (a < n && (blk->str1[a] == ' ' || blk->str1[a] == '\t')) a++;
    const size_t len = n - a;
    memcpy(rule, blk->str1 + a, len);
    rule[len] = '\0';
    if (!rule[0]) {
        return true;
    }
    if (!sender || !sender[0]) {
        return false;
    }
    return strcasecmp(rule, sender) == 0;
}

bool logic_email_event(const char *sender, uint8_t action)
{
    if (action > 2) {
        return false;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    bool hit = false;
    lock();
    for (int i = 0; i < s_nb; i++) {
        if (s_b[i].blk.type == LG_REMOTE_EM && s_b[i].blk.a == action &&
            email_sender_allowed(&s_b[i].blk, sender)) {
            remote_apply_behavior(i, now_ms);
            hit = true;
        }
    }
    unlock();
    return hit;
}

bool logic_email_custom(const char *sender, const char *text)
{
    if (!text || !text[0]) {
        return false;
    }
    char low[96];
    tg_text_normalize(text, low, sizeof(low));
    if (!low[0]) {
        return false;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    bool hit = false;
    lock();
    for (int i = 0; i < s_nb; i++) {
        if (s_b[i].blk.type != LG_REMOTE_EM || s_b[i].blk.a != 3) {
            continue;
        }
        if (!email_sender_allowed(&s_b[i].blk, sender)) {
            continue;
        }
        char own[96];
        tg_text_normalize(s_b[i].blk.str2, own, sizeof(own));
        if (own[0] && strcmp(own, low) == 0) {
            remote_apply_behavior(i, now_ms);
            hit = true;
        }
    }
    unlock();
    return hit;
}

int logic_email_command_count(void)
{
    int n = 0;
    lock();
    for (int i = 0; i < s_nb; i++) {
        if (s_b[i].blk.type != LG_REMOTE_EM) {
            continue;
        }
        if (s_b[i].blk.a <= 2) {
            n += 2;   /* русский + английский алиас встроенной команды */
        } else if (s_b[i].blk.str2[0]) {
            n++;
        }
    }
    unlock();
    return n;
}

bool logic_email_command_get(int idx, char *out, size_t cap)
{
    if (!out || cap == 0 || idx < 0) {
        return false;
    }
    out[0] = '\0';
    int n = 0;
    bool found = false;
    lock();
    for (int i = 0; i < s_nb && !found; i++) {
        const logic_block_t *blk = &s_b[i].blk;
        if (blk->type != LG_REMOTE_EM) {
            continue;
        }
        if (blk->a <= 2) {
            static const char *const ru[3] = { "открыть", "закрыть", "стоп" };
            static const char *const en[3] = { "open", "close", "stop" };
            for (int k = 0; k < 2; k++) {
                if (n == idx) {
                    snprintf(out, cap, "%s", k ? en[blk->a] : ru[blk->a]);
                    found = true;
                    break;
                }
                n++;
            }
        } else if (blk->str2[0]) {
            if (n == idx) {
                snprintf(out, cap, "%s", blk->str2);
                found = true;
            }
            n++;
        }
    }
    unlock();
    return found;
}

void logic_sms_incoming(const char *from, const char *text)
{
    if (!from) {
        from = "";
    }
    if (!text) {
        text = "";
    }
    /* Фильтр текста — как у пультов TG/EML: без учёта регистра (UTF‑8
     * кириллица и ASCII), с обрезкой пробелов по краям. Раньше strstr()
     * требовал точного регистра: «Тест» не совпадал с настроенным «ТЕСТ». */
    char low[96];
    tg_text_normalize(text, low, sizeof(low));
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    lock();
    for (int i = 0; i < s_nb; i++) {
        if (s_b[i].blk.type != LG_SMS_IN) {
            continue;
        }
        const char *needle_num = s_b[i].blk.str1;   /* фильтр отправителя */
        const char *needle_txt = s_b[i].blk.str2;   /* фильтр текста */
        const bool num_ok = needle_num[0] == '\0' ||
            strstr(from, needle_num) || strstr(needle_num, from);
        char own[96];
        tg_text_normalize(needle_txt, own, sizeof(own));
        const bool txt_ok = own[0] == '\0' || strstr(low, own);
        if (num_ok && txt_ok) {
            s_b[i].rem_until_ms = now_ms + 500;
        }
    }
    unlock();
}

bool logic_call_incoming(const char *number, int *action, uint32_t *duration_s)
{
    if (!number) {
        number = "";
    }
    bool matched = false;
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    lock();
    /* Новый входящий звонок — принятые DTMF-коды начинаем с чистого листа. */
    s_call_dtmf[0] = '\0';
    for (int i = 0; i < s_nb; i++) {
        if (s_b[i].blk.type != LG_CALL_IN) {
            continue;
        }
        const char *needle = s_b[i].blk.str1;
        if (needle[0] == '\0' || strstr(number, needle) || strstr(needle, number)) {
            s_b[i].rem_until_ms = now_ms + 500;
            s_b[i].dtmf_until_ms = 0;
            matched = true;
            if (action) {
                *action = (int)s_b[i].blk.a;
            }
            if (duration_s) {
                *duration_s = (uint32_t)s_b[i].blk.b;
            }
        }
    }
    unlock();
    return matched;
}

/* Принят DTMF-код из линии (URC +DTMF): накапливаем коды текущего звонка и
 * сравниваем с ожидаемым кодом (str2) у блоков CALL_IN «принять». Совпадение —
 * по окончанию последовательности; при нём импульс 500 мс на выходе «код
 * совпал» (out[1]) и событие в журнал. */
void logic_dtmf_incoming(char digit)
{
    if (!(digit >= '0' && digit <= '9') && digit != '*' && digit != '#') {
        return;
    }
    lock();
    const size_t len = strlen(s_call_dtmf);
    if (len + 1 < sizeof(s_call_dtmf)) {
        s_call_dtmf[len] = digit;
        s_call_dtmf[len + 1] = '\0';
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    for (int i = 0; i < s_nb; i++) {
        if (s_b[i].blk.type != LG_CALL_IN || s_b[i].blk.a != LG_CALL_ANSWER) {
            continue;
        }
        const char *exp = s_b[i].blk.str2;
        const size_t el = strlen(exp);
        const size_t ll = strlen(s_call_dtmf);
        if (el == 0 || ll < el) {
            continue;
        }
        if (strcmp(s_call_dtmf + (ll - el), exp) == 0 &&
            s_b[i].dtmf_until_ms < now_ms + 100) {
            s_b[i].dtmf_until_ms = now_ms + 500;
            char msg[96];
            snprintf(msg, sizeof(msg), "блок №%d: DTMF «%.24s» совпал", i, exp);
            eventlog_add(EVT_ACTION, "логика", "DTMF", msg, 1);
        }
    }
    unlock();
}

int logic_dtmf_text(char *out, size_t cap)
{
    if (!out || cap == 0) {
        return 0;
    }
    lock();
    snprintf(out, cap, "%s", s_call_dtmf);
    const int n = (int)strlen(out);
    unlock();
    return n;
}

void logic_set_sms_sender(logic_sms_sender_t fn)
{
    lock();
    s_sms_sender = fn;
    unlock();
}

void logic_set_call_senders(logic_call_sender_t dial, logic_hangup_sender_t hangup)
{
    lock();
    s_call_sender = dial;
    s_hangup_sender = hangup;
    unlock();
}

void logic_set_notify_sender(logic_notify_sender_t fn)
{
    lock();
    s_notify_sender = fn;
    unlock();
}

void logic_notify_done(uint8_t idx, uint8_t result)
{
    if (idx >= LOGIC_MAX_BLOCKS) {
        return;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    lock();
    bstate_t *b = &s_b[idx];
    if (idx < s_nb && (b->blk.type == LG_TG_OUT || b->blk.type == LG_EML_OUT)) {
        if (result == 0) {
            b->ok_until_ms = now_ms + 500;
        } else if (result == 1) {
            b->err_until_ms = now_ms + 500;
        } else {
            b->nfn_until_ms = now_ms + 500;
        }
    }
    unlock();
}

int logic_thermo_list(uint8_t *indices, uint8_t *pins, int cap)
{
    if (!indices || !pins || cap <= 0) {
        return 0;
    }
    int n = 0;
    lock();
    for (int i = 0; i < s_nb && n < cap; i++) {
        if (s_b[i].blk.type == LG_THERMO && logic_thermo_pin_valid((int)s_b[i].blk.a)) {
            indices[n] = (uint8_t)i;
            pins[n] = (uint8_t)s_b[i].blk.a;
            n++;
        }
    }
    unlock();
    return n;
}

void logic_thermo_publish(int index, int16_t tenths, bool negative, bool valid)
{
    lock();
    if (index >= 0 && index < s_nb && s_b[index].blk.type == LG_THERMO) {
        bstate_t *b = &s_b[index];
        b->thermo_valid = valid ? 1 : 0;
        b->thermo_tenths = valid ? tenths : 0;
        b->thermo_negative = (valid && negative) ? 1 : 0;
    }
    unlock();
}

esp_err_t logic_snapshot(logic_block_t *blocks, logic_wire_t *wires, logic_live_t *live)
{
    if (!blocks || !wires || !live) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    live->running = s_running;
    live->block_count = s_nb;
    live->wire_count = s_nw;
    live->eval_us = s_eval_us;
    for (int i = 0; i < s_nb; i++) {
        blocks[i] = s_b[i].blk;
        for (int k = 0; k < LG_MAX_OUT; k++) {
            /* В остановленном состоянии живого сигнала нет: сбрасываем состояния, чтобы интерфейс
             * не продолжал показывать устаревшие красные/зелёные подсветки. */
            live->out[i][k] = s_running ? s_b[i].out[k] : 0;
            live->peaked[i][k] = s_running ? s_b[i].peaked[k] : 0;
            live->out_mv[i][k] = s_running ? s_b[i].out_mv[k] : 0;
            s_b[i].peaked[k] = 0;   /* чтение со сбросом */
        }
        for (int p = 0; p < LG_MAX_IN; p++) {
            live->in[i][p] = s_b[i].in[p];
        }
    }
    for (int i = 0; i < s_nw; i++) {
        wires[i] = s_w[i];
    }
    unlock();
    return ESP_OK;
}

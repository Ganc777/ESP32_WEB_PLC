//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// File    : modem_sim800.c
//--------------------------------------------------------------
// Драйвер SIM800L: одна задача владеет UART и выполняет очередь
// задач (питание, SMS, звонки, USSD, GPRS, HTTP), в простое опрашивает
// сигнал/регистрацию и публикует снимок состояния под мьютексом —
// долгие операции модема не блокируют веб-сервер.
//
// AT-слой намеренно минимален: читать строку, ловить OK/ERROR,
// держать сырой ответ в буфере; всё поверх (identity, SMS, UCS2) —
// обычная строковая обработка.
//
// Важно/ограничения:
//   - URC приходят вперемешку с ответом AT-команды — единый handle_urc().
//   - GPRS на 2G может упасть молча — живость bearer'а проверяем по
//     AT+SAPBR=2,1 (статус 1 + IP), период настраивается (по умолчанию 5 мин).
//     AT+CGACT? не годится: он не отражает SAPBR-bearer и всегда отдаёт 1,0.
//   - Бит заряда IP5306 залипает после отключения USB — дублируем детект
//     «модем не отвечает» (3 подряд без AT → перезапуск).
//   - Перезапуск после отключения USB: JOB_VBUS_RECOVER сбрасывает GPRS-состояние.
//==============================================================
#include "modem_sim800.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "time_sync.h"

/* Управление синим LED живёт в main.c; модем лишь просит мигание при звонке. */
void led_call_blink(bool on);

#include "app_config.h"
#include "cmux.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_attr.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_ppp.h"
#include "esp_timer.h"
#include "eventlog.h"
#include "logic_engine.h"
#include "settings.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "power_ip5306.h"

static const char *TAG = "modem";

static int64_t s_http_time_last_try;
static char s_http_time_last[64];
static int s_poll_fail;
static int64_t s_last_gprs_check;
static bool s_reg_ok;      /* регистрация в 2G была ОК в прошлой проверке */
static bool s_reg_lost;    /* регистрация терялась — для текста «восстановлена» */

/* PPPoS на CMUX DLCI2. */
static esp_netif_t *s_ppp_netif;
static bool s_ppp_link_started;
static int64_t s_ppp_started_us;
static char s_ppp_ifname[16];
static uint8_t s_ppp_auth_try;
static uint8_t s_ppp_auth_mode;
static bool s_wifi_dns_valid;
static esp_netif_dns_info_t s_wifi_dns_main;
static esp_netif_dns_info_t s_wifi_dns_bak;
static esp_netif_dns_info_t s_ppp_dns_main;
static esp_netif_dns_info_t s_ppp_dns_bak;
static bool s_ppp_route_on_ppp;   /* default netif сейчас PPP (Wi-Fi нет) */
static void ppp_link_stop(void);
static bool ppp_hangup_at(void);

const char *modem_http_time_last(void)
{
    return s_http_time_last;
}

#define MODEM_UART   ((uart_port_t)CFG_MODEM_UART)
#define MODEM_TX_PIN CFG_MODEM_TX_GPIO
#define MODEM_RX_PIN CFG_MODEM_RX_GPIO

#define AT_TIMEOUT_MS     5000
#define AT_BOOT_TIMEOUT   1500
#define JOB_QUEUE_LEN     4
#define TASK_STACK        8192

/* -------------------------------------------------------------- состояние */
static SemaphoreHandle_t s_lock;
/* Снимок состояния и AT-кольцо — ~13 КиБ долгоживущих данных: внутренняя DRAM
 * ESP32 нужна радио, поэтому оба лежат в PSRAM. */
EXT_RAM_BSS_ATTR static modem_info_t s_info;
static QueueHandle_t    s_queue;
static bool             s_uart_ready;
static bool             s_task_ready;
static uint32_t         s_baud = CFG_MODEM_BAUD;
static int              s_tx_pin = CFG_MODEM_TX_GPIO;
static int              s_rx_pin = CFG_MODEM_RX_GPIO;
/* Роли выводов: у клонов встречались перепутанные PWRKEY и RST, а включение
 * питания может быть активным высоким или низким уровнем. Поиск ниже находит
 * сочетание, которое реально запускает модуль, и запоминает его на сессию. */
static int              s_pwrkey_pin = CFG_MODEM_PWRKEY_GPIO;
/* Уровень, который НАЖИМАЕТ PWRKEY. Вход ключа SIM800 на этой плате
 * переключается через транзистор, поэтому «нажато» — это выдаваемый уровень,
 * не обязательно низкий: покой = !s_pwrkey_press. */
static int              s_pwrkey_press = 0;
static int              s_rst_pin = CFG_MODEM_RST_GPIO;
static int              s_rail_on = 1;      /* уровень, включающий питание модема */
/* Ставится запросом выключения/перезапуска: долгий поиск питания должен
 * прерваться сразу, чтобы задача в очереди (и кнопки страницы) его не ждали. */
static volatile bool    s_abort_hunt;
/* Оператор выключил модем из дашборда: автоповторы не должны включать его
 * обратно за его спиной. */
static volatile bool    s_user_off;
/* Ставится URC +CMTI, чтобы задача один раз перезагрузила список SMS. */
static volatile bool    s_sms_reload;
/* Наибольший индекс SMS, уже переданный в движок логики. */
static int              s_sms_seen_index;
/* Первое успешное чтение SIM после загрузки задаёт базу: SMS, лежащие в SIM,
 * не считаются новыми (не дают событий и не срабатывают блоки «СМС вход»). */
static bool             s_sms_baselined;
/* Когда блок логики CALL_IN отвечает, положить трубку по истечении этого момента (0 = никогда). */
static int64_t          s_call_hangup_at_us;
/* Распознавание DTMF (AT+DDET=1) включено — гасим, когда разговор закончился. */
static bool             s_ddet_on;
/* Последний исходящий завершился BUSY (собеседник отклонил / занято). */
static volatile bool    s_call_busy;
/* Итог последнего действия логики (отправка SMS / исходящий звонок): счётчик,
 * вид (1 = SMS, 2 = звонок) и успех. Движок ждёт, пока счётчик изменится. */
static volatile uint32_t s_act_seq;
static volatile uint8_t  s_act_kind;
static volatile bool     s_act_ok;
/* Проброс UART (ПК <-> модем) для официального прошивальщика SIM800. */
static volatile bool    s_passthrough;
/* RTC (переживает сброс): ставится на время обмена по AT, чтобы сброс
 * сторожевым таймером во время работы с модемом был виден после перезагрузки. */
RTC_NOINIT_ATTR static uint32_t s_at_mark;
RTC_NOINIT_ATTR static uint32_t s_at_magic;
#define AT_MARK_MAGIC 0x24681357u
/* Учёт отключения USB: ставится на спаде VBUS и через несколько секунд
 * проверяется ответом на "AT" — уцелевший после просадки модуль не трогаем,
 * потерявший VBAT — перезапускаем по питанию. */
static volatile bool s_vbus_lost;
static int64_t s_vbus_lost_us;

/* AT-кольцо: страница рисует последние строки обмена. */
EXT_RAM_BSS_ATTR static modem_at_line_t s_log[MODEM_AT_LOG];
static uint16_t        s_log_head;
static uint16_t        s_log_count;
static uint32_t        s_log_seq;

/* Принятые байты буферизуются один раз и выдаются по символу: вызов
 * uart_read_bytes() на каждый байт тратил бы больше времени в драйвере, чем
 * в AT-парсере. */
static uint8_t s_rx[256];
static size_t  s_rx_pos;
static size_t  s_rx_len;
/* uartBegin из Arduino ставит драйвер с очередью событий на 20 элементов;
 * сделано так же, потому что в IDF 5.x RX FIFO без неё работает чуть иначе. */
static QueueHandle_t s_uart_evt;

typedef enum {
    JOB_REFRESH = 0,
    JOB_POWER_ON,
    JOB_POWER_OFF,
    JOB_POWER_CYCLE,
    JOB_VBUS_RECOVER,
    JOB_SNIFF,
    JOB_VENDOR_BOOT,
    JOB_PROBE,
    JOB_PULSE,
    JOB_SETPIN,
    JOB_AT,
    JOB_RAW,
    JOB_RESET,
    JOB_SMS_LIST,
    JOB_SMS_SEND,
    JOB_SMS_READ,
    JOB_SMS_DELETE,
    JOB_CALL_DIAL,
    JOB_CALL_ANSWER,
    JOB_CALL_HANGUP,
    JOB_USSD,
    JOB_GPRS_UP,
    JOB_GPRS_DOWN,
    JOB_HTTP,
    JOB_HTTP_TIME,
} modem_job_kind_t;

typedef struct {
    modem_job_kind_t kind;
    int  index;
    int  value;
    int  ms;
    bool post;
    char number[24];
    char text[192];
    char url[128];
    char body[128];
    char apn[64];
    char user[32];
    char pass[32];
} modem_job_t;

static void modem_task(void *arg);

/* -------------------------------------------------------------- утилиты */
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

/* Итог действия логики (SMS/звонок) — движок ждёт изменения счётчика. */
static void act_result(uint8_t kind, bool ok)
{
    lock();
    s_act_kind = kind;
    s_act_ok = ok;
    s_act_seq++;
    unlock();
}

/* Превращает "8 (900) 123-45-67", "+7 900 123-45-67" или "79001234567"
 * в международную форму, которую SIM800 принимает в ATD/AT+CMGS: "+79001234567". */
static void normalize_phone(const char *in, char *out, size_t cap)
{
    size_t w = 0;
    for (const char *p = in; p && *p && w + 1 < cap; p++) {
        if (*p == '+' && w == 0) {
            out[w++] = '+';
            continue;
        }
        if (*p >= '0' && *p <= '9') {
            out[w++] = *p;
        }
    }
    out[w] = '\0';
    const size_t len = strlen(out);
    if (len == 11 && out[0] == '8') {
        out[0] = '7';
    }
    if (len == 11 && out[0] == '7') {
        memmove(out + 1, out, len + 1);
        out[0] = '+';
    }
}

static void copy_str(char *dst, size_t cap, const char *src){
    if (!dst || cap == 0) {
        return;
    }
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) {
        n = cap - 1;
    }
    if (n) {
        memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

static uint32_t uptime_s(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000LL);
}

/* Копирует не более max_bytes строки, не разрезая UTF-8-символ (фрагменты текста
 * SMS в журнале событий). */
static void utf8_excerpt(char *dst, size_t cap, const char *src, size_t max_bytes)
{
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        src = "";
    }
    size_t n = strlen(src);
    if (n > max_bytes) {
        n = max_bytes;
        while (n > 0 && (((unsigned char)src[n]) & 0xC0) == 0x80) {
            n--;
        }
    }
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static const char *state_text(modem_state_t st)
{
    switch (st) {
    case MODEM_OFF:      return "выключен";
    case MODEM_POWERING: return "включение";
    case MODEM_INIT:     return "инициализация";
    case MODEM_READY:    return "готов";
    case MODEM_NO_SIM:   return "нет SIM";
    case MODEM_NO_NET:   return "нет сети";
    case MODEM_ERROR:    return "ошибка";
    }
    return "—";
}

static void set_state(modem_state_t st)
{
    lock();
    s_info.state = st;
    copy_str(s_info.state_text, sizeof(s_info.state_text), state_text(st));
    unlock();
}

static void set_powered(bool on)
{
    lock();
    const bool was = s_info.powered;
    s_info.powered = on;
    if (on) {
        s_info.powered_at_s = uptime_s();
    }
    if (!on) {
        s_reg_ok = false;   /* после включения регистрация будет «найдена» заново */
    }
    unlock();
    if (was != on) {
        eventlog_add(on ? EVT_CONNECT : EVT_DISCONNECT, "модем", "питание",
                     on ? "питание включено" : "питание выключено", 0);
    }
}

static void bump_stat(int which)
{
    lock();
    if (which == 0) {
        s_info.cmds++;
    } else if (which == 1) {
        s_info.errors++;
    } else {
        s_info.timeouts++;
    }
    unlock();
}

/* ---------------------------------------------------------- журнал AT */
static void at_log(uint8_t dir, const char *line)
{
    if (!line) {
        return;
    }
    lock();
    modem_at_line_t *e = &s_log[s_log_head];
    e->dir = dir;
    time_state_t ts;
    time_get_state(&ts);
    time_t local = time(NULL) + (time_t)ts.tz_offset_min * 60;
    struct tm tm_local;
    gmtime_r(&local, &tm_local);
    uint32_t ms = (uint32_t)((esp_timer_get_time() / 1000LL) % 1000);
    snprintf(e->ts, sizeof(e->ts), "%02d:%02d:%02d.%03u",
             tm_local.tm_hour, tm_local.tm_min, tm_local.tm_sec, (unsigned)ms);
    copy_str(e->line, sizeof(e->line), line);
    s_log_head = (uint16_t)((s_log_head + 1) % MODEM_AT_LOG);
    if (s_log_count < MODEM_AT_LOG) {
        s_log_count++;
    }
    s_log_seq++;
    s_info.log_seq = s_log_seq;
    unlock();
}

/* ------------------------------------------------------------------- UART */
static int rx_char(uint32_t timeout_ms)
{
    if (s_rx_pos < s_rx_len) {
        return s_rx[s_rx_pos++];
    }
    s_rx_pos = 0;
    s_rx_len = 0;
    if (!s_uart_ready) {
        return -1;
    }
    const TickType_t ticks = timeout_ms ? pdMS_TO_TICKS(timeout_ms) : 0;
    int n;
    if (cmux_is_active()) {
        n = (int)cmux_at_read(s_rx, sizeof(s_rx), timeout_ms);
    } else {
        n = uart_read_bytes(MODEM_UART, s_rx, sizeof(s_rx), ticks);
    }
    if (n <= 0) {
        return -1;
    }
    s_rx_len = (size_t)n;
    s_rx_pos = 1;
    return s_rx[0];
}

/* Читает одну строку без CR/LF и окружающих пробелов. Возвращает длину,
 * 0 для пустой строки ("\r\n" — модем шлёт такие между полями) или -1
 * только при настоящем таймауте. Прежний код возвращал -1 в ОБОИХ случаях,
 * поэтому первая пустая строка ответа ("\r\nOK\r\n" при выключенном эхе)
 * выглядела как таймаут и любой обмен срывался. */
static int rx_line(char *out, size_t cap, uint32_t timeout_ms)
{
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    size_t n = 0;
    bool nl = false;
    if (cap == 0) {
        return -1;
    }
    out[0] = '\0';
    for (;;) {
        if (esp_timer_get_time() >= deadline) {
            break;
        }
        const int c = rx_char(50);
        if (c < 0) {
            continue;
        }
        if (c == '\n') {
            nl = true;
            break;
        }
        if (n + 1 < cap) {
            out[n++] = (char)c;
        }
    }
    out[n] = '\0';
    /* Ведущие пробелы появляются после приглашения "> " и после некоторых
     * ответов +CUSD; завершающие CR/пробел модем добавляет перед LF. */
    size_t start = 0;
    while (start < n && (out[start] == ' ' || out[start] == '\t')) {
        start++;
    }
    while (n > start && (out[n - 1] == '\r' || out[n - 1] == ' ' || out[n - 1] == '\t')) {
        n--;
    }
    if (start) {
        memmove(out, out + start, n - start);
        n -= start;
    }
    out[n] = '\0';
    if (!nl && n == 0) {
        return -1;   /* таймаут до первого байта */
    }
    return (int)n;   /* 0 = пустая строка */
}

/* Читает ровно len байт; используется для тел HTTP, которые не построены по строкам. */
static int rx_exact(uint8_t *out, size_t len, uint32_t timeout_ms)
{
    size_t got = 0;
    while (got < len) {
        if (s_rx_pos < s_rx_len) {
            const size_t take = s_rx_len - s_rx_pos;
            const size_t want = len - got;
            const size_t n = take < want ? take : want;
            memcpy(out + got, s_rx + s_rx_pos, n);
            s_rx_pos += n;
            got += n;
            continue;
        }
        s_rx_pos = s_rx_len = 0;
        if (!s_uart_ready) {
            break;
        }
        const int n = cmux_is_active()
            ? (int)cmux_at_read(out + got, len - got, timeout_ms)
            : uart_read_bytes(MODEM_UART, out + got, (uint32_t)(len - got),
                              pdMS_TO_TICKS(timeout_ms));
        if (n <= 0) {
            break;
        }
        got += (size_t)n;
    }
    return (int)got;
}

static void rx_drop(void)
{
    s_rx_pos = s_rx_len = 0;
    if (s_uart_ready) {
        if (cmux_is_active()) {
            cmux_at_flush();
            return;
        }
        uart_flush_input(MODEM_UART);
    }
}

static void at_write(const char *s)
{
    if (!s_uart_ready) {
        return;
    }
    if (cmux_is_active()) {
        cmux_at_write((const uint8_t *)s, strlen(s));
        return;
    }
    uart_write_bytes(MODEM_UART, s, strlen(s));
}

/* Binary writes for SMS payload / Ctrl-Z and other non-string AT data. */
static void modem_uart_write_raw(const uint8_t *data, size_t len)
{
    if (!s_uart_ready || !data || len == 0) {
        return;
    }
    if (cmux_is_active()) {
        cmux_at_write(data, len);
    } else {
        uart_write_bytes(MODEM_UART, data, len);
    }
}

/* Ждёт приглашение "> " от AT+CMGS / AT+HTTPDATA (после него нет перевода строки). */
static bool at_wait_prompt(uint32_t timeout_ms)
{
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    char seen[48];
    size_t s = 0;
    while (esp_timer_get_time() < deadline) {
        const int c = rx_char(20);
        if (c == '>') {
            return true;
        }
        if (c > 0 && c != '\r' && c != '\n' && s + 1 < sizeof(seen)) {
            seen[s++] = (char)c;
        }
    }
    seen[s] = '\0';
    ESP_LOGW(TAG, "no prompt from modem%s%s", s ? ": " : "", seen);
    return false;
}

/* Ждёт просто OK, не отправляя команду (после передачи данных). */
static bool at_wait_ok(uint32_t timeout_ms)
{
    char line[96];
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (esp_timer_get_time() < deadline) {
        const int n = rx_line(line, sizeof(line), 1000);
        if (n <= 0) {
            continue;
        }
        at_log(1, line);
        if (strcmp(line, "OK") == 0) {
            return true;
        }
        if (strcmp(line, "ERROR") == 0 || strncmp(line, "+CME ERROR", 10) == 0) {
            return false;
        }
    }
    return false;
}

static void append_line(char *dst, size_t cap, const char *line)
{
    if (!dst || cap < 2) {
        return;
    }
    size_t used = strlen(dst);
    if (used && used + 1 < cap) {
        dst[used++] = '\n';
        dst[used] = '\0';
    }
    size_t room = cap - used - 1;
    size_t len = strlen(line);
    if (len > room) {
        len = room;
    }
    if (len) {
        memcpy(dst + used, line, len);
        used += len;
        dst[used] = '\0';
    }
}

/* Предварительные объявления (определены ниже): они нужны обработке URC. */
static int  split_fields(const char *line, char fields[][64], int max);
static void call_set(modem_call_state_t st, const char *text, const char *number);
static void ussd_parse(const char *urc);

/* Непрошеные ответы (URC) могут приходить вперемешку с ответом на выполняемую
 * AT-команду (RING / +CLIP приезжают вместе с ответом на AT+CSQ). Обрабатываем
 * их здесь, чтобы звонок или SMS замечались независимо от того, кто прочитал строку. */
static void creg_update(const char *resp, bool gprs);

static void handle_urc(const char *line)
{
    if (!line) {
        return;
    }
    if (strncmp(line, "+CMTI:", 6) == 0) {
        lock();
        s_info.sms_unread++;
        s_info.sms_state = MODEM_SMS_IDLE;
        copy_str(s_info.sms_state_text, sizeof(s_info.sms_state_text), "пришло новое SMS");
        unlock();
        s_sms_reload = true;
    } else if (strcmp(line, "RING") == 0) {
        call_set(MODEM_CALL_INCOMING, "входящий", NULL);
    } else if (strncmp(line, "+CLIP:", 6) == 0) {
        char num[24];
        char fields[4][64];
        const char *clip = line + 6;
        while (*clip == ' ') {
            clip++;
        }
        if (split_fields(clip, fields, 4) >= 1) {
            copy_str(num, sizeof(num), fields[0]);
            call_set(MODEM_CALL_INCOMING, "входящий", num);
        }
    } else if (strncmp(line, "+DTMF:", 6) == 0) {
        const char *p = line + 6;
        while (*p == ' ') {
            p++;
        }
        if (*p) {
            logic_dtmf_incoming(*p);
        }
    } else if (strcmp(line, "BUSY") == 0) {
        s_call_busy = true;
        call_set(MODEM_CALL_ENDED, "отклонён", NULL);
    } else if (strcmp(line, "NO CARRIER") == 0) {
        call_set(MODEM_CALL_ENDED, "завершён", NULL);
    } else if (strncmp(line, "+CUSD:", 6) == 0) {
        if (s_info.ussd_state == MODEM_USSD_PENDING) {
            ussd_parse(line);
        }
    } else if (strncmp(line, "+CREG:", 6) == 0) {
        /* URC регистрации: держим состояние свежим, даже если опросный ответ
         * сдвинут медленным модемом. */
        creg_update(line, false);
    } else if (strncmp(line, "+CGREG:", 7) == 0) {
        creg_update(line, true);
    }
}

/* Возвращает 0 = OK, 1 = ERROR, 2 = +CME/+CMS ERROR, -1 = таймаут. */
static int at_cmd_raw(const char *cmd, char *resp, size_t cap, uint32_t timeout_ms)
{
    if (!s_uart_ready) {
        return -1;
    }
    at_log(0, cmd);
    if (resp && cap) {
        resp[0] = '\0';
    }
    at_write(cmd);
    at_write("\r\n");

    const int64_t t0 = esp_timer_get_time();
    const int64_t deadline = t0 + (int64_t)timeout_ms * 1000;
    /* Достаточно для полного тела UCS2 SMS (70 символов = 280 hex-цифр);
     * буфер на 160 обрезал hex до нечётной длины, и страница показывала сырые коды. */
    char line[512];
    for (;;) {
        const int64_t left_us = deadline - esp_timer_get_time();
        if (left_us <= 0) {
            bump_stat(2);
            /* Поздний ответ иначе съела бы следующая команда и каждый ответ
             * смещался бы на один. Сбрасываем остаток. */
            vTaskDelay(pdMS_TO_TICKS(50));
            rx_drop();
            return -1;
        }
        const int n = rx_line(line, sizeof(line), (uint32_t)(left_us / 1000));
        if (n < 0) {
            bump_stat(2);
            vTaskDelay(pdMS_TO_TICKS(50));
            rx_drop();
            return -1;
        }
        if (n == 0) {
            continue;
        }
        /* Первый "AT" после сброса может прийти в виде эха. */
        if (strcmp(line, cmd) == 0) {
            continue;
        }
        at_log(1, line);
        handle_urc(line);
        append_line(resp, cap, line);
        if (strcmp(line, "OK") == 0) {
            bump_stat(0);
            return 0;
        }
        if (strcmp(line, "ERROR") == 0) {
            bump_stat(1);
            return 1;
        }
        if (strncmp(line, "+CME ERROR", 10) == 0 || strncmp(line, "+CMS ERROR", 10) == 0) {
            bump_stat(1);
            return 2;
        }
    }
}

/* Запоминает последний обмен для страницы: AT-консоль раньше показывала
 * последнюю строку кольцевого буфера вместо реального ответа, что скрывало таймауты. */
static int at_cmd(const char *cmd, char *resp, size_t cap, uint32_t timeout_ms)
{
    EXT_RAM_BSS_ATTR static char local[256];
    char *out = resp ? resp : local;
    const size_t out_cap = resp ? cap : sizeof(local);
    const int64_t t0 = esp_timer_get_time();
    s_at_mark = 1;
    const int rc = at_cmd_raw(cmd, out, out_cap, timeout_ms);
    s_at_mark = 0;
    const uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    lock();
    copy_str(s_info.at_cmd, sizeof(s_info.at_cmd), cmd);
    copy_str(s_info.at_resp, sizeof(s_info.at_resp), out);
    s_info.at_ok = (rc == 0);
    s_info.at_ms = ms;
    unlock();
    return rc;
}

static bool at_ok(const char *cmd, uint32_t timeout_ms)
{
    char resp[96];
    return at_cmd(cmd, resp, sizeof(resp), timeout_ms) == 0;
}

/* ---- CMUX activation -----------------------------------------------------
 * Called once after a successful raw-AT handshake (before any further AT use).
 * Sends AT+CMUX=0, then opens DLCI0 (control), DLCI1 (AT) and DLCI2 (PPP).
 * From this point all AT traffic is routed through cmux_at_read/write().
 */
static bool modem_cmux_enter(void)
{
    if (cmux_is_active()) {
        return true;
    }
    if (!s_uart_ready) {
        return false;
    }
    char resp[64];
    const int rc = at_cmd("AT+CMUX=0", resp, sizeof(resp), 3000);
    if (rc != 0) {
        ESP_LOGE(TAG, "CMUX: AT+CMUX=0 failed rc=%d resp=%s", rc, resp);
        return false;
    }
    uart_flush_input(MODEM_UART);
    cmux_activate();
    if (!cmux_open(0, 1500) || !cmux_open(1, 1500) || !cmux_open(2, 1500)) {
        ESP_LOGE(TAG, "CMUX: channel open failed (DLCI0/1/2)");
        cmux_stop();
        return false;
    }
    ESP_LOGI(TAG, "CMUX active: DLCI1=AT, DLCI2=PPP");
    return true;
}

/* Ждёт непрошеную строку с заданным префиксом (URC). */
static bool at_wait_urc(const char *prefix, char *out, size_t cap, uint32_t timeout_ms)
{
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    char line[160];
    for (;;) {
        const int64_t left_us = deadline - esp_timer_get_time();
        if (left_us <= 0) {
            bump_stat(2);
            return false;
        }
        const int n = rx_line(line, sizeof(line), (uint32_t)(left_us / 1000));
        if (n <= 0) {
            continue;
        }
        at_log(1, line);
        if (strncmp(line, prefix, strlen(prefix)) == 0) {
            copy_str(out, cap, line);
            return true;
        }
    }
}

/* ------------------------------------------------------- поиск по ответу */
/* Находит первую строку, начинающуюся с `prefix`, и копирует остаток её
 * (после префикса, пробелов и одного двоеточия) в out. */
static bool resp_line(const char *resp, const char *prefix, char *out, size_t cap)
{
    if (!resp || !prefix || !out || cap == 0) {
        return false;
    }
    const size_t plen = strlen(prefix);
    const char *p = resp;
    while (p && *p) {
        const char *e = strchr(p, '\n');
        const size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len >= plen && strncmp(p, prefix, plen) == 0) {
            size_t i = plen;
            while (i < len && (p[i] == ' ' || p[i] == ':')) {
                i++;
            }
            size_t n = len - i;
            if (n >= cap) {
                n = cap - 1;
            }
            memcpy(out, p + i, n);
            out[n] = '\0';
            return true;
        }
        p = e ? e + 1 : NULL;
    }
    out[0] = '\0';
    return false;
}

static bool resp_int(const char *resp, const char *prefix, int *out)
{
    char tmp[48];
    if (!resp_line(resp, prefix, tmp, sizeof(tmp))) {
        return false;
    }
    *out = atoi(tmp);
    return true;
}

/* Некоторые прошивки SIM800 отвечают голым числом в отдельной строке вместо
 * "TAG: value" (IMEI, ICCID). */
static bool resp_digits(const char *resp, size_t min_len, char *out, size_t cap)
{
    const char *p = resp;
    while (p && *p) {
        const char *e = strchr(p, '\n');
        const size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len >= min_len && len + 1 < cap && strspn(p, "0123456789") == len) {
            memcpy(out, p, len);
            out[len] = '\0';
            return true;
        }
        p = e ? e + 1 : NULL;
    }
    out[0] = '\0';
    return false;
}

/* Делит строку по запятым вне кавычек; кавычки отбрасываются.
 * Используется для заголовков +CMGL / +CMGR и ответов +CUSD. */
static int split_fields(const char *line, char fields[][64], int max)
{
    int n = 0;
    const char *p = line;
    while (n < max && *p) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        char *dst = fields[n];
        size_t o = 0;
        if (*p == '"') {
            p++;
            while (*p && *p != '"' && o + 1 < 64) {
                dst[o++] = *p++;
            }
            if (*p == '"') {
                p++;
            }
        } else {
            while (*p && *p != ',' && o + 1 < 64) {
                dst[o++] = *p++;
            }
        }
        while (o > 0 && (dst[o - 1] == ' ' || dst[o - 1] == '\r')) {
            o--;
        }
        dst[o] = '\0';
        n++;
        if (*p != ',') {
            break;
        }
        p++;
    }
    return n;
}

/* ------------------------------------------------------------- UCS2/UTF8 */
static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool is_hex_string(const char *s)
{
    if (!s || !*s || (strlen(s) % 4) != 0) {
        return false;
    }
    for (const char *p = s; *p; p++) {
        if (hex_nibble(*p) < 0) {
            return false;
        }
    }
    return true;
}

/* UTF-16BE hex ("041F0440...") -> UTF-8. Кириллические SMS и ответы USSD
 * приходят в этой форме, когда модем использует кодировку UCS2. */
static int ucs2_hex_to_utf8(const char *hex, char *out, size_t cap)
{
    size_t o = 0;
    const size_t len = strlen(hex);
    out[0] = '\0';
    for (size_t i = 0; i + 3 < len; i += 4) {
        uint32_t cp = (uint32_t)((hex_nibble(hex[i]) << 12) | (hex_nibble(hex[i + 1]) << 8) |
                                 (hex_nibble(hex[i + 2]) << 4) | hex_nibble(hex[i + 3]));
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 7 < len) {
            const uint32_t lo = (uint32_t)((hex_nibble(hex[i + 4]) << 12) | (hex_nibble(hex[i + 5]) << 8) |
                                           (hex_nibble(hex[i + 6]) << 4) | hex_nibble(hex[i + 7]));
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                i += 4;
            }
        }
        if (o + 5 >= cap) {
            break;
        }
        if (cp < 0x80) {
            out[o++] = (char)cp;
        } else if (cp < 0x800) {
            out[o++] = (char)(0xC0 | (cp >> 6));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out[o++] = (char)(0xE0 | (cp >> 12));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else {
            out[o++] = (char)(0xF0 | (cp >> 18));
            out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    out[o] = '\0';
    return (int)o;
}

/* UTF-8 -> UTF-16BE hex, для отправки кириллицы в текстовом режиме UCS2. */
static void utf8_to_ucs2_hex(const char *src, char *out, size_t cap)
{
    size_t o = 0;
    out[0] = '\0';
    const uint8_t *p = (const uint8_t *)src;
    while (*p) {
        uint32_t cp = *p++;
        if (cp >= 0xF0 && p[0]) {
            cp = ((cp & 0x07) << 18) | ((p[0] & 0x3F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            p += 3;
        } else if (cp >= 0xE0 && p[0]) {
            cp = ((cp & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F);
            p += 2;
        } else if (cp >= 0xC0 && p[0]) {
            cp = ((cp & 0x1F) << 6) | (p[0] & 0x3F);
            p += 1;
        }
        if (o + 9 >= cap) {
            break;
        }
        if (cp > 0xFFFF) {
            const uint32_t v = cp - 0x10000u;
            const uint32_t hi = 0xD800u + (v >> 10);
            const uint32_t lo = 0xDC00u + (v & 0x3FF);
            o += (size_t)snprintf(out + o, cap - o, "%04X%04X", (unsigned)hi, (unsigned)lo);
        } else {
            o += (size_t)snprintf(out + o, cap - o, "%04X", (unsigned)cp);
        }
    }
}

/* Тело сообщения — либо обычный текст, либо hex-дамп UCS2. */
static void decode_body(const char *src, char *out, size_t cap)
{
    if (is_hex_string(src)) {
        ucs2_hex_to_utf8(src, out, cap);
        return;
    }
    copy_str(out, cap, src);
}

/* --------------------------------------------------------- разбор SMS */
static void sms_store(int index, const char *stat, const char *from, const char *ts, const char *text)
{
    lock();
    if (s_info.sms_count >= MODEM_SMS_MAX) {
        unlock();
        return;
    }
    modem_sms_item_t *it = &s_info.sms[s_info.sms_count++];
    it->index = index;
    copy_str(it->status, sizeof(it->status), stat);
    copy_str(it->from, sizeof(it->from), from);
    copy_str(it->ts, sizeof(it->ts), ts);
    decode_body(text, it->text, sizeof(it->text));
    if (strcasestr(stat, "UNREAD")) {
        s_info.sms_unread++;
    }
    unlock();
}

/* Разбирает ответ AT+CMGL="ALL" (или AT+CMGR для одного сообщения). */
static int sms_parse(const char *resp)
{
    lock();
    s_info.sms_count = 0;
    s_info.sms_unread = 0;
    unlock();

    const char *p = resp;
    while (p && *p) {
        const char *e = strchr(p, '\n');
        const size_t len = e ? (size_t)(e - p) : strlen(p);
        char line[192];
        const size_t n = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
        memcpy(line, p, n);
        line[n] = '\0';
        p = e ? e + 1 : NULL;

        if (strncmp(line, "+CMGL:", 6) != 0 && strncmp(line, "+CMGR:", 6) != 0) {
            continue;
        }

        /* +CMGL: 1,"REC UNREAD","+7900…",,"24/12/02,15:03:11" */
        char fields[8][64];
        const int nf = split_fields(line, fields, 8);
        if (nf < 3) {
            continue;
        }
        char idxbuf[16];
        const char *sp = strchr(line, ':');
        copy_str(idxbuf, sizeof(idxbuf), sp ? sp + 1 : "0");
        const int index = atoi(idxbuf);
        const char *stat = fields[1];
        const char *from = nf > 2 ? fields[2] : "";
        const char *ts = nf > 4 ? fields[4] : (nf > 3 ? fields[3] : "");

        /* Тело — следующая строка ответа. UCS2 SMS — до 70 символов
         * = 280 hex-цифр; обрезка до нечётной длины ломает определение hex
         * ниже, и страница показывала бы сырые коды. */
        char body[640] = {0};
        if (p) {
            const char *be = strchr(p, '\n');
            const size_t blen = be ? (size_t)(be - p) : strlen(p);
            const size_t bn = blen < sizeof(body) - 1 ? blen : sizeof(body) - 1;
            memcpy(body, p, bn);
            body[bn] = '\0';
            p = be ? be + 1 : NULL;
        }
        sms_store(index, stat, from, ts, body);
    }

    lock();
    s_info.sms_state = MODEM_SMS_LOADED;
    copy_str(s_info.sms_state_text, sizeof(s_info.sms_state_text), "список загружен");
    const int loaded = s_info.sms_count;
    unlock();
    return loaded;
}

/* ------------------------------------------------------ управление питанием */
static void uart_apply_pins(int tx, int rx);
/* Питание T-Call V1.4 (схема LilyGO, hardware design SIM800):
 *   GPIO23 = EN регулятора модема 4.4 В, **HIGH = питание включено**;
 *   GPIO4  = PWRKEY, активный низкий: низ >1 с переключает модуль вкл/выкл;
 *   GPIO5  = RST, активный низкий; на части плат V1.4 R114 не установлен,
 *            поэтому RST не может быть единственным способом разбудить модуль;
 *   GPIO32 = DTR, LOW держит модуль активным (HIGH паркует его в сон).
 * Все четыре задаются явно: висящие в воздухе выводы оставляли питание
 * выключенным, а модуль — без импульса PWRKEY, что и есть «модем не отвечает». */
static void gpio_output(int pin, int level)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << pin),
        /* INPUT_OUTPUT, а не простой OUTPUT: входной буфер у обычного выхода
         * отключён и gpio_get_level() всегда возвращает 0, так что ни дашборд,
         * ни этот драйвер не увидели бы, реально ли линия в высоком уровне. */
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(pin, level);
}

static void gpio_init(void)
{
    s_pwrkey_pin = CFG_MODEM_PWRKEY_GPIO;
    s_rst_pin = CFG_MODEM_RST_GPIO;
    gpio_output(CFG_MODEM_POWER_GPIO, 1);   /* питание модема включено */
    gpio_output(CFG_MODEM_RST_GPIO, 1);     /* не в сбросе */
    gpio_output(CFG_MODEM_PWRKEY_GPIO, !s_pwrkey_press);  /* PWRKEY в покое */
    /* DTR должен оставаться ВХОДОМ, точно как в собственном примере LilyGO
     * Arduino_TinyGSM: если управлять GPIO32 (вход сдвига Q6), SIM800 уходит
     * в сон и его UART замолкает, хотя NETLIGHT продолжает мигать. Вендорский
     * скетч этот вывод не трогает, и модуль отвечает на AT на 115200. */
    gpio_config_t dtr = {
        .pin_bit_mask = 1ULL << CFG_MODEM_DTR_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&dtr);
    ESP_LOGI(TAG, "power: POWER(%d)=1 PWRKEY(%d)=%d (idle) RST(%d)=1 DTR(%d)=input",
             CFG_MODEM_POWER_GPIO, CFG_MODEM_PWRKEY_GPIO, !s_pwrkey_press,
             CFG_MODEM_RST_GPIO, CFG_MODEM_DTR_GPIO);
}

/* Включение питания может быть активным высоким (схема LilyGO: EN регулятора
 * 4.4 В) или активным низким у клона; s_rail_on хранит полярность, которая
 * реально включила модуль. */
static void modem_rail(bool on)
{
    gpio_set_level(CFG_MODEM_POWER_GPIO, on ? s_rail_on : !s_rail_on);
}

/* Уровень на линии TXD модуля при отпущенной подтяжке ESP32: высокий = линию
 * ведёт модуль (он включён и жив), низкий = её никто не ведёт. */
static int rx_float_level(void)
{
    gpio_set_pull_mode(CFG_MODEM_RX_GPIO, GPIO_FLOATING);
    vTaskDelay(pdMS_TO_TICKS(30));
    const int lvl = gpio_get_level(CFG_MODEM_RX_GPIO);
    gpio_set_pull_mode(CFG_MODEM_RX_GPIO, GPIO_PULLUP_ONLY);
    return lvl;
}

/* Быстрая проверка AT на заведомо рабочей паре/скорости: нужна, чтобы понять,
 * из-за управляющей линии (DTR) или из-за питания модуль молчит. */
static bool modem_quick_ping(void)
{
    uart_apply_pins(CFG_MODEM_TX_GPIO, CFG_MODEM_RX_GPIO);
    if (uart_set_baudrate(MODEM_UART, CFG_MODEM_BAUD) != ESP_OK) {
        return false;
    }
    s_baud = CFG_MODEM_BAUD;
    rx_drop();
    for (int t = 0; t < 3; t++) {
        if (at_ok("AT", 1500)) {
            return true;
        }
    }
    return false;
}

/* PWRKEY — переключатель: импульс низкого >1 с выключает работающий модуль
 * и включает выключенный (hardware design SIM800: держать низким минимум 1 с,
 * затем отпустить). */
static void modem_pwrkey_pulse(void)
{
    gpio_set_level(s_pwrkey_pin, !s_pwrkey_press);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level(s_pwrkey_pin, s_pwrkey_press);
    vTaskDelay(pdMS_TO_TICKS(1200));
    gpio_set_level(s_pwrkey_pin, !s_pwrkey_press);
    vTaskDelay(pdMS_TO_TICKS(300));
    ESP_LOGI(TAG, "PWRKEY pulse (GPIO%d level %d for 1.2 s)", s_pwrkey_pin, s_pwrkey_press);
}
static void uart_init(void)
{
    const uart_config_t cfg = {
        .baud_rate = CFG_MODEM_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 112,     /* точно как uartBegin в Arduino */
        .source_clk = UART_SCLK_APB,   /* как uartBegin в Arduino на ESP32 */
    };
    esp_err_t err = uart_driver_install(MODEM_UART, 256, 0, 20, &s_uart_evt, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart driver install: %s", esp_err_to_name(err));
        s_uart_ready = false;
        return;
    }
    err = uart_param_config(MODEM_UART, &cfg);
    if (err == ESP_OK) {
        err = uart_set_pin(MODEM_UART, MODEM_TX_PIN, MODEM_RX_PIN, UART_PIN_NO_CHANGE,
                           UART_PIN_NO_CHANGE);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart setup: %s", esp_err_to_name(err));
        s_uart_ready = false;
        return;
    }
    s_uart_ready = true;
    ESP_LOGI(TAG, "uart%d ready: tx=%d rx=%d %d 8N1", CFG_MODEM_UART, MODEM_TX_PIN,
             MODEM_RX_PIN, CFG_MODEM_BAUD);
}

/* Модули SIM800L поставляются с разными скоростями UART (115200, 9600, …),
 * а клоны T-Call (среди них ANTS MAKE AM-036) иногда меняют TX/RX местами.
 * Проверяются оба варианта: живой и зарегистрированный модуль, который никогда
 * не отвечает на AT, почти всегда попадает в одну из этих двух категорий.
 */
static void uart_apply_pins(int tx, int rx)
{
    uart_set_pin(MODEM_UART, tx, rx, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    s_tx_pin = tx;
    s_rx_pin = rx;
    rx_drop();
}

/* Известно, что на этом клоне модуль отвечает на 115200 при TX=27 / RX=26.
 * Широкий перебор скоростей сбивает автодетект SIM800, поэтому пробуются
 * только две реально встречающиеся скорости и только в этом порядке выводов. */
static bool modem_handshake(void)
{
    /* SIM800 идёт с автодетектом (AT+IPR? = 0): фиксированная скорость может
     * не совпасть, поэтому пробуются реально встречающиеся скорости, в обоих
     * порядках выводов. Автодетекту нужно несколько символов 'A', отсюда
     * несколько попыток AT. */
    /* Сначала 115200, точно как в примере TinyGSM от LilyGO. SIM800 в режиме
     * автодетекта фиксирует скорость по первому корректному AT, поэтому проба
     * 9600 первой привязывает модуль к 9600 и каждый следующий байт на 115200
     * превращается в один мусорный символ ("A", "j", "6" в логе). */
    static const uint32_t rates[] = {115200, 9600, 38400, 57600};
    static const int orders[2][2] = {
        {CFG_MODEM_TX_GPIO, CFG_MODEM_RX_GPIO},
        {CFG_MODEM_RX_GPIO, CFG_MODEM_TX_GPIO},
    };
    for (size_t p = 0; p < 2; p++) {
        if (s_abort_hunt) {
            return false;
        }
        uart_apply_pins(orders[p][0], orders[p][1]);
        for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
            if (s_abort_hunt) {
                return false;
            }
            if (uart_set_baudrate(MODEM_UART, rates[r]) != ESP_OK) {
                continue;
            }
            s_baud = rates[r];
            rx_drop();
            for (int t = 0; t < 3; t++) {
                if (at_ok("AT", 1500)) {
                    char msg[44];
                    snprintf(msg, sizeof(msg), "AT ok: %u baud, tx=%d rx=%d", (unsigned)rates[r],
                             orders[p][0], orders[p][1]);
                    at_log(1, msg);
                    ESP_LOGI(TAG, "modem answered: %u baud, tx=%d rx=%d", (unsigned)rates[r],
                             orders[p][0], orders[p][1]);
                    /* Сохранённый AT+CSCLK=1 усыпляет модуль, когда DTR высокий:
                     * он отвечает на первые две команды, а затем UART замолкает,
                     * хотя модуль остаётся зарегистрированным. Отправляем
                     * настройку пробуждения/бодрствования раньше всего остального. */
                    const bool woke = at_ok("AT+CSCLK=0", 700);
                    at_ok("AT&W", 1200);   /* сохранить настройку «без сна» */
                    at_ok("ATE0", 700);
                    ESP_LOGI(TAG, "CSCLK=0 -> %d", woke ? 1 : 0);
                    lock();
                    s_info.uart_baud = rates[r];
                    s_info.uart_tx = orders[p][0];
                    s_info.uart_rx = orders[p][1];
                    unlock();
                    if (!modem_cmux_enter()) {
                        ESP_LOGE(TAG, "CMUX enter failed after handshake");
                        return false;
                    }
                    return true;
                }
            }
        }
        uart_apply_pins(CFG_MODEM_TX_GPIO, CFG_MODEM_RX_GPIO);
    }
    /* Оставляем линию на скорости, которую модуль реально использует: иначе
     * следующие опросы уйдут на последней проверенной скорости (57600) и каждый
     * ответ превратится в один мусорный байт. */
    uart_apply_pins(CFG_MODEM_TX_GPIO, CFG_MODEM_RX_GPIO);
    uart_set_baudrate(MODEM_UART, CFG_MODEM_BAUD);
    s_baud = CFG_MODEM_BAUD;
    ESP_LOGW(TAG, "no answer to AT (baud restored to %d)", CFG_MODEM_BAUD);
    return false;
}

/* Включает модуль. Модуль может уже работать (сброс ESP32 не снимает его
 * питание), а PWRKEY — переключатель, поэтому сначала всегда идёт рукопожатие
 * по AT. Импульсы PWRKEY получает только молчащий модуль — не более двух,
 * потому что первый импульс выключает работающий, но молчащий модуль, а второй
 * возвращает его в работу. Это покрывает все состояния, в которых плату можно застать. */
/* Слушает линию TXD модуля на всех правдоподобных скоростях/порядках и пишет
 * в лог услышанное в hex. SIM800, стартующий с фиксированным AT+IPR, печатает
 * "RDY" на этой скорости, поэтому один такой перебор находит реальную скорость,
 * даже когда ответа на AT нет (синхронизация автодетекта — другой частый тупик). */
static void modem_listen_sweep(void)
{
    static const uint32_t rates[] = {115200, 9600, 57600, 38400, 19200, 4800,
                                     2400, 1200, 230400, 460800};
    static const int orders[2][2] = {
        {CFG_MODEM_TX_GPIO, CFG_MODEM_RX_GPIO},
        {CFG_MODEM_RX_GPIO, CFG_MODEM_TX_GPIO},
    };
    for (size_t p = 0; p < 2; p++) {
        uart_apply_pins(orders[p][0], orders[p][1]);
        for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
            if (uart_set_baudrate(MODEM_UART, rates[r]) != ESP_OK) {
                continue;
            }
            rx_drop();
            char hex[96];
            size_t used = 0;
            hex[0] = '\0';
            int count = 0;
            const int64_t deadline = esp_timer_get_time() + 400000;
            while (esp_timer_get_time() < deadline && count < 24) {
                const int c = rx_char(20);
                if (c < 0) {
                    continue;
                }
                count++;
                if (used + 4 < sizeof(hex)) {
                    used += (size_t)snprintf(hex + used, sizeof(hex) - used, "%02X ", (unsigned)c);
                }
            }
            if (count) {
                ESP_LOGW(TAG, "listen %u tx=%d rx=%d: %s", (unsigned)rates[r], orders[p][0],
                         orders[p][1], hex);
                char msg[96];
                snprintf(msg, sizeof(msg), "слышно %u бод: %.60s", (unsigned)rates[r], hex);
                at_log(1, msg);
            }
        }
    }
    uart_apply_pins(CFG_MODEM_TX_GPIO, CFG_MODEM_RX_GPIO);
    uart_set_baudrate(MODEM_UART, CFG_MODEM_BAUD);
    s_baud = CFG_MODEM_BAUD;
    rx_drop();
}

static bool power_on_sequence(bool allow_pulse)
{
    set_state(MODEM_POWERING);
    modem_rail(true);
    gpio_set_level(CFG_MODEM_RST_GPIO, 1);     /* не в сбросе */
    gpio_set_level(CFG_MODEM_PWRKEY_GPIO, !s_pwrkey_press);  /* PWRKEY в покое */
    vTaskDelay(pdMS_TO_TICKS(300));

    /* Модуль сохраняет собственное питание при сбросе ESP32 (рельс 4.4 В
     * защёлкивается IP5306), а PWRKEY — ПЕРЕКЛЮЧАТЕЛЬ: импульс здесь выключил бы
     * работающий модуль. Поэтому при загрузке импульса нет — просто говорим с ним.
     * Импульс позже получает только модуль, который остался молчать. */

    /* Быстрый путь: модуль часто уже работает (плата держит питание), поэтому
     * перед любым долгим перебором пробуется один AT на скорости по умолчанию. */
    if (modem_quick_ping() || modem_handshake()) {
        if (!modem_cmux_enter()) {
            ESP_LOGE(TAG, "CMUX enter failed after quick ping");
            return false;
        }
        set_powered(true);
        return true;
    }
    if (!allow_pulse) {
        set_powered(false);
        set_state(MODEM_OFF);
        return false;
    }
    /* Модуль может быть уже включён, хотя UART не отвечает (неверная скорость,
     * спящая линия или он ещё грузится). Импульс PWRKEY выключил бы его,
     * поэтому сначала проверяем линию TXD и даём импульс, только если её никто не ведёт. */
    if (rx_float_level() == 1) {
        ESP_LOGW(TAG, "module already powered (RX=1), not pulsing PWRKEY");
        vTaskDelay(pdMS_TO_TICKS(2500));
        if (modem_handshake()) {
            if (!modem_cmux_enter()) {
                return false;
            }
            set_powered(true);
            return true;
        }
        modem_listen_sweep();
        if (modem_handshake()) {
            if (!modem_cmux_enter()) {
                return false;
            }
            set_powered(true);
            return true;
        }
        lock();
        s_info.uart_rx_idle = 1;
        unlock();
        /* Модуль «звенит» линией RX, но не отвечает на AT. Причина может быть
         * прежний CMUX-режим после сброса ESP32 (сам SIM800 не сбрасывается):
         * принудительный цикл питания ниже возвращает его в обычный AT. */
        ESP_LOGW(TAG, "no AT while RX=1 (CMUX/sleep?): forcing power cycle");
    }
    /* Модуль сохраняет собственное питание при сбросе ESP32, а PWRKEY —
     * переключатель: импульс на работающем модуле выключает его. Поэтому ОДИН
     * детерминированный цикл питания получает только линия, которую никто не
     * ведёт (RX float == 0, действительно мёртвый модуль) — и на этом мы
     * останавливаемся, вместо прежнего перебора из 4 комбинаций, который
     * дёргал ключ и оставлял модуль выключенным. */
    ESP_LOGW(TAG, "module not powered (RX=0): one deterministic power cycle");
    modem_rail(false);
    vTaskDelay(pdMS_TO_TICKS(1000));
    modem_rail(true);
    gpio_set_level(CFG_MODEM_PWRKEY_GPIO, !s_pwrkey_press);
    gpio_set_level(CFG_MODEM_RST_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(800));
    modem_pwrkey_pulse();
    vTaskDelay(pdMS_TO_TICKS(5000));
    if (modem_handshake()) {
        if (!modem_cmux_enter()) {
            return false;
        }
        ESP_LOGW(TAG, "modem started after power cycle");
        set_powered(true);
        return true;
    }
    set_powered(false);
    set_state(MODEM_ERROR);
    return false;
}

static void power_off_sequence(void)
{
    /* AT+CPOWD=1 — корректное выключение. Импульс PWRKEY после него давать
     * НЕЛЬЗЯ: PWRKEY — переключатель, и импульс включил бы модуль обратно.
     * Импульс получает только модуль, проигнорировавший CPOWD. */
    bool off_by_at = false;
    if (s_uart_ready) {
        off_by_at = at_ok("AT+CPOWD=1", 2000);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    ppp_link_stop();
    cmux_stop();   /* возвращаемся к сырому UART до снятия питания */
    if (!off_by_at) {
        modem_pwrkey_pulse();
    }
    modem_rail(false);                         /* питание выкл., с учётом полярности */
    set_powered(false);
    set_state(MODEM_OFF);
    lock();
    s_info.sim_ready = false;
    s_info.reg = 0;
    s_info.csq = 0;
    s_info.bars = 0;
    s_info.dbm = 0;
    const bool gprs_was = s_info.gprs_attached;
    s_info.gprs_attached = false;
    s_info.gprs_state = MODEM_GPRS_OFF;
    copy_str(s_info.gprs_state_text, sizeof(s_info.gprs_state_text), "не подключено");
    unlock();
    if (gprs_was) {
        eventlog_add(EVT_DISCONNECT, "GPRS", "модем",
                     "потеряно (питание модема выключено)", 0);
    }
    s_abort_hunt = false;
    ESP_LOGI(TAG, "modem powered off (rail off, %s)", off_by_at ? "CPOWD" : "PWRKEY");
}

static void hardware_reset(void)
{
    /* R114 на линии RST не установлен на части плат V1.4, поэтому импульс RST
     * может вообще ничего не дать. Надёжный сброс на этом железе — цикл
     * питания выкл/вкл плюс PWRKEY. */
    lock();
    s_info.restarts++;
    unlock();
    power_off_sequence();
    vTaskDelay(pdMS_TO_TICKS(1000));
    power_on_sequence(true);
}

/* --------------------------------------------------------- сигнал / сеть */
static void csq_update(int rssi, int ber)
{
    lock();
    s_info.csq = rssi;
    s_info.ber = ber;
    s_info.dbm = (rssi >= 0 && rssi < 99) ? (-113 + 2 * rssi) : 0;
    if (rssi <= 0 || rssi == 99) {
        s_info.bars = 0;
    } else if (rssi >= 20) {
        s_info.bars = 5;
    } else if (rssi >= 15) {
        s_info.bars = 4;
    } else if (rssi >= 10) {
        s_info.bars = 3;
    } else if (rssi >= 5) {
        s_info.bars = 2;
    } else {
        s_info.bars = 1;
    }
    unlock();
}

static const char *reg_text(int stat)
{
    switch (stat) {
    case 0: return "не зарегистрирован";
    case 1: return "домашняя сеть";
    case 2: return "поиск сети";
    case 3: return "отказ в регистрации";
    case 4: return "неизвестно";
    case 5: return "роуминг";
    default: return "—";
    }
}

static void creg_update(const char *resp, bool gprs)
{
    /* +CREG: 0,1,"1A2B","1234"  (n,stat[,lac,ci]) */
    char line[96];
    if (!resp_line(resp, gprs ? "+CGREG:" : "+CREG:", line, sizeof(line))) {
        return;
    }
    char fields[6][64];
    const int nf = split_fields(line, fields, 6);
    if (nf < 2) {
        return;
    }
    const int stat = atoi(fields[1]);
    if (stat < 0 || stat > 5) {
        return;   /* кривой ответ: игнорируем, а не портим reg */
    }
    lock();
    if (gprs) {
        s_info.gprs_reg = stat;
    } else {
        s_info.reg = stat;
        s_info.roaming = (stat == 5);
        copy_str(s_info.reg_text, sizeof(s_info.reg_text), reg_text(stat));
        if (nf > 3) {
            copy_str(s_info.lac, sizeof(s_info.lac), fields[2]);
            copy_str(s_info.cid, sizeof(s_info.cid), fields[3]);
        }
    }
    unlock();
}

static void probe_signal(void)
{
    char resp[192];
    if (at_cmd("AT+CSQ", resp, sizeof(resp), AT_TIMEOUT_MS) == 0) {
        char v[48];
        if (resp_line(resp, "+CSQ:", v, sizeof(v))) {
            int rssi = 0, ber = 0;
            sscanf(v, "%d,%d", &rssi, &ber);
            csq_update(rssi, ber);
        }
    }
}

static void probe_registration(void)
{
    char resp[192];
    if (at_cmd("AT+CREG?", resp, sizeof(resp), AT_TIMEOUT_MS) == 0) {
        creg_update(resp, false);
    }
    if (at_cmd("AT+CGREG?", resp, sizeof(resp), AT_TIMEOUT_MS) == 0) {
        creg_update(resp, true);
    }
}

static void probe_operator(void)
{
    char resp[192];
    /* Без явного формата модуль отвечает "+COPS: 0" (автоматический режим) и
     * опускает имя оператора; =3,0 запрашивает длинное алфавитно-цифровое имя,
     * после чего AT+COPS? выдаёт "+COPS: 0,0,\"MegaFon\"". */
    at_ok("AT+COPS=3,0", AT_TIMEOUT_MS);
    if (at_cmd("AT+COPS?", resp, sizeof(resp), AT_TIMEOUT_MS) != 0) {
        return;
    }
    /* +COPS: 0,0,"MTS RUS",2 */
    char line[96];
    if (!resp_line(resp, "+COPS:", line, sizeof(line))) {
        return;
    }
    const char *q1 = strchr(line, '"');
    if (!q1) {
        return;
    }
    const char *q2 = strchr(q1 + 1, '"');
    if (!q2) {
        return;
    }
    char name[40];
    size_t n = (size_t)(q2 - q1 - 1);
    if (n >= sizeof(name)) {
        n = sizeof(name) - 1;
    }
    memcpy(name, q1 + 1, n);
    name[n] = '\0';
    lock();
    copy_str(s_info.operator_name, sizeof(s_info.operator_name), name);
    unlock();
}

/* SIM800 не всегда присылает "NO CARRIER", когда удалённая сторона прерывает
 * входящий вызов. Пока идёт звонок, опрашиваем AT+CLCC и очищаем состояние,
 * когда список пуст. */
static void probe_call_state(void)
{
    modem_call_state_t st;
    lock();
    st = s_info.call_state;
    unlock();
    if (st != MODEM_CALL_DIALING && st != MODEM_CALL_INCOMING && st != MODEM_CALL_ACTIVE) {
        return;
    }
    char resp[160];
    if (at_cmd("AT+CLCC", resp, sizeof(resp), AT_TIMEOUT_MS) != 0) {
        return;
    }
    if (!strstr(resp, "+CLCC:")) {
        call_set(MODEM_CALL_ENDED, "завершён", NULL);
        return;
    }
    /* +CLCC: <id>,<dir>,<stat>,<mode>,<mpty>,<number>,<type>[,<alpha>];
     * stat 0 — вызов активен (собеседник ответил). Исходящий звонок SIM800
     * сам «разговор» не сообщает, поэтому ловим ответ здесь. */
    char line[96];
    if (!resp_line(resp, "+CLCC:", line, sizeof(line))) {
        return;
    }
    char fields[8][64];
    const int nf = split_fields(line, fields, 8);
    if (nf >= 3) {
        const int stat = atoi(fields[2]);
        if (stat == 0 && st != MODEM_CALL_ACTIVE) {
            call_set(MODEM_CALL_ACTIVE, "разговор", NULL);
        }
    }
}

static void update_state_from_net(void)
{
    lock();
    const bool sim = s_info.sim_ready;
    const int reg = s_info.reg;
    const modem_state_t cur = s_info.state;
    unlock();
    if (cur == MODEM_OFF || cur == MODEM_POWERING || cur == MODEM_ERROR) {
        return;
    }
    /* Регистрация в 2G: событие только на смене состояния (без повторов). */
    const bool reg_ok = sim && (reg == 1 || reg == 5);
    if (reg_ok && !s_reg_ok) {
        eventlog_add(EVT_CONNECT, "2G", "модем",
                     s_reg_lost ? "сеть восстановлена" : "сеть найдена", reg);
        s_reg_lost = false;
    } else if (!reg_ok && s_reg_ok) {
        eventlog_add(EVT_DISCONNECT, "2G", "модем", "сеть потеряна", reg);
        s_reg_lost = true;
    }
    s_reg_ok = reg_ok;
    if (!sim) {
        set_state(MODEM_NO_SIM);
    } else if (!reg_ok) {
        set_state(MODEM_NO_NET);
    } else if (cur != MODEM_READY) {
        set_state(MODEM_READY);
    }
}

/* ------------------------------------------------------------ идентификация */
static void probe_identity(void)
{
    char resp[256];
    char v[64];

    set_state(MODEM_INIT);

    if (at_cmd("AT+CGMM", resp, sizeof(resp), AT_TIMEOUT_MS) == 0 &&
        resp_line(resp, "", v, sizeof(v))) {
        lock();
        copy_str(s_info.model, sizeof(s_info.model), v);
        unlock();
    }
    if (at_cmd("AT+CGMR", resp, sizeof(resp), AT_TIMEOUT_MS) == 0 &&
        resp_line(resp, "", v, sizeof(v))) {
        lock();
        copy_str(s_info.fw, sizeof(s_info.fw), v);
        unlock();
    }
    if (at_cmd("AT+CGSN", resp, sizeof(resp), AT_TIMEOUT_MS) == 0 &&
        (resp_line(resp, "+CGSN:", v, sizeof(v)) || resp_digits(resp, 14, v, sizeof(v)))) {
        lock();
        copy_str(s_info.imei, sizeof(s_info.imei), v);
        unlock();
    }

    /* SIM: +CPIN: READY или +CME ERROR: 10, если карта не вставлена. */
    bool sim_ready = false;
    char pin[24] = "—";
    if (at_cmd("AT+CPIN?", resp, sizeof(resp), AT_TIMEOUT_MS) == 0 &&
        resp_line(resp, "+CPIN:", v, sizeof(v))) {
        copy_str(pin, sizeof(pin), v);
        sim_ready = strcasecmp(v, "READY") == 0;
    }
    lock();
    s_info.sim_ready = sim_ready;
    copy_str(s_info.sim_pin, sizeof(s_info.sim_pin), pin);
    unlock();

    if (sim_ready) {
        if (at_cmd("AT+CCID", resp, sizeof(resp), AT_TIMEOUT_MS) == 0 &&
            (resp_line(resp, "+CCID:", v, sizeof(v)) || resp_digits(resp, 18, v, sizeof(v)))) {
            lock();
            copy_str(s_info.iccid, sizeof(s_info.iccid), v);
            unlock();
        }
        if (at_cmd("AT+CIMI", resp, sizeof(resp), AT_TIMEOUT_MS) == 0 &&
            resp_digits(resp, 6, v, sizeof(v))) {
            lock();
            copy_str(s_info.imsi, sizeof(s_info.imsi), v);
            unlock();
        }
    }

    if (sim_ready) {
        at_ok("AT+CMGF=1", AT_TIMEOUT_MS);      /* текстовый режим SMS */
        at_ok("AT+CNMI=2,1,0,0,0", AT_TIMEOUT_MS); /* уведомление о новом SMS */
        at_ok("AT+CLIP=1", AT_TIMEOUT_MS);      /* определение номера */
        at_ok("AT+CREG=2", AT_TIMEOUT_MS);      /* lac/cell в +CREG */
        at_ok("AT+CGREG=2", AT_TIMEOUT_MS);
    }

    probe_signal();
    probe_registration();
    if (sim_ready) {
        probe_operator();
    }
    update_state_from_net();
}

/* --------------------------------------------------------------- GPRS/HTTP */
static void gprs_set(modem_gprs_state_t st, const char *text)
{
    lock();
    s_info.gprs_state = st;
    copy_str(s_info.gprs_state_text, sizeof(s_info.gprs_state_text), text);
    unlock();
}

/* ------------------------------------------- PPPoS over CMUX (после ATD*99) */

static esp_err_t ppp_transmit(void *h, void *buffer, size_t len)
{
    (void)h;
    if (!cmux_is_active() || !buffer || len == 0) {
        return ESP_OK;
    }
    cmux_ppp_write((const uint8_t *)buffer, len);
    return ESP_OK;
}

/* PPP payload (DLCI1 после ATD*99) from the CMUX RX task -> lwIP PPPoS input. */
static void ppp_input_cb(const uint8_t *data, size_t len)
{
    if (s_ppp_netif && data && len) {
        esp_netif_receive(s_ppp_netif, (void *)data, len, NULL);
    }
}

static esp_netif_driver_ifconfig_t s_ppp_driver_cfg = {
    .handle = (void *)1,
    .transmit = ppp_transmit,
};

static esp_netif_t *wifi_netif_get(void)
{
    return esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
}

static bool wifi_has_ip(void)
{
    esp_netif_t *wn = wifi_netif_get();
    if (!wn) {
        return false;
    }
    esp_netif_ip_info_t ip;
    memset(&ip, 0, sizeof(ip));
    if (esp_netif_get_ip_info(wn, &ip) != ESP_OK) {
        return false;
    }
    return ip.ip.addr != 0;
}

/* lwIP stores DNS servers globally: IPCP of PPP overwrites WiFi DHCP DNS.
 * Save WiFi DNS before dial, restore it after GOT_IP while WiFi is alive. */
static void ppp_capture_wifi_dns(void)
{
    if (s_wifi_dns_valid || !wifi_has_ip()) {
        return;
    }
    esp_netif_t *wn = wifi_netif_get();
    memset(&s_wifi_dns_main, 0, sizeof(s_wifi_dns_main));
    memset(&s_wifi_dns_bak, 0, sizeof(s_wifi_dns_bak));
    esp_netif_get_dns_info(wn, ESP_NETIF_DNS_MAIN, &s_wifi_dns_main);
    esp_netif_get_dns_info(wn, ESP_NETIF_DNS_BACKUP, &s_wifi_dns_bak);
    if (s_wifi_dns_main.ip.u_addr.ip4.addr != 0) {
        s_wifi_dns_valid = true;
        ESP_LOGI(TAG, "PPP: saved WiFi DNS " IPSTR, IP2STR(&s_wifi_dns_main.ip.u_addr.ip4));
    }
}

static void ppp_restore_wifi_dns(void)
{
    if (!s_wifi_dns_valid || !wifi_has_ip()) {
        return;
    }
    esp_netif_t *wn = wifi_netif_get();
    esp_netif_set_dns_info(wn, ESP_NETIF_DNS_MAIN, &s_wifi_dns_main);
    if (s_wifi_dns_bak.ip.u_addr.ip4.addr != 0) {
        esp_netif_set_dns_info(wn, ESP_NETIF_DNS_BACKUP, &s_wifi_dns_bak);
    }
    esp_netif_set_default_netif(wn);
    ESP_LOGI(TAG, "PPP: restored WiFi default netif/DNS");
}

static volatile bool s_ppp_got_ip_pending;
static volatile bool s_ppp_lost_pending;
static volatile uint32_t s_ppp_got_ip_addr;

/* The IP_EVENT handler runs in the default event task (sys_evt) with a small
 * stack. Only remember the event here; all heavy work (esp_netif/DNS/AT/logs)
 * is done from modem_task via ppp_event_service(). This avoids stack overflow
 * of sys_evt on PPP reconnect. */
static void ppp_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id == IP_EVENT_PPP_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        if (!ev || ev->esp_netif != s_ppp_netif) {
            return;
        }
        s_ppp_got_ip_addr = ev->ip_info.ip.addr;
        s_ppp_got_ip_pending = true;
    } else if (id == IP_EVENT_PPP_LOST_IP) {
        s_ppp_got_ip_pending = false;
        s_ppp_lost_pending = true;
    }
}

/* Runs in modem_task context (stack 8192). */
static void ppp_event_service(void)
{
    if (s_ppp_lost_pending) {
        s_ppp_lost_pending = false;
        bool was = false;
        lock();
        was = s_info.gprs_attached;
        s_info.gprs_attached = false;
        s_info.gprs_ip[0] = '\0';
        unlock();
        if (was) {
            gprs_set(MODEM_GPRS_OFF, "PPP: связь потеряна");
            eventlog_add(EVT_DISCONNECT, "GPRS", "PPP", "соединение потеряно", 0);
            ESP_LOGW(TAG, "PPP lost IP");
        }
        /* Сессия PPP завершилась: вернуть AT-канал на DLCI1 и разрешить
         * автопереподключению (gprs_state OFF) начать новый дозвон. */
        s_ppp_link_started = false;
        s_ppp_started_us = 0;
        if (cmux_is_active()) {
            (void)ppp_hangup_at();       /* пока AT ещё на DLCI2 */
            cmux_set_ppp_route(false);
            rx_drop();
        }
        ppp_restore_wifi_dns();
        s_ppp_route_on_ppp = false;
    }
    if (s_ppp_got_ip_pending) {
        s_ppp_got_ip_pending = false;
        esp_ip4_addr_t ip4;
        memset(&ip4, 0, sizeof(ip4));
        ip4.addr = s_ppp_got_ip_addr;
        char ip[20];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ip4));
        lock();
        copy_str(s_info.gprs_ip, sizeof(s_info.gprs_ip), ip);
        s_info.gprs_attached = true;
        unlock();
        gprs_set(MODEM_GPRS_CONNECTED, "подключено (PPP)");
        /* Следующее переподключение начинать с той же схемы аутентификации. */
        s_ppp_auth_try = s_ppp_auth_mode;
        char msg[96];
        snprintf(msg, sizeof(msg), "соединение установлено (PPP), IP %s", ip);
        eventlog_add(EVT_CONNECT, "GPRS", "PPP", msg, 0);
        ESP_LOGI(TAG, "PPP got IP %s", ip);
        char defn[16] = "?";
        esp_netif_t *def = esp_netif_get_default_netif();
        if (def) {
            esp_netif_get_netif_impl_name(def, defn);
        }
        esp_netif_t *wn = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        char wifn[16] = "?";
        esp_netif_dns_info_t wd;
        memset(&wd, 0, sizeof(wd));
        if (wn) {
            esp_netif_get_netif_impl_name(wn, wifn);
            esp_netif_get_dns_info(wn, ESP_NETIF_DNS_MAIN, &wd);
        }
        esp_netif_dns_info_t d;
        memset(&d, 0, sizeof(d));
        esp_netif_get_dns_info(s_ppp_netif, ESP_NETIF_DNS_MAIN, &d);
        ESP_LOGI(TAG, "PPP diag: ifname=%s default=%s wifi=%s dns(ppp)=" IPSTR " dns(wifi)=" IPSTR,
                 s_ppp_ifname, defn, wifn, IP2STR(&d.ip.u_addr.ip4), IP2STR(&wd.ip.u_addr.ip4));
        s_ppp_dns_main = d;
        memset(&s_ppp_dns_bak, 0, sizeof(s_ppp_dns_bak));
        esp_netif_get_dns_info(s_ppp_netif, ESP_NETIF_DNS_BACKUP, &s_ppp_dns_bak);
        if (s_wifi_dns_valid && wifi_has_ip()) {
            /* Wi-Fi первичен: вернуть его DNS (IPCP их перезаписал) и маршрут. */
            ppp_restore_wifi_dns();
            s_ppp_route_on_ppp = false;
        } else {
            esp_err_t def_err = esp_netif_set_default_netif(s_ppp_netif);
            ESP_LOGI(TAG, "PPP: default netif=PPP (%s), DNS via PPP", esp_err_to_name(def_err));
            s_ppp_route_on_ppp = true;
        }
    }
}

static esp_netif_t *ppp_netif_ensure(void)
{
    if (s_ppp_netif) {
        return s_ppp_netif;
    }
    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_PPP();
    base.if_desc = "PPP";
    esp_netif_config_t cfg = {
        .base = &base,
        .driver = &s_ppp_driver_cfg,
        .stack = ESP_NETIF_NETSTACK_DEFAULT_PPP,
    };
    s_ppp_netif = esp_netif_new(&cfg);
    if (!s_ppp_netif) {
        ESP_LOGE(TAG, "PPP: esp_netif_new failed");
        return NULL;
    }
    esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_GOT_IP, ppp_event_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_LOST_IP, ppp_event_handler, NULL);
    cmux_set_data_callback(ppp_input_cb);
    if (esp_netif_get_netif_impl_name(s_ppp_netif, s_ppp_ifname) != ESP_OK) {
        s_ppp_ifname[0] = '\0';
    }
    ESP_LOGI(TAG, "PPP: netif created ifname=%s", s_ppp_ifname);
    return s_ppp_netif;
}

static void ppp_link_stop(void)
{
    if (s_ppp_netif && s_ppp_link_started) {
        esp_netif_action_disconnected(s_ppp_netif, 0, 0, 0);
        esp_netif_action_stop(s_ppp_netif, 0, 0, 0);
    }
    s_ppp_link_started = false;
    s_ppp_started_us = 0;
}

static void gprs_up(const char *apn, const char *user, const char *pass)
{
    if (!apn || !apn[0]) {
        gprs_set(MODEM_GPRS_ERROR, "APN не задан — сохраните APN на странице");
        return;
    }
    if (s_info.state != MODEM_READY) {
        gprs_set(MODEM_GPRS_ERROR, "модем не готов к передаче данных");
        return;
    }
    if (!cmux_is_active()) {
        gprs_set(MODEM_GPRS_ERROR, "CMUX не активен");
        return;
    }
    if (s_info.gprs_attached || s_ppp_link_started) {
        return;
    }
    ppp_capture_wifi_dns();
    cmux_set_ppp_route(false);
    gprs_set(MODEM_GPRS_CONNECTING, "подключение PPP…");
    lock();
    copy_str(s_info.apn, sizeof(s_info.apn), apn);
    copy_str(s_info.apn_user, sizeof(s_info.apn_user), user ? user : "");
    unlock();

    /* Закрыть возможный старый SAPBR-bearer (после обновления с 2.54.x). */
    at_ok("AT+SAPBR=0,1", 3000);

    char cmd[160];
    snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", apn);
    if (!at_ok(cmd, AT_TIMEOUT_MS)) {
        gprs_set(MODEM_GPRS_ERROR, "модем не принял APN (PPP)");
        return;
    }
    if (!ppp_netif_ensure()) {
        gprs_set(MODEM_GPRS_ERROR, "нет памяти (PPP netif)");
        return;
    }

    /* Аутентификация: операторы обычно не требуют; при заданном user
     * пробуем по очереди CHAP → PAP → без аутентификации. */
    if (user && user[0]) {
        static const char *const auth_name[3] = { "CHAP", "PAP", "none" };
        const uint8_t mode = (uint8_t)(s_ppp_auth_try % 3);
        s_ppp_auth_try++;
        s_ppp_auth_mode = mode;
        const esp_netif_auth_type_t at =
            mode == 0 ? NETIF_PPP_AUTHTYPE_CHAP :
            mode == 1 ? NETIF_PPP_AUTHTYPE_PAP : NETIF_PPP_AUTHTYPE_NONE;
        esp_err_t ae = esp_netif_ppp_set_auth(s_ppp_netif, at,
                                              mode == 2 ? NULL : user,
                                              mode == 2 ? NULL : (pass ? pass : ""));
        ESP_LOGI(TAG, "PPP: auth try %s -> %s", auth_name[mode], esp_err_to_name(ae));
    } else {
        esp_netif_ppp_set_auth(s_ppp_netif, NETIF_PPP_AUTHTYPE_NONE, NULL, NULL);
    }

    rx_drop();
    at_write("ATD*99***1#\r\n");
    char line[128];
    bool connected = false;
    const int64_t deadline = esp_timer_get_time() + 25000000LL;
    while (esp_timer_get_time() < deadline) {
        const int n = rx_line(line, sizeof(line), 1000);
        if (n <= 0) {
            continue;
        }
        ESP_LOGI(TAG, "PPP dial: %s", line);
        if (strstr(line, "CONNECT")) {
            connected = true;
            break;
        }
        if (strstr(line, "ERROR") || strstr(line, "NO CARRIER") ||
            strstr(line, "BUSY") || strstr(line, "NO ANSWER")) {
            break;
        }
    }
    if (!connected) {
        gprs_set(MODEM_GPRS_ERROR, "PPP: нет CONNECT");
        ESP_LOGW(TAG, "PPP: no CONNECT");
        return;
    }

    s_ppp_started_us = esp_timer_get_time();
    s_ppp_link_started = true;
    /* После ATD*99# SIM800 отдаёт PPP на DLCI1, а AT-ответы — на DLCI2. */
    cmux_set_ppp_route(true);
    rx_drop();
    esp_netif_action_start(s_ppp_netif, 0, 0, 0);
    esp_netif_action_connected(s_ppp_netif, 0, 0, 0);
    ESP_LOGI(TAG, "PPP: CONNECT, link started, waiting IP");
}

static void gprs_down(void)
{
    const bool was_attached = s_info.gprs_attached;
    ppp_link_stop();
    if (cmux_is_active()) {
        at_ok("ATH", 3000);
    }
    cmux_set_ppp_route(false);
    rx_drop();
    lock();
    s_info.gprs_attached = false;
    s_info.gprs_ip[0] = '\0';
    unlock();
    gprs_set(MODEM_GPRS_OFF, "не подключено");
    if (was_attached) {
        eventlog_add(EVT_DISCONNECT, "GPRS", "модем", "отключено вручную", 0);
    }
    ppp_restore_wifi_dns();
    s_ppp_route_on_ppp = false;
}

static bool ppp_hangup_at(void)
{
    char r[32];
    return at_cmd("ATH", r, sizeof(r), 2000) == 0;
}

static void http_set(modem_http_state_t st, const char *text)
{
    lock();
    s_info.http_state = st;
    copy_str(s_info.http_state_text, sizeof(s_info.http_state_text), text);
    unlock();
}

/* Читает +HTTPREAD: <len> и затем ровно len байт тела. */
static int http_read_body(char *out, size_t cap)
{
    char line[160];
    int len = -1;
    for (int i = 0; i < 8; i++) {
        const int n = rx_line(line, sizeof(line), 10000);
        if (n < 0) {
            break;   /* таймаут */
        }
        if (n == 0) {
            continue;   /* пропускаем пустую строку, которую модем шлёт первой */
        }
        at_log(1, line);
        if (strncmp(line, "+HTTPREAD:", 10) == 0) {
            len = atoi(line + 10);
            break;
        }
    }
    if (len < 0) {
        return -1;
    }
    const size_t take = (size_t)len < cap - 1 ? (size_t)len : cap - 1;
    const int got = rx_exact((uint8_t *)out, take, 10000);
    out[got > 0 ? got : 0] = '\0';
    /* Дочитываем остаток, чтобы следующая AT-команда началась с чистой строки. */
    for (int i = 0; i < 8; i++) {
        if (rx_line(line, sizeof(line), 3000) <= 0) {
            break;
        }
        if (strcmp(line, "OK") == 0) {
            break;
        }
    }
    return got;
}

static void http_get(const char *url, bool post, const char *body, uint32_t timeout_ms)
{
    if (!url || !url[0]) {
        http_set(MODEM_HTTP_ERROR, "URL не задан");
        return;
    }
    if (!s_info.gprs_attached) {
        http_set(MODEM_HTTP_ERROR, "сначала подключите GPRS (APN)");
        return;
    }
    http_set(MODEM_HTTP_RUNNING, "выполняется…");
    lock();
    copy_str(s_info.http_url, sizeof(s_info.http_url), url);
    copy_str(s_info.http_body, sizeof(s_info.http_body), "");
    s_info.http_code = 0;
    s_info.http_bytes = 0;
    unlock();

    char cmd[192];
    at_ok("AT+HTTPTERM", 2000);            /* может быть простой: ошибку игнорируем */
    if (!at_ok("AT+HTTPINIT", 5000)) {
        http_set(MODEM_HTTP_ERROR, "модем не запустил HTTP-стек");
        return;
    }
    at_ok("AT+HTTPPARA=\"CID\",1", AT_TIMEOUT_MS);
    snprintf(cmd, sizeof(cmd), "AT+HTTPPARA=\"URL\",\"%s\"", url);
    if (!at_ok(cmd, AT_TIMEOUT_MS)) {
        at_ok("AT+HTTPTERM", 2000);
        http_set(MODEM_HTTP_ERROR, "URL отклонён модемом");
        return;
    }

    if (post) {
        const int blen = (int)strlen(body ? body : "");
        snprintf(cmd, sizeof(cmd), "AT+HTTPDATA=%d,10000", blen);
        at_write(cmd);
        at_write("\r\n");
        if (!at_wait_prompt(10000)) {
            at_ok("AT+HTTPTERM", 2000);
            http_set(MODEM_HTTP_ERROR, "модем не запросил данные");
            return;
        }
        at_write(body ? body : "");
        vTaskDelay(pdMS_TO_TICKS(50));
        if (!at_wait_ok(10000)) {
            at_ok("AT+HTTPTERM", 2000);
            http_set(MODEM_HTTP_ERROR, "модем не принял тело запроса");
            return;
        }
    }

    snprintf(cmd, sizeof(cmd), "AT+HTTPACTION=%d", post ? 1 : 0);
    at_write(cmd);
    at_write("\r\n");
    at_log(0, cmd);

    const int64_t t0 = esp_timer_get_time();
    char urc[96];
    if (!at_wait_urc("+HTTPACTION:", urc, sizeof(urc), timeout_ms)) {
        at_ok("AT+HTTPTERM", 2000);
        http_set(MODEM_HTTP_ERROR, "нет ответа сети (таймаут)");
        return;
    }
    const int64_t dt_us = esp_timer_get_time() - t0;
    /* +HTTPACTION: 0,200,1234 */
    int method = 0, code = 0, nbytes = 0;
    sscanf(urc + 12, "%d,%d,%d", &method, &code, &nbytes);
    lock();
    s_info.http_code = code;
    s_info.http_bytes = (uint32_t)(nbytes > 0 ? nbytes : 0);
    s_info.http_ms = (uint32_t)(dt_us / 1000);
    s_info.http_kbps = (uint32_t)((int64_t)(nbytes > 0 ? nbytes : 0) * 8 / (dt_us / 1000 > 0 ? dt_us / 1000 : 1));
    unlock();

    if (code > 0) {
        at_write("AT+HTTPREAD");
        at_write("\r\n");
        at_log(0, "AT+HTTPREAD");
        static char bodybuf[512];
        const int got = http_read_body(bodybuf, sizeof(bodybuf));
        if (got > 0) {
            lock();
            copy_str(s_info.http_body, sizeof(s_info.http_body), bodybuf);
            unlock();
        }
    }
    at_ok("AT+HTTPTERM", 3000);
    http_set(code > 0 ? MODEM_HTTP_DONE : MODEM_HTTP_ERROR,
             code > 0 ? "ответ получен" : "сеть не ответила");
}

/* Берёт время по HTTP-стеку модема (запасной вариант, когда NTP недоступен).
 * Разбирает "unixtime" из JSON-тела. apply=true — применяет время к часам;
 * apply=false — только проверка механизма (кнопка «Проверить»), часы не меняет. */
static void http_time_fetch(bool apply)
{
    if (!s_info.gprs_attached) {
        copy_str(s_http_time_last, sizeof(s_http_time_last), "нет GPRS");
        eventlog_add(EVT_ERROR, "время", "HTTP", "нет GPRS (HTTP)", -1);
        return;
    }
    char url[128];
    settings_http_time(url, sizeof(url));
    copy_str(s_http_time_last, sizeof(s_http_time_last), "запрос…");
    eventlog_add(EVT_ACTION, "время", "HTTP",
                 apply ? "запрос времени (HTTP)" : "запрос времени (HTTP, проверка)", 0);
    /* Таймаут 15 с: если узел недоступен, задача модема не должна заниматься
     * полными 45 с теста скорости, иначе другим подсистемам не хватит времени. */
    static char body[512];
    long unix = 0;
    for (int attempt = 0; attempt < 2 && unix <= 1600000000L; attempt++) {
        http_get(url, false, "", 15000);
        lock();
        copy_str(body, sizeof(body), s_info.http_body);
        unlock();
        /* Akamai возвращает голое целое; некоторые JSON API оборачивают его в "unixtime". */
        unix = strtol(body, NULL, 10);
        const char *p = strstr(body, "\"unixtime\":");
        if (p) {
            unix = strtol(p + 11, NULL, 10);
        }
    }
    if (unix > 1600000000L) {
        if (apply) {
            time_sync_apply_unix((uint32_t)unix);
        }
        /* Akamai возвращает UTC; показываем в настроенном местном часовом поясе. */
        time_state_t ts;
        time_get_state(&ts);
        const time_t tt = (time_t)unix + (time_t)ts.tz_offset_min * 60;
        struct tm tmv;
        gmtime_r(&tt, &tmv);
        snprintf(s_http_time_last, sizeof(s_http_time_last),
                 "%s%02u:%02u:%02u", apply ? "получено " : "проверка: ",
                 (unsigned)tmv.tm_hour, (unsigned)tmv.tm_min, (unsigned)tmv.tm_sec);
        eventlog_add(EVT_CONNECT, "время", "HTTP",
                     apply ? "ответ получен (HTTP)" : "ответ получен (HTTP, проверка)", 0);
        return;
    }
    copy_str(s_http_time_last, sizeof(s_http_time_last), "нет времени в ответе");
    eventlog_add(EVT_ERROR, "время", "HTTP", "нет времени в ответе (HTTP)", -1);
}

/* ------------------------------------------------------------ звонки/USSD */
static void call_hist_add(uint8_t dir, const char *number, uint32_t dur_s)
{
    if (!number) {
        number = "";
    }
    sysdash_call_t e;
    memset(&e, 0, sizeof(e));
    e.dir = dir;
    copy_str(e.number, sizeof(e.number), number);
    e.dur_s = dur_s;
    time_state_t ts;
    time_get_state(&ts);
    time_t local = time(NULL) + (time_t)ts.tz_offset_min * 60;
    struct tm tm_local;
    gmtime_r(&local, &tm_local);
    uint8_t d = (uint8_t)tm_local.tm_mday;
    uint8_t mo = (uint8_t)(tm_local.tm_mon + 1);
    uint8_t h = (uint8_t)tm_local.tm_hour;
    uint8_t mi = (uint8_t)tm_local.tm_min;
    uint16_t yr = (uint16_t)(tm_local.tm_year + 1900);
    snprintf(e.ts, sizeof(e.ts), "%02d.%02d.%04u %02d:%02d", d, mo, (unsigned)yr, h, mi);
    settings_add_call(&e);
}

static void call_set(modem_call_state_t st, const char *text, const char *number)
{
    bool was_call = false;
    uint32_t call_dur = 0;
    char evnum[24] = "";
    bool logic_incoming = false;
    char logic_num[24] = "";
    lock();
    was_call = (s_info.call_state == MODEM_CALL_DIALING ||
                s_info.call_state == MODEM_CALL_INCOMING ||
                s_info.call_state == MODEM_CALL_ACTIVE);
    if (was_call && (st == MODEM_CALL_ENDED || st == MODEM_CALL_NONE)) {
        call_dur = s_info.call_answer_s
            ? (uint32_t)(uptime_s() - s_info.call_answer_s) : 0;
        call_hist_add(s_info.call_dir, s_info.call_number, call_dur);
    }

    s_info.call_state = st;
    copy_str(s_info.call_state_text, sizeof(s_info.call_state_text), text);
    if (number) {
        copy_str(s_info.call_number, sizeof(s_info.call_number), number);
    }
    if (st == MODEM_CALL_DIALING) {
        s_info.call_dir = 0;
        s_info.call_answer_s = 0;
        if (!s_info.call_since_s) {
            s_info.call_since_s = uptime_s();
        }
    } else if (st == MODEM_CALL_INCOMING) {
        s_info.call_dir = 1;
        s_info.call_answer_s = 0;
        if (!s_info.call_since_s) {
            s_info.call_since_s = uptime_s();
        }
        if (number && number[0]) {
            logic_incoming = true;
            copy_str(logic_num, sizeof(logic_num), number);
        }
    } else if (st == MODEM_CALL_ACTIVE) {
        if (!s_info.call_answer_s) {
            s_info.call_answer_s = uptime_s();
        }
        if (!s_info.call_since_s) {
            s_info.call_since_s = uptime_s();
        }
    } else {
        s_info.call_since_s = 0;
        s_info.call_sec = 0;
        s_info.call_answer_s = 0;
    }
    copy_str(evnum, sizeof(evnum), s_info.call_number);
    unlock();
    /* Входящий звонок: решение логики принимаем ПОСЛЕ unlock(). Вызывать
     * logic_call_incoming() под modem-lock нельзя — движок логики под своим
     * мьютексом опрашивает модем (modem_is_* / modem_call_state), и встречные
     * захваты дают ABBA-deadlock (плата перестаёт отвечать на HTTP). */
    if (logic_incoming) {
        int action = -1;
        uint32_t dur = 0;
        if (logic_call_incoming(logic_num, &action, &dur)) {
            if (action == LG_CALL_REJECT) {
                modem_call_hangup();
            } else if (action == LG_CALL_ANSWER) {
                modem_call_answer();
                /* b — секунды до отбоя; 0 = отбить сразу после ответа. */
                s_call_hangup_at_us = dur > 0
                    ? esp_timer_get_time() + (int64_t)dur * 1000000
                    : esp_timer_get_time();
            }
        }
    }
    led_call_blink(st == MODEM_CALL_INCOMING);
    /* Журнал событий: звонки (вх/исх/из программы) — с номером и длительностью. */
    const char *call_dev = evnum[0] ? evnum : "модем";
    if (st == MODEM_CALL_INCOMING) {
        eventlog_add(EVT_CONNECT, call_dev, "звонок", "входящий звонок", 0);
    } else if (st == MODEM_CALL_DIALING) {
        eventlog_add(EVT_ACTION, call_dev, "звонок", "исходящий набор", 0);
    } else if (st == MODEM_CALL_ACTIVE) {
        eventlog_add(EVT_CONNECT, call_dev, "звонок", "разговор", 0);
    } else if ((st == MODEM_CALL_ENDED || st == MODEM_CALL_NONE) && was_call) {
        char msg[64];
        snprintf(msg, sizeof(msg), "звонок завершён, длительность %u с", (unsigned)call_dur);
        eventlog_add(EVT_DISCONNECT, call_dev, "звонок", msg, (int16_t)call_dur);
    }
}

static void ussd_set(modem_ussd_state_t st, const char *text)
{
    lock();
    s_info.ussd_state = st;
    if (text) {
        copy_str(s_info.ussd_text, sizeof(s_info.ussd_text), text);
    }
    s_info.ussd_ts = uptime_s();
    unlock();
}

/* +CUSD: 0,"004F0435044004350432…",15 — строка может быть hex-строкой UCS2. */
static void ussd_parse(const char *urc)
{
    /* +CUSD: 0,"0412043...",15 — полезная нагрузка это строка в кавычках, и она
     * может быть длиннее 64-байтных полей split_fields(), поэтому извлекаем её напрямую. */
    const char *p = strchr(urc, '"');
    if (!p) {
        ussd_set(MODEM_USSD_ERROR, "нет данных");
        return;
    }
    p++;
    const char *q = strchr(p, '"');
    if (!q) {
        ussd_set(MODEM_USSD_ERROR, "нет данных");
        return;
    }
    char payload[512];
    size_t n = (size_t)(q - p);
    if (n >= sizeof(payload)) {
        n = sizeof(payload) - 1;
    }
    memcpy(payload, p, n);
    payload[n] = '\0';
    char text[161];
    decode_body(payload, text, sizeof(text));
    ussd_set(MODEM_USSD_READY, text);
}

/* ------------------------------------------------------------------ задачи */
static void job_sms_list(void)
{
    lock();
    s_info.sms_state = MODEM_SMS_LOADING;
    copy_str(s_info.sms_state_text, sizeof(s_info.sms_state_text), "загрузка…");
    unlock();

    char *resp = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    if (!resp) {
        resp = malloc(8192);
    }
    if (!resp) {
        lock();
        s_info.sms_state = MODEM_SMS_ERROR;
        copy_str(s_info.sms_state_text, sizeof(s_info.sms_state_text), "нет памяти для списка SMS");
        unlock();
        return;
    }
    const int rc = at_cmd("AT+CMGL=\"ALL\"", resp, 8192, 10000);
    if (rc == 0) {
        sms_parse(resp);
        if (!s_sms_baselined) {
            /* База после загрузки: старые SMS — не новые. */
            s_sms_baselined = true;
            int max_idx = 0;
            for (int i = 0; i < s_info.sms_count; i++) {
                if (s_info.sms[i].index > max_idx) {
                    max_idx = s_info.sms[i].index;
                }
            }
            s_sms_seen_index = max_idx;
        } else {
            /* Передаём новые SMS в движок логики (блоки «СМС вход»). */
            for (int i = 0; i < s_info.sms_count; i++) {
                if (s_info.sms[i].index > s_sms_seen_index) {
                    const int sidx = s_info.sms[i].index;
                    s_sms_seen_index = s_info.sms[i].index;
                    char txt[96], from[32];
                    lock();
                    copy_str(txt, sizeof(txt), s_info.sms[i].text);
                    copy_str(from, sizeof(from), s_info.sms[i].from);
                    unlock();
                    logic_sms_incoming(from, txt);
                    char excerpt[64], evmsg[96];
                    utf8_excerpt(excerpt, sizeof(excerpt), txt, 48);
                    snprintf(evmsg, sizeof(evmsg), "получено: %s", excerpt);
                    eventlog_add(EVT_ACTION, from[0] ? from : "SMS", "SMS", evmsg,
                                 (int16_t)sidx);
                }
            }
        }
        /* Счётчики занятости памяти для страницы. */
        char cnt[96];
        if (at_cmd("AT+CPMS?", cnt, sizeof(cnt), AT_TIMEOUT_MS) == 0) {
            /* +CPMS: "SM",3,20,"SM",3,20,"SM",3,20 */
            char line[96];
            if (resp_line(cnt, "+CPMS:", line, sizeof(line))) {
                char f[8][64];
                if (split_fields(line, f, 8) >= 3) {
                    lock();
                    s_info.sms_used = atoi(f[1]);
                    s_info.sms_total = atoi(f[2]);
                    unlock();
                }
            }
        }
    } else {
        lock();
        s_info.sms_state = MODEM_SMS_ERROR;
        copy_str(s_info.sms_state_text, sizeof(s_info.sms_state_text), "модем не отдал список SMS");
        unlock();
    }
    free(resp);
}

static void job_sms_send(const char *to, const char *text)
{
    if (!to || !to[0]) {
        lock();
        s_info.sms_state = MODEM_SMS_SEND_FAIL;
        copy_str(s_info.sms_state_text, sizeof(s_info.sms_state_text), "не задан номер");
        unlock();
        act_result(1, false);
        return;
    }
    bool ucs2 = false;
    for (const char *p = text; p && *p; p++) {
        if ((unsigned char)*p >= 0x80) {
            ucs2 = true;
            break;
        }
    }

    lock();
    s_info.sms_state = MODEM_SMS_SENDING;
    copy_str(s_info.sms_state_text, sizeof(s_info.sms_state_text), "отправка…");
    unlock();

    if (ucs2) {
        at_ok("AT+CSCS=\"UCS2\"", AT_TIMEOUT_MS);
        /* Data Coding Scheme текстового режима: 8 = UCS2, иначе модуль пытается
         * упаковать UCS2 hex в 7-битный GSM и отвечает ERROR. */
        at_ok("AT+CSMP=17,167,0,8", AT_TIMEOUT_MS);
    } else {
        at_ok("AT+CSCS=\"GSM\"", AT_TIMEOUT_MS);
        at_ok("AT+CSMP=17,167,0,0", AT_TIMEOUT_MS);
    }

    char payload[384];
    if (ucs2) {
        utf8_to_ucs2_hex(text, payload, sizeof(payload));
    } else {
        copy_str(payload, sizeof(payload), text);
    }

    char cmd[72];
    char to_norm[24];
    normalize_phone(to, to_norm, sizeof(to_norm));
    const char *to_final = to_norm[0] ? to_norm : to;
    if (ucs2) {
        /* В режиме UCS2 номер телефона тоже должен быть в UCS2, иначе модуль
         * отвергает AT+CMGS и никогда не шлёт приглашение ">". */
        char to_ucs2[48];
        utf8_to_ucs2_hex(to_final, to_ucs2, sizeof(to_ucs2));
        snprintf(cmd, sizeof(cmd), "AT+CMGS=\"%s\"", to_ucs2);
    } else {
        snprintf(cmd, sizeof(cmd), "AT+CMGS=\"%s\"", to_final);
    }
    at_write(cmd);
    at_write("\r\n");
    at_log(0, cmd);
    if (!at_wait_prompt(5000)) {
        at_ok("AT+CSCS=\"GSM\"", AT_TIMEOUT_MS);
        lock();
        s_info.sms_state = MODEM_SMS_SEND_FAIL;
        copy_str(s_info.sms_state_text, sizeof(s_info.sms_state_text), "модем не принял номер");
        unlock();
        act_result(1, false);
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    char payload_ctrlz[400];
    const size_t plen = strlen(payload);
    if (plen + 1 < sizeof(payload_ctrlz)) {
        memcpy(payload_ctrlz, payload, plen);
        payload_ctrlz[plen] = 0x1A;
        modem_uart_write_raw((const uint8_t *)payload_ctrlz, plen + 1);
    } else {
        at_write(payload);
        const uint8_t ctrlz = 0x1A;
        modem_uart_write_raw(&ctrlz, 1);
    }
    ESP_LOGW(TAG, "SMS payload sent: ucs2=%d len=%u", ucs2 ? 1 : 0, (unsigned)strlen(payload));

    char line[160];
    bool ok = false;
    const int64_t deadline = esp_timer_get_time() + 60000LL * 1000;
    while (esp_timer_get_time() < deadline) {
        const int n = rx_line(line, sizeof(line), 5000);
        if (n <= 0) {
            continue;
        }
        at_log(1, line);
        if (strcmp(line, "OK") == 0) {
            ok = true;
            break;
        }
        if (strcmp(line, "ERROR") == 0 || strncmp(line, "+CMS ERROR", 10) == 0) {
            break;
        }
    }
    at_ok("AT+CSCS=\"GSM\"", AT_TIMEOUT_MS);

    lock();
    s_info.sms_state = ok ? MODEM_SMS_SENT : MODEM_SMS_SEND_FAIL;
    copy_str(s_info.sms_state_text, sizeof(s_info.sms_state_text),
             ok ? "SMS отправлено" : "ошибка отправки SMS");
    unlock();
    act_result(1, ok);
    if (ok) {
        /* Журнал событий: SMS из интерфейса и из логики (LG_SMS_OUT). */
        char excerpt[64], evmsg[96];
        utf8_excerpt(excerpt, sizeof(excerpt), text, 48);
        snprintf(evmsg, sizeof(evmsg), "отправлено: %s", excerpt);
        eventlog_add(EVT_ACTION, to, "SMS", evmsg, 0);
    }
}

/* ------------------------------------------------------- цикл задачи */
static void handle_job(const modem_job_t *job)
{
    if (job->index > 0 && job->index < 60000) {
        ESP_LOGI(TAG, "delaying modem power by %d ms", job->index);
        vTaskDelay(pdMS_TO_TICKS(job->index));
    }
    switch (job->kind) {
    case JOB_POWER_ON:
        /* Новый явный запрос включения сбрасывает флаг прерывания; опрос —
         * нет, иначе поставленное в очередь «выключить» откладывалось бы бесконечно. */
        s_abort_hunt = false;
        if (power_on_sequence(true)) {
            probe_identity();
        }
        break;
    case JOB_POWER_OFF:
        power_off_sequence();
        break;
    case JOB_VBUS_RECOVER: {
        /* USB отключили. Плата переживает просадку 5 В на входном конденсаторе,
         * но SIM800 на миг теряет VBAT и — в отличие от ESP32 — сам не
         * запускается: ему нужен импульс PWRKEY. Короткий разрыв питания делает
         * состояние определённым (нет переключения PWRKEY на работающем модуле),
         * после чего модуль снова включается и загружается. */
        ESP_LOGW(TAG, "USB off: power-cycling the modem");
        at_log(0, "USB off: перезапуск модема");
        ppp_link_stop();
        cmux_stop();
        modem_rail(false);
        set_powered(false);
        set_state(MODEM_OFF);
        /* Модуль вот-вот потеряет PDP-контекст: сбрасываем устаревшее состояние
         * GPRS, чтобы автопереподключение могло заново открыть bearer. */
        lock();
        const bool gprs_was = s_info.gprs_attached;
        s_info.gprs_attached = false;
        s_info.gprs_state = MODEM_GPRS_OFF;
        copy_str(s_info.gprs_state_text, sizeof(s_info.gprs_state_text), "не подключено");
        copy_str(s_info.gprs_ip, sizeof(s_info.gprs_ip), "");
        unlock();
        if (gprs_was) {
            eventlog_add(EVT_DISCONNECT, "GPRS", "модем",
                         "потеряно (перезапуск модема из-за USB)", 0);
        }
        vTaskDelay(pdMS_TO_TICKS(1500));
        modem_rail(true);
        vTaskDelay(pdMS_TO_TICKS(800));
        modem_pwrkey_pulse();
        set_state(MODEM_POWERING);
        vTaskDelay(pdMS_TO_TICKS(6000));
        if (modem_handshake()) {
            probe_identity();
        }
        break;
    }
    case JOB_SETPIN: {
        const int pin = job->index;
        if (pin < 0 || pin > 39) {
            break;
        }
        gpio_config_t io = {
            .pin_bit_mask = (1ULL << pin),
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&io);
        gpio_set_level(pin, job->value);
        ESP_LOGW(TAG, "manual GPIO%d = %d", pin, job->value);
        break;
    }    case JOB_PULSE: {
        const int pin = job->index;
        if (pin < 0 || pin > 39) {
            break;
        }
        gpio_config_t io = {
            .pin_bit_mask = (1ULL << pin),
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&io);
        gpio_set_level(pin, 0);
        vTaskDelay(pdMS_TO_TICKS(job->ms > 0 ? job->ms : 1500));
        gpio_set_level(pin, 1);
        ESP_LOGW(TAG, "manual 1.5 s pulse on GPIO%d", pin);
        char msg[40];
        snprintf(msg, sizeof(msg), "pulse GPIO%d 1.5 s", pin);
        at_log(1, msg);
        vTaskDelay(pdMS_TO_TICKS(2000));
        break;
    }    case JOB_AT: {
        /* Ручная AT-команда со страницы: сырой обмен дублируется в
         * at.cmd / at.resp, чтобы терминал показывал именно то, что произошло. */
        char resp[256];
        const int64_t t0 = esp_timer_get_time();
        const int rc = at_cmd(job->text, resp, sizeof(resp), 3000);
        const uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
        lock();
        copy_str(s_info.at_cmd, sizeof(s_info.at_cmd), job->text);
        copy_str(s_info.at_resp, sizeof(s_info.at_resp), resp);
        s_info.at_ok = (rc == 0);
        s_info.at_ms = ms;
        unlock();
        ESP_LOGI(TAG, "AT %s -> rc=%d (%u ms)", job->text, rc, (unsigned)ms);
        break;
    }
    case JOB_VENDOR_BOOT: {
        /* PWRKEY — переключатель, а GPIO23 может и не отключать модуль на этом
         * клоне. Поэтому: импульс ключа, пауза, запрос AT; если молчит — ещё
         * импульс. Два импульса покрывают оба состояния, четыре дают запас. */
        uart_apply_pins(CFG_MODEM_TX_GPIO, CFG_MODEM_RX_GPIO);
        uart_set_baudrate(MODEM_UART, 115200);
        s_baud = 115200;
        gpio_set_level(CFG_MODEM_POWER_GPIO, 1);
        gpio_set_level(CFG_MODEM_RST_GPIO, 1);
        bool ok = false;
        for (int attempt = 0; attempt < 4 && !ok; attempt++) {
            at_log(0, "vendorboot: импульс PWRKEY, затем AT 115200");
            gpio_set_level(s_pwrkey_pin, 1);
            vTaskDelay(pdMS_TO_TICKS(100));
            gpio_set_level(s_pwrkey_pin, 0);
            vTaskDelay(pdMS_TO_TICKS(1000));
            gpio_set_level(s_pwrkey_pin, 1);
            vTaskDelay(pdMS_TO_TICKS(6000));
            rx_drop();
            for (int t = 0; t < 3 && !ok; t++) {
                char r[96];
                ok = at_cmd("AT", r, sizeof(r), 1000) == 0;
                if (!ok) {
                    vTaskDelay(pdMS_TO_TICKS(700));
                }
            }
        }
        at_log(1, ok ? "vendorboot: AT OK — модуль загрузился"
                     : "vendorboot: AT не ответил после 4 импульсов");
        set_state(ok ? MODEM_READY : MODEM_ERROR);
        set_powered(ok);
        if (ok) {
            probe_identity();
        }
        break;
    }
    case JOB_SNIFF: {
        /* Реальное прослушивание загрузки. RST (GPIO5) на схеме v1.4 не подключён,
         * поэтому импульс сброса ничего не делает; единственный способ заставить
         * модуль загрузиться — цикл питания плюс импульс PWRKEY. SIM800 печатает
         * "RDY" после загрузки, так что чистый текст здесь означает, что путь
         * TX модуля -> RX ESP32 и скорость в порядке, а мусор/тишина указывают
         * на преобразователь уровней или скорость. */
        const uint32_t baud = job->value > 0 ? (uint32_t)job->value : 115200;
        char msg[96];
        snprintf(msg, sizeof(msg), "sniff: рельс off/on + PWRKEY, слушаем %u", (unsigned)baud);
        at_log(0, msg);
        ppp_link_stop();
        cmux_stop();
        modem_rail(false);
        set_powered(false);
        vTaskDelay(pdMS_TO_TICKS(1200));
        modem_rail(true);
        vTaskDelay(pdMS_TO_TICKS(700));
        modem_pwrkey_pulse();
        uart_apply_pins(CFG_MODEM_TX_GPIO, CFG_MODEM_RX_GPIO);
        uart_set_baudrate(MODEM_UART, baud);
        s_baud = baud;
        gpio_set_pull_mode(CFG_MODEM_RX_GPIO, GPIO_PULLUP_ONLY);
        rx_drop();
        char hex[240];
        size_t used = 0;
        hex[0] = '\0';
        int n = 0;
        const int64_t deadline = esp_timer_get_time() + 9000000LL;
        while (esp_timer_get_time() < deadline && n < 40) {
            const int c = rx_char(50);
            if (c >= 0) {
                n++;
                if (used + 4 < sizeof(hex)) {
                    used += (size_t)snprintf(hex + used, sizeof(hex) - used, "%02X ", (unsigned)c);
                }
            }
        }
        if (n == 0) {
            snprintf(hex, sizeof(hex), "(тишина)");
        }
        lock();
        snprintf(s_info.at_cmd, sizeof(s_info.at_cmd), "SNIFF %u baud", (unsigned)baud);
        copy_str(s_info.at_resp, sizeof(s_info.at_resp), hex);
        s_info.at_ok = n > 0;
        s_info.at_ms = 9000;
        unlock();
        at_log(1, hex);
        ESP_LOGW(TAG, "sniff %u: %d bytes", (unsigned)baud, n);
        set_state(MODEM_POWERING);
        break;
    }
    case JOB_RAW: {        /* Сырой захват байт: единственный способ увидеть сломанный кадр UART
         * (один байт, мусор, неверная скорость) вместо разобранной строки.
         * `value` несёт явную скорость, чтобы можно было проверить каждый вариант напрямую. */
        uart_apply_pins(CFG_MODEM_TX_GPIO, CFG_MODEM_RX_GPIO);
        const uint32_t baud = job->value > 0 ? (uint32_t)job->value : s_baud;
        uart_set_baudrate(MODEM_UART, baud);
        rx_drop();
        if (job->text[0]) {
            at_write(job->text);
            at_write("\r\n");
        }
        const int want = job->ms > 0 ? job->ms : 1500;
        uint8_t buf[64];
        size_t n = 0;
        const int64_t deadline = esp_timer_get_time() + (int64_t)want * 1000;
        while (esp_timer_get_time() < deadline && n < sizeof(buf)) {
            const int c = rx_char(50);
            if (c >= 0) {
                buf[n++] = (uint8_t)c;
            }
        }
        char hex[240];
        size_t used = 0;
        hex[0] = '\0';
        for (size_t i = 0; i < n && used + 4 < sizeof(hex); i++) {
            used += (size_t)snprintf(hex + used, sizeof(hex) - used, "%02X ", buf[i]);
        }
        if (n == 0) {
            snprintf(hex, sizeof(hex), "(тишина)");
        }
        lock();
        snprintf(s_info.at_cmd, sizeof(s_info.at_cmd), "RAW '%.40s' @%u", job->text, (unsigned)baud);
        copy_str(s_info.at_resp, sizeof(s_info.at_resp), hex);
        s_info.at_ok = n > 0;
        s_info.at_ms = (uint32_t)want;
        unlock();
        ESP_LOGW(TAG, "raw '%s' @%u: %s", job->text, (unsigned)baud, hex);
        break;
    }
    case JOB_PROBE:
        /* Периодический повтор должен уметь запустить реально выключенный
         * модуль, но явный запрос выключения важнее: сразу отбрасываем опрос,
         * даём выполниться задаче OFF и оставляем питание выключенным. */
        if (s_abort_hunt || s_user_off) {
            break;
        }
        if (power_on_sequence(true)) {
            probe_identity();
        }
        break;
    case JOB_POWER_CYCLE:
        power_off_sequence();
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (power_on_sequence(true)) {
            probe_identity();
        }
        break;
    case JOB_RESET:
        hardware_reset();
        probe_identity();
        break;
    case JOB_REFRESH:
        if (s_info.powered) {
            probe_identity();
        } else {
            set_state(MODEM_OFF);
        }
        break;
    case JOB_SMS_LIST:
        job_sms_list();
        break;
    case JOB_SMS_SEND:
        job_sms_send(job->number, job->text);
        break;
    case JOB_SMS_READ: {
        char cmd[32];
        snprintf(cmd, sizeof(cmd), "AT+CMGR=%d", job->index);
        char resp[512];
        if (at_cmd(cmd, resp, sizeof(resp), 10000) == 0) {
            /* Показываем одно сообщение первым в списке. */
            lock();
            s_info.sms_count = 0;
            s_info.sms_unread = 0;
            unlock();
            sms_parse(resp);
        }
        break;
    }
    case JOB_SMS_DELETE: {
        char cmd[32];
        if (job->index <= 0) {
            copy_str(cmd, sizeof(cmd), "AT+CMGD=1,4");
        } else {
            snprintf(cmd, sizeof(cmd), "AT+CMGD=%d", job->index);
        }
        if (at_ok(cmd, 15000)) {
            job_sms_list();
        }
        break;
    }
    case JOB_CALL_DIAL: {
        char cmd[40];
        char num[24];
        s_call_busy = false;
        normalize_phone(job->number, num, sizeof(num));
        snprintf(cmd, sizeof(cmd), "ATD%s;", num[0] ? num : job->number);
        if (at_ok(cmd, 15000)) {
            call_set(MODEM_CALL_DIALING, "исходящий набор", job->number);
            act_result(2, true);
        } else {
            call_set(MODEM_CALL_ENDED, "не удалось набрать", job->number);
            act_result(2, false);
        }
        break;
    }
    case JOB_CALL_ANSWER:
        if (at_ok("ATA", 15000)) {
            call_set(MODEM_CALL_ACTIVE, "разговор", NULL);
            /* Распознавание DTMF нужно только в разговоре. */
            if (at_ok("AT+DDET=1", 3000)) {
                s_ddet_on = true;
            }
        }
        break;
    case JOB_CALL_HANGUP:
        at_ok("ATH", 10000);
        if (at_ok("AT+DDET=0", 3000)) {
            s_ddet_on = false;
        }
        call_set(MODEM_CALL_ENDED, "завершён", NULL);
        break;
    case JOB_USSD: {
        char cmd[80];
        snprintf(cmd, sizeof(cmd), "AT+CUSD=1,\"%s\",15", job->number);
        lock();
        copy_str(s_info.ussd_code, sizeof(s_info.ussd_code), job->number);
        unlock();
        ussd_set(MODEM_USSD_PENDING, "запрос отправлен");
        if (!at_ok(cmd, 10000)) {
            ussd_set(MODEM_USSD_ERROR, "модем отклонил USSD");
        }
        break;
    }
    case JOB_GPRS_UP:
        gprs_up(job->apn, job->user, job->pass);
        break;
    case JOB_GPRS_DOWN:
        gprs_down();
        break;
    case JOB_HTTP:
        http_get(job->url, job->post, job->body, 45000);
        break;
    case JOB_HTTP_TIME:
        http_time_fetch(false);   /* кнопка «Проверить» — только проверка, часы не меняет */
        break;
    }
}

/* Непрошеные строки, приходящие пока модем простаивает. */
static void poll_urc(void)
{
    char line[160];
    while (rx_line(line, sizeof(line), 0) > 0) {
        at_log(1, line);
        handle_urc(line);
    }
}

/* Держим в памяти SIM не более CFG_SMS_KEEP сообщений: при заполнении (~15–20)
 * новые SMS перестают приходить. Удаляем самые старые — по метке времени из
 * разобранного списка, а если меток нет, по наименьшему индексу. */
static void sms_trim_old(void)
{
    for (int guard = 0; guard < 20; guard++) {
        int used = 0;
        int del_index = 0;
        char best_ts[24] = "";
        lock();
        used = s_info.sms_used;
        if (used <= CFG_SMS_KEEP) {
            unlock();
            return;
        }
        for (int i = 0; i < s_info.sms_count; i++) {
            const char *ts = s_info.sms[i].ts;
            if (ts[0] && (!best_ts[0] || strcmp(ts, best_ts) < 0)) {
                copy_str(best_ts, sizeof(best_ts), ts);
                del_index = s_info.sms[i].index;
            }
        }
        if (del_index <= 0) {
            for (int i = 0; i < s_info.sms_count; i++) {
                if (del_index == 0 || s_info.sms[i].index < del_index) {
                    del_index = s_info.sms[i].index;
                }
            }
        }
        unlock();
        if (del_index <= 0) {
            del_index = 1;   /* список не разобран — хотя бы первый слот */
        }
        char cmd[32];
        snprintf(cmd, sizeof(cmd), "AT+CMGD=%d", del_index);
        ESP_LOGW(TAG, "SMS: %d > %d in SIM, deleting oldest (index %d)",
                 used, CFG_SMS_KEEP, del_index);
        if (!at_ok(cmd, 10000)) {
            return;
        }
        job_sms_list();
    }
}

static void modem_task(void *arg)
{
    (void)arg;
    int64_t last_poll = 0;
    int64_t last_retry = esp_timer_get_time();
    int64_t last_usb = 0;
    int64_t last_sms = esp_timer_get_time();
    int64_t last_call = 0;
    int usb_prev = -1;
    for (;;) {
        if (s_passthrough) {
            /* Теперь оба UART принадлежат задаче-мосту; к ним не лезем. */
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        ppp_event_service();
        modem_job_t job;
        if (xQueueReceive(s_queue, &job, pdMS_TO_TICKS(500)) == pdPASS) {
            lock();
            s_info.busy = true;
            unlock();
            handle_job(&job);
            lock();
            s_info.busy = false;
            unlock();
            last_poll = esp_timer_get_time();
            continue;
        }

        poll_urc();

        if (s_sms_reload) {
            s_sms_reload = false;
            job_sms_list();
        }

        /* Пока идёт звонок, состояние спрашиваем чаще общего опроса (ответ
         * собеседника/завершение), иначе AT+CLCC пойдёт только раз в 5 с. */
        if (s_info.powered && (s_info.call_state == MODEM_CALL_DIALING ||
                               s_info.call_state == MODEM_CALL_ACTIVE ||
                               s_info.call_state == MODEM_CALL_INCOMING) &&
            (esp_timer_get_time() - last_call) > 1000000LL) {
            last_call = esp_timer_get_time();
            probe_call_state();
        }

        /* Обновляем список SMS раз в минуту и не даём SIM заполниться:
         * держим в памяти не более CFG_SMS_KEEP сообщений (см. sms_trim_old). */
        if (s_info.powered && s_info.state == MODEM_READY &&
            (esp_timer_get_time() - last_sms) > 60000000LL) {
            last_sms = esp_timer_get_time();
            job_sms_list();
            sms_trim_old();
        }

        /* Через несколько секунд после пропажи USB: отвечает ли модуль ещё? */
        if (s_vbus_lost && !s_user_off) {
            const int64_t dt = esp_timer_get_time() - s_vbus_lost_us;
            if (dt > 2000000LL) {
                s_vbus_lost = false;
                if (dt < 60000000LL) {
                    char r[64];
                    if (at_cmd("AT", r, sizeof(r), 800) == 0) {
                        ESP_LOGW(TAG, "USB off: modem survived the rail dip");
                    } else {
                        ESP_LOGW(TAG, "USB off: modem lost VBAT, restarting it");
                        modem_job_t rec;
                        memset(&rec, 0, sizeof(rec));
                        rec.kind = JOB_VBUS_RECOVER;
                        xQueueSend(s_queue, &rec, 0);
                    }
                }
            }
        }

        /* Детект отключения USB: SIM800 на миг теряет питание и остаётся
         * выключенным, пока снова не дать импульс PWRKEY. Реагируем один раз на спад. */
        if ((esp_timer_get_time() - last_usb) > 1000000LL) {
            last_usb = esp_timer_get_time();
            const int usb = ip5306_usb_present();
            if (usb >= 0) {
                if (usb_prev != usb) {
                    /* Событие на фронте USB (в т.ч. первое чтение после загрузки). */
                    eventlog_add(usb ? EVT_CONNECT : EVT_DISCONNECT, "USB", "питание",
                                 usb ? "кабель подключён" : "кабель отключён", 0);
                    if (usb_prev == 1 && usb == 0 && !s_user_off) {
                        /* Даём модулю пару секунд, чтобы устояться, затем спрашиваем,
                         * выжил ли он: если AT отвечает, просадка питания была
                         * безвредной; если нет — он потерял VBAT и остаётся выключенным
                         * до импульса PWRKEY. */
                        s_vbus_lost = true;
                        s_vbus_lost_us = esp_timer_get_time();
                    }
                }
                usb_prev = usb;
            }
        }

        /* Если модуль только что поднялся (например, импульс PWRKEY завершился
         * после того, как рукопожатие сдалось), поймаем его на опросе: одного AT
         * на 115200 достаточно, чтобы понять, что он жив, затем идёт обычное рукопожатие. */
        if (!s_info.powered && !s_user_off &&
            (esp_timer_get_time() - last_poll) > (int64_t)CFG_MODEM_POLL_MS * 1000) {
            last_poll = esp_timer_get_time();
            if (modem_quick_ping() && modem_handshake()) {
                set_powered(true);
                set_state(MODEM_INIT);
                probe_identity();
            }
        }

        /* Модуль может быть выключен по причинам, неподконтрольным ESP32 (нет
         * батареи, PWRKEY переключён прошлой загрузкой). Тихо повторяем попытку,
         * вместо того чтобы навсегда остаться в «ошибке». */
        if (!s_info.powered && !s_user_off &&
            (esp_timer_get_time() - last_retry) > 300000000LL) {
            last_retry = esp_timer_get_time();
            modem_job_t retry;
            memset(&retry, 0, sizeof(retry));
            retry.kind = JOB_PROBE;
            xQueueSend(s_queue, &retry, 0);
        }

        if (s_info.powered && s_info.state != MODEM_OFF &&
            (esp_timer_get_time() - last_poll) > (int64_t)CFG_MODEM_POLL_MS * 1000) {
            probe_signal();
            probe_registration();
            probe_operator();
            probe_call_state();
            /* Звонок закончился сам (NO CARRIER) — DTMF-распознавание выключаем. */
            if (s_ddet_on && s_info.call_state != MODEM_CALL_ACTIVE) {
                if (at_ok("AT+DDET=0", 3000)) {
                    s_ddet_on = false;
                }
            }
            update_state_from_net();
            /* Модуль может потерять VBAT при отключении USB, пока бит заряда
             * IP5306 остаётся 1, поэтому детект по фронту USB это пропускает.
             * Ловим мёртвый модем здесь: если он перестал отвечать на AT, перезапускаем. */
            lock();
            const bool at_ok = s_info.at_ok;
            const modem_state_t poll_st = s_info.state;
            unlock();
            if (poll_st == MODEM_READY && !at_ok) {
                /* Модем перестал отвечать: сразу сбрасываем сетевые индикаторы. */
                lock();
                s_info.reg = 0;
                s_info.csq = 0;
                s_info.bars = 0;
                s_info.dbm = 0;
                copy_str(s_info.reg_text, sizeof(s_info.reg_text), "нет сети");
                copy_str(s_info.operator_name, sizeof(s_info.operator_name), "");
                s_info.gprs_reg = 0;
                unlock();
                set_state(MODEM_NO_NET);
                if (++s_poll_fail >= 2) {
                    s_poll_fail = 0;
                    ESP_LOGW(TAG, "modem unresponsive, restarting");
                    at_log(0, "модем не отвечает, перезапуск");
                    modem_job_t rec;
                    memset(&rec, 0, sizeof(rec));
                    rec.kind = JOB_RESET;
                    xQueueSend(s_queue, &rec, 0);
                }
            } else {
                s_poll_fail = 0;
            }
            /* PPP: если CONNECT получен, но IP так и не пришёл — сбросить попытку
             * (следующий проход авто-подключения попробует снова). */
            if (s_ppp_link_started && s_ppp_started_us &&
                !s_info.gprs_attached &&
                (esp_timer_get_time() - s_ppp_started_us) > 30000000LL) {
                ESP_LOGW(TAG, "PPP: no IP in 30 s, resetting link");
                ppp_link_stop();
                if (cmux_is_active()) {
                    (void)ppp_hangup_at();
                }
                cmux_set_ppp_route(false);
                rx_drop();
                ppp_restore_wifi_dns();
                s_ppp_route_on_ppp = false;
                gprs_set(MODEM_GPRS_ERROR, "PPP: нет IP (таймаут)");
            }
            /* Wi-Fi пропал/вернулся: переключить default netif и DNS между PPP и Wi-Fi. */
            if (s_info.gprs_attached && s_ppp_netif) {
                const bool wh = wifi_has_ip();
                if (!wh && !s_ppp_route_on_ppp) {
                    esp_netif_set_default_netif(s_ppp_netif);
                    esp_netif_set_dns_info(s_ppp_netif, ESP_NETIF_DNS_MAIN, &s_ppp_dns_main);
                    if (s_ppp_dns_bak.ip.u_addr.ip4.addr != 0) {
                        esp_netif_set_dns_info(s_ppp_netif, ESP_NETIF_DNS_BACKUP, &s_ppp_dns_bak);
                    }
                    s_ppp_route_on_ppp = true;
                    ESP_LOGI(TAG, "Wi-Fi down: default netif -> PPP");
                } else if (wh && s_ppp_route_on_ppp) {
                    ppp_restore_wifi_dns();
                    s_ppp_route_on_ppp = false;
                }
            }
            /* Автопереподключение GPRS, если пользователь оставил его включённым. */
            if (settings_gprs_auto()) {
                lock();
                const bool ready = (s_info.state == MODEM_READY);
                const bool attached2 = s_info.gprs_attached;
                const bool connecting2 = (s_info.gprs_state == MODEM_GPRS_CONNECTING);
                unlock();
                if (ready && !attached2 && !connecting2) {
                    sysdash_apn_cfg_t cfg;
                    settings_apn(&cfg);
                    modem_gprs_up(cfg.apn, cfg.user, cfg.pass);
                }
            }
            /* Блок логики CALL_IN ответил с ограничением времени: кладём трубку. */
            if (s_call_hangup_at_us && s_info.call_state == MODEM_CALL_ACTIVE &&
                esp_timer_get_time() >= s_call_hangup_at_us) {
                s_call_hangup_at_us = 0;
                modem_call_hangup();
            }
            last_poll = esp_timer_get_time();
        }
    }
}

/* ------------------------------------------------------------- публичное */
void modem_init(void)
{
    if (s_task_ready) {
        return;
    }
    /* Сообщаем метку RTC, оставшуюся от прошлой загрузки: если стоит, плату
     * перезагрузили прямо во время обмена по AT (след UART модема / сторожевого таймера). */
    static bool s_at_mark_reported;
    if (!s_at_mark_reported) {
        s_at_mark_reported = true;
        if (s_at_magic != AT_MARK_MAGIC) {
            s_at_magic = AT_MARK_MAGIC;
        } else {
            ESP_LOGW(TAG, "prev-boot AT mark: %s",
                     s_at_mark ? "BUSY <-- reset during AT" : "idle");
        }
        s_at_mark = 0;
    }
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        ESP_LOGE(TAG, "no mutex");
        return;
    }
    memset(&s_info, 0, sizeof(s_info));
    s_info.uart_baud = CFG_MODEM_BAUD;
    s_info.uart_tx = CFG_MODEM_TX_GPIO;
    s_info.uart_rx = CFG_MODEM_RX_GPIO;
    copy_str(s_info.state_text, sizeof(s_info.state_text), state_text(MODEM_OFF));
    s_info.gprs_state = MODEM_GPRS_OFF;
    copy_str(s_info.gprs_state_text, sizeof(s_info.gprs_state_text), "не подключено");
    s_info.sms_state = MODEM_SMS_IDLE;
    copy_str(s_info.sms_state_text, sizeof(s_info.sms_state_text), "не загружено");
    copy_str(s_info.ussd_text, sizeof(s_info.ussd_text), "");
    copy_str(s_info.http_state_text, sizeof(s_info.http_state_text), "не выполнялся");

    gpio_init();
    uart_init();
    cmux_init();

    s_queue = xQueueCreate(JOB_QUEUE_LEN, sizeof(modem_job_t));
    if (!s_queue) {
        ESP_LOGE(TAG, "no job queue");
        return;
    }
    if (xTaskCreate(modem_task, "modem", TASK_STACK, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no task");
        return;
    }
    s_task_ready = true;

    if (CFG_MODEM_AUTO_POWER) {
        /* Только опрос: импульс PWRKEY при каждой загрузке выключал бы работающий
         * модуль, потому что PWRKEY — переключатель. Импульс даёт явное действие
         * «включить» (и повтор выше).
         *
         * Задержка сделана намеренно: пусковой ток SIM800L (~2 А) ложится на
         * boost IP5306 и от батареи раньше просаживал всё питание. Три секунды
         * дают boost и входному конденсатору устояться. */
        modem_job_t probe;
        memset(&probe, 0, sizeof(probe));
        probe.kind = JOB_PROBE;
        probe.index = CFG_MODEM_POWER_DELAY_MS;
        xQueueSend(s_queue, &probe, 0);
    }
    ESP_LOGI(TAG, "SIM800L on uart%d tx=%d rx=%d, auto power %d", CFG_MODEM_UART,
             CFG_MODEM_TX_GPIO, CFG_MODEM_RX_GPIO, CFG_MODEM_AUTO_POWER);
}

/* Быстрые флаги состояния для движка логики (без полного снимка info). */
bool modem_is_powered(void)
{
    if (!s_lock) {
        return false;
    }
    lock();
    const bool v = s_info.powered;
    unlock();
    return v;
}

bool modem_is_gprs_connected(void)
{
    if (!s_lock) {
        return false;
    }
    lock();
    const bool v = s_info.gprs_attached;
    unlock();
    return v;
}

bool modem_ppp_get_ifname(char *out, size_t cap)
{
    if (!out || cap == 0) {
        return false;
    }
    out[0] = '\0';
    if (!s_info.gprs_attached || s_ppp_ifname[0] == '\0') {
        return false;
    }
    snprintf(out, cap, "%s", s_ppp_ifname);
    return true;
}

bool modem_is_sim_ready(void)
{
    if (!s_lock) {
        return false;
    }
    lock();
    const bool v = s_info.sim_ready;
    unlock();
    return v;
}

bool modem_is_ready(void)
{
    if (!s_lock) {
        return false;
    }
    lock();
    const bool v = s_info.powered && s_info.state == MODEM_READY;
    unlock();
    return v;
}

bool modem_is_sim_registered(void)
{
    if (!s_lock) {
        return false;
    }
    lock();
    const bool v = s_info.sim_ready && (s_info.reg == 1 || s_info.reg == 5);
    unlock();
    return v;
}

modem_call_state_t modem_call_state(void)
{
    if (!s_lock) {
        return MODEM_CALL_NONE;
    }
    lock();
    const modem_call_state_t v = s_info.call_state;
    unlock();
    return v;
}

bool modem_call_busy(void)
{
    return s_call_busy;
}

uint32_t modem_act_seq(void)
{
    if (!s_lock) {
        return 0;
    }
    lock();
    const uint32_t v = s_act_seq;
    unlock();
    return v;
}

void modem_get_action(uint32_t *seq, uint8_t *kind, bool *ok)
{
    if (!s_lock) {
        return;
    }
    lock();
    if (seq) {
        *seq = s_act_seq;
    }
    if (kind) {
        *kind = s_act_kind;
    }
    if (ok) {
        *ok = s_act_ok;
    }
    unlock();
}

void modem_get_info(modem_info_t *out)
{
    if (!out) {
        return;
    }
    if (!s_lock) {
        memset(out, 0, sizeof(*out));
        return;
    }
    lock();
    *out = s_info;
    out->log_count = s_log_count;
    out->log_seq = s_log_seq;
    /* Живые уровни управляющих линий модема: страница их показывает, и именно
     * с них начинают смотреть, когда модуль молчит. */
    out->pin_rail = gpio_get_level(CFG_MODEM_POWER_GPIO);
    out->pin_pwrkey = gpio_get_level(CFG_MODEM_PWRKEY_GPIO);
    out->pin_rst = gpio_get_level(CFG_MODEM_RST_GPIO);
    out->pin_dtr = gpio_get_level(CFG_MODEM_DTR_GPIO);
    for (uint16_t i = 0; i < s_log_count; i++) {
        const uint16_t idx = (uint16_t)((s_log_head + MODEM_AT_LOG - s_log_count + i) % MODEM_AT_LOG);
        out->log[i] = s_log[idx];
    }
    if (out->call_state == MODEM_CALL_DIALING || out->call_state == MODEM_CALL_ACTIVE ||
        out->call_state == MODEM_CALL_INCOMING) {
        if (out->call_since_s) {
            out->call_sec = (uptime_s() - out->call_since_s);
        }
    }
    unlock();
}

static esp_err_t enqueue(const modem_job_t *job)
{
    if (!s_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xQueueSend(s_queue, job, 0) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

static modem_job_t job_new(modem_job_kind_t kind)
{
    modem_job_t job;
    memset(&job, 0, sizeof(job));
    job.kind = kind;
    return job;
}

esp_err_t modem_power(bool on)
{
    if (!on) {
        /* Прерываем идущий поиск питания, чтобы задача выключения выполнилась
         * сразу, и не даём автоповтору снова включить модуль. */
        s_user_off = true;
        s_abort_hunt = true;
    } else {
        s_user_off = false;
        s_abort_hunt = false;
    }
    modem_job_t job = job_new(on ? JOB_POWER_ON : JOB_POWER_OFF);
    const esp_err_t err = enqueue(&job);
    if (err == ESP_OK) {
        eventlog_add(EVT_ACTION, "модем", "управление",
                     on ? "команда: включить модем" : "команда: выключить модем",
                     on ? 1 : 0);
    }
    return err;
}

esp_err_t modem_power_cycle(void)
{
    s_user_off = false;
    s_abort_hunt = true;
    modem_job_t job = job_new(JOB_POWER_CYCLE);
    const esp_err_t err = enqueue(&job);
    if (err == ESP_OK) {
        eventlog_add(EVT_ACTION, "модем", "управление", "команда: перезапуск модема", 0);
    }
    return err;
}

esp_err_t modem_reset(void)
{
    modem_job_t job = job_new(JOB_RESET);
    const esp_err_t err = enqueue(&job);
    if (err == ESP_OK) {
        eventlog_add(EVT_ACTION, "модем", "управление", "команда: сброс модема", 0);
    }
    return err;
}

esp_err_t modem_set_pin(int pin, int level)
{
    if (pin < 0 || pin > 39) {
        return ESP_ERR_INVALID_ARG;
    }
    modem_job_t job = job_new(JOB_SETPIN);
    job.index = pin;
    job.value = level ? 1 : 0;
    return enqueue(&job);
}

esp_err_t modem_probe_now(void)
{
    modem_job_t job = job_new(JOB_PROBE);
    return enqueue(&job);
}

/* Ручная AT-команда для AT-терминала страницы. Команда проверяется и
 * ставится в очередь; ответ появляется в следующем снимке /api/modem (at.*). */
esp_err_t modem_at(const char *cmd)
{
    if (!cmd || !cmd[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    modem_job_t job = job_new(JOB_AT);
    size_t n = 0;
    while (cmd[n] && n < sizeof(job.text) - 1 && cmd[n] != '\r' && cmd[n] != '\n') {
        job.text[n] = cmd[n];
        n++;
    }
    job.text[n] = '\0';
    if (n == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    return enqueue(&job);
}
/* Сырой захват UART для диагностики: при необходимости отправляет `cmd`, затем
 * выводит каждый принятый байт в hex за `ms` миллисекунд в at.resp. */
esp_err_t modem_sniff_now(int baud)
{
    modem_job_t job = job_new(JOB_SNIFF);
    job.value = baud;
    return enqueue(&job);
}

esp_err_t modem_vendor_boot(void)
{
    modem_job_t job = job_new(JOB_VENDOR_BOOT);
    return enqueue(&job);
}

esp_err_t modem_raw(int ms, const char *cmd, int baud)
{
    modem_job_t job = job_new(JOB_RAW);
    job.ms = ms;
    job.value = baud;
    if (cmd) {
        size_t n = 0;
        while (cmd[n] && n < sizeof(job.text) - 1 && cmd[n] != '\r' && cmd[n] != '\n') {
            job.text[n] = cmd[n];
            n++;
        }
        job.text[n] = '\0';
    }
    return enqueue(&job);
}

/* Немедленно снимает питание модема, без рукопожатия по AT (используется перед
 * общим выключением платы, чтобы модуль не спорил с линией 5 В). */
void modem_power_cut(void)
{
    gpio_set_level(CFG_MODEM_PWRKEY_GPIO, !s_pwrkey_press);
    ppp_link_stop();
    cmux_stop();
    modem_rail(false);
    set_powered(false);
    set_state(MODEM_OFF);
}

/* Мост UART для официального прошивальщика SIM800 (Flash_tool.exe). Протокол
 * загрузки проприетарный и живёт в том Windows-инструменте, поэтому плата просто
 * пересылает байты ПК <-> модем, точно как пример UpdateFirmware от LilyGO. */
static void passthrough_task(void *arg)
{
    (void)arg;
    ESP_LOGE(TAG, "=== UART PASSTHROUGH ON: PC(USB COM) <-> SIM800 @115200 ===");
    ESP_LOGE(TAG, "=== Run Flash_tool.exe, then press RESET on the board to exit ===");
    /* Держим линию TX UART0 тихой: любой байт ESP_LOG испортил бы инструмент на ПК. */
    esp_log_level_set("*", ESP_LOG_NONE);
    uart_set_baudrate(UART_NUM_0, 115200);
    uart_set_baudrate(MODEM_UART, 115200);
    uart_flush_input(UART_NUM_0);
    uart_flush_input(MODEM_UART);
    uint8_t b;
    const int64_t deadline = esp_timer_get_time() + 600LL * 1000000; /* 10 мин */
    while (esp_timer_get_time() < deadline) {
        int n = uart_read_bytes(UART_NUM_0, &b, 1, pdMS_TO_TICKS(2));
        if (n > 0) {
            uart_write_bytes(MODEM_UART, &b, 1);
        }
        n = uart_read_bytes(MODEM_UART, &b, 1, pdMS_TO_TICKS(2));
        if (n > 0) {
            uart_write_bytes(UART_NUM_0, &b, 1);
        }
    }
    s_passthrough = false;
    esp_log_level_set("*", ESP_LOG_INFO);
    ESP_LOGW(TAG, "UART passthrough ended (10 min timeout)");
    vTaskDelete(NULL);
}

esp_err_t modem_passthrough_start(int baud)
{
    (void)baud;   /* пока фиксированные 115200 */
    if (s_passthrough) {
        return ESP_OK;
    }
    s_passthrough = true;
    xTaskCreate(passthrough_task, "uart_bridge", 3072, NULL, 6, NULL);
    return ESP_OK;
}

esp_err_t modem_pulse_pin_ms(int pin, int ms)
{
    if (pin < 0 || pin > 39) {
        return ESP_ERR_INVALID_ARG;
    }
    modem_job_t job = job_new(JOB_PULSE);
    job.index = pin;
    job.ms = ms;
    return enqueue(&job);
}

esp_err_t modem_pulse_pin(int pin)
{
    return modem_pulse_pin_ms(pin, 1500);
}
esp_err_t modem_refresh(void)
{
    modem_job_t job = job_new(JOB_REFRESH);
    return enqueue(&job);
}

esp_err_t modem_sms_refresh(void)
{
    modem_job_t job = job_new(JOB_SMS_LIST);
    return enqueue(&job);
}

esp_err_t modem_sms_send(const char *to, const char *text)
{
    if (!to || !to[0] || !text) {
        return ESP_ERR_INVALID_ARG;
    }
    modem_job_t job = job_new(JOB_SMS_SEND);
    copy_str(job.number, sizeof(job.number), to);
    copy_str(job.text, sizeof(job.text), text);
    return enqueue(&job);
}

esp_err_t modem_sms_read(int index)
{
    if (index <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    modem_job_t job = job_new(JOB_SMS_READ);
    job.index = index;
    return enqueue(&job);
}

esp_err_t modem_sms_delete(int index)
{
    modem_job_t job = job_new(JOB_SMS_DELETE);
    job.index = index;
    return enqueue(&job);
}

esp_err_t modem_call_dial(const char *number)
{
    if (!number || !number[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    modem_job_t job = job_new(JOB_CALL_DIAL);
    copy_str(job.number, sizeof(job.number), number);
    return enqueue(&job);
}

esp_err_t modem_call_answer(void)
{
    modem_job_t job = job_new(JOB_CALL_ANSWER);
    return enqueue(&job);
}

esp_err_t modem_call_hangup(void)
{
    modem_job_t job = job_new(JOB_CALL_HANGUP);
    return enqueue(&job);
}

esp_err_t modem_ussd(const char *code)
{
    if (!code || !code[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    modem_job_t job = job_new(JOB_USSD);
    copy_str(job.number, sizeof(job.number), code);
    return enqueue(&job);
}

esp_err_t modem_gprs_up(const char *apn, const char *user, const char *pass)
{
    if (!apn || !apn[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    settings_set_gprs_auto(1);   /* запомнить: переподключиться после перезагрузки */
    modem_job_t job = job_new(JOB_GPRS_UP);
    copy_str(job.apn, sizeof(job.apn), apn);
    copy_str(job.user, sizeof(job.user), user ? user : "");
    copy_str(job.pass, sizeof(job.pass), pass ? pass : "");
    return enqueue(&job);
}

esp_err_t modem_gprs_down(void)
{
    settings_set_gprs_auto(0);
    modem_job_t job = job_new(JOB_GPRS_DOWN);
    return enqueue(&job);
}

esp_err_t modem_http(const char *url, bool post, const char *body)
{
    if (!url || !url[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    modem_job_t job = job_new(JOB_HTTP);
    copy_str(job.url, sizeof(job.url), url);
    copy_str(job.body, sizeof(job.body), body ? body : "");
    job.post = post;
    return enqueue(&job);
}

esp_err_t modem_http_time(void)
{
    modem_job_t job = job_new(JOB_HTTP_TIME);
    return enqueue(&job);
}

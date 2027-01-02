//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : bt_dash.c
//--------------------------------------------------------------
// Bluetooth LE (NimBLE): сопряжение пультов, обучение команд,
// «светофор» (ОТКРЫТЬ/ЗАКРЫТЬ/СТОП), собственный сервис NUS.
//
// Важно/ограничения:
//   - Только BLE (Classic/BR-EDR выключен) — пульты должны быть BLE.
//   - Сопряжение по SMP just-works, ключи в NVS (bond) — переживает
//     перезагрузку; заводской сброс стирает таблицу.
//   - BLE + Wi-Fi — основная причина IRAM 98 % (NimBLE + libc в IRAM).
//==============================================================
#include "bt_dash.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* FreeRTOS.h должен идти первым: заголовки порта NimBLE зависят от его конфигурации. */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "app_config.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "eventlog.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_hs_pvcy.h"
#include "host/util/util.h"
#include "host/ble_hs_adv.h"
#include "host/ble_store.h"
#include "host/ble_uuid.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "settings.h"

/* Мигание синим светодиодом живёт в main.c; стек Bluetooth лишь просит вспышку. */
void led_flash_ms(uint32_t ms);
/* Распознанная команда пульта также передаётся в граф логики (страница «Логика»). */
void logic_remote_event(uint8_t action);

static const char *TAG = "bt";

/* ESP-IDF поставляет хранилище bond'ов NimBLE без публичного заголовка для его
 * инициализации (её объявляют только тестовые приложения), поэтому объявляем здесь. */
extern void ble_store_config_init(void);

#define MAX_SUBS           CFG_BT_MAX_SUBSCRIBERS
#define MAX_LINKS          CFG_BT_MAX_CONNECTIONS
#define MAX_SEEN           48
#define MAX_BONDS          8
#define SCAN_SECONDS       8
#define PAIR_TIMEOUT_US    (25LL * 1000 * 1000)
#define CAPTURE_TIMEOUT_US (25LL * 1000 * 1000)
#define SEEN_FRESH_US      (120LL * 1000 * 1000)
#define MAX_PAYLOAD        64

/* Стандартная характеристика уровня заряда аккумулятора. */
#define BT_CHR_BATTERY BLE_UUID16_DECLARE(0x2A19)

/* Наш сервис дашборда: раскладка NUS, байты little-endian, как в эфире. */
static const ble_uuid128_t s_nus_svc = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0xf3, 0x93, 0xb5, 0x01, 0x00, 0x40, 0x6e, 0x6e);
static const ble_uuid128_t s_nus_rx = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0xf3, 0x93, 0xb5, 0x02, 0x00, 0x40, 0x6e, 0x6e);
static const ble_uuid128_t s_nus_tx = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0xf3, 0x93, 0xb5, 0x03, 0x00, 0x40, 0x6e, 0x6e);

static uint16_t s_tx_val_handle;
static uint8_t  s_own_addr_type;

/* ---- предварительные объявления ----------------------------------------- */
/* Объявлены до маленьких хелперов, которые уже их используют (паузы повторов,
 * именование, кеш bond'ов). */
static void lock(void);
static void unlock(void);
static bool str_bda(const char *addr, ble_addr_t *out);
static int  link_find_addr(const ble_addr_t *addr);
static int  link_find_text(const char *addr);
static int  link_find_conn(uint16_t conn);
static bool bt_learning_now(const char *addr, int64_t now_us);
static bool bond_present_locked(const ble_addr_t *peer);
static void bonds_refresh(void);
static int  gap_event(struct ble_gap_event *event, void *arg);
static int  on_gatt_dsc(uint16_t conn, const struct ble_gatt_error *err, uint16_t chr_val_handle,
                        const struct ble_gatt_dsc *dsc, void *arg);
static void bt_scan_kick(void);
static int  link_count(void);
static int  bond_count_cached(void);
static bool scan_seen_recently(void);
static bool link_live(const ble_addr_t *peer);
static int64_t seen_age_us(const char *addr);

/* ---- состояние ---------------------------------------------------------- */
static EXT_RAM_BSS_ATTR bt_status_t s_status;
static SemaphoreHandle_t s_lock;
static volatile bool s_synced;
static volatile bool s_scanning;
/* Номер поколения скана. Старый scan_task завершается, как только видит,
 * что поколение сменилось, даже если новый скан уже выставил s_scanning=true.
 * Без этого быстрые перезапуски оставляли задачи-зомби со стеком 4 КБ. */
static volatile uint32_t s_scan_gen;
static volatile bool s_scan_mode_active; /* true — явный активный поиск; false — пассивный фон */
static volatile bool s_clear_seen_pending;
static int64_t s_last_scan_us;
static int64_t s_last_kick_us;
static int64_t s_last_adv_us;      /* последняя обработанная реклама вообще */
static int64_t s_scan_started_us;  /* когда запущен текущий scan */
static int64_t s_last_conn_fail_us;
static int64_t s_last_action_us;
static int64_t s_missing_since_us;   /* первый тик, когда известное устройство не на связи */
static int64_t s_force_scan_until_us; /* явный scan, запрошенный со страницы */
static volatile bool s_scan_hold;
/* Bluetooth можно выключить со страницы: радио отдаётся Wi-Fi. */
static volatile bool s_bt_enabled = true;     /* открыт диалог добавления: scan до закрытия */
static int s_resolv_rc = -1;         /* результат настройки разрешения адресов пиров */

/* Запросы из других задач (HTTP), которые может выполнять только задача
 * обслуживания BLE: запуск GAP-процедур в другом месте вешает стек. */
static struct {
    bool pending;
    ble_addr_t peer;
} s_unpair_req;

/* Заводской сброс очищает и хранилище bond'ов: оставленные bond'ы давали
 * устройства, «спаренные» в стеке, но отсутствующие в таблице, поэтому их
 * нельзя было ни использовать, ни спарить заново. */
static volatile bool s_wipe_bonds;

/* Очередь подключений. Один слот терял устройства: когда два пульта
 * просыпаются одновременно, второй запрос перезаписывал первый, и это
 * устройство ждало следующей рекламы — до пары секунд или до нажатия кнопки. */
#define CONN_QUEUE_LEN 4
static struct {
    ble_addr_t peer[CONN_QUEUE_LEN];
    int count;
} s_conn_q;

/* Истина, пока выполняется connect_now(): только это должно сдерживать scan.
 * Непустая очередь НЕ должна останавливать scan, иначе недоступный пир держит
 * очередь занятой вечно и радио перестаёт слушать. */
static volatile bool s_connecting;
/* Истина, пока идёт GAP-процедура подключения: два запуска одновременно
 * отклоняются с EALREADY, и второе устройство терялось. */
static volatile bool s_conn_inflight;
static volatile int64_t s_last_conn_try_us;  /* ограничение частоты попыток подключения */
static volatile int64_t s_conn_started_us;    /* когда начата текущая попытка */
/* Сигнал при постановке подключения в очередь, чтобы задача обслуживания
 * реагировала сразу, а не ждала своего тика: мышь рекламируется несколько
 * десятков миллисекунд после пробуждения. */
static SemaphoreHandle_t s_wake;

/* Когда scan останавливается намеренно (для подключения, освобождения радио,
 * очистки фильтра дубликатов контроллера), реклама из умирающего scan ещё
 * мгновение приходит. Без этой метки «спасатель рекламы в простое» принимал её
 * за доказательство живого scan и снова ставил флаг — радио ничего не делало,
 * пока все считали, что идёт сканирование. */
static volatile int64_t s_scan_stopped_us;

/* Ставит запрос на подключение в очередь; безопасно из любой задачи. Дубликаты
 * игнорируются, а полная очередь вытесняет самую старую запись (она вернётся
 * со следующей рекламой). */
static void conn_queue_push(const ble_addr_t *peer);
static bool conn_queue_pop(ble_addr_t *out);
static bool conn_queue_has(const ble_addr_t *peer);

/* Пауза переподключения на устройство: одно недоступное не должно блокировать остальные. */
#define MAX_RETRY 8
static struct {
    char addr[18];
    int64_t next_us;
    int fails;
    uint8_t alt_tried;   /* уже пробовали с противоположным типом адреса */
} s_retry[MAX_RETRY];

static bool retry_ready(const char *addr)
{
    const int64_t now = esp_timer_get_time();
    int free_slot = -1;
    for (int i = 0; i < MAX_RETRY; i++) {
        if (s_retry[i].addr[0] && strcmp(s_retry[i].addr, addr) == 0) {
            return now >= s_retry[i].next_us;
        }
        if (free_slot < 0 && !s_retry[i].addr[0]) {
            free_slot = i;
        }
    }
    if (free_slot >= 0) {
        snprintf(s_retry[free_slot].addr, sizeof(s_retry[free_slot].addr), "%s", addr);
        s_retry[free_slot].next_us = 0;
    }
    return true;
}

static void retry_pace(const char *addr, int seconds)
{
    const int64_t now = esp_timer_get_time();
    for (int i = 0; i < MAX_RETRY; i++) {
        if (s_retry[i].addr[0] && strcmp(s_retry[i].addr, addr) == 0) {
            s_retry[i].next_us = now + (int64_t)seconds * 1000000LL;
            return;
        }
    }
}

static void retry_pace_ms(const char *addr, int ms)
{
    const int64_t now = esp_timer_get_time();
    for (int i = 0; i < MAX_RETRY; i++) {
        if (s_retry[i].addr[0] && strcmp(s_retry[i].addr, addr) == 0) {
            s_retry[i].next_us = now + (int64_t)ms * 1000LL;
            return;
        }
    }
}

/* Устройство, которое постоянно отклоняет подключение, уже не помнит свой bond.
 * Удаляем нашу копию, только когда пир действительно активен (рекламируется) и
 * продолжает отказывать — иначе просто спящее устройство потеряло бы пару. */
static void note_connect_fail(const char *addr, int status)
{
    if (!addr || !addr[0]) {
        return;
    }
    int fails = 1;
    uint8_t *alt = NULL;
    for (int i = 0; i < MAX_RETRY; i++) {
        if (s_retry[i].addr[0] && strcmp(s_retry[i].addr, addr) == 0) {
            s_retry[i].fails++;
            fails = s_retry[i].fails;
            alt = &s_retry[i].alt_tried;
            break;
        }
    }
    ble_addr_t peer;
    if (!str_bda(addr, &peer)) {
        return;
    }
    lock();
    const bool bonded = bond_present_locked(&peer);
    unlock();

    /* 0x0D пир отклонил, 0x05 ошибка аутентификации, 0x06 нет PIN: у пульта
     * больше нет наших ключей. Ожидание шести отказов означало, что проснувшийся
     * пульт так и не переподключался, поэтому устаревший bond удаляется сразу, а
     * следующая попытка спарит заново. */
    const bool rejects_bond = (status == 0x0D || status == 0x05 || status == 0x06);
    if (bonded && rejects_bond && fails >= 2) {
        ESP_LOGW(TAG, "peer %s rejects us (0x%02x): dropping stale bond", addr, status);
        ble_gap_unpair(&peer);
        ble_store_util_delete_peer(&peer);
        bonds_refresh();
        eventlog_add(EVT_DISCONNECT, addr, "BLE", "пара устарела — сопряжение заново", -1);
        for (int i = 0; i < MAX_RETRY; i++) {
            if (s_retry[i].addr[0] && strcmp(s_retry[i].addr, addr) == 0) {
                s_retry[i].fails = 0;
                s_retry[i].alt_tried = 0;
            }
        }
        /* Спарить заново при следующей попытке, не дожидаясь нажатия кнопки. */
        conn_queue_push(&peer);
        return;
    }

    /* 0x02/0x3E у спаренного пира обычно означает неверный тип адреса; один раз
     * пробуем противоположный, а не объявляем устройство недоступным. */
    if (bonded && !rejects_bond && alt && !*alt) {
        *alt = 1;
        peer.type = (peer.type == BLE_ADDR_PUBLIC) ? BLE_ADDR_RANDOM : BLE_ADDR_PUBLIC;
        conn_queue_push(&peer);
        ESP_LOGI(TAG, "retrying %s with address type %d", addr, (int)peer.type);
        return;
    }

    if (fails < 6) {
        return;
    }
    if (seen_age_us(addr) > 60LL * 1000 * 1000) {
        /* Не рекламируется: ничто не доказывает, что пара пропала. */
        return;
    }
    if (bonded) {
        ESP_LOGW(TAG, "peer %s rejected %d connects while advertising: drop stale bond", addr, fails);
        ble_gap_unpair(&peer);
        ble_store_util_delete_peer(&peer);
        bonds_refresh();
        eventlog_add(EVT_DISCONNECT, addr, "BLE", "устройство потеряло пару — сопрягите заново", -1);
    }
}
static EXT_RAM_BSS_ATTR char s_ble_name[32];

typedef struct {
    bool used;
    /* Флаг used означает, что слот занят (подключение может быть в процессе);
     * "live" — что связь действительно поднялась. HCI-хэндл этого не скажет:
     * handle 0 — вполне валидное подключение и выдаётся первым после каждого
     * сброса контроллера, поэтому "conn != 0" показывал живой пульт как просто
     * "рядом" и прятал его от всех путей terminate/status. */
    bool live;
    uint16_t conn;
    ble_addr_t addr;
    bool encrypted;
    bool bonded;
    int8_t rssi;
    bool has_battery;
    uint8_t battery;
    uint16_t battery_handle;
    uint16_t subscribed;
    uint16_t svc_end;
    uint32_t events;
    uint32_t last_event_s;
    int64_t conn_us;            /* когда поднялась связь, для фильтра флапов */
    int64_t conn_event_us;      /* последнее опубликованное событие "connected" */
    int64_t last_rx_us;         /* последняя нотификация от этого пира */
    int64_t last_fire_us;       /* последняя принятая команда от этого пира */
    int64_t adv_us;             /* когда услышали рекламу, вызвавшую подключение */
    ble_addr_t id_addr;         /* bonded-идентичность (стабильна при ротации RPA) */
    char id_text[18];
} link_t;
/* Контекст задач BLE/HTTP, не ISR и не DMA => в PSRAM (освобождает ~8 КБ
 * внутренней RAM и не тормозит BLE). На время OTA BLE полностью останавливается
 * через bt_set_enabled(false)+bt_wait_quiescent(), поэтому его колбэки больше
 * не обращаются к этим PSRAM-данным при отключённом кэше flash. */
static EXT_RAM_BSS_ATTR link_t s_links[MAX_LINKS];

/* Слот связи переиспользуется, как только пир засыпает, и вместе с ним
 * пропадают счётчик "events" и время последнего отчёта — ровно тогда, когда они
 * нужны таблице ("было N с назад" рядом со спящим пультом). Храним счётчики по
 * стабильному identity-адресу, вне времени жизни связи. */
typedef struct {
    bool used;
    char id[18];
    uint32_t events;
    uint32_t last_s;
} linkhist_t;
static EXT_RAM_BSS_ATTR linkhist_t s_hist[SYS_MAX_BT_DEVICES];

static linkhist_t *hist_find(const char *id)
{
    if (!id || !id[0]) {
        return NULL;
    }
    for (int i = 0; i < SYS_MAX_BT_DEVICES; i++) {
        if (s_hist[i].used && strcasecmp(s_hist[i].id, id) == 0) {
            return &s_hist[i];
        }
    }
    return NULL;
}

static linkhist_t *hist_get(const char *id)
{
    if (!id || !id[0]) {
        return NULL;
    }
    linkhist_t *h = hist_find(id);
    if (h) {
        return h;
    }
    for (int i = 0; i < SYS_MAX_BT_DEVICES; i++) {
        if (!s_hist[i].used) {
            memset(&s_hist[i], 0, sizeof(s_hist[i]));
            s_hist[i].used = true;
            snprintf(s_hist[i].id, sizeof(s_hist[i].id), "%s", id);
            return &s_hist[i];
        }
    }
    return NULL;
}

typedef struct {
    bool used;
    uint16_t conn;
} sub_t;
static sub_t s_subs[MAX_SUBS];

typedef struct {
    bool used;
    ble_addr_t addr;
    char text[18];
    char name[24];
    int8_t rssi;
    uint8_t addr_type;
    bool connectable;
    /* Мышь, сменившая приватный адрес, остаётся той же мышью: сервис HID и
     * appearance "mouse" идентифицируют её, когда адрес уже нет. */
    uint16_t appearance;
    bool hid;
    int64_t seen_us;
} seen_t;
static EXT_RAM_BSS_ATTR seen_t s_seen[MAX_SEEN];

static ble_addr_t s_bonds[MAX_BONDS];

/* Рекламные имена, сохранённые после того, как пир перестал рекламироваться
 * (bonded-устройство больше не рекламируется, но дашборд должен показывать
 * его имя). */
static EXT_RAM_BSS_ATTR struct {
    char addr[18];
    char name[24];
} s_names[MAX_SEEN];
static int s_bond_count;

static EXT_RAM_BSS_ATTR struct {
    bool active;
    ble_addr_t peer;
    char addr[18];
    uint16_t conn;
    bt_pair_state_t state;
    char error[96];
    int64_t started_us;
} s_pair;

static EXT_RAM_BSS_ATTR struct {
    bool active;
    ble_addr_t peer;
    char addr[18];
    uint8_t state;      /* 1 — взведено, 2 — готово, 3 — таймаут */
    char value[MAX_PAYLOAD + 1];
    char hex[MAX_PAYLOAD * 3 + 1];
    int64_t started_us;
} s_cap;

/* Активная запись кода в веб-интерфейсе: команды этого пульта временно не
 * выполняются (иначе перезапись кнопки запускает старые действия). */
static char s_learn_addr[18];
static int64_t s_learn_until_us;

static struct {
    uint8_t action;
    bool matched;
    uint32_t seq;
    uint32_t uptime_s;
    char addr[18];
    char device[40];
} s_light;

/* Каждая сырая нотификация, чтобы пользователь мог нажать кнопку и прочитать
 * payload потом, без гонки с окном захвата. */
#define LAST_PAYLOADS BT_LAST_PAYLOADS
static EXT_RAM_BSS_ATTR struct {
    last_payload_t item[LAST_PAYLOADS];
    int count;
    int next;
} s_last;
static unsigned seq_next = 1;

/* ---- хелперы ------------------------------------------------------------ */
static uint32_t uptime_s(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000LL);
}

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

static void bda_str(const ble_addr_t *a, char *out, size_t n)
{
    snprintf(out, n, "%02X:%02X:%02X:%02X:%02X:%02X", a->val[5], a->val[4], a->val[3], a->val[2],
             a->val[1], a->val[0]);
}

static bool str_bda(const char *addr, ble_addr_t *out)
{
    unsigned v[6];
    if (!addr || sscanf(addr, "%02x:%02x:%02x:%02x:%02x:%02x", &v[0], &v[1], &v[2], &v[3], &v[4],
                        &v[5]) != 6) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->type = BLE_ADDR_PUBLIC;
    for (int i = 0; i < 6; i++) {
        out->val[5 - i] = (uint8_t)v[i];
    }
    return true;
}

static bool addr_same(const char *a, const char *b)
{
    return a && b && strcasecmp(a, b) == 0;
}

static bool bda_same(const ble_addr_t *a, const ble_addr_t *b);

/* Тип адреса важен: большинство современных устройств рекламируют случайный
 * адрес, и подключение к нему как к "public" пир молча отклоняет. */
static bool str_bda_type(const char *addr, uint8_t type, ble_addr_t *out)
{
    if (!str_bda(addr, out)) {
        return false;
    }
    out->type = type;
    return true;
}

/* Лучший известный тип адреса для пира: живая реклама, затем сохранённая запись. */
uint8_t bt_addr_type(const char *addr)
{
    lock();
    for (int i = 0; i < MAX_SEEN; i++) {
        if (s_seen[i].used && addr_same(s_seen[i].text, addr)) {
            const uint8_t t = s_seen[i].addr_type;
            unlock();
            return t;
        }
    }
    ble_addr_t peer;
    if (str_bda(addr, &peer)) {
        for (int i = 0; i < s_bond_count; i++) {
            if (bda_same(&s_bonds[i], &peer)) {
                const uint8_t t = s_bonds[i].type;
                unlock();
                return t;
            }
        }
    }
    unlock();
    sysdash_device_t dev;
    if (settings_find_device(addr, &dev) >= 0 && dev.addr_type != 0) {
        return dev.addr_type;
    }
    if (str_bda(addr, &peer)) {
        /* Статические или разрешимые случайные адреса всегда имеют два старших
         * бита в старшем байте. */
        if ((peer.val[5] & 0xC0) != 0) {
            return BLE_ADDR_RANDOM;
        }
    }
    return BLE_ADDR_PUBLIC;
}
static bool bda_same(const ble_addr_t *a, const ble_addr_t *b)
{
    /* Сохранённый тип может отличаться (подсказка public против рекламируемого
     * random), поэтому пира идентифицируют шесть байт адреса. */
    return memcmp(a->val, b->val, 6) == 0;
}

/* ---- очередь ожидающих подключений -------------------------------------- */
static void conn_queue_push(const ble_addr_t *peer)
{
    lock();
    for (int i = 0; i < s_conn_q.count; i++) {
        if (bda_same(&s_conn_q.peer[i], peer)) {
            unlock();
            return;
        }
    }
    if (s_conn_q.count >= CONN_QUEUE_LEN) {
        for (int i = 1; i < CONN_QUEUE_LEN; i++) {
            s_conn_q.peer[i - 1] = s_conn_q.peer[i];
        }
        s_conn_q.count = CONN_QUEUE_LEN - 1;
    }
    s_conn_q.peer[s_conn_q.count++] = *peer;
    const bool wake = (s_wake != NULL);
    unlock();
    if (wake) {
        /* Без ожидания: задача обслуживания просыпается сразу. */
        xSemaphoreGive(s_wake);
    }
}

/* Возвращает запрос в очередь БЕЗ пробуждения задачи обслуживания. Вызывается из
 * самой задачи: пробуждение оттуда давало тугой цикл (11 "connecting now" за
 * 38 мс), который забивал контроллер EBUSY и замораживал все подключения. */
static void conn_queue_push_quiet(const ble_addr_t *peer)
{
    lock();
    for (int i = 0; i < s_conn_q.count; i++) {
        if (bda_same(&s_conn_q.peer[i], peer)) {
            unlock();
            return;
        }
    }
    if (s_conn_q.count >= CONN_QUEUE_LEN) {
        for (int i = 1; i < CONN_QUEUE_LEN; i++) {
            s_conn_q.peer[i - 1] = s_conn_q.peer[i];
        }
        s_conn_q.count = CONN_QUEUE_LEN - 1;
    }
    s_conn_q.peer[s_conn_q.count++] = *peer;
    unlock();
}

static bool conn_queue_pop(ble_addr_t *out)
{
    bool got = false;
    lock();
    if (s_conn_q.count > 0) {
        *out = s_conn_q.peer[0];
        for (int i = 1; i < s_conn_q.count; i++) {
            s_conn_q.peer[i - 1] = s_conn_q.peer[i];
        }
        s_conn_q.count--;
        got = true;
    }
    unlock();
    return got;
}

static bool conn_queue_has(const ble_addr_t *peer)
{
    bool found = false;
    lock();
    for (int i = 0; i < s_conn_q.count; i++) {
        if (bda_same(&s_conn_q.peer[i], peer)) {
            found = true;
            break;
        }
    }
    unlock();
    return found;
}

static void hex_of(const uint8_t *data, size_t len, char *out, size_t out_size)
{
    static const char *digits = "0123456789ABCDEF";
    size_t o = 0;
    for (size_t i = 0; i < len && o + 4 < out_size; i++) {
        out[o++] = digits[data[i] >> 4];
        out[o++] = digits[data[i] & 0x0F];
        if (i + 1 < len) {
            out[o++] = ' ';
        }
    }
    out[o] = '\0';
}

static void printable_of(const uint8_t *data, size_t len, char *out, size_t out_size)
{
    size_t n = len < out_size - 1 ? len : out_size - 1;
    memcpy(out, data, n);
    while (n > 0 && (out[n - 1] == '\0' || out[n - 1] == '\r' || out[n - 1] == '\n' ||
                     out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    for (size_t i = 0; i < n; i++) {
        if ((unsigned char)out[i] < 0x20) {
            out[i] = ' ';
        }
    }
    out[n] = '\0';
}

/* Копирует текст, никогда не разрывая UTF-8: обрезанное русское слово иначе
 * сделало бы JSON-сообщение об ошибке невалидным UTF-8. */
static void utf8_copy(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0) {
        return;
    }
    size_t n = strlen(src ? src : "");
    if (n >= dst_size) {
        n = dst_size - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}
static void name_remember(const char *addr, const char *name)
{
    if (!addr || !name || !name[0]) {
        return;
    }
    lock();
    int free_slot = -1;
    for (int i = 0; i < MAX_SEEN; i++) {
        if (s_names[i].addr[0] && addr_same(s_names[i].addr, addr)) {
            snprintf(s_names[i].name, sizeof(s_names[i].name), "%s", name);
            unlock();
            return;
        }
        if (free_slot < 0 && !s_names[i].addr[0]) {
            free_slot = i;
        }
    }
    if (free_slot >= 0) {
        snprintf(s_names[free_slot].addr, sizeof(s_names[free_slot].addr), "%s", addr);
        snprintf(s_names[free_slot].name, sizeof(s_names[free_slot].name), "%s", name);
    }
    unlock();

    /* Устройство, сохранённое до того, как стало известно имя, носит адрес вместо
     * имени; заменяем его, когда появляется настоящее. */
    if (strcasecmp(name, addr) != 0) {
        sysdash_device_t dev;
        if (settings_find_device(addr, &dev) == 0 &&
            (dev.name[0] == 0 || strcasecmp(dev.name, dev.addr) == 0)) {
            snprintf(dev.name, sizeof(dev.name), "%s", name);
            settings_save_device(&dev);
        }
    }
}

static void name_lookup(const char *addr, char *out, size_t out_size)
{
    out[0] = '\0';
    /* Намеренно без блокировки: device_label() вызывается, когда BT-мьютекс уже
     * занят, а он не рекурсивный (второй захват приводит к взаимной блокировке — deadlock). */
    for (int i = 0; i < MAX_SEEN; i++) {
        if (s_names[i].addr[0] && addr_same(s_names[i].addr, addr)) {
            snprintf(out, out_size, "%s", s_names[i].name);
            break;
        }
    }
}
static void device_label(const char *addr, char *out, size_t out_size)
{
    sysdash_device_t dev;
    if (settings_find_device(addr, &dev) >= 0) {
        if (dev.name[0]) {
            snprintf(out, out_size, "%s", dev.name);
            return;
        }
        if (dev.adv_name[0]) {
            snprintf(out, out_size, "%s", dev.adv_name);
            return;
        }
    }
    for (int i = 0; i < MAX_SEEN; i++) {
        if (s_seen[i].used && addr_same(s_seen[i].text, addr) && s_seen[i].name[0]) {
            snprintf(out, out_size, "%s", s_seen[i].name);
            return;
        }
    }
    char cached[24];
    name_lookup(addr, cached, sizeof(cached));
    if (cached[0]) {
        snprintf(out, out_size, "%s", cached);
        return;
    }
    snprintf(out, out_size, "%s", addr);
}

/* ---- bond'ы ------------------------------------------------------------- */
/* Вызывающий должен держать блокировку. */
static bool bond_present_locked(const ble_addr_t *peer)
{
    for (int i = 0; i < s_bond_count; i++) {
        if (bda_same(&s_bonds[i], peer)) {
            return true;
        }
    }
    return false;
}

static void bonds_refresh(void)
{
    ble_addr_t list[MAX_BONDS];
    int count = 0;
    if (ble_store_util_bonded_peers(list, &count, MAX_BONDS) != 0) {
        count = 0;
    }
    lock();
    s_bond_count = count;
    memcpy(s_bonds, list, sizeof(ble_addr_t) * (size_t)count);
    s_status.bonded = (uint8_t)count;
    unlock();
    ESP_LOGI(TAG, "%d bond(s) stored", count);
}

bool bt_is_bonded(const char *addr)
{
    ble_addr_t peer;
    if (!str_bda_type(addr, bt_addr_type(addr), &peer)) {
        return false;
    }
    lock();
    bool found = bond_present_locked(&peer);
    unlock();
    if (found) {
        return true;
    }
    const int idx = link_find_addr(&peer);
    if (idx >= 0 && s_links[idx].bonded) {
        return true;
    }
    /* Здесь намеренно нет bonds_refresh(): функция вызывается из HTTP-задачи, а
     * вызов API хоста NimBLE, пока host-задача выполняет свои колбэки, даёт
     * взаимную блокировку. Кеш обновляет host-задача. */
    return false;
}

/* ---- увиденные устройства ----------------------------------------------- */
static seen_t *seen_slot(const char *text)
{
    for (int i = 0; i < MAX_SEEN; i++) {
        if (s_seen[i].used && addr_same(s_seen[i].text, text)) {
            return &s_seen[i];
        }
    }
    for (int i = 0; i < MAX_SEEN; i++) {
        if (!s_seen[i].used) {
            memset(&s_seen[i], 0, sizeof(s_seen[i]));
            s_seen[i].used = true;
            snprintf(s_seen[i].text, sizeof(s_seen[i].text), "%s", text);
            return &s_seen[i];
        }
    }
    return NULL;
}

/* Когда таблица полна, вытесняем самую слабую запись, от которой ничего не
 * зависит, чтобы сильного ближнего рекламодателя не игнорировали из-за дальнего. */
static void seen_make_room(int8_t rssi)
{
    int victim = -1;
    int8_t weakest = -128;
    for (int i = 0; i < MAX_SEEN; i++) {
        if (!s_seen[i].used) {
            return;
        }
        const bool busy = link_find_text(s_seen[i].text) >= 0;
        if (busy) {
            continue;
        }
        if (s_seen[i].rssi > weakest) {
            weakest = s_seen[i].rssi;
            victim = i;
        }
    }
    if (victim >= 0 && rssi > weakest + 6) {
        memset(&s_seen[victim], 0, sizeof(s_seen[victim]));
    }
}

/* ---- связи -------------------------------------------------------------- */
static int link_find_conn(uint16_t conn)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        if (s_links[i].used && s_links[i].live && s_links[i].conn == conn) {
            return i;
        }
    }
    return -1;
}

static int link_find_addr(const ble_addr_t *addr)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        if (s_links[i].used && bda_same(&s_links[i].addr, addr)) {
            return i;
        }
    }
    return -1;


}

/* То же, что link_find_addr(), но ещё сверяет bonded identity-адрес: пульт,
 * меняющий разрешимый адрес (RPA), числится под адресом подключения, а
 * сохранённое устройство хранит identity-адрес. Без проверки обоих живой пульт
 * показывался просто "рядом". */
static int link_find_identity(const ble_addr_t *peer)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        if (!s_links[i].used) {
            continue;
        }
        if (bda_same(&s_links[i].addr, peer)) {
            return i;
        }
        /* Сравниваем только 6 байт: у сохранённого устройства тип адреса
         * (public или random) может отличаться от живой идентичности. */
        if (memcmp(s_links[i].id_addr.val, peer->val, 6) == 0) {
            return i;
        }
        if (memcmp(s_links[i].addr.val, peer->val, 6) == 0) {
            return i;
        }
    }
    return -1;
}
static int link_find_text(const char *addr)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        char t[18];
        if (!s_links[i].used) {
            continue;
        }
        bda_str(&s_links[i].addr, t, sizeof(t));
        if (addr_same(t, addr)) {
            return i;
        }
    }
    return -1;
}

/* Установленные связи и известные bond'ы: по ним решаем, нужен ли scan. */
static int link_count(void)
{
    int n = 0;
    lock();
    for (int i = 0; i < MAX_LINKS; i++) {
        if (s_links[i].used && s_links[i].live) {
            n++;
        }
    }
    unlock();
    return n;
}

static int bond_count_cached(void)
{
    lock();
    const int n = s_bond_count;
    unlock();
    return n;
}

static int link_free(void)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        if (!s_links[i].used) {
            return i;
        }
    }
    /* Нет свободного слота: слот без подключения — балласт, его забираем, иначе
     * несколько неудачных попыток навсегда исчерпают таблицу. */
    for (int i = 0; i < MAX_LINKS; i++) {
        if (s_links[i].used && !s_links[i].live) {
            return i;
        }
    }
    return -1;
}

/* Запись связи, которая действительно несёт подключение. Записи, оставшиеся от
 * неудачной попытки (used, conn == 0), не должны блокировать новую. */
static bool link_live(const ble_addr_t *peer)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        if (s_links[i].used && s_links[i].live &&
            (bda_same(&s_links[i].addr, peer) ||
             (s_links[i].id_text[0] && s_links[i].id_addr.type != 0xFF &&
              memcmp(s_links[i].id_addr.val, peer->val, 6) == 0))) {
            return true;
        }
    }
    return false;
}

/* Возраст последнего обнаружения адреса в микросекундах (INT64_MAX = никогда). */
static int64_t seen_age_us(const char *addr)
{
    const int64_t now = esp_timer_get_time();
    int64_t age = INT64_MAX;
    for (int i = 0; i < MAX_SEEN; i++) {
        if (s_seen[i].used && addr_same(s_seen[i].text, addr)) {
            const int64_t a = now - s_seen[i].seen_us;
            if (a < age) {
                age = a;
            }
        }
    }
    return age;
}

/* Занимает слот связи и начинает подключение с настоящим типом адреса пира.
 * Используется ручным подключением, сопряжением и циклом переподключения. */
/* Подключение, запущенное, пока сканер ещё останавливается, никогда не
 * завершается, поэтому запрос откладывается и выполняется из DISC_COMPLETE. */
static struct {
    bool pending;
    ble_addr_t peer;
} s_pending_connect;

static esp_err_t connect_now(const ble_addr_t *peer)
{
    const int existing = link_find_addr(peer);
    if (existing >= 0) {
        if (s_links[existing].live || s_conn_inflight) {
            return ESP_ERR_INVALID_STATE;   /* уже связано или попытка идёт */
        }
        /* Залипший слот (used=1, live=0, conn=0) после несостоявшейся попытки:
         * освобождаем, иначе connect_now всегда отвечает «уже связано», а
         * очередь подключений крутится по кругу (лог «connecting now» каждые
         * 200 мс) и пульт больше никогда не подключается. */
        s_links[existing].used = false;
    }
    const int slot = link_free();
    if (slot < 0) {
        return ESP_ERR_NO_MEM;
    }
    memset(&s_links[slot], 0, sizeof(s_links[slot]));
    s_links[slot].used = true;
    s_links[slot].addr = *peer;
    s_links[slot].rssi = -127;
    s_links[slot].adv_us = esp_timer_get_time();
    /* Явные параметры: по умолчанию окно scan инициатора остаётся нулевым, и
     * некоторые пиры на него никогда не отвечают. */
    struct ble_gap_conn_params cp;
    memset(&cp, 0, sizeof(cp));
    cp.scan_itvl = 0x0060;
    cp.scan_window = 0x0060;
    /* 15..30 мс для быстрых SMP и discovery; пир может пересогласовать позже. */
    /* Самый быстрый интервал, который принимает контроллер: 7.5 мс вместо 15 мс,
     * чтобы SMP и обнаружение GATT завершались быстрее после пробуждения. */
    cp.itvl_min = 0x0006;
    cp.itvl_max = 0x000C;
    cp.latency = 0;
    cp.supervision_timeout = 400;
    const int crc = ble_gap_connect(s_own_addr_type, peer, 3000, &cp, gap_event, NULL);
    if (crc != 0) {
        ESP_LOGW(TAG, "ble_gap_connect rc=%d", crc);
        s_links[slot].used = false;
        /* EALREADY означает, что другая процедура подключения ещё идёт: запрос
         * нужно повторить позже, а НЕ выбрасывать. */
        if (crc == BLE_HS_EALREADY) {
            return ESP_ERR_INVALID_STATE;
        }
        return (crc == BLE_HS_EBUSY) ? ESP_ERR_INVALID_STATE : ESP_FAIL;
    }
    s_conn_inflight = true;
    s_conn_started_us = esp_timer_get_time();
    return ESP_OK;
}

/* Все подключения идут через задачу обслуживания: она останавливает scan,
 * ждёт, пока контроллер успокоится, и только потом запускает GAP-процедуру.
 * Запуск connect из колбэка (или ставка на DISC_COMPLETE после отмены) либо
 * ловит assert NimBLE, либо молча не выполняется. */
static esp_err_t connect_peer(const ble_addr_t *peer)
{
    if (link_live(peer)) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Убираем мёртвую запись этого пира, чтобы у попытки был свежий слот. */
    for (int i = 0; i < MAX_LINKS; i++) {
        if (s_links[i].used && !s_links[i].live && bda_same(&s_links[i].addr, peer)) {
            s_links[i].used = false;
        }
    }
    conn_queue_push(peer);
    return ESP_OK;
}

/* True, если реклама приходит прямо сейчас: контроллер сканирует, даже если
 * программный флаг говорит обратное. */
static bool scan_seen_recently(void)
{
    return s_last_adv_us > 0 && (esp_timer_get_time() - s_last_adv_us) < 3000000LL;
}

/* Выполняется только в задаче обслуживания. Хост собран с
 * ALLOW_CONNECT_WITH_SCAN, поэтому подключение начинается, пока радио
 * продолжает слушать: без мёртвого времени, что и нужно короткому импульсу
 * пробуждения. Только если контроллер откажет (EBUSY), scan останавливается и
 * попытка повторяется. */
static esp_err_t connect_now_from_task(const ble_addr_t *peer)
{
    s_pending_connect.pending = false;
    /* Уже связано (или связывается): запрос выполнен, не возвращаем его в
     * очередь — это крутило очередь по кругу на подключённых устройствах. */
    /* Слот хранит адрес после смерти связи (used=1, conn=0): старая проверка
     * сообщала "уже связано", и все подключения из очереди пропускались навсегда
     * — пульт возвращался только после перезагрузки. Считается только ЖИВАЯ связь. */
    if (link_live(peer)) {
        return ESP_OK;
    }
    const int64_t now_us = esp_timer_get_time();
    /* По одной попытке за раз, с небольшой паузой: долбёжка контроллера давала
     * EBUSY при каждом запуске, и все четыре устройства оставались без связи. */
    if (s_conn_inflight || (now_us - s_last_conn_try_us) < 200000LL) {
        conn_queue_push_quiet(peer);
        return ESP_ERR_INVALID_STATE;
    }
    s_last_conn_try_us = now_us;
    s_conn_inflight = true;
    s_conn_started_us = now_us;
    s_connecting = true;
    ESP_LOGI(TAG, "connecting now");
    esp_err_t err = connect_now(peer);
    if (err == ESP_OK) {
        s_connecting = false;
        return ESP_OK;
    }
    if (err == ESP_ERR_INVALID_STATE) {
        /* EALREADY/EBUSY: процедура идёт или радио занято. Повторим позже и
         * никогда не останавливаем из-за этого scan. */
        conn_queue_push_quiet(peer);
        s_conn_inflight = false;
        s_connecting = false;
        return err;
    }
    s_conn_inflight = false;
    s_connecting = false;
    return ESP_FAIL;
}

/* ---- распознавание команд ----------------------------------------------- */
/* Команды хранятся сырыми байтами (до четырёх отчётов на кнопку). Сравнение —
 * простое побайтовое по всем сохранённым кодам, быстро и просто: нажатие
 * распознано, если любой из его отчётов равен сохранённому. */

bool bt_cmd_exists(const sysdash_action_t *act)
{
    for (int i = 0; i < SYS_CODES_PER_ACTION; i++) {
        if (act->len[i] > 0) {
            return true;
        }
    }
    return false;
}

void bt_cmd_to_text(const sysdash_action_t *act, char *out, size_t out_size)
{
    static const char *digits = "0123456789ABCDEF";
    size_t o = 0;
    out[0] = '\0';
    bool first = true;
    for (int i = 0; i < SYS_CODES_PER_ACTION && o + 4 < out_size; i++) {
        if (act->len[i] == 0) {
            continue;
        }
        if (!first) {
            out[o++] = '|';
            first = false;
        } else {
            first = false;
        }
        for (int b = 0; b < act->len[i] && o + 4 < out_size; b++) {
            if (b) {
                out[o++] = ' ';
            }
            out[o++] = digits[act->data[i][b] >> 4];
            out[o++] = digits[act->data[i][b] & 0x0F];
        }
    }
    out[o] = '\0';
}

int bt_cmd_parse(const char *text, sysdash_action_t *act)
{
    memset(act, 0, sizeof(*act));
    if (!text || !text[0]) {
        return 0;
    }
    int slot = 0;
    const char *p = text;
    while (p && *p && slot < SYS_CODES_PER_ACTION) {
        const char *bar = strchr(p, '|');
        const size_t span = bar ? (size_t)(bar - p) : strlen(p);
        int bytes = 0;
        size_t i = 0;
        bool bad = false;
        while (i < span && bytes < SYS_CODE_MAX) {
            if (p[i] == ' ') {
                i++;
                continue;
            }
            if (i + 1 >= span) {
                bad = true;
                break;
            }
            const char hi = p[i], lo = p[i + 1];
            const int hv = (hi >= '0' && hi <= '9') ? hi - '0'
                          : (hi >= 'A' && hi <= 'F') ? hi - 'A' + 10
                          : (hi >= 'a' && hi <= 'f') ? hi - 'a' + 10 : -1;
            const int lv = (lo >= '0' && lo <= '9') ? lo - '0'
                          : (lo >= 'A' && lo <= 'F') ? lo - 'A' + 10
                          : (lo >= 'a' && lo <= 'f') ? lo - 'a' + 10 : -1;
            if (hv < 0 || lv < 0) {
                bad = true;
                break;
            }
            act->data[slot][bytes++] = (uint8_t)((hv << 4) | lv);
            i += 2;
        }
        if (!bad && bytes > 0) {
            act->len[slot] = (uint8_t)bytes;
            slot++;
        }
        p = bar ? bar + 1 : NULL;
    }
    return slot;
}

static int cmd_action_for(const sysdash_device_t *dev, const uint8_t *data, size_t len)
{
    for (int a = 0; a < ACT_COUNT; a++) {
        for (int i = 0; i < SYS_CODES_PER_ACTION; i++) {
            const uint8_t l = dev->cmd[a].len[i];
            if (l == len && l > 0 && memcmp(dev->cmd[a].data[i], data, len) == 0) {
                return a;
            }
        }
    }
    return -1;
}

/* Сопоставление только по payload убрано намеренно: два устройства одной модели
 * (вторая мышь Logitech) шлют одинаковые HID-отчёты, и совпадение по байтам
 * приписывало нажатие нового устройства старому, уже сохранённому. Команды
 * сопоставляются только по адресу; пиры с меняющимся адресом обрабатываются
 * через identity-адреса и разрешение RPA. */

/* ---- светофор ----------------------------------------------------------- */
/* Эти пульты шлют серию отчётов на одно нажатие, со скользящим счётчиком в
 * payload: нажатие «открыть» проходит по кодам, записанным для «закрыть»/«стоп»,
 * и они срабатывали по ошибке. Командой может стать только ПЕРВЫЙ отчёт серии,
 * поэтому серия срабатывает ровно один раз. */
#define BURST_GAP_US     250000LL   /* тишина, начинающая новую серию */
#define BURST_REFIRE_US  280000LL   /* мин. пауза между двумя срабатываниями */

static void handle_payload(const char *addr, const uint8_t *data, size_t len)
{
    /* Bluetooth выключен — значит выключен: даже если связь каким-то чудом
     * выжила, её отчёты игнорируются, и команда не выполнится. */
    if (!s_bt_enabled) {
        return;
    }
    /* Буферы разбора — static: handle_payload выполняется в стеке NimBLE host
     * (5120 Б вместе с GAP-callback). sysdash_device_t — около 550 Б, поэтому
     * локальные копии на стеке давали переполнение на командах с совпавшим
     * действием. NimBLE вызывает callback последовательно в одной задаче. */
    static char hex[MAX_PAYLOAD * 3 + 1];
    hex_of(data, len, hex, sizeof(hex));

    const int64_t now_us = esp_timer_get_time();
    static sysdash_device_t dev;
    int action = -1;
    bool neutral = len > 0;
    for (size_t bi = 0; bi < len; bi++) {
        if (data[bi] != 0) { neutral = false; break; }
    }
    /* Нужно и ниже, чтобы отметить payload в диагностическом кольце. */
    bool leading = true;
    bool cooled = true;
    const int li = link_find_text(addr);
    if (li >= 0) {
        leading = (now_us - s_links[li].last_rx_us) > BURST_GAP_US;
        cooled = (now_us - s_links[li].last_fire_us) > BURST_REFIRE_US;
        s_links[li].last_rx_us = now_us;
    }

    /* Сохранённая запись привязана к адресу, но пир с меняющимся приватным
     * адресом (мышь Logitech) приходит каждый раз под новым. В этом случае
     * устройство определяет сам payload. */
    /* Команды принадлежат строго тому адресу, откуда пришёл отчёт: две мыши
     * одной модели шлют одинаковые байты и не должны срабатывать друг за друга. */
    const char *addr_out = addr;
    /* Диагностика распознавания: сопоставляем код с таблицей ВСЕГДА, даже если
     * отчёт не прошёл фильтр leading/cooled. Это показывает, какой код кнопки
     * был подавлен и на каком времени. */
    int mapped = -1;
    if (len > 0 && len <= SYS_CODE_MAX && settings_find_device(addr, &dev) >= 0) {
        mapped = cmd_action_for(&dev, data, len);
    }
    if (mapped >= 0 && leading && cooled) {
        /* Во время записи кода старые назначения этого пульта НЕ выполняем:
         * отчёт всё равно попадает в кольцо (lead=1) для обучения. */
        if (!bt_learning_now(addr, now_us)) {
            action = mapped;
            if (li >= 0) {
                s_links[li].last_fire_us = now_us;
            }
        }
    }
    /* Нейтральный/нулевой отчёт (отпускание) завершает серию нажатия. Без
     * сброса следующий быстрый нажим (<250 мс) считался продолжением серии и
     * терялся. */
    if (action < 0 && neutral && li >= 0) {
        s_links[li].last_rx_us = 0;
        s_links[li].last_fire_us = 0;
    }

    char label[40];
    device_label(addr_out, label, sizeof(label));

    /* Светофор меняет только распознанная команда. Нажатие кнопки даёт серию
     * отчётов, большинство из них неизвестны; трогать светофор из-за них —
     * значит сразу стереть вспышку, которую вот-вот покажет страница. */
    if (action >= 0) {
        led_flash_ms(60);   /* одна короткая синяя вспышка подтверждает команду */
        logic_remote_event((uint8_t)action);
        lock();
        snprintf(s_light.addr, sizeof(s_light.addr), "%s", addr_out);
        snprintf(s_light.device, sizeof(s_light.device), "%s", label);
        s_light.uptime_s = uptime_s();
        s_light.action = (uint8_t)action;
        s_light.matched = true;
        s_light.seq++;
        unlock();
    }

    lock();
    last_payload_t *lp = &s_last.item[s_last.next];
    s_last.next = (s_last.next + 1) % LAST_PAYLOADS;
    if (s_last.count < LAST_PAYLOADS) {
        s_last.count++;
    }
    snprintf(lp->addr, sizeof(lp->addr), "%s", addr_out);
    hex_of(data, len, lp->hex, sizeof(lp->hex));
    lp->uptime_ms = (uint32_t)(now_us / 1000LL);
    lp->seq = seq_next++;
    lp->leading = leading ? 1 : 0;
    lp->cooled = cooled ? 1 : 0;
    lp->mapped = (int8_t)mapped;
    lp->fired = (int8_t)action;
    lp->len = (uint8_t)(len > 255 ? 255 : len);
    unlock();

    const int idx = link_find_text(addr);
    if (idx >= 0) {
        s_links[idx].events++;
        s_links[idx].last_event_s = uptime_s();
        linkhist_t *h = hist_get(s_links[idx].id_text[0] ? s_links[idx].id_text : addr);
        if (h) {
            h->events = s_links[idx].events;
            h->last_s = s_links[idx].last_event_s;
        }
    }

    if (action >= 0) {
        static char custom_names[BT_CMD_CUSTOM_COUNT][BT_CMD_NAME_LEN];
        settings_bt_names_get(custom_names);
        const char *names[CFG_ACT_COUNT] = {
            "ОТКРЫТЬ", "ЗАКРЫТЬ", "СТОП",
            custom_names[0], custom_names[1], custom_names[2], custom_names[3]
        };
        static char msg[192];
        /* Полезная нагрузка двоичная; выводим её как hex (печатная форма — мусор). */
        snprintf(msg, sizeof(msg), "принято: %s (%.40s)", names[action], hex);
        /* Неблокирующая запись: NimBLE callback не должен ждать мьютекс/логировать
         * в UART — иначе следующие нажатия ждут его окончания секундами. */
        (void)eventlog_add_nb(EVT_ACTION, label, "BLE", msg, (int16_t)action);
    } else {
        /* Одно нажатие даёт десятки отчётов, и большинство не совпадает с
         * командой: сохранение каждого заполняло кольцо на 1000 записей за
         * минуты и вытесняло полезные события. Только в лог, на уровне debug. */
        ESP_LOGD(TAG, "%s from %s -> no match", hex, label);
    }
}

/* ---- GATT-клиент -------------------------------------------------------- */
/* NimBLE выполняет одну GATT-процедуру на соединение за раз, поэтому клиент
 * обходит базу последовательно: сначала все характеристики, затем CCCD каждой
 * нотифицирующей характеристики, одна за другой. */
#define MAX_PEER_CHRS 24

typedef struct {
    uint16_t def;
    uint16_t val;
    uint8_t props;
} peer_chr_t;

static EXT_RAM_BSS_ATTR struct {
    peer_chr_t chr[MAX_PEER_CHRS];
    int count;
    int cur;
    uint16_t conn;
    bool active;
} s_disc;

static int on_gatt_dsc(uint16_t conn, const struct ble_gatt_error *err,
                       uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg);

static void disc_next(void)
{
    while (s_disc.cur < s_disc.count) {
        const peer_chr_t *ch = &s_disc.chr[s_disc.cur];
        if (ch->props & (BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_INDICATE)) {
            uint16_t end = 0xFFFF;
            if (s_disc.cur + 1 < s_disc.count) {
                const uint16_t next_def = s_disc.chr[s_disc.cur + 1].def;
                if (next_def > ch->val) {
                    end = (uint16_t)(next_def - 1);
                }
            }
            ESP_LOGI(TAG, "cccd discovery: chr val=%u range=%u..%u", ch->val, ch->val, end);
            if (ble_gattc_disc_all_dscs(s_disc.conn, ch->val, end, on_gatt_dsc, NULL) == 0) {
                return;   /* продолжение из колбэка дескриптора */
            }
        }
        s_disc.cur++;
    }
    s_disc.active = false;
    ESP_LOGI(TAG, "gatt discovery done (%d characteristics)", s_disc.count);
}

static int on_gatt_dsc(uint16_t conn, const struct ble_gatt_error *err, uint16_t chr_val_handle,
                       const struct ble_gatt_dsc *dsc, void *arg)
{
    (void)conn;
    (void)chr_val_handle;
    (void)arg;
    if (err->status == 0 && dsc) {
        ESP_LOGI(TAG, "dsc h=%u uuid=%04x", dsc->handle, dsc->uuid.u16.value);
        if (ble_uuid_cmp(&dsc->uuid.u, BLE_UUID16_DECLARE(0x2902)) == 0) {
            const int idx = link_find_conn(s_disc.conn);
            const uint8_t on[2] = {0x01, 0x00};
            const int wrc = ble_gattc_write_flat(s_disc.conn, dsc->handle, on, sizeof(on), NULL, NULL);
            ESP_LOGI(TAG, "subscribe cccd=%u -> rc=%d", dsc->handle, wrc);
            if (wrc == 0 && idx >= 0) {
                s_links[idx].subscribed++;
            }
        }
        return 0;
    }
    if (err->status == BLE_HS_EDONE) {
        s_disc.cur++;
        disc_next();
    }
    return 0;
}

/* GAP Device Name: надёжный способ узнать заводское имя bonded-устройства,
 * даже когда оно больше не рекламируется. */
static int on_name_read(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr,
                        void *arg)
{
    (void)arg;
    if (err->status != 0 || !attr || !attr->om || attr->om->om_len == 0) {
        return 0;
    }
    const int idx = link_find_conn(conn);
    if (idx < 0) {
        return 0;
    }
    char name[24] = {0};
    const uint16_t len = attr->om->om_len < sizeof(name) - 1 ? attr->om->om_len : sizeof(name) - 1;
    os_mbuf_copydata(attr->om, 0, len, name);
    char addr[18];
    bda_str(&s_links[idx].addr, addr, sizeof(addr));
    name_remember(addr, name);
    ESP_LOGI(TAG, "peer name: %s = %s", addr, name);
    return 0;
}
static int on_gatt_chr(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_chr *chr,
                       void *arg)
{
    (void)conn;
    (void)arg;
    if (err->status == 0 && chr) {
        if (s_disc.count < MAX_PEER_CHRS) {
            peer_chr_t *ch = &s_disc.chr[s_disc.count++];
            ch->def = chr->def_handle;
            ch->val = chr->val_handle;
            ch->props = chr->properties;
        }
        ESP_LOGI(TAG, "chr def=%u val=%u props=0x%02x", chr->def_handle, chr->val_handle,
                 chr->properties);
        return 0;
    }
    if (err->status == BLE_HS_EDONE) {
        s_disc.cur = 0;
        disc_next();
    }
    return 0;
}

static void discover_peer(uint16_t conn)
{
    const int idx = link_find_conn(conn);
    if (idx < 0) {
        return;
    }
    s_links[idx].subscribed = 0;
    memset(&s_disc, 0, sizeof(s_disc));
    s_disc.conn = conn;
    s_disc.active = true;
    ESP_LOGI(TAG, "discovering peer database");
    if (ble_gattc_disc_all_chrs(conn, 0x0001, 0xFFFF, on_gatt_chr, NULL) != 0) {
        s_disc.active = false;
        ESP_LOGW(TAG, "characteristic discovery failed on conn %d", conn);
    }
}

/* ---- сопряжение --------------------------------------------------------- */
static void bt_scan_kick(void);

/* Только SC (SC-only) намеренно: пир, который ничего не отвечает при обмене ключами LE
 * Secure Connections, — пульт только с устаревшим сопряжением (legacy). Он помечается, чтобы UI перестал
 * предлагать сопряжение вместо очередного таймаута. */
static EXT_RAM_BSS_ATTR char s_legacy_addr[4][18];

bool bt_is_legacy_only(const char *addr)
{
    for (int i = 0; i < 4; i++) {
        if (s_legacy_addr[i][0] && addr && strcmp(s_legacy_addr[i], addr) == 0) {
            return true;
        }
    }
    return false;
}

static void legacy_mark(const char *addr)
{
    if (!addr || !addr[0] || bt_is_legacy_only(addr)) {
        return;
    }
    int slot = 3;
    for (int i = 0; i < 4; i++) {
        if (!s_legacy_addr[i][0]) {
            slot = i;
            break;
        }
    }
    snprintf(s_legacy_addr[slot], sizeof(s_legacy_addr[slot]), "%s", addr);
}

/* Пир, который однажды сорвал обмен ключами SC, но потом нормально шифруется
 * (сбой был из-за устаревшего ключа, а не отсутствия поддержки), должен потерять
 * пометку. */
static void legacy_clear(const char *addr)
{
    if (!addr || !addr[0]) {
        return;
    }
    for (int i = 0; i < 4; i++) {
        if (s_legacy_addr[i][0] && strcmp(s_legacy_addr[i], addr) == 0) {
            s_legacy_addr[i][0] = '\0';
        }
    }
}

/* `sc_missing` отличает «пир не умеет Secure Connections» от сбоя из-за
 * устаревших ключей: только первое оправдывает пометку устаревшего режима (legacy) и событие SC,
 * иначе обычное пересопряжение испортило бы устройство навсегда. */
static void pair_fail_ex(const char *reason, bool sc_missing)
{
    lock();
    const bool was_securing = (s_pair.state == BT_PAIR_SECURING);
    s_pair.state = BT_PAIR_FAILED;
    utf8_copy(s_pair.error, sizeof(s_pair.error), reason ? reason : "ошибка");
    char addr[18];
    snprintf(addr, sizeof(addr), "%s", s_pair.addr);
    unlock();
    if (was_securing && sc_missing) {
        legacy_mark(addr);
        eventlog_add(EVT_DISCONNECT, addr, "BLE",
                     "не поддерживает защищённое соединение (SC)", -1);
    }
    ESP_LOGW(TAG, "pairing %s failed: %s", addr, reason ? reason : "?");
}

static void pair_fail(const char *reason)
{
    pair_fail_ex(reason, true);
}

esp_err_t bt_pair_start(const char *addr)
{
    char norm[18];
    if (!addr || !settings_normalize_addr(addr, norm, sizeof(norm))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (bt_is_legacy_only(norm)) {
        /* Отказ намеренно: стек только SC, пир не может завершить обмен ключами.
         * UI показывает это как "не готов к спариванию". */
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (!s_synced) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_pair.active && s_pair.state != BT_PAIR_FAILED && s_pair.state != BT_PAIR_PAIRED) {
        return ESP_ERR_INVALID_STATE;
    }
    ble_addr_t peer;
    if (!str_bda_type(norm, bt_addr_type(norm), &peer)) {
        return ESP_ERR_INVALID_ARG;
    }

    lock();
    memset(&s_pair, 0, sizeof(s_pair));
    s_pair.active = true;
    s_pair.peer = peer;
    snprintf(s_pair.addr, sizeof(s_pair.addr), "%s", norm);
    s_pair.started_us = esp_timer_get_time();
    s_pair.state = BT_PAIR_CONNECTING;
    /* Сохранённый здесь bond бесполезен, если пульт его забыл — поэтому пульты
     * мигают "не спарен", пока плата показывает "спарен". Сначала удаляем нашу
     * устаревшую копию; задача обслуживания выполняет отвязку (unpair), затем подключение (connect), и
     * новое сопряжение начинается с нуля. */
    const bool stale = bond_present_locked(&peer);
    if (stale) {
        s_unpair_req.pending = true;
        s_unpair_req.peer = peer;
    }
    unlock();

    const int existing = link_find_addr(&peer);
    if (existing >= 0 && s_links[existing].live && !stale) {
        lock();
        s_pair.conn = s_links[existing].conn;
        s_pair.state = BT_PAIR_SECURING;
        unlock();
        const int src = ble_gap_security_initiate(s_links[existing].conn);
        ESP_LOGI(TAG, "security_initiate(%d) -> %d", s_links[existing].conn, src);
        ESP_LOGI(TAG, "pairing %s: link exists, securing", norm);
        return ESP_OK;
    }

    /* Ставим подключение в очередь: запуск GAP-процедуры из HTTP-задачи, пока хост
     * выполняет свои колбэки, раньше вешал плату. */
    conn_queue_push(&peer);
    ESP_LOGI(TAG, "pairing %s: connect queued (dropped stale bond: %d)", norm, (int)stale);
    return ESP_OK;
}

void bt_pair_cancel(const char *addr)
{
    char norm[18];
    if (!addr || !settings_normalize_addr(addr, norm, sizeof(norm))) {
        return;
    }
    lock();
    const bool mine = s_pair.active && addr_same(s_pair.addr, norm);
    ble_addr_t peer = s_pair.peer;
    unlock();
    if (!mine) {
        return;
    }
    const int idx = link_find_addr(&peer);
    if (idx >= 0 && s_links[idx].live && !s_links[idx].bonded) {
        ble_gap_terminate(s_links[idx].conn, BLE_ERR_REM_USER_CONN_TERM);
    }
    lock();
    memset(&s_pair, 0, sizeof(s_pair));
    unlock();
}

bt_pair_state_t bt_pair_state(const char *addr, char *err, size_t err_size)
{
    char norm[18];
    if (!addr || !settings_normalize_addr(addr, norm, sizeof(norm))) {
        return BT_PAIR_IDLE;
    }
    lock();
    bt_pair_state_t st = BT_PAIR_IDLE;
    if (s_pair.active && addr_same(s_pair.addr, norm)) {
        st = s_pair.state;
        if (err && err_size) {
            snprintf(err, err_size, "%s", s_pair.error);
        }
    } else if (err && err_size) {
        err[0] = '\0';
    }
    unlock();
    return st;
}

/* Запросы отвязки (unpair) выполняет задача обслуживания BLE, а не HTTP-задача, которая их
 * принимает. */
void bt_wipe_bonds(void)
{
    s_wipe_bonds = true;
    ESP_LOGI(TAG, "bond wipe queued");
}

esp_err_t bt_unpair(const char *addr)
{
    char norm[18];
    if (!addr || !settings_normalize_addr(addr, norm, sizeof(norm))) {
        return ESP_ERR_INVALID_ARG;
    }
    ble_addr_t peer;
    if (!str_bda_type(norm, bt_addr_type(norm), &peer)) {
        return ESP_ERR_INVALID_ARG;
    }
    /* API хоста выполняются задачей обслуживания BLE: вызов их из HTTP-задачи,
     * пока хост NimBLE обрабатывает свои колбэки, вешает обоих. */
    lock();
    s_unpair_req.pending = true;
    s_unpair_req.peer = peer;
    unlock();
    ESP_LOGI(TAG, "unpair %s queued", norm);
    return ESP_OK;
}

/* ---- захват ------------------------------------------------------------- */
esp_err_t bt_capture_arm(const char *addr)
{
    char norm[18];
    if (!addr || !settings_normalize_addr(addr, norm, sizeof(norm))) {
        return ESP_ERR_INVALID_ARG;
    }
    ble_addr_t peer;
    if (!str_bda_type(norm, bt_addr_type(norm), &peer)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (link_find_addr(&peer) < 0) {
        /* Пробуем поднять связь, чтобы пришла следующая нотификация. */
        bt_connect(norm);
    }
    lock();
    memset(&s_cap, 0, sizeof(s_cap));
    s_cap.active = true;
    s_cap.state = 1;
    s_cap.peer = peer;
    snprintf(s_cap.addr, sizeof(s_cap.addr), "%s", norm);
    s_cap.started_us = esp_timer_get_time();
    unlock();
    ESP_LOGI(TAG, "capture armed for %s", norm);
    return ESP_OK;
}

void bt_capture_cancel(const char *addr)
{
    char norm[18];
    if (!addr || !settings_normalize_addr(addr, norm, sizeof(norm))) {
        return;
    }
    lock();
    if (s_cap.active && addr_same(s_cap.addr, norm)) {
        memset(&s_cap, 0, sizeof(s_cap));
    }
    unlock();
}

void bt_capture_get(const char *addr, bt_capture_t *out)
{
    char norm[18];
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!addr || !settings_normalize_addr(addr, norm, sizeof(norm))) {
        return;
    }
    lock();
    if (s_cap.active && addr_same(s_cap.addr, norm)) {
        out->state = s_cap.state;
        snprintf(out->value, sizeof(out->value), "%.*s", (int)sizeof(s_cap.value) - 1, s_cap.value);
        snprintf(out->hex, sizeof(out->hex), "%.*s", (int)sizeof(s_cap.hex) - 1, s_cap.hex);
    }
    unlock();
}

void bt_learn_begin(const char *addr)
{
    char norm[18];
    if (!addr || !settings_normalize_addr(addr, norm, sizeof(norm))) {
        return;
    }
    lock();
    snprintf(s_learn_addr, sizeof(s_learn_addr), "%s", norm);
    s_learn_until_us = esp_timer_get_time() + 45LL * 1000 * 1000;   /* страховка от брошенного UI */
    unlock();
}

void bt_learn_end(void)
{
    lock();
    s_learn_addr[0] = '\0';
    s_learn_until_us = 0;
    unlock();
}

uint32_t bt_last_seq(void)
{
    lock();
    const uint32_t v = seq_next > 0 ? seq_next - 1 : 0;
    unlock();
    return v;
}

static bool bt_learning_now(const char *addr, int64_t now_us)
{
    bool muted = false;
    lock();
    if (s_learn_addr[0]) {
        if (now_us >= s_learn_until_us) {
            s_learn_addr[0] = '\0';   /* таймаут записи */
        } else if (addr_same(s_learn_addr, addr)) {
            muted = true;
        }
    }
    unlock();
    return muted;
}

/* ---- Процедуры GAP ------------------------------------------------------ */
static void adv_restart(void)
{
    /* bt_set_enabled(false) уже остановил рекламу. Отложенные disconnect/scan
     * события не должны запускать её заново, иначе BLE продолжает работать
     * во время OTA и трогает PSRAM при отключённом кэше flash. */
    if (!s_bt_enabled) {
        return;
    }
#if CONFIG_BT_NIMBLE_EXT_ADV
    /* Расширенная реклама (Extended advertising) с LEGACY PDU: телефоны видят ровно ту же рекламу, что
     * и раньше, а сам стек умеет BLE 5, и его сканер принимает расширенные PDU
     * от других устройств. */
    static bool configured;
    if (!configured) {
        struct ble_gap_ext_adv_params ep;
        memset(&ep, 0, sizeof(ep));
        ep.connectable = 1;
        ep.scannable = 1;
        ep.legacy_pdu = 1;
        ep.own_addr_type = s_own_addr_type;
        ep.itvl_min = 0x00C0;   /* 120 мс: оставляем эфирное время для scan */
        ep.itvl_max = 0x0180;   /* 240 мс */
        ep.primary_phy = BLE_HCI_LE_PHY_1M;
        ep.secondary_phy = BLE_HCI_LE_PHY_1M;
        ep.channel_map = 0x07;
        int rc = ble_gap_ext_adv_configure(0, &ep, NULL, NULL);
        if (rc != 0) {
            ESP_LOGW(TAG, "ext adv configure: %d", rc);
            return;
        }
        configured = true;
    }

    uint8_t adv[31];
    size_t n = 0;
    adv[n++] = 0x02;
    adv[n++] = 0x01;
    adv[n++] = 0x06;   /* LE в общем обнаружимом режиме (general discoverable), BR/EDR не поддерживается */
    const size_t name_len = strlen(s_ble_name);
    if (name_len > 0 && 3 + name_len <= sizeof(adv)) {
        adv[n++] = (uint8_t)(name_len + 1);
        adv[n++] = 0x09;   /* полное локальное имя */
        memcpy(&adv[n], s_ble_name, name_len);
        n += name_len;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(adv, (uint16_t)n);
    if (om) {
        ble_gap_ext_adv_set_data(0, om);
    }

    uint8_t rsp[31];
    size_t rn = 0;
    rsp[rn++] = 0x11;   /* длина: 1 тип + 16 uuid */
    rsp[rn++] = 0x07;   /* полный список 128-битных service UUID */
    memcpy(&rsp[rn], s_nus_svc.value, 16);
    rn += 16;
    struct os_mbuf *om2 = ble_hs_mbuf_from_flat(rsp, (uint16_t)rn);
    if (om2) {
        ble_gap_ext_adv_rsp_set_data(0, om2);
    }

    int rc = ble_gap_ext_adv_start(0, 0, 0);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "ext adv start: %d", rc);
    }
#else
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (uint8_t *)s_ble_name;
    fields.name_len = (uint8_t)strlen(s_ble_name);
    fields.name_is_complete = 1;
    ble_gap_adv_set_fields(&fields);

    struct ble_hs_adv_fields rsp;
    memset(&rsp, 0, sizeof(rsp));
    ble_uuid128_t svc = s_nus_svc;
    rsp.uuids128 = &svc;
    rsp.num_uuids128 = 1;
    rsp.uuids128_is_complete = 1;
    ble_gap_adv_rsp_set_fields(&rsp);

    struct ble_gap_adv_params params;
    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = 0x00C0;
    params.itvl_max = 0x0180;
    int rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "adv start: %d", rc);
    }
#endif
}

static void on_discovered(const struct ble_gap_disc_desc *d)
{
    char text[18];
    bda_str(&d->addr, text, sizeof(text));

    /* Дешёвый путь для потока повторной рекламы: обновляем только RSSI и не
     * разбираем. При scan со 100 % рабочим циклом host-задача иначе проводит всё
     * время в ble_hs_adv_parse_fields и может переполнить стек. */
    seen_t *known = seen_slot(text);
    if (known) {
        const int64_t now = esp_timer_get_time();
        if (known->name[0] && (now - known->seen_us) < 500LL * 1000LL) {
            known->rssi = (int8_t)d->rssi;
            known->seen_us = now;
            known->addr = d->addr;
            known->addr_type = d->addr.type;
            return;
        }
    }

    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    if (ble_hs_adv_parse_fields(&fields, d->data, d->length_data) != 0) {
        return;
    }
    char name[24] = {0};
    if (fields.name && fields.name_len) {
        size_t n = fields.name_len < sizeof(name) - 1 ? fields.name_len : sizeof(name) - 1;
        memcpy(name, fields.name, n);
    }
    /* Признаки идентичности, переживающие смену адреса. */
    uint16_t appearance = fields.appearance_is_present ? fields.appearance : 0;
    bool hid = false;
    if (fields.uuids16 != NULL) {
        for (uint8_t u = 0; u < fields.num_uuids16; u++) {
            if (fields.uuids16[u].value == 0x1812) {   /* HID поверх GATT */
                hid = true;
            }
        }
    }
    /* Bonded-устройство достижимо, только пока рекламируется, поэтому просим
     * задачу обслуживания BLE подключиться, как только оно появится: запуск
     * GAP-процедуры из GAP-колбэка ловит assert NimBLE (BREAK).
     * Это идёт ДО таблицы обнаружений: в ней 32 адреса, и слабую мышь вытесняли
     * более сильные соседи, из-за чего запрос на подключение вовсе пропускался. */
    {
        sysdash_device_t dev;
        ble_addr_t peer = d->addr;
        const bool ours = settings_find_device(text, &dev) >= 0;
        lock();
        const bool bonded = bond_present_locked(&peer);
        unlock();
        if ((ours || bonded) && !link_live(&peer) && retry_ready(text)) {
            conn_queue_push(&peer);
            retry_pace_ms(text, 250);
            ESP_LOGI(TAG, "%s advertised (rssi %d): connect queued", text, (int)d->rssi);
        }
    }
    seen_make_room((int8_t)d->rssi);
    seen_t *s = seen_slot(text);
    if (!s) {
        return;
    }
    if (appearance) {
        s->appearance = appearance;
    }
    s->hid = s->hid || hid;
    if (name[0]) {
        snprintf(s->name, sizeof(s->name), "%s", name);
        name_remember(text, name);
    }
    s->addr = d->addr;
    s->addr_type = d->addr.type;
    s->rssi = (int8_t)d->rssi;
    /* У ответа на сканирование (scan response, 0x04) нет бита подключаемости (connectable), и он всегда идёт после
     * подключаемого/сканируемого рекламодателя: оставляем флаг защёлкнутым, а не
     * перезаписываем, иначе каждое устройство, ответившее на наш SCAN_REQ,
     * выглядит "not connectable" и исчезает из списка для сопряжения. */
    /* event_type — перечисление, а не битовое поле: подключение принимают только
     * ADV_IND и ADV_DIRECT_IND. Проверка маски здесь раньше совпадала только с
     * ADV_DIRECT_IND (0x01), поэтому обычные ADV_IND-устройства выпадали из списка
     * для сопряжения, а направленные рекламодатели (отклоняющие всех, кроме
     * своего хоста, с 0x0D) его заполняли. */
    const bool conn_pdu = d->event_type == BLE_HCI_ADV_RPT_EVTYPE_ADV_IND ||
                          d->event_type == BLE_HCI_ADV_RPT_EVTYPE_DIR_IND;
    s->connectable = s->connectable || conn_pdu;
    s->seen_us = esp_timer_get_time();

}

static void pair_on_connect(uint16_t conn, const ble_addr_t *peer)
{
    lock();
    const bool mine = s_pair.active && bda_same(&s_pair.peer, peer);
    if (mine) {
        s_pair.conn = conn;
        s_pair.state = BT_PAIR_SECURING;
    }
    unlock();
    const int rc = ble_gap_security_initiate(conn);
    ESP_LOGI(TAG, "pairing: security_initiate(%d) -> %d (mine=%d)", conn, rc, (int)mine);
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT: {
        s_conn_inflight = false;
        const uint16_t conn = event->connect.conn_handle;
        if (event->connect.status == 0 && !s_bt_enabled) {
            /* Bluetooth выключили, пока это подключение было в процессе: рвём
             * его сразу, а не оставляем пульт на связи. */
            ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
            break;
        }
        if (event->connect.status != 0) {
            ESP_LOGW(TAG, "connect failed: %d", event->connect.status);
            s_last_conn_fail_us = esp_timer_get_time();
            bool pairing_here = false;
            char failed[18] = {0};
            for (int i = 0; i < MAX_LINKS; i++) {
                if (s_links[i].used && !s_links[i].live) {
                    bda_str(&s_links[i].addr, failed, sizeof(failed));
                    lock();
                    pairing_here = s_pair.active && bda_same(&s_links[i].addr, &s_pair.peer);
                    unlock();
                    s_links[i].used = false;
                }
            }
            if (!pairing_here) {
                note_connect_fail(failed, event->connect.status);
            }
            if (pairing_here) {
                char why[64];
                snprintf(why, sizeof(why), "не принято подключение (0x%02x)", event->connect.status);
                pair_fail(why);
            }
            adv_restart();
            break;
        }
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(conn, &desc) != 0) {
            break;
        }
        if (desc.role == BLE_GAP_ROLE_MASTER) {
            int idx = link_find_addr(&desc.peer_ota_addr);
            if (idx < 0) {
                idx = link_find_addr(&desc.peer_id_addr);
            }
            if (idx < 0) {
                for (int i = 0; i < MAX_LINKS; i++) {
                    if (s_links[i].used && !s_links[i].live) {
                        idx = i;
                        break;
                    }
                }
            }
            if (idx >= 0) {
                s_links[idx].conn = conn;
                s_links[idx].live = true;
                s_links[idx].conn_us = esp_timer_get_time();
                /* Identity-адрес остаётся стабильным, даже когда пир меняет
                 * случайный адрес при каждом подключении. */
                s_links[idx].id_addr = desc.peer_id_addr;
                bda_str(&desc.peer_id_addr, s_links[idx].id_text, sizeof(s_links[idx].id_text));
                /* Восстанавливаем счётчики, хранимые вне времени жизни связи
                 * (s_hist): заснувший и проснувшийся пульт сохраняет "было N с назад". */
                {
                    linkhist_t *h = hist_find(s_links[idx].id_text);
                    if (h) {
                        s_links[idx].events = h->events;
                        s_links[idx].last_event_s = h->last_s;
                    }
                }
                char a[18], label[40];
                bda_str(&s_links[idx].addr, a, sizeof(a));
                /* Сохранённое имя лежит под bonded identity-адресом. Пир,
                 * меняющий приватный адрес (RPA), не находился бы по адресу
                 * подключения, и событие теряло суффикс "белый/чёрный", поэтому
                 * подписываем по identity, когда он отличается. */
                const char *label_addr = s_links[idx].id_text[0] ? s_links[idx].id_text : a;
                device_label(label_addr, label, sizeof(label));
                ESP_LOGI(TAG, "link slot %d allocated: conn=%u addr=%s",
                         idx, (unsigned)conn, a);
                ESP_LOGI(TAG, "connected to %s (conn %d), id %s, securing (adv->conn %lld ms)",
                         a, conn, s_links[idx].id_text,
                         (long long)((esp_timer_get_time() - s_links[idx].adv_us) / 1000LL));
                /* Живая связь очищает историю сбоев, чтобы при следующем обрыве
                 * снова работал запасной вариант с другим типом адреса. */
                for (int r = 0; r < MAX_RETRY; r++) {
                    if (s_retry[r].addr[0] && strcmp(s_retry[r].addr, a) == 0) {
                        s_retry[r].fails = 0;
                        s_retry[r].alt_tried = 0;
                    }
                }
                /* Мигающие связи давали стену уведомлений; публикуем подключение
                 * не чаще раза в 30 с на устройство. */
                const int64_t now_us = esp_timer_get_time();
                if (now_us - s_links[idx].conn_event_us > 30LL * 1000 * 1000) {
                    s_links[idx].conn_event_us = now_us;
                    char cmsg[96];
                    snprintf(cmsg, sizeof(cmsg), "подключено за %lld мс",
                             (long long)((now_us - s_links[idx].adv_us) / 1000LL));
                    eventlog_add(EVT_CONNECT, label, "BLE", cmsg, 0);
                }
                pair_on_connect(conn, &s_links[idx].addr);
            }
        } else {
            ESP_LOGI(TAG, "dashboard client connected (handle %d)", conn);
        }
        break;
    }
    case BLE_GAP_EVENT_DISCONNECT: {
        const uint16_t conn = event->disconnect.conn.conn_handle;
        ESP_LOGI(TAG, "disconnect: conn=%u reason=0x%02x",
                 (unsigned)event->disconnect.conn.conn_handle,
                 (unsigned)event->disconnect.reason);
        for (int i = 0; i < MAX_SUBS; i++) {
            if (s_subs[i].used && s_subs[i].conn == conn) {
                s_subs[i].used = false;
            }
        }
        const int idx = link_find_conn(conn);
        if (idx >= 0) {
            char a[18], label[40];
            bda_str(&s_links[idx].addr, a, sizeof(a));
            /* Подписываем по bonded identity: адреса подключения RPA-пира нет в
             * настройках, и он терял суффикс "белый/чёрный". */
            const char *label_addr = s_links[idx].id_text[0] ? s_links[idx].id_text : a;
            device_label(label_addr, label, sizeof(label));
            /* Сообщать стоит только о связи, которая реально прожила время;
             * флапы подключения/отключения заполняли экран уведомлениями. */
            const int64_t lived_us = esp_timer_get_time() - s_links[idx].conn_us;
            if (lived_us > 7LL * 1000 * 1000) {
                eventlog_add(EVT_DISCONNECT, label, "BLE", "связь потеряна", -1);
            }
            lock();
            const bool mid_pairing = s_pair.active && bda_same(&s_links[idx].addr, &s_pair.peer) &&
                                     s_pair.state != BT_PAIR_PAIRED;
            unlock();
            /* Сохраняем счётчики отчётов для таблицы, пока пир спит. */
            {
                linkhist_t *h = hist_get(label_addr);
                if (h) {
                    h->events = s_links[idx].events;
                    h->last_s = s_links[idx].last_event_s;
                }
            }
            s_links[idx].used = false;
            s_links[idx].live = false;
            if (mid_pairing) {
                pair_fail("устройство разорвало связь");
            }
        }
        adv_restart();
        /* Устройство, которое только что отвалилось, нужно снова найти при
         * пробуждении. Контроллер сообщает каждый адрес лишь раз за сессию scan
         * (его фильтр дубликатов нельзя отключить), поэтому scan нужно
         * перезапускать: иначе после часа простоя проснувшийся пульт был невидим,
         * пока посторонний трафик держал scan "живым". */
        s_scan_stopped_us = esp_timer_get_time();
        ble_gap_disc_cancel();
        s_scanning = false;
        s_last_kick_us = 0;
        break;
    }
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_tx_val_handle) {
            if (event->subscribe.cur_notify) {
                for (int i = 0; i < MAX_SUBS; i++) {
                    if (!s_subs[i].used) {
                        s_subs[i].used = true;
                        s_subs[i].conn = event->subscribe.conn_handle;
                        break;
                    }
                }
            } else {
                for (int i = 0; i < MAX_SUBS; i++) {
                    if (s_subs[i].used && s_subs[i].conn == event->subscribe.conn_handle) {
                        s_subs[i].used = false;
                    }
                }
            }
        }
        break;
    case BLE_GAP_EVENT_REPEAT_PAIRING:
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    case BLE_GAP_EVENT_ENC_CHANGE: {
        const int idx = link_find_conn(event->enc_change.conn_handle);
        if (idx < 0) {
            break;
        }
        if (event->enc_change.status == 0) {
            struct ble_gap_conn_desc desc;
            s_links[idx].encrypted = true;
            if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0) {
                s_links[idx].bonded = desc.sec_state.bonded != 0;
            } else {
                s_links[idx].bonded = true;
            }
            bonds_refresh();
            lock();
            const bool is_pair_peer = s_pair.active && bda_same(&s_links[idx].addr, &s_pair.peer);
            if (is_pair_peer) {
                s_pair.state = BT_PAIR_PAIRED;
                s_pair.error[0] = '\0';
            }
            unlock();
            {
                /* Связь зашифрована: при стеке только SC это значит, что пир
                 * действительно выполнил LE Secure Connections, поэтому прежний
                 * вердикт "legacy" (например, из-за устаревшего ключа) больше не
                 * действует. */
                char a[18];
                bda_str(&s_links[idx].addr, a, sizeof(a));
                legacy_clear(a);
                legacy_clear(s_links[idx].id_text);
            }
            if (is_pair_peer) {
                ESP_LOGI(TAG, "pairing %s: bonded=%d, encrypted (SC)", s_pair.addr,
                         s_links[idx].bonded);
            }
            discover_peer(event->enc_change.conn_handle);
        } else {
            lock();
            const bool is_pair_peer = s_pair.active && bda_same(&s_links[idx].addr, &s_pair.peer);
            const bool was_bonded = bond_present_locked(&s_links[idx].addr);
            ble_addr_t peer = s_links[idx].addr;
            unlock();
            if (is_pair_peer) {
                if (was_bonded) {
                    /* Пир, ключи которого у нас уже есть, обычно отказывает,
                     * потому что забыл пару; оставляем код, чтобы страница могла
                     * объяснить, и не помечаем как "нет SC" — это расхождение ключей. */
                    char msg[40];
                    snprintf(msg, sizeof(msg), "отклонено (код %d)", event->enc_change.status);
                    pair_fail_ex(msg, false);
                } else {
                    /* Стек только SC: пир без LE Secure Connections ничего не
                     * отвечает или отклоняет обмен ключами. Говорим это при
                     * сопряжении, а не показываем голый код ошибки. */
                    pair_fail("пульт не поддерживает защищённое соединение (SC)");
                }
            }
            /* Устройство больше не помнит нас (его пару очистили): удаляем
             * устаревший bond, иначе каждое переподключение повторяет мёртвые
             * ключи, а устройство вечно мигает "no link". */
            if (was_bonded) {
                char a[18], label[40];
                bda_str(&peer, a, sizeof(a));
                device_label(a, label, sizeof(label));
                ESP_LOGW(TAG, "peer %s rejected encryption (0x%02x): removing stale bond", a,
                         event->enc_change.status);
                ble_gap_unpair(&peer);
                bonds_refresh();
                eventlog_add(EVT_DISCONNECT, label, "BLE",
                             "устройство не помнит пару — нужно сопряжение заново", -1);
            }
        }
        break;
    }
    case BLE_GAP_EVENT_NOTIFY_RX: {
        const int idx = link_find_conn(event->notify_rx.conn_handle);
        if (idx < 0) {
            break;
        }
        uint8_t buf[MAX_PAYLOAD];
        uint16_t len = event->notify_rx.om->om_len;
        if (len > sizeof(buf)) {
            len = sizeof(buf);
        }
        os_mbuf_copydata(event->notify_rx.om, 0, len, buf);
        char a[18];
        bda_str(&s_links[idx].addr, a, sizeof(a));

        lock();
        const bool capture_here = s_cap.active && s_cap.state == 1 && addr_same(s_cap.addr, a);
        if (capture_here) {
            hex_of(buf, len, s_cap.value, sizeof(s_cap.value));
            hex_of(buf, len, s_cap.hex, sizeof(s_cap.hex));
            s_cap.state = 2;
        }
        unlock();

        if (!capture_here) {
            handle_payload(a, buf, len);
            /* Диагностика: каждая нотификация пульта до любой фильтрации —
             * отличает "нет отчётов" от "коды не совпадают". */
            {
                char hx[3 * 32 + 1];
                size_t off = 0;
                for (size_t bi = 0; bi < len && off + 3 < sizeof(hx); bi++) {
                    off += (size_t)snprintf(hx + off, sizeof(hx) - off, "%02X ", buf[bi]);
                }
                hx[off > 0 ? off - 1 : 0] = 0;
                ESP_LOGI(TAG, "report from %s (%u B): %s", a, (unsigned)len, hx);
            }
        }
        break;
    }
    case BLE_GAP_EVENT_DISC:
        s_last_adv_us = esp_timer_get_time();
        on_discovered(&event->disc);
        break;
#if CONFIG_BT_NIMBLE_EXT_ADV
    case BLE_GAP_EVENT_EXT_DISC: {
        /* BLE 5 сообщает расширенные PDU собственным событием: устройство,
         * рекламирующееся только на вторичных каналах, невидимо для обработчика устаревшей рекламы (legacy). */
        const struct ble_gap_ext_disc_desc *d = &event->ext_disc;
        /* От этой метки зависит сторож тишины; раньше она ставилась только в
         * ветке устаревшей рекламы (legacy), поэтому при трафике BLE5 сторож перезапускал scan каждые
         * несколько секунд, и короткие импульсы пробуждения пропускались. */
        s_last_adv_us = esp_timer_get_time();
        /* Кормим того же обработчика, что и сканер устаревшей рекламы (legacy): он записывает
         * устройство И ставит в очередь подключение для bonded-пира. Раньше
         * расширенную рекламу только записывали, поэтому мышь, рекламирующаяся
         * через BLE5, была видна в списке, но плата не пыталась к ней подключиться. */
        struct ble_gap_disc_desc dd;
        memset(&dd, 0, sizeof(dd));
        const bool conn_pdu = (d->props & BLE_HCI_ADV_CONN_MASK) != 0 &&
                              (d->props & BLE_HCI_ADV_SCAN_RSP_MASK) == 0;
        dd.event_type = conn_pdu ? BLE_HCI_ADV_RPT_EVTYPE_ADV_IND
                                 : BLE_HCI_ADV_RPT_EVTYPE_NONCONN_IND;
        dd.addr = d->addr;
        dd.rssi = d->rssi;
        dd.data = d->data;
        dd.length_data = d->length_data;
        on_discovered(&dd);
        break;
    }
#endif
    case BLE_GAP_EVENT_DISC_COMPLETE: {
        /* Запоздавшее завершение отменённого старого скана может прийти
         * после старта нового поколения. Его нельзя принимать за завершение
         * текущего скана, иначе status_task запустит ещё одну задачу. Новый
         * скан длится 30 с, поэтому событие в первые 500 мс — чужое. */
        if (s_scanning &&
            (esp_timer_get_time() - s_scan_started_us) < 500000LL) {
            ESP_LOGI(TAG, "stale scan complete ignored");
            break;
        }
        s_scanning = false;
        s_scan_stopped_us = esp_timer_get_time();
        ESP_LOGI(TAG, "scan finished");
        ble_addr_t peer;
        bool go = false;
        lock();
        if (s_pending_connect.pending) {
            s_pending_connect.pending = false;
            peer = s_pending_connect.peer;
            go = true;
        }
        unlock();
        if (go) {
            ESP_LOGI(TAG, "scan stopped, connecting now");
            if (connect_now(&peer) != ESP_OK) {
                pair_fail("не удалось начать подключение");
            }
        }
        break;
    }
    default:
        break;
    }
    return 0;
}

/* ---- собственный GATT-сервис дашборда ---------------------------------- */
static int gatt_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    const ble_uuid_t *uuid = ctxt->chr->uuid;
    if (ble_uuid_cmp(uuid, &s_nus_rx.u) == 0 && ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        /* Телефон может управлять светофором по BLE; считаем это payload пира. */
        uint8_t buf[MAX_PAYLOAD];
        uint16_t len = ctxt->om->om_len;
        if (len > sizeof(buf)) {
            len = sizeof(buf);
        }
        os_mbuf_copydata(ctxt->om, 0, len, buf);
        handle_payload("PHONE", buf, len);
        return 0;
    }
    if (ble_uuid_cmp(uuid, &s_nus_tx.u) == 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    return BLE_ATT_ERR_INVALID_HANDLE;
}

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_nus_svc.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                {.uuid = &s_nus_rx.u,
                 .access_cb = gatt_access_cb,
                 .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP},
                {.uuid = &s_nus_tx.u,
                 .access_cb = gatt_access_cb,
                 .flags = BLE_GATT_CHR_F_NOTIFY,
                 .val_handle = &s_tx_val_handle},
                {0}},
    },
    {0},
};

/* ---- жизненный цикл хоста ----------------------------------------------- */
static void on_reset(int reason)
{
    ESP_LOGW(TAG, "host reset, reason %d", reason);
    s_synced = false;
}

static void on_sync(void)
{
    if (ble_hs_util_ensure_addr(0) != 0 || ble_hs_id_infer_auto(0, &s_own_addr_type) != 0) {
        ESP_LOGE(TAG, "cannot determine own address");
        return;
    }
    /* Мыши и некоторые клавиатуры меняют MAC при каждом подключении (разрешимые
     * приватные адреса). При включённом разрешении хост сопоставляет этот
     * случайный адрес обратно с bonded identity, поэтому сохранённое устройство
     * продолжает совпадать после перезагрузки, а не выглядит новым пиром. */
    /* Разрешение адресов пиров: нужно для мышей, меняющих MAC.
     * На ESP32 список разрешения по умолчанию принадлежит контроллеру
     * (CONFIG_BT_NIMBLE_HOST_BASED_PRIVACY=n), поэтому host-side вызов есть
     * только при включённой host-based privacy. */
#ifdef CONFIG_BT_NIMBLE_HOST_BASED_PRIVACY
    s_resolv_rc = ble_hs_pvcy_set_resolve_enabled(1);
#else
    s_resolv_rc = 0;
#endif
    ESP_LOGI(TAG, "peer address resolution: rc=%d", s_resolv_rc);
    ble_addr_t own;
    if (ble_hs_id_copy_addr(s_own_addr_type, own.val, NULL) == 0) {
        snprintf(s_status.addr, sizeof(s_status.addr), "%02X:%02X:%02X:%02X:%02X:%02X", own.val[5],
                 own.val[4], own.val[3], own.val[2], own.val[1], own.val[0]);
        /* Фиксированное имя: клиенты могут кешировать его между переподключениями. */
        snprintf(s_ble_name, sizeof(s_ble_name), "%s", CFG_BT_ID_RADIO);
        ble_svc_gap_device_name_set(s_ble_name);
        snprintf(s_status.name, sizeof(s_status.name), "%s", s_ble_name);
        ESP_LOGI(TAG, "BLE name %s, address %s", s_ble_name, s_status.addr);
    }
    bonds_refresh();
    s_synced = true;
    s_status.state = 3;
    adv_restart();
}

static void host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* Обслуживание: таймауты и поддержание связи с сохранёнными устройствами. */
static void status_task(void *arg)
{
    (void)arg;
    int tick = 0;
    for (;;) {
        const int64_t now = esp_timer_get_time();

        lock();
        if (s_pair.active && s_pair.state != BT_PAIR_PAIRED && s_pair.state != BT_PAIR_FAILED &&
            now - s_pair.started_us > PAIR_TIMEOUT_US) {
            s_pair.state = BT_PAIR_FAILED;
            snprintf(s_pair.error, sizeof(s_pair.error), "таймаут сопряжения");
        }
        if (s_cap.active && s_cap.state == 1 && now - s_cap.started_us > CAPTURE_TIMEOUT_US) {
            s_cap.state = 3;
        }
        unlock();

        /* Полностью выключенный BLE: никаких новых подключений/сканирований и обращений к
         * PSRAM-кэшам (s_links/s_seen/s_last/...). Это состояние используется
         * и при OTA: пока flash пишет при отключённом кэше PSRAM, стек BLE
         * должен быть неподвижен. */
        if (!s_bt_enabled) {
            if (s_wake) {
                xSemaphoreTake(s_wake, pdMS_TO_TICKS(50));
            } else {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            continue;
        }

        /* Заводской сброс требует чистого листа: удаляем все сохранённые bond'ы. */
        if (s_wipe_bonds) {
            s_wipe_bonds = false;
            static ble_addr_t victims[MAX_BONDS];
            int nb = 0;
            lock();
            nb = s_bond_count;
            if (nb > MAX_BONDS) {
                nb = MAX_BONDS;
            }
            memcpy(victims, s_bonds, sizeof(ble_addr_t) * (size_t)nb);
            unlock();
            for (int i = 0; i < nb; i++) {
                const int idx = link_find_addr(&victims[i]);
                if (idx >= 0 && s_links[idx].live) {
                    ble_gap_terminate(s_links[idx].conn, BLE_ERR_REM_USER_CONN_TERM);
                    vTaskDelay(pdMS_TO_TICKS(120));
                }
                ble_gap_unpair(&victims[i]);
                ble_store_util_delete_peer(&victims[i]);
            }
            bonds_refresh();
            ESP_LOGW(TAG, "factory reset: %d bond(s) erased (left: %d)", nb, s_bond_count);
            eventlog_add(EVT_DISCONNECT, "sysdash", "BLE", "заводской сброс: пары удалены", -1);
        }

        /* Отложенная отвязка (unpair) выполняется здесь (в задаче обслуживания BLE), а не в
         * HTTP-обработчике, который его поставил в очередь. */
        {
            ble_addr_t peer;
            bool pending = false;
            lock();
            if (s_unpair_req.pending) {
                s_unpair_req.pending = false;
                peer = s_unpair_req.peer;
                pending = true;
            }
            unlock();
            if (pending) {
                const int idx = link_find_addr(&peer);
                if (idx >= 0 && s_links[idx].live) {
                    ble_gap_terminate(s_links[idx].conn, BLE_ERR_REM_USER_CONN_TERM);
                }
                const int rc = ble_gap_unpair(&peer);
                const int rcs = ble_store_util_delete_peer(&peer);
                bonds_refresh();
                ESP_LOGI(TAG, "unpair executed: rc=%d store_rc=%d bonds=%d", rc, rcs, s_bond_count);
                /* Запрос "спарить заново" не должен обгонять эту отвязку: только
                 * теперь безопасно подключаться и согласовывать новые ключи. */
                lock();
                const bool wants_pair = s_pair.active && s_pair.state == BT_PAIR_CONNECTING &&
                                        bda_same(&s_pair.peer, &peer);
                unlock();
                if (wants_pair) {
                    conn_queue_push(&peer);
                    ESP_LOGI(TAG, "bond dropped, starting the fresh pairing connection");
                }
            }
        }

        /* Подключение по обнаружению из колбэка обнаружения (discovery), поставленное в очередь. */
        {
            ble_addr_t peer;
            const bool pending = s_synced && conn_queue_pop(&peer);
            if (pending) {
                const esp_err_t cerr = connect_now_from_task(&peer);
                if (cerr != ESP_OK) {
                    char a[18];
                    bda_str(&peer, a, sizeof(a));
                    retry_pace(a, 1);
                    /* Немедленного повтора стоит только занятый контроллер;
                     * недоступного пира подхватит следующая реклама. */
                    if (cerr == ESP_ERR_INVALID_STATE) {
                        conn_queue_push(&peer);
                    }
                }
            }
        }

        if (!s_synced) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        /* RSSI и счётчики меняются медленно: раза в секунду достаточно, и вызовы
         * хоста не попадают на быстрый путь. */
        if ((tick % 5) == 0) {
            uint8_t links = 0, subs = 0;
            for (int i = 0; i < MAX_LINKS; i++) {
                if (!s_links[i].used || !s_links[i].live) {
                    continue;
                }
                links++;
                int8_t rssi = 0;
                if (s_links[i].live && ble_gap_conn_rssi(s_links[i].conn, &rssi) == 0) {
                    s_links[i].rssi = rssi;
                }
            }
            for (int i = 0; i < MAX_SUBS; i++) {
                subs += s_subs[i].used ? 1 : 0;
            }
            lock();
            s_status.links = links;
            s_status.subscribers = subs;
            unlock();
        }

        /* Фоновый скан — пассивный и только для пропавших bonded-пультов;
         * активный запускается явно кнопкой/диалогом (см. force_scan). */
        tick++;
        /* Сторож: процедура подключения, которая так и не отчиталась, держала бы
         * флаг "inflight" и навсегда блокировала все будущие подключения. */
        if (s_conn_inflight && (esp_timer_get_time() - s_conn_started_us) > 15LL * 1000 * 1000) {
            ESP_LOGW(TAG, "connect watchdog: clearing a stuck attempt");
            s_conn_inflight = false;
            s_connecting = false;
            /* Слоты попыток, по которым так и не пришло событие подключения,
             * тоже освобождаем: иначе они навсегда блокируют повторные попытки. */
            for (int i = 0; i < MAX_LINKS; i++) {
                if (s_links[i].used && !s_links[i].live) {
                    s_links[i].used = false;
                }
            }
        }
        /* Сторож: scan может быть отменён подключением и не перезапуститься,
         * оставляя радио молчащим, пока всё ещё сообщается "сканирование". Если
         * за 20 с не пришло ни одной рекламы, запускаем новый scan. */
        if (s_scanning) {
            const int64_t now_us2 = esp_timer_get_time();
            /* Контроллер сообщает каждый адрес лишь раз за сессию scan, поэтому
             * долгий scan молча скрывает уже услышанные устройства (вот почему
             * после часа простоя ничего не переподключалось). Поэтому каждый scan
             * ограничен (см. scan_task) и сразу перезапускается здесь, когда стихнет. */
            const bool dead = (now_us2 - s_last_adv_us) > 6LL * 1000 * 1000 &&
                              (now_us2 - s_scan_started_us) > 3LL * 1000 * 1000;
            if (dead) {
                ESP_LOGI(TAG, "scan restart (no reports)");
                s_scan_stopped_us = esp_timer_get_time();
                ble_gap_disc_cancel();
                s_scanning = false;
                s_last_kick_us = 0;
            }
        } else if (s_bt_enabled && (esp_timer_get_time() - s_scan_stopped_us) > 2000000LL && scan_seen_recently()) {
            /* Отклонённый disc_cancel оставляет контроллер сканирующим, пока флаг
             * говорит "idle"; тогда каждое подключение падает с EBUSY и ничего не
             * переподключается. Рекламный трафик доказывает, что радио слушает. */
            ESP_LOGI(TAG, "advertisements seen while flag was idle: scan resynced");
            s_scanning = true;
            s_scan_started_us = esp_timer_get_time();
        }
        /* Автоматический фоновый скан возвращён для быстрого пробуждения
         * bonded-пультов, но теперь он ПАССИВНЫЙ (без SCAN_REQ/SCAN_RSP):
         * активный скан только для явного поиска/сопряжения. */
        const int64_t now_us_scan = esp_timer_get_time();
        const bool force_scan = s_scan_hold || s_pair.active ||
                                (s_force_scan_until_us != 0 && now_us_scan < s_force_scan_until_us);
        const bool someone_missing = link_count() < bond_count_cached();
        const bool want_scan = someone_missing || force_scan;
        const bool want_active = force_scan;
        if (want_scan) {
            if (s_scanning && s_scan_mode_active != want_active) {
                /* Смена пассивный↔активный: отменяем текущий скан; после
                 * DISC_COMPLETE/паузы bt_scan_kick запустит нужный режим. */
                ble_gap_disc_cancel();
                s_scanning = false;
                s_scan_stopped_us = now_us_scan;
                s_last_kick_us = now_us_scan;
            }
            if (s_missing_since_us == 0) {
                s_missing_since_us = now_us_scan;
            }
            bt_scan_kick();
        } else {
            s_missing_since_us = 0;
            /* Радио полностью отдано Wi‑Fi. После сна пульта сначала нажмите
             * кнопку поиска на странице «Пульты» (она задаёт force_scan). */
            if (s_scanning) {
                ble_gap_disc_cancel();
                s_scanning = false;
                s_scan_stopped_us = esp_timer_get_time();
                s_last_kick_us = 0;
            }
        }

        /* Bonded-устройства, ещё не сохранённые, достигаются так же: колбэк
         * discovery ставит подключение в очередь, как только пир рекламируется.
         * Слепые повторы из этой задачи и ловили assert контроллера. */
        /* Спящий режим до постановки в очередь (свежая реклама будит сразу) или
         * на 200 мс. */
        if (s_wake) {
            xSemaphoreTake(s_wake, pdMS_TO_TICKS(200));
        } else {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
}

/* ---- сканирование ------------------------------------------------------- */
static void scan_task(void *arg)
{
    const uint32_t gen = (uint32_t)(uintptr_t)arg;
    if (!s_synced) {
        if (gen == s_scan_gen) {
            s_scanning = false;
        }
        vTaskDelete(NULL);
        return;
    }
    struct ble_gap_disc_params params;
    memset(&params, 0, sizeof(params));
    /* Фон для bonded-пультов: пассивный приём (passive), без отправки
     * SCAN_REQ/SCAN_RSP, и без повторов в NimBLE. Явный поиск/сопряжение —
     * активный скан. Это разгружает общее радио и внутреннюю RAM. */
    const bool active_scan = s_scan_mode_active;
    /* После переноса host-буферов NimBLE в PSRAM (free internal ~60–70 КБ)
     * можно вернуть быстрое окно: пассивный фон 30 мс из 60 (50 %), активный
     * явный поиск 50 мс из 60 (83 %). */
    params.itvl = 0x0060;
    params.window = active_scan ? 0x0050 : 0x0030;
    params.passive = active_scan ? 0 : 1;
    params.filter_duplicates = active_scan ? 0 : 1;
    if (gen != s_scan_gen) {
        /* Пока задача стартовала, её уже сменило новое поколение. */
        vTaskDelete(NULL);
        return;
    }
    s_scanning = true;
    /* Один длинный scan вместо цепочки восьмисекундных: перезапуск scan, пока
     * контроллер ещё сносит предыдущий, падает с EBUSY, и радио большую часть
     * времени ничего не делает. Scan останавливается, только когда нужно
     * установить подключение. */
    s_scan_started_us = esp_timer_get_time();
    /* Ограничен, а не BLE_HS_FOREVER: новая сессия scan сбрасывает фильтр
     * дубликатов контроллера, который иначе скрывает каждый уже однажды
     * сообщённый адрес. 30 с дают крошечный разрыв (~200 мс) и свежий фильтр. */
    const int rc = ble_gap_disc(s_own_addr_type, 30000, &params, gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        /* Scan, который контроллер уже не отслеживает (отклонённая отмена),
         * продолжает работать; запрос нового возвращает EALREADY. Если считать это
         * сбоем, kick перезапускал scan каждую секунду, и радио вообще не слушало. */
        ESP_LOGW(TAG, "scan not started: rc=%d", rc);
        if (gen == s_scan_gen) {
            s_scanning = false;
            s_last_kick_us = esp_timer_get_time() + 3000000LL;   /* отступаем */
        }
    }
    /* Ждём завершения именно своего поколения: новый скан мог уже выставить
     * s_scanning=true, и старый экземпляр не должен из-за этого жить вечно. */
    while (s_scanning && gen == s_scan_gen) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    vTaskDelete(NULL);
}

/* ---- публичный API ------------------------------------------------------ */
void bt_init(void)
{
    /* Информационные простыни NimBLE/GATT о каждом сканировании заполняли
     * кольцо системного лога за ~35 минут, вытесняя ошибки за сутки.
     * Предупреждения и ошибки остаются видны; диагностика сканирования — DEBUG. */
    esp_log_level_set("NimBLE", ESP_LOG_WARN);
    esp_log_level_set(TAG, ESP_LOG_WARN);
    memset(&s_status, 0, sizeof(s_status));
    memset(s_links, 0, sizeof(s_links));
    memset(s_subs, 0, sizeof(s_subs));
    memset(s_seen, 0, sizeof(s_seen));
    memset(&s_pair, 0, sizeof(s_pair));
    memset(&s_cap, 0, sizeof(s_cap));
    memset(&s_light, 0, sizeof(s_light));
    s_lock = xSemaphoreCreateMutex();
    s_wake = xSemaphoreCreateBinary();
    s_status.enabled = true;
    s_status.state = 1;
    s_status.tx_power = CFG_BT_TX_POWER;

    if (nimble_port_init() != ESP_OK) {
        ESP_LOGE(TAG, "nimble init failed");
        s_status.enabled = false;
        s_status.state = 0;
        return;
    }
    /* Без этого у хоста нет колбэков хранилища: ble_store_read возвращает
     * ENOTSUP, SMP не запускается, и сопряжение молча не происходит. */
    ble_store_config_init();

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;   /* сопряжение Just Works */
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    /* Только SC: один sm_sc ещё допускает откат к устаревшему сопряжению (legacy) с пиром без
     * Secure Connections, а такую связь нельзя помечать "SC". С sm_sc_only
     * устаревший пир просто проваливает обмен ключами, остаётся открытой
     * (незашифрованной) связью и показывается как "без защиты". */
    ble_hs_cfg.sm_sc_only = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(s_gatt_svcs);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(s_gatt_svcs);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "GATT registration failed: %d", rc);
    }
    nimble_port_freertos_init(host_task);
    s_status.state = 2;
    xTaskCreate(status_task, "bt_status", 4096, NULL, 4, NULL);
#if NIMBLE_BLE_SM
    ESP_LOGI(TAG, "NimBLE SM compiled in (legacy=%d sc=%d)", MYNEWT_VAL(BLE_SM_LEGACY), MYNEWT_VAL(BLE_SM_SC));
#else
    ESP_LOGW(TAG, "NimBLE built WITHOUT the security manager: pairing cannot work");
#endif
    ESP_LOGI(TAG, "NimBLE started (BLE only; the ESP32-S3 has no Classic support)");
}

void bt_get_status(bt_status_t *out)
{
    if (!out) {
        return;
    }
    lock();
    *out = s_status;
    unlock();
    /* Живая обратная связь по scan для страницы: слушает ли радио, сколько
     * устройств услышано недавно и как давно в эфире тишина. */
    const int64_t now = esp_timer_get_time();
    const int64_t age = s_last_adv_us > 0 ? now - s_last_adv_us : -1;
    out->scanning = s_scanning && s_bt_enabled;
    if (!s_bt_enabled) {
        out->enabled = false;
        out->state = 0;
        out->scanning = false;
    }
    out->scan_age_s = age < 0 ? 0xFFFF : (uint16_t)(age / 1000000LL);
    uint16_t heard = 0;
    lock();
    for (int i = 0; i < MAX_SEEN; i++) {
        if (s_seen[i].used && (now - s_seen[i].seen_us) < 5000000LL) {
            heard++;
        }
    }
    unlock();
    out->seen = heard;
}

static esp_err_t scan_start(bool clear_seen, bool active)
{
    if (!s_synced) {
        return ESP_ERR_INVALID_STATE;
    }
    const int64_t now = esp_timer_get_time();
    /* Scan может молча умереть, пока флаг остаётся: контроллер сохраняет
     * состояние "scanning", но ничего не сообщает. Без этой проверки каждый
     * запрос перезапуска отклонялся, и радио молчало минутами. */
    const bool stale = s_scanning &&
                       (now - s_last_adv_us) > 30LL * 1000 * 1000;
    if (s_scanning && !stale) {
        if (clear_seen) {
            s_last_scan_us = now;
            lock();
            memset(s_seen, 0, sizeof(s_seen));
            unlock();
        }
        s_clear_seen_pending = false;
        return ESP_OK;
    }
    if (stale) {
        ESP_LOGW(TAG, "scan looks dead (%.0f s without reports): restarting",
                 (double)(now - s_last_adv_us) / 1e6);
        s_scan_stopped_us = now;
        ble_gap_disc_cancel();
        s_scanning = false;
    }
    /* Страница может долбить "обновить" так быстро, как кликает пользователь;
     * каждый scan стоит задачу и всплеск событий, поэтому ограничиваем частоту. */
    if (clear_seen && s_last_scan_us != 0 && now - s_last_scan_us < 3000000LL) {
        return ESP_OK;
    }
    if (clear_seen) {
        s_last_scan_us = now;
        lock();
        memset(s_seen, 0, sizeof(s_seen));
        unlock();
    }
    s_scan_mode_active = active;
    s_clear_seen_pending = false;
    s_status.state = 2;
    /* Занимаем флаг до запуска задачи, иначе два kick'а в одном окне создают два
     * scan, и один из них падает с EBUSY. */
    const uint32_t gen = ++s_scan_gen;
    s_scanning = true;
    if (xTaskCreate(scan_task, "bt_scan", 4096, (void *)(uintptr_t)gen, 4, NULL) != pdPASS) {
        if (gen == s_scan_gen) {
            s_scanning = false;
        }
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "scan started (clear=%d, active=%d)", (int)clear_seen, (int)active);
    return ESP_OK;
}

esp_err_t bt_scan_start(uint32_t duration_ms)
{
    /* Явный scan (кнопка на странице) должен работать, даже когда все устройства
     * уже подключены, поэтому он временно перекрывает правило "scan не нужен"
     * ниже. */
    s_force_scan_until_us = esp_timer_get_time() + (int64_t)(duration_ms ? duration_ms : 15000) * 1000LL;
    s_last_kick_us = 0;
    s_clear_seen_pending = true;
    /* Если сейчас работает фоновый пассивный скан, status_task увидит
     * force_scan, отменит его и через паузу запустит активный. */
    return scan_start(true, true);
}

void bt_set_enabled(bool on)
{
    lock();
    s_bt_enabled = on;
    s_status.enabled = on;
    if (!on) {
        s_status.state = 0;
        s_status.scanning = false;
        s_scan_hold = false;
    } else {
        s_status.state = s_synced ? 3 : 1;
    }
    unlock();

    if (!s_synced) {
        return;
    }
    if (!on) {
        ble_gap_disc_cancel();
        /* Оставленная в процессе процедура connect блокирует все последующие
         * попытки: контроллер отвечает EALREADY, а события статуса так и нет. */
        ble_gap_conn_cancel();
        s_scanning = false;
        s_last_kick_us = 0;
#if CONFIG_BT_NIMBLE_EXT_ADV
        ble_gap_ext_adv_stop(0);
#else
        ble_gap_adv_stop();
#endif
        /* Остановить только scan — это не "Bluetooth выключен": живые связи
         * продолжают работать, и пульты остаются подключёнными. Рвём все связи,
         * чтобы радио действительно освободилось. */
        uint16_t conns[MAX_LINKS];
        int nconn = 0;
        lock();
        for (int i = 0; i < MAX_LINKS; i++) {
            if (s_links[i].live) {
                conns[nconn++] = s_links[i].conn;
            }
        }
        unlock();
        for (int i = 0; i < nconn; i++) {
            const int trc = ble_gap_terminate(conns[i], BLE_ERR_REM_USER_CONN_TERM);
            ESP_LOGW(TAG, "terminate conn %u rc=%d", conns[i], trc);
        }
        ESP_LOGW(TAG, "bluetooth OFF (radio released to Wi-Fi, %d link(s) dropped)", nconn);
        char msg[128];
        snprintf(msg, sizeof(msg), "Bluetooth выключен (%d связей разорвано)", nconn);
        eventlog_add(EVT_DISCONNECT, "Bluetooth", "BLE", msg, -1);
    } else {
        adv_restart();
        s_last_kick_us = 0;
        /* Активный скан запустится только при force_scan/сопряжении. */
        ESP_LOGW(TAG, "bluetooth ON");
        eventlog_add(EVT_CONNECT, "Bluetooth", "BLE", "Bluetooth включён", 0);
    }
}

bool bt_is_enabled(void)
{
    return s_bt_enabled;
}

/* OTA: дождаться, пока отмена scan/connect и разрыв связей действительно
 * завершатся в колбэках NimBLE. Только после этого можно писать flash, не
 * рискуя обращением к PSRAM из BLE при отключённом кэше. */
bool bt_wait_quiescent(uint32_t timeout_ms)
{
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    for (;;) {
        lock();
        bool busy = s_scanning || s_conn_inflight || s_connecting || s_pending_connect.pending;
        for (int i = 0; i < MAX_LINKS; i++) {
            if (s_links[i].used || s_links[i].live) {
                busy = true;
            }
        }
        const int qn = s_conn_q.count;
        if (qn > 0) {
            s_conn_q.count = 0;   /* сбросить недоставленные попытки на время OTA */
        }
        unlock();
        if (!busy) {
            return true;
        }
        if (esp_timer_get_time() >= deadline) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
void bt_scan_hold(bool on)
{
    s_scan_hold = on;
    if (on) {
        s_last_kick_us = 0;
    } else {
        /* Закрытие диалога добавления отменяет и длительный force_scan,
         * иначе скан жил бы до конца 60-секундного окна. */
        s_force_scan_until_us = 0;
    }
}

/* Запуск нужного режима: пассивный фон для пропавших bonded-пультов либо
 * активный по явному запросу (кнопка/диалог). */
void bt_scan_kick(void)
{
    if (!s_bt_enabled) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    /* Не сканируем, пока реально идёт попытка подключения или сопряжение:
     * активный scan заставляет NimBLE откладывать connect (EBUSY), и попытка
     * умирает. Считаются только состояния "в процессе" — завершённое сопряжение
     * раньше держало "занято" вечно и молча отключало фоновый scan. */
    lock();
    const bool busy = s_connecting ||
                      (s_pair.active && (s_pair.state == BT_PAIR_CONNECTING ||
                                         s_pair.state == BT_PAIR_SECURING));
    unlock();
    if (busy || s_scanning || now - s_last_kick_us < 1200000LL) {
        return;
    }
    s_last_kick_us = now;
    const bool active = s_scan_hold || s_pair.active ||
                        (s_force_scan_until_us != 0 && now < s_force_scan_until_us);
    scan_start(s_clear_seen_pending, active);
}

bool bt_is_scanning(void)
{
    return s_scanning;
}

size_t bt_seen_count(void)
{
    size_t n = 0;
    lock();
    for (int i = 0; i < MAX_SEEN; i++) {
        n += s_seen[i].used ? 1 : 0;
    }
    unlock();
    return n;
}

esp_err_t bt_connect(const char *addr)
{
    char norm[18];
    ble_addr_t peer;
    if (!addr || !settings_normalize_addr(addr, norm, sizeof(norm)) ||
        !str_bda_type(norm, bt_addr_type(norm), &peer)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_synced) {
        return ESP_ERR_INVALID_STATE;
    }
    if (link_find_addr(&peer) >= 0) {
        return ESP_ERR_INVALID_STATE;
    }
    return connect_peer(&peer);
}

esp_err_t bt_disconnect(const char *addr)
{
    char norm[18];
    ble_addr_t peer;
    if (!addr || !settings_normalize_addr(addr, norm, sizeof(norm)) ||
        !str_bda_type(norm, bt_addr_type(norm), &peer)) {
        return ESP_ERR_INVALID_ARG;
    }
    const int idx = link_find_addr(&peer);
    if (idx < 0 || !s_links[idx].live) {
        return ESP_ERR_NOT_FOUND;
    }
    const int rc = ble_gap_terminate(s_links[idx].conn, BLE_ERR_REM_USER_CONN_TERM);
    return rc == 0 ? ESP_OK : ESP_FAIL;
}

bool bt_is_connected(const char *addr)
{
    char norm[18];
    ble_addr_t peer;
    if (!addr || !settings_normalize_addr(addr, norm, sizeof(norm)) ||
        !str_bda_type(norm, bt_addr_type(norm), &peer)) {
        return false;
    }
    const int idx = link_find_addr(&peer);
    return idx >= 0 && s_links[idx].live;
}

size_t bt_list_devices(bt_device_info_t *out, size_t max)
{
    if (!out || max == 0) {
        return 0;
    }
    const int64_t now = esp_timer_get_time();
    sysdash_device_t saved[SYS_MAX_BT_DEVICES];
    const size_t saved_n = settings_devices(saved, SYS_MAX_BT_DEVICES);

    size_t n = 0;
    lock();
    for (size_t i = 0; i < saved_n && n < max; i++) {
        bt_device_info_t *row = &out[n++];
        memset(row, 0, sizeof(*row));
        snprintf(row->addr, sizeof(row->addr), "%.*s", (int)sizeof(row->addr) - 1, saved[i].addr);
        device_label(saved[i].addr, row->name, sizeof(row->name));
        snprintf(row->adv_name, sizeof(row->adv_name), "%.*s", (int)sizeof(row->adv_name) - 1, saved[i].adv_name);
        for (int a = 0; a < CFG_ACT_COUNT; a++) {
            bt_cmd_to_text(&saved[i].cmd[a], row->cmd[a], sizeof(row->cmd[a]));
        }
        row->saved = true;
        row->is_ble = true;
        row->addr_type = saved[i].addr_type;
        row->rssi = -127;

        ble_addr_t peer;
        if (str_bda_type(saved[i].addr, saved[i].addr_type, &peer)) {
            row->bonded = bond_present_locked(&peer);
            const int li = link_find_identity(&peer);
            /* Оставлено намеренно: сохранённый пульт, у которого слот есть, но
             * подключения нет, — единственный способ показать спаренное
             * устройство как просто "рядом". Одна строка доказательства в кольце
             * ничего не стоит, а здоровая плата её не печатает. */
            if (li >= 0 && !s_links[li].live) {
                ESP_LOGW(TAG, "row saved=%s -> slot=%d live=0 conn=%u", saved[i].addr, li,
                         (unsigned)s_links[li].conn);
            }
            if (li >= 0) {
                row->connected = s_links[li].live;
                row->bonded = row->bonded || s_links[li].bonded;
                /* Только зашифрованная живая связь доказывает, что пара ещё
                 * действует: пульт мог забыть нас, пока наш NVS хранил ключи. */
                /* Сохранённый пульт, который подключён и принимает команды, УЖЕ
                 * спарен: пульты этой платы часто переподключаются на just-works
                 * ключах и не ставят флаг encrypted, из-за чего рабочее устройство
                 * показывалось как "пара не подтверждена". */
                row->confirmed = row->bonded || (s_links[li].live);
                /* Стек только SC: зашифрованная связь — это связь LE Secure
                 * Connections. Страница показывает для неё "SC", иначе "без защиты". */
                row->encrypted = s_links[li].live && s_links[li].encrypted;
                /* Закрытая связь хранит последний RSSI; показ его рядом с "не видно"
                 * создавал впечатление, что устройство в радиусе, хотя это не так. */
                if (row->connected) {
                    row->rssi = s_links[li].rssi;
                }
                row->has_battery = s_links[li].has_battery;
                row->battery = s_links[li].battery;
                row->events = s_links[li].events;
                row->last_event_s = s_links[li].last_event_s;
            } else {
                /* Пока пульт спит, слот исчезает; история сохранила время его
                 * последнего отчёта, поэтому таблица всё ещё может сказать "было N". */
                linkhist_t *h = hist_find(saved[i].addr);
                if (h) {
                    row->events = h->events;
                    row->last_event_s = h->last_s;
                }
            }
        }
        for (int s = 0; s < MAX_SEEN; s++) {
            if (s_seen[s].used && addr_same(s_seen[s].text, saved[i].addr)) {
                row->seen = (now - s_seen[s].seen_us) < SEEN_FRESH_US;
                /* Обнаружение старше окна свежести — это история, а не измерение:
                 * его RSSI создавал впечатление, что спящий пульт всё ещё отвечает. */
                if (row->seen) {
                    row->adv_rssi = s_seen[s].rssi;
                    if (row->rssi <= -127) {
                        row->rssi = s_seen[s].rssi;
                    }
                }
            }
        }
        if (s_pair.active && addr_same(s_pair.addr, saved[i].addr)) {
            row->pair_state = s_pair.state;
            utf8_copy(row->pair_error, sizeof(row->pair_error), s_pair.error);
        }
    }
    unlock();
    return n;
}

size_t bt_list_candidates(bt_device_info_t *out, size_t max)
{
    if (!out || max == 0) {
        return 0;
    }
    const int64_t now = esp_timer_get_time();
    size_t n = 0;
    lock();
    for (int i = 0; i < MAX_SEEN && n < max; i++) {
        if (!s_seen[i].used || !s_seen[i].connectable) {
            continue;
        }
        if ((now - s_seen[i].seen_us) > SEEN_FRESH_US) {
            continue;
        }
        sysdash_device_t dev;
        if (settings_find_device(s_seen[i].text, &dev) >= 0) {
            continue;
        }
        /* Bonded-устройство, ещё не сохранённое, всё ещё "в процессе": оно должно
         * оставаться в диалоге, чтобы можно было записать три команды. */
        bt_device_info_t *row = &out[n++];
        memset(row, 0, sizeof(*row));
        snprintf(row->addr, sizeof(row->addr), "%s", s_seen[i].text);
        snprintf(row->name, sizeof(row->name), "%s",
                 s_seen[i].name[0] ? s_seen[i].name : s_seen[i].text);
        snprintf(row->adv_name, sizeof(row->adv_name), "%s", s_seen[i].name);
        row->pairable = true;
        row->is_ble = true;
        row->addr_type = s_seen[i].addr_type;
        row->seen = true;
        row->rssi = s_seen[i].rssi;
        row->adv_rssi = s_seen[i].rssi;
        /* Bonded-устройство, снова начавшее рекламироваться, должно предлагаться
         * для записи трёх кодов, а не для повторного сопряжения. */
        row->bonded = bond_present_locked(&s_seen[i].addr);
        {
            const int li = link_find_addr(&s_seen[i].addr);
            if (li >= 0) {
                row->bonded = row->bonded || s_links[li].bonded;
                /* Сохранённый пульт, который подключён и принимает команды, УЖЕ
                 * спарен: пульты этой платы часто переподключаются на just-works
                 * ключах и не ставят флаг encrypted, из-за чего рабочее устройство
                 * показывалось как "пара не подтверждена". */
                row->confirmed = row->bonded || (s_links[li].live);
                row->connected = s_links[li].live;
                row->encrypted = s_links[li].live && s_links[li].encrypted;
            }
        }
        if (s_pair.active && addr_same(s_pair.addr, s_seen[i].text)) {
            row->pair_state = s_pair.state;
            utf8_copy(row->pair_error, sizeof(row->pair_error), s_pair.error);
        }
    }

    /* Bonded-устройство перестаёт рекламироваться, как только подключилось к нам,
     * и исчезло бы из диалога до записи его трёх кодов. */
    for (int b = 0; b < s_bond_count && n < max; b++) {
        char text[18];
        bda_str(&s_bonds[b], text, sizeof(text));
        bool dup = false;
        for (int i = 0; i < MAX_SEEN; i++) {
            if (s_seen[i].used && addr_same(s_seen[i].text, text)) {
                dup = true;
                break;
            }
        }
        sysdash_device_t dev;
        if (dup || settings_find_device(text, &dev) >= 0) {
            continue;
        }
        bt_device_info_t *row = &out[n++];
        memset(row, 0, sizeof(*row));
        snprintf(row->addr, sizeof(row->addr), "%s", text);
        device_label(text, row->name, sizeof(row->name));
        row->pairable = true;
        row->is_ble = true;
        row->bonded = true;
        row->addr_type = s_bonds[b].type;
        const int li = link_find_addr(&s_bonds[b]);
        if (li >= 0) {
            row->connected = s_links[li].live;
            row->encrypted = s_links[li].live && s_links[li].encrypted;
            /* Сохранённый пульт, который подключён и принимает команды, УЖЕ
                 * спарен: пульты этой платы часто переподключаются на just-works
                 * ключах и не ставят флаг encrypted, из-за чего рабочее устройство
                 * показывалось как "пара не подтверждена". */
                row->confirmed = row->bonded || (s_links[li].live);
            row->rssi = s_links[li].rssi;
        } else {
            row->rssi = -127;
        }
    }
    unlock();
    return n;
}

size_t bt_dump_seen(bt_seen_t *out, size_t max)
{
    if (!out || max == 0) {
        return 0;
    }
    const int64_t now = esp_timer_get_time();
    size_t n = 0;
    lock();
    for (int i = 0; i < MAX_SEEN && n < max; i++) {
        if (!s_seen[i].used) {
            continue;
        }
        bt_seen_t *row = &out[n++];
        memset(row, 0, sizeof(*row));
        snprintf(row->addr, sizeof(row->addr), "%s", s_seen[i].text);
        snprintf(row->name, sizeof(row->name), "%s", s_seen[i].name);
        row->rssi = s_seen[i].rssi;
        row->addr_type = s_seen[i].addr_type;
        row->connectable = s_seen[i].connectable;
        row->age_s = (uint32_t)((now - s_seen[i].seen_us) / 1000000LL);
        row->appearance = s_seen[i].appearance;
        row->hid = s_seen[i].hid;
        row->bonded = bond_present_locked(&s_seen[i].addr);
    }
    unlock();
    return n;
}

size_t bt_dump_bonds(bt_bond_t *out, size_t max)
{
    if (!out || max == 0) {
        return 0;
    }
    lock();
    size_t n = 0;
    for (int i = 0; i < s_bond_count && n < max; i++) {
        char text[18];
        bda_str(&s_bonds[i], text, sizeof(text));
        memset(&out[n], 0, sizeof(out[n]));
        snprintf(out[n].addr, sizeof(out[n].addr), "%s", text);
        out[n].addr_type = s_bonds[i].type;
        n++;
    }
    unlock();
    return n;
}
size_t bt_last_payloads(last_payload_t *out, size_t max)
{
    if (!out || max == 0) {
        return 0;
    }
    size_t n = 0;
    lock();
    /* API возвращает ПОСЛЕДНИЕ max отчётов (в хронологическом порядке), а не
     * первые max из кольца. Иначе при заполненном кольце >16 запрос
     * /api/bt/last?limit=64 отдавал старые записи и запись кнопок «не видела»
     * новые нажатия. */
    const int take = s_last.count < (int)max ? s_last.count : (int)max;
    for (int i = 0; i < take; i++) {
        const int idx = (s_last.next - take + i + LAST_PAYLOADS * 2) % LAST_PAYLOADS;
        out[n++] = s_last.item[idx];
    }
    unlock();
    return n;
}
/* Диагностика для страницы. Использует только кеш: вызов API хоста NimBLE из
 * HTTP-задачи вешает плату (host-задача выполняет свои колбэки). */
int bt_diag(char *out, size_t out_size)
{
    lock();
    const int bonded = s_bond_count;
    uint16_t conn = 0;
    bool encrypted = false;
    bool is_bonded = false;
    for (int i = 0; i < MAX_LINKS; i++) {
        if (s_links[i].used && s_links[i].live) {
            conn = s_links[i].conn;
            encrypted = s_links[i].encrypted;
            is_bonded = s_links[i].bonded;
            break;
        }
    }
    unlock();
    snprintf(out, out_size,
             "sm=%d bonds_count=%d conn=%u encrypted=%d bonded=%d resolv_rc=%d queue=%d",
             NIMBLE_BLE_SM, bonded, (unsigned)conn, encrypted ? 1 : 0, is_bonded ? 1 : 0,
             s_resolv_rc, s_conn_q.count);
    return 0;
}
/* Стабильный адрес для сохранения устройства: bonded identity, когда пир на связи
 * и использует меняющийся приватный адрес, иначе сам адрес. */
void bt_preferred_addr(const char *addr, char *out, size_t out_size)
{
    if (!out || out_size == 0) {
        return;
    }
    snprintf(out, out_size, "%s", addr ? addr : "");
    const int li = link_find_text(addr);
    if (li >= 0 && s_links[li].id_text[0] && !addr_same(s_links[li].id_text, addr)) {
        snprintf(out, out_size, "%s", s_links[li].id_text);
    }
}

void bt_label_for(const char *addr, char *out, size_t out_size)
{
    device_label(addr, out, out_size);
}
void bt_get_light(bt_light_t *out)
{
    if (!out) {
        return;
    }
    lock();
    out->action = s_light.action;
    out->matched = s_light.matched;
    out->seq = s_light.seq;
    out->uptime_s = s_light.uptime_s;
    snprintf(out->addr, sizeof(out->addr), "%s", s_light.addr);
    snprintf(out->device, sizeof(out->device), "%s", s_light.device);
    unlock();
}

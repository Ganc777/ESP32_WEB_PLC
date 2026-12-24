//==============================================================
// ESP32_WEB_PLC — монитор реальной доступности интернета
//--------------------------------------------------------------
// Wi-Fi может быть ассоциирован, но роутер без WAN. Поэтому канал
// выбираем не по wifi_stats.connected, а по ответу внешнего DNS-сервера
// на UDP-запрос. Проверки Wi-Fi и PPP независимы: сокет привязывается
// к своему netif через SO_BINDTODEVICE (если он не default).
//
// UDP выбран намеренно: TCP-проба раз в секунду оставляла соединения в
// TIME_WAIT (lwIP, 60 с), забивала пул из 24 сокетов и ломала httpd.
// UDP-сокет закрывается сразу и не занимает TCP PCB.
//
// Два неудачных цикла подряд снимают канал с учёта (гистерезис против
// коротких задержек 2G/радио). Приоритет — Wi-Fi, затем PPP.
// Переключение default netif/DNS выполняет modem_sim800.c.
//==============================================================
#include "net_health.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "eventlog.h"
#include "modem_sim800.h"
#include "wifi_net.h"

static const char *TAG = "net_health";

/* Внешние DNS-серверы. Достаточно ответа любого: он подтверждает, что
 * пакет дошёл до интернета и вернулся (даже NXDOMAIN считается ответом). */
static const char *const s_dns_servers[] = {
    "8.8.8.8",       /* Google Public DNS */
    "77.88.8.8",     /* Яндекс.DNS */
    "1.1.1.1",       /* Cloudflare */
};

#define NH_INTERVAL_MS       1000
#define NH_WIFI_BUDGET_MS    2000
#define NH_PPP_BUDGET_MS     5000
#define NH_PPP_REFRESH_MS    15000
#define NH_FAIL_LIMIT        3
#define NH_WIFI_RECOVER_GOOD 2
#define NH_WIFI_DWELL_US     (8LL * 1000 * 1000)

static volatile net_health_primary_t s_active = NET_HEALTH_NONE;
static bool s_wifi_ok;
static bool s_ppp_ok;
static uint8_t s_wifi_fail;
static uint8_t s_ppp_fail;
static uint8_t s_wifi_good;
static int64_t s_last_ppp_probe_us;
static int64_t s_last_switch_us;
static TaskHandle_t s_task;
/* Один постоянный UDP-сокет для Wi-Fi-пробы. Раньше socket()/close()
 * выполнялись каждую секунду; связанные с этим аллокации/фрагментация
 * снижали свободную внутреннюю RAM примерно на 10 КБ, и Wi‑Fi начинал
 * писать «m f null». */
static int s_dns_fd = -1;
static char s_dns_if[16] = "";

static int64_t now_us(void) { return esp_timer_get_time(); }

static bool interface_is_default(const char *ifname)
{
    if (!ifname || !ifname[0]) {
        return false;
    }
    esp_netif_t *def = esp_netif_get_default_netif();
    if (!def) {
        return false;
    }
    char name[16] = "";
    if (esp_netif_get_netif_impl_name(def, name) != ESP_OK) {
        return false;
    }
    return strcmp(name, ifname) == 0;
}

static int dns_socket(const char *ifname, const struct ifreq *ifr)
{
    if (s_dns_fd >= 0 && strcmp(s_dns_if, ifname) != 0) {
        close(s_dns_fd);
        s_dns_fd = -1;
        s_dns_if[0] = '\0';
    }
    if (s_dns_fd < 0) {
        const int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) {
            return -1;
        }
        /* Всегда привязываемся: default netif может смениться на PPP,
         * а проба Wi‑Fi должна остаться на Wi‑Fi. */
        if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, (const void *)ifr, sizeof(*ifr)) != 0) {
            close(fd);
            return -1;
        }
        s_dns_fd = fd;
        snprintf(s_dns_if, sizeof(s_dns_if), "%s", ifname);
    }
    return s_dns_fd;
}

/* Один UDP DNS-запрос (A ya.ru) ко всем внешним DNS сразу. Успех — получен
 * валидный ответ с тем же ID от одного из опрошенных серверов. */
static bool probe_channel(const char *ifname, int budget_ms)
{
    if (!ifname || !ifname[0] || budget_ms <= 0) {
        return false;
    }
    static const uint8_t qname[] = { 2, 'y', 'a', 3, 'r', 'u', 0 };
    const uint16_t id = (uint16_t)(0x4E00u ^ (uint32_t)(now_us() & 0xFFFF));
    uint8_t query[12 + sizeof(qname) + 4];
    memset(query, 0, sizeof(query));
    query[0] = (uint8_t)(id >> 8);
    query[1] = (uint8_t)(id & 0xFF);
    query[2] = 0x01;                 /* RD (желательна рекурсия) */
    query[5] = 1;                    /* QDCOUNT = 1 */
    memcpy(query + 12, qname, sizeof(qname));
    const size_t qoff = 12 + sizeof(qname);
    query[qoff + 1] = 1;             /* QTYPE = A */
    query[qoff + 3] = 1;             /* QCLASS = IN */

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, ifname, sizeof(ifr.ifr_name) - 1);
    ifr.ifr_name[sizeof(ifr.ifr_name) - 1] = '\0';
    const int fd = dns_socket(ifname, &ifr);
    if (fd < 0) {
        return false;
    }

    uint32_t servers[sizeof(s_dns_servers) / sizeof(s_dns_servers[0])];
    const int nservers = (int)(sizeof(s_dns_servers) / sizeof(s_dns_servers[0]));
    int sent = 0;
    for (int i = 0; i < nservers; i++) {
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(53);
        sa.sin_addr.s_addr = inet_addr(s_dns_servers[i]);
        servers[i] = sa.sin_addr.s_addr;
        if (servers[i] == INADDR_NONE) {
            continue;
        }
        if (sendto(fd, query, sizeof(query), 0,
                   (const struct sockaddr *)&sa, sizeof(sa)) == (int)sizeof(query)) {
            sent++;
        }
    }
    if (sent == 0) {
        close(s_dns_fd);
        s_dns_fd = -1;
        s_dns_if[0] = '\0';
        return false;
    }

    bool ok = false;
    const int64_t deadline = now_us() + (int64_t)budget_ms * 1000LL;
    for (;;) {
        const int64_t left_us = deadline - now_us();
        if (left_us <= 0) {
            break;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv;
        tv.tv_sec = (long)(left_us / 1000000LL);
        tv.tv_usec = (long)(left_us % 1000000LL);
        const int sr = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (sr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (sr == 0) {
            break;
        }
        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        uint8_t resp[128];
        const int n = recvfrom(fd, resp, sizeof(resp), 0,
                               (struct sockaddr *)&from, &fromlen);
        if (n < 12 || resp[0] != (uint8_t)(id >> 8) || resp[1] != (uint8_t)(id & 0xFF) ||
            (resp[2] & 0x80) == 0) {
            continue;    /* не наш/не ответ — ждём дальше до бюджета */
        }
        if (from.sin_port != htons(53)) {
            continue;
        }
        bool known = false;
        for (int i = 0; i < nservers; i++) {
            if (servers[i] != INADDR_NONE && servers[i] == from.sin_addr.s_addr) {
                known = true;
                break;
            }
        }
        if (known) {
            ok = true;
            break;
        }
    }
    /* fd остаётся открытым до следующей пробы: без лишних пересозданий/утечки RAM. */
    return ok;
}

/* PPP-проверка: сотовый оператор может не пропускать внешний UDP/53, зато
 * TCP через уже проверенный прокси-стек работает. Одно короткое TCP-подключение
 * раз в 10–15 с не забивает пул сокетов (в отличие от прежней пробы Wi‑Fi
 * каждую секунду). */
static bool nh_tcp_connect(const char *ifname, const char *ip, uint16_t port, int timeout_ms)
{
    if (!ifname || !ifname[0] || timeout_ms <= 0) {
        return false;
    }
    const in_addr_t addr = inet_addr(ip);
    if (addr == INADDR_NONE) {
        return false;
    }
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    if (!interface_is_default(ifname)) {
        struct ifreq ifr;
        memset(&ifr, 0, sizeof(ifr));
        strncpy(ifr.ifr_name, ifname, sizeof(ifr.ifr_name) - 1);
        ifr.ifr_name[sizeof(ifr.ifr_name) - 1] = '\0';
        if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, &ifr, sizeof(ifr)) != 0) {
            close(fd);
            return false;
        }
    }
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = addr;
    int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    bool ok = (rc == 0);
    if (!ok && errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        rc = select(fd + 1, NULL, &wfds, NULL, &tv);
        if (rc > 0) {
            int so_err = 0;
            socklen_t so_len = sizeof(so_err);
            ok = getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) == 0 && so_err == 0;
        }
    }
    if (ok) {
        /* На случай, если lwIP всё же учтёт закрытие: просим RST, а не FIN. */
        struct linger lin;
        lin.l_onoff = 1;
        lin.l_linger = 0;
        (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, &lin, sizeof(lin));
    }
    close(fd);
    return ok;
}

static bool probe_ppp_tcp(const char *ifname, int budget_ms)
{
    static const struct { const char *ip; uint16_t port; } targets[] = {
        { "1.1.1.1", 443 },
        { "8.8.8.8", 53 },
        { "77.88.55.242", 443 },
    };
    const int64_t deadline = now_us() + (int64_t)budget_ms * 1000LL;
    const int n = (int)(sizeof(targets) / sizeof(targets[0]));
    for (int i = 0; i < n; i++) {
        const int64_t left_us = deadline - now_us();
        if (left_us < 100000) {
            break;
        }
        const int slot = (int)(left_us / 1000) / (n - i);
        if (nh_tcp_connect(ifname, targets[i].ip, targets[i].port, slot)) {
            return true;
        }
    }
    return false;
}

static void log_route_change(net_health_primary_t old, net_health_primary_t now)
{
    const char *on = old == NET_HEALTH_WIFI ? "Wi-Fi" : (old == NET_HEALTH_PPP ? "GPRS" : "нет");
    const char *nn = now == NET_HEALTH_WIFI ? "Wi-Fi" : (now == NET_HEALTH_PPP ? "GPRS" : "нет");
    char msg[96];
    snprintf(msg, sizeof(msg), "основной канал: %s -> %s", on, nn);
    ESP_LOGI(TAG, "%s", msg);
    eventlog_add(now == NET_HEALTH_NONE ? EVT_DISCONNECT : EVT_CONNECT,
                 "Интернет", "монитор", msg, (int16_t)now);
}

static void net_health_task(void *arg)
{
    (void)arg;
    for (;;) {
        wifi_stats_t w;
        wifi_get_stats(&w);
        const bool wifi_link = w.connected && w.ip[0];
        const bool ppp_link = modem_is_gprs_connected();

        char wifi_if[16] = "";
        if (wifi_link) {
            esp_netif_t *wn = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            if (!wn || esp_netif_get_netif_impl_name(wn, wifi_if) != ESP_OK) {
                wifi_if[0] = '\0';
            }
        }

        bool wifi_probe_ok = false;
        if (wifi_link && wifi_if[0]) {
            wifi_probe_ok = probe_channel(wifi_if, NH_WIFI_BUDGET_MS);
        }
        {
            static bool logged, last_ok;
            static char last_if[16] = "";
            if (!logged || last_ok != wifi_probe_ok || strcmp(last_if, wifi_if) != 0) {
                logged = true;
                last_ok = wifi_probe_ok;
                snprintf(last_if, sizeof(last_if), "%s", wifi_if);
                ESP_LOGI(TAG, "Wi-Fi DNS probe if='%s' link=%d -> %s",
                         wifi_if, wifi_link ? 1 : 0, wifi_probe_ok ? "OK" : "fail");
            }
        }
        if (wifi_probe_ok) {
            s_wifi_ok = true;
            s_wifi_fail = 0;
            if (s_wifi_good < 255) {
                s_wifi_good++;
            }
        } else {
            s_wifi_good = 0;
            if (s_wifi_fail < NH_FAIL_LIMIT) {
                s_wifi_fail++;
            }
            if (!wifi_link || s_wifi_fail >= NH_FAIL_LIMIT) {
                s_wifi_ok = false;
            }
        }

        char ppp_if[16] = "";
        const bool ppp_have_if = ppp_link && modem_ppp_get_ifname(ppp_if, sizeof(ppp_if));
        const int64_t ppp_age_us = now_us() - s_last_ppp_probe_us;
        const int64_t ppp_due_us = (s_active == NET_HEALTH_PPP ? 10000LL : NH_PPP_REFRESH_MS) * 1000LL;
        const bool need_ppp = ppp_link && (
            /* Активный PPP — проверяем раз в 10 с, но только пока Wi-Fi не
             * подтвердился снова (тогда сразу возвращаемся на Wi-Fi). */
            (s_active == NET_HEALTH_PPP && !(wifi_link && s_wifi_ok) && ppp_age_us >= ppp_due_us) ||
            /* Wi-Fi под вопросом, а годного свежего результата PPP ещё нет. */
            ((!s_wifi_ok || s_wifi_fail > 0) && !s_ppp_ok));
        /* Пока Wi-Fi исправен, PPP вообще не трогаем: даже одно TCP-подключение
         * через 2G занимало секунды и совпадал с подвисаниями HTTP. Резерв
         * проверяется только когда Wi-Fi действительно начал сбоить. */
        if (need_ppp) {
            s_last_ppp_probe_us = now_us();
            const bool ok = ppp_have_if && probe_ppp_tcp(ppp_if, NH_PPP_BUDGET_MS);
            {
                static bool logged, last_ok;
                if (!logged || last_ok != ok) {
                    logged = true;
                    last_ok = ok;
                    ESP_LOGI(TAG, "PPP TCP probe if='%s' -> %s",
                             ppp_if, ok ? "OK" : "fail");
                }
            }
            if (ok) {
                s_ppp_ok = true;
                s_ppp_fail = 0;
            } else {
                if (s_ppp_fail < NH_FAIL_LIMIT) {
                    s_ppp_fail++;
                }
                if (!ppp_link || s_ppp_fail >= NH_FAIL_LIMIT) {
                    s_ppp_ok = false;
                }
            }
        } else if (!ppp_link) {
            s_ppp_ok = false;
            s_ppp_fail = NH_FAIL_LIMIT;
        }

        net_health_primary_t next = NET_HEALTH_NONE;
        bool wifi_ready = wifi_link && s_wifi_ok;
        if (s_active == NET_HEALTH_PPP) {
            /* После перехода на PPP не дёргаем default netif от каждого
             * случайно прошедшего UDP-ответа: нужны 2 успешные пробы подряд
             * и выдержка 8 с. Иначе единичная потеря DNS-пакета вызывала
             * Wi-Fi -> PPP -> Wi-Fi, шум драйвера и подвисание страницы. */
            wifi_ready = wifi_ready && s_wifi_good >= NH_WIFI_RECOVER_GOOD &&
                         now_us() - s_last_switch_us >= NH_WIFI_DWELL_US;
        }
        if (wifi_ready) {
            next = NET_HEALTH_WIFI;
        } else if (ppp_link && s_ppp_ok) {
            next = NET_HEALTH_PPP;
        }
        if (next != s_active) {
            const net_health_primary_t old = s_active;
            s_last_switch_us = now_us();
            /* Сначала меняем намерение, потом маршрут: modem_task не должен
             * успеть вернуть Wi-Fi по одному лишь наличию IP. */
            s_active = next;
            if (next == NET_HEALTH_WIFI) {
                modem_net_route_apply(false);
            } else if (next == NET_HEALTH_PPP) {
                modem_net_route_apply(true);
            }
            log_route_change(old, next);
        }

        /* Немедленное пробуждение после события PPP или плановый цикл. */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(NH_INTERVAL_MS));
    }
}

void net_health_init(void)
{
    if (s_task) {
        return;
    }
    xTaskCreate(net_health_task, "net_health", 4096, NULL, 2, &s_task);
}

net_health_primary_t net_health_active(void)
{
    return s_active;
}

bool net_health_wifi_ok(void)
{
    return s_wifi_ok;
}

bool net_health_ppp_ok(void)
{
    return s_ppp_ok;
}

const char *net_health_active_name(void)
{
    switch (s_active) {
    case NET_HEALTH_WIFI: return "wifi";
    case NET_HEALTH_PPP: return "gprs";
    default: return "none";
    }
}

void net_health_wake(void)
{
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

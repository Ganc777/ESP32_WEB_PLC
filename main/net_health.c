//==============================================================
// ESP32_WEB_PLC — монитор реальной доступности интернета
//--------------------------------------------------------------
// Wi-Fi может быть ассоциирован, но роутер без WAN. Поэтому канал
// выбираем не по wifi_stats.connected, а по успешному TCP-connect
// к внешним адресам. Проверки Wi-Fi и PPP независимы: сокет
// привязывается к своему netif через SO_BINDTODEVICE.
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

/* Проверяем несколько независимых внешних точек. Это обычные TCP-порты
 * (443/53), без DNS: при пропаже WAN DNS роутера тоже может не отвечать. */
typedef struct {
    const char *ip;
    uint16_t port;
} nh_target_t;

static const nh_target_t s_targets[] = {
    { "77.88.55.242", 443 },   /* ya.ru */
    { "8.8.8.8", 53 },         /* Google Public DNS, TCP */
    { "1.1.1.1", 443 },        /* Cloudflare */
};

#define NH_INTERVAL_MS       1000
#define NH_WIFI_BUDGET_MS    3000
#define NH_PPP_BUDGET_MS     9000
#define NH_PPP_REFRESH_MS    15000
#define NH_FAIL_LIMIT        2

static volatile net_health_primary_t s_active = NET_HEALTH_NONE;
static bool s_wifi_ok;
static bool s_ppp_ok;
static uint8_t s_wifi_fail;
static uint8_t s_ppp_fail;
static int64_t s_last_ppp_probe_us;
static TaskHandle_t s_task;
static int s_dbg_errno;
static char s_dbg_stage[12] = "init";

static int64_t now_us(void) { return esp_timer_get_time(); }

static bool nh_connect(const char *ifname, const char *ip, uint16_t port, int timeout_ms)
{
    if (!ifname || !ifname[0] || !ip || timeout_ms <= 0) {
        return false;
    }
    const in_addr_t addr = inet_addr(ip);
    if (addr == INADDR_NONE) {
        return false;
    }
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        s_dbg_errno = errno;
        snprintf(s_dbg_stage, sizeof(s_dbg_stage), "socket");
        return false;
    }
    /* Если этот интерфейс уже default, сокету привязка не нужна. При
     * проверке НЕосновного канала (Wi-Fi при default=PPP и наоборот)
     * привязываемся: иначе проверка ушла бы не через тот канал. */
    char def_name[16] = "";
    esp_netif_t *def = esp_netif_get_default_netif();
    if (def) {
        esp_netif_get_netif_impl_name(def, def_name);
    }
    if (strcmp(def_name, ifname) != 0) {
        struct ifreq ifr;
        memset(&ifr, 0, sizeof(ifr));
        snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
        if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, &ifr, sizeof(ifr)) != 0) {
            s_dbg_errno = errno;
            snprintf(s_dbg_stage, sizeof(s_dbg_stage), "bind %s", ifname);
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
    if (rc < 0) {
        s_dbg_errno = errno;
    }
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
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) == 0 &&
                so_err == 0) {
                ok = true;
            } else {
                s_dbg_errno = so_err;
            }
        } else if (rc == 0) {
            s_dbg_errno = ETIMEDOUT;
        }
    }
    if (!ok) {
        snprintf(s_dbg_stage, sizeof(s_dbg_stage), "connect");
    } else {
        /* lwIP держит успешно закрытые TCP-соединения в TIME_WAIT (60 с).
         * Проба раз в секунду исчерпывала пул из 24 сокетов, и httpd начинал
         * получать accept ENOTSOCK/ENOBUFS: веб-страница перестаёт грузиться.
         * Для одноразовой проверки закрываем соединение RST (SO_LINGER=0). */
        struct linger lin;
        lin.l_onoff = 1;
        lin.l_linger = 0;
        (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, &lin, sizeof(lin));
    }
    close(fd);
    return ok;
}

/* Успех хотя бы на одной цели. Бюджет делится между оставшимися целями,
 * чтобы один чёрный хост не съел всю проверку. */
static bool probe_channel(const char *ifname, int budget_ms)
{
    const int64_t deadline = now_us() + (int64_t)budget_ms * 1000LL;
    const int n = (int)(sizeof(s_targets) / sizeof(s_targets[0]));
    for (int i = 0; i < n; i++) {
        const int64_t left_us = deadline - now_us();
        if (left_us <= 50000) {
            break;
        }
        int left_ms = (int)(left_us / 1000);
        int slot_ms = left_ms / (n - i);
        if (slot_ms < 180) {
            slot_ms = 180;
        }
        if (slot_ms > left_ms) {
            slot_ms = left_ms;
        }
        if (nh_connect(ifname, s_targets[i].ip, s_targets[i].port, slot_ms)) {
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
                ESP_LOGI(TAG, "Wi-Fi probe if='%s' link=%d -> %s (errno=%d stage=%s)",
                         wifi_if, wifi_link ? 1 : 0, wifi_probe_ok ? "OK" : "fail",
                         s_dbg_errno, s_dbg_stage);
            }
        }
        if (wifi_probe_ok) {
            s_wifi_ok = true;
            s_wifi_fail = 0;
        } else {
            if (s_wifi_fail < NH_FAIL_LIMIT) {
                s_wifi_fail++;
            }
            if (!wifi_link || s_wifi_fail >= NH_FAIL_LIMIT) {
                s_wifi_ok = false;
            }
        }

        char ppp_if[16] = "";
        const bool ppp_have_if = ppp_link && modem_ppp_get_ifname(ppp_if, sizeof(ppp_if));
        /* PPP на 2G медленный: при живом Wi-Fi не дёргаем его каждый цикл,
         * а проверяем пореже. При проблеме Wi-Fi или активном PPP — сразу. */
        const int64_t ppp_age_us = now_us() - s_last_ppp_probe_us;
        const bool need_ppp = ppp_link && (
            /* Активный PPP — проверяем его каждым циклом, но только пока
             * Wi-Fi не подтвердился снова (тогда сразу возвращаемся на Wi-Fi). */
            (s_active == NET_HEALTH_PPP && !(wifi_link && s_wifi_ok)) ||
            /* Wi-Fi под вопросом, а годного свежего результата PPP ещё нет. */
            ((!s_wifi_ok || s_wifi_fail > 0) && !s_ppp_ok) ||
            /* Фоновая проверка резерва, пока работает Wi-Fi. */
            (s_active == NET_HEALTH_WIFI && s_wifi_ok &&
             ppp_age_us >= (int64_t)NH_PPP_REFRESH_MS * 1000LL));
        if (need_ppp) {
            s_last_ppp_probe_us = now_us();
            const bool ok = ppp_have_if && probe_channel(ppp_if, NH_PPP_BUDGET_MS);
            {
                static bool logged, last_ok;
                if (!logged || last_ok != ok) {
                    logged = true;
                    last_ok = ok;
                    ESP_LOGI(TAG, "PPP probe if='%s' -> %s (errno=%d stage=%s)",
                             ppp_if, ok ? "OK" : "fail", s_dbg_errno, s_dbg_stage);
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
        if (wifi_link && s_wifi_ok) {
            next = NET_HEALTH_WIFI;
        } else if (ppp_link && s_ppp_ok) {
            next = NET_HEALTH_PPP;
        }
        if (next != s_active) {
            const net_health_primary_t old = s_active;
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

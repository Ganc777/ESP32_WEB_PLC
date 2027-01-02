//==============================================================
// ESP32_WEB_PLC — HTTPS Bot API через SOCKS5 / HTTP CONNECT
//--------------------------------------------------------------
// Прокси может быть обычным TCP или TLS (самоподписанный сертификат —
// проверка отключена). Внутри туннеля ESP32 поднимает отдельный TLS
// до api.telegram.org и уже по нему отправляет HTTPS-запрос.
//==============================================================
#include "tg_proxy.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"

static const char *TAG = "tg_proxy";

#define TG_TARGET_HOST "api.telegram.org"
#define TG_TARGET_PORT 443

typedef struct {
    int sock;
    int64_t deadline_us;
    bool outer_tls;
    bool conf_inited;
    mbedtls_ssl_config conf;
    mbedtls_ssl_context outer;
    mbedtls_ssl_context inner;
} tg_conn_t;

static tg_proxy_state_t s_state;
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
/* Этап последнего HTTPS-запроса Telegram (диагностика зависаний):
 * 1 — TCP, 2 — TLS до прокси, 3 — авторизация прокси, 4 — TLS до Telegram,
 * 5 — отправка HTTP, 6 — чтение HTTP-ответа. */
static volatile uint8_t s_stage;
static volatile int64_t s_stage_ms;
/* Активные сокеты транспорта: позволяют notify_task разбудить recv, если
 * один вызов mbedtls_ssl_handshake залип дольше общего deadline. */
static int s_active_socks[4] = { -1, -1, -1, -1 };
static portMUX_TYPE s_socks_mux = portMUX_INITIALIZER_UNLOCKED;
static void stage_set(uint8_t st)
{
    s_stage = st;
    s_stage_ms = esp_timer_get_time() / 1000LL;
}

uint8_t tg_proxy_last_stage(uint32_t *age_ms)
{
    const int64_t now = esp_timer_get_time() / 1000LL;
    if (age_ms) {
        *age_ms = s_stage_ms ? (uint32_t)(now - s_stage_ms) : 0;
    }
    return s_stage;
}

static void active_sock_add(int fd)
{
    taskENTER_CRITICAL(&s_socks_mux);
    for (int i = 0; i < 4; i++) {
        if (s_active_socks[i] < 0) {
            s_active_socks[i] = fd;
            break;
        }
    }
    taskEXIT_CRITICAL(&s_socks_mux);
}

static void active_sock_remove(int fd)
{
    taskENTER_CRITICAL(&s_socks_mux);
    for (int i = 0; i < 4; i++) {
        if (s_active_socks[i] == fd) {
            s_active_socks[i] = -1;
            break;
        }
    }
    taskEXIT_CRITICAL(&s_socks_mux);
}

bool tg_proxy_recover_stalled(uint32_t max_stage_age_ms)
{
    uint32_t age = 0;
    if (tg_proxy_last_stage(&age) != 4 || age < max_stage_age_ms) {
        return false;
    }
    int fds[4];
    taskENTER_CRITICAL(&s_socks_mux);
    memcpy(fds, s_active_socks, sizeof(fds));
    taskEXIT_CRITICAL(&s_socks_mux);
    for (int i = 0; i < 4; i++) {
        if (fds[i] >= 0) {
            shutdown(fds[i], SHUT_RDWR);
        }
    }
    return true;
}

bool tg_proxy_applies(const tg_proxy_cfg_t *px, bool over_ppp)
{
    if (!px) {
        return false;
    }
    if (px->mode == TG_PROXY_BOTH) {
        return true;
    }
    if (px->mode == TG_PROXY_WIFI_ONLY) {
        return !over_ppp;
    }
    if (px->mode == TG_PROXY_GPRS_ONLY) {
        return over_ppp;
    }
    return false;
}

static void state_set(uint8_t state, const char *text, bool ok)
{
    taskENTER_CRITICAL(&s_state_mux);
    s_state.state = state;
    if (text) {
        snprintf(s_state.text, sizeof(s_state.text), "%s", text);
    }
    if (ok) {
        s_state.ok++;
    } else if (state == 3) {
        s_state.fail++;
    }
    taskEXIT_CRITICAL(&s_state_mux);
}

void tg_proxy_get_state(tg_proxy_state_t *out)
{
    if (!out) {
        return;
    }
    taskENTER_CRITICAL(&s_state_mux);
    *out = s_state;
    taskEXIT_CRITICAL(&s_state_mux);
}

void tg_proxy_status_config(const tg_proxy_cfg_t *px)
{
    taskENTER_CRITICAL(&s_state_mux);
    memset(&s_state, 0, sizeof(s_state));
    if (!px || px->mode == TG_PROXY_OFF) {
        s_state.state = 0;
        snprintf(s_state.text, sizeof(s_state.text), "Выключен");
    } else if (!px->host[0] || !px->port) {
        s_state.state = 1;
        snprintf(s_state.text, sizeof(s_state.text), "Не настроен");
    } else {
        s_state.state = 1;
        snprintf(s_state.text, sizeof(s_state.text), "Настроен, не проверен");
    }
    taskEXIT_CRITICAL(&s_state_mux);
}

void tg_proxy_status_testing(const tg_proxy_cfg_t *px)
{
    state_set(4, "Проверка прокси…", false);
    (void)px;
}

void tg_proxy_status_error(const char *text)
{
    state_set(3, (text && text[0]) ? text : "ошибка прокси", false);
}

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static bool deadline_passed(const tg_conn_t *c)
{
    return now_us() >= c->deadline_us;
}

static int rng_func(void *ctx, unsigned char *out, size_t len)
{
    (void)ctx;
    esp_fill_random(out, len);
    return 0;
}

static int bio_raw_send(void *ctx, const unsigned char *buf, size_t len)
{
    tg_conn_t *c = (tg_conn_t *)ctx;
    const int r = send(c->sock, (const char *)buf, len, 0);
    if (r >= 0) {
        return r;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    return MBEDTLS_ERR_NET_SEND_FAILED;
}

static int bio_raw_recv(void *ctx, unsigned char *buf, size_t len)
{
    tg_conn_t *c = (tg_conn_t *)ctx;
    const int r = recv(c->sock, (char *)buf, len, 0);
    if (r >= 0) {
        return r;   /* 0 = конец файла (EOF) */
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    return MBEDTLS_ERR_NET_RECV_FAILED;
}

/* Внутренний TLS, когда до прокси тоже TLS: шифруем поверх внешнего SSL. */
static int bio_outer_send(void *ctx, const unsigned char *buf, size_t len)
{
    tg_conn_t *c = (tg_conn_t *)ctx;
    return mbedtls_ssl_write(&c->outer, buf, len);
}

static int bio_outer_recv(void *ctx, unsigned char *buf, size_t len)
{
    tg_conn_t *c = (tg_conn_t *)ctx;
    return mbedtls_ssl_read(&c->outer, buf, len);
}

static int ssl_write_all(tg_conn_t *c, mbedtls_ssl_context *ssl,
                         const void *data, size_t len)
{
    const unsigned char *p = (const unsigned char *)data;
    size_t sent = 0;
    while (sent < len) {
        const int r = mbedtls_ssl_write(ssl, p + sent, len - sent);
        if (r > 0) {
            sent += (size_t)r;
            continue;
        }
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (deadline_passed(c)) {
                return -2;
            }
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        return -1;
    }
    return 0;
}

static int ssl_read_exact(tg_conn_t *c, mbedtls_ssl_context *ssl,
                          void *data, size_t len)
{
    unsigned char *p = (unsigned char *)data;
    size_t got = 0;
    while (got < len) {
        const int r = mbedtls_ssl_read(ssl, p + got, len - got);
        if (r > 0) {
            got += (size_t)r;
            continue;
        }
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (deadline_passed(c)) {
                return -2;
            }
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        return -1;
    }
    return 0;
}

/* --- BIO вокруг туннеля (до поднятия внутреннего TLS) -------------------- */
static int raw_write_all(tg_conn_t *c, const void *data, size_t len)
{
    const unsigned char *p = (const unsigned char *)data;
    size_t sent = 0;
    while (sent < len) {
        const ssize_t r = send(c->sock, (const char *)p + sent, len - sent, 0);
        if (r > 0) {
            sent += (size_t)r;
            continue;
        }
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            if (deadline_passed(c)) {
                return -2;
            }
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        return -1;
    }
    return 0;
}

static int raw_read_exact(tg_conn_t *c, void *data, size_t len)
{
    unsigned char *p = (unsigned char *)data;
    size_t got = 0;
    while (got < len) {
        const ssize_t r = recv(c->sock, (char *)p + got, len - got, 0);
        if (r > 0) {
            got += (size_t)r;
            continue;
        }
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            if (deadline_passed(c)) {
                return -2;
            }
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        return -1;
    }
    return 0;
}

static int tunnel_write(tg_conn_t *c, const void *data, size_t len)
{
    if (c->outer_tls) {
        return ssl_write_all(c, &c->outer, data, len);
    }
    return raw_write_all(c, data, len);
}

static int tunnel_read_exact(tg_conn_t *c, void *data, size_t len)
{
    if (c->outer_tls) {
        return ssl_read_exact(c, &c->outer, data, len);
    }
    return raw_read_exact(c, data, len);
}

static int handshake_until(tg_conn_t *c, mbedtls_ssl_context *ssl)
{
    for (;;) {
        const int r = mbedtls_ssl_handshake(ssl);
        if (r == 0) {
            return 0;
        }
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (deadline_passed(c)) {
                return -2;
            }
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        return r;
    }
}

static void error_set(char *err, size_t cap, const char *msg)
{
    if (err && cap) {
        snprintf(err, cap, "%s", msg ? msg : "ошибка");
    }
}

static void error_tls(char *err, size_t cap, const char *what, int code)
{
    if (err && cap) {
        char detail[64] = "";
        mbedtls_strerror(code, detail, sizeof(detail));
        snprintf(err, cap, "%s: %s", what, detail[0] ? detail : "ошибка TLS");
    }
}

static int tcp_connect_ex(tg_conn_t *c, const char *host, uint16_t port,
                          const char *what, const struct ifreq *ifr,
                          char *err, size_t err_cap)
{
    char portstr[8];
    snprintf(portstr, sizeof(portstr), "%u", (unsigned)port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    const int gai = getaddrinfo(host, portstr, &hints, &res);
    if (gai != 0 || !res) {
        snprintf(err, err_cap, "не удалось найти адрес %s (DNS)", what);
        return -1;
    }

    int sock = -1;
    int last_err = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock < 0) {
            last_err = errno;
            continue;
        }
        if (ifr) {
            if (setsockopt(sock, SOL_SOCKET, SO_BINDTODEVICE, ifr, sizeof(*ifr)) != 0) {
                last_err = errno;
                close(sock);
                sock = -1;
                continue;
            }
        }
        const int flags = fcntl(sock, F_GETFL, 0);
        if (flags >= 0) {
            fcntl(sock, F_SETFL, flags | O_NONBLOCK);
        }
        const int cr = connect(sock, ai->ai_addr, ai->ai_addrlen);
        if (cr < 0 && errno != EINPROGRESS) {
            last_err = errno;
            close(sock);
            sock = -1;
            continue;
        }
        if (cr < 0) {
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(sock, &wfds);
            const int64_t rem = c->deadline_us - now_us();
            struct timeval tv;
            tv.tv_sec = rem > 0 ? (long)(rem / 1000000LL) : 0;
            tv.tv_usec = rem > 0 ? (long)(rem % 1000000LL) : 0;
            const int sr = select(sock + 1, NULL, &wfds, NULL, &tv);
            int so_err = 0;
            socklen_t so_len = sizeof(so_err);
            if (sr <= 0) {
                last_err = (sr == 0) ? ETIMEDOUT : errno;
                close(sock);
                sock = -1;
                continue;
            }
            getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &so_len);
            if (so_err != 0) {
                last_err = so_err;
                close(sock);
                sock = -1;
                continue;
            }
        }
        /* Сокет оставляем O_NONBLOCK: иначе recv при молчащем Telegram
         * блокирует задачу tg_rx навсегда, и deadline/WANT-цикл (handshake_until,
         * ssl_read_exact, raw_read_exact) не может сработать. Раньше здесь
         * восстанавливались старые (блокирующие) flags — при подвисшем TLS
         * стадия4 и pollAge росли минутами при 100% CPU. */
        break;
    }
    freeaddrinfo(res);
    if (sock < 0) {
        if (last_err) {
            snprintf(err, err_cap, "%s недоступен (errno %d)", what, last_err);
        } else {
            snprintf(err, err_cap, "%s недоступен", what);
        }
        return -1;
    }
    c->sock = sock;
    struct timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    active_sock_add(sock);
    return 0;
}

static int tcp_connect(tg_conn_t *c, const tg_proxy_cfg_t *px,
                       const struct ifreq *ifr, char *err, size_t err_cap)
{
    return tcp_connect_ex(c, px->host, px->port, "прокси", ifr, err, err_cap);
}

static int socks5_negotiate(tg_conn_t *c, const tg_proxy_cfg_t *px,
                            char *err, size_t err_cap)
{
    uint8_t buf[300];
    const bool have_auth = px->user[0] || px->pass[0];
    buf[0] = 0x05;
    buf[1] = 0x01;
    buf[2] = have_auth ? 0x02 : 0x00;
    if (tunnel_write(c, buf, 3) != 0) {
        error_set(err, err_cap, "SOCKS5: ошибка отправки приветствия");
        return -1;
    }
    if (tunnel_read_exact(c, buf, 2) != 0 || buf[0] != 0x05) {
        error_set(err, err_cap, "SOCKS5: некорректный ответ прокси");
        return -1;
    }
    if (buf[1] == 0xFF) {
        error_set(err, err_cap, "SOCKS5: прокси не принял метод авторизации");
        return -1;
    }
    if (buf[1] == 0x02) {
        const size_t ul = strlen(px->user);
        const size_t pl = strlen(px->pass);
        if (ul > 255 || pl > 255 || ul + pl + 3 > sizeof(buf)) {
            error_set(err, err_cap, "SOCKS5: слишком длинный логин/пароль");
            return -1;
        }
        size_t o = 0;
        buf[o++] = 0x01;
        buf[o++] = (uint8_t)ul;
        memcpy(buf + o, px->user, ul);
        o += ul;
        buf[o++] = (uint8_t)pl;
        memcpy(buf + o, px->pass, pl);
        o += pl;
        if (tunnel_write(c, buf, o) != 0 || tunnel_read_exact(c, buf, 2) != 0) {
            error_set(err, err_cap, "SOCKS5: ошибка авторизации");
            return -1;
        }
        if (buf[0] != 0x01 || buf[1] != 0x00) {
            error_set(err, err_cap, "SOCKS5: неверный логин или пароль");
            return -1;
        }
    } else if (buf[1] != 0x00) {
        error_set(err, err_cap, "SOCKS5: неподдерживаемый метод авторизации");
        return -1;
    }

    const char *host = TG_TARGET_HOST;
    const size_t hl = strlen(host);
    if (hl > 255 || hl + 7 > sizeof(buf)) {
        error_set(err, err_cap, "SOCKS5: слишком длинное имя цели");
        return -1;
    }
    size_t o = 0;
    buf[o++] = 0x05;
    buf[o++] = 0x01;   /* CONNECT */
    buf[o++] = 0x00;
    buf[o++] = 0x03;   /* доменное имя — пусть резолвит прокси */
    buf[o++] = (uint8_t)hl;
    memcpy(buf + o, host, hl);
    o += hl;
    buf[o++] = (uint8_t)(TG_TARGET_PORT >> 8);
    buf[o++] = (uint8_t)(TG_TARGET_PORT & 0xFF);
    if (tunnel_write(c, buf, o) != 0 || tunnel_read_exact(c, buf, 4) != 0) {
        error_set(err, err_cap, "SOCKS5: нет ответа на CONNECT");
        return -1;
    }
    if (buf[0] != 0x05 || buf[1] != 0x00) {
        snprintf(err, err_cap, "SOCKS5: CONNECT отклонён (код %u)", (unsigned)buf[1]);
        return -1;
    }
    size_t tail = 0;
    if (buf[3] == 0x01) {
        tail = 4 + 2;
    } else if (buf[3] == 0x03) {
        uint8_t n = 0;
        if (tunnel_read_exact(c, &n, 1) != 0) {
            error_set(err, err_cap, "SOCKS5: обрыв ответа CONNECT");
            return -1;
        }
        tail = (size_t)n + 2;
    } else if (buf[3] == 0x04) {
        tail = 16 + 2;
    } else {
        error_set(err, err_cap, "SOCKS5: неизвестный тип адреса в ответе");
        return -1;
    }
    uint8_t skip[32];
    if (tail > sizeof(skip) || tunnel_read_exact(c, skip, tail) != 0) {
        error_set(err, err_cap, "SOCKS5: не удалось дочитать ответ CONNECT");
        return -1;
    }
    return 0;
}

static int http_connect_negotiate(tg_conn_t *c, const tg_proxy_cfg_t *px,
                                  char *err, size_t err_cap)
{
    char req[640];
    int n = snprintf(req, sizeof(req),
                     "CONNECT %s:%u HTTP/1.1\r\nHost: %s:%u\r\n"
                     "Proxy-Connection: keep-alive\r\nUser-Agent: ESP32-WEB-PLC\r\n",
                     TG_TARGET_HOST, (unsigned)TG_TARGET_PORT,
                     TG_TARGET_HOST, (unsigned)TG_TARGET_PORT);
    if (n <= 0 || (size_t)n >= sizeof(req) - 96) {
        error_set(err, err_cap, "HTTP CONNECT: слишком длинный запрос");
        return -1;
    }
    if (px->user[0] || px->pass[0]) {
        char src[128];
        unsigned char b64[200];
        size_t blen = 0;
        snprintf(src, sizeof(src), "%s:%s", px->user, px->pass);
        const int br = mbedtls_base64_encode(b64, sizeof(b64) - 1, &blen,
                                             (const unsigned char *)src, strlen(src));
        if (br != 0 || blen >= sizeof(b64)) {
            error_set(err, err_cap, "HTTP CONNECT: не удалось закодировать логин/пароль");
            return -1;
        }
        b64[blen] = '\0';
        n += snprintf(req + n, sizeof(req) - (size_t)n,
                      "Proxy-Authorization: Basic %s\r\n", (const char *)b64);
    }
    n += snprintf(req + n, sizeof(req) - (size_t)n, "\r\n");
    if (n <= 0 || (size_t)n >= sizeof(req)) {
        error_set(err, err_cap, "HTTP CONNECT: запрос не поместился");
        return -1;
    }
    if (tunnel_write(c, req, (size_t)n) != 0) {
        error_set(err, err_cap, "HTTP CONNECT: ошибка отправки");
        return -1;
    }
    char hdr[512];
    size_t hn = 0;
    while (hn + 1 < sizeof(hdr)) {
        uint8_t ch;
        if (tunnel_read_exact(c, &ch, 1) != 0) {
            error_set(err, err_cap, "HTTP CONNECT: нет ответа прокси");
            return -1;
        }
        hdr[hn++] = (char)ch;
        if (hn >= 4 && memcmp(hdr + hn - 4, "\r\n\r\n", 4) == 0) {
            break;
        }
    }
    hdr[hn] = '\0';
    char *line = strtok(hdr, "\r\n");
    int code = 0;
    if (line) {
        const char *sp = strchr(line, ' ');
        if (sp) {
            code = atoi(sp + 1);
        }
    }
    if (code < 200 || code >= 300) {
        snprintf(err, err_cap, "HTTP CONNECT: прокси ответил %s", line ? line : "?");
        return -1;
    }
    return 0;
}

static int tls_start(tg_conn_t *c, mbedtls_ssl_context *ssl, const char *host,
                     bool outer, char *err, size_t err_cap)
{
    const int r = mbedtls_ssl_setup(ssl, &c->conf);
    if (r != 0) {
        error_tls(err, err_cap, "TLS setup", r);
        return -1;
    }
    mbedtls_ssl_set_hostname(ssl, host);
    if (outer) {
        mbedtls_ssl_set_bio(ssl, c, bio_raw_send, bio_raw_recv, NULL);
    } else if (c->outer_tls) {
        mbedtls_ssl_set_bio(ssl, c, bio_outer_send, bio_outer_recv, NULL);
    } else {
        mbedtls_ssl_set_bio(ssl, c, bio_raw_send, bio_raw_recv, NULL);
    }
    const int hr = handshake_until(c, ssl);
    if (hr != 0) {
        if (hr == -2) {
            error_set(err, err_cap, outer ? "таймаут TLS до прокси" : "таймаут TLS до Telegram");
        } else {
            error_tls(err, err_cap, outer ? "TLS до прокси" : "TLS до Telegram", hr);
        }
        return -1;
    }
    return 0;
}

static void conn_free(tg_conn_t *c)
{
    if (!c) {
        return;
    }
    if (c->sock >= 0) {
        active_sock_remove(c->sock);
        close(c->sock);
    }
    /* mbedtls_ssl_init вызывается всегда, поэтому вызов free безопасен и для
     * неинициализированного (нулевого) контекста. */
    mbedtls_ssl_free(&c->inner);
    mbedtls_ssl_free(&c->outer);
    if (c->conf_inited) {
        mbedtls_ssl_config_free(&c->conf);
    }
    free(c);
}

static tg_conn_t *conn_new(int timeout_ms)
{
    tg_conn_t *c = (tg_conn_t *)heap_caps_calloc(1, sizeof(tg_conn_t), MALLOC_CAP_SPIRAM);
    if (!c) {
        c = (tg_conn_t *)calloc(1, sizeof(tg_conn_t));
    }
    if (!c) {
        return NULL;
    }
    c->sock = -1;
    c->deadline_us = now_us() + (int64_t)timeout_ms * 1000LL;
    mbedtls_ssl_config_init(&c->conf);
    mbedtls_ssl_init(&c->outer);
    mbedtls_ssl_init(&c->inner);
    const int r = mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT,
                                              MBEDTLS_SSL_TRANSPORT_STREAM,
                                              MBEDTLS_SSL_PRESET_DEFAULT);
    if (r != 0) {
        conn_free(c);
        return NULL;
    }
    c->conf_inited = true;
    /* Самоподписанные сертификаты прокси и текущая политика Telegram:
     * TLS есть, но цепочка не проверяется. */
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&c->conf, rng_func, NULL);
    return c;
}

/* Внутренний TLS (до api.telegram.org) ограничиваем только NIST P-256 и
 * ECDHE AES-GCM. По умолчанию mbedTLS предлагает все включённые кривые,
 * включая secp384r1/secp521r1/brainpool; на ESP32 без аппаратного ускорения
 * обмен по редкой кривой мог занять десятки минут, и handshake зависал с
 * 100 % CPU (стадия 4). Telegram поддерживает P-256 и AES-GCM. Внешний TLS
 * до прокси этим не ограничивается — настройка применяется после него. */
static void tg_limit_inner_tls(tg_conn_t *c)
{
    static const uint16_t groups[] = {
        MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1, 0
    };
    static const int suites[] = {
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
        0
    };
    mbedtls_ssl_conf_groups(&c->conf, groups);
    mbedtls_ssl_conf_ciphersuites(&c->conf, suites);
}

static tg_conn_t *tunnel_open(const tg_proxy_cfg_t *px, const struct ifreq *ifr,
                             int timeout_ms, char *err, size_t err_cap)
{
    if (!px || px->mode == TG_PROXY_OFF || !px->host[0] || !px->port) {
        error_set(err, err_cap, "прокси не настроен");
        return NULL;
    }
    if (px->type > TG_PROXY_HTTP_CONNECT) {
        error_set(err, err_cap, "неизвестный тип прокси");
        return NULL;
    }
    tg_conn_t *c = conn_new(timeout_ms);
    if (!c) {
        error_set(err, err_cap, "нет памяти под TLS");
        return NULL;
    }
    stage_set(1);
    if (tcp_connect(c, px, ifr, err, err_cap) != 0) {
        conn_free(c);
        return NULL;
    }
    if (px->tls) {
        c->outer_tls = true;
        stage_set(2);
        if (tls_start(c, &c->outer, px->host, true, err, err_cap) != 0) {
            conn_free(c);
            return NULL;
        }
    }
    int r;
    stage_set(3);
    if (px->type == TG_PROXY_SOCKS5) {
        r = socks5_negotiate(c, px, err, err_cap);
    } else {
        r = http_connect_negotiate(c, px, err, err_cap);
    }
    if (r != 0) {
        conn_free(c);
        return NULL;
    }
    stage_set(4);
    tg_limit_inner_tls(c);
    if (tls_start(c, &c->inner, TG_TARGET_HOST, false, err, err_cap) != 0) {
        conn_free(c);
        return NULL;
    }
    return c;
}

/* Прямой TLS до api.telegram.org без прокси. Использует тот же собственный
 * mbedtls-клиент с неблокирующими сокетами и общим deadline, что и туннель:
 * это обходит зависания esp_http_client_perform после многих HTTPS-запросов
 * (IDFGH-15577), а ожидания WANT_READ/WANT_WRITE не жгут CPU. */
static tg_conn_t *tunnel_open_direct(const struct ifreq *ifr, int timeout_ms,
                                     char *err, size_t err_cap)
{
    tg_conn_t *c = conn_new(timeout_ms);
    if (!c) {
        error_set(err, err_cap, "нет памяти под TLS");
        return NULL;
    }
    stage_set(1);
    if (tcp_connect_ex(c, TG_TARGET_HOST, 443, "api.telegram.org", ifr,
                       err, err_cap) != 0) {
        conn_free(c);
        return NULL;
    }
    stage_set(4);
    tg_limit_inner_tls(c);
    if (tls_start(c, &c->inner, TG_TARGET_HOST, false, err, err_cap) != 0) {
        conn_free(c);
        return NULL;
    }
    return c;
}

static int inner_send(tg_conn_t *c, const void *data, size_t len)
{
    return ssl_write_all(c, &c->inner, data, len);
}

static int inner_read_exact(tg_conn_t *c, void *data, size_t len)
{
    return ssl_read_exact(c, &c->inner, data, len);
}

static int inner_read_byte(tg_conn_t *c, uint8_t *ch)
{
    return inner_read_exact(c, ch, 1);
}

/* Читает строку до LF, не включая CR/LF. Возвращает длину или -1. */
static int inner_read_line(tg_conn_t *c, char *line, size_t cap)
{
    size_t n = 0;
    while (n + 1 < cap) {
        uint8_t ch;
        if (inner_read_byte(c, &ch) != 0) {
            return -1;
        }
        if (ch == '\n') {
            if (n > 0 && line[n - 1] == '\r') {
                n--;
            }
            line[n] = '\0';
            return (int)n;
        }
        line[n++] = (char)ch;
    }
    return -1;
}

static int http_exchange(tg_conn_t *c, const char *path, bool post, const char *body,
                         int timeout_ms, char *resp, size_t resp_cap, size_t *resp_len,
                         int *status_code, char *err, size_t err_cap)
{
    char hdr[768];
    const size_t body_len = post ? (body ? strlen(body) : 0) : 0;
    int n = snprintf(hdr, sizeof(hdr),
                     "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: ESP32-WEB-PLC\r\n"
                     "Accept: application/json\r\nConnection: close\r\n",
                     post ? "POST" : "GET", path, TG_TARGET_HOST);
    if (post) {
        n += snprintf(hdr + n, sizeof(hdr) - (size_t)n,
                      "Content-Type: application/json\r\nContent-Length: %u\r\n",
                      (unsigned)body_len);
    }
    n += snprintf(hdr + n, sizeof(hdr) - (size_t)n, "\r\n");
    if (n <= 0 || (size_t)n >= sizeof(hdr)) {
        error_set(err, err_cap, "HTTP-заголовок не поместился");
        return -1;
    }
    stage_set(5);
    if (inner_send(c, hdr, (size_t)n) != 0 ||
        (post && body_len && inner_send(c, body, body_len) != 0)) {
        error_set(err, err_cap, "ошибка отправки HTTPS-запроса");
        return -1;
    }

    stage_set(6);
    char line[384];
    if (inner_read_line(c, line, sizeof(line)) <= 0) {
        error_set(err, err_cap, "нет HTTP-ответа Telegram");
        return -1;
    }
    int code = 0;
    {
        const char *sp = strchr(line, ' ');
        if (sp) {
            code = atoi(sp + 1);
        }
    }
    if (code < 100 || code > 599) {
        error_set(err, err_cap, "некорректный HTTP-ответ Telegram");
        return -1;
    }
    long long content_len = -1;
    bool chunked = false;
    bool have_encoding = true;
    while (have_encoding) {
        if (inner_read_line(c, line, sizeof(line)) < 0) {
            error_set(err, err_cap, "обрыв HTTP-заголовков Telegram");
            return -1;
        }
        if (!line[0]) {
            break;
        }
        if (strncasecmp(line, "Content-Length:", 15) == 0) {
            content_len = strtoll(line + 15, NULL, 10);
        } else if (strncasecmp(line, "Transfer-Encoding:", 18) == 0 &&
                   strstr(line + 18, "chunked")) {
            chunked = true;
        }
    }
    size_t used = 0;
    if (resp && resp_cap) {
        resp[0] = '\0';
    }
    if (chunked) {
        for (;;) {
            if (inner_read_line(c, line, sizeof(line)) < 0) {
                break;
            }
            char *semi = strchr(line, ';');
            if (semi) {
                *semi = '\0';
            }
            const unsigned long chunk = strtoul(line, NULL, 16);
            if (chunk == 0) {
                /* завершающий CRLF (и необязательные трейлеры) можно не читать:
                 * соединение всё равно закрывается */
                break;
            }
            unsigned long left = chunk;
            while (left) {
                unsigned char tmp[256];
                const size_t want = left < sizeof(tmp) ? (size_t)left : sizeof(tmp);
                if (inner_read_exact(c, tmp, want) != 0) {
                    left = 0;
                    break;
                }
                if (resp && used + 1 < resp_cap) {
                    size_t copy = want;
                    if (copy > resp_cap - 1 - used) {
                        copy = resp_cap - 1 - used;
                    }
                    memcpy(resp + used, tmp, copy);
                    used += copy;
                }
                left -= want;
            }
            char crlf[2];
            (void)inner_read_exact(c, crlf, 2);
            if (left != 0) {
                break;
            }
        }
    } else if (content_len >= 0) {
        long long left = content_len;
        while (left > 0) {
            unsigned char tmp[512];
            const size_t want = (size_t)(left < (long long)sizeof(tmp) ? left : (long long)sizeof(tmp));
            if (inner_read_exact(c, tmp, want) != 0) {
                break;
            }
            if (resp && used + 1 < resp_cap) {
                size_t copy = want;
                if (copy > resp_cap - 1 - used) {
                    copy = resp_cap - 1 - used;
                }
                memcpy(resp + used, tmp, copy);
                used += copy;
            }
            left -= (long long)want;
            /* Тело может быть больше буфера (например, длинный ответ
             * getUpdates). Дальше читать смысла нет — JSON всё равно
             * обрезан, но соединение закрывается без ожидания. */
            if (resp && used + 1 >= resp_cap) {
                break;
            }
        }
    } else {
        /* без Content-Length и без chunked: читаем до закрытия, с потолком */
        while (resp && used + 1 < resp_cap) {
            unsigned char tmp[256];
            const int r = mbedtls_ssl_read(&c->inner, tmp, sizeof(tmp));
            if (r > 0) {
                size_t copy = (size_t)r;
                if (copy > resp_cap - 1 - used) {
                    copy = resp_cap - 1 - used;
                }
                memcpy(resp + used, tmp, copy);
                used += copy;
            } else if (r == 0) {
                break;
            } else if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                if (deadline_passed(c)) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(2));
            } else {
                break;
            }
        }
    }
    if (resp && resp_cap) {
        resp[used < resp_cap ? used : resp_cap - 1] = '\0';
    }
    if (resp_len) {
        *resp_len = used;
    }
    if (status_code) {
        *status_code = code;
    }
    (void)timeout_ms;
    return code;
}

static void note_result(const tg_proxy_cfg_t *px, bool ok, uint32_t ms,
                        const char *detail)
{
    if (!px || px->mode == TG_PROXY_OFF) {
        return;
    }
    char text[120];
    if (ok) {
        snprintf(text, sizeof(text), "%s/%s → %s:%u · OK · %u мс",
                 px->type == TG_PROXY_SOCKS5 ? "SOCKS5" : "HTTP CONNECT",
                 px->tls ? "TLS" : "plain", px->host, (unsigned)px->port,
                 (unsigned)ms);
        state_set(2, text, true);
    } else {
        snprintf(text, sizeof(text), "ошибка: %s", (detail && detail[0]) ? detail : "нет соединения");
        state_set(3, text, false);
    }
    taskENTER_CRITICAL(&s_state_mux);
    s_state.ms = ms;
    taskEXIT_CRITICAL(&s_state_mux);
}

int tg_https_request(const tg_proxy_cfg_t *px, const struct ifreq *ifr,
                     const char *path, bool post, const char *body,
                     int timeout_ms, char *resp, size_t resp_cap, size_t *resp_len,
                     char *err, size_t err_cap)
{
    if (err && err_cap) {
        err[0] = '\0';
    }
    if (resp && resp_cap) {
        resp[0] = '\0';
    }
    if (resp_len) {
        *resp_len = 0;
    }
    char errtmp[96] = "";
    const int64_t t0 = now_us();
    tg_conn_t *c = tunnel_open(px, ifr, timeout_ms, errtmp, sizeof(errtmp));
    if (!c) {
        note_result(px, false, (uint32_t)((now_us() - t0) / 1000), errtmp);
        error_set(err, err_cap, errtmp);
        return -1;
    }
    int code = 0;
    const int r = http_exchange(c, path, post, body, timeout_ms, resp, resp_cap,
                                resp_len, &code, errtmp, sizeof(errtmp));
    const uint32_t ms = (uint32_t)((now_us() - t0) / 1000);
    conn_free(c);
    if (r < 0) {
        note_result(px, false, ms, errtmp);
        error_set(err, err_cap, errtmp);
        return -1;
    }
    if (code == 200 && resp && resp_cap && resp[0]) {
        note_result(px, true, ms, NULL);
    } else if (code >= 100) {
        note_result(px, true, ms, NULL);
    }
    return code;
}

int tg_direct_https_request(const struct ifreq *ifr, const char *path,
                            bool post, const char *body, int timeout_ms,
                            char *resp, size_t resp_cap, size_t *resp_len,
                            char *err, size_t err_cap)
{
    if (err && err_cap) {
        err[0] = '\0';
    }
    if (resp && resp_cap) {
        resp[0] = '\0';
    }
    if (resp_len) {
        *resp_len = 0;
    }
    char errtmp[96] = "";
    tg_conn_t *c = tunnel_open_direct(ifr, timeout_ms, errtmp, sizeof(errtmp));
    if (!c) {
        error_set(err, err_cap, errtmp);
        return -1;
    }
    int code = 0;
    const int r = http_exchange(c, path, post, body, timeout_ms, resp, resp_cap,
                                resp_len, &code, errtmp, sizeof(errtmp));
    conn_free(c);
    if (r < 0) {
        error_set(err, err_cap, errtmp);
        return -1;
    }
    return code;
}

bool tg_proxy_probe(const tg_proxy_cfg_t *px, const struct ifreq *ifr,
                    int timeout_ms, char *err, size_t err_cap, uint32_t *elapsed_ms)
{
    if (err && err_cap) {
        err[0] = '\0';
    }
    char errtmp[96] = "";
    const int64_t t0 = now_us();
    tg_conn_t *c = tunnel_open(px, ifr, timeout_ms, errtmp, sizeof(errtmp));
    const uint32_t ms = (uint32_t)((now_us() - t0) / 1000);
    if (c) {
        conn_free(c);
        if (elapsed_ms) {
            *elapsed_ms = ms;
        }
        note_result(px, true, ms, NULL);
        return true;
    }
    if (elapsed_ms) {
        *elapsed_ms = ms;
    }
    note_result(px, false, ms, errtmp);
    error_set(err, err_cap, errtmp);
    return false;
}

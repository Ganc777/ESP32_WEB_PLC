//==============================================================
// tcalldash — «Пульт EML»: команды из тела входящих писем.
//
// Один короткий IMAP-сеанс на опрос: TLS → LOGIN → SELECT INBOX →
// UID SEARCH UID перечисляет все новые письма; тело письма не скачивается.
// Для каждого нового UID берётся только заголовок FROM + SUBJECT. Тема
// декодируется из RFC 2047 (base64/Q) и сравнивается локально с командами
// активных блоков LG_REMOTE_EM целиком, без учёта регистра и краёв.
// Серверный SEARCH SUBJECT не используется: его индекс может не успеть
// проиндексировать только что доставленное письмо, а last_uid уже сдвинется.
//
// Первый запрос после старта/смены настроек только запоминает UIDNEXT и
// пропускает старую почту — как tg_remote после смены настроек.
//==============================================================
#include "em_remote.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <strings.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "lwip/sockets.h"
#include "lwip/netif.h"
#include "modem_sim800.h"
#include "net_health.h"
#include "logic_engine.h"
#include "eventlog.h"
#include "tg_remote.h"

static const char *TAG = "em_rx";

#define EM_POLL_MS      8000
#define EM_RETRY_MS     4000
#define EM_SEARCH_MAX   16
#define EM_TERM_LEN     96

EXT_RAM_BSS_ATTR static char s_line[1536];
EXT_RAM_BSS_ATTR static char s_hdr[2048];
EXT_RAM_BSS_ATTR static char s_terms[EM_SEARCH_MAX][EM_TERM_LEN];
EXT_RAM_BSS_ATTR static char s_err[160];

static volatile bool s_online;
static volatile bool s_checked;
static bool s_cfg_init;
static uint8_t s_rx;
static uint8_t s_period;
EXT_RAM_BSS_ATTR static char s_host[64];
static uint16_t s_port;
EXT_RAM_BSS_ATTR static char s_user[64];
EXT_RAM_BSS_ATTR static char s_pass[64];

static bool s_skip = true;
static uint32_t s_uidvalidity;
static uint32_t s_last_uid;
static int64_t s_next_ms;
static int64_t s_last_err_log_ms;
static uint32_t s_uidnext_seen;
static uint32_t s_polls;
static uint32_t s_ok_polls;
static uint32_t s_new_total;
static uint32_t s_last_new;

bool em_remote_online(void) { return s_online; }
bool em_remote_checked(void) { return s_checked; }
const char *em_remote_error(void) { return s_err; }

void em_remote_get_diag(em_remote_diag_t *out)
{
    if (!out) {
        return;
    }
    out->uidvalidity = s_uidvalidity;
    out->last_uid = s_last_uid;
    out->uidnext = s_uidnext_seen;
    out->polls = s_polls;
    out->ok_polls = s_ok_polls;
    out->new_uids = s_new_total;
    out->last_new = s_last_new;
    out->skip = s_skip;
}

void em_remote_network_changed(void)
{
    s_online = false;
    s_checked = false;
    s_next_ms = 0;
}

static void em_note_error(const char *what, const char *detail)
{
    snprintf(s_err, sizeof(s_err), "%s%s%s", what, detail && detail[0] ? ": " : "",
             detail ? detail : "");
    s_online = false;
    const int64_t now = esp_timer_get_time() / 1000LL;
    if (s_last_err_log_ms == 0 || now - s_last_err_log_ms >= 60000) {
        s_last_err_log_ms = now;
        ESP_LOGW(TAG, "%s", s_err);
    }
}

static bool is_tag(const char *line, const char *tag)
{
    const size_t n = strlen(tag);
    return strncmp(line, tag, n) == 0 && line[n] == ' ';
}

static bool tag_ok(const char *line, const char *tag)
{
    if (!is_tag(line, tag)) {
        return false;
    }
    const char *p = line + strlen(tag);
    while (*p == ' ') p++;
    return strncmp(p, "OK", 2) == 0;
}

static bool imap_read_line(esp_tls_t *tls, char *out, size_t cap)
{
    if (!out || cap < 2) {
        return false;
    }
    size_t n = 0;
    for (;;) {
        unsigned char c = 0;
        const int r = esp_tls_conn_read(tls, &c, 1);
        if (r <= 0) {
            out[n] = '\0';
            return false;
        }
        if (c == '\n') {
            out[n] = '\0';
            return true;
        }
        if (c != '\r' && n + 1 < cap) {
            out[n++] = (char)c;
        }
    }
}

static bool imap_write(esp_tls_t *tls, const char *data, size_t len)
{
    size_t off = 0;
    while (off < len) {
        const int r = esp_tls_conn_write(tls, data + off, len - off);
        if (r <= 0) {
            return false;
        }
        off += (size_t)r;
    }
    return true;
}

static bool imap_cmd(esp_tls_t *tls, const char *cmd)
{
    char buf[512];
    const int n = snprintf(buf, sizeof(buf), "%s\r\n", cmd);
    return n > 0 && (size_t)n < sizeof(buf) && imap_write(tls, buf, (size_t)n);
}

static int b64_val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static size_t b64_decode_into(const char *in, size_t len, char *out, size_t cap)
{
    size_t o = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < len; i++) {
        const int v = b64_val((unsigned char)in[i]);
        if (v < 0) {
            if (in[i] == '=') break;
            continue;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o + 1 < cap) {
                out[o++] = (char)((acc >> bits) & 0xFFu);
            }
        }
    }
    return o;
}

static int hex_val(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Декодирование заголовков вида =?UTF-8?B?...?= / =?UTF-8?Q?...?=.
 * Mail.ru и обычные клиенты кодируют кириллическую тему именно так. */
static void rfc2047_decode(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    const char *p = in ? in : "";
    if (cap == 0) return;
    while (*p && o + 1 < cap) {
        if (p[0] == '=' && p[1] == '?') {
            const char *q1 = strchr(p + 2, '?');
            const char *q2 = q1 ? strchr(q1 + 1, '?') : NULL;
            const char *de = q2 ? strstr(q2 + 1, "?=") : NULL;
            if (q1 && q2 && de) {
                const char enc = (char)toupper((unsigned char)q1[1]);
                const char *data = q2 + 1;
                const size_t dlen = (size_t)(de - data);
                if (enc == 'B') {
                    o += b64_decode_into(data, dlen, out + o, cap - o);
                } else if (enc == 'Q') {
                    for (size_t i = 0; i < dlen && o + 1 < cap; i++) {
                        char c = data[i];
                        if (c == '_') {
                            c = ' ';
                        } else if (c == '=' && i + 2 < dlen) {
                            const int h1 = hex_val((unsigned char)data[i + 1]);
                            const int h2 = hex_val((unsigned char)data[i + 2]);
                            if (h1 >= 0 && h2 >= 0) {
                                c = (char)((h1 << 4) | h2);
                                i += 2;
                            }
                        }
                        out[o++] = c;
                    }
                }
                p = de + 2;
                continue;
            }
        }
        out[o++] = *p++;
    }
    out[o] = '\0';
}

/* Значение заголовка с развёрткой продолжений (CRLF + пробел/таб). */
static bool header_value(const char *headers, const char *name, char *out, size_t cap)
{
    if (!headers || !name || !out || cap < 2) return false;
    out[0] = '\0';
    const size_t nl = strlen(name);
    const char *p = headers;
    while (*p) {
        const char *le = strstr(p, "\r\n");
        if (!le) le = p + strlen(p);
        if (strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            size_t o = 0;
            const char *v = p + nl + 1;
            while (v < le && (*v == ' ' || *v == '\t')) v++;
            while (v < le && o + 1 < cap) out[o++] = *v++;
            const char *q = le;
            while (q[0] == '\r' && q[1] == '\n') {
                const char *cont = q + 2;
                if (*cont != ' ' && *cont != '\t') break;
                if (o + 1 < cap) out[o++] = ' ';
                while (*cont == ' ' || *cont == '\t') cont++;
                const char *ce = strstr(cont, "\r\n");
                if (!ce) ce = cont + strlen(cont);
                while (cont < ce && o + 1 < cap) out[o++] = *cont++;
                q = ce;
            }
            out[o] = '\0';
            return true;
        }
        if (!*le) break;
        p = le + 2;
    }
    return false;
}

static bool subject_matches(const char *headers, const char *term)
{
    char raw[512], decoded[512], low[512];
    if (!header_value(headers, "Subject", raw, sizeof(raw))) {
        return false;
    }
    rfc2047_decode(raw, decoded, sizeof(decoded));
    tg_text_normalize(decoded, low, sizeof(low));
    return strcmp(low, term) == 0;
}

static void imap_quote(const char *src, char *dst, size_t cap)
{
    if (!dst || cap < 3) {
        return;
    }
    size_t o = 0;
    dst[o++] = '"';
    for (const unsigned char *p = (const unsigned char *)(src ? src : ""); *p && o + 3 < cap; p++) {
        if (*p == '"' || *p == '\\') {
            dst[o++] = '\\';
            dst[o++] = (char)*p;
        } else if (*p == '\r' || *p == '\n') {
            dst[o++] = ' ';
        } else {
            dst[o++] = (char)*p;
        }
    }
    dst[o++] = '"';
    dst[o] = '\0';
}

/* За заголовок From: ответ сервера приходит литералом {N}. Читает литерал
 * в out, остальные строки ответа — до тега. */
static bool imap_fetch_from(esp_tls_t *tls, uint32_t uid, char *out, size_t cap)
{
    char cmd[96];
    snprintf(cmd, sizeof(cmd), "A004 UID FETCH %lu (BODY.PEEK[HEADER.FIELDS (FROM SUBJECT)])",
             (unsigned long)uid);
    if (!imap_cmd(tls, cmd)) {
        return false;
    }
    size_t got = 0;
    bool done = false;
    bool ok = false;
    out[0] = '\0';
    while (imap_read_line(tls, s_line, sizeof(s_line))) {
        if (is_tag(s_line, "A004")) {
            done = true;
            ok = tag_ok(s_line, "A004");
            break;
        }
        const char *lb = strrchr(s_line, '{');
        if (lb && lb[1] >= '0' && lb[1] <= '9') {
            const size_t n = (size_t)strtoul(lb + 1, NULL, 10);
            size_t i = 0;
            bool eof = false;
            while (i < n) {
                unsigned char tmp[128];
                size_t want = n - i;
                if (want > sizeof(tmp)) want = sizeof(tmp);
                const int r = esp_tls_conn_read(tls, tmp, want);
                if (r <= 0) { eof = true; break; }
                for (int k = 0; k < r; k++) {
                    if (got + 1 < cap) {
                        out[got++] = (char)tmp[k];
                    }
                }
                i += (size_t)r;
            }
            if (eof) {
                break;
            }
            out[got] = '\0';
        }
    }
    (void)done;
    return got > 0 && ok;
}

static int ci_eq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

static void from_address(const char *headers, char *out, size_t cap)
{
    out[0] = '\0';
    const char *p = headers ? headers : "";
    while (*p) {
        if (strncasecmp(p, "from:", 5) == 0) {
            p += 5;
            while (*p == ' ' || *p == '\t') p++;
            const char *lt = strchr(p, '<');
            const char *endline = strstr(p, "\r\n");
            if (!endline) endline = strchr(p, '\0');
            const char *gt = lt ? strchr(lt, '>') : NULL;
            if (lt && gt && gt < endline) {
                const char *a = lt + 1;
                size_t n = (size_t)(gt - a);
                if (n + 1 > cap) n = cap - 1;
                memcpy(out, a, n);
                out[n] = '\0';
            } else {
                /* Без угловых скобок: берём первое слово с '@'. */
                const char *q = p;
                while (q < endline) {
                    while (q < endline && !isalnum((unsigned char)*q) && *q != '@' &&
                           *q != '.' && *q != '_' && *q != '-' && *q != '+') q++;
                    const char *st = q;
                    while (q < endline && *q != ' ' && *q != '\t' && *q != ',' && *q != ';' &&
                           *q != '<' && *q != '>') q++;
                    if (memchr(st, '@', (size_t)(q - st))) {
                        size_t n = (size_t)(q - st);
                        if (n + 1 > cap) n = cap - 1;
                        memcpy(out, st, n);
                        out[n] = '\0';
                        break;
                    }
                    if (q == st) q++;
                }
            }
            return;
        }
        const char *nl = strstr(p, "\r\n");
        if (!nl) break;
        p = nl + 2;
    }
}

static int action_from_term(const char *t)
{
    if (ci_eq(t, "открыть") || ci_eq(t, "open")) return 0;
    if (ci_eq(t, "закрыть") || ci_eq(t, "close")) return 1;
    if (ci_eq(t, "стоп") || ci_eq(t, "stop")) return 2;
    return -1;
}

/* Нормализованные строки, которые надо искать в теме (SUBJECT). Дедупликация. */
static int collect_terms(void)
{
    int n = 0;
    const int cnt = logic_email_command_count();
    for (int i = 0; i < cnt && n < EM_SEARCH_MAX; i++) {
        char raw[EM_TERM_LEN], low[EM_TERM_LEN];
        if (!logic_email_command_get(i, raw, sizeof(raw))) {
            continue;
        }
        tg_text_normalize(raw, low, sizeof(low));
        if (!low[0]) continue;
        bool dup = false;
        for (int j = 0; j < n; j++) {
            if (strcmp(s_terms[j], low) == 0) { dup = true; break; }
        }
        if (!dup) {
            snprintf(s_terms[n], sizeof(s_terms[n]), "%s", low);
            n++;
        }
    }
    return n;
}

/* Перечислить все новые UID в диапазоне без серверного SEARCH по теме.
 * Mail.ru может отставать с поисковым индексом только что доставленного
 * письма; если верить такому SEARCH и сразу двигать last_uid, команда
 * теряется. Поэтому забираем все новые UID и проверяем их заголовки сами. */
static bool imap_new_uids(esp_tls_t *tls, uint32_t from_uid, uint32_t to_uid,
                          uint32_t *uids, int cap, int *nout)
{
    char cmd[96];
    snprintf(cmd, sizeof(cmd), "A003 UID SEARCH UID %lu:%lu",
             (unsigned long)from_uid, (unsigned long)to_uid);
    if (!imap_cmd(tls, cmd)) {
        return false;
    }
    *nout = 0;
    for (;;) {
        if (!imap_read_line(tls, s_line, sizeof(s_line))) {
            return false;
        }
        if (is_tag(s_line, "A003")) {
            if (!tag_ok(s_line, "A003")) {
                snprintf(s_err, sizeof(s_err), "%.150s", s_line);
                return false;
            }
            break;
        }
        if (strncmp(s_line, "* SEARCH", 8) == 0) {
            char *p = s_line + 8;
            while (*p) {
                while (*p == ' ') p++;
                if (!*p) break;
                char *end = NULL;
                const unsigned long v = strtoul(p, &end, 10);
                if (end == p) break;
                if (v > from_uid && v <= to_uid) {
                    bool dup = false;
                    for (int i = 0; i < *nout; i++) {
                        if (uids[i] == (uint32_t)v) { dup = true; break; }
                    }
                    if (!dup && *nout < cap) {
                        uids[(*nout)++] = (uint32_t)v;
                    }
                }
                p = end;
            }
        }
    }
    /* UID должны обрабатываться по возрастанию, иначе last_uid может
     * перепрыгнуть ещё не проверенные письма. */
    for (int i = 1; i < *nout; i++) {
        const uint32_t v = uids[i];
        int j = i - 1;
        while (j >= 0 && uids[j] > v) {
            uids[j + 1] = uids[j];
            j--;
        }
        uids[j + 1] = v;
    }
    return true;
}

void em_remote_poll(const notify_cfg_t *c)
{
    if (!c) {
        return;
    }
    const bool cfg_changed = !s_cfg_init || s_rx != c->em_rx || s_period != c->em_imap_period ||
                             s_port != c->em_imap_port ||
                             strcmp(s_host, c->em_imap_host) != 0 ||
                             strcmp(s_user, c->em_user) != 0 || strcmp(s_pass, c->em_pass) != 0;
    if (cfg_changed) {
        s_cfg_init = true;
        s_rx = c->em_rx;
        s_period = c->em_imap_period;
        s_port = c->em_imap_port;
        snprintf(s_host, sizeof(s_host), "%s", c->em_imap_host);
        snprintf(s_user, sizeof(s_user), "%s", c->em_user);
        snprintf(s_pass, sizeof(s_pass), "%s", c->em_pass);
        s_skip = true;
        s_uidvalidity = 0;
        s_last_uid = 0;
        s_online = false;
        s_checked = false;
        s_next_ms = 0;
        s_last_err_log_ms = 0;
        s_uidnext_seen = 0;
        s_polls = 0;
        s_ok_polls = 0;
        s_new_total = 0;
        s_last_new = 0;
    }
    if (!c->em_rx || !c->em_imap_host[0] || !c->em_user[0] || !c->em_pass[0]) {
        s_online = false;
        return;
    }
    const int64_t now = esp_timer_get_time() / 1000LL;
    if (now < s_next_ms) {
        return;
    }

    struct ifreq ifr;
    const struct ifreq *ifr_p = NULL;
    const net_health_primary_t route = net_health_active();
    if (route == NET_HEALTH_PPP) {
        char nm[16];
        if (!modem_ppp_get_ifname(nm, sizeof(nm))) {
            s_online = false;
            return;
        }
        memset(&ifr, 0, sizeof(ifr));
        strncpy(ifr.ifr_name, nm, sizeof(ifr.ifr_name) - 1);
        ifr_p = &ifr;
    } else if (route != NET_HEALTH_WIFI) {
        s_online = false;
        return;
    }

    s_checked = true;
    s_polls++;
    esp_tls_cfg_t tc = { 0 };
    tc.skip_common_name = true;
    tc.timeout_ms = 12000;
    tc.if_name = (struct ifreq *)ifr_p;
    esp_tls_t *tls = esp_tls_init();
    if (!tls) {
        em_note_error("нет памяти (TLS)", "");
        s_next_ms = now + EM_RETRY_MS;
        return;
    }
    bool ok = false;
    if (esp_tls_conn_new_sync(c->em_imap_host, (int)strlen(c->em_imap_host),
                              c->em_imap_port, &tc, tls) != 1) {
        em_note_error("IMAP: TLS-соединение не установлено", "");
        goto out;
    }
    if (!imap_read_line(tls, s_line, sizeof(s_line)) || strncmp(s_line, "* OK", 4) != 0) {
        em_note_error("IMAP: нет приветствия", s_line);
        goto out;
    }
    {
        char uq[160], pq[160], cmd[400];
        imap_quote(c->em_user, uq, sizeof(uq));
        imap_quote(c->em_pass, pq, sizeof(pq));
        snprintf(cmd, sizeof(cmd), "A001 LOGIN %s %s", uq, pq);
        if (!imap_cmd(tls, cmd)) {
            em_note_error("IMAP: LOGIN не отправлен", "");
            goto out;
        }
        bool login_ok = false;
        char last[160] = "";
        for (;;) {
            if (!imap_read_line(tls, s_line, sizeof(s_line))) break;
            if (is_tag(s_line, "A001")) {
                login_ok = tag_ok(s_line, "A001");
                snprintf(last, sizeof(last), "%.150s", s_line);
                break;
            }
        }
        if (!login_ok) {
            em_note_error("IMAP LOGIN отклонён", last);
            goto out;
        }
    }
    uint32_t uidvalid = 0, uidnext = 0;
    {
        if (!imap_cmd(tls, "A002 SELECT INBOX")) {
            em_note_error("IMAP: SELECT не отправлен", "");
            goto out;
        }
        bool sel_ok = false;
        char last[160] = "";
        for (;;) {
            if (!imap_read_line(tls, s_line, sizeof(s_line))) break;
            const char *u = strstr(s_line, "[UIDVALIDITY ");
            if (u) uidvalid = (uint32_t)strtoul(u + 13, NULL, 10);
            u = strstr(s_line, "[UIDNEXT ");
            if (u) uidnext = (uint32_t)strtoul(u + 9, NULL, 10);
            if (is_tag(s_line, "A002")) {
                sel_ok = tag_ok(s_line, "A002");
                snprintf(last, sizeof(last), "%.150s", s_line);
                break;
            }
        }
        if (!sel_ok) {
            em_note_error("IMAP: SELECT INBOX не выполнен", last);
            goto out;
        }
    }
    if (!uidnext) {
        em_note_error("IMAP: сервер не сообщил UIDNEXT", "");
        goto out;
    }
    s_uidnext_seen = uidnext;
    /* Отсутствие UIDVALIDITY в ответе (uidvalid=0) — не смена ящика:
     * иначе каждый такой опрос сбрасывал бы baseline и навсегда пропускал
     * все новые письма. Сбрасываемся только при непустом новом значении. */
    const bool uidvalid_changed = uidvalid && s_uidvalidity &&
                                  uidvalid != s_uidvalidity;
    if (s_skip || uidvalid_changed) {
        s_uidvalidity = uidvalid ? uidvalid : s_uidvalidity;
        s_last_uid = uidnext - 1;
        s_skip = false;
        s_last_new = 0;
        ok = true;
        ESP_LOGI(TAG, "IMAP baseline: UIDNEXT=%lu (старые письма пропущены)",
                 (unsigned long)uidnext);
        goto out;
    }
    if (uidvalid && !s_uidvalidity) {
        s_uidvalidity = uidvalid;
    }
    {
        const uint32_t new_max = uidnext - 1;
        if (new_max < s_last_uid) {
            s_last_uid = new_max;
        }
        if (new_max > s_last_uid) {
            uint32_t uids[64];
            int nu = 0;
            if (!imap_new_uids(tls, s_last_uid + 1, new_max, uids, 64, &nu)) {
                em_note_error("IMAP SEARCH не выполнен", s_err);
                goto out;
            }
            if (nu > 0) {
                ESP_LOGI(TAG, "новых писем: %d (UID %lu..%lu, last=%lu)", nu,
                         (unsigned long)uids[0], (unsigned long)uids[nu - 1],
                         (unsigned long)s_last_uid);
            }
            s_last_new = (uint32_t)nu;
            s_new_total += (uint32_t)nu;
            const int nterms = collect_terms();
            bool all_ok = true;
            for (int ui = 0; ui < nu && all_ok; ui++) {
                if (!imap_fetch_from(tls, uids[ui], s_hdr, sizeof(s_hdr))) {
                    em_note_error("IMAP: не удалось прочитать заголовок письма", "");
                    all_ok = false;
                    break;
                }
                if (nterms == 0) {
                    continue;
                }
                char sender[96];
                from_address(s_hdr, sender, sizeof(sender));
                for (int ti = 0; ti < nterms; ti++) {
                    if (!subject_matches(s_hdr, s_terms[ti])) {
                        continue;
                    }
                    if (!sender[0]) {
                        break;
                    }
                    const int action = action_from_term(s_terms[ti]);
                    bool applied = false;
                    if (action >= 0) {
                        applied = logic_email_event(sender, (uint8_t)action);
                    }
                    if (logic_email_custom(sender, s_terms[ti])) {
                        applied = true;
                    }
                    if (applied) {
                        char msg[128];
                        if (action >= 0) {
                            static const char *const nm[3] = { "ОТКРЫТЬ", "ЗАКРЫТЬ", "СТОП" };
                            snprintf(msg, sizeof(msg), "команда %s (UID %lu)", nm[action],
                                     (unsigned long)uids[ui]);
                        } else {
                            snprintf(msg, sizeof(msg), "команда (свой текст, UID %lu)",
                                     (unsigned long)uids[ui]);
                        }
                        eventlog_add(EVT_ACTION, "E-mail", "IMAP", msg,
                                     (int16_t)(action >= 0 ? action : 3));
                    }
                    break;   /* тема совпадает с одной командой целиком */
                }
            }
            if (!all_ok) {
                goto out;
            }
            /* Только реально проверенные UID. Если их больше 64, остаток
             * выберется следующим опросом из того же диапазона. */
            if (nu > 0) {
                s_last_uid = uids[nu - 1];
            } else if ((new_max - s_last_uid) > 256u) {
                /* Пустой SEARCH может быть временной задержкой индекса
                 * сервера. Несколько опросов повторяем тот же диапазон;
                 * даём подождать, но не разрешаем ему расти бесконечно. */
                s_last_uid = new_max;
            }
        }
        ok = true;
    }

out:
    if (ok) {
        imap_cmd(tls, "A999 LOGOUT");
        s_online = true;
        s_ok_polls++;
        int64_t period = (int64_t)(c->em_imap_period ? c->em_imap_period : 1) * 60000LL;
        if (period < 60000LL) period = 60000LL;
        if (period > 3600000LL) period = 3600000LL;
        s_next_ms = now + period;
    } else {
        s_online = false;
        s_next_ms = now + EM_RETRY_MS;
    }
    esp_tls_conn_destroy(tls);
}

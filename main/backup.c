//==============================================================
// tcalldash — веб-дашборд LilyGO T-Call V1.4 (ESP32 + SIM800L)
// Файл    : backup.c
//--------------------------------------------------------------
// Резервное копирование / восстановление конфигурации по разделам.
//
// Флаги (query): secrets=1 | ip=1 | wifi=1 | tg=1 | em=1 | mq=1 |
//                logic=1 | devs=1 | misc=1   (pass=1 — старое имя secrets)
//
//   secrets — пароли, ID и ключи: пароль Wi‑Fi/точки доступа, пароль APN,
//             токен и Chat ID Telegram, пароль почты, пароль MQTT.
//   ip      — IP адрес (настройки подключения): DHCP/статика, IP, шлюз,
//             маска, DNS станции и IP точки доступа.
//   wifi    — сеть Wi‑Fi: SSID станции, включение/SSID точки доступа.
//   tg      — Telegram: включение, интерфейс, период, события.
//   em      — почта: включение, интерфейс, период, события, сервер, порт,
//             логин, от кого, кому.
//   mq      — MQTT: включение, интерфейс, события, период, сервер, порт,
//             логин, база, Client ID.
//   logic   — логическая программа: блоки, связи, «Программа запущена».
//   devs    — регистрации пультов: адрес, имя, коды команд.
//   misc    — прочие настройки: NTP, APN, GPRS, источник времени,
//             HTTP-время, ссылка скорости, R петли, входы SIM, пороги
//             температуры чипа.
//
// GET  /api/backup?<флаги>  — отдать JSON только с выбранными разделами.
// POST /api/backup?<флаги>  — развернуть из JSON только выбранные разделы;
//                             неотмеченные разделы не изменяются, даже если
//                             они есть в файле.
//
// НЕ сохраняется: журнал событий, системный лог, телеметрия/графики, SMS в
// SIM, журнал звонков, счётчики загрузок, тема оформления браузера, прошивка
// и BLE‑бонды пультов (регистрации сохраняются, пары — нет).
//==============================================================
#include "backup.h"
#include "web_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "app_config.h"
#include "bt_dash.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "logic_engine.h"
#include "notify.h"
#include "settings.h"

static const char *TAG = "backup";

/* ------------------------------------------------------------------ утилиты */

static size_t copy_s(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) {
        return 0;
    }
    const size_t n = src ? strlen(src) : 0;
    const size_t c = n >= cap ? cap - 1 : n;
    if (c) {
        memcpy(dst, src, c);
    }
    dst[c] = '\0';
    return c;
}

/* "a=1&b=2" — есть ли параметр со значением 1. */
static bool query_flag(const char *query, const char *name)
{
    if (!query) {
        return false;
    }
    char pat[40];
    snprintf(pat, sizeof(pat), "%s=1", name);
    return strstr(query, pat) != NULL;
}

typedef struct {
    bool secrets, ip, wifi, tg, em, mq, logic, devs, misc;
} bk_flags_t;

static void flags_parse(const char *query, bk_flags_t *f)
{
    memset(f, 0, sizeof(*f));
    f->secrets = query_flag(query, "secrets") || query_flag(query, "pass");
    f->ip = query_flag(query, "ip");
    f->wifi = query_flag(query, "wifi");
    f->tg = query_flag(query, "tg");
    f->em = query_flag(query, "em");
    f->mq = query_flag(query, "mq");
    f->logic = query_flag(query, "logic");
    f->devs = query_flag(query, "devs");
    f->misc = query_flag(query, "misc");
}

static const cJSON *jobj(const cJSON *o, const char *key)
{
    const cJSON *it = cJSON_GetObjectItem(o, key);
    return cJSON_IsObject(it) ? it : NULL;
}

static void jstr(const cJSON *o, const char *key, char *dst, size_t cap)
{
    if (!o || !dst || !cap) {
        return;
    }
    const cJSON *it = cJSON_GetObjectItem(o, key);
    if (cJSON_IsString(it) && it->valuestring) {
        copy_s(dst, cap, it->valuestring);
    }
}

/* Строка есть в объекте (даже пустая) — значит поле пришло из бэкапа. */
static bool jhas(const cJSON *o, const char *key)
{
    return o && cJSON_GetObjectItem(o, key) != NULL;
}

static int jint(const cJSON *o, const char *key, int def)
{
    const cJSON *it = o ? cJSON_GetObjectItem(o, key) : NULL;
    return cJSON_IsNumber(it) ? (int)it->valuedouble : def;
}

/* --------------------------------------------------- Получение (GET) */

static void add_device_json(cJSON *arr, const sysdash_device_t *d)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) {
        return;
    }
    cJSON_AddStringToObject(o, "addr", d->addr);
    cJSON_AddStringToObject(o, "name", d->name);
    cJSON_AddStringToObject(o, "advName", d->adv_name);
    cJSON_AddNumberToObject(o, "addrType", d->addr_type);
    cJSON_AddNumberToObject(o, "transportBle", d->transport_ble ? 1 : 0);
    cJSON *cm = cJSON_CreateArray();
    for (int a = 0; a < ACT_COUNT; a++) {
        char txt[160];
        bt_cmd_to_text(&d->cmd[a], txt, sizeof(txt));
        cJSON_AddItemToArray(cm, cJSON_CreateString(txt));
    }
    cJSON_AddItemToObject(o, "cmd", cm);
    cJSON_AddItemToArray(arr, o);
}

esp_err_t backup_get(httpd_req_t *req)
{
    web_request_begin();
    char query[224] = "";
    if (httpd_req_get_url_query_len(req) > 0) {
        httpd_req_get_url_query_str(req, query, sizeof(query));
    }
    bk_flags_t f;
    flags_parse(query, &f);

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"out of memory\"}");
        return ESP_OK;
    }
    cJSON_AddStringToObject(root, "app", "tcalldash");
    cJSON_AddStringToObject(root, "ver", CFG_FW_VERSION);
    cJSON *jf = cJSON_AddObjectToObject(root, "flags");
    cJSON_AddNumberToObject(jf, "secrets", f.secrets ? 1 : 0);
    cJSON_AddNumberToObject(jf, "ip", f.ip ? 1 : 0);
    cJSON_AddNumberToObject(jf, "wifi", f.wifi ? 1 : 0);
    cJSON_AddNumberToObject(jf, "tg", f.tg ? 1 : 0);
    cJSON_AddNumberToObject(jf, "em", f.em ? 1 : 0);
    cJSON_AddNumberToObject(jf, "mq", f.mq ? 1 : 0);
    cJSON_AddNumberToObject(jf, "logic", f.logic ? 1 : 0);
    cJSON_AddNumberToObject(jf, "devs", f.devs ? 1 : 0);
    cJSON_AddNumberToObject(jf, "misc", f.misc ? 1 : 0);

    sysdash_wifi_cfg_t wifi;
    settings_wifi(&wifi);
    sysdash_apn_cfg_t apn;
    settings_apn(&apn);
    sysdash_inputs_t in;
    settings_inputs(&in);
    sysdash_ntp_cfg_t ntp;
    settings_ntp(&ntp);
    notify_cfg_t nc;
    notify_get_cfg(&nc);

    /* --- Wi-Fi: SSID/точка доступа, IP настройки подключения, пароли --- */
    if (f.wifi || f.ip || f.secrets) {
        cJSON *jw = cJSON_AddObjectToObject(root, "wifi");
        if (f.wifi) {
            cJSON_AddStringToObject(jw, "ssid", wifi.ssid);
            cJSON *jap = cJSON_AddObjectToObject(jw, "ap");
            cJSON_AddNumberToObject(jap, "enabled", wifi.ap_enabled ? 1 : 0);
            cJSON_AddStringToObject(jap, "ssid", wifi.ap_ssid);
            if (f.secrets) {
                cJSON_AddStringToObject(jap, "pass", wifi.ap_pass);
            }
            if (f.ip) {
                cJSON_AddStringToObject(jap, "ip", wifi.ap_ip);
            }
        }
        if (f.ip) {
            cJSON_AddNumberToObject(jw, "dhcp", wifi.ip.dhcp ? 1 : 0);
            cJSON_AddStringToObject(jw, "ip", wifi.ip.addr);
            cJSON_AddStringToObject(jw, "gw", wifi.ip.gw);
            cJSON_AddStringToObject(jw, "mask", wifi.ip.mask);
            cJSON_AddStringToObject(jw, "dns", wifi.ip.dns);
            if (!f.wifi) {
                /* Точка доступа нужна только для поля ip — отдаём один IP. */
                cJSON *jap = cJSON_AddObjectToObject(jw, "ap");
                cJSON_AddStringToObject(jap, "ip", wifi.ap_ip);
            }
        }
        if (f.secrets) {
            cJSON_AddStringToObject(jw, "pass", wifi.pass);
        }
    }

    /* --- Прочие настройки: NTP, APN, GPRS, время, ссылки, R, входы --- */
    if (f.misc) {
        cJSON *jn = cJSON_AddObjectToObject(root, "ntp");
        cJSON_AddNumberToObject(jn, "enabled", ntp.enabled ? 1 : 0);
        cJSON_AddStringToObject(jn, "server", ntp.server);
        cJSON_AddNumberToObject(jn, "tz", (double)ntp.tz_offset_min);
        cJSON_AddNumberToObject(jn, "syncMin", (double)ntp.sync_min);

        cJSON *ja = cJSON_AddObjectToObject(root, "apn");
        cJSON_AddStringToObject(ja, "apn", apn.apn);
        if (f.secrets) {
            cJSON_AddStringToObject(ja, "user", apn.user);
            cJSON_AddStringToObject(ja, "pass", apn.pass);
        }

        cJSON_AddNumberToObject(root, "gprsAuto", settings_gprs_auto());
        cJSON_AddNumberToObject(root, "timeSrc", settings_time_source());
        cJSON_AddNumberToObject(root, "loopR", settings_wire_loop_r());
        cJSON *ji = cJSON_AddObjectToObject(root, "inputs");
        cJSON_AddStringToObject(ji, "dial", in.dial);
        cJSON_AddStringToObject(ji, "ussd", in.ussd);
        cJSON_AddStringToObject(ji, "smsTo", in.sms_to);
        cJSON *jt = cJSON_AddObjectToObject(root, "temp");
        cJSON_AddNumberToObject(jt, "high", nc.temp_high);
        cJSON_AddNumberToObject(jt, "low", nc.temp_low);
    }

    /* --- Каналы уведомлений: разделы по отдельности + секреты --- */
    if (f.tg || f.em || f.mq) {
        cJSON *jno = cJSON_AddObjectToObject(root, "notify");
        if (f.tg) {
            cJSON *tg = cJSON_AddObjectToObject(jno, "tg");
            cJSON_AddNumberToObject(tg, "enable", nc.tg_enable);
            cJSON_AddNumberToObject(tg, "rx", nc.tg_rx);
            cJSON_AddNumberToObject(tg, "link", nc.tg_link);
            cJSON_AddNumberToObject(tg, "period", nc.tg_period);
            cJSON_AddNumberToObject(tg, "events", nc.tg_events);
            if (f.secrets) {
                cJSON_AddStringToObject(tg, "token", nc.tg_token);
                cJSON_AddStringToObject(tg, "chat", nc.tg_chat);
            }
            cJSON *px = cJSON_AddObjectToObject(jno, "proxy");
            cJSON_AddNumberToObject(px, "mode", nc.tg_proxy.mode);
            cJSON_AddNumberToObject(px, "type", nc.tg_proxy.type);
            cJSON_AddNumberToObject(px, "tls", nc.tg_proxy.tls);
            cJSON_AddNumberToObject(px, "port", nc.tg_proxy.port);
            cJSON_AddStringToObject(px, "host", nc.tg_proxy.host);
            if (f.secrets) {
                cJSON_AddStringToObject(px, "user", nc.tg_proxy.user);
                cJSON_AddStringToObject(px, "pass", nc.tg_proxy.pass);
            }
        }
        if (f.em) {
            cJSON *em = cJSON_AddObjectToObject(jno, "em");
            cJSON_AddNumberToObject(em, "enable", nc.em_enable);
            cJSON_AddNumberToObject(em, "link", nc.em_link);
            cJSON_AddNumberToObject(em, "period", nc.em_period);
            cJSON_AddNumberToObject(em, "events", nc.em_events);
            cJSON_AddStringToObject(em, "host", nc.em_host);
            cJSON_AddNumberToObject(em, "port", nc.em_port);
            cJSON_AddNumberToObject(em, "rx", nc.em_rx);
            cJSON_AddStringToObject(em, "imap_host", nc.em_imap_host);
            cJSON_AddNumberToObject(em, "imap_port", nc.em_imap_port);
            cJSON_AddNumberToObject(em, "imap_period", nc.em_imap_period);
            if (f.secrets) {
                cJSON_AddStringToObject(em, "user", nc.em_user);
                cJSON_AddStringToObject(em, "from", nc.em_from);
                cJSON_AddStringToObject(em, "to", nc.em_to);
                cJSON_AddStringToObject(em, "pass", nc.em_pass);
            }
        }
        if (f.mq) {
            cJSON *mq = cJSON_AddObjectToObject(jno, "mq");
            cJSON_AddNumberToObject(mq, "enable", nc.mq_enable);
            cJSON_AddNumberToObject(mq, "link", nc.mq_link);
            cJSON_AddNumberToObject(mq, "events", nc.mq_events);
            cJSON_AddNumberToObject(mq, "period_s", nc.mq_period_s);
            cJSON_AddStringToObject(mq, "host", nc.mq_host);
            cJSON_AddNumberToObject(mq, "port", nc.mq_port);
            cJSON_AddStringToObject(mq, "base", nc.mq_base);
            if (f.secrets) {
                cJSON_AddStringToObject(mq, "user", nc.mq_user);
                cJSON_AddStringToObject(mq, "pass", nc.mq_pass);
                cJSON_AddStringToObject(mq, "client", nc.mq_client);
            }
        }
    }

    /* --- Логическая программа --- */
    if (f.logic) {
        EXT_RAM_BSS_ATTR static logic_block_t blocks[LOGIC_MAX_BLOCKS];
        EXT_RAM_BSS_ATTR static logic_wire_t wires[LOGIC_MAX_WIRES];
        EXT_RAM_BSS_ATTR static logic_live_t live;
        logic_snapshot(blocks, wires, &live);
        cJSON *lg = cJSON_AddObjectToObject(root, "logic");
        cJSON_AddNumberToObject(lg, "running", live.running ? 1 : 0);
        cJSON *ba = cJSON_CreateArray();
        for (int i = 0; i < live.block_count; i++) {
            const logic_block_t *b = &blocks[i];
            cJSON *o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "type", b->type);
            cJSON_AddNumberToObject(o, "x", b->x);
            cJSON_AddNumberToObject(o, "y", b->y);
            cJSON_AddNumberToObject(o, "a", (double)b->a);
            cJSON_AddNumberToObject(o, "b", (double)b->b);
            cJSON_AddNumberToObject(o, "c", (double)b->c);
            cJSON_AddNumberToObject(o, "d", b->d);
            cJSON_AddNumberToObject(o, "e", (double)b->e);
            cJSON_AddStringToObject(o, "name", b->name);
            cJSON_AddStringToObject(o, "s3", b->str3);
            cJSON_AddStringToObject(o, "s4", b->str4);
            if (f.secrets) {
                /* Телефоны/тексты из логических блоков — тоже секреты. */
                cJSON_AddStringToObject(o, "s1", b->str1);
                cJSON_AddStringToObject(o, "s2", b->str2);
            }
            cJSON_AddItemToArray(ba, o);
        }
        cJSON_AddItemToObject(lg, "blocks", ba);
        cJSON *wa = cJSON_CreateArray();
        for (int i = 0; i < live.wire_count; i++) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "from", wires[i].from_blk);
            cJSON_AddNumberToObject(o, "fromPort", wires[i].from_port);
            cJSON_AddNumberToObject(o, "to", wires[i].to_blk);
            cJSON_AddNumberToObject(o, "toPort", wires[i].to_port);
            cJSON_AddItemToArray(wa, o);
        }
        cJSON_AddItemToObject(lg, "wires", wa);
    }

    /* --- Регистрации пультов --- */
    if (f.devs) {
        EXT_RAM_BSS_ATTR static sysdash_device_t devs[SYS_MAX_BT_DEVICES];
        const size_t nd = settings_devices(devs, SYS_MAX_BT_DEVICES);
        cJSON *da = cJSON_CreateArray();
        for (size_t i = 0; i < nd; i++) {
            add_device_json(da, &devs[i]);
  }
  cJSON_AddItemToObject(root, "devices", da);
  char bnames[BT_CMD_CUSTOM_COUNT][BT_CMD_NAME_LEN];
  settings_bt_names_get(bnames);
  cJSON *bn = cJSON_CreateArray();
  for (int bi = 0; bi < BT_CMD_CUSTOM_COUNT; bi++) {
    cJSON_AddItemToArray(bn, cJSON_CreateString(bnames[bi]));
  }
  cJSON_AddItemToObject(root, "btNames", bn);
  }

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"out of memory\"}");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, out);
    cJSON_free(out);
    return ESP_OK;
}

/* ---------------------------------------------------- Отправка (POST) */

static int read_all(httpd_req_t *req, char *buf, size_t cap)
{
    if (req->content_len >= cap) {
        return -1;
    }
    size_t got = 0;
    while (got < req->content_len) {
        const int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return -1;
        }
        got += (size_t)r;
        if (got >= cap) {
            return -1;
        }
    }
    buf[got] = '\0';
    return (int)got;
}

static void parse_block(const cJSON *it, logic_block_t *b)
{
    memset(b, 0, sizeof(*b));
    b->type = (uint8_t)jint(it, "type", 0);
    b->x = (int16_t)jint(it, "x", 0);
    b->y = (int16_t)jint(it, "y", 0);
    b->a = jint(it, "a", 0);
    b->b = jint(it, "b", 0);
    b->c = jint(it, "c", 0);
    b->d = (uint8_t)jint(it, "d", 0);
    b->e = jint(it, "e", 1000);
    jstr(it, "name", b->name, sizeof(b->name));
    jstr(it, "s1", b->str1, sizeof(b->str1));
    jstr(it, "s2", b->str2, sizeof(b->str2));
    jstr(it, "s3", b->str3, sizeof(b->str3));
    jstr(it, "s4", b->str4, sizeof(b->str4));
}

esp_err_t backup_post(httpd_req_t *req)
{
    web_request_begin();
    char query[224] = "";
    if (httpd_req_get_url_query_len(req) > 0) {
        httpd_req_get_url_query_str(req, query, sizeof(query));
    }
    bk_flags_t f;
    flags_parse(query, &f);

    char *body = heap_caps_malloc(16384, MALLOC_CAP_SPIRAM);
    if (!body) {
        body = malloc(16384);
    }
    if (!body) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"out of memory\"}");
        return ESP_OK;
    }
    const int n = read_all(req, body, 16384);
    if (n <= 0) {
        free(body);
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no body\"}");
        return ESP_OK;
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"bad json\"}");
        return ESP_OK;
    }
    int errors = 0;

    /* --- Wi-Fi --- */
    const cJSON *w = jobj(root, "wifi");
    if (w && (f.wifi || f.ip || f.secrets)) {
        sysdash_wifi_cfg_t wifi;
        settings_wifi(&wifi);
        const cJSON *ap = jobj(w, "ap");
        if (f.wifi) {
            jstr(w, "ssid", wifi.ssid, sizeof(wifi.ssid));
            if (ap) {
                wifi.ap_enabled = jint(ap, "enabled", wifi.ap_enabled ? 1 : 0) ? true : false;
                jstr(ap, "ssid", wifi.ap_ssid, sizeof(wifi.ap_ssid));
            }
        }
        if (f.ip) {
            wifi.ip.dhcp = jint(w, "dhcp", wifi.ip.dhcp ? 1 : 0) ? true : false;
            jstr(w, "ip", wifi.ip.addr, sizeof(wifi.ip.addr));
            jstr(w, "gw", wifi.ip.gw, sizeof(wifi.ip.gw));
            jstr(w, "mask", wifi.ip.mask, sizeof(wifi.ip.mask));
            jstr(w, "dns", wifi.ip.dns, sizeof(wifi.ip.dns));
            if (ap && jhas(ap, "ip")) {
                jstr(ap, "ip", wifi.ap_ip, sizeof(wifi.ap_ip));
            }
        }
        if (f.secrets) {
            if (jhas(w, "pass")) {
                jstr(w, "pass", wifi.pass, sizeof(wifi.pass));
            }
            if (ap && jhas(ap, "pass")) {
                jstr(ap, "pass", wifi.ap_pass, sizeof(wifi.ap_pass));
            }
        }
        if (settings_set_wifi(&wifi) != ESP_OK) {
            errors++;
            ESP_LOGW(TAG, "wifi restore failed");
        }
    }

    /* --- Прочие настройки --- */
    if (f.misc) {
        const cJSON *ntp = jobj(root, "ntp");
        if (ntp) {
            sysdash_ntp_cfg_t cur;
            settings_ntp(&cur);
            cur.enabled = jint(ntp, "enabled", cur.enabled ? 1 : 0) ? true : false;
            jstr(ntp, "server", cur.server, sizeof(cur.server));
            cur.tz_offset_min = (int16_t)jint(ntp, "tz", cur.tz_offset_min);
            cur.sync_min = (uint32_t)jint(ntp, "syncMin", (int)cur.sync_min);
            if (settings_set_ntp(&cur) != ESP_OK) {
                errors++;
            }
        }
        const cJSON *apn = jobj(root, "apn");
        if (apn) {
            sysdash_apn_cfg_t cur;
            settings_apn(&cur);
            jstr(apn, "apn", cur.apn, sizeof(cur.apn));
            if (f.secrets) {
                jstr(apn, "user", cur.user, sizeof(cur.user));
                if (jhas(apn, "pass")) {
                    jstr(apn, "pass", cur.pass, sizeof(cur.pass));
                }
            }
            if (settings_set_apn(&cur) != ESP_OK) {
                errors++;
            }
        }
        if (jhas(root, "gprsAuto")) {
            settings_set_gprs_auto((uint8_t)jint(root, "gprsAuto", 0));
        }
        if (jhas(root, "timeSrc")) {
            settings_set_time_source((uint8_t)jint(root, "timeSrc", 0));
        }
        if (jhas(root, "loopR")) {
            settings_set_wire_loop_r((uint16_t)jint(root, "loopR", 24));
        }
        const cJSON *inp = jobj(root, "inputs");
        if (inp) {
            sysdash_inputs_t cur;
            settings_inputs(&cur);
            jstr(inp, "dial", cur.dial, sizeof(cur.dial));
            jstr(inp, "ussd", cur.ussd, sizeof(cur.ussd));
            jstr(inp, "smsTo", cur.sms_to, sizeof(cur.sms_to));
            if (settings_set_inputs(&cur) != ESP_OK) {
                errors++;
            }
        }
    }

    /* --- Уведомления: только отмеченные разделы (+ секреты к ним) --- */
    const cJSON *no = jobj(root, "notify");
    if (f.tg || f.em || f.mq || (f.misc && jobj(root, "temp"))) {
        notify_cfg_t nc;
        notify_get_cfg(&nc);
        const cJSON *o;
        if (f.tg && no && (o = jobj(no, "tg"))) {
            nc.tg_enable = (uint8_t)jint(o, "enable", nc.tg_enable);
            nc.tg_rx = (uint8_t)jint(o, "rx", nc.tg_rx);
            nc.tg_link = (uint8_t)jint(o, "link", nc.tg_link);
            nc.tg_period = (uint8_t)jint(o, "period", nc.tg_period);
            nc.tg_events = (uint16_t)jint(o, "events", nc.tg_events);
            if (f.secrets) {
                if (jhas(o, "token")) {
                    jstr(o, "token", nc.tg_token, sizeof(nc.tg_token));
                }
                if (jhas(o, "chat")) {
                    jstr(o, "chat", nc.tg_chat, sizeof(nc.tg_chat));
                }
            }
        }
        if (f.tg && no && (o = jobj(no, "proxy"))) {
            if (jhas(o, "mode")) {
                nc.tg_proxy.mode = (uint8_t)jint(o, "mode", nc.tg_proxy.mode);
            } else {
                nc.tg_proxy.mode = jint(o, "enable", 0) ? TG_PROXY_BOTH : TG_PROXY_OFF;
            }
            nc.tg_proxy.type = (uint8_t)jint(o, "type", nc.tg_proxy.type);
            nc.tg_proxy.tls = (uint8_t)jint(o, "tls", nc.tg_proxy.tls);
            nc.tg_proxy.port = (uint16_t)jint(o, "port", nc.tg_proxy.port);
            jstr(o, "host", nc.tg_proxy.host, sizeof(nc.tg_proxy.host));
            if (f.secrets) {
                if (jhas(o, "user")) {
                    jstr(o, "user", nc.tg_proxy.user, sizeof(nc.tg_proxy.user));
                }
                if (jhas(o, "pass")) {
                    jstr(o, "pass", nc.tg_proxy.pass, sizeof(nc.tg_proxy.pass));
                }
            }
        }
        if (f.em && no && (o = jobj(no, "em"))) {
            nc.em_enable = (uint8_t)jint(o, "enable", nc.em_enable);
            nc.em_link = (uint8_t)jint(o, "link", nc.em_link);
            nc.em_period = (uint8_t)jint(o, "period", nc.em_period);
            nc.em_events = (uint16_t)jint(o, "events", nc.em_events);
            nc.em_port = (uint16_t)jint(o, "port", nc.em_port);
            jstr(o, "host", nc.em_host, sizeof(nc.em_host));
            nc.em_rx = (uint8_t)jint(o, "rx", nc.em_rx);
            nc.em_imap_port = (uint16_t)jint(o, "imap_port", nc.em_imap_port);
            nc.em_imap_period = (uint8_t)jint(o, "imap_period", nc.em_imap_period);
            jstr(o, "imap_host", nc.em_imap_host, sizeof(nc.em_imap_host));
            if (f.secrets) {
                /* Логин, от кого, кому и пароль — в разделе «секреты». */
                jstr(o, "user", nc.em_user, sizeof(nc.em_user));
                jstr(o, "from", nc.em_from, sizeof(nc.em_from));
                jstr(o, "to", nc.em_to, sizeof(nc.em_to));
                if (jhas(o, "pass")) {
                    jstr(o, "pass", nc.em_pass, sizeof(nc.em_pass));
                }
            }
        }
        if (f.mq && no && (o = jobj(no, "mq"))) {
            nc.mq_enable = (uint8_t)jint(o, "enable", nc.mq_enable);
            nc.mq_link = (uint8_t)jint(o, "link", nc.mq_link);
            nc.mq_events = (uint16_t)jint(o, "events", nc.mq_events);
            nc.mq_period_s = (uint16_t)jint(o, "period_s", nc.mq_period_s);
            nc.mq_port = (uint16_t)jint(o, "port", nc.mq_port);
            jstr(o, "host", nc.mq_host, sizeof(nc.mq_host));
            jstr(o, "base", nc.mq_base, sizeof(nc.mq_base));
            if (f.secrets) {
                jstr(o, "user", nc.mq_user, sizeof(nc.mq_user));
                if (jhas(o, "pass")) {
                    jstr(o, "pass", nc.mq_pass, sizeof(nc.mq_pass));
                }
                if (jhas(o, "client")) {
                    jstr(o, "client", nc.mq_client, sizeof(nc.mq_client));
                }
            }
        }
        if (f.misc) {
            const cJSON *tp = jobj(root, "temp");
            if (tp) {
                nc.temp_high = (uint8_t)jint(tp, "high", nc.temp_high);
                nc.temp_low = (uint8_t)jint(tp, "low", nc.temp_low);
            }
        }
        if (notify_set_cfg(&nc) != ESP_OK) {
            errors++;
        }
    }

    /* --- Логическая программа --- */
    const cJSON *lg = jobj(root, "logic");
    if (f.logic && lg) {
        const cJSON *ba = cJSON_GetObjectItem(lg, "blocks");
        if (cJSON_IsArray(ba)) {
            EXT_RAM_BSS_ATTR static logic_block_t blocks[LOGIC_MAX_BLOCKS];
            EXT_RAM_BSS_ATTR static logic_wire_t wires[LOGIC_MAX_WIRES];
            int nb = 0, nw = 0;
            const cJSON *it;
            cJSON_ArrayForEach(it, ba) {
                if (nb >= LOGIC_MAX_BLOCKS) {
                    break;
                }
                parse_block(it, &blocks[nb]);
                nb++;
            }
            const cJSON *wa = cJSON_GetObjectItem(lg, "wires");
            if (cJSON_IsArray(wa)) {
                cJSON_ArrayForEach(it, wa) {
                    if (nw >= LOGIC_MAX_WIRES) {
                        break;
                    }
                    wires[nw].from_blk = (uint8_t)jint(it, "from", 0);
                    wires[nw].from_port = (uint8_t)jint(it, "fromPort", 0);
                    wires[nw].to_blk = (uint8_t)jint(it, "to", 0);
                    wires[nw].to_port = (uint8_t)jint(it, "toPort", 0);
                    nw++;
                }
            }
            const bool run = jint(lg, "running", 0) != 0;
            if (!f.secrets) {
                /* Без галочки «Пароли, ID, ключи, логины, email и телефоны»
                 * телефоны и тексты логических блоков не перезаписываем —
                 * оставляем текущие значения платы. */
                EXT_RAM_BSS_ATTR static logic_block_t cur[LOGIC_MAX_BLOCKS];
                EXT_RAM_BSS_ATTR static logic_wire_t cw[LOGIC_MAX_WIRES];
                EXT_RAM_BSS_ATTR static logic_live_t cl;
                if (logic_snapshot(cur, cw, &cl) == ESP_OK) {
                    const int cur_n = cl.block_count;
                    for (int i = 0; i < nb && i < cur_n; i++) {
                        copy_s(blocks[i].str1, sizeof(blocks[i].str1), cur[i].str1);
                        copy_s(blocks[i].str2, sizeof(blocks[i].str2), cur[i].str2);
                    }
                }
            }
            if (logic_save(blocks, nb, wires, nw, run) != ESP_OK) {
                errors++;
                ESP_LOGW(TAG, "logic restore failed");
            }
        }
    }

    /* --- Регистрации пультов --- */
    const cJSON *da = cJSON_GetObjectItem(root, "devices");
    if (f.devs && cJSON_IsArray(da)) {
        const cJSON *it;
        cJSON_ArrayForEach(it, da) {
            sysdash_device_t dev;
            memset(&dev, 0, sizeof(dev));
            jstr(it, "addr", dev.addr, sizeof(dev.addr));
            if (!dev.addr[0]) {
                continue;
            }
            jstr(it, "name", dev.name, sizeof(dev.name));
            jstr(it, "advName", dev.adv_name, sizeof(dev.adv_name));
            dev.addr_type = (uint8_t)jint(it, "addrType", 0);
            dev.transport_ble = jint(it, "transportBle", 1) ? true : false;
            const cJSON *cm = cJSON_GetObjectItem(it, "cmd");
            if (cJSON_IsArray(cm)) {
                int ai = 0;
                const cJSON *ci;
                cJSON_ArrayForEach(ci, cm) {
                    if (ai >= ACT_COUNT) {
                        break;
                    }
                    if (cJSON_IsString(ci) && ci->valuestring) {
                        bt_cmd_parse(ci->valuestring, &dev.cmd[ai]);
                    }
                    ai++;
                }
            }
            if (settings_save_device(&dev) != ESP_OK) {
                errors++;
                ESP_LOGW(TAG, "device restore failed: %s", dev.addr);
            }
        }
    }
    const cJSON *bnr = cJSON_GetObjectItem(root, "btNames");
    if (f.devs && cJSON_IsArray(bnr) && cJSON_GetArraySize(bnr) >= BT_CMD_CUSTOM_COUNT) {
        char rnames[BT_CMD_CUSTOM_COUNT][BT_CMD_NAME_LEN];
        settings_bt_names_get(rnames);
        for (int bi = 0; bi < BT_CMD_CUSTOM_COUNT; bi++) {
            const cJSON *ni = cJSON_GetArrayItem(bnr, bi);
            if (cJSON_IsString(ni) && ni->valuestring) {
                copy_s(rnames[bi], sizeof(rnames[bi]), ni->valuestring);
            }
        }
        settings_bt_names_set(rnames);
    }

    cJSON_Delete(root);
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":%d,\"errors\":%d}", errors ? 0 : 1, errors);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

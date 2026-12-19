# API SIM-модуля (T-Call V1.4 / SIM800L)

Контракт между прошивкой (`main/modem_sim800.c`, `main/web_server.c`) и страницей
«SIM-модуль» (`web/src/15-sim.js`). Все ответы — JSON, `Content-Type:
application/json`. Действия (POST) только ставят задачу в очередь модема и сразу
отвечают `{"ok":1,"queued":1}`; результат появляется в следующем опросе
`GET /api/modem` (страница опрашивает его раз в секунду, как `/api/status`).

## GET /api/modem

```json
{
  "ts": 12345,
  "state": 3,
  "stateText": "готов",
  "busy": 0,
  "powered": 1,
  "poweredAt": 12000,
  "pins": { "power": 23, "pwrkey": 4, "rst": 5, "tx": 26, "rx": 27, "bat": 35,
            "level": { "power": 1, "pwrkey": 1, "rst": 1, "dtr": 0 } },
  "uart": { "baud": 115200, "rxIdle": 1 },
  "ip5306": { "present": 1, "level": 3 },
  "hw": { "model": "SIM800 R14.18", "fw": "Revision:1418B05SIM800L24", "imei": "860000000000000" },
  "sim": { "ready": 1, "pin": "READY", "iccid": "89701000000000000000", "imsi": "250010000000000" },
  "net": {
    "csq": 18, "ber": 0, "dbm": -71, "bars": 4,
    "reg": 1, "regText": "домашняя сеть", "lac": "0x1A2B", "cid": "0x1234",
    "gprs": 1, "operator": "MTS RUS", "roaming": 0, "tech": "2G"
  },
  "gprs": {
    "apn": "internet.mts.ru", "user": "", "attached": 1, "ip": "10.12.34.56",
    "connected": 1, "state": 2, "stateText": "подключено"
  },
  "sms": {
    "used": 3, "total": 20, "keep": 13, "unread": 1, "state": 2, "stateText": "загружено",
    "items": [
      { "index": 1, "status": "REC UNREAD", "from": "+79001234567",
        "ts": "24/12/02,15:03:11", "text": "Проверка связи" }
    ]
  },
  "call": { "state": 0, "stateText": "нет вызова", "number": "", "since": 0, "sec": 0 },
  "calls": [
    { "dir": 1, "number": "+79001234567", "ts": "02.12.2024 15:03", "dur": 42 }
  ],
  "ussd": { "state": 0, "stateText": "—", "text": "", "ts": 0 },
  "http": { "state": 0, "stateText": "не выполнялся", "code": 0, "bytes": 0,
            "ms": 0, "kbps": 0, "url": "", "body": "" },
  "bat": { "mv": 3980, "pct": 78, "valid": 1 },
  "at": { "cmd": "AT+CSQ", "resp": "+CSQ: 18,0", "ok": 1, "ms": 42 },
  "log": [ { "ts": "12:34:56.789", "d": "tx", "s": "AT+CSQ" },
           { "ts": "12:34:56.812", "d": "rx", "s": "+CSQ: 18,0" },
           { "ts": "12:34:56.990", "d": "rx", "s": "OK" } ],
  "logSeq": 42,
  "counters": { "cmds": 120, "errors": 2, "timeouts": 1, "restarts": 0 }
}
```

### Перечисления

`state` (модуль): 0 выключен, 1 включение, 2 инициализация, 3 готов,
4 нет SIM, 5 нет сети, 6 ошибка. `stateText` — готовая русская строка.

`gprs.state`: 0 не подключено, 1 подключение, 2 подключено, 3 ошибка.
`sms.state`: 0 не загружено, 1 загрузка, 2 загружено, 3 ошибка, 4 отправка,
5 отправлено, 6 ошибка отправки.
`call.state`: 0 нет вызова, 1 исходящий набор, 2 входящий, 3 разговор, 4 завершён.
`ussd.state`: 0 нет запроса, 1 запрос отправлен, 2 ответ получен, 3 ошибка.
`http.state`: 0 не выполнялся, 1 выполняется, 2 готово, 3 ошибка.

`net.bars` — 0…5 (по CSQ: ≥20 → 5, 15…19 → 4, 10…14 → 3, 5…9 → 2, 1…4 → 1,
0/99 → 0). `net.dbm` = −113 + 2·csq. `net.csq` 99 = «нет сигнала».

`log` — кольцо последних 64 строк обмена с модемом (самые новые в конце),
`ts` — локальное время `ЧЧ:ММ:СС.ммм`, `d` = `tx` или `rx`. `logSeq` растёт с
каждой строкой (страница дорисовывает только новое).

`calls[]` — журнал вызовов из NVS (до 10 записей, новые в начале):
`dir` 0 = исходящий, 1 = входящий; `dur` — длительность разговора, с.

`sms.items[]` — до `MODEM_SMS_MAX` (13) сообщений; `sms.total` — ёмкость SIM,
`sms.keep` — лимит хранения прошивки (`CFG_SMS_KEEP`, 13). При `sms.used > 13`
прошивка сама удаляет самые старые (раз в минуту), чтобы новые SMS не переставали
приходить; в интерфейсе показывается «used из keep». Текст UCS2 декодируется в
UTF-8.

`at` — последняя AT-команда (ручная или из логики): `cmd`, `resp`, реальные
`ok` (1 = OK) и `ms` (длительность).

`uart.baud` — скорость, на которой модем реально ответил на `AT`. Прошивка
перебирает 115200 → 9600 → 38400 → 57600: модули SIM800L
встречаются с разной заводской скоростью, и на «чужой» скорости модем
выглядит полностью мёртвым.

## Действия (POST, все отвечают `{"ok":1,"queued":1}`)

| Запрос | Параметры | Что делает |
|---|---|---|
| `/api/modem/refresh` | — | полный цикл опроса модема |
| `/api/modem/power` | `on=1` включить, `on=0` выключить, `on=2` перезапуск | реле/пин питания + PWRKEY |
| `/api/modem/reset` | — | импульс RST |
| `/api/modem/sms/refresh` | — | перечитать список SMS (`AT+CMGL`) |
| `/api/modem/sms/send` | JSON `{"to":"+7…","text":"…"}` | отправить SMS |
| `/api/modem/sms/read` | `index=N` | прочитать SMS в `items` |
| `/api/modem/sms/delete` | `index=N` или `index=0` (все) | удалить SMS |
| `/api/modem/call` | `action=dial\|answer\|hangup`, `number=…` | звонок |
| `/api/modem/ussd` | `code=*100%23` (URL-encoded) | USSD-запрос |
| `/api/modem/gprs` | `action=up\|down`, `apn=`, `user=`, `pass=` | PDP-контекст |
| `/api/modem/http` | `url=`, `method=GET\|POST`, `body=` | HTTP через модем |
| `/api/modem/pulse` | `pin=`, `ms=` | импульс на GPIO (диагностика) |
| `/api/modem/setpin` | `pin=`, `level=0\|1` | установить GPIO (диагностика) |
| `/api/modem/probe` | — | опрос модуля (как `refresh`) |
| `/api/modem/at` | `cmd=…` | ручная AT-команда (результат в `at`) |
| `/api/modem/raw` | `cmd=…`, `ms=`, `baud=` | сырой захват байт UART |
| `/api/modem/sniff` | `baud=` | прослушать загрузку модема |
| `/api/modem/vendorboot` | — | импульсы PWRKEY + AT 115200 |
| `/api/modem/passthrough` | — | мост UART (на 10 мин) для Flash_tool |

`/api/modem/gprs` с `action=up` сохраняет переданные `apn`/`user`/`pass` в NVS
(как `POST /api/settings/apn`) и ставит `gprs_auto=1`; `action=down` ставит
`gprs_auto=0`. Поэтому после перезагрузки GPRS поднимается сам.

`/api/modem/sms/send` принимает и обычные query-параметры `to` и `text`, если
тело не JSON.

## Настройки APN (NVS)

| Метод | Путь | Ответ |
|---|---|---|
| GET | `/api/settings/apn` | `{"apn":"internet.mts.ru","user":"","pass":"","factory":{"apn":"","user":"","pass":""}}` |
| POST | `/api/settings/apn` | JSON `{"apn":"…","user":"…","pass":"…"}` → `{"ok":1}` |

Поля обрезаются: `apn` 64 символа, `user`/`pass` по 32. Пустой APN — заводское
значение (нет данных). `POST /api/modem/gprs?action=up` с полями `apn`/`user`/`pass`
запоминает их в NVS (как `POST /api/settings/apn`).

## Настройки ссылки проверки скорости (NVS)

| Метод | Путь | Ответ |
|---|---|---|
| GET | `/api/settings/speedurl` | `{"url":"http://example.com/","factory":"http://example.com/"}` |
| POST | `/api/settings/speedurl` | `url=…` → `{"ok":1}` |

Ссылка используется кнопкой «Проверить скорость» (`/api/modem/http`). Только
`http://` (SIM800L без TLS); пустое значение возвращает заводскую ссылку.
Без схемы подставляется `http://`.

## Настройки периода проверки GPRS (NVS)

| Метод | Путь | Ответ |
|---|---|---|
| GET | `/api/settings/gprs` | `{"checkMin":5,"min":1,"max":1440}` |
| POST | `/api/settings/gprs` | `checkMin=5` → `{"ok":1}` |

Период (минуты) проверки живости bearer'а `AT+SAPBR=2,1`: `+SAPBR: 1,1,"IP"` —
подключён; иначе прошивка сбрасывает состояние и переоткрывает GPRS (если
включено автоподключение). `AT+CGACT?` для проверки не используется: он не
отражает SAPBR-bearer и на SIM800L всегда отдаёт `1,0`.

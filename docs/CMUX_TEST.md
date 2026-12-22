# CMUX (AT+CMUX) — проверка на SIM800L

Ветка `cmux` (локальная, на GitHub не публиковалась). База — стабильный
релиз v2.54.2 (`8986f30`).

## Что проверено

Тестовая прошивка один раз после перехода модема в состояние `MODEM_READY`
выполняет самопроверку и пишет результат в `/api/logs`:

1. `AT+CMUX=?` — список поддерживаемых параметров;
2. `AT+CMUX?` — текущие значения;
3. `AT+CMUX=0` — вход в CMUX с параметрами по умолчанию (expected OK);
4. SABM → UA на DLCI0 (управляющий канал), DLCI1 (AT), DLCI2 (данные/PPP);
5. `AT` по DLCI1 (UIH-кадр, FCS CRC-8) → `OK`;
6. `ATI` по DLCI1 → `SIM800 R14.18 ... OK`;
7. жёсткий power-cycle SIM800L после теста → AT снова работает, GPRS
   автоматически поднялся.

Кадры: флаг `0xF9`, адрес (EA=1, CR=1, DLCI<<2), управление (SABM `0x3F`,
UIH `0xEF`), длина, данные, FCS (CRC-8, poly 0xE0 reflected, init 0xFF,
результат `0xFF - crc`) и закрывающий флаг. Использована схема из
реализации `esp_modem` (ESP-IDF esp-protocols).

## Фактический результат

```
CMUX_TEST: AT+CMUX=? rc=0 resp=+CMUX: (0),(0),(1-6),(16-1510),(1-255),(0-100),(2-255),(1-255),(1-7)
CMUX_TEST: AT+CMUX? rc=0 resp=+CMUX: 0,0,5,127,10,3,30,10,2
CMUX_TEST: AT+CMUX=0 rc=0 resp=OK
CMUX_TEST UA DLCI0 OK
CMUX_TEST: DLCI0 SABM/UA OK
CMUX_TEST UA DLCI1 OK
CMUX_TEST: DLCI1 SABM/UA OK
CMUX_TEST AT on DLCI1 got=1: ... OK ...
CMUX_TEST: AT over DLCI1 OK
SIM800 R14.18
CMUX_TEST UA DLCI2 OK
CMUX_TEST: DLCI2 SABM/UA OK
CMUX_TEST: RESULT mode(AT+CMUX=0)=1 dlci0=1 dlci1=1 at_dlci1=1 dlci2=1
CMUX_TEST: hard power cycle to restore AT mode
...
CMUX_TEST: modem restored, AT OK
```

Вывод: SIM800 R14.18 поддерживает CMUX; канал AT-команд (DLCI1) и
дополнительный канал DLCI2 работают. Следующий шаг — PPPoS на DLCI2 и
перевод проекта на CMUX-топологию (DLCI1 = AT, DLCI2 = PPP/TLS).

## Следующие шаги (проект полного перехода)

- включить `CONFIG_LWIP_PPP_SUPPORT` в sdkconfig.defaults и поднять PPPoS
  netif (esp_netif PPP) поверх DLCI2;
- обратить существующий AT-обмен (at_cmd/at_write/rx_char/URC) в канал
  DLCI1: свой CMUX-диспетчер кадров, очередь на каждый DLCI;
- после готовности AT-канала: `AT+CGDCONT=1,"IP","APN"` и `ATD*99***1#`
  через DLCI1 → PPP на DLCI2; IP/DNS из IPCP;
- уведомления (Telegram/EMAIL) через esp_http_client/esp_tls по PPP
  netif; убрать/не использовать AT HTTP (`modem_http`, HTTP-время);
- не забыть: при активном PPP AT-канал DLCI1 остаётся доступен (SMS,
  звонки, USSD), если модем это поддерживает; проверить на плате;
- watchdog и перезапуск PPP/модема; выбор маршрута Wi-Fi/PPP.

Прототип самопроверки — временный код в `main/modem_sim800.c` под
`#define CMUX_TEST_ON_BOOT 1` (нужно будет вынести/убрать при полном
переходе).

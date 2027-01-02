# CMUX (AT+CMUX) — проверка на SIM800L

Историческая запись об исходной проверке CMUX на SIM800L. Ветка `cmux` теперь
основная и опубликована на GitHub; текущая прошивка — v3.4.138 (2 января 2027).
Измеренные ниже кадры и ответы модема остаются справочными.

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

## Что реализовано дальше (актуально на v3.4.138)

План перехода выполнен и развит:

- `cmux.c` — диспетчер GSM 07.10: DLCI0 управление, DLCI1 — AT-поток,
  DLCI2 — PPP-кадры; `CONFIG_LWIP_PPP_SUPPORT` и esp_netif PPPoS поднимают
  IP на ESP32;
- PPP: `AT+CGDCONT`, при логине/пароле перебор CHAP → PAP → без
  аутентификации, `ATD*99***1#`, ожидание CONNECT; IP/DNS из IPCP;
  `ppp_event_service()` в задаче модема обрабатывает события PPP;
- пользовательский интернет, TLS Telegram/почты и MQTT идут через PPPoS;
  AT+HTTP, HTTP-время и проверка скорости через SIM800L удалены; старый
  SAPBR-bearer только закрывается `AT+SAPBR=0,1` при обновлении с 2.54.x;
- Wi‑Fi имеет приоритет, при недоступности Wi‑Fi default netif/DNS
  переключаются на PPP и обратно; единый маршрут описан в
  [ARCHITECTURE.md](ARCHITECTURE.md) и [SPEC.md](SPEC.md);
- есть watchdog/повторы PPP, ограничение 30 с на получение IP, повторный
  подъём при обрыве; DLCI1 остаётся для AT-команд (SMS, звонки, USSD);
- временный `CMUX_TEST_ON_BOOT` из исходников удалён; этот файл остаётся
  историей проверки, а не инструкцией по доработке.

Текущий транспорт Telegram (включая собственный TLS и ограничение P‑256)
описан в [TELEGRAM_TLS.md](TELEGRAM_TLS.md); состояние PPP на плате видно в
`/api/modem.gprs`.

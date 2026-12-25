# Даташиты датчиков

Файлы в этом каталоге используются для реализации блока «Термометр DS1820».

- [DS18B20.pdf](DS18B20.pdf) — DS18B20 Programmable Resolution 1-Wire Digital Thermometer (Maxim/Analog Devices). Родной 12-битный формат температуры: two's complement, шаг 0,0625 °C; команды 0xCC/0x44/0xBE, CRC8 в девятом байте scratchpad.
- [DS18S20.pdf](DS18S20.pdf) — DS18S20 High-Precision 1-Wire Digital Thermometer (Maxim/Analog Devices), семейство 0x10; родной 9-битный формат: младший бит = 0,5 °C (расширенное разрешение COUNT_REMAIN/COUNT_PER_C в блоке не используется).
- [DS1820.pdf](DS1820.pdf) — оригинальный DS1820 Programmable Resolution 1-Wire Digital Thermometer; совместим по формату с DS18S20/семейством 0x10.

Официальные страницы: [DS18B20](https://www.analog.com/en/products/ds18b20.html), [DS18S20](https://www.analog.com/en/products/ds18s20.html). Локальные PDF взяты из публичных зеркал, поскольку прямой доступ к analog.com из рабочей сети возвращал сброс соединения.

## Алгоритм 1-Wire в прошивке

1. Сброс линии (низкий уровень ≥480 мкс), отпускание и проверка presence;
2. READ ROM [0x33] → 8 байт ROM, проверка CRC8; семейство 0x28 — DS18B20, 0x10 — DS18S20/DS1820;
3. SKIP ROM [0xCC] → CONVERT T [0x44], ожидание 800 мс (максимум 750 мс по даташиту);
4. SKIP ROM → READ SCRATCHPAD [0xBE], 9 байт с CRC8;
5. Температура: DS18B20 — `raw * 0,0625 °C`; DS18S20/DS1820 — `raw * 0,5 °C`;
6. Округление до десятых: ближайшее, знак определяется по исходной температуре; выходы: K×10 = °C×10 + 2732, |°C|×10 и дискретный знак.

Используются три провода (VDD, GND, DQ) и внешняя подтяжка DQ к 3,3 В через 4,7 кОм; режим паразитного питания с сильной подтяжкой не реализован.

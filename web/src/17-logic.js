/* tcalldash — страница «Логика»: графический конструктор логической схемы.
 * Блоки перетаскиваются, связи тянутся от выхода (справа) ко входу (слева).
 * Схема исполняется прошивкой каждые 5 мс; здесь она редактируется и сохраняется. */
'use strict';

var LG = {
  INPUT: 0, OUTPUT: 1, CONST: 2, AND: 3, OR: 4, NOT: 5, XOR: 6, NAND: 7, NOR: 8,
  DELAY: 9, SR: 10, COUNTER: 11, GENERATOR: 12, SEQUENCER: 13, REMOTE: 14,
  SMS_IN: 15, SMS_OUT: 16, CALL_IN: 17, CALL_OUT: 18,
  ADC_IN: 19, COMP: 20, ANALOG_OUT: 21, DAC8: 22, ANALOG_CONST: 23, ANALOG_RAW: 24,
  ANALOG_MATH: 25, CONST_DEC: 26, PID: 27, CALENDAR: 28, DELAY_TIMER: 29, EVENT: 30, GRAPH: 31, SCOPE: 32, PID_A: 33, LPF: 34, ANALYZER: 35, TG_OUT: 36, EML_OUT: 37, SWITCH: 38, SWITCH_D: 39, REMOTE_TG: 40, REMOTE_EM: 41, INDICATOR: 42, THERMO: 43
};
var LG_NAMES = ['Дискр. вход', 'Дискр. выход', 'Значение бинарное', 'И', 'ИЛИ', 'НЕ', 'ИСКЛ-ИЛИ',
  'И-НЕ', 'ИЛИ-НЕ', 'Задержка', 'Защёлка', 'Счётчик', 'Генератор', 'Бегущий огонь',
  'Пульт BT', 'Пульт SMS', 'Текст в SMS', 'Вызов вх.', 'Вызов исх.', 'Аналог. вход',
  'Компаратор', 'Дискр. в ЦАП 2 Бит', 'Дискр. в ЦАП 8 Бит', 'Значение аналоговое', 'Аналог. выход',
  'Арифметика', 'Значение десятичное', 'ПИ дискретный', 'Календарь', 'Задержка таймер', 'Событие', 'График', 'Осциллограф', 'ПИ аналоговый', 'Фильтр инерц.', 'Анализатор 4 канала', 'Текст в TG', 'Текст в EML', 'Коммутатор', 'Коммутатор дискр.', 'Пульт TG', 'Пульт EML', 'Индикатор', 'Термометр DS1820'];
var LG_IN = [1, 1, 0, 2, 2, 1, 2, 2, 2, 1, 2, 2, 2, 1, 0, 0, 3, 1, 1, 0, 1, 1, 8, 0, 1, 2, 0, 1, 0, 1, 0, 1, 2, 1, 1, 4, 3, 3, 2, 3, 0, 0, 1, 0];
var LG_OUT = [1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 4, 1, 1, 3, 2, 4, 1, 1, 1, 1, 1, 1, 1, 1, 3, 3, 1, 1, 2, 0, 3, 1, 0, 3, 3, 1, 1, 2, 2, 0, 3];
var LG_DESC = [
  'Цифровой вход: читает GPIO (подтяжка, инверсия); выход — «уровень»',
  'Цифровой выход: пишет уровень на GPIO (в т.ч. GPIO13 LED) или «Виртуальный» — сквозная передача по схеме; вход — «уровень»',
  'Постоянный уровень 0/1; выход — «уровень 0/1»',
  'Логическое И: 2–8 входов; выход 1, когда все входы 1',
  'Логическое ИЛИ: 2–8 входов; выход 1, если хотя бы один вход 1',
  'Логическое НЕ: инверсия входа',
  'Исключающее ИЛИ (XOR): 2–8 входов; выход 1 при нечётном числе единиц',
  'И-НЕ (NAND): инверсия И (2–8 входов)',
  'ИЛИ-НЕ (NOR): инверсия ИЛИ (2–8 входов)',
  'Задержка: пропускает сигнал с задержкой (мс); задерживает включение/отключение/оба фронта, инверсия',
  'RS-защёлка: входы set/reset (уровни) ставят/сбрасывают выход; «Сохранять при сбросе» — запись в NVS',
  'Счётчик импульсов до N: вход «счёт» (по фронту), вход «сброс»; верхний аналоговый выход — текущее значение счёта, мВ; при N ≤ 10 — N цифровых выходов, единица только на достигнутом счёте; при N > 10 — один цифровой выход достижения N',
  'Генератор: меандр (период/импульс, мс) непрерывно или пачкой; входы «вкл (гейт)» и «старт пачки»',
  'Бегущий огонь: 1–4 выхода по шагам (длительность «Шаг, мс»), режимы цикла и пуска; вход «запуск»',
  'Пульт BT: реагирует на BLE-команду; действие — включить/отключить/переключить/импульс («Импульс, мс»); выход «сигнал»',
  'Пульт SMS: импульс 500 мс при входящей SMS; фильтры по номеру и тексту (пусто = любой)',
  'Текст в SMS: отправка SMS по фронту входа «запуск отправки»; перед отправкой проверка готовности модема (включает и ждёт); выходы: «СМС отправлена», «ошибка», «SIM зарегистрирована»; количество попыток. Только латиница, цифры и ASCII-символы — кириллица запрещена. Дополнить текст (галочки под «добавить»): верхняя — дискретный вход (при 1 — текст из первого поля, при 0 — из второго; по умолчанию «: Yes» / «: No»); нижняя — аналоговый вход; справа два списка: формат #### / ###.# / ##.## / #.### (как у «Индикатора»: число знаков и неявный делитель 1/10/100/1000, ведущие нули не выводятся) и латинская единица mV / V / mA / A / % / C (только подпись, без пересчёта). При двух галочках сначала дискретное, затем аналоговое.',
  'Вызов вх.: реакция на входящий звонок (фильтр по номеру); действие «отбить»/«принять», «До отбоя, с» и ожидаемый код DTMF; выходы: «звонок», «код совпал»; вход «отбой»',
  'Вызов исх.: звонок на номер по фронту входа «запуск набора»; проверка готовности модема (включает и ждёт); выходы: «вызов состоялся», «ошибка вызова», «вызов отклонен», «SIM зарегистрирована»; длительность (с) и количество попыток',
  'Аналоговый вход: АЦП + делитель + калибровка + сглаживание; выход «напряжение, мВ» (при включённом делителе — до делителя)',
  'Компаратор: прямое направление (нагрев) — выход 1, когда «вход, мВ» ниже «Нижнего порога», 0 — выше «Верхнего» (гистерезис); если оба порога заданы и «Нижний» больше «Верхнего» — обратное направление (охлаждение): выше «Нижнего» → 1, ниже «Верхнего» → 0. Если введён только один порог или оба равны — прямое направление (нагрев)',
  'Дискр. в ЦАП 2 Бит: цифровой вход → 0 или заданные мВ; выход «выход, мВ» дублирует выставленное напряжение',
  'Дискр. в ЦАП 8 Бит: 8 цифровых входов («бит 0»…«бит 7») → код; выход «выход, мВ» дублирует выставленное напряжение',
  'Значение аналоговое: постоянные мВ; выход «значение, мВ»',
  'Аналоговый выход: «вход, мВ» → ЦАП; выход «выход, мВ» дублирует выставленное напряжение',
  'Арифметика: сумма/вычитание/умножение/деление двух аналоговых входов (A, B); выход «результат, мВ»',
  'Значение десятичное: скаляр для арифметики; выход «значение»',
  'ПИ дискретный: ПИ-регулятор с ШИМ-выходом (нагрев/охлаждение); выходы: «нагрев/охлаждение (ШИМ)», «ошибка регулирования», «достигнут баланс»',
  'Календарь: срабатывание по дням недели/дате и времени; действие — импульс («Импульс, мс») или переключение; выходы: «сигнал», «время не установлено», «время не синхронизировано более 72 часов»',
  'Задержка таймер: как «Задержка», но в ЧЧ:ММ:СС (до 24 ч); вход «сигнал»',
  'Событие: следит за состоянием (USB, заряд, WiFi, время, перезагрузка, модем, GPRS, SIM); выход — «факт наличия» (уровень) или импульс («Импульс, мс»)',
  'График: линеаризация «вход, мВ» → «Y, мВ» по точкам X,Y; выход «ошибка» — некорректные точки',
  'Осциллограф: два аналоговых входа, только отображение. В строке «верх» за каждой границей — формат канала (#### / ###.# / ##.## / #.###), в строке «низ» — единица измерения (мВ / В / мА / А / % / °C); формат задаёт число знаков и неявный делитель, единица — только подпись. Снизу — шкала времени в секундах и «стоп».',
  'ПИ аналоговый: ПИ-регулятор 0…3300 мВ (нагрев/охлаждение); выходы: «выход, мВ», «ошибка регулирования», «достигнут баланс»',
  'Фильтр инерц.: сглаживает «вход, мВ» за время инерции; выход «сигнал, мВ (сглаженный)»',
  'Анализатор 4 канала: рисует 4 цифровых канала как бегущие импульсы (только отображение)',
  'Текст в TG: отправка текста в Telegram по фронту входа «запуск» (даже если «Отправка включена» в карточке снята); выходы: «отправлено», «ошибка отправки», «связь с ботом Telegram (1/0)». Дополнить текст (галочки под «добавить»): верхняя — дискретный вход (при 1 — текст из первого поля справа, при 0 — из второго; по умолчанию «: ДА» / «: НЕТ»); нижняя — аналоговый вход; справа два списка: формат #### / ###.# / ##.## / #.### (как у «Индикатора»: число знаков и неявный делитель 1/10/100/1000, ведущие нули не выводятся) и единица мВ / В / мА / А / % / °C (только подпись, без пересчёта). При двух галочках сначала дискретное, затем аналоговое.',
  'Текст в EML: отправка текста на почту (SMTP) по фронту входа «запуск» (даже если «Отправка включена» в карточке снята); выходы: «отправлено», «ошибка отправки», «связь с почтовым сервером (1/0)». Дополнить текст (галочки под «добавить»): верхняя — дискретный вход (при 1 — текст из первого поля справа, при 0 — из второго; по умолчанию «: ДА» / «: НЕТ»); нижняя — аналоговый вход; справа два списка: формат #### / ###.# / ##.## / #.### (как у «Индикатора»: число знаков и неявный делитель 1/10/100/1000, ведущие нули не выводятся) и единица мВ / В / мА / А / % / °C (только подпись, без пересчёта). При двух галочках сначала дискретное, затем аналоговое.',
  'Коммутатор: два аналоговых входа и один выход; выбор «большее/меньшее» — на выход идёт большее или меньшее из двух входных значений (мВ)',
  'Коммутатор дискр.: два аналоговых входа и третий дискретный; при 0 на дискретном входе на выход идёт вход 1, при 1 — вход 2',
  'Пульт TG: как «Пульт BT», но команды приходят от Telegram-бота: ОТКРЫТЬ/ЗАКРЫТЬ/СТОП или свой текст (поле «Свой текст», без учёта регистра). Выходы: 0 — сигнал пульта; 1 — связь с ботом (1 — есть, 0 — нет)',
  'Пульт EML: принимает команды из темы письма через IMAP. Тема должна совпадать с командой целиком, без учёта регистра и пробелов по краям: ОТКРЫТЬ/ЗАКРЫТЬ/СТОП или свой текст (поле «Свой текст»). «От кого» — разрешённый адрес отправителя; пусто — принимать от всех. Тело письма не скачивается. Выходы: 0 — сигнал пульта; 1 — связь с IMAP-сервером (1 — есть, 0 — нет)',
  'Индикатор: аналоговый вход (мВ) → крупное цифровое табло в блоке. Один список формата: #### — 4 целых разряда; ###.# — 3 целых и 1 знак после запятой; ##.## — 2 и 2; #.### — 1 и 3. Десятичная запятая задаёт неявный делитель 10/100/1000, а всего не более 4 цифр. Ведущие незначащие нули не показываются; если число не помещается — ----. Справа список единиц: мВ, В, мА, А, %, °C — выбранная единица только показывается справа от значения и не меняет пересчёт формата.',
  'Термометр DS1820: DS18B20/DS18S20 по 1-Wire, один датчик на выбранном пине (внешняя подтяжка 4,7 кОм к 3,3 В). Выходы: 0 — аналоговый, температура в К×10 (2732 = 273,2 К = 0 °C); 1 — аналоговый, |°C|×10 (155 = 15,5 °C); 2 — дискретный, знак температуры °C (1 — отрицательная).'
];
var LG_OUT_PINS = [2, 13, 14, 15, 18, 19, 25];
var LG_IN_PINS = [2, 14, 15, 18, 19, 25, 34, 35, 36, 39];
var LG_OW_PINS = [2, 14, 15, 18, 19, 25];
/* «Виртуальный» выход блока «Выход»: без GPIO, только преобразователь/цепочка.
 * Значение должно совпадать с LG_PIN_VIRTUAL в прошивке. */
var LG_VIRTUAL_PIN = 100;
var LG_ADC_PINS = [34, 35, 36, 39];
var LG_DAC_PINS = [25];
var LG_MAX_BLOCKS = 128;
var LG_MAX_WIRES = 256;
var LG_COUNTER_OUT_MAX = 10;

var LG_W = 168;   /* ширина карточки блока для расчёта портов */

var L = { blocks: [], wires: [], running: false, live: [], peak: [], mv: [], timer: null,
          bound: false, selected: -1, wireSel: -1, wireSelXY: null, drag: null, connect: null, h: [], scopeHist: {}, anlHist: {},
          livePending: {}, liveTimer: null };

/* Сетка редактора логики. Две независимые оси:
 *   v — вертикальные линии, по ним выравнивается/притягивается X (левая грань);
 *   h — горизонтальные линии, по ним — Y (верхняя грань).
 * step — шаг сетки в px; 0 = ещё не задан (по умолчанию 55 px). */
var LG_GRID = { v: false, h: false, step: 0 };

function gridDefaultStep() {
  return 55;   /* шаг сетки по умолчанию, px */
}


/* Притянуть координату к ближайшей линии активной оси (если ось выключена — без изменений). */
function gridSnapX(v) {
  var s = LG_GRID.step;
  if (!LG_GRID.v || !(s > 0)) return v;
  return Math.round(v / s) * s;
}
function gridSnapY(v) {
  var s = LG_GRID.step;
  if (!LG_GRID.h || !(s > 0)) return v;
  return Math.round(v / s) * s;
}

/* Показать/скрыть линии и подсветить кнопки активных сеток. */
function updateGridOverlay() {
  var step = LG_GRID.step > 0 ? LG_GRID.step : gridDefaultStep();
  var v = $('logicGridVLines'), h = $('logicGridHLines');
  if (v) {
    v.classList.toggle('on', !!LG_GRID.v);
    v.style.setProperty('--grid-step', step + 'px');
  }
  if (h) {
    h.classList.toggle('on', !!LG_GRID.h);
    h.style.setProperty('--grid-step', step + 'px');
  }
  var bv = $('logicGridV'), bh = $('logicGridH');
  if (bv) { bv.classList.toggle('on', !!LG_GRID.v); bv.setAttribute('aria-pressed', LG_GRID.v ? 'true' : 'false'); }
  if (bh) { bh.classList.toggle('on', !!LG_GRID.h); bh.setAttribute('aria-pressed', LG_GRID.h ? 'true' : 'false'); }
}

/* Выровнять все блоки по активным сеткам: левая грань к ближайшей вертикальной
 * линии (X), верхняя — к ближайшей горизонтальной (Y). */
function alignLogicGrid() {
  var s = LG_GRID.step;
  if ((!LG_GRID.v && !LG_GRID.h) || !(s > 0)) return;
  var xs = [], ys = [], moved = [], changed = false;
  for (var i = 0; i < L.blocks.length; i++) {
    var b = L.blocks[i];
    var x = LG_GRID.v ? Math.round(b.x / s) * s : b.x;
    var y = LG_GRID.h ? Math.round(b.y / s) * s : b.y;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    xs.push(x); ys.push(y);
    var ch = (x !== b.x || y !== b.y);
    moved.push(ch);
    if (ch) changed = true;
  }
  if (!changed) return;
  pushHistory();
  for (var j = 0; j < L.blocks.length; j++) {
    L.blocks[j].x = xs[j];
    L.blocks[j].y = ys[j];
  }
  if (L.running) {
    for (var k = 0; k < L.blocks.length; k++) if (moved[k]) queueLive(k);
  } else {
    L.dirty = true;
  }
  renderCanvas();
}

/* Кнопка-переключатель: включает свою ось (с выравниванием всех блоков) или выключает. */
function toggleLogicGrid(axis) {
  if (axis === 'v') LG_GRID.v = !LG_GRID.v;
  else LG_GRID.h = !LG_GRID.h;
  updateGridOverlay();
  if (axis === 'v' ? LG_GRID.v : LG_GRID.h) alignLogicGrid();
}

function logicEnter() {
  bindLogicUI();
  loadLogic();
  loadLoopR();
  if (!L.timer) L.timer = setInterval(pollLogic, 1500);
  /* Приборы должны обновляться раз в секунду, как раньше. В 3.1.2 интервал
   * временно подняли до 2 с; при медленном ответе флаг _trBusy мог пропустить
   * следующий тик, и графики обновлялись рывками раз в 3–4 с. Трассы компактны
   * (150/300/450 отсчётов для 6/12/18 с), а защита от наложения запросов не даёт им
   * наслаиваться. */
  if (!L.traceTimer) L.traceTimer = setInterval(tracePoll, 1000);
}
function logicLeave() {
  if (L.timer) { clearInterval(L.timer); L.timer = null; }
  if (L.traceTimer) { clearInterval(L.traceTimer); L.traceTimer = null; }
  setLogicFullscreen(false);
  if (L.dirty && window.confirm('Схема не сохранена. Сохранить изменения?')) saveLogic();
}

/* Полноэкранный режим страницы «Логика»: остаются верхний бар с плашками,
 * панель инструментов, библиотека и холст; сайдбар и панель параметров скрыты.
 * Кнопка выхода — та же (остаётся на месте), иконка в обоих режимах одна. */
function setLogicFullscreen(on) {
  document.body.classList.toggle('lg-fs', !!on);
  var b = $('logicFullscreen');
  if (b) {
    b.classList.toggle('on', !!on);
    b.setAttribute('aria-pressed', on ? 'true' : 'false');
    b.title = on ? 'Выйти из полноэкранного режима' : 'Полноэкранный режим: только холст';
  }
  /* Размер холста изменился — подгоняем мир, чтобы не было лишних полос прокрутки. */
  renderCanvas();
}
function toggleLogicFullscreen() {
  setLogicFullscreen(!document.body.classList.contains('lg-fs'));
}

/* Варианты шкалы времени (секунд на деление). 1/2/5 с — чтобы разглядеть
 * короткие импульсы вроде 100 мс (на 60–120 с они были бы меньше пикселя). */
var TRACE_MS = 40;   /* период отсчёта трассы на плате (LG_TRACE_MS) */

function timeScaleOptions(val) {
  var list = [1, 2, 5, 10, 20];
  var cur = Number(val) || 20;
  var out = '';
  for (var k = 0; k < list.length; k++) {
    out += '<option value="' + list[k] + '"' + (cur === list[k] ? ' selected' : '') + '>' + list[k] + 'с</option>';
  }
  return out;
}

/* Осциллограф/анализатор: интервал опроса 1,5 с, а при шкале 10 с — 1 с.
 * Частый опрос несколькими вкладками перегружал Wi‑Fi/TCP; с 3.1.2 — с запасом. */
function scopePollInterval() {
  var iv = 1500;
  for (var i = 0; i < L.blocks.length; i++) {
    var t = L.blocks[i].type;
    if ((t === LG.SCOPE || t === LG.ANALYZER) && Number(L.blocks[i].c) === 10) iv = 1000;
  }
  return iv;
}
function recomputeScopePoll() {
  if (!L.timer) return;
  var iv = scopePollInterval();
  clearInterval(L.timer);
  L.timer = setInterval(pollLogic, iv);
}

/* Сброс истории осциллографов и анализаторов (луч начинает рисоваться заново). */
function clearScopeHist() {
  for (var i = 0; i < L.blocks.length; i++) {
    if (L.blocks[i].type === LG.SCOPE) {
      L.scopeHist[i] = { h1: [], h2: [] };
      scopeDraw(i, L.scopeHist[i]);
    } else if (L.blocks[i].type === LG.ANALYZER) {
      L.anlHist[i] = { h1: [], h2: [], h3: [], h4: [] };
      analyzerDraw(i, L.anlHist[i]);
    }
  }
}

/* ------------------------------------------------------- определения параметров */
function isTextMessageBlock(t) {
  return t === LG.SMS_OUT || t === LG.TG_OUT || t === LG.EML_OUT;
}

/* SIM800L принимает в исходящей SMS только ASCII (латиница/цифры/знаки).
 * Для «Текст в SMS» не-ASCII символы не вводим и не сохраняем. */
function smsAsciiBad(v) {
  return /[^\x00-\x7F]/.test(String(v || ''));
}
function smsAsciiClean(v) {
  return String(v || '').replace(/[^\x00-\x7F]/g, '');
}
function smsAsciiBadBlock(b) {
  return !!b && b.type === LG.SMS_OUT &&
    (smsAsciiBad(b.s2) || smsAsciiBad(b.s3) || smsAsciiBad(b.s4));
}
var smsAsciiWarnAt = 0;

/* Число с единицей для аналогового дополнения к тексту — по тому же
 * формату, что и у «Индикатора»: маска задаёт число знаков и неявный
 * делитель, единица только подписывается. Возвращает строку без ": ". */
/* Формат индикатора — один список. Маска задаёт и число знаков после
 * запятой, и неявный делитель (10^знаков), и допустимую ширину целой части.
 * #### — 4 целых; ###.# — 3+1 (мВ/10); ##.## — 2+2 (мВ/100);
 * #.### — 1+3 (мВ/1000). Ведущие нули не выводятся; не влезло — ----. */
var IND_FORMATS = [
  { f: '####', intd: 4, dec: 0, div: 1 },
  { f: '###.#', intd: 3, dec: 1, div: 10 },
  { f: '##.##', intd: 2, dec: 2, div: 100 },
  { f: '#.###', intd: 1, dec: 3, div: 1000 }
];
var IND_UNITS = ['мВ', 'В', 'мА', 'А', '%', '°C'];
var IND_UNIT_OPTIONS = IND_UNITS.concat(['—']);
function indicatorUnit(b) {
  var u = Math.round(Number(b && b.d));
  if (u === IND_UNITS.length) return '';   /* прочерк — без единиц */
  if (!(u >= 0) || u > IND_UNITS.length) u = 0;
  return IND_UNITS[u];
}
function indicatorFormatDef(b) {
  var f = b && b.s1;
  for (var i = 0; i < IND_FORMATS.length; i++) {
    if (IND_FORMATS[i].f === f) return IND_FORMATS[i];
  }
  /* Миграция настроек 3.4.23: три поля задавали число знаков c. */
  var oldDec = Math.round(Number(b && b.c));
  if (!(oldDec >= 0) || oldDec > 3) oldDec = 0;
  return IND_FORMATS[oldDec];
}
function indicatorText(b, mv) {
  var fd = indicatorFormatDef(b);
  var v = Math.max(0, Number(mv) || 0) / fd.div;
  var p = v.toFixed(fd.dec).split('.');
  if (p[0].length > fd.intd) return '----';
  return fd.dec > 0 ? p[0] + ',' + p[1] : p[0];
}

/* Текстовые блоки: формат в e (0..3), единица в d.
 * d = 8 + индекс новой единицы; старые d=0..4 (без мА) мигрируются. */
function textFormatIndex(b) {
  var e = Math.round(Number(b && b.e));
  if (!(e >= 0) || e > 3) e = 0;
  return e;
}
function textUnitIndex(b) {
  var d = Math.round(Number(b && b.d));
  if (d >= 8 && d < 8 + 6) return d - 8;
  if (d === 2) return 3;   /* старый индекс 2 — А; в новом списке 2 — мА */
  if (d === 3) return 4;   /* % */
  if (d === 4) return 5;   /* °C */
  return d === 1 ? 1 : 0;  /* мВ/В, неизвестное — мВ */
}
function textUnitLabel(b) {
  var sms = b && b.type === LG.SMS_OUT;
  var U = sms ? ['mV', 'V', 'mA', 'A', '%', 'C']
              : ['мВ', 'В', 'мА', 'А', '%', '°C'];
  return U[textUnitIndex(b)];
}
function textAnalogValue(mv, b) {
  var fd = IND_FORMATS[textFormatIndex(b)];
  return indicatorText({ s1: fd.f }, mv) + ' ' + textUnitLabel(b);
}

/* Что сейчас будет добавлено к тексту при отправке. Входы: 1 — дискретный,
 * 2 — аналоговый (мВ). Пустая строка, если обе галочки сняты. */
function textAddPreviewAt(bi) {
  var b = (L && L.blocks) ? L.blocks[bi] : null;
  if (!b || !isTextMessageBlock(b.type)) return '';
  var s = '';
  var sms = b.type === LG.SMS_OUT;
  if (b.a) s += ': ' + (portInDigital(bi, 1) ? (b.s3 || (sms ? 'Yes' : 'ДА')) : (b.s4 || (sms ? 'No' : 'НЕТ')));
  if (b.c) s += ': ' + textAnalogValue(portInMv(bi, 2), b);
  return s;
}

/* Один общий блок параметров для «Текст в SMS/TG/EML»: заголовок
 * «добавить», онлайн-предпросмотр и две галочки. Галочки хранятся в
 * младших полях a/c, единица аналогового значения — в d (0 мВ, 1 В, 2 А,
 * 3 %, 4 °C); размер блока не меняется, старые схемы совместимы. */
function textValueParams() {
  return [{ k: 'a', label: '', kind: 'textadd' }];
}

function logicParams(b) {
  var type = b.type;
  switch (type) {
    case LG.INPUT: return [
      { k: 'a', label: 'Пин', kind: 'pin-in', tip: 'номер свободного GPIO для чтения' },
      { k: 'b', label: 'Подтяжка', kind: 'pull', tip: 'подтяжка входа' },
      { k: 'c', label: 'Инверсия', kind: 'bool', tip: 'инвертировать уровень' }
    ];
    case LG.OUTPUT: return [
      { k: 'a', label: 'Пин', kind: 'pin-out', tip: 'номер свободного GPIO для вывода (или «Виртуальный» — без GPIO, только передача сигнала по схеме)' },
      { k: 'c', label: 'Инверсия', kind: 'bool', tip: 'инвертировать перед выводом' }
    ];
    case LG.AND: case LG.OR: case LG.XOR: case LG.NAND: case LG.NOR:
      return [{ k: 'a', label: 'Входов', kind: 'num', tip: 'число входов логического элемента (2–8)', min: 2, max: 8, step: 1 }];
    case LG.CONST: return [{ k: 'a', label: 'Значение', kind: 'bool', tip: 'постоянный уровень 0/1' }];
    case LG.DELAY: return [
      { k: 'a', label: 'Задержка, мс', kind: 'num', tip: 'задержка прохождения сигнала', min: 5, max: 3600000, step: 1 },
      { k: 'b', label: 'Задержка на', kind: 'delaymode', tip: 'задерживать включение, отключение или оба' },
      { k: 'd', label: 'Инверсия', kind: 'bool', tip: 'инвертировать после задержки' }
    ];
    case LG.COUNTER: return [
      { k: 'a', label: 'До N', kind: 'num', tip: 'считать до этого числа', min: 1, max: 1000000, step: 1 },
      { k: 'live-count', label: 'Текущий счёт', kind: 'live-count', tip: 'текущее значение счёта (обновляется при работе)' },
      { k: 'd', label: 'Фронт', kind: 'edge', tip: 'по какому фронту считать' }
    ];
    case LG.GENERATOR: return [
      { k: 'a', label: 'Период, мс', kind: 'num', tip: 'полный период сигнала', min: 50, max: 3600000, step: 1 },
      { k: 'b', label: 'Импульс, мс', kind: 'num', tip: 'длительность высокого уровня (не меньше 50 мс)', min: 50, max: 3600000, step: 1 },
      { k: 'c', label: 'Число (0=∞)', kind: 'num', tip: 'сколько импульсов в пачке', min: 0, max: 1000000, step: 1 },
      { k: 'd', label: 'Режим', kind: 'genmode', tip: 'непрерывно или пачка по фронту' }
    ];
    case LG.SEQUENCER: return [
      { k: 'a', label: 'Выходов (1-4)', kind: 'num', tip: 'сколько выходов задействовано', min: 1, max: 4, step: 1 },
      { k: 'b', label: 'Шаг, мс', kind: 'num', tip: 'длительность одного шага', min: 15, max: 3600000, step: 1 },
      { k: 'c', label: 'Режим', kind: 'seqmode', tip: 'цикл и способ пуска' },
      { k: 'd', label: 'Фронт', kind: 'edge', tip: 'фронт запуска в режиме toggle' }
    ];
    case LG.SR: return [
      { k: 'e', label: 'Сохранять при сбросе', kind: 'checkbox', tip: 'Сохранять состояние при сбросе (перезагрузке платы) — запись в NVS' }
    ];
    case LG.REMOTE: return [
      { k: 'a', label: 'Команда', kind: 'remote', tip: 'какая команда пульта' },
      { k: 'b', label: 'Действие', kind: 'remact', tip: 'включить/отключить/переключить/импульс' },
      { k: 'c', label: 'Импульс, мс', kind: 'num', tip: 'длительность импульса (не меньше 50 мс)', min: 50, max: 3600000, step: 1 },
      { k: 'e', label: 'Сохранять при сбросе', kind: 'checkbox', tip: 'Сохранять состояние при сбросе (перезагрузке платы) — запись в NVS' }
    ];
    case LG.REMOTE_TG:
    case LG.REMOTE_EM: {
      var eml = b.type === LG.REMOTE_EM;
      var rtp = [
        { k: 'a', label: 'Команда', kind: 'remote_tg', tip: eml
          ? 'Тема письма должна совпадать с командой целиком (без учёта регистра и пробелов по краям): ОТКРЫТЬ/ЗАКРЫТЬ/СТОП или «свой текст»'
          : 'какая команда пульта (ОТКРЫТЬ/ЗАКРЫТЬ/СТОП); «свой текст» — произвольная команда' },
        { k: 'b', label: 'Действие', kind: 'remact', tip: 'включить/отключить/переключить/импульс' },
        { k: 'c', label: 'Импульс, мс', kind: 'num', tip: 'длительность импульса (не меньше 50 мс)', min: 50, max: 3600000, step: 1 },
        { k: 'e', label: 'Сохранять при сбросе', kind: 'checkbox', tip: 'Сохранять состояние при сбросе (перезагрузке платы) — запись в NVS' }
      ];
      if (eml) {
        rtp.splice(1, 0, { k: 's1', label: 'От кого', kind: 'emailfrom',
          tip: 'Адрес отправителя, от которого принимать команды. Пусто — принимать письма от всех. Заполнено — только с этого адреса.' });
      }
      if (Number(b.a) === 3) {
        rtp.push({ k: 's2', label: 'Свой текст', kind: 'tgcmdtext', tip: eml
          ? 'Текст в теме письма; регистр и пробелы до/после не важны. Рекомендуется связка слов и спецсимволов, например ОТКРОЙ# — меньше случайных срабатываний от спама'
          : 'альтернативный текст команды; регистр и крайние пробелы не важны' });
      }
      return rtp;
    }
    case LG.SMS_IN: return [
      { k: 's1', label: 'Номер (пусто=любой)', kind: 'phone', allowEmpty: true, tip: 'от какого номера SMS' },
      { k: 's2', label: 'Текст (пусто=любой)', kind: 'text', tip: 'совпадение по тексту' }
    ];
    case LG.SMS_OUT: return [
      { k: 's1', label: 'Номер', kind: 'phone', allowEmpty: true, tip: 'номер получателя (пусто — SMS не отправится)' },
      { k: 's2', label: 'Текст', kind: 'text', smsAscii: true, tip: 'текст сообщения (до 63 байт). Только латиница, цифры и ASCII-символы — кириллица в исходящей SMS запрещена. При включённых галочках ниже к тексту добавляются значения входов.' },
      { k: 'b', label: 'Количество попыток', kind: 'num', tip: 'сколько всего попыток отправить при сбое (1 — без повторов)', min: 1, max: 10, step: 1 }
    ].concat(textValueParams());
    case LG.TG_OUT:
    case LG.EML_OUT: return [
      { k: 's2', label: 'Текст', kind: 'text', tip: 'текст сообщения (до 63 байт; кириллица — до 31 символа). Отправляется по фронту входа «запуск» даже при снятой галочке «Отправка включена» в карточке; третий выход — связь с сервером/ботом: 1 есть, 0 нет. При включённых галочках ниже к тексту добавляются значения входов.' }
    ].concat(textValueParams());
    case LG.CALL_IN: {
      var callSpecs = [
        { k: 's1', label: 'Номер (пусто=любой)', kind: 'phone', allowEmpty: true, tip: 'звонок с этого номера' },
        { k: 'a', label: 'Действие', kind: 'callact', tip: 'отбить или принять' }
      ];
      if (Number(b.a) === 1) {
        callSpecs.push({ k: 'b', label: 'До отбоя, с', kind: 'num', tip: 'через сколько секунд повесить трубку после ответа (0 — отбить сразу)', min: 0, max: 3600, step: 1 });
        callSpecs.push({ k: 's2', label: 'DTMF', kind: 'dtmf', tip: 'ожидаемый код DTMF: только цифры, * и #; при совпадении принятых кодов сработает выход «код совпал»' });
      }
      callSpecs.push({ k: 'df', label: 'Принятые коды', kind: 'live-dtmf', tip: 'DTMF-коды, принятые модемом во время этого звонка' });
      return callSpecs;
    }
    case LG.CALL_OUT: return [
      { k: 's1', label: 'Номер', kind: 'phone', allowEmpty: true, tip: 'куда звонить (пусто — вызов не состоится)' },
      { k: 'a', label: 'Длительность, с', kind: 'num', tip: 'через сколько секунд повесить трубку после ответа; 0 = до отбоя собеседником', min: 0, max: 3600, step: 1 },
      { k: 'b', label: 'Количество попыток', kind: 'num', tip: 'сколько всего попыток позвонить при сбое (1 — без повторов)', min: 1, max: 10, step: 1 }
    ];
    case LG.ADC_IN: {
      var s = [
        { k: 'a', label: 'Пин АЦП', kind: 'adc-pin', tip: 'аналоговый вход ADC1' },
        { k: 'live-adc', label: 'Напряжение, мВ', kind: 'live-adc', tip: 'текущее напряжение (обновляется при запущенной программе)' },
        { k: 'd', label: 'R делитель', kind: 'checkbox', tip: 'включить резистивный делитель' }
      ];
      if (b.d & 1) {
        s.push({ k: 'b', label: 'R верх, Ом', kind: 'num', tip: 'верхнее плечо делителя', min: 1, max: 100000000, step: 1 });
        s.push({ k: 'c', label: 'R низ, Ом', kind: 'num', tip: 'нижнее плечо делителя', min: 1, max: 100000000, step: 1 });
        s.push({ k: 'coeff', label: 'Коэфф.', kind: 'coeff', tip: 'k = (Rверх+Rниз)/Rниз' });
      }
      return s;
    }
    case LG.COMP: return [
      { k: 'live-in', label: 'Вход, мВ', kind: 'live-in', tip: 'текущее значение на входе (обновляется при запущенной программе)' },
      { k: 'b', label: 'Верхний порог, мВ', kind: 'num', tip: 'прямое направление (нагрев): выше — выход 0; при обратных порогах (оба заданы, «Нижний» > «Верхний») — ниже него → 0 (охлаждение)', min: 0, max: 3300, step: 1 },
      { k: 'a', label: 'Нижний порог, мВ', kind: 'num', tip: 'прямое направление (нагрев): ниже — выход 1; при обратных порогах (оба заданы, «Нижний» > «Верхний») — это порог включения охлаждения: выше него → 1', min: 0, max: 3300, step: 1 }
    ];
    case LG.ANALOG_OUT: return [
      { k: 'a', label: 'Пин ЦАП', kind: 'dac-pin', tip: 'выход ЦАП (или «Виртуальный» — без физического ЦАП, только расчёт для схемы)' },
      { k: 'b', label: 'мВ при 1', kind: 'num', tip: 'уровень при 1 (при 0 — 0 мВ)', min: 0, max: 3300, step: 1 }
    ];
    case LG.DAC8: return [
      { k: 'a', label: 'Пин ЦАП', kind: 'dac-pin', tip: 'выход 8-битного ЦАП (или «Виртуальный» — без физического ЦАП)' },
      { k: 'live-out', label: 'Выход, мВ', kind: 'live-out', tip: 'текущее значение на выходе (обновляется при запущенной программе)' }
    ];
    case LG.ANALOG_CONST: return [
      { k: 'a', label: 'мВ', kind: 'num', tip: 'аналоговое значение в милливольтах (0-3300)', min: 0, max: 3300, step: 1 }
    ];
    case LG.CONST_DEC: return [
      { k: 'a', label: 'Значение', kind: 'num', tip: 'десятичное число (скаляр для арифметики)', min: 0, max: 1000000, step: 1 }
    ];
    case LG.ANALOG_RAW: return [
      { k: 'live-in', label: 'Вход, мВ', kind: 'live-in', tip: 'текущее значение на входе' },
      { k: 'a', label: 'Пин ЦАП', kind: 'dac-pin', tip: 'аналоговый вход (мВ) -> выход ЦАП (или «Виртуальный» — без физического ЦАП)' },
      { k: 'live-out', label: 'Выход, мВ', kind: 'live-out', tip: 'текущее значение на выходе (обновляется при запущенной программе)' }
    ];
    case LG.ANALOG_MATH: return [
      { k: 'live-out', label: 'Результат, мВ', kind: 'live-out', tip: 'текущий результат' },
      { k: 'a', label: 'Операция', kind: 'mathop', tip: 'действие над двумя входами' }
    ];
    case LG.PID: return [
      { k: 'e', label: 'Режим', kind: 'heatcool', tip: 'нагрев: выход вкл при входе ниже уставки; охлаждение — наоборот (по умолчанию нагрев)' },
      { k: 'live-in', label: 'Вход, мВ', kind: 'live-in', tip: 'текущее значение датчика (обновляется при запущенной программе)' },
      { k: 'a', label: 'Уставка, мВ', kind: 'num', tip: 'целевое значение, по умолчанию 0 (0–3300)', min: 0, max: 3300, step: 1 },
      { k: 'b', label: 'Гистерезис, мВ', kind: 'num', tip: 'зона нечувствительности ±половина, по умолчанию 5 (0–3300)', min: 0, max: 3300, step: 1 },
      { k: 'c', label: 'Время регулир., с', kind: 'num', tip: 'время выхода на уставку, по умолчанию 6 (0–3600)', min: 0, max: 3600, step: 1 },
      { k: 'd', label: 'Усиление Kp', kind: 'num', panelOnly: true, tip: 'пропорциональный коэффициент, по умолчанию 10 (1–100)', min: 1, max: 100, step: 1 },
      { k: 's1', label: 'Период ШИМ, с', kind: 'num', panelOnly: true, tip: 'период импульсного выхода, по умолчанию 10 (1–3600)', min: 1, max: 3600, step: 1 }
    ];
    case LG.PID_A: return [
      { k: 'live-out', label: 'Выход, мВ', kind: 'live-out', tip: 'пропорциональный выход 0..3300 мВ' },
      { k: 'e', label: 'Режим', kind: 'heatcool', tip: 'нагрев: выход растёт при входе ниже уставки; охлаждение — наоборот (по умолчанию нагрев)' },
      { k: 'live-in', label: 'Вход, мВ', kind: 'live-in', tip: 'текущее значение датчика (обновляется при запущенной программе)' },
      { k: 'a', label: 'Уставка, мВ', kind: 'num', tip: 'целевое значение, по умолчанию 0 (0–3300)', min: 0, max: 3300, step: 1 },
      { k: 'b', label: 'Гистерезис, мВ', kind: 'num', tip: 'зона нечувствительности ±половина, по умолчанию 5 (1–3300)', min: 1, max: 3300, step: 1 },
      { k: 'c', label: 'Время регулир., с', kind: 'num', tip: 'время выхода на уставку, по умолчанию 6 (0–3600)', min: 0, max: 3600, step: 1 },
      { k: 'd', label: 'Усиление Kp', kind: 'num', panelOnly: true, tip: 'пропорциональный коэффициент, по умолчанию 10 (1–100)', min: 1, max: 100, step: 1 }
    ];
    case LG.LPF: return [
      { k: 'live-in', label: 'Вход', kind: 'live-in', tip: 'текущее значение на входе' },
      { k: 'live-out', label: 'Выход', kind: 'live-out', tip: 'сглаженное значение (плавно стремится к входу)' },
      { k: 'a', label: 'Время инерции, мс', kind: 'num', tip: 'время достижения ~99% значения (выход плавно доводится до входа)', min: 5, max: 3600000, step: 1 }
    ];
    case LG.SWITCH: return [
      { k: 'live-out', label: 'Выход', kind: 'live-out', tip: 'текущее значение на выходе (большее или меньшее из двух входов)' },
      { k: 'a', label: 'Выбор', kind: 'swsel', tip: 'какое из двух входных значений пройдёт на выход' }
    ];
    case LG.SWITCH_D: return [
      { k: 'live-out', label: 'Выход', kind: 'live-out', tip: 'текущее значение на выходе (вход 1 или вход 2 по уровню дискретного входа)' }
    ];
    case LG.CALENDAR: return [
      { k: 'a', label: 'Действие', kind: 'calact', tip: 'импульс или переключение выхода при срабатывании' },
      { k: 'b', label: 'Дни недели (пусто=все☑)', kind: 'dow', tip: 'в какие дни срабатывать; если ни один не отмечен — все дни' },
      { k: 'c', label: 'Время', kind: 'time', tip: 'во сколько срабатывать (ЧЧ:ММ)' },
      { k: 'd', label: 'Импульс, мс', kind: 'num', tip: 'длительность импульса (50–255 мс; поле хранится в байте)', min: 50, max: 255, step: 1 },
      { k: 's1', label: 'Дата (пусто = повтор)', kind: 'text', tip: 'YYYY-MM-DD — одноразовое срабатывание в эту дату' },
      { k: 'e', label: 'Сохранять при сбросе', kind: 'checkbox', tip: 'Сохранять состояние при сбросе (перезагрузке платы) — запись в NVS' }
    ];
    case LG.DELAY_TIMER: return [
      { k: 'a', label: 'чч:мм:сс', kind: 'minsec', tip: 'задержка в часах, минутах и секундах (0–23:59:59)' },
      { k: 'b', label: 'Режим', kind: 'delaymode', tip: 'какой фронт задерживать' },
      { k: 'd', label: 'Инверсия', kind: 'chk', tip: 'инвертировать выход (0↔1)' }
    ];
    case LG.EVENT: return [
      { k: 'a', label: 'Событие', kind: 'eventtype', tip: 'какое состояние отслеживать; перезагрузка — только импульс, сработает через 2 мин после запуска' },
      { k: 'b', label: 'Выход', kind: 'eventmode', tip: 'факт наличия (1 пока состояние активно) или импульс по фронту; для перезагрузки — только импульс' },
      { k: 'd', label: 'Импульс, мс', kind: 'num', tip: 'длительность импульса (50–255 мс; поле хранится в байте)', min: 50, max: 255, step: 1 }
    ];
    case LG.GRAPH: return [
      { k: 'live-in', label: 'X, мВ', kind: 'live-in', tip: 'текущее значение на входе (обновляется при запущенной программе)' },
      { k: 'live-out', label: 'Y, мВ', kind: 'live-out', tip: 'текущий результат' },
      { k: 'a', label: 'Точек', kind: 'num', tip: 'число точек графика', min: 2, max: 6, step: 1 },
      { k: 'b', label: 'Линеаризация', kind: 'graphmode', tip: 'линейная (между точками) или ступенчатая (держать предыдущую)' },
      { k: 'c', label: 'Края', kind: 'graphedge', tip: 'за пределами точек: держать крайнее значение или продлевать по наклону' },
      { k: 's2', label: 'Точки', kind: 'graphpoints', tip: 'пары X,Y через «;»: x1,y1;x2,y2;… X должны идти по возрастанию; без привязки к 3300' }
    ];
    case LG.SCOPE: return [];   /* единицы и шкала — в самом блоке (подпись осей) */
    case LG.ANALYZER: return [];   /* шкала времени — в самом блоке */
    case LG.INDICATOR: return [{ k: 's1', label: '', kind: 'indicatorfmt' }];
    case LG.THERMO: return [
      { k: 'a', label: 'Пин 1-Wire', kind: 'owpin', tip: 'GPIO линии данных DS18B20/DS18S20; нужна внешняя подтяжка 4,7 кОм к 3,3 В' }
    ];
    default: return [];
  }
}

function edgeOptions(v) {
  return [[0, 'по фронту'], [1, 'по спаду'], [2, 'по любому']].map(function (e) {
    return '<option value="' + e[0] + '"' + (String(v) === String(e[0]) ? ' selected' : '') + '>' + e[1] + '</option>';
  }).join('');
}

function pinOptions(list, v) {
  return list.map(function (p) {
    var label = 'GPIO' + p + (p === 13 ? ' (LED)' : '');
    return '<option value="' + p + '"' + (Number(v) === p ? ' selected' : '') + '>' + label + '</option>';
  }).join('');
}

function paramControl(spec, val, block, idx, panel) {
  var v = (val === undefined || val === null) ? 0 : val, h = '';
  var tip = spec.tip || '';
  if (spec.min !== undefined && spec.max !== undefined) tip += ' (' + spec.min + '–' + spec.max + ')';
  if (spec.kind === 'pin-in' || spec.kind === 'pin-out') {
    var plist = spec.kind === 'pin-out' ? LG_OUT_PINS : LG_IN_PINS;
    h = '<select data-k="' + spec.k + '">' + pinOptions(plist, v);
    if (spec.kind === 'pin-out') {
      /* «Виртуальный» выход: GPIO не занимается, блок работает как
       * преобразователь/промежуточное звено цепочки. */
      h += '<option value="' + LG_VIRTUAL_PIN + '"' + (Number(v) === LG_VIRTUAL_PIN ? ' selected' : '') + '>Виртуальный</option>';
    }
    h += '</select>';
  } else if (spec.kind === 'owpin') {
    h = '<select data-k="' + spec.k + '" title="' + tip + '">' + pinOptions(LG_OW_PINS, v) + '</select>';
  } else if (spec.kind === 'adc-pin') {
    h = '<select data-k="' + spec.k + '">' + pinOptions(LG_ADC_PINS, v) + '</select>';
  } else if (spec.kind === 'dac-pin') {
    /* «Виртуальный» — без физического ЦАП: блок только считает напряжение для
     * схемы (заглушка, когда ЦАП не нужен или его нет). */
    h = '<select data-k="' + spec.k + '">' + pinOptions(LG_DAC_PINS, v) +
        '<option value="' + LG_VIRTUAL_PIN + '"' + (Number(v) === LG_VIRTUAL_PIN ? ' selected' : '') + '>Виртуальный</option></select>';
  } else if (spec.kind === 'coeff') {
    var rb = Number(block && block.b) || 0, rc = Number(block && block.c) || 0;
    var k = (rb > 0 && rc > 0) ? ((rb + rc) / rc) : 0;
    h = '<span class="coeff">' + (k ? k.toFixed(3) : '—') + '</span>';
  } else if (spec.kind === 'live-in') {
    var mv = blockInMv(idx);
    h = '<span class="coeff" data-live="in" data-bi="' + idx + '">' + (mv === null ? '—' : mv + ' мВ') + '</span>';
  } else if (spec.kind === 'live-adc') {
    var m2 = (L.mv && L.mv[idx]) ? (L.mv[idx][0] || 0) : 0;
    h = '<span class="coeff" data-live="adc" data-bi="' + idx + '">' + m2 + ' мВ</span>';
  } else if (spec.kind === 'live-out') {
    var m3 = (L.mv && L.mv[idx]) ? (L.mv[idx][0] || 0) : 0;
    h = '<span class="coeff" data-live="adc" data-bi="' + idx + '">' + m3 + ' мВ</span>';
  } else if (spec.kind === 'live-count') {
    var mc = (L.mv && L.mv[idx]) ? (L.mv[idx][0] || 0) : 0;
    h = '<span class="coeff" data-live="count" data-bi="' + idx + '">' + mc + '</span>';
  } else if (spec.kind === 'num') {
    h = '<input type="number" data-k="' + spec.k + '" value="' + v + '" title="' + tip + '"' +
        (spec.min !== undefined ? ' min="' + spec.min + '"' : '') +
        (spec.max !== undefined ? ' max="' + spec.max + '"' : '') +
        (spec.step !== undefined ? ' step="' + spec.step + '"' : '') + '>';
  } else if (spec.kind === 'phone') {
    var pv = String(v || '');
    var pOk = (pv.trim() === '' && spec.allowEmpty) || phoneValid(pv);
    h = '<input type="text" data-k="' + spec.k + '" data-phone="' + (spec.allowEmpty ? '1' : '0') + '"' +
        (pOk ? '' : ' class="invalid"') +
        ' value="' + pv.replace(/&/g, '&amp;').replace(/"/g, '&quot;').replace(/</g, '&lt;') + '"' +
        ' title="' + (pOk ? tip : PHONE_HINT) + '" placeholder="+7 900 123-45-67" maxlength="24">';
  } else if (spec.kind === 'emailfrom') {
    h = '<input type="text" data-k="' + spec.k + '" value="' + esc(v || '') + '" title="' + tip + '" placeholder="user@mail.ru" maxlength="31">';
  } else if (spec.kind === 'tgcmdtext') {
    h = '<input type="text" data-k="' + spec.k + '" value="' + esc(v || '') + '" title="' + tip + '" placeholder="например: ВОРОТА" maxlength="31">';  } else if (spec.kind === 'text') {
    var smsBad = spec.smsAscii && smsAsciiBad(v);
    h = '<input type="text" data-k="' + spec.k + '"' + (spec.smsAscii ? ' data-sms-ascii="1"' : '') +
        (smsBad ? ' class="invalid"' : '') + ' value="' + esc(v || '') + '" title="' +
        (smsBad ? 'Только латиница/ASCII: кириллица в SMS запрещена. ' : '') + tip + '">';
  } else if (spec.kind === 'dtmf') {
    h = '<input type="text" data-k="' + spec.k + '" data-dtmf="1" value="' + (v || '') + '" title="' + tip + '" placeholder="0-9 * #" maxlength="31">';
  } else if (spec.kind === 'live-dtmf') {
    h = '<span class="coeff" data-live="dtmf" data-bi="' + idx + '">' + ((typeof L !== 'undefined' && L.dtmf) ? L.dtmf : '—') + '</span>';
  } else if (spec.kind === 'bool') {
    h = '<select data-k="' + spec.k + '"><option value="0"' + (v ? '' : ' selected') + '>нет</option>' +
        '<option value="1"' + (v ? ' selected' : '') + '>да</option></select>';
  } else if (spec.kind === 'heatcool') {
    h = '<select data-k="' + spec.k + '"><option value="0"' + (v === 1 ? '' : ' selected') + '>нагрев</option>' +
        '<option value="1"' + (v === 1 ? ' selected' : '') + '>охлаждение</option></select>';
  } else if (spec.kind === 'checkbox') {
    h = '<input type="checkbox" data-k="' + spec.k + '" title="' + tip + '"' + (v ? ' checked' : '') + '>';
  } else if (spec.kind === 'pull') {
    h = '<select data-k="' + spec.k + '">' +
        '<option value="0"' + (v === 0 ? ' selected' : '') + '>нет</option>' +
        '<option value="1"' + (v === 1 ? ' selected' : '') + '>вверх</option>' +
        '<option value="2"' + (v === 2 ? ' selected' : '') + '>вниз</option></select>';
  } else if (spec.kind === 'edge') {
    h = '<select data-k="' + spec.k + '">' + edgeOptions(v) + '</select>';
  } else if (spec.kind === 'genmode') {
    var mode = v & 1, ed = (v >> 1) & 3;
    h = '<select data-k="d"><option value="' + ed * 2 + '"' + (mode === 0 ? ' selected' : '') + '>непрерывно</option>' +
        '<option value="' + (1 + ed * 2) + '"' + (mode === 1 ? ' selected' : '') + '>пачка</option></select> ' +
        '<select data-k="de">' + edgeOptions(ed) + '</select>';
  } else if (spec.kind === 'seqmode') {
    var loop = v & 1, togg = (v >> 1) & 1;
    h = '<select data-k="cl"><option value="0"' + (loop === 0 ? ' selected' : '') + '>цикл вперёд</option>' +
        '<option value="1"' + (loop === 1 ? ' selected' : '') + '>вперёд-назад</option></select> ' +
        '<select data-k="ct"><option value="0"' + (togg === 0 ? ' selected' : '') + '>пока 1</option>' +
        '<option value="2"' + (togg === 1 ? ' selected' : '') + '>по фронту (toggle)</option></select>';
  } else if (spec.kind === 'remote') {
    h = '<select data-k="' + spec.k + '"><option value="0"' + (v === 0 ? ' selected' : '') + '>открыть</option>' +
        '<option value="1"' + (v === 1 ? ' selected' : '') + '>закрыть</option>' +
        '<option value="2"' + (v === 2 ? ' selected' : '') + '>стоп</option></select>';
  } else if (spec.kind === 'remote_tg') {
    h = '<select data-k="' + spec.k + '"><option value="0"' + (v === 0 ? ' selected' : '') + '>открыть</option>' +
        '<option value="1"' + (v === 1 ? ' selected' : '') + '>закрыть</option>' +
        '<option value="2"' + (v === 2 ? ' selected' : '') + '>стоп</option>' +
        '<option value="3"' + (v === 3 ? ' selected' : '') + '>свой текст</option></select>';  } else if (spec.kind === 'remact') {
    h = '<select data-k="' + spec.k + '"><option value="0"' + (v === 0 ? ' selected' : '') + '>включить</option>' +
        '<option value="1"' + (v === 1 ? ' selected' : '') + '>отключить</option>' +
        '<option value="2"' + (v === 2 ? ' selected' : '') + '>переключить</option>' +
        '<option value="3"' + (v === 3 ? ' selected' : '') + '>импульс</option></select>';
  } else if (spec.kind === 'callact') {
    h = '<select data-k="' + spec.k + '"><option value="0"' + (v === 0 ? ' selected' : '') + '>отбить</option>' +
        '<option value="1"' + (v === 1 ? ' selected' : '') + '>принять</option></select>';
  } else if (spec.kind === 'swsel') {
    h = '<select data-k="' + spec.k + '"><option value="0"' + (v === 1 ? '' : ' selected') + '>большее</option>' +
        '<option value="1"' + (v === 1 ? ' selected' : '') + '>меньшее</option></select>';
  } else if (spec.kind === 'mathop') {    h = '<select data-k="' + spec.k + '">' +
        '<option value="0"' + (v === 0 ? ' selected' : '') + '>сумма (+)</option>' +
        '<option value="1"' + (v === 1 ? ' selected' : '') + '>вычитание (−)</option>' +
        '<option value="2"' + (v === 2 ? ' selected' : '') + '>умножение (×)</option>' +
        '<option value="3"' + (v === 3 ? ' selected' : '') + '>деление (÷)</option></select>';
  } else if (spec.kind === 'delaymode') {
    h = '<select data-k="' + spec.k + '">' +
        '<option value="1"' + (v === 1 ? ' selected' : '') + '>включение</option>' +
        '<option value="2"' + (v === 2 ? ' selected' : '') + '>отключение</option>' +
        '<option value="0"' + (v === 0 ? ' selected' : '') + '>оба фронта</option></select>';
  } else if (spec.kind === 'calact') {
    /* Только импульс (2) и переключить (3): «включить/отключить» убраны,
     * старые схемы с 0/1 мигрируются в импульс при загрузке. */
    h = '<select data-k="' + spec.k + '">' +
        '<option value="2"' + (v === 2 ? ' selected' : '') + '>Импульс</option>' +
        '<option value="3"' + (v === 3 ? ' selected' : '') + '>Переключить</option></select>';
  } else if (spec.kind === 'time') {
    var mins = Number(v) || 0;
    var hh = ('0' + Math.floor(mins / 60)).slice(-2);
    var mm = ('0' + (mins % 60)).slice(-2);
    h = '<input type="time" data-k="' + spec.k + '" value="' + hh + ':' + mm + '">';
  } else if (spec.kind === 'dow') {
    return '<div class="dow-full"><div class="dow-head" title="' + (spec.tip || '') + '">' + spec.label + '</div>' +
      '<div class="dow-row">' + ['Пн', 'Вт', 'Ср', 'Чт', 'Пт', 'Сб', 'Вс'].map(function (dn, i) {
        return '<label class="dow"><input type="checkbox" data-k="' + spec.k + '" data-dowbit="' + i + '"' + (((Number(v) || 0) >> i) & 1 ? ' checked' : '') + '><span>' + dn + '</span></label>';
      }).join('') + '</div></div>';
  } else if (spec.kind === 'minsec') {
    var secs = Number(v) || 0;
    var hh = Math.floor(secs / 3600), mm = Math.floor((secs % 3600) / 60), ss = secs % 60;
    var pp = function (n) { return ('0' + n).slice(-2); };
    h = '<input type="text" data-k="' + spec.k + '" data-minsec="1" value="' + pp(hh) + ':' + pp(mm) + ':' + pp(ss) + '" maxlength="8" inputmode="numeric" style="width:74px">';
  } else if (spec.kind === 'eventtype') {
    var EV = ['Питание от USB', 'Заряд АКБ', 'Время не установлено',
      'Время не синхронизировано', 'Перезагрузка', 'WiFi соединение', 'Батарея ниже 3В',
      'Модем питание', 'GPRS подключен', 'SIM готова', 'SIM зарегистрирована'];
    h = '<select data-k="' + spec.k + '">';
    for (var i = 0; i < EV.length; i++) {
      h += '<option value="' + i + '"' + (Number(v) === i ? ' selected' : '') + '>' + EV[i] + '</option>';
    }
    h += '</select>';
  } else if (spec.kind === 'eventmode') {
    if (Number(block.a) === 4) {
      h = '<select data-k="' + spec.k + '">' +
          '<option value="0" disabled>факт наличия</option>' +
          '<option value="1" selected>импульс</option></select>';
    } else {
      h = '<select data-k="' + spec.k + '">' +
          '<option value="0"' + (v === 0 ? ' selected' : '') + '>факт наличия</option>' +
          '<option value="1"' + (v === 1 ? ' selected' : '') + '>импульс</option></select>';
    }
  } else if (spec.kind === 'graphmode') {
    h = '<select data-k="' + spec.k + '">' +
        '<option value="0"' + (v === 0 ? ' selected' : '') + '>линейная</option>' +
        '<option value="1"' + (v === 1 ? ' selected' : '') + '>ступенчатая</option></select>';
  } else if (spec.kind === 'graphedge') {
    h = '<select data-k="' + spec.k + '">' +
        '<option value="1"' + (v === 1 ? ' selected' : '') + '>продлевать</option>' +
        '<option value="0"' + (v === 0 ? ' selected' : '') + '>держать край</option></select>';
  } else if (spec.kind === 'graphpoints') {
    h = '<input type="text" data-k="' + spec.k + '" value="' + (v || '') + '" title="' + tip + '" style="width:100%">';
  } else if (spec.kind === 'textadd') {
    var sms = block && block.type === LG.SMS_OUT;
    var TU = sms ? ['mV', 'V', 'mA', 'A', '%', 'C']
                 : ['мВ', 'В', 'мА', 'А', '%', '°C'];
    var tu = textUnitIndex(block);
    var uopts = '';
    for (var uj = 0; uj < TU.length; uj++) {
      uopts += '<option value="' + (uj + 8) + '"' + (tu === uj ? ' selected' : '') + '>' + TU[uj] + '</option>';
    }
    var tfmt = textFormatIndex(block);
    var fopts = '';
    for (var fj = 0; fj < IND_FORMATS.length; fj++) {
      fopts += '<option value="' + fj + '"' + (tfmt === fj ? ' selected' : '') + '>' + IND_FORMATS[fj].f + '</option>';
    }
    var tdTip = sms
      ? 'Добавлять к тексту значение дискретного входа. Для SMS только латиница/ASCII: поля справа — свои тексты для 1 и 0 (по умолчанию Yes и No). Если включены оба входа, сначала дискретное, затем аналоговое.'
      : 'Добавлять к тексту значение дискретного входа. В полях справа задаются свои тексты для 1 и 0 (по умолчанию ДА и НЕТ). Если включены оба входа, сначала дискретное, затем аналоговое.';
    var taTip = sms
      ? 'Добавлять к тексту значение аналогового входа по выбранному формату и единице. Например «: 20,5 mV». Для SMS все подписи только латиницей/ASCII. Если включены оба входа, сначала дискретное, затем аналоговое.'
      : 'Добавлять к тексту значение аналогового входа по выбранному формату и единице. Например «: 20,5 мВ». Если включены оба входа, сначала дискретное, затем аналоговое.';
    var tfmtTip = 'Формат аналогового значения: ####, ###.#, ##.## или #.###. Задаёт число знаков после запятой и неявный делитель 1/10/100/1000; ведущие нули не выводятся.';
    var tunitTip = sms
      ? 'Единица аналогового значения для SMS (только латиница/ASCII): mV, V, mA, A, %, C. Это только обозначение — пересчёт задаёт формат.'
      : 'Единица аналогового значения: мВ, В, мА, А, %, °C. Это только обозначение — пересчёт задаёт формат.';
    var taddTitle = tdTip + ' ' + taTip;
    var tprev = textAddPreviewAt(idx);
    var tda = (block && block.s3) ? block.s3 : (sms ? 'Yes' : 'ДА');
    var tnet = (block && block.s4) ? block.s4 : (sms ? 'No' : 'НЕТ');
    h = '<div class="tp-add' + (panel ? ' tp-add-inline' : '') + '">' +
        '<div class="tp-add-head"><span class="lbl" title="' + taddTitle + '">добавить</span>' +
        '<input type="text" class="tp-add-preview" data-live="textadd" data-bi="' + idx + '" readonly tabindex="-1" value="' +
        esc(tprev) + '" title="Что будет добавлено к тексту (обновляется онлайн): ' + esc(tprev || 'ничего') + '"></div>' +
        '<div class="tp-opt"><label title="' + tdTip + '"><input type="checkbox" data-k="a" aria-label="Дискретный вход"' +
        ((block && block.a) ? ' checked' : '') + '></label>' +
        '<input type="text" class="tp-disc-val' + (sms && smsAsciiBad(tda) ? ' invalid' : '') +
        '" data-k="s3"' + (sms ? ' data-sms-ascii="1"' : '') + ' value="' + esc(tda) + '" maxlength="11" aria-label="Текст при 1" title="' +
        (sms ? 'Только латиница/ASCII. ' : '') + 'Свой текст для добавления при дискретном входе = 1. По умолчанию: ' + (sms ? 'Yes' : 'ДА') + '">' +
        '<input type="text" class="tp-disc-val' + (sms && smsAsciiBad(tnet) ? ' invalid' : '') +
        '" data-k="s4"' + (sms ? ' data-sms-ascii="1"' : '') + ' value="' + esc(tnet) + '" maxlength="11" aria-label="Текст при 0" title="' +
        (sms ? 'Только латиница/ASCII. ' : '') + 'Свой текст для добавления при дискретном входе = 0. По умолчанию: ' + (sms ? 'No' : 'НЕТ') + '"></div>' +
        '<div class="tp-opt"><label title="' + taTip + '"><input type="checkbox" data-k="c" aria-label="Аналоговый вход"' +
        ((block && block.c) ? ' checked' : '') + '></label>' +
        '<select class="tp-fmt-sel" data-k="e" title="' + tfmtTip + '">' + fopts + '</select>' +
        '<select class="tp-unit-sel" data-k="d" title="' + tunitTip + '">' + uopts + '</select></div>' +
        '</div>';
  } else if (spec.kind === 'scopeunit') {
    var SU = ['мВ', 'В', 'А', '%', '°C'];
    h = '<select data-k="' + spec.k + '">';
    for (var ui = 0; ui < SU.length; ui++) {
      h += '<option value="' + ui + '"' + (Number(v) === ui ? ' selected' : '') + '>' + SU[ui] + '</option>';
    }
    h += '</select>';
  } else if (spec.kind === 'indicatorfmt') {
    var indDef = indicatorFormatDef(block);
    h = '<div class="ind-fmt"><select data-k="s1" title="Формат индикатора: #### — 4 целых; ###.# — 3 целых и 1 знак после запятой; ##.## — 2 и 2; #.### — 1 и 3. Всего не более 4 цифр; ведущие нули не показываются.">';
    for (var fi = 0; fi < IND_FORMATS.length; fi++) {
      h += '<option value="' + IND_FORMATS[fi].f + '"' +
        (IND_FORMATS[fi].f === indDef.f ? ' selected' : '') + '>' + IND_FORMATS[fi].f + '</option>';
    }
    var indU = Math.round(Number(block && block.d));
    if (!(indU >= 0) || indU >= IND_UNIT_OPTIONS.length) indU = 0;
    h += '</select><select data-k="d" title="Единица измерения — только обозначение на табло; пересчёт задаёт формат">';
    for (var ui2 = 0; ui2 < IND_UNIT_OPTIONS.length; ui2++) {
      h += '<option value="' + ui2 + '"' + (ui2 === indU ? ' selected' : '') + '>' + IND_UNIT_OPTIONS[ui2] + '</option>';
    }
    h += '</select></div>';
  } else if (spec.kind === 'scopescale') {
    var SC = [50, 100, 200, 500, 1000, 3300];
    h = '<select data-k="' + spec.k + '">';
    for (var si = 0; si < SC.length; si++) {
      h += '<option value="' + SC[si] + '"' + (Number(v) === SC[si] ? ' selected' : '') + '>' + SC[si] + '</option>';
    }
    h += '</select>';
  }
  if (spec.kind === 'textadd' || spec.kind === 'indicatorfmt') return h;
  return '<label class="lbl" title="' + tip + '">' + spec.label + '</label>' + h;
}

/* ------------------------------------------------------------ математика холста */
function logicInCount(b) {
  if (b.type === LG.AND || b.type === LG.OR || b.type === LG.XOR ||
      b.type === LG.NAND || b.type === LG.NOR) {
    var n = b.a || 2;
    if (n < 2) n = 2;
    if (n > 8) n = 8;
    return n;
  }
  return LG_IN[b.type] || 0;
}

/* Число выходов блока. У счётчика при N ≤ 10 их N (порт i — достигнут
 * счёт i+1), при N > 10 остаётся один выход достижения N. */
function logicOutCount(b) {
  if (!b) return 0;
  if (b.type === LG.COUNTER) {
    var n = Number(b.a) || 1;
    return (n >= 1 && n <= LG_COUNTER_OUT_MAX) ? (n + 1) : 2;
  }
  return LG_OUT[b.type] || 0;
}

/* true, если новое число портов оставит существующие связи на несуществующих
 * входах/выходах. Для счётчика смена режима N≤10 ↔ N>10 меняет смысл
 * единственного/последнего выхода, поэтому при наличии любых связей запрещена. */
function logicChangeBlocked(idx, next) {
  var cur = L.blocks[idx];
  if (!cur || !next) return false;
  var oldIn = logicInCount(cur), newIn = logicInCount(next);
  var oldOut = logicOutCount(cur), newOut = logicOutCount(next);
  if (newIn < oldIn) {
    for (var i = 0; i < L.wires.length; i++) {
      if (L.wires[i].to === idx && L.wires[i].toPort >= newIn) return true;
    }
  }
  if (cur.type === LG.COUNTER) {
    var oldSmall = cur.a >= 1 && cur.a <= LG_COUNTER_OUT_MAX;
    var newSmall = next.a >= 1 && next.a <= LG_COUNTER_OUT_MAX;
    if (oldSmall !== newSmall) {
      for (var j = 0; j < L.wires.length; j++) {
        if (L.wires[j].from === idx && L.wires[j].fromPort >= 1) return true;
      }
    }
  }
  if (newOut < oldOut) {
    for (var w = 0; w < L.wires.length; w++) {
      if (L.wires[w].from === idx && L.wires[w].fromPort >= newOut) return true;
    }
  }
  return false;
}

/* Тип сигнала определяет цвет портов и линий:
 *   цифровой: точка/линия синие (lvl0), при активности красные (lvl1) + пульсация;
 *   аналоговый: точка/линия зелёные (0 мВ), при >0 мВ фиолетовые (analog.lvl1).
 * isAnalogSrc = источники, чей выход несёт мВ (число); isAnalogSink = приёмники мВ.
 * ВАЖНО: при добавлении нового блока обязательно вноси его сюда, иначе его
 * линии будут окрашены неверно (как цифровые/аналоговые по умолчанию). */
function isAnalogSrc(type) {
  return type === LG.ADC_IN || type === LG.ANALOG_CONST || type === LG.ANALOG_MATH || type === LG.CONST_DEC || type === LG.GRAPH || type === LG.LPF ||
         type === LG.ANALOG_OUT || type === LG.DAC8 || type === LG.ANALOG_RAW ||
         type === LG.SWITCH || type === LG.SWITCH_D;   /* у ЦАП выход дублирует мВ */
}

function isAnalogSink(type) {
  return type === LG.COMP || type === LG.ANALOG_RAW || type === LG.ANALOG_MATH || type === LG.PID || type === LG.GRAPH || type === LG.SCOPE || type === LG.PID_A || type === LG.LPF ||
         type === LG.SWITCH || type === LG.INDICATOR;
}

/* Порт-ориентированный вариант: у «Коммутатора дискр.» входы A/B аналоговые,
 * а вход «выбор» (порт 2) — цифровой. */
function isAnalogSinkPort(type, port) {
  if (type === LG.SWITCH_D) return port !== 2;
  if (isTextMessageBlock(type)) return port === 2;
  return isAnalogSink(type);
}

/* Порт-ориентированный вариант: у Графика и ПИ аналогового смешанные выходы —
 * порт 0 = аналог, остальные — цифра. Для остальных тип одинаков для всех выходов. */
function isAnalogSrcPort(type, port) {
  if (type === LG.COUNTER) {
    return port === 0;   /* верхний выход — текущий счёт, мВ */
  }
  if (type === LG.THERMO) {
    return port <= 1;    /* два аналоговых выхода, третий — знак */
  }
  if (type === LG.GRAPH || type === LG.PID_A) {
    return port === 0;
  }
  return isAnalogSrc(type);
}

function outputPortTitle(type, port, block) {
  if (type === LG.PID || type === LG.PID_A) {
    return port === 0 ? (type === LG.PID_A ? 'выход, мВ (нагрев/охлаждение)' : 'нагрев/охлаждение (ШИМ)')
      : (port === 1 ? 'ошибка регулирования' : 'достигнут баланс');
  }
  if (type === LG.CALENDAR) {
    return port === 0 ? 'сигнал (импульс «Импульс, мс» / переключение)'
      : (port === 1 ? 'время не установлено' : 'время не синхронизировано более 72 часов');
  }
  if (type === LG.GRAPH) {
    return port === 0 ? 'Y, мВ' : 'ошибка (точки неверны)';
  }
  if (type === LG.CALL_IN) {
    return port === 0 ? 'звонок (импульс 500мс)' : 'код совпал (импульс 500мс)';
  }
  if (type === LG.SMS_IN) {
    return 'СМС пришла (импульс 500мс)';
  }
  if (type === LG.SMS_OUT) {
    return port === 0 ? 'СМС отправлена (импульс 500мс)'
      : (port === 1 ? 'ошибка (импульс 500мс)' : 'SIM зарегистрирована');
  }
  if (type === LG.TG_OUT || type === LG.EML_OUT) {
    return port === 0 ? 'отправлено (импульс 500мс)'
      : (port === 1 ? 'ошибка отправки (импульс 500мс)' : (type === LG.TG_OUT ? 'связь с ботом Telegram (1 — есть, 0 — нет)' : 'связь с почтовым сервером (1 — есть, 0 — нет)'));
  }
  if (type === LG.CALL_OUT) {
    return port === 0 ? 'вызов состоялся (импульс 500мс)'
      : (port === 1 ? 'ошибка вызова (импульс 500мс)'
      : (port === 2 ? 'вызов отклонен (импульс 500мс)' : 'SIM зарегистрирована'));
  }
  if (type === LG.SEQUENCER) {
    return 'шаг ' + (port + 1) + ' (импульс «Шаг, мс»)';
  }
  if (type === LG.ANALOG_OUT || type === LG.DAC8 || type === LG.ANALOG_RAW) {
    return 'выход, мВ (дубль выставленного напряжения)';
  }
  switch (type) {
    case LG.INPUT: return 'уровень';
    case LG.OUTPUT: return 'уровень (сквозная передача)';
    case LG.CONST: return 'уровень 0/1';
    case LG.AND: case LG.OR: case LG.XOR: case LG.NAND: case LG.NOR:
      return 'выход (уровень)';
    case LG.NOT: return 'выход (инверсия)';
    case LG.DELAY: case LG.DELAY_TIMER: return 'сигнал (задержанный)';
    case LG.SR: return 'состояние (защёлка)';
    case LG.THERMO: {
      if (port === 0) return 'температура, K ×10 (2732 = 273,2 K = 0 °C)';
      if (port === 1) return 'температура, °C ×10 по модулю (155 = 15,5 °C)';
      return 'знак температуры °C (1 — отрицательная)';
    }
    case LG.COUNTER: {
      if (port === 0) return 'текущее значение счёта, мВ';
      var cn = block ? (Number(block.a) || 1) : 1;
      return cn <= LG_COUNTER_OUT_MAX ? ('счёт достиг ' + port + ' из ' + cn) : 'счёт достигнут N';
    }
    case LG.GENERATOR: return 'сигнал (период «Период, мс», импульс «Импульс, мс»)';
    case LG.REMOTE: return 'сигнал (уровень или импульс «Импульс, мс»)';
    case LG.REMOTE_TG:
    case LG.REMOTE_EM:
      return port === 0 ? 'сигнал (уровень или импульс «Импульс, мс»)' :
        (type === LG.REMOTE_TG ? 'связь с Telegram-ботом (1 — есть, 0 — нет)' :
                                 'связь с IMAP-сервером (1 — есть, 0 — нет)');
    case LG.ADC_IN: return 'напряжение, мВ';
    case LG.COMP: return 'сигнал (по порогу)';
    case LG.ANALOG_CONST: return 'значение, мВ';
    case LG.ANALOG_MATH: return 'результат, мВ';
    case LG.SWITCH: case LG.SWITCH_D: return 'выход, мВ';
    case LG.CONST_DEC: return 'значение';
    case LG.LPF: return 'сигнал, мВ (сглаженный)';
    case LG.EVENT: return 'сигнал (уровень «факт наличия» или импульс «Импульс, мс»)';
    default: return 'выход ' + (port + 1);
  }
}

function inputPortTitle(type, port) {
  switch (type) {
    case LG.SR: return port === 0 ? 'set (установить)' : 'reset (сбросить)';
    case LG.COUNTER: return port === 0 ? 'счёт (импульсы)' : 'сброс';
    case LG.GENERATOR: return port === 0 ? 'вкл (гейт)' : 'старт пачки';
    case LG.INPUT: return 'вход (повторитель)';
    case LG.OUTPUT: return 'уровень';
    case LG.DELAY: case LG.DELAY_TIMER: return 'сигнал';
    case LG.NOT: return 'вход';
    case LG.SEQUENCER: return 'запуск';
    case LG.SMS_OUT: case LG.TG_OUT: case LG.EML_OUT:
      if (port === 0) return 'запуск отправки (фронт 0→1)';
      if (port === 1) return 'дискретный вход (0 → НЕТ, 1 → ДА)';
      return 'аналоговый вход, мВ (единицы для текста — в параметрах)';
    case LG.CALL_IN: return 'отбой (фронт 0→1)';
    case LG.CALL_OUT: return 'запуск набора (фронт 0→1)';
    case LG.COMP: case LG.GRAPH: case LG.LPF: case LG.PID: case LG.PID_A:
    case LG.ANALOG_OUT: case LG.ANALOG_RAW: return 'вход, мВ';
    case LG.SWITCH: return port === 0 ? 'A, мВ' : 'B, мВ';
    case LG.SWITCH_D: return port === 0 ? 'A, мВ' : (port === 1 ? 'B, мВ' : 'выбор (0 → A, 1 → B)');
    case LG.ANALOG_MATH: return port === 0 ? 'A, мВ' : 'B, мВ';
    case LG.DAC8: return 'бит ' + port;
    case LG.SCOPE: case LG.ANALYZER: return 'канал ' + (port + 1);
    case LG.INDICATOR: return 'вход, мВ';
    default: return 'вход ' + (port + 1);
  }
}

function blockInMv(i) {
  var w = null;
  for (var k = 0; k < L.wires.length; k++) {
    if (L.wires[k].to === i && L.wires[k].toPort === 0) { w = L.wires[k]; break; }
  }
  if (!w) return null;
  return (L.mv && L.mv[w.from]) ? (L.mv[w.from][w.fromPort] || 0) : 0;
}

/* Значение (мВ), приходящее на вход `port` блока `bi` с подключённой связи.
 * Нужно для подсветки аналоговых ВХОДНЫХ точек фиолетовым, когда сигнал > 0. */
function portInMv(bi, port) {
  for (var k = 0; k < L.wires.length; k++) {
    var w = L.wires[k];
    if (w.to === bi && w.toPort === port) {
      return (L.mv && L.mv[w.from]) ? (L.mv[w.from][w.fromPort] || 0) : 0;
    }
  }
  return 0;
}

/* Цифровое значение (0/1) на входе `port` блока `bi` (для анализатора). */
function portInDigital(bi, port) {
  for (var k = 0; k < L.wires.length; k++) {
    var w = L.wires[k];
    if (w.to === bi && w.toPort === port) {
      return (L.live && L.live[w.from] && L.live[w.from][w.fromPort]) ? 1 : 0;
    }
  }
  return 0;
}

function portY(i, isOut, index) {
  var b = L.blocks[i];
  var n = isOut ? logicOutCount(b) : logicInCount(b);
  if (!n) return 0;
  var hh = L.h[i] || 48;
  return hh * (index + 1) / (n + 1);
}

/* Минимальный радиус изгиба S-провода, px, и радиус петли разворота. */
var WIRE_R = 80;
var WIRE_LOOP_R = 30;

/* Петля разворота нужна для связей «назад» (вход левее выхода) с малым
 * перепадом по Y (< 2R): одиночная Безье с горизонтальными касательными
 * при ΔY≈0 вырождается в прямую (радиус разворота 0). Тогда строим петлю:
 * полукруг радиусом R у выхода, переход на уровне ±2R (Безье по
 * касательным) и полукруг радиусом R к входу — вход/выход перпендикулярны.
 * R задаётся полем в панели «Логика» и хранится в NVS платы. */
function wireIsLoop(x1, y1, x2, y2) {
  return x2 < x1 && Math.abs(y2 - y1) < 2 * WIRE_LOOP_R;
}

function wireLoopPath(x1, y1, x2, y2) {
  var R = WIRE_LOOP_R;
  var sign = y2 <= y1 ? -1 : 1;               /* петля вверх (по умолчанию) или вниз */
  var yA = y1 + sign * 2 * R, yB = y2 + sign * 2 * R;
  var sw = sign < 0 ? 0 : 1;                  /* направление полукругов */
  var d = Math.max(80, Math.abs(x2 - x1) * 0.5);
  return 'M' + x1 + ' ' + y1 +
    ' A' + R + ' ' + R + ' 0 0 ' + sw + ' ' + x1 + ' ' + yA +
    ' C ' + (x1 - d) + ' ' + yA + ', ' + (x2 + d) + ' ' + yB + ', ' + x2 + ' ' + yB +
    ' A' + R + ' ' + R + ' 0 0 ' + sw + ' ' + x2 + ' ' + y2;
}

/* Геометрия провода: у порта — прямой участок 1 px (касательная/перпендикуляр
 * к блоку задаётся самой кривой), затем изгиб Безье. dx (точки управления) —
 * как было до правок: от горизонтального расстояния между портами; ниже
 * 80 px радиус разворота не опускается. Масштаб S-образной не зависит от
 * перепада по Y: провод всегда выходит из блока перпендикулярно. */
function wireGeom(x1, y1, x2, y2) {
  var lead = Math.min(1, Math.abs(x2 - x1) / 2);
  var ax = x1 + lead, ay = y1;
  var bx = x2 - lead, by = y2;
  var dx = Math.max(80, Math.abs(x2 - x1) * 0.5);
  return { lead: lead, ax: ax, ay: ay, bx: bx, by: by, dx: dx };
}

function wirePath(x1, y1, x2, y2) {
  if (wireIsLoop(x1, y1, x2, y2)) return wireLoopPath(x1, y1, x2, y2);
  var g = wireGeom(x1, y1, x2, y2);
  var d = 'M' + x1 + ' ' + y1;
  if (g.lead > 0) d += ' L' + g.ax + ' ' + g.ay;
  d += ' C ' + (g.ax + g.dx) + ' ' + g.ay + ', ' + (g.bx - g.dx) + ' ' + g.by + ', ' + g.bx + ' ' + g.by;
  if (g.lead > 0) d += ' L' + x2 + ' ' + y2;
  return d;
}

/* Невидимая линия клика провода: та же траектория, но концы обрезаны у портов
 * (trim px), чтобы провод не перехватывал мышь у порта. Для петли разворота —
 * траектория петли (порты всё равно выше проводов, в слое блоков). */
function wireHitPath(x1, y1, x2, y2, trim) {
  if (wireIsLoop(x1, y1, x2, y2)) return wireLoopPath(x1, y1, x2, y2);
  var g = wireGeom(x1, y1, x2, y2);
  var t = Math.min(trim, g.lead);
  var sx = x1 + t, ex = x2 - t;
  var d = 'M' + sx + ' ' + y1;
  if (g.ax !== sx) d += ' L' + g.ax + ' ' + g.ay;
  d += ' C ' + (g.ax + g.dx) + ' ' + g.ay + ', ' + (g.bx - g.dx) + ' ' + g.by + ', ' + g.bx + ' ' + g.by;
  if (ex !== g.bx) d += ' L' + ex + ' ' + y2;
  return d;
}

/* Ближайшая точка на проводе (S-кривая или петля разворота) — выборка:
 * кнопка × удаления ставится в месте клика и едет за проводом при
 * перемещении блоков. */
function wireNearest(x1, y1, x2, y2, px, py) {
  var best = [x1, y1], bd = 1e18;
  function test(bx, by) {
    var d = (bx - px) * (bx - px) + (by - py) * (by - py);
    if (d < bd) {
      bd = d;
      best = [bx, by];
    }
  }
  var k;
  if (wireIsLoop(x1, y1, x2, y2)) {
    var R = WIRE_LOOP_R;
    var sign = y2 <= y1 ? -1 : 1;
    var yA = y1 + sign * 2 * R, yB = y2 + sign * 2 * R;
    var d = Math.max(80, Math.abs(x2 - x1) * 0.5);
    for (k = 0; k <= 12; k++) {
      var f = Math.PI * k / 12;
      test(x1 + R * Math.sin(f), (y1 + sign * R) - sign * R * Math.cos(f));
      test(x2 - R * Math.sin(f), (y2 + sign * R) + sign * R * Math.cos(f));
    }
    for (k = 0; k <= 36; k++) {
      var t2 = k / 36, u2 = 1 - t2;
      test(u2 * u2 * u2 * x1 + 3 * u2 * u2 * t2 * (x1 - d) + 3 * u2 * t2 * t2 * (x2 + d) + t2 * t2 * t2 * x2,
           u2 * u2 * u2 * yA + 3 * u2 * u2 * t2 * yA + 3 * u2 * t2 * t2 * yB + t2 * t2 * t2 * yB);
    }
    return best;
  }
  var g = wireGeom(x1, y1, x2, y2);
  for (k = 0; k <= 8; k++) {
    test(x1 + (g.ax - x1) * k / 8, y1);
    test(g.bx + (x2 - g.bx) * k / 8, y2);
  }
  for (k = 0; k <= 48; k++) {
    var t = k / 48, u = 1 - t;
    test(u * u * u * g.ax + 3 * u * u * t * (g.ax + g.dx) + 3 * u * t * t * (g.bx - g.dx) + t * t * t * g.bx,
         u * u * u * g.ay + 3 * u * u * t * g.ay + 3 * u * t * t * g.by + t * t * t * g.by);
  }
  return best;
}

function graphParse(s) {
  var out = [];
  if (s) {
    s.split(';').forEach(function (pair) {
      var m = pair.split(',');
      if (m.length === 2) out.push({ x: Math.round(Number(m[0])) || 0, y: Math.round(Number(m[1])) || 0 });
    });
  }
  return out;
}

function graphSerial(pts) {
  return pts.map(function (p) { return p.x + ',' + p.y; }).join(';');
}

/* Ширина блока: осциллограф крупнее обычных блоков (карточка). Используется
 * в расчётах позиций портов и путей, чтобы провода подходили к реальному краю. */
function isBinBlock(type) {
  return type === LG.AND || type === LG.OR || type === LG.NOT ||
         type === LG.XOR || type === LG.NAND || type === LG.NOR;
}

function blockW(type) {
  if (type === LG.SCOPE || type === LG.ANALYZER) return 280;
  if (isBinBlock(type)) return 84;   /* карточки бинарной логики вдвое уже */
  return LG_W;
}

function renderBlocks() {
  var cont = $('logicBlocks');
  if (!cont) return;
  cont.innerHTML = '';
  for (var i = 0; i < L.blocks.length; i++) {
    var b = L.blocks[i];
    var el = document.createElement('div');
    el.className = 'lg-block' + (L.selected === i ? ' sel' : '') + ((b.type === LG.SCOPE || b.type === LG.ANALYZER) ? ' scope' : '') + (isBinBlock(b.type) ? ' bin' : '');
    el.style.left = b.x + 'px';
    el.style.top = b.y + 'px';
    el.dataset.i = i;
    var specs = logicParams(b);
    var params = '';
    if (b.type === LG.GRAPH) {
      /* На холсте точки — это поля X/Y, по строке на точку (блок растёт по высоте). */
      var pts = graphParse(b.s2);
      var n = Math.max(2, Math.min(6, Number(b.a) || 2));
      for (var s = 0; s < specs.length; s++) {
        if (specs[s].kind === 'graphpoints') continue;
        params += '<div class="lp">' + paramControl(specs[s], b[specs[s].k], b, i) + '</div>';
      }
      for (var r = 0; r < n; r++) {
        var p = pts[r] || { x: 0, y: 0 };
        params += '<div class="gp-row"><span class="gpi">' + (r + 1) + '</span>' +
                  '<input type="number" class="gp-x" data-bi="' + i + '" data-gp="' + r + '" value="' + p.x + '" title="X' + (r + 1) + ', мВ" placeholder="X">' +
                  '<input type="number" class="gp-y" data-bi="' + i + '" data-gp="' + r + '" value="' + p.y + '" title="Y' + (r + 1) + ', мВ" placeholder="Y"></div>';
      }
    } else {
      for (var s = 0; s < specs.length; s++) {
        if (specs[s].panelOnly) continue;   /* параметры, относящиеся только к панели, на холсте не показываем */
        params += '<div class="lp">' + paramControl(specs[s], b[specs[s].k], b, i) + '</div>';
      }
    }
    var scopeChart = '';
    var indicatorView = '';
    if (b.type === LG.INDICATOR) {
      indicatorView = '<div class="ind-display" data-ind-display="' + i + '" title="Показание аналогового входа"><span class="ind-val">' +
        esc(indicatorText(b, portInMv(i, 0))) + '</span><span class="ind-unit">' + esc(indicatorUnit(b)) + '</span></div>';
    }
    if (b.type === LG.SCOPE) {
      var bd = scopeParseBounds(b.s2);
      var sch1 = scopeChannel(b, 0), sch2 = scopeChannel(b, 1);
      var fmtSel = function (ch, val) {
        var o = '';
        for (var fi = 0; fi < IND_FORMATS.length; fi++) {
          o += '<option value="' + fi + '"' + (Number(val) === fi ? ' selected' : '') + '>' + IND_FORMATS[fi].f + '</option>';
        }
        return '<select data-scope-fmt="' + ch + '" data-bi="' + i + '" title="Формат входа ' + (ch + 1) + ': число знаков и неявный делитель 1/10/100/1000">' + o + '</select>';
      };
      var unitSel = function (ch, val) {
        var o = '';
        for (var ui = 0; ui < IND_UNITS.length; ui++) {
          o += '<option value="' + ui + '"' + (Number(val) === ui ? ' selected' : '') + '>' + IND_UNITS[ui] + '</option>';
        }
        return '<select data-scope-unit="' + ch + '" data-bi="' + i + '" title="Единица измерения входа ' + (ch + 1) + ' — только подпись, без пересчёта">' + o + '</select>';
      };
      var boundSel = function (idx, ch) {
        var c = ch === 0 ? sch1 : sch2;
        return '<input type="number" data-scope-bound="' + idx + '" data-bi="' + i + '" value="' + scopeInputValue(bd[idx], c) +
          '" step="any" title="' + (idx < 2 ? 'верхняя' : 'нижняя') + ' отметка входа ' + (ch + 1) + ' (' + IND_FORMATS[c.fmt].f + ', ' + IND_UNITS[c.unit] + ')">';
      };
      var timeSel = '<select data-scope-time data-bi="' + i + '" title="Шкала времени (секунд на деление)">' +
        timeScaleOptions(b.c) +
        '</select>';
      var scopeStop = '<label class="anl-freeze" title="Остановить развертку (заморозить график для рассмотрения)"><input type="checkbox" data-anl-freeze data-bi="' + i + '"' + (b.d ? ' checked' : '') + '> стоп</label>';
      scopeChart =
        '<div class="scope-units"><span class="sb-lbl">верх</span>' + boundSel(0, 0) + fmtSel(0, sch1.fmt) + boundSel(1, 1) + fmtSel(1, sch2.fmt) + '</div>' +
        '<div class="scope-units"><span class="sb-lbl">низ</span>' + boundSel(2, 0) + unitSel(0, sch1.unit) + boundSel(3, 1) + unitSel(1, sch2.unit) + '</div>' +
        '<canvas class="scope-chart" data-scope="' + i + '" height="150"></canvas>' +
        '<div class="scope-bottom">' +
          '<span class="sb-units">' + timeSel + '</span>' +
          scopeStop +
        '</div>';
    } else if (b.type === LG.ANALYZER) {
      var anlTimeSel = '<select data-scope-time data-bi="' + i + '" title="Шкала времени (секунд на деление)">' +
        timeScaleOptions(b.c) +
        '</select>';
      var anlFreeze = '<label class="anl-freeze" title="Остановить развертку (заморозить график для рассмотрения)"><input type="checkbox" data-anl-freeze data-bi="' + i + '"' + (b.d ? ' checked' : '') + '> стоп</label>';
      scopeChart =
        '<canvas class="analyzer-chart" data-anl="' + i + '" height="174"></canvas>' +
        '<div class="scope-bottom">' +
          '<span class="sb-units">' + anlTimeSel + '</span>' +
          anlFreeze +
        '</div>';
    }
    el.innerHTML =
      '<div class="head"><span class="tname">' + logicNameHtml(b.type) + '</span>' +
      '<input class="lg-name" data-bi="' + i + '" value="' + esc(b.name || '') + '" placeholder="№' + i + '" title="Имя блока (необязательно)">' +
      '<span class="del" data-del="' + i + '" title="Удалить блок и его связи">✕</span></div>' +
      indicatorView + '<div class="lg-params">' + (params || '') + '</div>' + scopeChart;
    cont.appendChild(el);
  }
  /* сначала измеряем, затем добавляем порты */
  for (var j = 0; j < L.blocks.length; j++) {
    var card = cont.querySelector('.lg-block[data-i="' + j + '"]');
    if (!card) continue;
    L.h[j] = card.offsetHeight;
    var bb = L.blocks[j];
    var nin = logicInCount(bb), nout = logicOutCount(bb);
    /* увеличиваем карточку, чтобы N портов помещались без наложения */
    var need = Math.max(nin, nout) * 22 + 28;
    if (L.h[j] < need) {
      card.style.minHeight = need + 'px';
      L.h[j] = need;
    }
    for (var p = 0; p < nin; p++) {
      var ip = document.createElement('span');
      var ipA = isAnalogSinkPort(bb.type, p);
      var ipOn = ipA && portInMv(j, p) > 0;
      ip.className = 'lg-port in' + (ipA ? ' analog' : '') + (ipOn ? ' lvl1' : '');
      ip.style.top = (portY(j, false, p) - 7) + 'px';
      ip.dataset.in = j; ip.dataset.ip = p; ip.title = inputPortTitle(bb.type, p);
      card.appendChild(ip);
      /* Для осциллографа/анализатора — номер канала чуть выше точки входа (цвет канала). */
      if (bb.type === LG.SCOPE || bb.type === LG.ANALYZER) {
        var num = document.createElement('span');
        num.className = 'scope-chnum';
        num.style.color = anlColor(p);
        num.style.top = (portY(j, false, p) - 22) + 'px';
        num.textContent = String(p + 1);
        card.appendChild(num);
      }
    }
    for (var p = 0; p < nout; p++) {
      var op = document.createElement('span');
      var opA = isAnalogSrcPort(bb.type, p);
      if (opA) {
        var opOn = L.mv && L.mv[j] ? (L.mv[j][p] > 0) : false;
        op.className = 'lg-port out analog' + (opOn ? ' lvl1' : '');
      } else {
        var opLvl = L.live && L.live[j] ? L.live[j][p] : 0;
        op.className = 'lg-port out' + (opLvl ? ' lvl1' : ' lvl0');
      }
      op.style.top = (portY(j, true, p) - 7) + 'px';
      op.dataset.out = j; op.dataset.op = p; op.title = outputPortTitle(bb.type, p, bb);
      card.appendChild(op);
    }
  }
}

function renderWires() {
  var svg = $('logicSvg');
  if (!svg) return;
  var h = '';
  for (var i = 0; i < L.wires.length; i++) {
    var w = L.wires[i];
    var from = L.blocks[w.from], to = L.blocks[w.to];
    if (!from || !to) continue;
    var x1 = from.x + blockW(from.type), y1 = from.y + portY(w.from, true, w.fromPort);
    var x2 = to.x, y2 = to.y + portY(w.to, false, w.toPort);
    var srcAnalog = isAnalogSrcPort(L.blocks[w.from].type, w.fromPort);
    var on = srcAnalog
      ? ((L.mv && L.mv[w.from] && L.mv[w.from][w.fromPort]) > 0)
      : (L.live && L.live[w.from] && L.live[w.from][w.fromPort]);
    var d = wirePath(x1, y1, x2, y2);
    var dh = wireHitPath(x1, y1, x2, y2, 16);
    h += '<path class="wire-hit" data-wi="' + i + '" d="' + dh + '"/>';
    h += '<path class="wire' + (srcAnalog ? ' analog' : '') + (on ? ' on' : '') + (L.wireSel === i ? ' sel' : '') + '" d="' + d + '"/>';
    if (L.wireSel === i) {
      /* × удаления — в месте клика по проводу; при перемещении блоков точка
       * прижимается к ближайшей точке кривой, чтобы не улетала с провода. */
      var mx = Math.round((x1 + x2) / 2), my = Math.round((y1 + y2) / 2);
      if (L.wireSelXY) {
        var np = wireNearest(x1, y1, x2, y2, L.wireSelXY.x, L.wireSelXY.y);
        mx = Math.round(np[0]);
        my = Math.round(np[1]);
      }
      h += '<g class="lg-x" data-delw="' + i + '" title="разорвать связь"><circle cx="' + mx + '" cy="' + my + '" r="9"/><text x="' + mx + '" y="' + my + '">✕</text></g>';
    }
  }
  if (L.connect && L.connect.drag) {
    var fb = L.blocks[L.connect.from];
    if (fb) {
      var sx = fb.x + blockW(fb.type), sy = fb.y + portY(L.connect.from, true, L.connect.fromPort);
      h += '<path class="wire tmp" d="' + wirePath(sx, sy, L.connect.mx, L.connect.my) + '"/>';
    }
  }
  svg.innerHTML = h;
}

function growCanvas() {
  var world = document.querySelector('.lg-world');
  if (!world) return;
  var maxX = 0, maxY = 0;
  L.blocks.forEach(function (b) {
    if (b.x + blockW(b.type) > maxX) maxX = b.x + blockW(b.type);
    if (b.y + 140 > maxY) maxY = b.y + 140;
  });
  /* Мир подгоняем под содержимое и видимую область холста: иначе при
   * содержимом меньше окна остаются лишние полосы прокрутки (в т.ч. в
   * полноэкранном режиме, где по ширине всё помещается). */
  var cv = $('logicCanvas');
  var w = cv ? cv.clientWidth : 0;
  var h = cv ? cv.clientHeight : 0;
  if (maxX + 80 > w) w = maxX + 80;
  if (maxY + 120 > h) h = maxY + 120;
  world.style.width = Math.max(320, Math.round(w)) + 'px';
  world.style.height = Math.max(300, Math.round(h)) + 'px';
}

function updateStats() {
  var st = $('logicStats');
  if (!st) return;
  st.textContent = 'Блоков ' + L.blocks.length + '/' + LG_MAX_BLOCKS + ' · Связей ' + L.wires.length + '/' + LG_MAX_WIRES;
}

function renderCanvas() { renderBlocks(); renderWires(); growCanvas(); updateGridOverlay(); updateStats(); }

function updateLive() {
  var svg = $('logicSvg');
  var paths = svg ? svg.querySelectorAll('path.wire') : [];
  for (var i = 0; i < L.wires.length && i < paths.length; i++) {
    var w = L.wires[i];
    var isA = L.blocks[w.from] && isAnalogSrcPort(L.blocks[w.from].type, w.fromPort);
    var on = isA
      ? ((L.mv && L.mv[w.from] && L.mv[w.from][w.fromPort]) > 0)
      : (L.live && L.live[w.from] && L.live[w.from][w.fromPort]);
    paths[i].classList.toggle('on', !!on);
  }
  var cont = $('logicBlocks');
  if (!cont) return;
  for (var i = 0; i < L.blocks.length; i++) {
    var card = cont.querySelector('.lg-block[data-i="' + i + '"]');
    if (!card) continue;
    var b = L.blocks[i];
    var ins = card.querySelectorAll('.lg-port.in');
    var nin = logicInCount(b);
    for (var p = 0; p < nin && p < ins.length; p++) {
      if (isAnalogSinkPort(b.type, p)) {
        var inOn = portInMv(i, p) > 0;
        ins[p].className = 'lg-port in analog' + (inOn ? ' lvl1' : '');
        continue;
      }
      var wire = null;
      for (var wi = 0; wi < L.wires.length; wi++) {
        if (L.wires[wi].to === i && L.wires[wi].toPort === p) { wire = L.wires[wi]; break; }
      }
      if (wire) {
        var lvl = L.live && L.live[wire.from] ? L.live[wire.from][wire.fromPort] : 0;
        ins[p].className = 'lg-port in' + (lvl ? ' lvl1' : ' lvl0');
      } else {
        ins[p].className = 'lg-port in inactive';
      }
    }
    var outs = card.querySelectorAll('.lg-port.out');
    var nout = logicOutCount(b);
    for (var p = 0; p < nout && p < outs.length; p++) {
      if (isAnalogSrcPort(b.type, p)) {
        var aOn = L.mv && L.mv[i] ? (L.mv[i][p] > 0) : false;
        outs[p].className = 'lg-port out analog' + (aOn ? ' lvl1' : '');
        continue;
      }
      var lvl = L.live && L.live[i] ? L.live[i][p] : 0;
      var pk = L.peak && L.peak[i] ? L.peak[i][p] : 0;
      outs[p].className = 'lg-port out' + (pk ? ' pulsed lvl1' : (lvl ? ' lvl1' : ' lvl0'));
    }
  }
  /* Крупные цифровые табло: значение аналогового входа с учётом делителя. */
  var indViews = cont.querySelectorAll('[data-ind-display]');
  for (var iv = 0; iv < indViews.length; iv++) {
    var ive = indViews[iv];
    var ibi = Number(ive.dataset.indDisplay);
    if (ibi >= 0 && ibi < L.blocks.length) {
      var ivv = ive.querySelector('.ind-val');
      if (ivv) ivv.textContent = indicatorText(L.blocks[ibi], portInMv(ibi, 0));
      var ivu = ive.querySelector('.ind-unit');
      if (ivu) ivu.textContent = indicatorUnit(L.blocks[ibi]);
    }
  }
  /* живые поля значений только для чтения (вход компаратора / напряжение АЦП) */
  var lives = cont.querySelectorAll('[data-live]');
  for (var k = 0; k < lives.length; k++) {
    var sp = lives[k];
    var bi = Number(sp.dataset.bi);
    if (sp.dataset.live === 'textadd') {
      var tpv = textAddPreviewAt(bi);
      sp.value = tpv;
      sp.title = 'Что будет добавлено к тексту (обновляется онлайн): ' + (tpv || 'ничего');
    } else if (sp.dataset.live === 'adc') {
      var m2 = (L.mv && L.mv[bi]) ? (L.mv[bi][0] || 0) : 0;
      sp.textContent = m2 + ' мВ';
    } else if (sp.dataset.live === 'dtmf') {
      sp.textContent = L.dtmf || '—';
    } else if (sp.dataset.live === 'count') {
      sp.textContent = String((L.mv && L.mv[bi]) ? (L.mv[bi][0] || 0) : 0);
    } else {
      var mv = blockInMv(bi);
      sp.textContent = (mv === null ? '—' : mv + ' мВ');
    }
  }
  /* живые поля в панели параметров тоже обновляем, иначе расходятся с холстом */
  var editBody = $('logicEditBody');
  if (editBody) {
    var plives = editBody.querySelectorAll('[data-live]');
    for (var q = 0; q < plives.length; q++) {
      var ps = plives[q];
      var pbi = Number(ps.dataset.bi);
      if (ps.dataset.live === 'textadd') {
        var ptpv = textAddPreviewAt(pbi);
        ps.value = ptpv;
        ps.title = 'Что будет добавлено к тексту (обновляется онлайн): ' + (ptpv || 'ничего');
      } else if (ps.dataset.live === 'adc') {
        var pm = (L.mv && L.mv[pbi]) ? (L.mv[pbi][0] || 0) : 0;
        ps.textContent = pm + ' мВ';
      } else if (ps.dataset.live === 'dtmf') {
        ps.textContent = L.dtmf || '—';
      } else if (ps.dataset.live === 'count') {
        ps.textContent = String((L.mv && L.mv[pbi]) ? (L.mv[pbi][0] || 0) : 0);
      } else {
        var pmv = blockInMv(pbi);
        ps.textContent = (pmv === null ? '—' : pmv + ' мВ');
      }
    }
  }
}

/* ------------------------------------------------------------ взаимодействие с пользователем */
function esc(s) { return String(s).replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/"/g, '&quot;'); }

function canvasPos(e) {
  var world = document.querySelector('.lg-world');
  var r = world.getBoundingClientRect();
  return { x: e.clientX - r.left, y: e.clientY - r.top };
}

function selectBlock(i) {
  L.selected = i;
  var edit = $('logicEdit'), body = $('logicEditBody'), title = $('logicEditTitle');
  /* Уходя с блока (или меняя выделение), снимаем фокус с поля ввода: иначе
   * фокус остаётся на старом поле и нижняя панель не закрывается. */
  var ae = document.activeElement;
  if (ae && ae !== document.body && ae.tagName &&
      (ae.tagName === 'INPUT' || ae.tagName === 'SELECT' || ae.tagName === 'TEXTAREA') &&
      (ae.closest('#logicEdit') || ae.closest('.lg-block'))) {
    ae.blur();
  }
  if (i < 0 || i >= L.blocks.length) {
    if (edit) edit.style.display = 'none';
    renderBlocks();
    growCanvas();
    return;
  }
  if (edit) edit.style.display = 'block';
  var isDac = L.blocks[i].type === LG.ANALOG_OUT || L.blocks[i].type === LG.ANALOG_RAW || L.blocks[i].type === LG.DAC8;
  var ttl = 'Параметры: ' + LG_NAMES[L.blocks[i].type] + ' №' + i + (LG_DESC[L.blocks[i].type] ? ' — ' + LG_DESC[L.blocks[i].type] : '');
  if (isDac) ttl += ' — запусти программу и измерь выход мультиметром';
  if (L.blocks[i].type === LG.GRAPH) ttl += ' — точки: X1,Y1;X2,Y2';
  if (L.running) ttl += ' — программа запущена (изменения применяются сразу)';
  if (title) title.textContent = ttl;
  if (body) {
    body.className = 'lg-params' + (isTextMessageBlock(L.blocks[i].type) ? ' lg-params-text' : '');
    var specs = logicParams(L.blocks[i]);
    var h = '';
    for (var s = 0; s < specs.length; s++) {
      h += '<div class="lp">' + paramControl(specs[s], L.blocks[i][specs[s].k], L.blocks[i], i, true) + '</div>';
    }
    if (L.blocks[i].type === LG.ADC_IN) {
      var coeff = (L.blocks[i].e || 1000) / 1000;
      h += '<div class="lp"><label class="lbl" title="Калибровочный коэффициент (e/1000), 1.000 = без поправки">Калибровка</label>' +
           '<span class="coeff">' + coeff.toFixed(3) + '</span></div>';
      h += '<div class="lp"><label class="lbl" title="Напряжение, измеренное мультиметром (на входе делителя, если он включён)">Измеренное, мВ</label>' +
           '<input type="number" id="calMeasured" value=""></div>';
      h += '<div class="form-actions" style="margin-top:2px">' +
           '<button class="btn small" id="calCalc" title="Считает e = измеренное / текущее напряжение. Выполняй при запущенной программе, чтобы значение было актуальным">Рассчитать</button>' +
           '<button class="btn small" id="calReset" title="Вернуть калибровку к 1.000">Сбросить 1.000</button></div>';
    } else if (isDac) {
      var fs = L.blocks[i].e || 3300;
      h += '<div class="lp"><label class="lbl" title="Полная шкала ЦАП, мВ (калибровка). По умолчанию 3300">Шкала ЦАП, мВ</label>' +
           '<span class="coeff">' + fs + '</span></div>';
      h += '<div class="lp"><label class="lbl" title="Напряжение, измеренное мультиметром на выходе ЦАП (при запущенной программе)">Измеренное, мВ</label>' +
           '<input type="number" id="calMeasured" value=""></div>';
      h += '<div class="form-actions" style="margin-top:2px">' +
           '<button class="btn small" id="calCalc" title="Считает шкалу = измеренное × 3300 ÷ текущий выход. Программа должна быть запущена">Рассчитать</button>' +
           '<button class="btn small" id="calReset" title="Вернуть калибровку к заводской (шкала 3300)">Сброс калибровки</button></div>';
    } else if (L.blocks[i].type === LG.PID_A || L.blocks[i].type === LG.PID) {
      var pidDef = L.blocks[i].type === LG.PID_A ? 'уставка 0, гистерезис 5 мВ, время 6 с, Kp 10, нагрев' : 'уставка 0, гистерезис 5 мВ, время 6 с, Kp 10, ШИМ 10 с, нагрев';
      h += '<div class="form-actions" style="margin-top:2px">' +
           '<button class="btn small" id="pidReset" title="Вернуть оптимальные значения (' + pidDef + ')">Сброс</button></div>';
    }
    body.innerHTML = h || (L.blocks[i].type === LG.SCOPE
      ? '<span class="faint" style="white-space:normal">Входы — целые числа без знака. Единицы: мВ и % без пересчёта, В и А — мВ / 1000, °C — мВ / 10; В, А и °C — десятые с запятой. Значение за пределами «верх/низ» рисуется пунктиром.</span>'
      : (L.blocks[i].type === LG.ANALYZER
        ? '<span class="faint" style="white-space:normal">Четыре цифровых входа (каналы 1–4). На графике: 1 — верх полосы, 0 — низ. Шкала времени на деление 10/20 с.</span>'
        : '<span class="faint">Параметров нет</span>'));
    if (L.blocks[i].type === LG.ADC_IN || isDac) {
      var cc = $('calCalc'), cr = $('calReset');
      if (cc) cc.addEventListener('click', function () {
        var mv = Number($('calMeasured').value);
        if (!mv) { toast('Калибровка', 'Введите измеренное значение, мВ', 'warn'); return; }
        /* Сначала досылаем живые правки, чтобы loadLogic() не затёр их. */
        flushLive().then(function () {
          return fetch('/api/logic/calib', {
            method: 'POST', cache: 'no-store',
            headers: { 'Content-Type': 'application/json', 'Accept': 'application/json' },
            body: JSON.stringify({ block: i, measured: mv })
          });
        }).then(function (r) { return r.json().catch(function () { return {}; }); })
          .then(function (b) { if (b.ok === false) throw new Error(b.error || 'error'); toast('Калибровка', 'Рассчитана и сохранена', 'ok'); loadLogic(); })
          .catch(function (e) { toast('Калибровка', e.message, 'bad'); });
      });
      if (cr) cr.addEventListener('click', function () {
        L.blocks[i].e = (L.blocks[i].type === LG.ADC_IN) ? 1000 : 0;
        if (L.running) { queueLive(i); selectBlock(i); }
        else { L.dirty = true; saveLogic(); }
      });
    }
    if (L.blocks[i].type === LG.PID_A || L.blocks[i].type === LG.PID) {
      var pr = $('pidReset');
      if (pr) pr.addEventListener('click', function () {
        L.blocks[i].a = 0;
        L.blocks[i].b = 5;
        L.blocks[i].e = 0;
        L.blocks[i].c = 6;
        L.blocks[i].d = 10;
        if (L.blocks[i].type === LG.PID) L.blocks[i].s1 = '10';
        if (L.running) queueLive(i); else L.dirty = true;
        selectBlock(i);
      });
    }
  }
  renderBlocks();
  growCanvas();
}

function addWireConn(from, fromPort, to, toPort) {
  if (logicLocked()) return;
  if (from === to && fromPort === toPort) return;   /* тот же блок, тот же порт */
  var srcAnalog = isAnalogSrcPort(L.blocks[from].type, fromPort);
  var dstAnalog = isAnalogSinkPort(L.blocks[to].type, toPort);
  if (srcAnalog !== dstAnalog) {
    toast('Несовместимые типы', srcAnalog
      ? 'аналоговый выход — только на аналоговый вход'
      : 'цифровой выход — только на цифровой вход', 'warn');
    return;
  }
  for (var i = 0; i < L.wires.length; i++) {
    var w = L.wires[i];
    if (w.to === to && w.toPort === toPort) {
      if (w.from === from && w.fromPort === fromPort) return;   /* такая связь уже есть */
      toast('Вход уже занят', 'К одному входу можно подключить только один выход — сначала удалите старую связь', 'warn');
      return;
    }
  }
  pushHistory();
  L.wires.push({ from: from, fromPort: fromPort, to: to, toPort: toPort });
  L.dirty = true;
}

function removeBlock(i) {
  pushHistory();
  L.wires = L.wires.filter(function (w) { return w.from !== i && w.to !== i; })
    .map(function (w) {
      return { from: w.from > i ? w.from - 1 : w.from, fromPort: w.fromPort,
               to: w.to > i ? w.to - 1 : w.to, toPort: w.toPort };
    });
  L.blocks.splice(i, 1);
  if (L.selected === i) L.selected = -1;
  else if (L.selected > i) L.selected--;
  L.wireSel = -1;
  L.wireSelXY = null;
  L.dirty = true;
}

/* ---------------------------------------------------------------- загрузка/сохранение */
function loadLogic() {
  fetchJSON('/api/logic').then(function (d) {
    L.blocks = (d.blocks || []).map(function (b) {
      /* Миграция старых ПИ: Kp (d) не должен быть 0, период ШИМ (s1) не пуст. */
      var bd = b.d, bs1 = b.s1 || '', ba = b.a, bc = b.c;
      if ((b.type === LG.PID_A || b.type === LG.PID) && !bd) bd = 10;
      if (b.type === LG.PID && !bs1) bs1 = '10';
      /* Индикатор 3.4.23: три поля (a,b,c) → одна маска формата в s1. */
      if (b.type === LG.INDICATOR &&
          !IND_FORMATS.some(function (x) { return x.f === bs1; })) {
        bs1 = indicatorFormatDef(b).f;
      }
      /* Календарь: остались только «Импульс» (2) и «Переключить» (3);
       * старые «включить/отключить» (0/1) переводим в импульс. */
      if (b.type === LG.CALENDAR && ba !== 2 && ba !== 3) ba = 2;
      /* Вызов исх.: длительность теперь в секундах (старые схемы — в мс). */
      if (b.type === LG.CALL_OUT && ba > 3600) ba = Math.round(ba / 1000);
      /* Количество попыток у «СМС исх.»/«Вызова исх.»: у старых блоков без поля — 1. */
      var bb = b.b;
      if ((b.type === LG.SMS_OUT || b.type === LG.CALL_OUT) && !(bb >= 1)) bb = 1;
      /* Импульсные блоки: минимум 50 мс, старые схемы поднимаем до него. */
      if (b.type === LG.REMOTE || b.type === LG.REMOTE_TG || b.type === LG.REMOTE_EM) {
        if (!(bc >= 50)) bc = 50;
      }
      if (b.type === LG.GENERATOR) {
        if (!(ba >= 50)) ba = 50;
        if (!(bb >= 50)) bb = 50;
        if (bb > ba) bb = ba;
      }
      if (b.type === LG.CALENDAR || b.type === LG.EVENT) {
        if (!(bd >= 50)) bd = 50;
        if (bd > 255) bd = 255;
      }
      var btxt = isTextMessageBlock(b.type);
      var bsms = b.type === LG.SMS_OUT;
      var bs3 = b.s3 || (btxt ? (bsms ? 'Yes' : 'ДА') : '');
      var bs4 = b.s4 || (btxt ? (bsms ? 'No' : 'НЕТ') : '');
      /* Старый дефолт SMS-блока был кириллицей — заменяем на ASCII-дефолт. */
      if (bsms && bs3 === 'ДА') bs3 = 'Yes';
      if (bsms && bs4 === 'НЕТ') bs4 = 'No';
      var be = b.e;
      if (btxt && b.d < 8) {
        /* Текст 3.4.25 и раньше: d — старая единица (без мА), формат не хранился.
         * Подбираем эквивалентный формат и переводим d в новый кодированный вид. */
        var oldD = Number(b.d) || 0;
        be = (oldD === 1 || oldD === 2) ? 3 : (oldD === 4 ? 1 : 0);
        var oldUnitMap = [0, 1, 3, 4, 5];
        bd = 8 + (oldD >= 0 && oldD <= 4 ? oldUnitMap[oldD] : 0);
      }
      if (b.type === LG.SCOPE) {
        ba = scopePackLegacy(ba);
        bb = scopePackLegacy(bb);
      }
      return { type: b.type, x: b.x || 0, y: b.y || 0, a: ba, b: bb, c: bc, d: bd,
               e: be, name: b.name || '', s1: bs1, s2: b.s2 || '', s3: bs3, s4: bs4 };
    });
    L.wires = d.wires || [];
    L.running = !!d.running;
    L.live = (d.blocks || []).map(function (b) { return b.out || [0, 0, 0, 0]; });
    L.peak = (d.blocks || []).map(function (b) { return b.pk || [0, 0, 0, 0]; });
    L.mv = (d.blocks || []).map(function (b) { return b.mv || [0, 0, 0, 0]; });
    L.dtmf = d.dtmf || '';
    L.liveIn = (d.blocks || []).map(function () { return [0, 0]; });
    var cyc = $('logicCycle');
    if (cyc) cyc.textContent = 'Цикл: ' + ((d.eval_us || 0) / 1000).toFixed(2) + ' мс';
    if (!(LG_GRID.step > 0)) {
      LG_GRID.step = gridDefaultStep();
      var gs = $('logicGridStep');
      if (gs) gs.value = LG_GRID.step;
    }
    syncRunButtons();
    renderCanvas();
    recomputeScopePoll();
  }).catch(function (e) { toast('Логика недоступна', e.message, 'bad'); });
}

function pollLogic() {
  if (S.view !== 'logic' || document.hidden || L.pollBusy) return;
  L.pollBusy = true;
  fetchJSON('/api/logic').then(function (d) {
    L.live = (d.blocks || []).map(function (b) { return b.out || [0, 0, 0, 0]; });
    L.peak = (d.blocks || []).map(function (b) { return b.pk || [0, 0, 0, 0]; });
    L.mv = (d.blocks || []).map(function (b) { return b.mv || [0, 0, 0, 0]; });
    L.dtmf = d.dtmf || '';
    updateLive();
    var cyc = $('logicCycle');
    if (cyc) cyc.textContent = 'Цикл: ' + ((d.eval_us || 0) / 1000).toFixed(2) + ' мс';
  }).catch(function () {}).then(function () { L.pollBusy = false; });
}

/* Трасса приборов: страница забирает с платы готовый буфер (40 мс/отсчёт),
 * поэтому короткие импульсы не теряются. Свой таймер, раз в секунду. */
function tracePoll() {
  if (S.view !== 'logic' || document.hidden) return;
  if (!L.running) return;   /* остановленная программа не тратит трафик на трассы */
  for (var i = 0; i < L.blocks.length; i++) {
    var t = L.blocks[i].type;
    if (t !== LG.SCOPE && t !== LG.ANALYZER) continue;
    if (L.blocks[i].d) continue;   /* «стоп» (анализатор и осциллограф): не обновляем */
    traceFetch(i);
  }
}

function traceFetch(i) {
  var b = L.blocks[i];
  if (b._trBusy) return;                    /* не плодим параллельные запросы */
  b._trBusy = true;
  var ctrl = null, timer = null;
  if (typeof AbortController !== 'undefined') {
    ctrl = new AbortController();
    timer = setTimeout(function () { ctrl.abort(); }, 6000);
  }
  var perDiv = Number(b.c) || 20;
  var full = perDiv * 6;                    /* 60 или 120 с */
  var n = Math.round(full * 1000 / TRACE_MS);
  fetch('/api/logic/trace?b=' + i + '&n=' + n, {
    cache: 'no-store', signal: ctrl ? ctrl.signal : undefined
  })
    .then(function (r) {
      if (!r.ok) throw new Error('HTTP ' + r.status);
      return r.arrayBuffer();
    })
    .then(function (buf) {
      var dv = new DataView(buf);
      var cnt = dv.getUint16(0, true);
      var k;
      if (b.type === LG.SCOPE) {
        var h1 = [], h2 = [];
        for (k = 0; k < cnt; k++) {
          h1.push(dv.getInt16(2 + k * 2, true));
          h2.push(dv.getInt16(2 + cnt * 2 + k * 2, true));
        }
        var hs = L.scopeHist[i] || (L.scopeHist[i] = { h1: [], h2: [] });
        hs.h1 = h1; hs.h2 = h2;
        scopeDraw(i, hs);
      } else {
        var a = [], b2 = [], c = [], d = [];
        for (k = 0; k < cnt; k++) {
          var v = dv.getUint8(2 + k);
          a.push(v & 1 ? 1 : 0);
          b2.push(v & 2 ? 1 : 0);
          c.push(v & 4 ? 1 : 0);
          d.push(v & 8 ? 1 : 0);
        }
        var ha = L.anlHist[i] || (L.anlHist[i] = { h1: [], h2: [], h3: [], h4: [] });
        ha.h1 = a; ha.h2 = b2; ha.h3 = c; ha.h4 = d;
        analyzerDraw(i, ha);
      }
    })
    .catch(function () {})
    .then(function () {
      if (timer) clearTimeout(timer);
      b._trBusy = false;
    });
}

/* Цвета каналов анализатора (1–4). */
function anlColor(ch) {
  return ['#d98600', '#0a67c2', '#16a34a', '#9333ea'][ch % 4];
}

function analyzerDraw(i, h) {
  var canvas = document.querySelector('.lg-block[data-i="' + i + '"] .analyzer-chart');
  if (!canvas) return;
  var b = L.blocks[i];
  var perDiv = Number(b.c) || 20;
  var full = perDiv * 6;
  var s = setupCanvas(canvas);
  var ctx = s.ctx, w = s.w, ch = s.h;
  var pad = { l: 16, r: 16, t: 6, b: 14 };
  ctx.clearRect(0, 0, w, ch);

  var plotH = ch - pad.t - pad.b;
  var bandH = plotH / 4;
  /* Горизонтальные линии между каналами. */
  ctx.strokeStyle = cssVar('--line', '#e2e7ee');
  ctx.lineWidth = 1;
  for (var r = 0; r <= 4; r++) {
    var gy = pad.t + bandH * r + .5;
    ctx.beginPath();
    ctx.moveTo(pad.l, gy);
    ctx.lineTo(w - pad.r, gy);
    ctx.stroke();
  }
  /* Вертикальные линии каждые 10 с. */
  var vcols = full / 10;
  for (var c = 0; c <= vcols; c++) {
    var gx = pad.l + (w - pad.l - pad.r) * c / vcols + .5;
    ctx.beginPath();
    ctx.moveTo(gx, pad.t);
    ctx.lineTo(gx, ch - pad.b);
    ctx.stroke();
  }

  /* Трасса с платы: отсчёт каждые 40 мс (LG_TRACE_MS), окно = full секунд. */
  var winSamples = Math.round(full * 1000 / TRACE_MS);
  var n = h.h1.length;
  var stepX = (w - pad.l - pad.r) / (winSamples - 1);
  var mapX = function (k) { return (w - pad.r) - (n - 1 - k) * stepX; };

  function drawChan(arr, chIdx) {
    if (!arr.length) return;
    var lo = pad.t + chIdx * bandH + 2;   /* 1 = верх полосы */
    var hi = pad.t + chIdx * bandH + bandH - 2;   /* 0 = низ полосы */
    ctx.strokeStyle = anlColor(chIdx);
    ctx.lineWidth = 1.6;
    ctx.lineJoin = 'round';
    ctx.beginPath();
    for (var k = 0; k < arr.length; k++) {
      var y = arr[k] ? lo : hi;
      var x0 = mapX(k);
      var x1 = (k + 1 < arr.length) ? mapX(k + 1) : x0;
      ctx.moveTo(x0, y);
      ctx.lineTo(x1, y);
      if (k + 1 < arr.length) {
        var yn = arr[k + 1] ? lo : hi;
        ctx.moveTo(x1, y);
        ctx.lineTo(x1, yn);
      }
    }
    ctx.stroke();
  }
  drawChan(h.h1, 0);
  drawChan(h.h2, 1);
  drawChan(h.h3, 2);
  drawChan(h.h4, 3);

  /* Ось времени: слева "-Nс/-N мин" (вся шкала), справа "сейчас". */
  ctx.fillStyle = cssVar('--text-3', '#8a97a8');
  ctx.textAlign = 'center';
  ctx.textBaseline = 'top';
  ctx.fillText(full >= 60 ? '-' + (full / 60) + ' мин' : '-' + full + 'с', pad.l + 18, ch - pad.b + 4);
  ctx.fillText('сейчас', w - pad.r - 22, ch - pad.b + 4);
}

/* Осциллограф: формат и единица канала упакованы в a/b (32 + формат*8 + единица).
 * Старые a/b=0..4 (единица без формата) декодируются и мигрируются:
 * V/A → #.###, °C → ###.#, мВ/% → ####. */
var SCOPE_PACK = 32;
function scopePackCode(fmt, unit) {
  var f = Math.round(Number(fmt) || 0), u = Math.round(Number(unit) || 0);
  if (!(f >= 0) || f > 3) f = 0;
  if (!(u >= 0) || u >= IND_UNITS.length) u = 0;
  return SCOPE_PACK + f * 8 + u;
}
function scopeChannel(b, ch) {
  var code = Number(ch === 0 ? (b && b.a) : (b && b.b)) || 0;
  if (code >= SCOPE_PACK && code < SCOPE_PACK + 32) {
    var p = code - SCOPE_PACK;
    var f = Math.floor(p / 8), u = p % 8;
    return { fmt: f > 3 ? 0 : f, unit: u >= IND_UNITS.length ? 0 : u };
  }
  var old = Math.round(code);
  if (old < 0 || old > 4) old = 0;
  var legacyFmt = (old === 1 || old === 2) ? 3 : (old === 4 ? 1 : 0);
  var legacyUnit = [0, 1, 3, 4, 5][old];
  return { fmt: legacyFmt, unit: legacyUnit };
}
function scopePackLegacy(code) {
  if (Number(code) >= SCOPE_PACK) return Number(code);
  var sc = scopeChannel({ a: code, b: 0 }, 0);
  return scopePackCode(sc.fmt, sc.unit);
}
function scopeUnitSuffix(u) {
  return IND_UNITS[Number(u)] || IND_UNITS[0];
}
/* Подпись оси по формату выбранного канала (значения храним в мВ). */
function scopeAxisFmt(v, fmt) {
  var fd = IND_FORMATS[Number(fmt)] || IND_FORMATS[0];
  var n = Number(v) || 0, neg = n < 0;
  var p = (Math.abs(n) / fd.div).toFixed(fd.dec).split('.');
  if (p[0].length > fd.intd) return '----';
  var txt = fd.dec > 0 ? p[0] + ',' + p[1] : p[0];
  return neg ? '-' + txt : txt;
}
function scopeInputValue(mv, ch) {
  var fd = IND_FORMATS[ch.fmt] || IND_FORMATS[0];
  return (Number(mv) / fd.div).toFixed(fd.dec);
}
function scopeFromInput(v, ch) {
  var fd = IND_FORMATS[ch.fmt] || IND_FORMATS[0];
  return Math.round((Number(v) || 0) * fd.div);
}
/* Красивый максимум шкалы (1/2/5 * 10^n), не ниже значения. */
function scopeNiceMax(v) {
  if (v <= 0) return 1;
  var p = Math.pow(10, Math.floor(Math.log10(v)));
  var m = v / p;
  var nice = m <= 1 ? 1 : (m <= 2 ? 2 : (m <= 5 ? 5 : 10));
  return nice * p;
}
/* Границы осей хранятся в s2 как "top1,top2,bottom1,bottom2" (мВ):
 * 0 — верх канала 1, 1 — верх канала 2, 2 — низ канала 1, 3 — низ канала 2. */
function scopeParseBounds(s) {
  var d = [3300, 0, 3300, 0];
  if (s) {
    var parts = s.split(',');
    for (var k = 0; k < 4 && k < parts.length; k++) {
      var n = Number(parts[k]);
      if (!isNaN(n)) d[k] = Math.round(n);
    }
  }
  return d;
}
function scopeSerialBounds(d) {
  return d.map(function (v) { return Math.round(v); }).join(',');
}

function scopeDraw(i, h) {
  var canvas = document.querySelector('.lg-block[data-i="' + i + '"] .scope-chart');
  if (!canvas) return;
  var b = L.blocks[i];
  var c1 = scopeChannel(b, 0), c2 = scopeChannel(b, 1);
  var bd = scopeParseBounds(b.s2);
  var t1 = bd[0], b1 = bd[2];   /* верх/низ входа 1, сырые мВ */
  var t2 = bd[1], b2 = bd[3];   /* верх/низ входа 2, сырые мВ */
  if (t1 <= b1) t1 = b1 + 1;
  if (t2 <= b2) t2 = b2 + 1;
  var s = setupCanvas(canvas);
  var ctx = s.ctx, w = s.w, ch = s.h;
  var pad = { l: 46, r: 46, t: 8, b: 14 };
  ctx.clearRect(0, 0, w, ch);
  var perDiv = Number(b.c) || 20;   /* секунд на деление */
  var full = perDiv * 6;                        /* вся шкала: 6 делений */
  drawGrid(ctx, w, ch, pad, 4, full / 10);      /* вертик. линии каждые 10 с */

  /* Трасса с платы: отсчёт каждые 40 мс (LG_TRACE_MS), окно = full секунд. */
  var winSamples = Math.round(full * 1000 / TRACE_MS);
  var v1 = h.h1, v2 = h.h2;
  var n = v1.length;
  var plotH = ch - pad.t - pad.b;
  /* Новый отсчёт всегда у правого края, старые уходят влево. */
  var stepX = (w - pad.l - pad.r) / (winSamples - 1);
  var mapX = function (k) { return (w - pad.r) - (n - 1 - k) * stepX; };
  var mapY1 = function (v) { return pad.t + plotH * (1 - (clamp(v, b1, t1) - b1) / (t1 - b1)); };
  var mapY2 = function (v) { return pad.t + plotH * (1 - (clamp(v, b2, t2) - b2) / (t2 - b2)); };

  /* Рисуем канал: в диапазоне — сплошной линией, вне — точками (прижат к краю). */
  function drawChan(arr, mapY, lo, hi, color) {
    if (!arr.length) return;
    ctx.save();
    ctx.lineWidth = 1.8;
    ctx.strokeStyle = color;
    ctx.lineJoin = 'round';
    ctx.lineCap = 'round';
    var i = 0;
    while (i < arr.length) {
      var inR = arr[i] >= lo && arr[i] <= hi;
      var j = i;
      while (j < arr.length && (arr[j] >= lo && arr[j] <= hi) === inR) j++;
      if (j - i === 1) {   /* одиночная точка — рисуем как точку */
        ctx.setLineDash([]);
        ctx.fillStyle = color;
        ctx.beginPath();
        ctx.arc(mapX(i), mapY(arr[i]), 1.6, 0, 6.2832);
        ctx.fill();
        i = j;
        continue;
      }
      ctx.setLineDash(inR ? [] : [1, 7]);   /* вне диапазона — редкие точки */
      ctx.beginPath();
      ctx.moveTo(mapX(i), mapY(arr[i]));
      for (var k = i + 1; k < j; k++) ctx.lineTo(mapX(k), mapY(arr[k]));
      ctx.stroke();
      i = j;
    }
    ctx.setLineDash([]);
    ctx.restore();
  }
  /* Верхний слой попеременно меняется со временем (~800 мс): где линии совпадают,
   * видно мигание оранжевый↔синий — оба канала читаются. */
  var topOrange = (Math.floor(Date.now() / 800) % 2) === 0;
  if (topOrange) {
    drawChan(v2, mapY2, b2, t2, 'rgba(10,103,194,.95)');
    drawChan(v1, mapY1, b1, t1, 'rgba(217,134,0,1)');
  } else {
    drawChan(v1, mapY1, b1, t1, 'rgba(217,134,0,1)');
    drawChan(v2, mapY2, b2, t2, 'rgba(10,103,194,.95)');
  }

  ctx.font = '9px ' + cssVar('--mono', 'monospace');
  ctx.textBaseline = 'middle';
  /* Левая ось — вход 1 (оранжевый), правая — вход 2 (синий). */
  ctx.fillStyle = 'rgba(217,134,0,.95)';
  ctx.textAlign = 'right';
  for (var r = 0; r <= 4; r++) {
    ctx.fillText(scopeAxisFmt(t1 - (t1 - b1) * r / 4, c1.fmt) + scopeUnitSuffix(c1.unit), pad.l - 4, pad.t + plotH * r / 4);
  }
  ctx.fillStyle = 'rgba(10,103,194,.85)';
  ctx.textAlign = 'left';
  for (var q = 0; q <= 4; q++) {
    ctx.fillText(scopeAxisFmt(t2 - (t2 - b2) * q / 4, c2.fmt) + scopeUnitSuffix(c2.unit), w - pad.r + 4, pad.t + plotH * q / 4);
  }

  /* Ось времени: слева "-Nс/-N мин" (вся шкала), справа "сейчас". */
  ctx.fillStyle = cssVar('--text-3', '#8a97a8');
  ctx.textAlign = 'center';
  ctx.textBaseline = 'top';
  ctx.fillText(full >= 60 ? '-' + (full / 60) + ' мин' : '-' + full + 'с', pad.l + 18, ch - pad.b + 4);
  ctx.fillText('сейчас', w - pad.r - 22, ch - pad.b + 4);
}

/* Проверка номеров перед сохранением/пуском: неверный (непустой) номер —
 * ошибка и сохранение блокируется. Пустой номер у исходящих блоков
 * сохранение НЕ блокирует — только предупреждаем, что вызов/СМС не состоится. */
function phoneGuard() {
  var emptyOut = -1;
  for (var i = 0; i < L.blocks.length; i++) {
    var b = L.blocks[i];
    if (b.type !== LG.SMS_IN && b.type !== LG.SMS_OUT && b.type !== LG.CALL_IN && b.type !== LG.CALL_OUT) continue;
    var v = String(b.s1 || '').trim();
    if (v === '') {
      if ((b.type === LG.CALL_OUT || b.type === LG.SMS_OUT) && emptyOut < 0) emptyOut = i;
      continue;
    }
    if (!phoneValid(v)) {
      toast('Неверный номер', 'Блок №' + i + ' «' + LG_NAMES[b.type] + '»: ' + PHONE_HINT, 'bad');
      selectBlock(i);
      return false;
    }
  }
  if (emptyOut >= 0) {
    var eb = L.blocks[emptyOut];
    toast(eb.type === LG.CALL_OUT ? 'Вызов не состоится' : 'СМС не отправится',
          'Блок №' + emptyOut + ' «' + LG_NAMES[eb.type] + '»: номер не указан',
          'warn');
  }
  return true;
}

/* SMS-текст и значения для дискретного входа — только ASCII. Ошибка в
 * существующей схеме (например, после обновления) блокирует сохранение/пуск. */
function smsAsciiGuard() {
  for (var i = 0; i < L.blocks.length; i++) {
    var b = L.blocks[i];
    if (b.type !== LG.SMS_OUT || !smsAsciiBadBlock(b)) continue;
    toast('Недопустимый текст SMS',
          'Блок №' + i + ' «Текст в SMS»: только латиница, цифры и ASCII-символы. Исправьте поле «Текст» и значения Yes/No.',
          'bad');
    selectBlock(i);
    return false;
  }
  return true;
}

function saveLogic() {
  if (!phoneGuard()) return Promise.resolve();
  if (!smsAsciiGuard()) return Promise.resolve();
  if (L.running) {
    /* Полное сохранение сбросило бы состояние блоков — на запущенной программе
     * оно не выполняется: живые изменения уже сохранены. */
    flushLive();
    toast('Логика', 'Изменения на ходу сохраняются автоматически', 'ok');
    return Promise.resolve();
  }
  var body = JSON.stringify({
    running: L.running,
    blocks: L.blocks.map(function (b) { return { type: b.type, x: b.x, y: b.y, a: b.a, b: b.b, c: b.c, d: b.d, e: b.e, name: b.name || '', s1: b.s1 || '', s2: b.s2 || '', s3: b.s3 || '', s4: b.s4 || '' }; }),
    wires: L.wires
  });
  return fetch('/api/logic', {
    method: 'POST', cache: 'no-store',
    headers: { 'Content-Type': 'application/json', 'Accept': 'application/json' },
    body: body
  }).then(function (r) {
    return r.json().catch(function () { return {}; }).then(function (b) {
      if (!r.ok || b.ok === false) throw new Error(b.error || ('HTTP ' + r.status));
      L.dirty = false;
      toast('Логика сохранена', 'Схема записана в NVS', 'ok');
      clearScopeHist();
      loadLogic();
    });
  }).catch(function (e) { toast('Не сохранено', e.message, 'bad'); });
}

function addBlock(t, px, py) {
  if (logicLocked()) return;
  pushHistory();
  var cx, cy;
  if (px !== undefined && py !== undefined) {
    cx = px; cy = py;
  } else {
    var cv = $('logicCanvas');
    cx = cv ? (cv.scrollLeft + cv.clientWidth / 2) : 160;
    cy = cv ? (cv.scrollTop + cv.clientHeight / 2) : 80;
  }
  var x = Math.max(0, gridSnapX(Math.round(cx - blockW(t) / 2)));
  var y = Math.max(0, gridSnapY(Math.round(cy - 40)));
  var isGate = t === LG.AND || t === LG.OR || t === LG.XOR || t === LG.NAND || t === LG.NOR;
  var a = 0, b = 0;
  if (isGate) a = 2;
  else if (t === LG.INPUT || t === LG.OUTPUT) a = LG_IN_PINS[0];
  else if (t === LG.ADC_IN) a = LG_ADC_PINS[0];
  else if (t === LG.ANALOG_OUT || t === LG.DAC8 || t === LG.ANALOG_RAW) a = 25;
  if (t === LG.DELAY || t === LG.DELAY_TIMER) b = 1;   /* по умолчанию: задержка на включение */
  if (t === LG.DELAY_TIMER) a = 1;                     /* по умолчанию: 1 секунда */
  if (t === LG.CALL_IN) { a = 1; b = 5; }                /* по умолчанию: принять, отбой через 5 с после ответа */
  if (t === LG.SMS_OUT || t === LG.CALL_OUT) b = 1;    /* по умолчанию: 1 попытка */
  var c = 0, d = 0, s1 = '', s2 = '', s3 = '', s4 = '';
  if (t === LG.THERMO) a = LG_OW_PINS[0];
  if (t === LG.INDICATOR) { a = 0; b = 0; c = 0; s1 = '####'; }   /* формат по умолчанию */
  if (t === LG.COUNTER) a = 1;                  /* по умолчанию считаем до 1 */
  if (t === LG.REMOTE || t === LG.REMOTE_TG || t === LG.REMOTE_EM) c = 50;   /* импульс, мс */
  if (t === LG.GENERATOR) { a = 100; b = 50; }   /* период 100 мс, импульс 50 мс */
  if (t === LG.EVENT || t === LG.CALENDAR) d = 50;   /* импульс, мс */
  if (t === LG.CALENDAR) a = 2;                      /* по умолчанию: импульс */
  if (t === LG.GRAPH) { a = 2; c = 1; s2 = '0,0;3300,3300'; }   /* по умолчанию: продлевать края */
  if (t === LG.SCOPE) { a = scopePackCode(0, 0); b = scopePackCode(0, 0); c = 20; s2 = '3300,3300,0,0'; }   /* ####, мВ, 20с, 0..3300 */
  if (t === LG.ANALYZER) { c = 20; }                              /* по умолчанию: шкала 20с */
  if (t === LG.PID_A) { b = 5; c = 6; d = 10; }             /* по умолчанию: гистерезис 5, время 6с, Kp 10 */
  if (t === LG.PID) { b = 5; c = 6; d = 10; s1 = '10'; }    /* по умолчанию: гистерезис 5, время 6с, Kp 10, ШИМ 10с */
  if (t === LG.LPF) { a = 1000; }                             /* по умолчанию: инерция 1000 мс */
  if (t === LG.SMS_OUT) { s3 = 'Yes'; s4 = 'No'; d = 8; }
  else if (isTextMessageBlock(t)) { s3 = 'ДА'; s4 = 'НЕТ'; d = 8; }
  L.blocks.push({ type: t, x: x, y: y, a: a, b: b, c: c, d: d, e: 0, name: '', s1: s1, s2: s2, s3: s3, s4: s4 });
  L.dirty = true;
  selectBlock(L.blocks.length - 1);
  renderCanvas();
}

var LG_ICONS = {
  digital: '<svg viewBox="0 0 24 24" fill="currentColor" font-family="ui-monospace,ui-sans-serif,monospace" font-weight="700"><text x="7" y="13" font-size="12.5" text-anchor="middle">0</text><text x="16.5" y="13" font-size="12.5" text-anchor="middle">1</text><text x="7" y="23.5" font-size="12.5" text-anchor="middle">1</text><text x="16.5" y="23.5" font-size="12.5" text-anchor="middle">0</text></svg>',
  analog: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M3 12c2.5-6 4.5-6 7 0s4.5 6 7 0"/></svg>',
  io: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M3 8h14M13 4l4 4-4 4M21 16H7M11 12l-4 4 4 4"/></svg>',
  func: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round"><path d="M4 6h16M4 12h16M4 18h16"/><circle cx="9" cy="6" r="2"/><circle cx="15" cy="12" r="2"/><circle cx="9" cy="18" r="2"/></svg>',
  math: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M6 5h10M16 5l-7 7 7 7M6 19h10"/></svg>',
  link: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M5 12a7 7 0 0 1 14 0M8.5 15.5a3.5 3.5 0 0 1 7 0"/><circle cx="12" cy="19" r="1"/></svg>',
  clock: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="9"/><path d="M12 7v5l3 2"/></svg>',
  sensor: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round"><path d="M10 14V5a2 2 0 1 1 4 0v9a4 4 0 1 1-4 0Z"/><path d="M12 8v8"/></svg>'
};

var LG_PALETTE = [
  { g: 'Сигналы и порты', ic: LG_ICONS.io, types: [
    LG.INPUT, LG.ADC_IN, LG.CONST, LG.ANALOG_CONST, LG.CONST_DEC,
    LG.OUTPUT, LG.ANALOG_OUT, LG.DAC8, LG.ANALOG_RAW
  ] },
  { g: 'Логика и вычисления', ic: LG_ICONS.math, types: [
    LG.AND, LG.OR, LG.NOT, LG.XOR, LG.NAND, LG.NOR,
    LG.COMP, LG.ANALOG_MATH, LG.GRAPH, LG.LPF, LG.SWITCH, LG.SWITCH_D,
    LG.PID, LG.PID_A, LG.SCOPE, LG.ANALYZER, LG.INDICATOR
  ] },
  { g: 'Время таймеры и генераторы', ic: LG_ICONS.clock, types: [
    LG.DELAY, LG.DELAY_TIMER, LG.SR, LG.COUNTER,
    LG.GENERATOR, LG.SEQUENCER, LG.CALENDAR, LG.EVENT
  ] },
  { g: 'Связь и команды', ic: LG_ICONS.link, types: [
    LG.REMOTE, LG.REMOTE_TG, LG.REMOTE_EM, LG.SMS_IN, LG.CALL_IN,
    LG.TG_OUT, LG.EML_OUT, LG.SMS_OUT, LG.CALL_OUT
  ] },
  { g: 'Приложения и датчики', ic: LG_ICONS.sensor, types: [
    LG.THERMO
  ] }
];

/* Синяя руна Bluetooth — только визуальная метка имени блока «Пульт BT». */
function logicNameHtml(t) {
  var n = esc(LG_NAMES[t] || '');
  if (t === LG.REMOTE) {
    n += ' <span class="lg-bt-rune" aria-label="Bluetooth" title="Bluetooth">ᛒ</span>';
  }
  return n;
}

function renderPalette() {
  var p = $('logicPaletteBody');
  if (!p) return;
  var h = '';
  LG_PALETTE.forEach(function (g) {
    h += '<details class="lg-group" open><summary class="lg-ghead"><span class="lg-gic">' + g.ic + '</span><span class="lg-gtxt">' + g.g + '</span></summary>';
    g.types.forEach(function (t) {
      h += '<button class="lg-blk" data-t="' + t + '" title="Добавить: ' +
        LG_NAMES[t] + (LG_DESC[t] ? ' — ' + LG_DESC[t] : '') + '">' + logicNameHtml(t) + '</button>';
    });
    h += '</details>';
  });
  p.innerHTML = h;
  p.querySelectorAll('.lg-blk').forEach(function (b) {
    b.addEventListener('pointerdown', function (e) {
      if (logicLocked()) return;
      L.paletteDrag = { type: Number(b.dataset.t), moved: false };
      e.preventDefault();
    });
  });
}

function pushHistory() {
  L.history = L.history || [];
  L.future = L.future || [];
  L.history.push({ blocks: JSON.parse(JSON.stringify(L.blocks)), wires: JSON.parse(JSON.stringify(L.wires)) });
  if (L.history.length > 60) L.history.shift();
  L.future.length = 0;
}

function undoLogic() {
  if (!(L.history && L.history.length)) return;
  var st = L.history[L.history.length - 1];
  if (L.running && !logicSameStructure(st.blocks, st.wires)) {
    toast('Логика запущена', 'Остановите программу для внесения изменения', 'warn');
    return;
  }
  L.future.push({ blocks: JSON.parse(JSON.stringify(L.blocks)), wires: JSON.parse(JSON.stringify(L.wires)) });
  L.history.pop();
  applyHistoryState(st);
}

function redoLogic() {
  if (!(L.future && L.future.length)) return;
  var st = L.future[L.future.length - 1];
  if (L.running && !logicSameStructure(st.blocks, st.wires)) {
    toast('Логика запущена', 'Остановите программу для внесения изменения', 'warn');
    return;
  }
  L.history.push({ blocks: JSON.parse(JSON.stringify(L.blocks)), wires: JSON.parse(JSON.stringify(L.wires)) });
  L.future.pop();
  applyHistoryState(st);
}

/* Применение снимка истории: на запущенной программе — только «живые» (не
 * структурные) изменения, каждое уходит через queueLive; на остановленной —
 * как раньше, с пометкой «не сохранено». */
function applyHistoryState(st) {
  var prev = L.blocks;
  L.blocks = st.blocks;
  L.wires = st.wires;
  if (L.running) {
    for (var i = 0; i < L.blocks.length; i++) {
      if (logicBlockDiffers(prev[i], L.blocks[i])) queueLive(i);
    }
  } else {
    L.dirty = true;
  }
  renderCanvas();
}

function syncRunButtons() {
  var r = $('logicRun'), s = $('logicStop');
  if (r) {
    /* На запущенной программе «Пуск» не блокируется: повторное нажатие —
     * сброс рабочих состояний (ПИ, защёлки, пульты) в исходное. */
    r.disabled = false;
    r.classList.toggle('on', !!L.running);
    r.title = L.running
      ? 'Сброс состояний в исходное: ПИ, защёлки, пульты, сохраняемые устройства (программа остаётся запущенной)'
      : 'Запустить выполнение схемы (выходные пины начнут работать)';
  }
  if (s) { s.disabled = !L.running; s.classList.toggle('on', !!L.running); }
  var sv = $('logicSave');
  if (sv) {
    sv.title = L.running
      ? 'Программа запущена: параметры и позиции сохраняются автоматически; структурные правки — после остановки'
      : 'Сохранить схему в NVS — переживёт перезагрузку платы';
  }
}

function logicLocked() {
  if (L.running) {
    toast('Логика запущена', 'Остановите программу для внесения изменения', 'warn');
    return true;
  }
  return false;
}

/* ---------- «живые» правки на запущенной программе ----------------------------
 * Политика:
 *   - перемещение блоков, переименование, параметры (кроме пина/подтяжки),
 *     точки графика, приборы, калибровка, «Сброс» ПИ — применяются сразу и
 *     сохраняются в NVS без остановки программы (POST /api/logic/live);
 *   - добавление/удаление блоков и связей, очистка, смена пина/подтяжки —
 *     требуют остановки (уведомление «Остановите программу для внесения изменения»).
 * Полное сохранение (/api/logic) сбрасывает состояние блоков, поэтому на
 * запущенной программе оно не выполняется. */
function paramPinLocked(blk, key) {
  var t = blk.type;
  if (t === LG.INPUT) return key === 'a' || key === 'b';   /* пин / подтяжка */
  if (t === LG.OUTPUT || t === LG.ADC_IN || t === LG.ANALOG_OUT ||
      t === LG.DAC8 || t === LG.ANALOG_RAW || t === LG.THERMO) return key === 'a';   /* пин / ЦАП / 1-Wire */
  return false;
}

function liveBlockJson(i) {
  var b = L.blocks[i];
  return { id: i, type: b.type, x: b.x, y: b.y, a: b.a, b: b.b, c: b.c, d: b.d, e: b.e,
           name: b.name || '', s1: b.s1 || '', s2: b.s2 || '', s3: b.s3 || '', s4: b.s4 || '' };
}

function queueLive(i) {
  if (!L.running || i < 0 || i >= L.blocks.length) return;
  if (smsAsciiBadBlock(L.blocks[i])) {
    var qnow = Date.now();
    if (qnow - smsAsciiWarnAt > 1200) {
      smsAsciiWarnAt = qnow;
      toast('Недопустимый текст SMS', 'Только латиница, цифры и ASCII-символы — изменение не применено.', 'bad');
    }
    return;
  }
  L.livePending[i] = true;
  if (L.liveTimer) clearTimeout(L.liveTimer);
  L.liveTimer = setTimeout(flushLive, 300);
}

function takeLiveBatch() {
  if (L.liveTimer) { clearTimeout(L.liveTimer); L.liveTimer = null; }
  var out = [];
  for (var k in L.livePending) {
    if (!Object.prototype.hasOwnProperty.call(L.livePending, k)) continue;
    var i = Number(k);
    if (i >= 0 && i < L.blocks.length) out.push(liveBlockJson(i));
  }
  L.livePending = {};
  return out;
}

function flushLive() {
  var blocks = takeLiveBatch();
  if (!blocks.length) return Promise.resolve();
  return fetch('/api/logic/live', {
    method: 'POST', cache: 'no-store',
    headers: { 'Content-Type': 'application/json', 'Accept': 'application/json' },
    body: JSON.stringify({ blocks: blocks })
  }).then(function (r) {
    return r.json().catch(function () { return {}; }).then(function (b) {
      if (!r.ok || b.ok === false) throw new Error(b.error || ('HTTP ' + r.status));
      L.dirty = false;
    });
  }).catch(function (e) {
    L.dirty = true;
    toast('Не применено', e.message, 'bad');
  });
}

function logicBlockDiffers(a, b) {
  if (!a || !b) return true;
  return a.x !== b.x || a.y !== b.y || a.a !== b.a || a.b !== b.b || a.c !== b.c ||
         a.d !== b.d || a.e !== b.e || (a.name || '') !== (b.name || '') ||
         (a.s1 || '') !== (b.s1 || '') || (a.s2 || '') !== (b.s2 || '') ||
         (a.s3 || '') !== (b.s3 || '') || (a.s4 || '') !== (b.s4 || '');
}

/* Можно ли применить снимок истории на запущенной программе: та же структура
 * (блоки/связи/типы/пины/подтяжки) — тогда меняются только «живые» параметры. */
function logicSameStructure(blocks, wires) {
  if (!blocks || blocks.length !== L.blocks.length || !wires || wires.length !== L.wires.length) {
    return false;
  }
  for (var i = 0; i < blocks.length; i++) {
    var a = blocks[i], b = L.blocks[i];
    if (a.type !== b.type) return false;
    if (paramPinLocked(b, 'a') && a.a !== b.a) return false;
    if (b.type === LG.INPUT && Number(a.b) !== Number(b.b)) return false;
  }
  for (var w = 0; w < wires.length; w++) {
    var p = wires[w], q = L.wires[w];
    if (p.from !== q.from || p.fromPort !== q.fromPort ||
        p.to !== q.to || p.toPort !== q.toPort) return false;
  }
  return true;
}

function post(url, label) {
  fetch(url, { method: 'POST' }).then(function (r) { return r.json(); })
    .then(function (b) {
      if (b.ok === false) toast(label, b.error || 'ошибка', 'bad');
      else { toast(label, 'Готово', 'ok'); loadLogic(); }
    })
    .catch(function () { toast(label, 'нет связи', 'bad'); });
}

/* Радиус петли разворота R: хранится в NVS платы (/api/settings/ui),
 * при входе на страницу читается, при вводе сохраняется. */
function loadLoopR() {
  fetch('/api/settings/ui', { cache: 'no-store' }).then(function (r) { return r.json(); })
    .then(function (d) {
      var v = Number(d && d.loopR);
      if (v >= 5 && v <= 200) WIRE_LOOP_R = v;
      var f = $('wireLoopR');
      if (f) f.value = WIRE_LOOP_R;
      renderWires();
    })
    .catch(function () {});
}

/* ---------------------------------------------------------------- привязка обработчиков */
function bindLogicUI() {
  if (L.bound) return;
  L.bound = true;

  renderPalette();
  if ($('logicUndo')) $('logicUndo').addEventListener('click', undoLogic);
  if ($('logicRedo')) $('logicRedo').addEventListener('click', redoLogic);
  function togglePalette() {
    var p = $('logicPalette');
    if (p) p.classList.toggle('collapsed');
    var col = !!(p && p.classList.contains('collapsed'));
    if ($('logicPaletteToggle')) $('logicPaletteToggle').classList.toggle('on', col);
    if ($('logicPaletteToggle2')) $('logicPaletteToggle2').classList.toggle('on', col);
  }
  if ($('logicPaletteToggle')) $('logicPaletteToggle').addEventListener('click', togglePalette);
  if ($('logicPaletteToggle2')) $('logicPaletteToggle2').addEventListener('click', togglePalette);
  if ($('logicFullscreen')) $('logicFullscreen').addEventListener('click', toggleLogicFullscreen);
  if ($('logicGridV')) $('logicGridV').addEventListener('click', function () { toggleLogicGrid('v'); });
  if ($('logicGridH')) $('logicGridH').addEventListener('click', function () { toggleLogicGrid('h'); });
  if ($('logicGridStep')) $('logicGridStep').addEventListener('change', function () {
    var f = $('logicGridStep');
    var v = Math.round(Number(f.value));
    if (!isFinite(v) || v < 1) v = gridDefaultStep();
    if (v > 4000) v = 4000;
    f.value = v;
    LG_GRID.step = v;
    updateGridOverlay();
    /* Если сетка включена — блоки сразу перевыравниваются по новому шагу. */
    if (LG_GRID.v || LG_GRID.h) alignLogicGrid();
  });
  if ($('wireLoopR')) $('wireLoopR').addEventListener('change', function () {
    var f = $('wireLoopR');
    var r = Math.round(Number(f.value));
    if (!isFinite(r)) r = WIRE_LOOP_R;
    r = Math.max(5, Math.min(200, r));
    f.value = r;
    WIRE_LOOP_R = r;
    renderWires();
    api('/api/settings/ui', { loopR: r }).catch(function (e) {
      toast('Радиус петли', e.message || 'не сохранено', 'bad');
    });
  });
  if ($('logicSave')) $('logicSave').addEventListener('click', saveLogic);
  if ($('logicRun')) $('logicRun').addEventListener('click', function () {
    if (L.running) {
      /* Вторая функция «Пуск» на запущенной программе — сброс рабочих
       * состояний (ПИ, защёлки, пульты, сохраняемые устройства) в исходное. */
      post('/api/logic/reset', 'Сброс состояний');
      return;
    }
    if (!phoneGuard() || !smsAsciiGuard()) return;
    var go = function () { L.running = true; syncRunButtons(); clearScopeHist(); selectBlock(L.selected); post('/api/logic/run', 'Пуск'); };
    if (L.dirty) saveLogic().then(go); else go();
  });
  if ($('logicStop')) $('logicStop').addEventListener('click', function () {
    var doStop = function () { L.running = false; syncRunButtons(); clearScopeHist(); selectBlock(L.selected); post('/api/logic/stop', 'Стоп'); };
    /* Несохранённые живые правки сначала отправляем, иначе их съест Стоп. */
    if (Object.keys(L.livePending).length) flushLive().then(doStop); else doStop();
  });
  if ($('logicClear')) $('logicClear').addEventListener('click', function () {
    if (logicLocked()) return;
    if (!window.confirm('Удалить всю схему?')) return;
    pushHistory();
    post('/api/logic/clear', 'Очистка');
  });
  if ($('logicEditClose')) $('logicEditClose').addEventListener('click', function () { selectBlock(-1); });

  var canvas = $('logicCanvas');
  if (canvas) {
    L.canvasCursor = { x: 160, y: 80 };
    /* ---- Автопрокрутка холста при перетаскивании блока / протягивании связи ----
     * Если курсор у края (или за краем) холста, пока зажата кнопка мыши, холст
     * плавно едет в сторону курсора. Скорость растёт от 0 у внутренней границы
     * зоны до AS_MAX на самом краю и дальше; шаг — по времени кадра. */
    var AS_EDGE = 56;     /* ширина зоны автопрокрутки у края холста, px */
    var AS_MAX = 900;     /* максимальная скорость прокрутки, px/с */
    var asAccX = 0, asAccY = 0, asLastTs = 0;
    L.autoscroll = null;

    function asSpeed(v, size) {
      if (v < AS_EDGE) return -Math.min(1, (AS_EDGE - v) / AS_EDGE);
      if (v > size - AS_EDGE) return Math.min(1, (v - (size - AS_EDGE)) / AS_EDGE);
      return 0;
    }

    function autoScrollTick(ts) {
      L.autoscroll = null;
      if (!L.drag && !(L.connect && L.connect.drag)) { asAccX = asAccY = 0; asLastTs = 0; return; }
      if (!L.pointer) return;
      var r = canvas.getBoundingClientRect();
      var fx = asSpeed(L.pointer.clientX - r.left, r.width);
      var fy = asSpeed(L.pointer.clientY - r.top, r.height);
      if (fx === 0 && fy === 0) { asAccX = asAccY = 0; asLastTs = 0; return; }
      var dt = asLastTs ? Math.min(0.05, Math.max(0.008, (ts - asLastTs) / 1000)) : 0.016;
      asLastTs = ts;
      asAccX += fx * AS_MAX * dt;
      asAccY += fy * AS_MAX * dt;
      var dx = Math.trunc(asAccX), dy = Math.trunc(asAccY);
      asAccX -= dx; asAccY -= dy;
      if (dx !== 0 || dy !== 0) {
        var sl = canvas.scrollLeft, st = canvas.scrollTop;
        canvas.scrollLeft = sl + dx;
        canvas.scrollTop = st + dy;
        if (canvas.scrollLeft !== sl || canvas.scrollTop !== st) {
          /* Мировая точка под курсором сместилась вместе с прокруткой. */
          var p = canvasPos(L.pointer);
          if (L.connect && L.connect.drag) {
            L.connect.mx = p.x; L.connect.my = p.y;
            renderWires();
          } else if (L.drag) {
            L.blocks[L.drag.i].x = Math.max(0, gridSnapX(p.x - L.drag.ox));
            L.blocks[L.drag.i].y = Math.max(0, gridSnapY(p.y - L.drag.oy));
            L.drag.moved = true;
            renderCanvas();
          }
        }
      }
      L.autoscroll = requestAnimationFrame(autoScrollTick);
    }

    function autoScrollKick() {
      if (L.autoscroll !== null && L.autoscroll !== undefined) return;
      asLastTs = 0;
      L.autoscroll = requestAnimationFrame(autoScrollTick);
    }

    function autoScrollStop() {
      if (L.autoscroll !== null && L.autoscroll !== undefined) cancelAnimationFrame(L.autoscroll);
      L.autoscroll = null; asAccX = asAccY = 0; asLastTs = 0;
    }

    document.addEventListener('pointerdown', function (e) {
      L.pointer = { clientX: e.clientX, clientY: e.clientY };
      setTimeout(function () { if (L.drag || (L.connect && L.connect.drag)) autoScrollKick(); }, 0);
    }, true);
    document.addEventListener('pointermove', function (e) {
      L.pointer = { clientX: e.clientX, clientY: e.clientY };
      if (L.drag || (L.connect && L.connect.drag)) autoScrollKick();
    });
    document.addEventListener('pointerup', autoScrollStop);
    document.addEventListener('pointercancel', autoScrollStop);
    window.addEventListener('blur', autoScrollStop);

    canvas.addEventListener('mousemove', function (e) {
      var r = canvas.getBoundingClientRect();
      L.canvasCursor = { x: e.clientX - r.left + canvas.scrollLeft, y: e.clientY - r.top + canvas.scrollTop };
    });
    /* Перетаскивание блока из библиотеки на холст: блок появляется, как только
     * указатель входит на холст, а затем следует за мышью. */
    document.addEventListener('pointermove', function (e) {
      if (!L.paletteDrag) return;
      var r = canvas.getBoundingClientRect();
      if (e.clientX >= r.left && e.clientX <= r.right && e.clientY >= r.top && e.clientY <= r.bottom) {
        var cx = e.clientX - r.left + canvas.scrollLeft;
        var cy = e.clientY - r.top + canvas.scrollTop;
        if (!L.paletteDrag.started) {
          var t = L.paletteDrag.type;
          L.paletteDrag = null;
          addBlock(t, cx, cy);
          var idx = L.blocks.length - 1;
          L.drag = { i: idx, ox: blockW(t) / 2, oy: 40, moved: true };
          L.blocks[idx].x = Math.max(0, gridSnapX(cx - blockW(t) / 2));
          L.blocks[idx].y = Math.max(0, gridSnapY(cy - 40));
        }
      }
    });
    document.addEventListener('pointerup', function () {
      if (!L.paletteDrag) return;
      var pd = L.paletteDrag;
      L.paletteDrag = null;
      addBlock(pd.type);   /* обычный клик без входа на холст: по центру */
    });
    canvas.addEventListener('pointerdown', function (e) {
      var port = e.target.closest('.lg-port');
      if (port) {
        if (logicLocked()) return;
        if (port.classList.contains('out')) {
          var p = canvasPos(e);
          L.connect = { from: Number(port.dataset.out), fromPort: Number(port.dataset.op), drag: true, mx: p.x, my: p.y };
          renderWires();
          e.preventDefault();
        }
        return;
      }
      var block = e.target.closest('.lg-block');
      if (!block) {
        /* Щелчок по пустому месту или по связи — снять выделение блока и фокус:
         * нижняя панель параметров закрывается (раньше оставалась висеть). */
        if (L.selected >= 0) selectBlock(-1);
        return;
      }
      if (e.target.closest('.del') || e.target.closest('.lg-name') ||
          e.target.closest('select') || e.target.closest('input') || e.target.closest('label')) return;
      var bi = Number(block.dataset.i);
      /* Двигать блоки можно и на запущенной программе: позиция сохраняется
       * живьём и не влияет на выполнение. */
      var p = canvasPos(e);
      pushHistory();
      L.drag = { i: bi, ox: p.x - L.blocks[bi].x, oy: p.y - L.blocks[bi].y, moved: false };
    });

    document.addEventListener('pointermove', function (e) {
      if (L.connect && L.connect.drag) {
        var p = canvasPos(e);
        L.connect.mx = p.x; L.connect.my = p.y;
        renderWires();
      } else if (L.drag) {
        var q = canvasPos(e);
        L.blocks[L.drag.i].x = Math.max(0, gridSnapX(q.x - L.drag.ox));
        L.blocks[L.drag.i].y = Math.max(0, gridSnapY(q.y - L.drag.oy));
        L.drag.moved = true;
        renderCanvas();
      }
    });

    document.addEventListener('pointerup', function (e) {
      if (L.connect && L.connect.drag) {
        var port = e.target.closest('.lg-port.in');
        if (port) addWireConn(L.connect.from, L.connect.fromPort, Number(port.dataset.in), Number(port.dataset.ip));
        L.connect = null;
        renderCanvas();
      } else if (L.drag) {
        if (!L.drag.moved) selectBlock(L.drag.i);
        else if (L.running) queueLive(L.drag.i);
        else L.dirty = true;
        L.drag = null;
      }
    });
  }

  document.addEventListener('input', function (e) {
    var t = e.target;
    if (t.classList && t.classList.contains('lg-name')) {
      var nbi = Number(t.dataset.bi);
      L.blocks[nbi].name = t.value;
      if (L.running) queueLive(nbi); else L.dirty = true;
    }
  });

  function applyLogicParam(t) {
    var k = t.getAttribute && t.getAttribute('data-k');
    if (!k) return;
    var blk = t.closest('.lg-block');
    var idx = blk ? Number(blk.dataset.i) : L.selected;
    if (idx < 0 || idx >= L.blocks.length) return;
    var blkNow = L.blocks[idx];
    if (k === 'a' && (blkNow.type === LG.COUNTER || blkNow.type === LG.AND ||
        blkNow.type === LG.OR || blkNow.type === LG.XOR ||
        blkNow.type === LG.NAND || blkNow.type === LG.NOR)) {
      var nextCand = Number(t.value);
      if (isFinite(nextCand) && logicChangeBlocked(idx, { type: blkNow.type, a: nextCand })) {
        toast('Нельзя изменить', 'К уменьшаемым входам или выходам подключены связи. Сначала отключите их.', 'warn');
        t.value = String(blkNow.a);
        return;
      }
    }
    if (k === 'de') L.blocks[idx].d = (L.blocks[idx].d & 1) | (Number(t.value) << 1);
    else if (k === 'ct') L.blocks[idx].c = (L.blocks[idx].c & 1) | Number(t.value);
    else if (k === 'cl') L.blocks[idx].c = (L.blocks[idx].c & ~1) | Number(t.value);
    else if (k === 's1' || k === 's2' || k === 's3' || k === 's4') L.blocks[idx][k] = t.value;
    else if (t.dataset && t.dataset.dowbit !== undefined) {
      var bit = Number(t.dataset.dowbit);
      var cur = L.blocks[idx].b || 0;
      if (t.checked) cur |= (1 << bit); else cur &= ~(1 << bit);
      L.blocks[idx].b = cur;
    }
    else if (t.type === 'checkbox') {
      L.blocks[idx][k] = t.checked ? 1 : 0;
    }
    else if (t.type === 'time') {
      var tp = (t.value || '').split(':');
      L.blocks[idx][k] = ((Number(tp[0]) || 0) * 60) + (Number(tp[1]) || 0);
    }
    else if (t.dataset && t.dataset.minsec !== undefined) {
      var ms = (t.value || '').split(':');
      var hh2 = Math.max(0, Number(ms[0]) || 0);
      var mm2 = Math.max(0, Math.min(59, Number(ms[1]) || 0));
      var ss2 = Math.max(0, Math.min(59, Number(ms[2]) || 0));
      L.blocks[idx][k] = Math.min(86400, hh2 * 3600 + mm2 * 60 + ss2);
    }
    else {
      var nv = Number(t.value);
      if (isNaN(nv)) nv = 0;
      L.blocks[idx][k] = nv;
    }
    if (L.blocks[idx].type === LG.GENERATOR && L.blocks[idx].b > L.blocks[idx].a) {
      L.blocks[idx].b = L.blocks[idx].a;
      if (k === 'b' && t.type === 'number') t.value = String(L.blocks[idx].b);
    }
    if (!L.running) L.dirty = true;   /* на запущенной сохраняется живьём (queueLive) */
    clearScopeHist();
  }

  function applyGraphPoint(t) {
    var bi = Number(t.dataset.bi);
    var r = Number(t.dataset.gp);
    if (bi < 0 || bi >= L.blocks.length) return;
    var blk = L.blocks[bi];
    var pts = graphParse(blk.s2);
    while (pts.length <= r) pts.push({ x: 0, y: 0 });
    if (t.classList.contains('gp-x')) pts[r].x = Number(t.value) || 0;
    else pts[r].y = Number(t.value) || 0;
    blk.s2 = graphSerial(pts);
    if (!L.running) L.dirty = true;
  }

  document.addEventListener('input', function (e) {
    var t = e.target;
    if (t.classList && (t.classList.contains('gp-x') || t.classList.contains('gp-y'))) {
      /* Снимок истории — до первого ввода: иначе отмена набранного значения
       * вернёт уже изменённое состояние (applyGraphPoint применяется по input). */
      if (!t.dataset.lgHist) {
        pushHistory();
        t.dataset.lgHist = '1';
      }
      applyGraphPoint(t);   /* живьём, без перерисовки */
      if (L.running) queueLive(Number(t.dataset.bi));
      return;
    }
    if (!t.getAttribute || !t.getAttribute('data-k')) return;
    if (t.tagName === 'SELECT' || t.type === 'checkbox') return;  /* это обрабатывается в обработчике change */
    if (t.dataset && t.dataset.dtmf !== undefined) {
      /* Поле DTMF: только цифры, * и #. */
      var clean = t.value.replace(/[^0-9*#]/g, '');
      if (clean !== t.value) {
        t.value = clean;
      }
    }
    if (t.dataset && t.dataset.smsAscii !== undefined) {
      /* SMS-блок: кириллица/любые не-ASCII не вводятся. */
      var smsClean = smsAsciiClean(t.value);
      if (smsClean !== t.value) {
        t.value = smsClean;
        t.classList.remove('invalid');
        var smsNow = Date.now();
        if (smsNow - smsAsciiWarnAt > 1200) {
          smsAsciiWarnAt = smsNow;
          toast('Только латиница/ASCII', 'В исходящей SMS кириллица недопустима — символ не введён.', 'warn');
        }
      }
    }
    var phoneBad = false;
    if (t.dataset && t.dataset.phone !== undefined) {
      /* Номер: подсветка; значение применяем, сохранение/пуск проверит phoneGuard. */
      phoneBad = !phoneMark(t, t.dataset.phone === '1');
    }
    if (t.type === 'number') {
      var numNow = Number(t.value);
      var minNow = t.min !== '' ? Number(t.min) : -Infinity;
      var maxNow = t.max !== '' ? Number(t.max) : Infinity;
      if (t.value.trim() === '' || !isFinite(numNow) || numNow < minNow || numNow > maxNow) {
        t.classList.add('invalid');
        return;   /* не применяем недопустимое значение, ждём завершения ввода */
      }
      t.classList.remove('invalid');
    }
    var blk = t.closest('.lg-block');
    var idx = blk ? Number(blk.dataset.i) : L.selected;
    if (idx >= 0 && idx < L.blocks.length && L.running &&
        paramPinLocked(L.blocks[idx], t.getAttribute('data-k'))) {
      return;   /* пин/подтяжка — только с остановкой */
    }
    /* Снимок истории — до первого ввода (а не по change, когда значение уже
     * применено): так «Отменить» возвращает прежнее число/текст. */
    if (!t.dataset.lgHist) {
      pushHistory();
      t.dataset.lgHist = '1';
    }
    applyLogicParam(t);   /* только живое значение, без перерисовки, чтобы ввод оставался плавным */
    if (L.running && !phoneBad) queueLive(idx);
  });

  document.addEventListener('change', function (e) {
    var t = e.target;
    if (t.hasAttribute && t.hasAttribute('data-anl-freeze')) {
      var bf = Number(t.dataset.bi);
      if (bf >= 0 && bf < L.blocks.length) {
        L.blocks[bf].d = t.checked ? 1 : 0;
        if (L.running) queueLive(bf); else L.dirty = true;
      }
      return;
    }
    if (t.classList && (t.classList.contains('gp-x') || t.classList.contains('gp-y'))) {
      if (!t.dataset.lgHist) pushHistory();
      delete t.dataset.lgHist;
      applyGraphPoint(t);
      if (L.running) queueLive(Number(t.dataset.bi));
      renderCanvas();
      selectBlock(L.selected);
      return;
    }
    if (t.hasAttribute && t.hasAttribute('data-scope-unit')) {
      var bi2 = Number(t.dataset.bi);
      var key2 = Number(t.dataset.scopeUnit);
      if (bi2 >= 0 && bi2 < L.blocks.length) {
        var cc2 = scopeChannel(L.blocks[bi2], key2);
        var code2 = scopePackCode(cc2.fmt, Number(t.value));
        if (key2 === 0) L.blocks[bi2].a = code2;
        else L.blocks[bi2].b = code2;
        if (L.running) queueLive(bi2); else L.dirty = true;
        renderCanvas();
        clearScopeHist();
      }
      return;
    }
    if (t.hasAttribute && t.hasAttribute('data-scope-fmt')) {
      var bif = Number(t.dataset.bi);
      var chf = Number(t.dataset.scopeFmt);
      if (bif >= 0 && bif < L.blocks.length) {
        var ccf = scopeChannel(L.blocks[bif], chf);
        var codef = scopePackCode(Number(t.value), ccf.unit);
        if (chf === 0) L.blocks[bif].a = codef;
        else L.blocks[bif].b = codef;
        if (L.running) queueLive(bif); else L.dirty = true;
        renderCanvas();
        clearScopeHist();
      }
      return;
    }
    if (t.hasAttribute && t.hasAttribute('data-scope-bound')) {
      var bi3 = Number(t.dataset.bi);
      var idx3 = Number(t.dataset.scopeBound);
      if (bi3 >= 0 && bi3 < L.blocks.length) {
        var bb = L.blocks[bi3];
        var bd3 = scopeParseBounds(bb.s2);
        var ch3 = idx3 % 2;
        bd3[idx3] = scopeFromInput(Number(t.value) || 0, scopeChannel(bb, ch3));
        bb.s2 = scopeSerialBounds(bd3);
        if (L.running) queueLive(bi3); else L.dirty = true;
        clearScopeHist();
      }
      return;
    }
    if (t.hasAttribute && t.hasAttribute('data-scope-time')) {
      var bi4 = Number(t.dataset.bi);
      if (bi4 >= 0 && bi4 < L.blocks.length) {
        L.blocks[bi4].c = Number(t.value);
        if (L.running) queueLive(bi4); else L.dirty = true;
        if (L.blocks[bi4].type === LG.ANALYZER) {
          L.anlHist[bi4] = { h1: [], h2: [], h3: [], h4: [] };
          analyzerDraw(bi4, L.anlHist[bi4]);
        } else {
          L.scopeHist[bi4] = { h1: [], h2: [] };   /* очистка истории при смене шкалы */
          scopeDraw(bi4, L.scopeHist[bi4]);
        }
        recomputeScopePoll();
      }
      return;
    }
    if (!t.getAttribute || !t.getAttribute('data-k')) return;
    if (t.dataset && t.dataset.smsAscii !== undefined) {
      var smsCh = smsAsciiClean(t.value);
      if (smsCh !== t.value) {
        t.value = smsCh;
        toast('Только латиница/ASCII', 'Кириллица и не-ASCII символы в SMS запрещены.', 'warn');
      }
      t.classList.remove('invalid');
    }
    var blk2 = t.closest('.lg-block');
    var idx2 = blk2 ? Number(blk2.dataset.i) : L.selected;
    if (idx2 >= 0 && idx2 < L.blocks.length && L.running &&
        paramPinLocked(L.blocks[idx2], t.getAttribute('data-k'))) {
      toast('Логика запущена', 'Остановите программу для внесения изменения', 'warn');
      selectBlock(L.selected);   /* вернуть показанное значение */
      return;
    }
    if (t.type === 'number') {
      var numFix = Number(t.value);
      var minFix = t.min !== '' ? Number(t.min) : -Infinity;
      var maxFix = t.max !== '' ? Number(t.max) : Infinity;
      if (t.value.trim() === '' || !isFinite(numFix)) numFix = isFinite(minFix) ? minFix : 0;
      if (numFix < minFix) numFix = minFix;
      if (numFix > maxFix) numFix = maxFix;
      t.value = String(numFix);
      t.classList.remove('invalid');
    }
    if (!t.dataset.lgHist) pushHistory();   /* для полей ввода снимок уже сделан по input */
    delete t.dataset.lgHist;
    var phoneBad2 = false;
    if (t.dataset && t.dataset.phone !== undefined) {
      phoneBad2 = !phoneMark(t, t.dataset.phone === '1');
    }
    applyLogicParam(t);
    if (L.running && !phoneBad2) queueLive(idx2);
    renderCanvas();
    selectBlock(L.selected);
    if (phoneBad2) {
      toast('Неверный номер', PHONE_HINT, 'warn');
    }
  });

  window.addEventListener('resize', function () {
    if (S.view === 'logic') renderCanvas();   /* холст изменил размер — подгоняем мир */
  });

  document.addEventListener('click', function (e) {
    var t = e.target;
    var x = t.closest('.lg-x');
    if (x) {
      if (logicLocked()) return;
      pushHistory();
      L.wires.splice(Number(x.dataset.delw), 1);
      L.wireSel = -1;
      L.wireSelXY = null;
      L.dirty = true;
      renderWires();
      return;
    }
    var w = t.closest('path.wire-hit');
    if (w && w.dataset.wi !== undefined) {
      var wi = Number(w.dataset.wi);
      if (L.wireSel === wi) {
        L.wireSel = -1;
        L.wireSelXY = null;
      } else {
        L.wireSel = wi;
        var wp = canvasPos(e);
        L.wireSelXY = { x: wp.x, y: wp.y };
      }
      renderWires();
      return;
    }
    if (t.dataset && t.dataset.del !== undefined) {
      if (logicLocked()) return;
      removeBlock(Number(t.dataset.del));
      selectBlock(-1);
      renderCanvas();
    }
    /* Клик в любом другом месте снимает выделение провода. */
    if (L.wireSel !== -1) {
      L.wireSel = -1;
      L.wireSelXY = null;
      renderWires();
    }
  });
}

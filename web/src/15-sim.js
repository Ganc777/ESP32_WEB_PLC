/* tcalldash — страница «SIM-модуль»: T-Call V1.4 + SIM800L.
 * Контракт: docs/API-MODEM.md. Строки от модема (SMS, USSD, тело HTTP,
 * AT-лог) попадают в DOM только через textContent: в них бывают < и &. */
'use strict';

var SIM = {
  data: null,
  timer: null,
  bound: false,
  acting: false,
  offline: false,
  smsSig: '',
  logSeq: null,
  apnLoaded: false,
  speedLoaded: false,
  gprsCheckLoaded: false,
  maskCalls: false,   /* скрыть номера в журнале вызовов звёздочками */
  maskSms: false,     /* скрыть номера отправителей SMS звёздочками */
  lastCalls: [],
  lastSms: {},
  lastCallNumber: ''
};

/* Скрыть номер звёздочками: оставляем последние две цифры, остальное — «*».
 * Нужно, чтобы показать журнал на скриншоте/при показе, не светя номера. */
function simMaskPhone(s) {
  var str = String(s || '');
  var total = (str.match(/\d/g) || []).length;
  if (total < 3) return str;
  var keepFrom = total - 2;
  var n = 0;
  return str.replace(/\d/g, function (d) {
    n++;
    return n <= keepFrom ? '*' : d;
  });
}

/* Подсказка под плашкой для каждого состояния модема (state по контракту). */
var SIM_STATE_HINT = {
  0: 'Нажмите «Включить», чтобы подать питание на модем.',
  1: 'Идёт включение питания — это занимает несколько секунд.',
  2: 'Модем инициализируется, идёт опрос AT-команд.',
  3: '',
  4: 'Вставьте SIM-карту в слот и нажмите «Проверить».',
  5: 'Проверьте антенну и покрытие 2G, затем нажмите «Перезапуск».',
  6: 'Проверьте питание и нажмите «Перезапуск»; если не помогло — «Сброс RST».'
};

/* ---------- маленькие помощники ---------- */
function simText(id, value) {
  var el = $(id);
  if (!el) return;
  el.textContent = (value === undefined || value === null || value === '') ? '—' : String(value);
}

function simPill(id, text, kind) {
  var el = $(id);
  if (!el) return;
  el.className = 'pill' + (kind ? ' ' + kind : '');
  el.textContent = text;
}

function simBars(id, level) {
  var el = $(id);
  if (!el) return;
  el.setAttribute('data-level', String(clamp(Number(level) || 0, 0, 5)));
}

/* ---------- опрос только на активной странице ---------- */
/* ---------- чип SIM в шапке ----------
 * The SIM page polls /api/modem every second, but the header must show the card
 * state on every page: a short poll keeps the chip alive without loading the
 * full 6 KiB document more often than needed. */
function simChipState(m) {
  var st = Number(m.state) || 0;
  var sim = m.sim || {}, net = m.net || {};
  var call = m.call || {};
  if (Number(call.state) === 2) {
    return { text: 'Звонок' + (call.number ? ' ' + call.number : ''), cls: 'bad call-flash', dot: 'bad pulse' };
  }
  if (st === 0) return { text: 'Модем выкл', cls: 'warn', dot: 'warn' };
  if (st === 1 || st === 2) return { text: 'Модем запуск', cls: 'warn', dot: 'warn' };
  if (st === 6) return { text: 'Модем ошибка', cls: 'bad', dot: 'bad' };
  if (st === 4 || !sim.ready) return { text: 'Нет SIM', cls: 'bad', dot: 'bad' };
  if (sim.pin && sim.pin !== 'READY') return { text: 'SIM ' + sim.pin, cls: 'warn', dot: 'warn' };
  var reg = Number(net.reg) || 0;
  if (reg === 1 || reg === 5) {
    /* Сеть оператора: имя + индикатор уровня (как у Wi-Fi), без значения в дБ. */
    var level = rssiLevel(Number(net.dbm) || 0);
    return { html: esc(net.operator || 'Сеть') + ' · ' + signalBars(level), cls: 'ok', dot: 'ok' };
  }
  if (reg === 2 || reg === 0) return { text: 'Поиск сети', cls: 'warn', dot: 'warn' };
  return { text: 'Нет сети', cls: 'bad', dot: 'bad' };
}

/* The power chip reflects the modem RAIL (GPIO23 level), not the AT handshake:
 * the module can be powered while its UART is silent, and that is exactly the
 * state the operator needs to see. */
function simRailOn(m) {
  if (!m) return false;
  var lvl = m.pins && m.pins.level ? m.pins.level.power : undefined;
  if (lvl === 0 || lvl === 1) return lvl === 1;
  return !!m.powered;
}

function updateSimChip(m) {
  var chip = $('chipSim');
  if (!chip || !m) return;
  S.modem = m;
  var s = simChipState(m);
  chip.className = 'chip ' + (s.cls || '');
  var dot = $('chipSimDot');
  if (dot) dot.className = 'dot ' + (s.dot || '');
  var txt = $('chipSimText');
  if (txt) {
    if (s.html) txt.innerHTML = s.html; else txt.textContent = s.text || '';
  }
  var sim = m.sim || {}, net = m.net || {};
  chip.title = 'SIM: ' + (m.stateText || '—') +
    (sim.pin ? ' · ' + sim.pin : '') +
    (net.operator ? ' · ' + net.operator : '') +
    (net.dbm !== undefined ? ' · ' + net.dbm + ' dBm' : '') +
    (net.csq !== undefined ? ' · CSQ ' + net.csq : '');
}

function pollSimChip() {
  /* On the SIM page its own 1 s poll already updates the chip. */
  if (S.view === 'sim') return;
  fetchJSON('/api/modem').then(function (m) {
    updateSimChip(m);
  }).catch(function () {
    var chip = $('chipSim');
    if (chip) chip.className = 'chip bad';
    var txt = $('chipSimText');
    if (txt) txt.textContent = 'SIM ?';
  });
}

function loadSimInputs() {
  return fetchJSON('/api/settings/inputs').then(function (a) {
    if ($('simCallInput') && a.dial) $('simCallInput').value = a.dial;
    if ($('simUssdCode') && a.ussd) $('simUssdCode').value = a.ussd;
    if ($('simSmsTo') && a.smsTo) $('simSmsTo').value = a.smsTo;
    phoneMark($('simCallInput'), true);
    phoneMark($('simSmsTo'), true);
  }).catch(function () {});
}

function saveSimInputs() {
  simPostJSON('/api/settings/inputs', {
    dial: $('simCallInput') ? $('simCallInput').value.trim() : '',
    ussd: $('simUssdCode') ? $('simUssdCode').value.trim() : '',
    smsTo: $('simSmsTo') ? $('simSmsTo').value.trim() : ''
  }).catch(function () {});
}

/* Кириллица и любые не-ASCII символы в исходящей SMS не пройдут: SIM800L
 * в текстовом режиме их отклоняет. Подсвечиваем поле и показываем предупреждение. */
function simSmsCheckText() {
  var ta = $('simSmsText');
  if (!ta) return;
  var warn = $('simSmsTextWarn');
  var bad = /[^\x00-\x7F]/.test(ta.value);
  ta.classList.toggle('invalid', bad);
  if (warn) warn.hidden = !bad;
}

function simEnter() {
  bindSimUI();
  simPoll();
  if (!SIM.apnLoaded) loadSimApn(false);
  if (!SIM.speedLoaded) loadSimSpeed();
  if (!SIM.gprsCheckLoaded) loadSimGprsCheck();
  if (!SIM.inputsLoaded) { SIM.inputsLoaded = true; loadSimInputs(); }
  if (!SIM.timer) SIM.timer = setInterval(simPoll, 1000);
}

function simLeave() {
  if (SIM.timer) {
    clearInterval(SIM.timer);
    SIM.timer = null;
  }
}

function simPoll() {
  if (S.view !== 'sim') return;
  fetchJSON('/api/modem').then(function (m) {
    SIM.offline = false;
    renderSim(m);
  }).catch(function () {
    simRenderOffline();
  });
}

function simRenderOffline() {
  SIM.offline = true;
  var box = $('simBanner');
  if (box) box.className = 'sim-banner bad';
  simText('simBannerTitle', 'Нет связи с платой');
  simText('simBannerHint', 'Ответ /api/modem не получен. Проверьте Wi-Fi и питание — опрос повторяется каждую секунду.');
  simPill('simBannerPill', 'нет связи', 'bad');
}

/* ---------- баннер состояния ---------- */
function simRenderBanner(m) {
  var box = $('simBanner');
  if (!box) return;
  var st = Number(m.state) || 0;
  var kind = st === 3 ? 'ok' : (st === 4 || st === 6 ? 'bad' : (st === 0 ? 'info' : 'warn'));
  var title = st === 3 ? 'Модем готов' : ('Модем: ' + (m.stateText || 'состояние ' + st));
  var hint = SIM_STATE_HINT[st] || m.stateText || '';
  if (st === 3) {
    var parts = [];
    if (m.sim && m.sim.ready) parts.push('SIM-карта готова');
    if (m.net && m.net.operator) parts.push(m.net.operator);
    if (m.net && m.net.regText) parts.push(m.net.regText);
    if (m.net && m.net.tech) parts.push(m.net.tech);
    hint = parts.join(' · ') || 'модем отвечает на AT-команды';
  }
  box.className = 'sim-banner ' + kind;
  simText('simBannerTitle', title);
  simText('simBannerHint', hint);
  var busy = !!(m.busy);
  simPill('simBannerPill', busy ? 'модем занят' : (m.powered ? 'питание включено' : 'питание выключено'),
    busy ? 'info' : '');
}

/* ---------- страница ---------- */
function renderSim(m) {
  SIM.data = m;
  SIM.offline = false;
  updateSimChip(m);
  simRenderBanner(m);

  var sim = m.sim || {}, net = m.net || {}, hw = m.hw || {};
  var bat = m.bat || {}, pins = m.pins || {}, cnt = m.counters || {};

  /* KPI: состояние, сигнал, оператор, SIM, батарея */
  var st = Number(m.state) || 0;
  simText('kpiSimState', m.stateText || String(st));
  simText('kpiSimStateHint', m.busy ? 'выполняется операция' :
    (m.powered ? 'питание включено' : 'питание выключено'));

  var csq = Number(net.csq);
  var hasSignal = csq > 0 && csq !== 99;
  var dbm = hasSignal ? (Number(net.dbm) || (-113 + 2 * csq)) : null;
  simText('kpiSimSignal', dbm === null ? '—' : dbm + ' dBm');
  simBars('kpiSimBars', net.bars);
  simText('kpiSimSignalHint', hasSignal ?
    ('CSQ ' + csq + ' · BER ' + (net.ber === undefined ? '—' : net.ber)) :
    'CSQ 99 · нет сигнала');

  simText('kpiSimOperator', net.operator || '—');
  simText('kpiSimOperatorHint', (net.regText || '—') + (net.roaming ? ' · роуминг' : ''));

  simText('kpiSimCard', sim.ready ? 'готова' : 'нет карты');
  simText('kpiSimCardHint', 'PIN: ' + (sim.pin || '—'));

  var batValid = !!bat.valid;
  simText('kpiSimBat', batValid ? ((bat.pct === undefined || bat.pct === null) ? '—' : bat.pct + '%') : 'нет данных');
  simText('kpiSimBatHint', batValid ? ((bat.mv === undefined || bat.mv === null) ? '—' : bat.mv + ' мВ') : 'датчик не подключён');
  var batBar = $('kpiSimBatBar');
  if (batBar) {
    var batPct = batValid ? clamp(Number(bat.pct) || 0, 0, 100) : 0;
    batBar.firstElementChild.style.width = batPct + '%';
    batBar.className = 'bar' + (batValid && batPct < 15 ? ' bad' : (batValid && batPct < 30 ? ' warn' : ''));
  }

  /* Модем и питание */
  simText('simModel', hw.model);
  simText('simFw', hw.fw);
  simText('simFwModel', hw.model);
  simText('simFwRev', hw.fw);
  simText('simFwPill', hw.fw || '—');
  simText('simImei', hw.imei);
  simText('simImsi', sim.imsi);
  simText('simIccid', sim.iccid);
  simText('simPowerState', m.powered ? 'включён' : 'выключен');
  simPill('simPowerPill', m.powered ? 'включён' : 'выключен', m.powered ? 'ok' : '');
  var gpio = function (v) { return (v === undefined || v === null) ? '—' : 'GPIO' + v; };
  simText('simPinTx', gpio(pins.tx));
  simText('simPinRx', gpio(pins.rx));
  simText('simPinPower', gpio(pins.power));
  simText('simPinPwrkey', gpio(pins.pwrkey));
  simText('simPinRst', gpio(pins.rst));
  simText('simPinBat', gpio(pins.bat));
  /* Скорость, на которой модем реально отвечает: частая причина «нет ответа». */
  var uart = m.uart || {};
  simText('simPinBaud', uart.baud ? String(uart.baud) : '—');
  /* Питание платы: IP5306 найден на I2C и удерживает boost включённым. */
  var ip = m.ip5306 || {};
  simText('simIp5306', ip.present ? ('есть · ' + (ip.level < 0 ? '—' : ip.level + '/4')) : 'нет');
  simText('simCntCmds', cnt.cmds);
  simText('simCntErrors', cnt.errors);
  simText('simCntTimeouts', cnt.timeouts);
  simText('simCntRestarts', cnt.restarts);

  /* Сеть и регистрация */
  simText('simNetReg', (net.reg === undefined ? '—' : net.reg) + ' · ' + (net.regText || '—'));
  simText('simNetLac', net.lac);
  simText('simNetCid', net.cid);
  simText('simNetAttach', net.gprs ? 'есть' : 'нет');
  simText('simNetRoaming', net.roaming ? 'да' : 'нет');
  simText('simNetOperator', net.operator);
  simText('simNetTech', net.tech);
  simPill('simNetTechPill', net.tech || '—', net.tech && net.tech !== '—' ? 'info' : '');
  simText('simNetCsq', net.csq === undefined ? '—' : net.csq);
  simText('simNetBer', net.ber);
  simText('simNetDbm', dbm === null ? '—' : dbm + ' dBm');
  simBars('simNetBars', net.bars);
  simText('simNetBarsHint', clamp(Number(net.bars) || 0, 0, 5) + ' из 5');

  /* SMS */
  var sms = m.sms || {};
  var unread = Number(sms.unread) || 0;
  var smsState = Number(sms.state) || 0;
  if (smsState === 0) simPill('simSmsUnread', 'не загружены', '');
  else simPill('simSmsUnread', unread ? (unread + ' непрочитанных') : 'все прочитаны', unread ? 'warn' : 'ok');
  simPill('simSmsState', sms.stateText || '—',
    (smsState === 3 || smsState === 6) ? 'bad' :
    ((smsState === 2 || smsState === 5) ? 'ok' : ((smsState === 1 || smsState === 4) ? 'warn' : '')));
  var keep = Number(sms.keep) || 13;
  simText('simSmsUsed', (sms.used === undefined ? 0 : sms.used) + ' из ' + keep);
  simText('simSmsKeepNote', 'при получении SMS больше ' + keep + ' самое старое удаляется');
  renderSimSms(sms);
  var smsNote = $('simSmsSendNote');
  if (smsNote) {
    if (smsState === 6) smsNote.textContent = 'Ошибка модема: ' + (sms.stateText || 'отправка не удалась');
    else if (smsState === 4) smsNote.textContent = 'Модем отправляет сообщение…';
    else if (smsState === 5) smsNote.textContent = 'Отправлено: ' + (sms.stateText || 'готово');
    else smsNote.textContent = 'Отправка ставится в очередь модема; результат появится в состоянии выше.';
  }

  /* Звонки и USSD */
  var call = m.call || {};
  var callState = Number(call.state) || 0;
  simPill('simCallState', call.stateText || '—',
    callState === 3 ? 'ok' : (callState === 1 ? 'warn' : (callState === 2 ? 'warn' : (callState === 4 ? 'info' : ''))));
  simText('simCallCurrent', SIM.maskCalls ? simMaskPhone(call.number) : (call.number || '—'));
  SIM.lastCallNumber = call.number || '';
  simText('simCallMinutes', (Number(call.sec) || 0) + ' с');
  renderSimCalls(m.calls);

  var ussd = m.ussd || {};
  var ussdState = Number(ussd.state) || 0;
  simPill('simUssdState', ussd.stateText || '—',
    ussdState === 2 ? 'ok' : (ussdState === 3 ? 'bad' : (ussdState === 1 ? 'warn' : '')));
  var ussdOut = $('simUssdText');
  if (ussdOut) ussdOut.textContent = ussd.text || '—';

  /* Интернет (APN) и проверка HTTP */
  var g = m.gprs || {};
  var gState = Number(g.state) || 0;
  simPill('simGprsState', g.stateText || '—',
    gState === 2 ? 'ok' : (gState === 3 ? 'bad' : (gState === 1 ? 'warn' : '')));
  simText('simGprsStateText', g.stateText);
  simText('simGprsIp', g.ip);
  simText('simGprsAttached', g.attached ? 'да' : 'нет');
  simText('simGprsApnCurrent', g.apn);

  var h = m.http || {};
  var httpState = Number(h.state) || 0;
  simPill('simHttpState', h.stateText || '—',
    httpState === 2 ? 'ok' : (httpState === 3 ? 'bad' : (httpState === 1 ? 'warn' : '')));
  var speedBig = $('simSpeedKbps');
  if (speedBig) speedBig.textContent = fmtSpeed(Number(h.kbps) || 0);
  var meta = $('simSpeedMeta');
  if (meta) meta.textContent = (h.bytes && h.ms)
    ? (fmtBytes(h.bytes) + ' за ' + h.ms + ' мс · код ' + (h.code || '—'))
    : 'скачивается небольшой файл и замеряется время';

  /* Журнал AT */
  renderSimLog(m);
  simApplyBusy();
}

/* ---------- SMS ---------- */
function simCallRow(c) {
  var ts = String(c.ts || '');
  var parts = ts.split(' ');
  var mk = function (txt, cls) {
    var td = document.createElement('td');
    if (cls) td.className = cls;
    td.textContent = txt;
    return td;
  };
  var tr = document.createElement('tr');
  tr.appendChild(mk(parts[0] || '—'));
  tr.appendChild(mk(parts[1] || '—'));
  tr.appendChild(mk(SIM.maskCalls ? simMaskPhone(c.number) : (c.number || '—'), 'mono'));
  var dir = mk(Number(c.dir) === 1 ? '↓' : '↑', 'c');
  dir.title = Number(c.dir) === 1 ? 'входящий' : 'исходящий';
  tr.appendChild(dir);
  tr.appendChild(mk(c.dur ? (c.dur + ' с') : '—', 'r mono'));
  return tr;
}

function renderSimCalls(calls) {
  var rows = $('simCallRows');
  if (!rows) return;
  calls = calls || [];
  SIM.lastCalls = calls;
  var sig = (SIM.maskCalls ? 'M' : '') + JSON.stringify(calls);
  if (sig === SIM.callsSig) return;
  SIM.callsSig = sig;
  while (rows.firstChild) rows.removeChild(rows.firstChild);
  if (!calls.length) {
    var tr = document.createElement('tr');
    tr.className = 'empty-row';
    var td = document.createElement('td');
    td.colSpan = 5;
    td.textContent = 'Вызовов пока не было';
    tr.appendChild(td);
    rows.appendChild(tr);
    return;
  }
  for (var i = 0; i < calls.length; i++) rows.appendChild(simCallRow(calls[i] || {}));
}

function renderSimSms(sms) {
  var rows = $('simSmsRows');
  if (!rows) return;
  var items = sms.items || [];
  SIM.lastSms = sms;
  var sig = (SIM.maskSms ? 'M' : '') + String(sms.state) + '|' + JSON.stringify(items);
  if (sig === SIM.smsSig) return;
  SIM.smsSig = sig;

  while (rows.firstChild) rows.removeChild(rows.firstChild);
  if (!items.length) {
    var tr = document.createElement('tr');
    tr.className = 'empty-row';
    var td = document.createElement('td');
    td.colSpan = 5;
    td.textContent = 'SMS не загружены или список пуст';
    tr.appendChild(td);
    rows.appendChild(tr);
    simApplyBusy();
    return;
  }
  for (var i = 0; i < items.length; i++) rows.appendChild(simSmsRow(items[i]));
  simApplyBusy();
}

function simSmsRow(item) {
  var tr = document.createElement('tr');
  var unread = String(item.status || '').toUpperCase().indexOf('UNREAD') >= 0;
  if (unread) tr.className = 'unread';

  var td = document.createElement('td');
  td.className = 'mono';
  td.textContent = String(item.index === undefined ? '—' : item.index);
  tr.appendChild(td);

  td = document.createElement('td');
  td.className = 'nowrap sms-from';
  var who = document.createElement('span');
  who.textContent = SIM.maskSms ? simMaskPhone(item.from) : (item.from || '—');
  td.appendChild(who);
  if (unread) {
    var tag = document.createElement('span');
    tag.className = 'pill warn sms-new';
    tag.textContent = 'новое';
    td.appendChild(tag);
  }
  tr.appendChild(td);

  td = document.createElement('td');
  td.className = 'mono nowrap sms-ts';
  td.textContent = item.ts || '—';
  tr.appendChild(td);

  td = document.createElement('td');
  td.className = 'sms-text';
  var det = document.createElement('details');
  var sum = document.createElement('summary');
  var prev = document.createElement('span');
  prev.className = 'sms-preview';
  prev.textContent = item.text || '';
  sum.appendChild(prev);
  det.appendChild(sum);
  var full = document.createElement('div');
  full.className = 'sms-full';
  full.textContent = item.text || '';
  det.appendChild(full);
  td.appendChild(det);
  tr.appendChild(td);

  td = document.createElement('td');
  var act = document.createElement('div');
  act.className = 'actions';
  var read = document.createElement('button');
  read.type = 'button';
  read.className = 'btn small';
  read.textContent = 'Читать';
  read.setAttribute('data-sim-action', '');
  read.addEventListener('click', function () { simSmsRead(item.index, read); });
  var del = document.createElement('button');
  del.type = 'button';
  del.className = 'btn small danger';
  del.textContent = 'Удалить';
  del.setAttribute('data-sim-action', '');
  del.addEventListener('click', function () { simSmsDelete(item.index, del); });
  act.appendChild(read);
  act.appendChild(del);
  td.appendChild(act);
  tr.appendChild(td);
  return tr;
}

function simSmsRead(index, btn) {
  simRun(btn, function () {
    return api('/api/modem/sms/read', { index: index });
  }, 'SMS', 'Запрошено чтение сообщения №' + index);
}

function simSmsDelete(index, btn) {
  if (!window.confirm('Удалить SMS №' + index + ' из памяти SIM-карты?')) return;
  simRun(btn, function () {
    return api('/api/modem/sms/delete', { index: index });
  }, 'SMS', 'Сообщение №' + index + ' удаляется');
}

function simSmsDeleteAll(btn) {
  if (!window.confirm('Удалить ВСЕ SMS из памяти SIM-карты?\n\nДействие нельзя отменить.')) return;
  simRun(btn, function () {
    return api('/api/modem/sms/delete', { index: 0 });
  }, 'SMS', 'Все сообщения удаляются');
}

function simSmsSend(btn) {
  var to = $('simSmsTo').value.trim();
  var text = $('simSmsText').value;
  if (!to) {
    toast('SMS не отправлено', 'Укажите номер получателя', 'bad');
    return;
  }
  if (!phoneValid(to)) {
    phoneMark($('simSmsTo'), false);
    toast('SMS не отправлено', PHONE_HINT, 'bad');
    return;
  }
  if (!text.trim()) {
    toast('SMS не отправлено', 'Введите текст сообщения', 'bad');
    return;
  }
  saveSimInputs();
  simRun(btn, function () {
    return simPostJSON('/api/modem/sms/send', { to: to, text: text }).then(function (r) {
      $('simSmsText').value = '';
      simSmsCheckText();
      return r;
    });
  }, 'SMS отправляется', 'Задача поставлена в очередь модема');
}

/* ---------- журнал AT ---------- */
function appendSimLog(box, entries) {
  var empty = box.querySelector('.event-empty');
  if (empty) box.removeChild(empty);
  for (var i = 0; i < entries.length; i++) {
    var e = entries[i] || {};
    var line = document.createElement('div');
    line.className = 'at-line ' + (e.d === 'tx' ? 'tx' : 'rx');
    var time = document.createElement('span');
    time.className = 'at-time';
    time.textContent = e.ts || '';
    var dir = document.createElement('span');
    dir.className = 'at-dir';
    dir.textContent = e.d === 'tx' ? 'TX' : 'RX';
    var txt = document.createElement('span');
    txt.className = 'at-text';
    txt.textContent = e.s === undefined || e.s === null ? '' : String(e.s);
    line.appendChild(time);
    line.appendChild(dir);
    line.appendChild(txt);
    box.appendChild(line);
  }
}

function renderSimLog(m) {
  var box = $('simAtLog');
  if (!box) return;
  var log = m.log || [];
  var seq = Number(m.logSeq) || 0;

  var rebuild = SIM.logSeq === null || seq < SIM.logSeq || (seq - SIM.logSeq) > log.length;
  if (rebuild) {
    while (box.firstChild) box.removeChild(box.firstChild);
    appendSimLog(box, log);
  } else {
    var fresh = seq - SIM.logSeq;
    if (fresh > 0) appendSimLog(box, log.slice(log.length - fresh));
  }
  if (!box.firstChild) {
    var empty = document.createElement('div');
    empty.className = 'event-empty';
    empty.textContent = 'Журнал пуст — модем ещё не обменивался командами';
    box.appendChild(empty);
  }
  SIM.logSeq = seq;
  simText('simLogSeq', String(seq));
  var auto = $('simLogAuto');
  if (!auto || auto.checked) box.scrollTop = box.scrollHeight;
}

function simLogClear() {
  var box = $('simAtLog');
  if (!box) return;
  while (box.firstChild) box.removeChild(box.firstChild);
  var empty = document.createElement('div');
  empty.className = 'event-empty';
  empty.textContent = 'Журнал очищен на этой странице — новые строки появятся ниже';
  box.appendChild(empty);
  toast('Журнал AT', 'Очищен только на этой странице', '');
}

/* ---------- действия ---------- */
function simApplyBusy() {
  var m = SIM.data || {};
  var busy = SIM.acting || !!(m && Number(m.busy));
  var g = m.gprs || {};
  var gState = Number(g.state) || 0;
  /* Toggle buttons follow the function state: no double-press. */
  var upBtn = $('simGprsUp'), dnBtn = $('simGprsDown');
  if (upBtn) { upBtn.disabled = busy || (g.attached === 1) || (gState === 1); upBtn.classList.toggle('on', g.attached === 1); }
  if (dnBtn) dnBtn.disabled = busy || (g.attached !== 1);
  var pOn = $('simPowerOn'), pOff = $('simPowerOff');
  if (pOn) pOn.disabled = busy || (m.powered === 1);
  if (pOff) pOff.disabled = busy || (m.powered !== 1);
  var btns = document.querySelectorAll('#view-sim [data-sim-action]');
  for (var i = 0; i < btns.length; i++) {
    var id = btns[i].id;
    if (id === 'simGprsUp' || id === 'simGprsDown' || id === 'simPowerOn' || id === 'simPowerOff') continue;
    btns[i].disabled = busy;
  }
}

/* POST-JSON: /api/modem/sms/send и /api/settings/apn принимают тело JSON. */
function simPostJSON(url, body) {
  return fetch(url, {
    method: 'POST',
    cache: 'no-store',
    headers: { 'Content-Type': 'application/json', 'Accept': 'application/json' },
    body: JSON.stringify(body)
  }).then(function (r) {
    return r.json().catch(function () { return {}; }).then(function (b) {
      if (!r.ok || b.ok === false) throw new Error(b.error || ('HTTP ' + r.status));
      return b;
    });
  });
}

function simRun(btn, work, title, message) {
  if (SIM.acting) return Promise.resolve(false);
  SIM.acting = true;
  if (btn) btn.disabled = true;
  simApplyBusy();
  var p;
  try {
    p = work();
  } catch (e) {
    p = Promise.reject(e);
  }
  return Promise.resolve(p).then(function (r) {
    if (title) toast(title, message || '', 'ok');
    return true;
  }).catch(function (e) {
    toast('Не выполнено', (e && e.message) ? e.message : 'ошибка связи с платой', 'bad');
    return false;
  }).then(function (ok) {
    SIM.acting = false;
    simApplyBusy();
    setTimeout(simPoll, 350);
    return ok;
  });
}

function loadSimApn(showError) {
  return fetchJSON('/api/settings/apn').then(function (a) {
    if ($('simApn')) $('simApn').value = a.apn || '';
    if ($('simApnUser')) $('simApnUser').value = a.user || '';
    if ($('simApnPass')) $('simApnPass').value = a.pass || '';
    SIM.apnLoaded = true;
    SIM.apnFactory = a.factory || null;
    return a;
  }).catch(function (e) {
    if (showError) toast('APN не загружен', e.message, 'bad');
  });
}

/* Ссылка проверки скорости хранится в NVS платы (settings_speed_url). */
function loadSimSpeed() {
  return fetchJSON('/api/settings/speedurl').then(function (s) {
    if ($('simSpeedUrl')) $('simSpeedUrl').value = s.url || '';
    SIM.speedLoaded = true;
    return s;
  }).catch(function () {});
}

/* Период проверки GPRS (AT+SAPBR=2,1) — в NVS платы, по умолчанию 5 мин. */
function setGprsCheckNote() {
  var note = $('simGprsCheckNote');
  if (!note) return;
  var el = $('simGprsCheck');
  var min = el ? (parseInt(el.value, 10) || 5) : 5;
  note.textContent = 'Проверка и переподключение GPRS выполняются автоматически раз в ' +
    min + ' мин: обрыв не виден снаружи, пока не потребуется передача данных.';
}

function loadSimGprsCheck() {
  return fetchJSON('/api/settings/gprs').then(function (g) {
    if ($('simGprsCheck')) $('simGprsCheck').value = g.checkMin || 5;
    setGprsCheckNote();
    SIM.gprsCheckLoaded = true;
    return g;
  }).catch(function () {});
}

function bindSimUI() {
  if (SIM.bound) return;
  SIM.bound = true;

  var on = function (id, fn) {
    var el = $(id);
    if (el) el.addEventListener('click', fn);
  };

  /* Скрыть номера: журнал — звёздочками, поле набора/получателя — очистить. */
  on('simCallMask', function () {
    SIM.maskCalls = !SIM.maskCalls;
    this.classList.toggle('on', SIM.maskCalls);
    if (SIM.maskCalls && $('simCallInput')) $('simCallInput').value = '';
    /* Номер последнего/текущего звонка под кнопкой «Позвонить» тоже скрываем. */
    simText('simCallCurrent', SIM.maskCalls ? simMaskPhone(SIM.lastCallNumber)
                                            : (SIM.lastCallNumber || '—'));
    SIM.callsSig = '';
    renderSimCalls(SIM.lastCalls);
    this.title = SIM.maskCalls
      ? 'Показать номера в журнале вызовов'
      : 'Скрыть номера в журнале звёздочками и очистить поле набора';
  });
  on('simSmsMask', function () {
    SIM.maskSms = !SIM.maskSms;
    this.classList.toggle('on', SIM.maskSms);
    if (SIM.maskSms && $('simSmsTo')) $('simSmsTo').value = '';
    SIM.smsSig = '';
    renderSimSms(SIM.lastSms);
    this.title = SIM.maskSms
      ? 'Показать номера отправителей SMS'
      : 'Скрыть номера отправителей SMS звёздочками и очистить поле получателя';
  });

  /* модем и питание */
  on('simPowerOn', function () {
    simRun(this, function () { return api('/api/modem/power', { on: 1 }); }, 'Модем', 'Питание включается');
  });
  on('simPowerOff', function () {
    simRun(this, function () { return api('/api/modem/power', { on: 0 }); }, 'Модем', 'Питание выключается');
  });
  on('simPowerRestart', function () {
    if (!window.confirm('Перезапустить модем? Связь и GPRS прервутся на несколько секунд.')) return;
    simRun(this, function () { return api('/api/modem/power', { on: 2 }); }, 'Модем', 'Перезапуск поставлен в очередь');
  });
  on('simResetRst', function () {
    simRun(this, function () { return api('/api/modem/reset'); }, 'Модем', 'Импульс RST отправлен');
  });
  on('simRefresh', function () {
    simRun(this, function () { return api('/api/modem/refresh'); }, 'Модем', 'Запущен полный опрос');
  });

  on('simFwUpdate', function () {
    if (!window.confirm('Включить мост UART (PC ⇄ SIM800) для обновления прошивки?\n\nЗапустите Flash_tool.exe на ПК (порт USB-COM платы, файл .cla).\nВыход из режима — кнопкой RESET на плате.')) return;
    api('/api/modem/passthrough').then(function () {
      toast('Прошивка', 'Мост UART включён — запустите Flash_tool.exe', 'warn');
    }).catch(function (e) {
      toast('Прошивка', e.message, 'bad');
    });
  });

  /* AT-терминал: ручная команда, ответ виден в журнале обмена ниже */
  var sendAt = function () {
    var input = $('simAtCmd');
    var cmd = input ? input.value.trim() : '';
    if (!cmd) return;
    simRun($('simAtSend'), function () { return api('/api/modem/at', { cmd: cmd }); },
      'AT', 'Команда ' + cmd + ' отправлена');
  };
  on('simAtSend', sendAt);
  if ($('simAtCmd')) {
    $('simAtCmd').addEventListener('keydown', function (e) {
      if (e.key === 'Enter') sendAt();
    });
  }

  /* SMS */
  on('simSmsRefresh', function () {
    simRun(this, function () { return api('/api/modem/sms/refresh'); }, 'SMS', 'Список сообщений перечитывается');
  });
  on('simSmsDeleteAll', function () { simSmsDeleteAll(this); });
  on('simSmsSend', function () { simSmsSend(this); });
  /* звонки и USSD */
  on('simCallDial', function () {
    var num = $('simCallInput').value.trim();
    if (!num) {
      toast('Звонок не начат', 'Укажите номер', 'bad');
      return;
    }
    if (!phoneValid(num)) {
      phoneMark($('simCallInput'), false);
      toast('Звонок не начат', PHONE_HINT, 'bad');
      return;
    }
    saveSimInputs();
    simRun(this, function () { return api('/api/modem/call', { action: 'dial', number: num }); },
      'Звонок', 'Набор ' + num + ' поставлен в очередь');
  });
  on('simCallAnswer', function () {
    simRun(this, function () { return api('/api/modem/call', { action: 'answer' }); }, 'Звонок', 'Ответ на вызов');
  });
  on('simCallHangup', function () {
    simRun(this, function () { return api('/api/modem/call', { action: 'hangup' }); }, 'Звонок', 'Вызов завершается');
  });
  on('simUssdSend', function () {
    var code = $('simUssdCode').value.trim();
    if (!code) {
      toast('USSD', 'Введите код запроса', 'bad');
      return;
    }
    saveSimInputs();
    simRun(this, function () { return api('/api/modem/ussd', { code: code }); },
      'USSD', 'Запрос ' + code + ' отправлен');
  });

  /* APN и GPRS */
  on('simApnLoad', function () {
    loadSimApn(true).then(function (a) {
      if (a) toast('APN', 'Параметры загружены с платы', 'ok');
    });
  });
  on('simApnSave', function () {
    simRun(this, function () {
      return simPostJSON('/api/settings/apn', {
        apn: $('simApn').value.trim(),
        user: $('simApnUser').value.trim(),
        pass: $('simApnPass').value
      });
    }, 'APN сохранён', 'Параметры записаны в NVS платы');
  });
  on('simGprsUp', function () {
    simRun(this, function () {
      return api('/api/modem/gprs', {
        action: 'up',
        apn: $('simApn').value.trim(),
        user: $('simApnUser').value.trim(),
        pass: $('simApnPass').value
      });
    }, 'GPRS', 'Подключение поставлено в очередь');
  });
  on('simGprsDown', function () {
    simRun(this, function () { return api('/api/modem/gprs', { action: 'down' }); },
      'GPRS', 'Отключение поставлено в очередь');
  });

  /* Проверка скорости: URL берётся из поля (по умолчанию example.com). */
  on('simSpeedTest', function () {
    simRun(this, function () {
      var url = (($('simSpeedUrl') || {}).value || '').trim() || 'http://example.com/';
      return api('/api/modem/http', { url: url, method: 'GET' });
    }, 'Скорость', 'Замер через модем поставлен в очередь');
  });
  on('simSpeedSave', function () {
    simRun(this, function () {
      var el = $('simSpeedUrl');
      return api('/api/settings/speedurl', { url: el ? el.value.trim() : '' });
    }, 'Ссылка сохранена', 'Записана в NVS платы');
  });
  on('simGprsCheckSave', function () {
    simRun(this, function () {
      var el = $('simGprsCheck');
      return api('/api/settings/gprs', { checkMin: el ? el.value.trim() : '' });
    }, 'Период сохранён', 'Проверка GPRS применена');
  });
  var gchkEl = $('simGprsCheck');
  if (gchkEl) gchkEl.addEventListener('input', setGprsCheckNote);

  /* журнал */
  on('simLogClear', simLogClear);
  var smsTextEl = $('simSmsText');
  if (smsTextEl) smsTextEl.addEventListener('input', simSmsCheckText);
  var dialEl = $('simCallInput');
  if (dialEl) dialEl.addEventListener('input', function () { phoneMark(dialEl, true); });
  var smsToEl = $('simSmsTo');
  if (smsToEl) smsToEl.addEventListener('input', function () { phoneMark(smsToEl, true); });
  simSmsCheckText();
}

/* sysdash — страница устройств: светофор, таблица сопряжённых, настоящий диалог сопряжения. */
'use strict';

var FLASH_MS = 200;
var FIELD_NAME = { mOpen: 'Открыть', mClose: 'Закрыть', mStop: 'Стоп',
                   mC1: 'кнопка 1', mC2: 'кнопка 2', mC3: 'кнопка 3', mC4: 'кнопка 4' };
var BT_CUSTOM_DEFAULTS = ['кнопка 1', 'кнопка 2', 'кнопка 3', 'кнопка 4'];
var BT_ACTION_DEFAULTS = ['ОТКРЫТЬ', 'ЗАКРЫТЬ', 'СТОП'].concat(BT_CUSTOM_DEFAULTS);
var CUSTOM_BUTTON_FIELDS = ['mC1', 'mC2', 'mC3', 'mC4'];
var ALL_BUTTON_FIELDS = ['mOpen', 'mClose', 'mStop'].concat(CUSTOM_BUTTON_FIELDS);
var flashTimer = null;
var pairPoll = null;
var capPoll = null;

function btSavedActionNames() {
  var n = S.btActionNames;
  if (Array.isArray(n) && n.length >= 7) return n.slice(0, 7);
  return BT_ACTION_DEFAULTS.slice();
}

function btCustomNameInputs(names) {
  if (!names) return;
  for (var i = 0; i < CUSTOM_BUTTON_FIELDS.length; i++) {
    var inp = $(CUSTOM_BUTTON_FIELDS[i] + 'Name');
    if (inp) inp.value = names[3 + i] || BT_CUSTOM_DEFAULTS[i];
  }
}

function btCurrentActionNames() {
  var n = btSavedActionNames();
  if ($('modal') && $('modal').classList.contains('open') &&
      $('stepLearn') && !$('stepLearn').classList.contains('hidden')) {
    for (var i = 0; i < CUSTOM_BUTTON_FIELDS.length; i++) {
      var inp = $(CUSTOM_BUTTON_FIELDS[i] + 'Name');
      if (inp) n[3 + i] = inp.value.trim() || BT_CUSTOM_DEFAULTS[i];
    }
  }
  return n;
}

function renderBtActionNames() {
  var names = btCurrentActionNames();
  var panels = document.querySelectorAll('.light-panel');
  for (var i = 0; i < panels.length; i++) {
    var act = Number(panels[i].dataset.action);
    var nm = panels[i].querySelector('.lt-name');
    if (nm) nm.textContent = names[act] || BT_ACTION_DEFAULTS[act] || ('кнопка ' + act);
  }
  for (var c = 0; c < CUSTOM_BUTTON_FIELDS.length; c++) {
    var lab = $(CUSTOM_BUTTON_FIELDS[c] + 'Label');
    if (lab) lab.textContent = 'Код «' + names[3 + c] + '»';
  }
}

function setBtActionNames(names) {
  if (!Array.isArray(names) || names.length < 7) return;
  S.btActionNames = names.slice(0, 7);
  renderBtActionNames();
}

/* ---------- светофор (мгновенная вспышка) ---------- */
function applyLight(light) {
  if (!light || !light.seq) return;
  if (!light.seq || light.seq <= S.lastLightSeq) return;
  S.lastLightSeq = light.seq;
  if (!light.matched) return;               /* неизвестные данные: не зажигать */
  /* Команда, случившаяся некоторое время назад (поставленная в очередь, пока страница не
   * выполняла опрос), не должна зажигать индикатор сейчас: это «запоздалая ложная вспышка». */
  var nowUp = (S.status && typeof S.status.uptime === 'number') ? S.status.uptime : null;
  if (nowUp !== null && typeof light.at === 'number' && (nowUp - light.at) > 2) return;
  flashPanel(light.action, light.device);
}

function flashPanel(action, device) {
  var kinds = ['open', 'close', 'stop', 'custom', 'custom', 'custom', 'custom'];
  var all = document.querySelectorAll('.light-panel');
  for (var i = 0; i < all.length; i++) {
    all[i].classList.remove('flash', 'open', 'close', 'stop', 'custom');
    var sub = all[i].querySelector('[data-sub]');
    if (sub) sub.textContent = 'ожидание';
  }
  var panel = document.querySelector('.light-panel[data-action="' + action + '"]');
  if (!panel) return;
  panel.classList.add('flash', kinds[action] || 'stop');
  var sub = panel.querySelector('[data-sub]');
  if (sub) {
    var now = new Date();
    sub.textContent = (device || 'устройство') + ' · ' +
      pad2(now.getHours()) + ':' + pad2(now.getMinutes()) + ':' + pad2(now.getSeconds());
  }
  clearTimeout(flashTimer);
  flashTimer = setTimeout(function () {
    panel.classList.remove('flash', 'open', 'close', 'stop', 'custom');
    if (sub) sub.textContent = 'ожидание';
  }, FLASH_MS);
}

/* ---------- события ---------- */
/* Плата хранит кольцевой буфер на 1000 записей в PSRAM; страница зеркалирует его и показывает
 * весь буфер в прокручиваемой карточке. */
var EVENT_KEEP = 1000;
var EVENT_KIND = {
  action: { name: 'Команда', cls: 'ok' },
  connect: { name: 'Подключено', cls: 'ok' },
  disconnect: { name: 'Связь потеряна', cls: 'bad' },
  battery: { name: 'Батарея', cls: 'warn' },
  button: { name: 'Кнопка', cls: '' },
  error: { name: 'Ошибка', cls: 'bad' },
  warn: { name: 'Предупреждение', cls: 'warn' },
  info: { name: 'Сообщение', cls: 'ok' }
};

function eventKind(ev) {
  return EVENT_KIND[ev.kind] || { name: ev.kind || 'Событие', cls: '' };
}

function eventLevel(ev) {
  var k = ev && ev.kind;
  if (k === 'disconnect' || k === 'error' || k === 'alarm') return 'ERR';
  if (k === 'battery' || k === 'warn') return 'WRN';
  return 'INF';
}

function eventDate(ev) {
  /* Плата отдаёт готовое время события (ts, мс эпохи) — оно стабильно между
   * опросами. Если ts нет (старая прошивка) — считаем от uptime + ms. */
  if (typeof ev.ts === 'number' && ev.ts > 1600000000000) {
    return new Date(ev.ts);
  }
  var up = ev.uptime || 0;
  var st = S.status || {};
  var nowMs = ((st.uptime || 0) * 1000) + (st.ms || 0);
  var evMs = (up * 1000) + (ev.ms || 0);
  return new Date(Date.now() - Math.max(0, nowMs - evMs));
}

function eventStamp(ev) {
  /* Полная дата + время с миллисекундами: ДД.ММ.ГГГГ ЧЧ:ММ:СС.ммм */
  var d = eventDate(ev);
  return pad2(d.getDate()) + '.' + pad2(d.getMonth() + 1) + '.' + d.getFullYear() + ' ' +
         pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds()) +
         '.' + ('00' + d.getMilliseconds()).slice(-3);
}

function eventStampFull(ev) {
  var d = eventDate(ev);
  return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate()) + ' ' +
         pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds()) +
         '.' + ('00' + d.getMilliseconds()).slice(-3);
}

function eventRowHtml(ev) {
  var kind = eventKind(ev);
  return '<div class="event-row ' + kind.cls + '">' +
    '<span class="e-time">' + esc(eventStamp(ev)) + '</span>' +
    '<span class="e-kind">' + esc(kind.name) + '</span>' +
    '<span class="e-dev">' + esc(ev.device || '') + '</span>' +
    '<span class="e-src" title="Источник">' + esc(ev.source || '') + '</span>' +
    '<span class="e-msg" title="' + esc(ev.message || '') + '">' + esc(ev.message || '') + '</span>' +
    '</div>';
}

/* Журнал событий одинаков на страницах «Система» и «Пульты»: один и тот же
 * список S.events выводится во все .event-list (счётчик — .event-count в той же
 * карточке). Так правки делаются в одном месте. */
function renderEventLists() {
  var boxes = document.querySelectorAll('.event-list');
  var list = S.events || [];
  var body = '';
  for (var i = 0; i < list.length; i++) {
    body += eventRowHtml(list[i]);
  }
  if (!body) {
    body = '<div class="event-empty">Событий пока нет</div>';
  }
  for (var b = 0; b < boxes.length; b++) {
    var box = boxes[b];
    box.innerHTML = body;
    var card = box.parentNode;
    var cnt = card ? card.querySelector('.event-count') : null;
    if (cnt) cnt.textContent = String(list.length);
    var auto = card ? card.querySelector('.event-auto') : null;
    if (!auto || auto.checked) box.scrollTop = 0;
  }
}

/* Забирает с платы весь кольцевой буфер. */
function loadEvents() {
  return fetchJSON('/api/events?limit=' + EVENT_KEEP).then(function (r) {
    S.events = (r.items || []).slice(0, EVENT_KEEP);
    renderEventLists();
    return r;
  }).catch(function () {});
}

function onNewEvent(ev, backlog) {
  S.events = S.events || [];
  /* Убираем дубликаты: после перезагрузки или сброса курсора плата может
   * снова прислать накопленные события. Ключ — загрузка платы + id: после
   * перезагрузки счётчик id начинается заново, это уже другое событие. */
  var evBoot = ev.boot || 0;
  for (var i = 0; i < S.events.length; i++) {
    if (S.events[i].id === ev.id && (S.events[i].boot || 0) === evBoot) return;
  }
  S.events.unshift(ev);
  if (S.events.length > EVENT_KEEP) S.events.length = EVENT_KEEP;

  /* Добавляем одну строку в начало вместо перерисовки тысячи — во все
   * журналы (страницы «Система» и «Пульты»), чтобы они оставались одинаковыми. */
  var boxes = document.querySelectorAll('.event-list');
  for (var b = 0; b < boxes.length; b++) {
    var box = boxes[b];
    if (!backlog) {
      var empty = box.querySelector('.event-empty');
      if (empty) box.innerHTML = '';
      box.insertAdjacentHTML('afterbegin', eventRowHtml(ev));
      while (box.children.length > EVENT_KEEP) {
        box.removeChild(box.lastChild);
      }
    }
    var cnt = box.parentNode ? box.parentNode.querySelector('.event-count') : null;
    if (cnt) cnt.textContent = String(S.events.length);
  }

  if (backlog) return;
  /* Событие, случившееся некоторое время назад (страница не выполняла опрос или плата
   * поставила его в очередь, пока была занята), не должно всплывать сейчас: пачка таких событий
   * пришла разом, одновременно мигнула и одновременно погасла. */
  var ageS = (S.status && typeof S.status.uptime === 'number' &&
              typeof ev.uptime === 'number') ? (S.status.uptime - ev.uptime) : 0;
  if (ageS > 4) return;
  if (ev.kind === 'action') {
    /* Показываем не более трёх нажатий от одного устройства, затем делаем короткую паузу. */
    toastQuota('cmd|' + (ev.device || ''), 3, 9000, 'Команда',
      (ev.device || '') + ': ' + (ev.message || ''), 'ok', true);
  } else if (ev.kind === 'disconnect') {
    toastOnce('disc|' + (ev.device || ''), 'Связь потеряна', ev.device || '', '', 30000, true);
  } else if (ev.kind === 'battery') {
    toastOnce('bat|' + (ev.device || ''), 'Батарея',
      (ev.device || '') + ': ' + (ev.message || ''), '', 60000, true);
  }
}

/* Скачать буфер как обычный текстовый файл. */
function downloadEvents() {
  var list = S.events || [];
  if (!list.length) {
    toast('События', 'Буфер пуст', '');
    return;
  }
  var lines = [];
  for (var i = list.length - 1; i >= 0; i--) {
    var ev = list[i];
    var kind = eventKind(ev);
    lines.push(eventStampFull(ev) + '\t' + kind.name + '\t' + (ev.device || '') + '\t' +
               (ev.message || '') + '\t' + (ev.value != null ? ev.value : ''));
  }
  var blob = new Blob([lines.join('\n')], { type: 'text/plain;charset=utf-8' });
  var a = document.createElement('a');
  a.href = URL.createObjectURL(blob);
  var d = new Date();
  a.download = 'sysdash-events-' + d.getFullYear() + pad2(d.getMonth() + 1) + pad2(d.getDate()) +
               '-' + pad2(d.getHours()) + pad2(d.getMinutes()) + '.txt';
  document.body.appendChild(a);
  a.click();
  setTimeout(function () { URL.revokeObjectURL(a.href); a.remove(); }, 1000);
  toast('События', 'Выгружено записей: ' + list.length, 'ok');
}

function clearEvents() {
  api('/api/events/clear', {}).then(function () {
    S.events = [];
    renderEventLists();
    toast('События', 'Буфер очищен', 'ok');
  }).catch(function (e) {
    toast('Не удалось очистить', e.message, 'bad');
  });
}

/* ---------- таблица ---------- */
function signalBars(level) {
  return '<span class="signal" data-level="' + level + '"><i></i><i></i><i></i><i></i></span>';
}

/* Защита активного соединения. Плата сопрягается только по LE Secure Connections,
 * поэтому шифрованное соединение означает SC; соединение без шифрования — открытая
 * дверь, и его нужно так и подписывать, а не скрывать за «сопряжено». */
function securityCell(d) {
  if (d.connected && d.encrypted) {
    return '<span class="pill info" title="LE Secure Connections: ключи согласованы, трафик зашифрован">SC</span>';
  }
  if (d.connected && !d.encrypted) {
    return '<span class="pill rose" title="Соединение установлено без шифрования">без защиты</span>';
  }
  if (d.legacyOnly) {
    return '<span class="pill rose" title="Пульт не поддерживает LE Secure Connections (SC)">без защиты</span>';
  }
  return '';
}

function stateCell(d) {
  var out = '';
  /* «Сопряжено» показывается, только когда радио подтверждает это прямо сейчас:
   * устаревшая привязка в NVS платы ничего не говорит о состоянии пульта. */
  if (d.confirmed) out += '<span class="pill ok">сопряжено</span>';
  else if (d.bonded) out += '<span class="pill warn">пара не подтверждена</span>';
  else out += '<span class="pill bad">нет пары</span>';
  var sec = securityCell(d);
  if (sec) out += ' ' + sec;
  if (d.connected) out += ' <span class="pill ok">на связи</span>';
  else if (d.seen) out += ' <span class="pill">рядом</span>';
  else out += ' <span class="pill rose">не видно</span>';
  return out;
}

/* Настоящий уровень сигнала есть только у подключённого или сейчас вещающего
 * пульта. У спящего в таблице связей платы остаётся последний RSSI; показ этого
 * числа (и всех полосок сигнала) рядом с «не видно» выглядел как текущее
 * показание, поэтому вместо него в ячейке теперь прочерк. */
function rssiCell(d) {
  if (!d.connected && !d.seen) {
    return '<span class="pct mono dash" title="приёма нет — пульт спит">—</span>';
  }
  return signalBars(rssiLevel(d.rssi)) +
         '<span class="pct mono">' + rssiText(d.rssi) + '</span>';
}

function pairBlocked(d) {
  return !!(d && d.legacyOnly);
}

function pairableCell(d) {
  /* «сопряжено» — полезная информация; «нужно сопрячь заново» лишь повторяло
   * надпись на кнопке, поэтому строка теперь остаётся чистой. */
  if (d.confirmed) return '<span class="pill ok">сопряжено</span>';
  /* Известное ограничение лучше кнопки, которая всегда не срабатывает: стек поддерживает только SC. */
  if (d.legacyOnly) {
    return '<span class="pill rose" title="Пульт не поддерживает LE Secure Connections (SC)">без SC</span>';
  }
  return '';
}

function cmdsCount(d) {
  return (d.cmds || []).filter(function (c) { return c; }).length;
}


/* Время с последнего отчёта этого пульта (сотые доли секунды берутся из
 * журнала событий; здесь достаточно возраста в понятном человеку виде). */
function lastEventText(d) {
  if (!d.events || !d.lastEvent) return "";
  var st = S.status || {};
  var nowMs = ((st.uptime || 0) * 1000) + (st.ms || 0);
  var ago = Math.max(0, Math.round((nowMs - (d.lastEvent || 0) * 1000) / 1000));
  return ago < 60 ? ("было " + ago + " с назад") : ("было " + Math.round(ago / 60) + " мин назад");
}
function renderBluetooth(r) {
  if (!S.eventsLoaded) {
    S.eventsLoaded = true;
    loadEvents();
  }
  var rows = $('btRows');
  var devs = S.devices || [];
  $('btOwnName').textContent = r.name || '—';
  $('btNavCount').textContent = String(devs.length);
  $('btPairedCount').textContent = devs.length + ' сопряжено';
  var be = $('btEnable');
  if (be && r.enabled !== undefined) {
    be.setAttribute('data-on', r.enabled ? '1' : '0');
    be.classList.toggle('on', !!r.enabled);
    var lab = document.getElementById('btEnableLabel');
    if (lab) lab.textContent = r.enabled ? 'Bluetooth вкл' : 'Bluetooth выкл';
  }

  var scanning = !!r.scanning;
  var age = (r.scanAge === undefined ? null : r.scanAge);
  $('btScanState').className = 'pill' + (scanning ? (age !== null && age > 15 ? ' bad' : ' warn') : ' bad');
  if (!scanning) {
    $('btScanState').textContent = 'скан не активен';
  } else if (age !== null && age > 15) {
    $('btScanState').textContent = 'скан идёт · эфир тихий' +
      (r.heard ? ' (в эфире ' + r.heard + ')' : '');
  } else {
    $('btScanState').textContent = 'сканирую · в эфире ' + (r.heard || 0);
  }

  if (!devs.length) {
    rows.innerHTML = '<tr class="empty-row"><td colspan="5">Сопряжённых пультов нет. ' +
      'Нажмите «Добавить пульт» — плата найдёт пульты рядом и выполнит сопряжение.</td></tr>';
  } else {
    var html = '';
    for (var i = 0; i < devs.length; i++) {
      var d = devs[i];
      var name = d.name || d.addr;
      var sub = d.advName && d.advName !== name ? d.advName + ' · ' + d.addr : d.addr;
      /* Столбца батареи нет: этот урезанный протокол HID её не передаёт. */
      html += '<tr>' +
        '<td><div class="dev-name"><b>' + esc(name) + '</b><span>' + esc(sub) + '</span></div></td>' +
        '<td>' + stateCell(d) + '</td>' +
        '<td><div class="rssi-cell nowrap">' + rssiCell(d) + '</div></td>' +
        '<td><span class="pill' + (cmdsCount(d) === 7 ? ' info' : '') + '">' + cmdsCount(d) + '/7</span>' +
          (lastEventText(d) ? '<span class="cell-note">' + esc(lastEventText(d)) + '</span>' : '') + '</td>' +
        '<td><div class="actions">' +
          '<button class="btn-icon edit" data-addr="' + esc(d.addr) + '" title="Настройки устройства">' +
            '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M12 20h9"/><path d="M16.5 3.5a2.1 2.1 0 013 3L7 19l-4 1 1-4z"/></svg></button>' +
          '<button class="btn-icon danger del" data-addr="' + esc(d.addr) + '" title="Удалить устройство">' +
            '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M4 7h16M9 7V5h6v2M7 7l1 13h8l1-13"/></svg></button>' +
        '</div></td></tr>';
    }
    rows.innerHTML = html;
    rows.querySelectorAll('.edit').forEach(function (b) {
      b.addEventListener('click', function () { openEditDialog(this.getAttribute('data-addr')); });
    });
    rows.querySelectorAll('.del').forEach(function (b) {
      b.addEventListener('click', function () { deleteDevice(this.getAttribute('data-addr')); });
    });
  }

  /* устройства, готовые к сопряжению, показаны под таблицей */
  var pairable = (S.pairable || []).slice().sort(function (a, b) {
    if (!!b.bonded !== !!a.bonded) return b.bonded ? 1 : -1;
    return (b.rssi || -127) - (a.rssi || -127);
  });
  var wrap = $('pairableWrap');
  var prow = $('pairableRows');
  if (!pairable.length) {
    wrap.classList.add('hidden');
  } else {
    wrap.classList.remove('hidden');
    var ph = '';
    for (var k = 0; k < pairable.length; k++) {
      var p = pairable[k];
      ph += '<tr>' +
        '<td><div class="dev-name"><b>' + esc(p.name || p.addr) + '</b><span>' + esc(p.addr) + '</span></div></td>' +
        '<td class="nowrap">' + signalBars(rssiLevel(p.rssi)) + ' <span class="pct mono">' + rssiText(p.rssi) + '</span></td>' +
        '<td style="text-align:right"><button class="btn small primary pair" data-addr="' + esc(p.addr) + '">Сопрячь</button></td>' +
        '</tr>';
    }
    prow.innerHTML = ph;
    prow.querySelectorAll('.pair').forEach(function (b) {
      b.addEventListener('click', function () {
        openAddDialog();
        startPair(this.getAttribute('data-addr'));
      });
    });
  }
  renderBtActionNames();
}

/* ---------- диалог ---------- */
function setStep(step) {
  $('stepPick').classList.toggle('hidden', step !== 'pick');
  $('stepPair').classList.toggle('hidden', step !== 'pair');
  $('stepLearn').classList.toggle('hidden', step !== 'learn');
}

function openAddDialog() {
  stopPairPoll();
  stopCapPoll();
  stopDialogMute();
  S.dialog = { mode: 'add', addr: '', name: '' };
  $('mTitle').textContent = 'Добавить устройство';
  $('mAddr').textContent = 'поиск устройств рядом';
  $('mDelete').classList.add('hidden');
  $('mSave').disabled = true;
  $('mName').value = '';
  $('mOpen').value = '';
  $('mClose').value = '';
  $('mStop').value = '';
  CUSTOM_BUTTON_FIELDS.forEach(function (id) { $(id).value = ''; });
  btCustomNameInputs(btSavedActionNames());
  $('pairError').classList.add('hidden');
  setStep('pick');
  $('modal').classList.add('open');
  /* Диалогу нужен живой список эфира, даже когда все сохранённые устройства
   * подключены (в этом состоянии плата держит радио для связей). Удерживаем сканирование,
   * пока диалог открыт, и останавливаем его при закрытии. */
  api('/api/bt/scan', { hold: 1 }).catch(function () {});
  loadCandidates(true);
}

function openEditDialog(addr) {
  var dev = null;
  for (var i = 0; i < S.devices.length; i++) {
    if (S.devices[i].addr === addr) dev = S.devices[i];
  }
  if (!dev) return;
  stopPairPoll();
  stopCapPoll();
  stopDialogMute();
  S.dialog = { mode: 'edit', addr: dev.addr, name: dev.name || '' };
  $('mTitle').textContent = 'Устройство';
  $('mAddr').textContent = dev.addr + (dev.bonded ? ' · сопряжено' : ' · нет пары');
  $('mDelete').classList.remove('hidden');
  $('mName').value = dev.name && dev.name !== dev.addr ? dev.name : '';
  $('mOpen').value = isHexCode((dev.cmds || [])[0]) ? dev.cmds[0] : '';
  $('mClose').value = isHexCode((dev.cmds || [])[1]) ? dev.cmds[1] : '';
  $('mStop').value = isHexCode((dev.cmds || [])[2]) ? dev.cmds[2] : '';
  for (var ci = 0; ci < CUSTOM_BUTTON_FIELDS.length; ci++) {
    var code = (dev.cmds || [])[3 + ci] || '';
    $(CUSTOM_BUTTON_FIELDS[ci]).value = isHexCode(code) ? code : '';
  }
  btCustomNameInputs(btSavedActionNames());
  setStep('learn');
  renderBtActionNames();
  updateSaveState();
  $('modal').classList.add('open');
  startDialogMute(dev.addr).catch(function () {});
}

function closeDialog() {
  stopPairPoll();
  stopCapPoll();
  stopDialogMute();
  stopLearnLink();
  /* Освобождаем сканирование, которое удерживал диалог: когда все устройства
   * подключены, радио должно вернуться только к связям. */
  api('/api/bt/scan', { stop: 1 }).catch(function () {});
  var panel = document.querySelector('#modal .modal');
  if (panel) panel.style.transform = '';   /* при следующем открытии окно снова по центру */
  $('modal').classList.remove('open');
  renderBtActionNames();
}

/* Периферийное устройство без имени в рекламном пакете (спящая мышь) раньше
 * выглядело как неизвестный адрес. Даём ему читаемую подпись и, когда первые
 * пять байт совпадают с сохранённым устройством, намекаем, что это, вероятно, оно. */
function devLabel(addr, name) {
  if (name) return name;
  var pref = (addr || '').slice(0, 14);
  var list = S.devices || [];
  for (var i = 0; i < list.length; i++) {
    if ((list[i].addr || '').slice(0, 14) === pref) {
      return 'как ' + (list[i].name || list[i].addr);
    }
  }
  return 'без имени';
}

function scanPill(r, list) {
  var box = $('pickScanState');
  var heard = (r.heard === undefined ? list.length : r.heard);
  var age = r.scanAge === undefined ? null : r.scanAge;
  var cls = 'pill';
  var text;
  if (!r.scanning) {
    cls += ' bad';
    text = 'скан не активен · услышано: ' + heard;
  } else if (age !== null && age > 15) {
    cls += ' warn';
    text = 'скан идёт · эфир тихий';
  } else {
    cls += ' warn';
    text = 'скан идёт · в эфире ' + heard + ' · готовы к сопряжению: ' + list.length;
  }
  box.className = cls;
  box.textContent = text;
}

/* Один список для всего, что слышит плата: устройства, принимающие подключение,
 * получают активную кнопку «Сопрячь», остальные тоже показаны (с причиной), чтобы пользователю
 * не приходилось гадать, выходит ли устройство в эфир вообще. */
function loadCandidates(triggerScan) {
  Promise.all([fetchJSON('/api/bt/candidates'), fetchJSON('/api/bt/seen')]).then(function (res) {
    var cand = res[0] || {};
    var seen = res[1] || {};
    var byAddr = {};
    (seen.seen || []).forEach(function (e) {
      if ((e.age || 0) > 60) return;
      byAddr[e.addr] = {
        addr: e.addr, name: e.name || '', rssi: e.rssi, age: e.age,
        pairable: !!e.connectable, bonded: !!e.bonded, seenOnly: true,
        hid: !!e.hid, appearance: e.appearance || 0
      };
    });
    (cand.devices || []).forEach(function (d) {
      var cur = byAddr[d.addr] || { addr: d.addr, age: 0 };
      if (!cur.name) cur.name = d.name || '';
      if (typeof d.rssi === 'number' && d.rssi !== -127) cur.rssi = d.rssi;
      cur.pairable = d.pairable !== false;
      cur.bonded = !!d.bonded;
      cur.confirmed = !!d.confirmed;
      cur.legacyOnly = !!d.legacyOnly;
      cur.encrypted = !!d.encrypted;
      cur.seenOnly = false;
      byAddr[d.addr] = cur;
    });

    var list = Object.keys(byAddr).map(function (k) { return byAddr[k]; });
    scanPill(cand, list);
    renderPick(list);

    /* Список остаётся живым, пока открыт диалог: устройство, появившееся
     * секундой позже, должно отобразиться без нажатий. */
    if ($('modal') && $('modal').classList.contains('open') && !S.pickStop) {
      clearTimeout(S.pickTimer);
      S.pickTimer = setTimeout(function () { loadCandidates(false); }, 2000);
    }
    if (!list.length && triggerScan) {
      api('/api/bt/scan', { ms: 8000 }).then(function () {
        setTimeout(function () { loadCandidates(false); }, 3500);
      }).catch(function () {});
    }
  }).catch(function (e) {
    $('pickScanState').textContent = 'ошибка: ' + e.message;
  });
}

/* Мышь Logitech меняет приватный адрес после повторного сопряжения и затем
 * выглядит незнакомцем: служба HID и признак внешнего вида «мышь» всё ещё её опознают,
 * поэтому строка поясняет, на что смотрит пользователь. */
function deviceTitle(d) {
  var label = devLabel(d.addr, d.name);
  if (label && label !== d.addr) return label;
  if (d.hid) return 'мышь / клавиатура (HID)';
  if (d.appearance === 0x03C2) return 'мышь';
  return label;
}
function renderPick(list) {
  /* Сортировка только по сигналу: устройство, которое вы только что взяли, оказывается сверху. */
  list = list.slice().sort(function (a, b) {
    return (b.rssi || -127) - (a.rssi || -127);
  });
  var box = $('pickList');
  var empty = $('pickEmpty');
  if (!list.length) {
    box.innerHTML = '';
    empty.classList.remove('hidden');
    empty.textContent = 'В эфире ничего не слышно. Мышь и клавиатура выходят в эфир только в режиме ' +
      'сопряжения (или при потере своего хоста) — включите на устройстве режим сопряжения.';
    return;
  }
  empty.classList.add('hidden');
  var html = '';
  for (var i = 0; i < list.length; i++) {
    var d = list[i];
    var canRecord = !!d.confirmed;
    var needsRepair = !!d.bonded && !d.confirmed;
    var ready = (d.pairable !== false);
    var why = ready ? '' : 'устройство не принимает подключение';
    if (d.legacyOnly) {
      /* Плата использует SMP только с SC: показ кнопки лишь снова приведёт к ошибке. */
      ready = false;
      why = 'пульт не поддерживает LE Secure Connections (SC): защищённое соединение невозможно';
    }
    html += '<div class="pick-item">' +
      '<div class="meta"><b>' + esc(deviceTitle(d)) + '</b><span>' + esc(d.addr) + '</span></div>' +
      '<span class="signal-wrap nowrap" title="' + esc(why) + '">' +
        signalBars(rssiLevel(d.rssi)) +
        '<span class="pct mono">' + rssiText(d.rssi) + '</span>' +
      '</span>' +
      (d.age ? '<span class="age mono nowrap">' + esc(d.age) + ' с</span>' : '') +
      pairableCell(d) +
      (canRecord
        ? '<button class="btn small primary learn" data-addr="' + esc(d.addr) + '">Записать коды</button>'
        : (ready
            ? '<button class="btn small primary pair" data-addr="' + esc(d.addr) + '">' +
              (needsRepair ? 'Сопрячь заново' : 'Сопрячь') + '</button>'
            : '<button class="btn small" disabled title="' + esc(why) + '">не готово</button>')) +
      '</div>';
  }
  box.innerHTML = html;
  box.querySelectorAll('.pair').forEach(function (b) {
    b.addEventListener('click', function () { startPair(this.getAttribute('data-addr')); });
  });
  box.querySelectorAll('.learn').forEach(function (b) {
    b.addEventListener('click', function () {
      S.dialog.mode = 'add';
      S.dialog.addr = this.getAttribute('data-addr');
      $('mDelete').classList.add('hidden');
      showLearn(S.dialog.addr);
    });
  });
}

function startPair(addr) {
  stopCapPoll();
  stopDialogMute();
  S.dialog.addr = addr;
  S.dialog.mode = 'add';
  $('mAddr').textContent = addr;
  $('mDelete').classList.add('hidden');
  $('pairError').classList.add('hidden');
  $('mSave').disabled = true;
  $('mOpen').value = '';
  $('mClose').value = '';
  $('mStop').value = '';
  CUSTOM_BUTTON_FIELDS.forEach(function (id) { $(id).value = ''; });
  setStep('pair');
  $('pairLine').classList.remove('hidden');
  $('pairText').textContent = 'Сопряжение…';
  api('/api/bt/pair', { addr: addr }).then(function () {
    pollPair(addr);
  }).catch(function (e) {
    showPairError('Не удалось начать сопряжение: ' + e.message);
  });
}

function pollPair(addr) {
  stopPairPoll();
  var tries = 0;
  pairPoll = setInterval(function () {
    tries++;
    fetchJSON('/api/bt/pair/status?addr=' + encodeURIComponent(addr)).then(function (r) {
      if (r.state === 1) $('pairText').textContent = 'Подключение к устройству…';
      else if (r.state === 2) $('pairText').textContent = 'Сопряжение по SC (обмен ключами)…';
      else if (r.state === 3 && r.bonded) {
        stopPairPoll();
        showLearn(addr);
      } else if (r.state === 4) {
        stopPairPoll();
        showPairError(r.error || 'устройство отклонило сопряжение');
      } else if (tries > 40) {
        stopPairPoll();
        showPairError('таймаут: устройство не отвечает');
      }
    }).catch(function () {
      if (tries > 40) {
        stopPairPoll();
        showPairError('плата не отвечает');
      }
    });
  }, 700);
}

function stopPairPoll() {
  if (pairPoll) { clearInterval(pairPoll); pairPoll = null; }
}

function showPairError(msg) {
  setStep('pair');
  $('pairLine').classList.add('hidden');
  var box = $('pairError');
  box.classList.remove('hidden');
  var hint = '';
  var backMs = 4000;
  if (/Secure Connections|\(SC\)/i.test(msg)) {
    /* Стек только с SC: это свойство пульта, а не временная ошибка,
     * поэтому уведомление держится немного дольше и объясняет, что это значит для защиты. */
    hint = '. Этот пульт не умеет LE Secure Connections (SC), защищённое соединение с ним ' +
           'невозможно. Команды он может передавать, но трафик не шифруется — в таблице он ' +
           'будет отмечен «без защиты»';
    backMs = 8000;
  } else if (/0x0d/i.test(msg)) {
    /* Устройство отклонило соединение: оно рекламируется, но уже занято другим
     * хостом (его USB-адаптером или телефоном), поэтому ни одно центральное устройство не может к нему подключиться. */
    hint = '. Устройство занято другим хостом: отключите его USB-приёмник или телефон, ' +
           'переведите пульт в режим сопряжения (быстрое мигание) и нажмите «Сопрячь заново»';
  } else if (/0x0[56]/i.test(msg) || /шифрован/i.test(msg)) {
    /* Устаревшие ключи на стороне устройства: мышь хранит старую привязку после того,
     * как мы удалили свою, поэтому она должна забыть сопряжение, прежде чем можно будет создать новое. */
    hint = '. На устройстве остались старые ключи: сбросьте сопряжение на самом устройстве ' +
           '(переключите канал / удерживайте кнопку сопряжения до быстрого мигания) и повторите';
  } else {
    hint = '. Вернитесь к списку и попробуйте другое устройство.';
  }
  box.textContent = msg + hint;
  setTimeout(function () { setStep('pick'); loadCandidates(false); }, backMs);
}

function showLearn(addr) {
  setStep('learn');
  startDialogMute(addr).catch(function () {});
  $('mAddr').textContent = addr + ' · сопряжено';
  $('mOpen').value = '';
  $('mClose').value = '';
  $('mStop').value = '';
  CUSTOM_BUTTON_FIELDS.forEach(function (id) { $(id).value = ''; });
  btCustomNameInputs(btSavedActionNames());
  var known = null;
  (S.pairable || []).concat(S.devices || []).forEach(function (d) {
    if (d.addr === addr && d.name && d.name !== addr) known = d.name;
  });
  if (known && !$('mName').value) $('mName').value = known;
  api('/api/bt/connect', { addr: addr }).catch(function () {});
  startLearnLink(addr);
  ['Open', 'Close', 'Stop'].forEach(function (k) {
    $('learnHint' + k).textContent = '\u00a0';
  });
  ['C1', 'C2', 'C3', 'C4'].forEach(function (k) {
    $('learnHint' + k).textContent = '\u00a0';
  });
  renderBtActionNames();
  updateSaveState();
}

/* ---------- запись команд ---------- */
/* Слушает только одно поле за раз, и оно следит за кольцевым буфером полученных
 * платой уведомлений на предмет чего-либо новее момента нажатия кнопки.
 * Старое общее окно захвата позволяло двум таймерам заполнить два поля из одного
 * уведомления — симптом «поля загораются случайно». */
var learn = null;
var LEARN_BTN = { mOpen: 'learnOpen', mClose: 'learnClose', mStop: 'learnStop',
                  mC1: 'learnC1', mC2: 'learnC2', mC3: 'learnC3', mC4: 'learnC4' };

function setLearnButtons(busy, activeId) {
  Object.keys(LEARN_BTN).forEach(function (id) {
    var btn = $(LEARN_BTN[id]);
    if (!btn) return;
    btn.disabled = busy;
    if (busy && LEARN_BTN[id] === activeId) {
      btn.dataset.label = btn.dataset.label || btn.textContent;
      btn.textContent = 'Ждите…';
      btn.classList.add('waiting');
    } else if (btn.dataset.label) {
      btn.textContent = btn.dataset.label;
      btn.classList.remove('waiting');
    }
  });
}

var learnLinkTimer = null;

function startLearnLink(addr) {
  stopLearnLink();
  var chip = $('learnLink');
  if (chip) { chip.className = 'pill'; chip.textContent = 'проверяю связь…'; }
  learnLinkTimer = setInterval(function () {
    Promise.all([
      fetchJSON('/api/bt/devices').catch(function () { return { devices: [] }; }),
      fetchJSON('/api/bt/candidates').catch(function () { return { devices: [] }; })
    ]).then(function (res) {
      var dev = null;
      (res[0].devices || []).concat(res[1].devices || []).forEach(function (d) {
        if (d.addr === addr && !dev) dev = d;
      });
      var chip2 = $('learnLink');
      if (!chip2) return;
      if (dev && (dev.connected || dev.bonded)) {
        chip2.className = 'pill ok';
        chip2.textContent = 'на связи' + (dev.bonded ? ' · сопряжено' : '');
      } else {
        chip2.className = 'pill warn';
        chip2.textContent = 'нет связи — нажмите кнопку на устройстве';
        api('/api/bt/connect', { addr: addr }).catch(function () {});
      }
    }).catch(function () {});
  }, 2500);
}

function stopLearnLink() {
  if (learnLinkTimer) { clearInterval(learnLinkTimer); learnLinkTimer = null; }
}
function finishLearn(message, kind) {
  if (learn && learn.timer) clearInterval(learn.timer);
  var hint = learn ? learn.hint : null;
  learn = null;
  setLearnButtons(false, null);
  if (hint && message) hint.textContent = message;
  if (kind) toast(kind === 'ok' ? 'Код записан' : 'Код не записан', message || '', kind);
}

var dialogMuteAddr = '';
var dialogMuteTimer = null;

/* Блокировка команд на ВСЁ время редактирования/сопряжения, а не только на
 * 1,8 с окна записи одной кнопки. Если браузер закрыт, плата сама снимет
 * блокировку через 45 с; пока диалог открыт — раз в 20 с продлеваем её. */
function startDialogMute(addr) {
  if (!addr) return Promise.resolve({ ok: true, after: 0 });
  dialogMuteAddr = addr;
  if (!dialogMuteTimer) {
    dialogMuteTimer = setInterval(function () {
      if (dialogMuteAddr) api('/api/bt/learn/start', { addr: dialogMuteAddr }).catch(function () {});
    }, 20000);
  }
  return api('/api/bt/learn/start', { addr: addr });
}

function stopDialogMute() {
  var had = dialogMuteAddr;
  dialogMuteAddr = '';
  if (dialogMuteTimer) { clearInterval(dialogMuteTimer); dialogMuteTimer = null; }
  if (had) api('/api/bt/learn/stop', {}).catch(function () {});
}

var LEARN_MAX_VARIANTS = 4;

function splitLearnedCodes(v) {
  return String(v || '').trim().toUpperCase().split('|').map(function (x) { return x.trim(); })
    .filter(function (x) { return x.length > 0; });
}

function learnedDupField(field, code) {
  var dup = null;
  ALL_BUTTON_FIELDS.forEach(function (other) {
    if (other === field) return;
    if (splitLearnedCodes($(other).value).indexOf(code) >= 0) dup = other;
  });
  return dup;
}

function learnedFieldName(field) {
  var ci = CUSTOM_BUTTON_FIELDS.indexOf(field);
  if (ci >= 0) {
    var idx = ci;
    var n = $(CUSTOM_BUTTON_FIELDS[idx] + 'Name');
    return (n && n.value.trim()) || BT_CUSTOM_DEFAULTS[idx];
  }
  return FIELD_NAME[field] || field;
}

function addLearnedVariant(raw) {
  if (!learn) return;
  var val = String(raw || '').trim().toUpperCase().replace(/\s+/g, ' ');
  if (!val || val.indexOf('|') >= 0 || !isHexCode(val)) {
    finishLearn('плата вернула не HEX-код — нажмите кнопку ещё раз', 'bad');
    return;
  }
  var input = $(learn.field);
  if (learn.codes.indexOf(val) >= 0) {
    learn.lastHit = Date.now();
    learn.hint.textContent = 'вариант ' + val + ' уже есть (' + learn.codes.length +
      '/' + LEARN_MAX_VARIANTS + ') — нажмите ту же кнопку ещё раз';
    return;
  }
  var dupOf = learnedDupField(learn.field, val);
  if (dupOf) {
    if (input) input.value = learn.oldValue;
    finishLearn('та же кнопка уже назначена «' + learnedFieldName(dupOf) +
      '» — нажмите другую', 'bad');
    updateSaveState();
    return;
  }
  if (learn.codes.length >= LEARN_MAX_VARIANTS) {
    finishLearn('уже записано ' + LEARN_MAX_VARIANTS + ' вариантов — готово', 'ok');
    return;
  }
  learn.codes.push(val);
  learn.lastHit = Date.now();
  if (input) {
    input.value = learn.codes.join('|');
    input.setAttribute('value', input.value);
  }
  learn.hint.textContent = 'принято ' + val + ' · вариантов ' + learn.codes.length + '/' +
    LEARN_MAX_VARIANTS + ' · нажмите ту же кнопку ещё раз (пауза 1,8 с — готово)';
  updateSaveState();
}

function learnCommand(field, hintId) {
  var addr = S.dialog.addr;
  if (!addr) return;
  if (learn) {
    toast('Уже слушаю', 'Нажмите кнопку на устройстве — идёт запись кода', '');
    return;
  }
  var hint = $(hintId);
  hint.textContent = 'включаю запись — подождите…';
  setLearnButtons(true, LEARN_BTN[field]);
  var input = $(field);
  /* Старые команды этого пульта блокируются на плате через /api/bt/learn/start.
   * after — seq на момент включения записи; поэтому первые нажатия не теряются,
   * пока идёт первый опрос. Собираем до 4 вариантов lead=1; пауза завершает. */
  learn = { field: field, hint: hint, addr: addr, after: 0, tries: 0, timer: null,
            codes: [], lastHit: 0, busy: false, muted: false, oldValue: input ? input.value : '' };
  startDialogMute(addr).then(function (r) {
    if (!learn) return;
    learn.muted = true;
    learn.after = Number(r.after) || 0;
    hint.textContent = 'запись включена — команды пульта заблокированы. Нажмите кнопку 3–4 раза с паузами…';
    learn.timer = setInterval(function () {
      if (!learn) return;
      learn.tries++;
      if (learn.tries > 150) {
        finishLearn('код не пришёл — нажмите кнопку ещё раз');
        return;
      }
      if (learn.codes.length && Date.now() - learn.lastHit >= 1800) {
        finishLearn('записано вариантов: ' + learn.codes.length + ' — готово', 'ok');
        return;
      }
      if (learn.busy) return;
      learn.busy = true;
      var base = learn.after;
      fetchJSON('/api/bt/last?limit=64').then(function (res) {
        if (!learn) return;
        var newest = base;
        var hits = [];
        (res.items || []).forEach(function (x) {
          if (x.addr !== learn.addr || x.seq <= base) return;
          if (x.seq > newest) newest = x.seq;
          if (x.lead) hits.push(x);
        });
        learn.after = newest;
        learn.busy = false;
        for (var hi = 0; hi < hits.length && learn; hi++) addLearnedVariant(hits[hi].hex);
      }).catch(function () { if (learn) learn.busy = false; });
    }, 200);
  }).catch(function (e) { finishLearn('не удалось включить запись: ' + e.message, 'bad'); });
}

function stopCapPoll() {
  if (learn && learn.timer) clearInterval(learn.timer);
  if (learn && learn.oldValue !== undefined && $(learn.field) && learn.codes && learn.codes.length) {
    $(learn.field).value = learn.oldValue;
    updateSaveState();
  }
  learn = null;
  setLearnButtons(false, null);
}

/* Кнопка-корзина рядом с кодом: очищает поле; сохранение закрепит пустой код
 * (для дополнительных команд это «кнопка не назначена»). */
function clearLearnedCode(field, hintId) {
  if (learn) stopCapPoll();
  var input = $(field);
  if (!input) return;
  var had = input.value;
  input.value = '';
  input.setAttribute('value', '');
  var hint = $(hintId);
  if (hint) hint.textContent = had ? 'код стёрт — нажмите «Сохранить»' : 'код уже пуст';
  updateSaveState();
}

/* Команда может быть набором полезных нагрузок, разделённых символом '|'. */
function isHexCode(v) {
  var parts = String(v || '').trim().split('|');
  for (var i = 0; i < parts.length; i++) {
    if (!/^([0-9A-Fa-f]{2} )*[0-9A-Fa-f]{2}$/.test(parts[i].trim())) return false;
  }
  return parts.length > 0;
}

/* Два первых байта — то, что пульт сохраняет неизменным внутри серии нажатий,
 * поэтому две кнопки с одинаковыми первыми байтами различить нельзя. */
function hexPrefix(v) {
  return String(v || '').trim().toUpperCase().slice(0, 5);
}

function setPrefixes(v) {
  return String(v || '').split('|').map(function (p) { return hexPrefix(p); })
    .filter(function (p) { return p.length > 0; });
}

function setsSharePrefix(a, b) {
  var pa = setPrefixes(a);
  var pb = setPrefixes(b);
  for (var i = 0; i < pa.length; i++) {
    for (var j = 0; j < pb.length; j++) {
      if (pa[i] && pa[i] === pb[j]) return true;
    }
  }
  return false;
}

function prefixClash() {
  var v = codes();
  for (var i = 0; i < v.length; i++) {
    for (var j = i + 1; j < v.length; j++) {
      if (v[i] && v[j] && setsSharePrefix(v[i], v[j])) return true;
    }
  }
  return false;
}

function codes() {
  return ALL_BUTTON_FIELDS.map(function (id) { return $(id).value.trim().toUpperCase(); });
}

function duplicateCode() {
  var v = codes();
  for (var i = 0; i < v.length; i++) {
    for (var j = i + 1; j < v.length; j++) {
      if (v[i] && v[i] === v[j]) return true;
    }
  }
  return false;
}

/* Сравнение только целых строк: две кнопки могут законно иметь общие начальные
 * байты или даже одинаковую длину, если полные полезные нагрузки различаются. */
function duplicateCode() {
  var v = codes().map(splitLearnedCodes);
  for (var i = 0; i < v.length; i++) {
    for (var j = i + 1; j < v.length; j++) {
      for (var k = 0; k < v[i].length; k++) {
        if (v[j].indexOf(v[i][k]) >= 0) return true;
      }
    }
  }
  return false;
}

function updateSaveState() {
  var v = codes();
  var ready = isHexCode(v[0]) && isHexCode(v[1]) && isHexCode(v[2]);
  var optionalOk = true;
  for (var oi = 3; oi < v.length; oi++) {
    if (v[oi] && !isHexCode(v[oi])) optionalOk = false;
  }
  var dup = duplicateCode();
  $('mSave').disabled = !ready || !optionalOk || dup;
  if (ready && dup) {
    toast('Разные команды', 'Один и тот же набор назначен двум командам — запишите другую кнопку', 'bad');
  }
}

/* ---------- сохранение / удаление ---------- */
/* Отправляется телом формы: три записанных набора не помещаются в URL (плата
 * отвечала 414 URI Too Long, когда их всё-таки передавали в URL). */
function saveDevice() {
  var addr = S.dialog.addr;
  if (!addr) return;
  var btn = $('mSave');
  btn.disabled = true;
  var form = new URLSearchParams();
  form.set('addr', addr);
  form.set('name', $('mName').value.trim());
  form.set('open', $('mOpen').value.trim());
  form.set('close', $('mClose').value.trim());
  form.set('stop', $('mStop').value.trim());
  for (var si = 0; si < CUSTOM_BUTTON_FIELDS.length; si++) {
    form.set('c' + (si + 1), $(CUSTOM_BUTTON_FIELDS[si]).value.trim());
    var snm = $(CUSTOM_BUTTON_FIELDS[si] + 'Name').value.trim();
    if (!snm) snm = BT_CUSTOM_DEFAULTS[si];
    form.set('n' + (si + 1), snm);
  }
  fetch('/api/bt/save', {
    method: 'POST',
    cache: 'no-store',
    headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
    body: form.toString()
  }).then(function (r) {
    return r.json().catch(function () { return {}; }).then(function (body) {
      if (!r.ok || body.ok === false) throw new Error(body.error || ('HTTP ' + r.status));
      return body;
    });
  }).then(function () {
    toast('Устройство сохранено', 'Команды записаны и будут приниматься', 'ok');
    closeDialog();
    pollDevices();
  }).catch(function (e) {
    toast('Не сохранено', e.message, 'bad');
    btn.disabled = false;
  });
}

function deleteDevice(addr) {
  var dev = null;
  for (var i = 0; i < S.devices.length; i++) {
    if (S.devices[i].addr === addr) dev = S.devices[i];
  }
  if (!window.confirm('Удалить устройство ' + (dev ? (dev.name || dev.addr) : addr) +
    '?\nПара (bond) будет удалена, команды из памяти платы тоже.')) return;
  api('/api/bt/delete', { addr: addr }).then(function () {
    toast('Удалено', dev ? (dev.name || dev.addr) : addr, 'ok');
    closeDialog();
    pollDevices();
  }).catch(function (e) {
    toast('Не удалось удалить', e.message, 'bad');
  });
}

/* Сканирование на плате идёт непрерывно, поэтому кнопки сканирования больше нет:
 * открытие диалога просто читает текущий список кандидатов. */
function refreshCandidates() {
  return loadCandidates(false);
}
/* Включение и выключение Bluetooth: радио — главный конкурент Wi-Fi на этой плате. */
(function () {
  var b = document.getElementById('btEnable');
  if (!b) return;
  b.addEventListener('click', function () {
    var on = b.getAttribute('data-on') === '1';
    fetch('/api/bt/enable?on=' + (on ? 0 : 1), { method: 'POST', cache: 'no-store' })
      .then(function () {
        b.setAttribute('data-on', on ? '0' : '1');
        b.classList.toggle('on', !on);
        var lab = document.getElementById('btEnableLabel');
        if (lab) lab.textContent = on ? 'Bluetooth выкл' : 'Bluetooth вкл';
        pollDevices();
      })
      .catch(function () {});
  });
})();

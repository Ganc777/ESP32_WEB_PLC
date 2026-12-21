/* sysdash — devices page: traffic light, paired table, real pairing dialog. */
'use strict';

var FLASH_MS = 200;
var FIELD_NAME = { mOpen: 'Открыть', mClose: 'Закрыть', mStop: 'Стоп' };
var flashTimer = null;
var pairPoll = null;
var capPoll = null;

/* ---------- traffic light (momentary) ---------- */
function applyLight(light) {
  if (!light || !light.seq) return;
  if (!light.seq || light.seq <= S.lastLightSeq) return;
  S.lastLightSeq = light.seq;
  if (!light.matched) return;               /* unknown payload: no light */
  /* A command that happened a while ago (queued while the page was not
   * polling) must not light up now: that is the "late false flash". */
  var nowUp = (S.status && typeof S.status.uptime === 'number') ? S.status.uptime : null;
  if (nowUp !== null && typeof light.at === 'number' && (nowUp - light.at) > 2) return;
  flashPanel(light.action, light.device);
}

function flashPanel(action, device) {
  var kinds = ['open', 'close', 'stop'];
  var all = document.querySelectorAll('.light-panel');
  for (var i = 0; i < all.length; i++) {
    all[i].classList.remove('flash', 'open', 'close', 'stop');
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
    panel.classList.remove('flash', 'open', 'close', 'stop');
    if (sub) sub.textContent = 'ожидание';
  }, FLASH_MS);
}

/* ---------- events ---------- */
/* The board keeps a 1000-entry ring in PSRAM; the page mirrors it and shows the
 * whole buffer in a scrollable card. */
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

/* Pulls the whole ring from the board. */
function loadEvents() {
  return fetchJSON('/api/events?limit=' + EVENT_KEEP).then(function (r) {
    S.events = (r.items || []).slice(0, EVENT_KEEP);
    renderEventLists();
    return r;
  }).catch(function () {});
}

function onNewEvent(ev, backlog) {
  S.events = S.events || [];
  /* De-duplicate: the board may re-send the backlog after a reboot/reset of
   * the cursor, and the same id must not appear twice. */
  for (var i = 0; i < S.events.length; i++) {
    if (S.events[i].id === ev.id) return;
  }
  S.events.unshift(ev);
  if (S.events.length > EVENT_KEEP) S.events.length = EVENT_KEEP;

  /* Prepend one row instead of re-rendering a thousand of them — во все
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
  /* An event that happened a while ago (the page was not polling, or the board
   * queued it while busy) must not pop up now: a batch of those arrived at once,
   * flashed together and faded together. */
  var ageS = (S.status && typeof S.status.uptime === 'number' &&
              typeof ev.uptime === 'number') ? (S.status.uptime - ev.uptime) : 0;
  if (ageS > 4) return;
  if (ev.kind === 'action') {
    /* Up to three presses from one device are shown, then a short pause. */
    toastQuota('cmd|' + (ev.device || ''), 3, 9000, 'Команда',
      (ev.device || '') + ': ' + (ev.message || ''), 'ok', true);
  } else if (ev.kind === 'disconnect') {
    toastOnce('disc|' + (ev.device || ''), 'Связь потеряна', ev.device || '', '', 30000, true);
  } else if (ev.kind === 'battery') {
    toastOnce('bat|' + (ev.device || ''), 'Батарея',
      (ev.device || '') + ': ' + (ev.message || ''), '', 60000, true);
  }
}

/* Download the buffer as a plain text file. */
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

/* ---------- table ---------- */
function signalBars(level) {
  return '<span class="signal" data-level="' + level + '"><i></i><i></i><i></i><i></i></span>';
}

/* Protection of the live link. The board pairs with LE Secure Connections only,
 * so an encrypted link means SC; a link that is up without encryption is an open
 * door and must be labelled as such instead of being hidden behind "сопряжено". */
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
  /* "Сопряжено" is claimed only when the radio proves it right now: a stale bond
   * in the board's NVS says nothing about the remote's state. */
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

/* Only a connected or currently-advertising remote has a real signal level. A
 * sleeping one keeps the last RSSI in the board's link table; showing that
 * number (and full signal bars) next to "не видно" looked like a live reading,
 * so the cell gets a dash instead. */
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
  /* "сопряжено" is useful information; "нужно сопрячь заново" only repeated the
   * button label, so the row now stays clean. */
  if (d.confirmed) return '<span class="pill ok">сопряжено</span>';
  /* Known limitation beats a button that always fails: the stack is SC-only. */
  if (d.legacyOnly) {
    return '<span class="pill rose" title="Пульт не поддерживает LE Secure Connections (SC)">без SC</span>';
  }
  return '';
}

function cmdsCount(d) {
  return (d.cmds || []).filter(function (c) { return c; }).length;
}


/* Time since the last report from this remote (hundredths come from the
 * event log; here a human-readable age is enough). */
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
      /* No battery column: this stripped-down HID protocol does not report it. */
      html += '<tr>' +
        '<td><div class="dev-name"><b>' + esc(name) + '</b><span>' + esc(sub) + '</span></div></td>' +
        '<td>' + stateCell(d) + '</td>' +
        '<td><div class="rssi-cell nowrap">' + rssiCell(d) + '</div></td>' +
        '<td><span class="pill' + (cmdsCount(d) === 3 ? ' info' : '') + '">' + cmdsCount(d) + '/3</span>' +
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

  /* devices ready to pair, shown under the table */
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
}

/* ---------- dialog ---------- */
function setStep(step) {
  $('stepPick').classList.toggle('hidden', step !== 'pick');
  $('stepPair').classList.toggle('hidden', step !== 'pair');
  $('stepLearn').classList.toggle('hidden', step !== 'learn');
}

function openAddDialog() {
  stopPairPoll();
  stopCapPoll();
  S.dialog = { mode: 'add', addr: '', name: '' };
  $('mTitle').textContent = 'Добавить устройство';
  $('mAddr').textContent = 'поиск устройств рядом';
  $('mDelete').classList.add('hidden');
  $('mSave').disabled = true;
  $('mName').value = '';
  $('mOpen').value = '';
  $('mClose').value = '';
  $('mStop').value = '';
  $('pairError').classList.add('hidden');
  setStep('pick');
  $('modal').classList.add('open');
  /* The dialog needs a live air list even when every saved device is connected
   * (in that state the board keeps the radio for the links). Hold a scan for as
   * long as the dialog is open and stop it on close. */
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
  S.dialog = { mode: 'edit', addr: dev.addr, name: dev.name || '' };
  $('mTitle').textContent = 'Устройство';
  $('mAddr').textContent = dev.addr + (dev.bonded ? ' · сопряжено' : ' · нет пары');
  $('mDelete').classList.remove('hidden');
  $('mName').value = dev.name && dev.name !== dev.addr ? dev.name : '';
  $('mOpen').value = isHexCode((dev.cmds || [])[0]) ? dev.cmds[0] : '';
  $('mClose').value = isHexCode((dev.cmds || [])[1]) ? dev.cmds[1] : '';
  $('mStop').value = isHexCode((dev.cmds || [])[2]) ? dev.cmds[2] : '';
  setStep('learn');
  updateSaveState();
  $('modal').classList.add('open');
}

function closeDialog() {
  stopPairPoll();
  stopCapPoll();
  stopLearnLink();
  /* Release the scan the dialog was holding: with every device connected the
   * radio should go back to the links only. */
  api('/api/bt/scan', { stop: 1 }).catch(function () {});
  var panel = document.querySelector('#modal .modal');
  if (panel) panel.style.transform = '';   /* the next opening starts centred */
  $('modal').classList.remove('open');
}

/* A peripheral without a name in its advertisement (a sleeping mouse) used to
 * look like an unknown address. Give it a readable label and, when the first
 * five bytes match a saved device, hint that it is probably that device. */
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

/* One list for everything the board hears: devices that accept a connection get
 * an active "Сопрячь", the rest are shown too (with the reason), so the user
 * never has to guess whether a device transmits at all. */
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

    /* Keep the list live while the dialog is open: a device that appears a
     * second later must show up without pressing anything. */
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

/* A Logitech mouse changes its private address after a re-pair, and then looks
 * like a stranger: the HID service and the "mouse" appearance still identify it,
 * so the row explains what the user is looking at. */
function deviceTitle(d) {
  var label = devLabel(d.addr, d.name);
  if (label && label !== d.addr) return label;
  if (d.hid) return 'мышь / клавиатура (HID)';
  if (d.appearance === 0x03C2) return 'мышь';
  return label;
}
function renderPick(list) {
  /* Pure signal order: the device you just picked up is the one at the top. */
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
      /* The board runs SC-only SMP: offering the button would just fail again. */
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
  S.dialog.addr = addr;
  S.dialog.mode = 'add';
  $('mAddr').textContent = addr;
  $('mDelete').classList.add('hidden');
  $('pairError').classList.add('hidden');
  $('mSave').disabled = true;
  $('mOpen').value = '';
  $('mClose').value = '';
  $('mStop').value = '';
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
    /* SC-only stack: this is a property of the remote, not a transient error, so
     * the notice stays a bit longer and explains what it means for protection. */
    hint = '. Этот пульт не умеет LE Secure Connections (SC), защищённое соединение с ним ' +
           'невозможно. Команды он может передавать, но трафик не шифруется — в таблице он ' +
           'будет отмечен «без защиты»';
    backMs = 8000;
  } else if (/0x0d/i.test(msg)) {
    /* The peer refused the link: it is advertising but already owned by another
     * host (its USB dongle or a phone), so no central can connect to it. */
    hint = '. Устройство занято другим хостом: отключите его USB-приёмник или телефон, ' +
           'переведите пульт в режим сопряжения (быстрое мигание) и нажмите «Сопрячь заново»';
  } else if (/0x0[56]/i.test(msg) || /шифрован/i.test(msg)) {
    /* Stale keys on the device side: a mouse keeps its old bond after we drop
     * ours, so it must forget the pairing before a new one can be created. */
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
  $('mAddr').textContent = addr + ' · сопряжено';
  $('mOpen').value = '';
  $('mClose').value = '';
  $('mStop').value = '';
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
  updateSaveState();
}

/* ---------- learning commands ---------- */
/* Only one field listens at a time, and it watches the board's ring of received
 * notifications for anything newer than the moment the button was pressed.
 * The old shared capture window let two timers fill two fields from the same
 * notification — the "fields light up randomly" symptom. */
var learn = null;
var LEARN_BTN = { mOpen: 'learnOpen', mClose: 'learnClose', mStop: 'learnStop' };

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

function learnCommand(field, hintId) {
  var addr = S.dialog.addr;
  if (!addr) return;
  if (learn) {
    toast('Уже слушаю', 'Нажмите кнопку на устройстве — идёт запись кода', '');
    return;
  }
  var hint = $(hintId);
  hint.textContent = 'нажмите кнопку на устройстве…';
  setLearnButtons(true, LEARN_BTN[field]);
  /* These remotes stream a series with a rolling counter per press, so only the
   * FIRST report of a burst identifies the button (the rest of the series is
   * common to every key). The board marks such reports with lead=1 and we take
   * exactly one of them: no window, no set, no ambiguity. */
  learn = { field: field, hint: hint, addr: addr, after: 0, tries: 0, timer: null };

  fetchJSON('/api/bt/last').then(function (r) {
    var items = (r.items || []).filter(function (x) { return x.addr === addr; });
    learn.after = items.length ? items[items.length - 1].seq : 0;
    learn.timer = setInterval(function () {
      if (!learn) return;
      learn.tries++;
      if (learn.tries > 100) { finishLearn('код не пришёл — нажмите кнопку ещё раз'); return; }
      fetchJSON('/api/bt/last').then(function (res) {
        if (!learn) return;
        var hit = null;
        (res.items || []).forEach(function (x) {
          if (hit || x.addr !== learn.addr || x.seq <= learn.after) return;
          if (x.lead) hit = x;
        });
        if (!hit) {
          /* keep the cursor moving so the next poll starts from the newest */
          (res.items || []).forEach(function (x) {
            if (x.addr === learn.addr && x.seq > learn.after) learn.after = x.seq;
          });
          return;
        }
        acceptLearnedCode(hit.hex);
      }).catch(function () {});
    }, 200);
  }).catch(function (e) { finishLearn('нет ответа от платы: ' + e.message, 'bad'); });
}

function acceptLearnedCode(raw) {
  if (!learn) return;
  var field = learn.field;
  var hint = learn.hint;
  var val = (raw || '').trim().toUpperCase();
  if (!val) {
    finishLearn('пустой код — нажмите кнопку ещё раз', 'bad');
    return;
  }
  if (!isHexCode(val)) {
    finishLearn('плата вернула не HEX-код — нажмите кнопку ещё раз', 'bad');
    return;
  }
  var dupOf = null;
  ['mOpen', 'mClose', 'mStop'].forEach(function (other) {
    if (other !== field && $(other).value.trim().toUpperCase() === val.toUpperCase()) {
      dupOf = other;
    }
  });
  if (dupOf) {
    $(field).value = '';
    finishLearn('та же кнопка уже назначена «' + FIELD_NAME[dupOf] + '» — нажмите другую', 'bad');
    updateSaveState();
    return;
  }
  /* Recognition compares whole payloads byte by byte, so different series that
   * merely start alike are perfectly valid commands — no prefix check here. */
  finishLearn(null);
  $(field).value = val;
  $(field).setAttribute('value', val);
  var n = val.split('|').length;
  hint.textContent = 'принято: ' + (n > 1 ? val.split('|')[0] + ' (+' + (n - 1) + ')' : val);
  updateSaveState();
}

function stopCapPoll() {
  if (learn && learn.timer) clearInterval(learn.timer);
  learn = null;
  setLearnButtons(false, null);
}

/* A command may be a set of payloads separated by '|'. */
function isHexCode(v) {
  var parts = String(v || '').trim().split('|');
  for (var i = 0; i < parts.length; i++) {
    if (!/^([0-9A-Fa-f]{2} )*[0-9A-Fa-f]{2}$/.test(parts[i].trim())) return false;
  }
  return parts.length > 0;
}

/* The two leading bytes are what the clicker keeps stable inside a press series,
 * so two buttons that share them cannot be told apart. */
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
  return ['mOpen', 'mClose', 'mStop'].map(function (id) { return $(id).value.trim().toUpperCase(); });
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

/* Whole-string comparison only: two buttons may legitimately share leading
 * bytes or even length, as long as the full payloads differ. */
function duplicateCode() {
  var v = codes();
  for (var i = 0; i < v.length; i++) {
    for (var j = i + 1; j < v.length; j++) {
      if (v[i] && v[i] === v[j]) return true;
    }
  }
  return false;
}

function updateSaveState() {
  var v = codes();
  var ready = isHexCode(v[0]) && isHexCode(v[1]) && isHexCode(v[2]);
  var dup = duplicateCode();
  $('mSave').disabled = !ready || dup;
  if (ready && dup) {
    toast('Разные команды', 'Один и тот же набор назначен двум командам — запишите другую кнопку', 'bad');
  }
}

/* ---------- save / delete ---------- */
/* Posted as a form body: three recorded sets do not fit into a URL (the board
 * answered 414 URI Too Long when they did). */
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

/* Scanning runs continuously on the board, so there is no scan button any more:
 * opening the dialog simply reads the current candidate list. */
function refreshCandidates() {
  return loadCandidates(false);
}
/* Bluetooth on/off: the radio is the main competitor of Wi-Fi on this board. */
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

/* tcalldash — страница «Пины»: распиновка платы, тумблеры и контрольные точки
 * напротив выводов, таблица. Контракт: GET /api/gpio,
 * POST /api/gpio/set|pulse|in — установка, импульс, чтение.
 *
 * Ряды на картинке-распиновке идут с шагом 3,62 % начиная с 4,54 % её высоты
 * (выноски проходят к краям картинки), поэтому строка ставится абсолютно. */
'use strict';

var GP = { pins: [], timer: null, bound: false, busy: false };

/* 21 вывод на сторону. Линии на картинке нанесены неточно, поэтому сетка
 * ровная: первая линия 4,26 %, последняя 74,88 %, шаг = (74,88 − 4,26) / 20. */
var GP_Y0 = 4.26;
var GP_DY = 3.531;
var GP_Y = [];
for (var gi = 0; gi < 21; gi++) GP_Y.push(GP_Y0 + gi * GP_DY);

/* Слева, сверху вниз. pin только у управляемых выводов. */
var GP_LEFT = [
  { label: '3V3' }, { label: 'NC' }, { label: 'VP', pin: 36 }, { label: 'VN', pin: 39 },
  { label: '34', pin: 34 }, { label: '35', pin: 35 }, { label: '32', pin: 32 },
  { label: '33', pin: 33 }, { label: '25', pin: 25 }, { label: '26', pin: 26 },
  { label: '27', pin: 27 }, { label: '14', pin: 14 }, { label: '12' }, { label: 'GND' },
  { label: '13', pin: 13 }, { label: 'SD2' }, { label: 'SD3' }, { label: 'CMD' },
  { label: '5V' }, { label: 'SPK+' }, { label: 'SPK-' }
];

/* Справа, сверху вниз. */
var GP_RIGHT = [
  { label: 'GND' }, { label: '23', pin: 23 }, { label: '22', pin: 22 }, { label: 'TX' },
  { label: 'RX' }, { label: '21', pin: 21 }, { label: 'GND' }, { label: '19', pin: 19 },
  { label: '18', pin: 18 }, { label: '5', pin: 5 }, { label: 'NC' }, { label: 'NC' },
  { label: '4', pin: 4 }, { label: '0' }, { label: '2', pin: 2 }, { label: '15', pin: 15 },
  { label: 'SD1' }, { label: 'SD0' }, { label: 'CLK' }, { label: 'MIC-' }, { label: 'MIC+' }
];

function gpioEnter() {
  bindGpioUI();
  /* Распиновка — 130 КБ; не грузим её при каждом открытии/обновлении другой
   * страницы. Картинка запрашивается только при реальном входе на «Пины». */
  var pinImg = document.querySelector('#view-gpio img[data-src]');
  if (pinImg && !pinImg.getAttribute('src')) pinImg.src = pinImg.getAttribute('data-src');
  gpioPoll();
  if (!GP.timer) GP.timer = setInterval(gpioPoll, UI_LIVE_PERIOD_MS);
}

function gpioLeave() {
  if (GP.timer) {
    clearInterval(GP.timer);
    GP.timer = null;
  }
}

function gpioPoll() {
  if (S.view !== 'gpio' || document.hidden || GP.pollBusy) return;
  GP.pollBusy = true;
  fetchJSON('/api/gpio').then(function (d) {
    GP.pins = d.pins || [];
    GP.ip = d.ip5306 || null;
    GP.bat = d.battery || null;
    renderGpio();
  }).catch(function () {
    var pill = $('gpioPill');
    if (pill) { pill.textContent = 'нет связи'; pill.className = 'pill warn'; }
  }).then(function () { GP.pollBusy = false; });
}

function gpioFind(pin) {
  for (var i = 0; i < GP.pins.length; i++) {
    if (GP.pins[i].pin === pin) return GP.pins[i];
  }
  return null;
}

function gpioAct(url, btn) {
  if (GP.busy) return;
  GP.busy = true;
  if (btn) btn.disabled = true;
  fetch(url, { method: 'POST', cache: 'no-store' })
    .then(function (r) { return r.json().catch(function () { return {}; }); })
    .then(function (b) {
      if (b.ok === false) toast('Пин', b.error || 'ошибка', 'bad');
    })
    .catch(function (e) { toast('Пин', (e && e.message) || 'нет связи', 'bad'); })
    .then(function () {
      GP.busy = false;
      if (btn) btn.disabled = false;
      setTimeout(gpioPoll, 200);
    });
}

function gpioPh(className) {
  var s = document.createElement('span');
  s.className = className;
  return s;
}

/* Одна строка поверх картинки: подпись, тумблер и контрольная точка уровня.
 * Подпись несёт то, что раньше было в таблице: справа «обозначение · имя —
 * примечание», слева — в обратном порядке, чтобы обозначение было у картинки. */
function gpioOverlayRow(item, side, idx) {
  var row = document.createElement('div');
  row.className = 'pin-ov ' + side;
  row.style.top = GP_Y[idx].toFixed(2) + '%';

  var p = item.pin ? gpioFind(item.pin) : null;

  var lbl = document.createElement('span');
  lbl.className = 'pin-lbl';
  lbl.title = p ? (p.name + ' (GPIO' + p.pin + ')' + (p.note ? ' — ' + p.note : '')) : 'вывод без GPIO';

  if (p) {
    var design = document.createElement('span');
    design.textContent = item.label;
    var pname = document.createElement('span');
    pname.className = 'pin-name';
    pname.textContent = p.name || '';
    var pnote = document.createElement('span');
    pnote.className = 'pin-note';
    pnote.textContent = p.note || '';
    var sep = function (txt) {
      var s = document.createElement('span');
      s.className = 'pin-sep';
      s.textContent = txt;
      return s;
    };
    if (side === 'left') {
      if (pnote.textContent) { lbl.appendChild(pnote); lbl.appendChild(sep(' — ')); }
      if (pname.textContent) { lbl.appendChild(pname); lbl.appendChild(sep(' · ')); }
      lbl.appendChild(design);
    } else {
      lbl.appendChild(design);
      if (pname.textContent) { lbl.appendChild(sep(' · ')); lbl.appendChild(pname); }
      if (pnote.textContent) { lbl.appendChild(sep(' — ')); lbl.appendChild(pnote); }
    }
  } else {
    lbl.textContent = item.label;
  }

  var sw = gpioPh('pin-ph');
  var dot = gpioPh('pin-ph');
  var analog = (p && p.pin === 35);
  var analog_mv = (GP.bat && GP.bat.valid) ? (Number(GP.bat.pin_mv) || 0) : 0;

  if (p) {
    if (p.out) {
      sw = document.createElement('button');
      sw.type = 'button';
      sw.className = 'pin-sw' + (p.level ? ' on' : '');
      sw.title = 'GPIO' + p.pin + ': переключить';
      (function (pin, cur) {
        sw.addEventListener('click', function () {
          gpioAct('/api/gpio/set?pin=' + pin + '&level=' + (cur ? 0 : 1), sw);
        });
      })(p.pin, p.level);
    }
    dot = document.createElement('span');
    if (analog) {
      /* Аналоговый VBAT (GPIO35): зелёная при 0 мВ, фиолетовая при >0. */
      dot.className = 'pin-level analog' + (analog_mv > 0 ? ' on' : '');
      dot.title = 'GPIO35 (аналог): ' + (analog_mv / 1000).toFixed(2) + ' В';
    } else {
      dot.className = 'pin-level ' + (p.level ? 'lvl1' : 'lvl0');
      dot.title = 'на выводе сейчас ' + p.level + (p.out ? '' : ' (вход)');
    }
  }

  if (side === 'left') {
    row.appendChild(lbl);
    row.appendChild(sw);
    row.appendChild(dot);
  } else {
    row.appendChild(dot);
    row.appendChild(sw);
    row.appendChild(lbl);
  }
  return row;
}

function gpioFillOverlay(id, rows, side) {
  var box = $(id);
  if (!box) return;
  while (box.firstChild) box.removeChild(box.firstChild);
  for (var i = 0; i < rows.length; i++) box.appendChild(gpioOverlayRow(rows[i], side, i));
}

function renderGpio() {
  var boost = $('gpioBoost');
  if (boost && GP.ip) {
    if (!GP.ip.present) {
      boost.textContent = 'IP5306 нет';
      boost.className = 'pill bad';
    } else {
      boost.textContent = 'IP5306 0x' + ('0' + (GP.ip.ctl0 & 255).toString(16).toUpperCase()).slice(-2) +
        ' · boost ' + (GP.ip.boost === 1 ? 'вкл' : 'ВЫКЛ') +
        ' · keep ' + (GP.ip.keep === 1 ? 'вкл' : 'ВЫКЛ');
      boost.className = 'pill' + (GP.ip.boost === 1 && GP.ip.keep === 1 ? ' ok' : ' bad');
    }
  }
  var pill = $('gpioPill');
  if (pill) {
    pill.textContent = GP.pins.length + ' пинов';
    pill.className = 'pill ok';
  }
  var bat = $('gpioBat');
  if (bat) {
    if (GP.bat && GP.bat.valid) {
      bat.textContent = 'АКБ ' + (GP.bat.cell_mv / 1000).toFixed(2) + ' В · ' + GP.bat.pct + '%';
      bat.className = 'pill' + (GP.bat.pct < 20 ? ' bad' : (GP.bat.pct < 40 ? ' warn' : ' ok'));
      bat.title = 'Uпина ' + (GP.bat.pin_mv / 1000).toFixed(2) + ' В × ' + GP.bat.divider + ' = Uакб';
    } else {
      bat.textContent = 'АКБ нет данных';
      bat.className = 'pill bad';
    }
  }
  gpioFillOverlay('gpioLeft', GP_LEFT, 'left');
  gpioFillOverlay('gpioRight', GP_RIGHT, 'right');
}

function bindGpioUI() {
  if (GP.bound) return;
  GP.bound = true;
  var refresh = $('gpioRefresh');
  if (refresh) refresh.addEventListener('click', function () { gpioPoll(); });
}

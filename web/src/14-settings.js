/* sysdash dashboard — the Settings tab: Wi-Fi, NTP, factory reset, reboot. */
'use strict';

var TZ_OPTIONS = [
  { v: -720, n: 'UTC−12:00 · о. Бейкер' },
  { v: -660, n: 'UTC−11:00 · Самоа' },
  { v: -600, n: 'UTC−10:00 · Гавайи' },
  { v: -540, n: 'UTC−09:00 · Аляска' },
  { v: -480, n: 'UTC−08:00 · Лос-Анджелес' },
  { v: -420, n: 'UTC−07:00 · Денвер' },
  { v: -360, n: 'UTC−06:00 · Чикаго' },
  { v: -300, n: 'UTC−05:00 · Нью-Йорк' },
  { v: -240, n: 'UTC−04:00 · Сантьяго' },
  { v: -180, n: 'UTC−03:00 · Буэнос-Айрес' },
  { v: -60,  n: 'UTC−01:00 · Азорские о-ва' },
  { v: 0,    n: 'UTC±00:00 · Лондон, Лиссабон' },
  { v: 60,   n: 'UTC+01:00 · Берлин, Париж' },
  { v: 120,  n: 'UTC+02:00 · Киев, Хельсинки' },
  { v: 180,  n: 'UTC+03:00 · Москва, Минск' },
  { v: 210,  n: 'UTC+03:30 · Тегеран' },
  { v: 240,  n: 'UTC+04:00 · Баку, Дубай' },
  { v: 270,  n: 'UTC+04:30 · Кабул' },
  { v: 300,  n: 'UTC+05:00 · Ташкент, Екатеринбург' },
  { v: 330,  n: 'UTC+05:30 · Дели' },
  { v: 345,  n: 'UTC+05:45 · Катманду' },
  { v: 360,  n: 'UTC+06:00 · Омск, Дакка' },
  { v: 420,  n: 'UTC+07:00 · Бангкок, Красноярск' },
  { v: 480,  n: 'UTC+08:00 · Пекин, Иркутск' },
  { v: 540,  n: 'UTC+09:00 · Токио, Якутск' },
  { v: 570,  n: 'UTC+09:30 · Дарвин' },
  { v: 600,  n: 'UTC+10:00 · Владивосток, Сидней' },
  { v: 660,  n: 'UTC+11:00 · Магадан' },
  { v: 720,  n: 'UTC+12:00 · Камчатка, Окленд' },
  { v: 780,  n: 'UTC+13:00 · Тонга' },
  { v: 840,  n: 'UTC+14:00 · Кирибати' }
];

function fillTzSelect(value) {
  var sel = $('setTz');
  if (!sel) return;
  var html = '';
  for (var i = 0; i < TZ_OPTIONS.length; i++) {
    var o = TZ_OPTIONS[i];
    html += '<option value="' + o.v + '">' + o.n + '</option>';
  }
  sel.innerHTML = html;
  /* Exact match, else the nearest listed offset. */
  var best = TZ_OPTIONS[0].v, bestDiff = Infinity;
  for (var k = 0; k < TZ_OPTIONS.length; k++) {
    var diff = Math.abs(TZ_OPTIONS[k].v - value);
    if (diff < bestDiff) { bestDiff = diff; best = TZ_OPTIONS[k].v; }
  }
  sel.value = String(best);
}

function fillSyncSelect(value) {
  var sel = $('setSyncMin');
  if (!sel) return;
  var opts = ['15', '30', '60', '180', '360', '720', '1440'];
  if (opts.indexOf(String(value)) < 0) {
    var opt = document.createElement('option');
    opt.value = String(value);
    opt.textContent = 'каждые ' + value + ' мин';
    sel.appendChild(opt);
  }
  sel.value = String(value);
}

function loadSettings() {
  fetchJSON('/api/settings').then(function (cfg) {
    S.settings = cfg;
    var w = cfg.wifi || {}, n = cfg.ntp || {}, d = cfg.defaults || {};    $('setSsid').value = w.ssid || '';
    $('setPass').value = w.pass || '';
    $('setDhcp').value = w.dhcp ? '1' : '0';
    $('setIp').value = w.ip || '';
    $('setMask').value = w.mask || '';
    $('setGw').value = w.gw || '';
    $('setDns').value = w.dns || '';
    var ap = w.ap || {};
    if ($('setApEnabled')) $('setApEnabled').value = ap.enabled ? '1' : '0';
    if ($('setApSsid')) $('setApSsid').value = ap.ssid || '';
    if ($('setApPass')) $('setApPass').value = ap.pass || '';
    if ($('setApIp')) $('setApIp').value = ap.ip || '192.168.4.1';
    $('setNtpEnabled').value = n.enabled ? '1' : '0';
    $('setNtpServer').value = n.server || 'pool.ntp.org';
    if ($('setHttpTimeUrl')) $('setHttpTimeUrl').value = cfg.httpTime || '';
    fillTzSelect(n.tz || 0);
    fillSyncSelect(n.syncMin || 60);
    var def = (d.wifi ? 'Wi-Fi «' + d.wifi.ssid + '», ' +
      (d.wifi.dhcp ? 'DHCP' : d.wifi.ip) : '') +
      (d.ntp ? ' · NTP ' + d.ntp.server + ', ' + fmtTz(d.ntp.tz) + ', каждые ' + d.ntp.syncMin + ' мин' : '');
    var st = $('ntpStatus');
    if (st) st.textContent = 'Заводские значения (сброс вернёт их): ' + def;
    syncDhcpState();
    renderTimeSource();
  }).catch(function (e) {
    toast('Настройки недоступны', e.message, 'bad');
  });
}

function syncDhcpState() {
  var dhcp = $('setDhcp').value === '1';
  ['setIp', 'setMask', 'setGw', 'setDns'].forEach(function (id) {
    $(id).disabled = dhcp;
  });
}

function saveWifi() {
  var btn = $('saveWifi');
  btn.disabled = true;
  var wantDhcp = $('setDhcp').value === '1';
  var wantIp = $('setIp').value.trim();
  api('/api/settings/wifi', {
    ssid: $('setSsid').value.trim(),
    pass: $('setPass').value,
    dhcp: $('setDhcp').value,
    ip: wantIp,
    gw: $('setGw').value.trim(),
    mask: $('setMask').value.trim(),
    dns: $('setDns').value.trim(),
    apEnabled: $('setApEnabled') ? $('setApEnabled').value : '0',
    apSsid: $('setApSsid') ? $('setApSsid').value.trim() : '',
    apPass: $('setApPass') ? $('setApPass').value : '',
    apIp: $('setApIp') ? $('setApIp').value.trim() : ''
  }).then(function () {
    /* Кнопка должна снова стать активной и без перезагрузки страницы: раньше
     * disabled снимался только в обработчике ошибки. */
    btn.disabled = false;
    /* A static address means the board will answer on a different IP: keep the
     * user on it instead of leaving a dead page behind. */
    if (!wantDhcp && wantIp && wantIp !== location.hostname) {
      toast('Wi-Fi сохранён', 'Плата переходит на ' + wantIp + ' — страница откроется по новому адресу', 'ok');
      setTimeout(function () { location.href = 'http://' + wantIp + '/'; }, 2600);
      return;
    }
    toast('Wi-Fi сохранён', 'Плата переподключается; адрес может измениться.', 'ok');
    setTimeout(loadSettings, 1500);
  }).catch(function (e) {
    toast('Не сохранено', e.message, 'bad');
    btn.disabled = false;
  });
}

function saveNtp() {
  var btn = $('saveNtp');
  btn.disabled = true;
  api('/api/settings/ntp', {
    enabled: $('setNtpEnabled').value,
    server: $('setNtpServer').value.trim(),
    tz: $('setTz').value,
    syncMin: $('setSyncMin').value
  }).then(function () {
    if ($('setHttpTimeUrl')) {
      return api('/api/settings/httptime', { url: $('setHttpTimeUrl').value.trim() });
    }
  }).then(function () {
    toast('Время сохранено', 'SNTP перезапущен с новыми параметрами.', 'ok');
    loadSettings();
    pollStatus();
  }).catch(function (e) {
    toast('Не сохранено', e.message, 'bad');
  }).then(function () { btn.disabled = false; });
}

function syncNow() {
  api('/api/time/sync').then(function () {
    toast('Синхронизация', 'Запрошен ответ от NTP-сервера.', '');
    setTimeout(function () { pollStatus(); }, 1500);
  }).catch(function (e) {
    toast('Не удалось', e.message, 'bad');
  });
}

function httpTimeCheck() {
  var out = $('httpTimeResult');
  if (out) out.textContent = 'запрос…';
  api('/api/time/http').then(function () {
    toast('HTTP-время', 'Запрос поставлен в очередь модема.', 'ok');
    var tries = 0;
    var timer = setInterval(function () {
      fetchJSON('/api/time').then(function (t) {
        if (out) out.textContent = t.httpTime || '';
        if (t.httpTime && t.httpTime !== 'запрос…') {
          clearInterval(timer);
        }
      }).catch(function () {});
      if (++tries >= 15) clearInterval(timer);
    }, 2000);
  }).catch(function (e) {
    if (out) out.textContent = 'ошибка';
    toast('Не удалось', e.message, 'bad');
  });
}

function saveHttpTime() {
  var btn = $('saveHttpTime');
  if (btn) btn.disabled = true;
  api('/api/settings/httptime', { url: $('setHttpTimeUrl').value.trim() }).then(function () {
    toast('URL времени сохранён', 'HTTP-источник обновлён.', 'ok');
  }).catch(function (e) {
    toast('Не сохранено', e.message, 'bad');
  }).then(function () { if (btn) btn.disabled = false; });
}

/* Ручная установка часов. Время вводится в местном поясе браузера, на плату
 * уходит unix (UTC). Прошивка помечает его как «не синхронизировано >72 ч». */
function setTimeManual() {
  var f = $('setTimeManual');
  if (!f || !f.value) {
    toast('Время', 'Укажите дату и время', 'warn');
    return;
  }
  var d = new Date(f.value);
  if (isNaN(d.getTime())) {
    toast('Время', 'Некорректная дата и время', 'warn');
    return;
  }
  var sec = Math.floor(d.getTime() / 1000);
  var btn = $('timeSetManual');
  if (btn) btn.disabled = true;
  api('/api/time/set', { unix: sec }).then(function () {
    toast('Время установлено', 'Вручную; считается «не синхронизировано более 72 ч»', 'ok');
    pollStatus();
    loadSettings();
  }).catch(function (e) {
    toast('Не установлено', e.message, 'bad');
  }).then(function () { if (btn) btn.disabled = false; });
}

function renderTimeSource() {
  var el = $('lastSyncSource');
  if (!el) return;
  fetchJSON('/api/time').then(function (t) {
    if (t.source === 1) {
      el.textContent = 'NTP';
      el.className = 'v ok';
    } else if (t.source === 2) {
      el.textContent = 'HTTP (модем)';
      el.className = 'v';
    } else if (t.source === 3) {
      el.textContent = 'Ручной ввод';
      el.className = 'v';
    } else {
      el.textContent = '—';
      el.className = 'v';
    }
  }).catch(function () {});
}

function factoryReset() {
  if (!window.confirm('Сбросить Wi-Fi, NTP и таблицу Bluetooth-устройств к заводским значениям?\n\n' +
    'НЕ удаляются: прошивка, журнал событий, счётчик загрузок.')) return;
  api('/api/settings/reset').then(function () {
    toast('Сброс выполнен', 'Wi-Fi, NTP и устройства вернулись к заводским.', 'ok');
    loadSettings();
  }).catch(function (e) {
    toast('Не удалось сбросить', e.message, 'bad');
  });
}

function doReboot() {
  if (!window.confirm('Перезагрузить плату?')) return;
  api('/api/reboot').then(function () {
    toast('Перезагрузка', 'Плата уйдёт в перезагрузку.', '');
  }).catch(function () {
    /* The connection usually drops before the reply arrives. */
    toast('Перезагрузка', 'Связь с платой прервалась — это ожидаемо.', '');
  });
}

/* Keep "последняя синхронизация от" fresh. */
setInterval(function () {
  if (S.view === 'system') renderTimeSource();
}, 10000);

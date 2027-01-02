/* sysdash — базовые помощники: состояние, опрос, всплывающие уведомления, форматирование. */
'use strict';

var S = {
  status: null,
  wifi: null,
  devices: [],
  btStatus: null,
  candidates: [],
  settings: null,
  history: [],
  lastEventId: 0,
  lastLightSeq: 0,
  bootTime: null,
  uptimeAtLoad: 0,
  lastPoll: 0,
  lastPollAttempt: 0,
  failures: 0,
  statusBusy: false,
  wifiBusy: false,
  devicesBusy: false,
  timeBusy: false,
  primaryNet: 'none',
  proxyCfg: null,
  proxyStatus: null,
  view: 'system',
  dialog: { mode: 'add', addr: '', name: '' },
  journalQueue: [],
  journalBusy: false,
  journalTimer: null
};

var $ = function (id) { return document.getElementById(id); };
var HISTORY_MAX = 300;
var VIEWS = ['system', 'bluetooth', 'sim', 'gpio', 'logic'];
var TZ_NAME = ['ОТКРЫТЬ', 'ЗАКРЫТЬ', 'СТОП'];

/* ---------- форматирование ---------- */
function fmtKB(bytes) {
  var kb = bytes / 1024;
  if (kb >= 1024) return (kb / 1024).toFixed(2) + ' МБ';
  return kb.toFixed(kb >= 100 ? 0 : 1) + ' КБ';
}
function fmtMB(bytes, digits) {
  return (bytes / (1024 * 1024)).toFixed(digits === undefined ? 2 : digits) + ' МБ';
}
function fmtBytes(bytes) {
  if (bytes >= 1024 * 1024) return (bytes / (1024 * 1024)).toFixed(1) + ' МБ';
  if (bytes >= 1024) return (bytes / 1024).toFixed(1) + ' КБ';
  return bytes + ' Б';
}
function fmtSpeed(kbps) {
  if (!kbps || kbps <= 0) return '—';
  if (kbps >= 1000) return (kbps / 1000).toFixed(1) + ' Мбит/с';
  return Math.round(kbps) + ' кбит/с';
}
function fmtUptime(sec) {
  sec = Math.max(0, Math.floor(sec));
  var d = Math.floor(sec / 86400);
  var h = Math.floor((sec % 86400) / 3600);
  var m = Math.floor((sec % 3600) / 60);
  var s = sec % 60;
  if (d > 0) return d + ' д ' + h + ' ч ' + m + ' м';
  if (h > 0) return h + ' ч ' + m + ' м';
  if (m > 0) return m + ' м ' + s + ' с';
  return s + ' с';
}
function pad2(n) { return (n < 10 ? '0' : '') + n; }
function fmtHms(sec) {
  sec = Math.max(0, Math.floor(sec)) % 86400;
  return pad2(Math.floor(sec / 3600)) + ':' + pad2(Math.floor((sec % 3600) / 60)) + ':' + pad2(sec % 60);
}
function fmtTz(min) {
  var sign = min < 0 ? '-' : '+';
  var a = Math.abs(min);
  return 'UTC' + sign + pad2(Math.floor(a / 60)) + ':' + pad2(a % 60);
}
function pct(a, b) { return b > 0 ? Math.max(0, Math.min(100, 100 * a / b)) : 0; }
function clamp(v, lo, hi) { return v < lo ? lo : (v > hi ? hi : v); }
function esc(s) {
  return String(s === undefined || s === null ? '' : s)
    .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;').replace(/'/g, '&#39;');
}

function rssiLevel(rssi) {
  if (!rssi || rssi < -127) return 0;
  if (rssi >= -60) return 4;
  if (rssi >= -70) return 3;
  if (rssi >= -80) return 2;
  return 1;
}
function rssiText(rssi) {
  return (rssi && rssi > -127) ? rssi + ' dBm' : '—';
}
function qualityPct(rssi) {
  if (!rssi || rssi < -127) return 0;
  return clamp(Math.round((rssi + 90) * 100 / 60), 0, 100);
}

/* API перенумеровывает esp_reset_reason_t по-своему (см. sysinfo.c):
 * 8 = просадка питания, 9 = глубокий сон. Эту таблицу нужно синхронизировать с sysinfo.c. */
var RESET_NAMES = {
  0: 'не известно', 1: 'включение питания', 2: 'внешний сброс', 3: 'программный',
  4: 'паника', 5: 'Watchdog (int)', 6: 'Watchdog (task)', 7: 'Watchdog', 8: 'просадка питания',
  9: 'глубокий сон', 10: 'SDIO'
};
var BT_STATE_NAMES = { 0: 'выключен', 1: 'инициализация', 2: 'сканирование', 3: 'работает' };
var WIFI_STATE_NAMES = { 0: 'выключен', 1: 'подключение', 2: 'подключён', 3: 'ошибка' };

/* ---------- всплывающие уведомления ---------- */
/* Номер телефона: +7XXXXXXXXXX / 8XXXXXXXXXX / 7XXXXXXXXXX / XXXXXXXXXX
 * (10 цифр); пробелы, скобки и дефисы отбрасываются. Пустое значение — не
 * номер (допустимость пустого проверяет вызывающий код). */
function phoneValid(v) {
  var s = String(v || '').replace(/[\s()\-]/g, '');
  if (!s) return false;
  return /^(\+7|7|8)\d{10}$/.test(s) || /^\d{10}$/.test(s);
}

/* Подсветка неверного номера в поле ввода. allowEmpty — пустое допустимо. */
function phoneMark(inp, allowEmpty) {
  if (!inp) return true;
  var v = String(inp.value || '').trim();
  var ok = (v === '' && allowEmpty) || phoneValid(v);
  inp.classList.toggle('invalid', !ok);
  return ok;
}

const PHONE_HINT = 'Неверный номер: +7XXXXXXXXXX, 8XXXXXXXXXX, 7XXXXXXXXXX или XXXXXXXXXX (10 цифр)';

/* Всплывающие уведомления тоже попадают в журнал событий: запись уходит
 * через /api/events/add в общее кольцо платы. Оттуда её получают все страницы
 * (журнал дублируется на «Системе» и «Пултах») через S.events/onNewEvent. */
function journalToast(title, message, kind) {
  try {
    if (typeof fetch !== 'function') return;
    var k = (kind === 'bad' || kind === 'error') ? 'bad' : (kind === 'warn' ? 'warn' : 'ok');
    S.journalQueue = S.journalQueue || [];
    S.journalQueue.push({ kind: k, title: title || '', message: message || '' });
    if (S.journalQueue.length > 200) S.journalQueue.splice(0, S.journalQueue.length - 200);
    journalPersistQueue();
    flushJournalQueue();
  } catch (e) {}
}

var JOURNAL_PENDING_KEY = 'tcalldash-journal-pending';
function journalPersistQueue() {
  try {
    if (S.journalQueue && S.journalQueue.length) {
      localStorage.setItem(JOURNAL_PENDING_KEY, JSON.stringify(S.journalQueue));
    } else {
      localStorage.removeItem(JOURNAL_PENDING_KEY);
    }
  } catch (e) {}
}
function journalLoadPending() {
  try {
    var q = JSON.parse(localStorage.getItem(JOURNAL_PENDING_KEY) || '[]');
    if (Array.isArray(q) && q.length) {
      S.journalQueue = q.concat(S.journalQueue || []);
    }
  } catch (e) {}
}
function flushJournalQueue() {
  if (S.journalBusy || !S.journalQueue || !S.journalQueue.length) return;
  if (typeof fetch !== 'function') return;
  S.journalBusy = true;
  var item = S.journalQueue[0];
  fetch('/api/events/add', {
    method: 'POST', cache: 'no-store',
    headers: { 'Content-Type': 'application/json', 'Accept': 'application/json' },
    body: JSON.stringify(item)
  }).then(function (r) {
    if (!r.ok) throw new Error('HTTP ' + r.status);
    S.journalQueue.shift();
    S.journalBusy = false;
    journalPersistQueue();
    if (S.journalQueue.length) flushJournalQueue();
  }).catch(function () {
    S.journalBusy = false;
    if (!S.journalTimer) {
      S.journalTimer = setTimeout(function () {
        S.journalTimer = null;
        flushJournalQueue();
      }, 2000);
    }
  });
}

function toast(title, message, kind, noJournal) {
  if (!noJournal) journalToast(title, message, kind);
  var box = $('toasts');
  /* Держим короткий стек, а не одну строку: несколько нажатий подряд должны
   * читаться вместе, но даже при «мигающей» связи уведомления не закроют экран. */
  var live = box.querySelectorAll('.toast');
  for (var i = 0; i < live.length - 5; i++) {
    live[i].remove();
  }
  /* Разносим появление по времени: несколько событий за один опрос раньше
   * возникали и исчезали синхронно, что выглядело как мерцание. */
  var now = Date.now();
  var at = S.toastAt || 0;
  var wait = at > now ? (at - now) : 0;
  S.toastAt = Math.max(now, at) + 220;
  var show = function () {
    var el = document.createElement('div');
    el.className = 'toast ' + (kind || '');
    var t = document.createElement('div'); t.className = 't'; t.textContent = title;
    el.appendChild(t);
    if (message) {
      var m = document.createElement('div'); m.className = 'm'; m.textContent = message;
      el.appendChild(m);
    }
    box.appendChild(el);
    setTimeout(function () {
      el.style.transition = 'opacity .3s';
      el.style.opacity = '0';
      setTimeout(function () { el.remove(); }, 320);
    }, 4600);
  };
  if (wait > 0) {
    setTimeout(show, wait);
  } else {
    show();
  }
}

/* Одно и то же уведомление (тип + устройство) какое-то время не повторяется:
 * иначе частые подключения и отключения засыпали бы угол экрана. */
function toastOnce(key, title, message, kind, quietMs, noJournal) {
  var now = Date.now();
  S.toastSeen = S.toastSeen || {};
  if (S.toastSeen[key] && now - S.toastSeen[key] < (quietMs || 15000)) {
    return;
  }
  S.toastSeen[key] = now;
  toast(title, message, kind, noJournal);
}

/* Квота вместо жёсткого «раз в N секунд»: устройство, отправляющее несколько
 * команд подряд, показывает их все (до `limit`), и только потом замолкает.
 * Старый код терял второе и третье нажатия одного и того же пульта. */
function toastQuota(key, limit, windowMs, title, message, kind, noJournal) {
  var now = Date.now();
  S.toastQuota = S.toastQuota || {};
  var b = S.toastQuota[key];
  if (!b || now - b.since > windowMs) {
    b = S.toastQuota[key] = { since: now, n: 0 };
  }
  if (b.n >= limit) return;
  b.n++;
  toast(title, message, kind, noJournal);
}

/* ---------- навигация ---------- */
function setView(name) {
  if (VIEWS.indexOf(name) < 0) name = 'system';
  S.view = name;
  var items = document.querySelectorAll('.nav-item');
  for (var i = 0; i < items.length; i++) {
    items[i].classList.toggle('active', items[i].getAttribute('data-view') === name);
  }
  for (var v = 0; v < VIEWS.length; v++) {
    var sec = $('view-' + VIEWS[v]);
    if (sec) sec.classList.toggle('active', VIEWS[v] === name);
  }
  try { location.hash = '#' + name; } catch (e) {}
  if (name === 'system') {
    drawCharts();
    loadSettings();
    /* Жёсткое обновление не должно отправлять пять API-запросов залпом:
     * сначала status+settings, затем остальные карточки с разнесением по фазе. */
    if (S.sysTimers) for (var st = 0; st < S.sysTimers.length; st++) clearTimeout(S.sysTimers[st]);
    S.sysTimers = [
      setTimeout(function () { if (S.view === 'system') loadNotify(); }, 200),
      setTimeout(function () { if (S.view === 'system') pollWifi(); }, 500),
      setTimeout(function () { if (S.view === 'system') pollTime(); }, 750)
    ];
  }
  if (name === 'bluetooth') pollDevices();
  if (name === 'sim') simEnter(); else simLeave();
  if (name === 'gpio') gpioEnter(); else gpioLeave();
  if (name === 'logic') logicEnter(); else logicLeave();
}

/* Правило обновления интерфейса: живые данные активного экрана обновляются
 * не реже раза в секунду. Новые приборы/поля не должны создавать отдельный
 * HTTP-запрос на каждый элемент — данные идут пакетом (см. docs/UI_REFRESH_RULE.md). */
var UI_LIVE_PERIOD_MS = 1000;

/* Числовые поля: HTML min/max — это диапазон, который обязан совпадать с
 * ограничениями движка/сервера. Во время ввода недопустимое значение только
 * подсвечивается и не применяется; при подтверждении/потере фокуса
 * ограничивается границей. Это не даёт сохранить значение вне диапазона. */
function numberInputValid(t) {
  if (!t || t.type !== 'number') return true;
  if (t.value.trim() === '') return true;
  var v = Number(t.value);
  if (!isFinite(v)) return false;
  if (t.min !== '' && v < Number(t.min)) return false;
  if (t.max !== '' && v > Number(t.max)) return false;
  return true;
}

function clampNumberInput(t) {
  if (!t || t.type !== 'number' || t.value.trim() === '') return;
  var v = Number(t.value);
  if (!isFinite(v)) return;
  var changed = false;
  if (t.min !== '' && v < Number(t.min)) { v = Number(t.min); changed = true; }
  if (t.max !== '' && v > Number(t.max)) { v = Number(t.max); changed = true; }
  if (changed) t.value = String(v);
  t.classList.remove('invalid');
}

document.addEventListener('input', function (e) {
  var t = e.target;
  if (!t || t.type !== 'number') return;
  if (!numberInputValid(t)) t.classList.add('invalid');
  else t.classList.remove('invalid');
});
document.addEventListener('change', function (e) {
  clampNumberInput(e.target);
});
document.addEventListener('focusout', function (e) {
  clampNumberInput(e.target);
});

/* ---------- сеть ---------- */
function fetchJSON(url, opts) {
  opts = opts || {};
  var timeoutMs = Number(opts.timeoutMs) || 6000;
  delete opts.timeoutMs;
  opts.cache = 'no-store';
  opts.headers = opts.headers || { 'Accept': 'application/json' };
  /* GET-опросы не должны висеть вечно: иначе таймер продолжает плодить
   * запросы к уже перегруженной плате, и очередь растёт без предела. */
  var ctrl = null;
  var timer = null;
  if (!opts.signal && typeof AbortController !== 'undefined') {
    ctrl = new AbortController();
    opts.signal = ctrl.signal;
    timer = setTimeout(function () { ctrl.abort(); }, timeoutMs);
  }
  var clearTimer = function () {
    if (timer) {
      clearTimeout(timer);
      timer = null;
    }
  };
  return fetch(url, opts).then(function (r) {
    if (!r.ok) throw new Error('HTTP ' + r.status);
    return r.json();
  }).then(function (data) {
    clearTimer();
    return data;
  }, function (e) {
    clearTimer();
    throw e;
  });
}

function api(path, params) {
  var q = [];
  for (var k in params || {}) {
    if (params[k] !== undefined && params[k] !== null) {
      q.push(encodeURIComponent(k) + '=' + encodeURIComponent(params[k]));
    }
  }
  var url = path + (q.length ? '?' + q.join('&') : '');
  return fetch(url, { method: 'POST', cache: 'no-store' }).then(function (r) {
    return r.json().catch(function () { return {}; }).then(function (body) {
      if (!r.ok || body.ok === false) throw new Error(body.error || ('HTTP ' + r.status));
      return body;
    });
  });
}

/* Первая плашка показывает состояние USB платы (IP5306: заряд идёт или завершён),
 * плашка Wi-Fi показывает, по-прежнему ли панель управления связывается с платой. */
function setConnection(ok, st) {
  var dot = $('chipLinkDot');
  var txt = $('chipLinkText');
  var chip = $('chipLink');
  var ip = st && st.ip5306;
  var usb = ip && (ip.chg === 1 || ip.full === 1) ? true
          : (ip && ip.present ? false : null);
  if (chip) chip.className = 'chip' + (usb === true ? ' ok' : (usb === false ? ' warn' : ''));
  if (dot) dot.className = 'dot' + (usb === true ? ' ok' : (usb === false ? ' warn' : ''));
  if (txt) {
    txt.textContent = usb === true ? 'USB Вкл.'
                    : (usb === false ? 'USB Откл.' : 'USB —');
  }
  var bt = st && st.bt;
  var btChip = $('chipBt');
  if (btChip && bt) {
    var btOn = (bt.state || 0) !== 0;
    btChip.className = 'chip' + (btOn ? ' ok' : ' warn');
    $('chipBtText').textContent = btOn ? 'BT Вкл.' : 'BT Откл.';
    var bd = $('chipBtDot');
    if (bd) bd.className = 'dot ' + (btOn ? 'ok' : 'warn');
  }
  if (!ok) {
    var w = $('chipWifi');
    var wt = $('chipWifiText');
    if (w) w.className = 'chip bad';
    if (wt) wt.textContent = 'нет связи с платой';
    var wd = $('chipWifiDot');
    if (wd) wd.className = 'dot bad';
    S.primaryNet = 'none';
    applyInternetMarker();
  }
  /* Плашки уведомлений (SMTP/Telegram/MQTT) — обновляет 18-notify.js. */
  if (typeof notifyChips === 'function') notifyChips(st);
}

/* ---------- опрос ---------- */
function pollStatus() {
  if (document.hidden || S.statusBusy || S.otaBusy) return;
  S.statusBusy = true;
  S.lastPollAttempt = Date.now();
  var url = '/api/status' + (S.lastEventId ? '?since=' + S.lastEventId : '');
  /* Статус — самый важный для индикатора связи запрос. 4 с вместо общих 6:
   * при реальной потере сети красный чип появляется примерно за 8 с (два
   * опроса подряд), а не через 16 с. Штатные ответы укладываются в ~0.1–1.7 с. */
  fetchJSON(url, { timeoutMs: 4000 }).then(function (st) {
    S.failures = 0;
    setConnection(true, st);
    /* Плата перезагрузилась (или ответила другая плата): её идентификаторы событий и
     * счётчик светофора снова начинаются с нуля, поэтому курсоры, которые хранит эта страница,
     * отфильтровали бы всё до ручного обновления. */
    if (typeof S.prevUptime === 'number' && st.uptime + 2 < S.prevUptime) {
      S.lastEventId = 0;
      S.lastLightSeq = 0;
      S.history = [];
      /* ID событий после перезагрузки начинаются снова с 1. Старый S.events
       * с такими же id раньше заставлял onNewEvent() считать НОВЫЕ команды
       * дубликатами и молча их выбрасывать. */
      S.events = [];
      S.eventsLoaded = false;
      S.prevUptime = st.uptime;
      S.lastPoll = Date.now();
      if (typeof renderEventLists === 'function') renderEventLists();
      if (typeof loadEvents === 'function') {
        S.eventsLoaded = true;
        loadEvents();
      }
      return;
    }
    S.prevUptime = st.uptime;
    if (st.light && st.light.seq < S.lastLightSeq) S.lastLightSeq = 0;
    S.status = st;
    S.lastPoll = Date.now();
    if (S.bootTime === null) {
      S.bootTime = Date.now();
      S.uptimeAtLoad = st.uptime;
    }
    if (st.events && st.events.length) {
      /* При самом первом опросе (или сразу после перезагрузки) плата может вернуть
       * накопленные события; показ их как уведомлений завалил бы экран. */
      var backlog = !S.lastEventId;
      for (var i = 0; i < st.events.length; i++) {
        var ev = st.events[i];
        if (ev.id > S.lastEventId) S.lastEventId = ev.id;
        onNewEvent(ev, backlog);
      }
    }
    if (st.light) applyLight(st.light);
    pushSample(st);
    renderSystem(st);
  }).catch(function () {
    S.failures++;
    /* Одиночный таймаут не означает потерю связи: плата может быть занята
     * (запись NVS, BLE, PPP), а ответ пришёл бы через мгновение после
     * аборта fetch. Красным показываем только после двух неудач подряд;
     * успешный следующий опрос сразу возвращает зелёный чип. */
    if (S.failures >= 2) setConnection(false);
  }).then(function () {
    S.statusBusy = false;
  });
}

/* Страховка только для реально зависшего запроса: fetchJSON сам абортит его
 * через 6 с. Следим за временем НАЧАЛА попытки, а не последнего успеха —
 * иначе медленный (но нормальный) ответ успевал бы покрасить чип в красный
 * ещё до завершения запроса. */
function watchConnection() {
  if (!document.hidden && !S.otaBusy && S.statusBusy && S.lastPollAttempt &&
      Date.now() - S.lastPollAttempt > 9000) {
    setConnection(false);
  }
}

/* Голубой глобус в верхнем баре — только у основного интернет-канала
 * (сетевой интерфейс платы по умолчанию: Wi-Fi или PPP-модем). Стоит внутри текста плашки
 * сразу правее полосок уровня сигнала. */
var NET_GLOBE_SVG = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" ' +
  'stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">' +
  '<circle cx="12" cy="12" r="9"/><path d="M3 12h18"/>' +
  '<path d="M12 3a15 15 0 0 1 0 18"/><path d="M12 3a15 15 0 0 0 0 18"/></svg>';

function applyInternetMarker() {
  var dots = [$('chipWifiDot'), $('chipSimDot')];
  dots.forEach(function (el) {
    if (!el) return;
    el.querySelectorAll('.net-globe').forEach(function (g) { g.remove(); });
    el.classList.remove('has-globe');
  });
  /* Убираем и старую позицию «после полосок», если страница пришла из кэша. */
  [$('chipWifiText'), $('chipSimText')].forEach(function (el) {
    if (el) el.querySelectorAll('.net-globe').forEach(function (g) { g.remove(); });
  });
  var primary = S.primaryNet || 'none';
  var dot = primary === 'wifi' ? $('chipWifiDot') : (primary === 'gprs' ? $('chipSimDot') : null);
  if (!dot) return;
  var globe = document.createElement('span');
  globe.className = 'net-globe';
  globe.title = primary === 'wifi' ? 'Интернет: основной канал — Wi-Fi'
                                   : 'Интернет: основной канал — GPRS (PPP)';
  globe.innerHTML = NET_GLOBE_SVG;
  dot.appendChild(globe);
  dot.classList.add('has-globe');
}

function pollWifi() {
  if (document.hidden || S.wifiBusy || S.otaBusy || S.view !== 'system') return;
  S.wifiBusy = true;
  fetchJSON('/api/wifi').then(function (w) {
    S.wifi = w;
    renderWifiCard(w);
  }).catch(function () {}).then(function () { S.wifiBusy = false; });
}

function pollDevices() {
  if (document.hidden || S.devicesBusy || S.otaBusy || S.view !== 'bluetooth') return;
  S.devicesBusy = true;
  fetchJSON('/api/bt/devices').then(function (r) {
  S.btStatus = r;
  if (typeof setBtActionNames === 'function') setBtActionNames(r.actionNames);
  S.devices = (r.devices || []).filter(function (d) { return d.saved; });
    S.pairable = (r.devices || []).filter(function (d) { return !d.saved; });
    renderBluetooth(r);
  }).catch(function () {}).then(function () { S.devicesBusy = false; });
}

function pollTime() {
  if (document.hidden || S.timeBusy || S.otaBusy || S.view !== 'system') return;
  S.timeBusy = true;
  fetchJSON('/api/time').then(function (t) { S.timeInfo = t; }).catch(function () {})
    .then(function () { S.timeBusy = false; });
}

function pollAll() {
  pollStatus();
  /* Остальные стартовые запросы запускает setView('system') по фазам;
   * для других вкладок — соответствующие enter-обработчики. */
}

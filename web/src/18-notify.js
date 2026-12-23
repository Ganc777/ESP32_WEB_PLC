/* tcalldash — страница «Система»: карточки уведомлений.
 *
 * Telegram-бот, почтовый клиент (SMTP) и MQTT-клиент. Поля и чекбоксы хранятся
 * в NVS платы (GET/POST /api/notify); пароли — в type="password" и
 * раскрываются кнопкой-глазом (.pw-eye, обработчик в 13-boot.js).
 *
 * События — те же, что у блока логики «Событие», плюс «Температура чипа»:
 * бит i маски = NT_EVENTS[i]. Уведомление уходит при любом изменении
 * состояния (появилось/пропало). Периодический отчёт (день/неделя/месяц
 * в 12:00) и отчёт о перезагрузке (через 3 с) — как в примере проекта.
 *
 * Интерфейс отправки (select в каждой карточке): 0 — только Wi-Fi,
 * 1 — Wi-Fi, при отказе резерв GPRS, 2 — только GPRS (модем SIM800L).
 */
'use strict';

/* Названия событий — порядок совпадает с битами маски в notify.h. */
var NT_EVENTS = [
  'Питание от USB', 'Заряд АКБ', 'Время не установлено', 'Время не синхронизировано',
  'Перезагрузка', 'WiFi соединение', 'Батарея ниже 3В', 'Модем питание',
  'GPRS подключен', 'SIM готова', 'SIM зарегистрирована', 'Температура чипа'
];

/* Чекбоксы событий для карточки: ch = tg / em / mq, mask — биты с платы. */
function ntEventsHtml(ch, mask) {
  var h = '';
  for (var i = 0; i < NT_EVENTS.length; i++) {
    h += '<label title="' + NT_EVENTS[i] + '"><input type="checkbox" id="' + ch + 'Ev' + i + '"' +
         ((mask & (1 << i)) ? ' checked' : '') + '> ' + NT_EVENTS[i] + '</label>';
  }
  return h;
}

/* Обратное: маска событий из отмеченных чекбоксов карточки. */
function ntMask(ch) {
  var m = 0;
  for (var i = 0; i < NT_EVENTS.length; i++) {
    var el = $(ch + 'Ev' + i);
    if (el && el.checked) m |= (1 << i);
  }
  return m;
}

/* Строка статуса канала: текст + счётчик отправленных. */
function ntStatusHtml(st) {
  st = st || {};
  return 'Статус: <b>' + esc(st.text || '—') + '</b>' +
         (st.sent ? ' · отправлено: ' + st.sent : '');
}

function tgProxyTypeName(type, tls) {
  var base = Number(type) === 1 ? 'HTTP CONNECT' : 'SOCKS5';
  return base + ' / ' + (Number(tls) ? 'TLS' : 'plain');
}

function tgProxyDefaultPort(type, tls) {
  type = Number(type) || 0;
  tls = Number(tls) || 0;
  if (type === 1) return tls ? 3129 : 3128;
  return tls ? 1081 : 1080;
}

function tgProxySyncPort() {
  var el = $('tgProxyPort');
  if (!el) return;
  var defaults = [1080, 1081, 3128, 3129];
  var cur = Number(el.value);
  if (!el.value.trim() || defaults.indexOf(cur) >= 0) {
    el.value = String(tgProxyDefaultPort($('tgProxyType') ? $('tgProxyType').value : 0,
                                         $('tgProxyTls') ? $('tgProxyTls').value : 0));
  }
}

/* Строка статуса прокси — вверху карточки Telegram. Показывает выбранный
 * режим и результат последней проверки/отправки (сохраняется на плате). */
function renderTgProxyStatus() {
  var el = $('tgProxyStatus');
  if (!el) return;
  var px = S.proxyCfg || {};
  var pst = S.proxyStatus || {};
  var mode = Number(px.mode || 0);
  if (!mode) {
    el.innerHTML = 'Прокси: <b>выключен</b> — Telegram идёт напрямую';
    return;
  }
  var modeName = mode === 1 ? 'оба канала' : (mode === 2 ? 'только Wi-Fi' : (mode === 3 ? 'только GPRS' : ''));
  var label = (pst.text && pst.text !== 'Выключен' && pst.text !== 'Настроен, не проверен')
    ? pst.text
    : 'настроен, не проверен';
  if (!px.host || !px.port) {
    label = 'не настроен — укажите адрес и порт';
  } else if (Number(pst.state) === 1) {
    label = tgProxyTypeName(px.type, px.tls) + ' → ' + px.host + ':' + px.port + ' · не проверен';
  }
  el.innerHTML = 'Прокси: <b>' + esc(label) + '</b>' + (modeName ? ' · ' + esc(modeName) : '');
}

/* Заполняет все поля карточек из ответа /api/notify (поля + статусы). */
function notifyFill(d) {
  var tg = d.tg || {}, em = d.em || {}, mq = d.mq || {}, tp = d.temp || {}, st = d.status || {};
  $('tgToken').value = tg.token || '';
  $('tgChat').value = tg.chat || '';
  $('tgEnable').value = tg.enable ? '1' : '0';
  if ($('tgRx')) $('tgRx').checked = !!tg.rx;
  $('tgPeriod').value = String(tg.period || 0);
  $('tgEvents').innerHTML = ntEventsHtml('tg', tg.events || 0);

  var px = d.proxy || {};
  S.proxyCfg = px;
  S.proxyStatus = st.proxy || {};
  if ($('tgProxyMode')) $('tgProxyMode').value = String(px.mode !== undefined ? px.mode : (px.enable ? 1 : 0));
  if ($('tgProxyType')) $('tgProxyType').value = String(px.type || 0);
  if ($('tgProxyTls')) $('tgProxyTls').value = px.tls ? '1' : '0';
  if ($('tgProxyHost')) $('tgProxyHost').value = px.host || '';
  if ($('tgProxyPort')) $('tgProxyPort').value = px.port ? String(px.port) :
    String(tgProxyDefaultPort(px.type || 0, px.tls || 0));
  if ($('tgProxyUser')) $('tgProxyUser').value = px.user || '';
  if ($('tgProxyPass')) $('tgProxyPass').value = px.pass || '';
  renderTgProxyStatus();

  $('emHost').value = em.host || '';
  $('emPort').value = em.port || 465;
  $('emUser').value = em.user || '';
  $('emPass').value = em.pass || '';
  $('emFrom').value = em.from || '';
  $('emTo').value = em.to || '';
  $('emEnable').value = em.enable ? '1' : '0';
  if ($('emRx')) $('emRx').value = em.rx ? '1' : '0';
  if ($('emImapHost')) $('emImapHost').value = em.imap_host || (em.host === 'smtp.mail.ru' ? 'imap.mail.ru' : '');
  if ($('emImapPort')) $('emImapPort').value = em.imap_port || 993;
  if ($('emImapPeriod')) $('emImapPeriod').value = String(em.imap_period || 1);
  $('emPeriod').value = String(em.period || 0);
  $('emEvents').innerHTML = ntEventsHtml('em', em.events || 0);

  $('mqHost').value = mq.host || '';
  $('mqPort').value = mq.port || 1883;
  $('mqUser').value = mq.user || '';
  $('mqPass').value = mq.pass || '';
  $('mqClient').value = mq.client || '';
  $('mqBase').value = mq.base || 'tcalldash';
  $('mqEnable').value = mq.enable ? '1' : '0';
  $('mqPeriod').value = mq.period_s || 0;
  $('mqEvents').innerHTML = ntEventsHtml('mq', mq.events || 0);

  /* Пороги температуры общие для всех каналов — показываем во всех карточках. */
  var hi = tp.high || 75, lo = tp.low || 70;
  ['tg', 'em', 'mq'].forEach(function (ch) {
    $(ch + 'TempHi').value = hi;
    $(ch + 'TempLo').value = lo;
  });
  if ($('tgProxyTest')) $('tgProxyTest').addEventListener('click', notifyProxyTest);
  ['tgProxyType', 'tgProxyTls'].forEach(function (id) {
    var el = $(id);
    if (el) el.addEventListener('change', tgProxySyncPort);
  });

  $('tgStatus').innerHTML = ntStatusHtml(st.tg);
  $('emStatus').innerHTML = ntStatusHtml(st.em);
  $('mqStatus').innerHTML = ntStatusHtml(st.mq);
}

/* Загрузка конфигурации и статусов с платы; при первом вызове вешает обработчики. */
function loadNotify() {
  bindNotify();
  fetchJSON('/api/notify').then(function (d) {
    notifyFill(d);
  }).catch(function () {});
}

/* Обработчики: «Сохранить» (JSON-телом) и «Тест» (POST ?ch=0|1|2). */
var ntBound = false;
function bindNotify() {
  if (ntBound) return;
  ntBound = true;
  var names = { tg: 'Telegram', em: 'Почта', mq: 'MQTT' };
  ['tg', 'em', 'mq'].forEach(function (ch) {
    var save = $(ch + 'Save'), reset = $(ch + 'Reset'), test = $(ch + 'Test');
    if (save) save.addEventListener('click', notifySave);
    if (reset) reset.addEventListener('click', loadNotify);
    if (test) test.addEventListener('click', function () {
      if (ch === 'tg') notifyTest(0);
      else if (ch === 'em') notifyTest(1);
      else notifyTest(2);
    });
  });
  /* Пороги температуры: правка в любой карточке дублируется в остальные,
   * чтобы «Сохранить» из любой карточки записала одно и то же значение. */
  ['tg', 'em', 'mq'].forEach(function (ch) {
    ['TempHi', 'TempLo'].forEach(function (k) {
      var el = $(ch + k);
      if (!el) return;
      el.addEventListener('input', function () {
        ['tg', 'em', 'mq'].forEach(function (o) {
          var oe = $(o + k);
          if (oe && oe !== el) oe.value = el.value;
        });
      });
    });
  });
}

/* Сохранение: собираем JSON всех трёх карточек и отправляем в /api/notify.
 * Пороги температуры берём из карточки Telegram (они синхронизированы). */
function notifySave() {
  var cfg = {
    tg: {
      enable: Number($('tgEnable').value), rx: $('tgRx').checked ? 1 : 0,
      period: Number($('tgPeriod').value), events: ntMask('tg'),
      token: $('tgToken').value.trim(), chat: $('tgChat').value.trim()
    },
    proxy: {
      mode: Number($('tgProxyMode').value), type: Number($('tgProxyType').value),
      tls: Number($('tgProxyTls').value), host: $('tgProxyHost').value.trim(),
      port: Number($('tgProxyPort').value) || 0,
      user: $('tgProxyUser').value.trim(), pass: $('tgProxyPass').value
    },
    em: {
      enable: Number($('emEnable').value),
      period: Number($('emPeriod').value), events: ntMask('em'),
      host: $('emHost').value.trim(), port: Number($('emPort').value) || 465,
      user: $('emUser').value.trim(), pass: $('emPass').value,
      from: $('emFrom').value.trim(), to: $('emTo').value.trim(),
      rx: $('emRx') ? ($('emRx').value === '1' ? 1 : 0) : 0,
      imap_host: $('emImapHost') ? $('emImapHost').value.trim() : '',
      imap_port: $('emImapPort') ? (Number($('emImapPort').value) || 993) : 993,
      imap_period: $('emImapPeriod') ? (Number($('emImapPeriod').value) || 1) : 1
    },
    mq: {
      enable: Number($('mqEnable').value),
      events: ntMask('mq'), period_s: Number($('mqPeriod').value) || 0,
      host: $('mqHost').value.trim(), port: Number($('mqPort').value) || 1883,
      user: $('mqUser').value.trim(), pass: $('mqPass').value,
      client: $('mqClient').value.trim(), base: $('mqBase').value.trim()
    },
    temp: {
      high: Number($('tgTempHi').value) || 75,
      low: Number($('tgTempLo').value) || 70
    }
  };
  return fetch('/api/notify', {
    method: 'POST', cache: 'no-store',
    headers: { 'Content-Type': 'application/json', 'Accept': 'application/json' },
    body: JSON.stringify(cfg)
  }).then(function (r) {
    return r.json().catch(function () { return {}; }).then(function (b) {
      if (!r.ok || b.ok === false) throw new Error(b.error || ('HTTP ' + r.status));
      toast('Уведомления', 'Настройки сохранены в NVS', 'ok');
      loadNotify();
    });
  }).catch(function (e) {
    toast('Не сохранено', e.message, 'bad');
  });
}

/* Тест канала: сервер ставит сообщение в очередь, статус обновится позже. */
function notifyTest(ch) {
  var names = ['Telegram', 'Почта', 'MQTT'];
  api('/api/notify/test', { ch: ch }).then(function () {
    toast(names[ch], 'Тестовое сообщение в очереди', 'ok');
    setTimeout(loadNotify, 2000);
  }).catch(function (e) {
    toast(names[ch], e.message, 'bad');
  });
}

/* Проверить сохранённый прокси. Сначала сохраняем поля карточки, затем
 * ставим проверку в очередь notify_task; её статус виден в строке сверху. */
function notifyProxyTest() {
  var btn = $('tgProxyTest');
  if (btn) btn.disabled = true;
  S.proxyCfg = {
    mode: Number($('tgProxyMode').value), type: Number($('tgProxyType').value),
    tls: Number($('tgProxyTls').value), host: $('tgProxyHost').value.trim(),
    port: Number($('tgProxyPort').value) || 0, user: $('tgProxyUser').value.trim(),
    pass: $('tgProxyPass').value
  };
  S.proxyStatus = { state: 4, text: 'Проверка прокси…' };
  renderTgProxyStatus();
  notifySave().then(function () {
    return api('/api/notify/proxytest');
  }).then(function () {
    var tries = 0;
    var timer = setInterval(function () {
      tries++;
      fetchJSON('/api/notify').then(function (d) {
        notifyFill(d);
        var pst = (d.status && d.status.proxy) || {};
        if (Number(pst.state) !== 4 || tries > 25) {
          clearInterval(timer);
          if (btn) btn.disabled = false;
          pollStatus();
        }
      }).catch(function () {
        if (tries > 25) {
          clearInterval(timer);
          if (btn) btn.disabled = false;
        }
      });
    }, 1000);
  }).catch(function (e) {
    if (btn) btn.disabled = false;
    toast('Прокси', e.message, 'bad');
  });
}

/* Плашки статусов уведомлений в шапке (SMTP / Telegram / MQTT).
 * Данные приходят в /api/status (поле notify) и обновляются общим опросом.
 * Цвет точки: зелёный — канал включён и настроен, жёлтый — не настроен,
 * красный — последняя отправка не удалась (текст ошибки — в подсказке),
 * серый — отправка выключена. */
function notifyChips(st) {
  var n = (st && st.notify) || {};
  if (n.proxy && S.proxyCfg) {
    S.proxyStatus = n.proxy;
    renderTgProxyStatus();
  }
  [['chipSmtp', 'em', 'SMTP'], ['chipTg', 'tg', 'Telegram'], ['chipMqtt', 'mq', 'MQTT']].forEach(function (a) {
    var chip = $(a[0]), dot = $(a[0] + 'Dot'), txt = $(a[0] + 'Text');
    if (!chip) return;
    var s = n[a[1]] || {};
    var stt = Number(s.state) || 0;
    var cls = stt === 2 ? 'ok' : (stt === 3 ? 'bad' : (stt === 1 ? 'warn' : ''));
    chip.className = 'chip' + (cls ? ' ' + cls : '');
    if (dot) dot.className = 'dot' + (cls ? ' ' + cls : '');
    if (txt) txt.textContent = a[2];
    chip.title = a[2] + ': ' + (s.text || '—') +
                 (s.sent ? ' · отправлено: ' + s.sent : '');
  });
  /* Плашка IMAP появляется только при включённом «Приём команд по почте». */
  var imapChip = $('chipImap');
  if (imapChip) {
    var im = n.imap || {};
    if (!im.enabled) {
      imapChip.style.display = 'none';
    } else {
      imapChip.style.display = '';
      var ist = Number(im.state) || 0;
      var icls = ist === 2 ? 'ok' : (ist === 3 ? 'bad' : (ist === 1 ? 'warn' : ''));
      imapChip.className = 'chip' + (icls ? ' ' + icls : '');
      var idot = $('chipImapDot'), itxt = $('chipImapText');
      if (idot) idot.className = 'dot' + (icls ? ' ' + icls : '');
      if (itxt) itxt.textContent = 'IMAP';
      imapChip.title = 'Почта (IMAP): ' + (im.text || '—');
    }
  }
  /* Текст в карточках обновляем на каждом /api/status, иначе чип уже
   * красный, а строка «Статус:» под ним остаётся старой до перезагрузки. */
  ['tg', 'em', 'mq'].forEach(function (ch) {
    var el = $(ch + 'Status');
    if (el && n[ch]) el.innerHTML = ntStatusHtml(n[ch]);
  });
}

/* tcalldash — «Система»: карточка «Резервное копирование».
 *
 * Чекбоксы (одни и те же в обе стороны):
 *   bkSec   — Пароли, ID и ключи
 *   bkIp    — IP адрес (настройки подключения)
 *   bkWifi  — Сеть WiFi
 *   bkTg    — Телеграм
 *   bkEm    — Почта
 *   bkMq    — MQTT (брокер)
 *   bkLogic — Логическая программа
 *   bkDevs  — Пульты (регистрации)
 *   bkMisc  — Прочие настройки (NTP, APN, GPRS, время, ссылки, R, входы, пороги)
 *
 * «Сохранить» — GET /api/backup?флаги=1… → JSON-файл на компьютер.
 * «Восстановить» — файл → POST /api/backup?флаги=1…: неотмеченные разделы
 *                  НЕ восстанавливаются, даже если есть в файле.
 *
 * Не сохраняется: журнал событий, лог, телеметрия, SMS, журнал звонков,
 * счётчики загрузок, тема браузера, прошивка и BLE-бонды пультов.
 */
'use strict';

/* Раздел → id чекбокса. Порядок важен для URL (стабильный). */
var BK_FIELDS = [
  ['secrets', 'bkSec'], ['ip', 'bkIp'], ['wifi', 'bkWifi'],
  ['tg', 'bkTg'], ['em', 'bkEm'], ['mq', 'bkMq'],
  ['logic', 'bkLogic'], ['devs', 'bkDevs'], ['misc', 'bkMisc']
];

function bkQuery() {
  var q = [];
  BK_FIELDS.forEach(function (f) {
    var el = $(f[1]);
    if (el && el.checked) q.push(f[0] + '=1');
  });
  return q.length ? '?' + q.join('&') : '';
}

function bkSave() {
  fetch('/api/backup' + bkQuery(), { cache: 'no-store' })
    .then(function (r) {
      if (!r.ok) throw new Error('HTTP ' + r.status);
      return r.text();
    })
    .then(function (txt) {
      try { JSON.parse(txt); } catch (e) { throw new Error('плата вернула не JSON'); }
      var d = new Date();
      var p2 = function (n) { return ('0' + n).slice(-2); };
      var name = 'tcalldash-backup-' + d.getFullYear() + p2(d.getMonth() + 1) + p2(d.getDate()) +
                 '-' + p2(d.getHours()) + p2(d.getMinutes()) + '.json';
      var blob = new Blob([txt], { type: 'application/json' });
      var a = document.createElement('a');
      a.href = URL.createObjectURL(blob);
      a.download = name;
      document.body.appendChild(a);
      a.click();
      setTimeout(function () { URL.revokeObjectURL(a.href); if (a.parentNode) a.parentNode.removeChild(a); }, 1000);
      toast('Резервное копирование', 'Файл сохранён: ' + name, 'ok');
    })
    .catch(function (e) { toast('Не сохранено', e.message, 'bad'); });
}

function bkRestore() {
  var inp = $('bkFile');
  var f = inp && inp.files && inp.files[0];
  if (!f) return;
  var rd = new FileReader();
  rd.onload = function () {
    var txt = String(rd.result || '');
    var obj;
    try { obj = JSON.parse(txt); } catch (e) { toast('Не восстановлено', 'Не JSON: ' + e.message, 'bad'); return; }
    if (!obj || obj.app !== 'tcalldash') {
      toast('Не восстановлено', 'Это не файл резервной копии tcalldash', 'bad');
      return;
    }
    if (!bkQuery()) {
      toast('Не восстановлено', 'Не выбран ни один параметр для восстановления', 'warn');
      return;
    }
    if (!confirm('Развернуть отмеченные разделы из файла? Текущие значения этих разделов на плате будут заменены; неотмеченные разделы останутся как есть.')) return;
    fetch('/api/backup' + bkQuery(), {
      method: 'POST', cache: 'no-store',
      headers: { 'Content-Type': 'application/json', 'Accept': 'application/json' },
      body: JSON.stringify(obj)
    }).then(function (r) {
      return r.json().catch(function () { return {}; }).then(function (b) {
        if (!r.ok || b.ok === false) {
          throw new Error(b.error || ('ошибок: ' + (b.errors === undefined ? '?' : b.errors)));
        }
        toast('Резервное копирование', 'Отмеченные разделы восстановлены, страница перезагружается', 'ok');
        setTimeout(function () { location.reload(); }, 1500);
      });
    }).catch(function (e) { toast('Не восстановлено', e.message, 'bad'); });
  };
  rd.readAsText(f);
  inp.value = '';
}

var bkBound = false;
function bindBackup() {
  if (bkBound || !$('bkSave')) return;
  bkBound = true;
  $('bkSave').addEventListener('click', bkSave);
  $('bkLoadBtn').addEventListener('click', function () { if ($('bkFile')) $('bkFile').click(); });
  if ($('bkFile')) $('bkFile').addEventListener('change', bkRestore);
  if ($('otaBtn')) $('otaBtn').addEventListener('click', function () { if ($('otaFile')) $('otaFile').click(); });
  if ($('otaFile')) $('otaFile').addEventListener('change', otaUpload);
  if ($('otaStart')) $('otaStart').addEventListener('click', otaBegin);
  if ($('otaCancel')) $('otaCancel').addEventListener('click', otaCancelClick);
  if ($('otaModal')) $('otaModal').addEventListener('click', function (e) {
    if (e.target === this) otaCloseModal();
  });
  document.addEventListener('keydown', function (e) {
    if (e.key === 'Escape' && $('otaModal') && $('otaModal').classList.contains('open')) otaCancelClick();
  });
}

/* --- Обновление прошивки по воздуху (OTA) --------------------------------
 * Файл .bin отправляется на POST /api/ota телом (application/octet-stream).
 * Сервер пишет его в резервный OTA-раздел, проверяет образ и перезагружается.
 * При ошибке (не тот файл, обрыв) старая прошивка остаётся рабочей. */
var OTAUI = {
  phase: 'idle', file: null, xhr: null, rebootTimer: null, pollTimer: null,
  uptimeBefore: 0, startedAt: 0, lastLoaded: 0, lastTs: 0, lastPct: -1, aborted: false
};

function otaKB(n) { return Math.round(Number(n) / 1024) + ' КБ'; }

function otaSetBar(pct, busy) {
  var v = Math.max(0, Math.min(100, Math.round(Number(pct) || 0)));
  $('otaBar').style.width = v + '%';
  $('otaPercent').textContent = v + '%';
  $('otaProgress').setAttribute('aria-valuenow', String(v));
  $('otaProgress').classList.toggle('busy', !!busy);
}

function otaShow(status, hint, pct, busy, spin) {
  $('otaStatus').textContent = status;
  if (hint !== undefined) $('otaHint').textContent = hint;
  if (pct !== undefined) otaSetBar(pct, busy);
  $('otaSpin').classList.toggle('hidden', !spin);
}

function otaCloseModal() {
  if (!OTAUI || OTAUI.phase === 'uploading' || OTAUI.phase === 'finalizing' ||
      OTAUI.phase === 'rebooting' || OTAUI.phase === 'done') return;
  $('otaModal').classList.remove('open');
  OTAUI.phase = 'idle';
}

function otaFail(msg) {
  if (OTAUI.rebootTimer) { clearTimeout(OTAUI.rebootTimer); OTAUI.rebootTimer = null; }
  if (OTAUI.pollTimer) { clearTimeout(OTAUI.pollTimer); OTAUI.pollTimer = null; }
  OTAUI.phase = 'error';
  S.otaBusy = false;
  $('otaSpin').classList.add('hidden');
  $('otaProgress').classList.remove('busy');
  $('otaStatus').textContent = 'Обновление не завершено';
  $('otaHint').textContent = 'Плата не перешла на новый образ. Если она перезагрузилась — обновите страницу вручную; при необходимости повторите попытку.';
  $('otaError').textContent = msg;
  $('otaError').classList.remove('hidden');
  $('otaStart').classList.remove('hidden');
  $('otaStart').textContent = 'Повторить';
  $('otaStart').disabled = !OTAUI || !OTAUI.file;
  $('otaCancel').textContent = 'Закрыть';
  $('otaCancel').disabled = false;
}

function otaWaitReboot() {
  var started = Date.now();
  function schedule() {
    if (OTAUI.rebootTimer) clearTimeout(OTAUI.rebootTimer);
    OTAUI.rebootTimer = setTimeout(probe, 1500);
  }
  function probe() {
    if (OTAUI.phase !== 'rebooting') return;
    var ctrl = null;
    var timer = null;
    if (typeof AbortController !== 'undefined') {
      ctrl = new AbortController();
      timer = setTimeout(function () { ctrl.abort(); }, 2500);
    }
    fetch('/api/status?ota=' + Date.now(), { cache: 'no-store', signal: ctrl ? ctrl.signal : undefined })
      .then(function (r) { if (!r.ok) throw new Error('HTTP ' + r.status); return r.json(); })
      .then(function (st) {
        if (timer) clearTimeout(timer);
        if (OTAUI.phase !== 'rebooting') return;
        var up = Number(st.uptime) || 0;
        if (OTAUI.uptimeBefore < 3 || up < OTAUI.uptimeBefore - 2 || up < 50) {
          OTAUI.phase = 'done';
          otaShow('Обновление завершено', 'Плата перезапустилась. Открываем страницу заново…', 100, false, false);
          $('otaDone').classList.remove('hidden');
          $('otaDone').textContent = 'Плата перезапустилась успешно. Интерфейс обновится автоматически…';
          $('otaBytes').textContent = 'Готово';
          $('otaSpeed').textContent = '';
          $('otaStart').classList.add('hidden');
          $('otaCancel').classList.add('hidden');
          OTAUI.pollTimer = setTimeout(function () { location.reload(); }, 1200);
          return;
        }
        otaShow('Плата перезагружается…', 'Ожидаем перезапуск. Не выключайте питание.', 100, false, true);
        schedule();
      })
      .catch(function () {
        if (timer) clearTimeout(timer);
        if (OTAUI.phase !== 'rebooting') return;
        if (Date.now() - started > 90000) {
          otaFail('Плата не ответила за 90 с. Проверьте питание и обновите страницу вручную.');
        } else {
          otaShow('Ждём перезапуск платы…', 'Связь временно отсутствует — это нормально во время перезагрузки.', 100, false, true);
          schedule();
        }
      });
  }
  probe();
}

function otaBegin() {
  if (!OTAUI || !OTAUI.file) return;
  if (OTAUI.xhr && (OTAUI.phase === 'uploading' || OTAUI.phase === 'finalizing')) return;
  var f = OTAUI.file;
  OTAUI.phase = 'uploading';
  OTAUI.aborted = false;
  S.otaBusy = true;
  $('otaError').classList.add('hidden');
  $('otaDone').classList.add('hidden');
  $('otaStart').classList.add('hidden');
  $('otaCancel').classList.remove('hidden');
  $('otaCancel').textContent = 'Прервать загрузку';
  $('otaCancel').disabled = false;
  $('otaBytes').textContent = '0 из ' + otaKB(f.size);
  $('otaSpeed').textContent = '';
  OTAUI.uptimeBefore = (S.status && Number(S.status.uptime)) || 0;
  OTAUI.startedAt = Date.now();
  OTAUI.lastLoaded = 0;
  OTAUI.lastTs = OTAUI.startedAt;
  OTAUI.lastPct = -1;
  otaShow('Передача файла…', 'Идёт передача по Wi‑Fi. Не выключайте питание и не закрывайте окно.', 0, false, true);

  var xhr = new XMLHttpRequest();
  OTAUI.xhr = xhr;
  xhr.open('POST', '/api/ota');
  xhr.setRequestHeader('Content-Type', 'application/octet-stream');
  xhr.upload.onprogress = function (ev) {
    if (!ev.lengthComputable || !ev.total) return;
    var now = Date.now();
    var pct = Math.min(99, Math.floor(ev.loaded * 100 / ev.total));
    if (pct === OTAUI.lastPct && now - OTAUI.lastTs < 120) return;
    OTAUI.lastPct = pct;
    OTAUI.lastTs = now;
    otaSetBar(pct, false);
    $('otaBytes').textContent = otaKB(ev.loaded) + ' из ' + otaKB(ev.total);
    var sec = (now - OTAUI.startedAt) / 1000;
    if (sec > 0.4) $('otaSpeed').textContent = '≈ ' + otaKB(ev.loaded / sec) + '/с';
  };
  xhr.upload.onload = function () {
    if (OTAUI.phase !== 'uploading') return;
    OTAUI.phase = 'finalizing';
    $('otaCancel').disabled = true;
    $('otaCancel').textContent = 'Запись…';
    otaShow('Все байты переданы. Плата пишет flash и проверяет образ…',
            'Обычно это занимает несколько десятков секунд. Не выключайте питание.', 99, true, true);
  };
  xhr.onload = function () {
    var ok = false;
    var body = null;
    try { body = JSON.parse(xhr.responseText); ok = xhr.status === 200 && body && body.ok === true; } catch (e) {}
    if (ok) {
      OTAUI.phase = 'rebooting';
      OTAUI.doneTimer = null;
      $('otaCancel').classList.add('hidden');
      $('otaStart').classList.add('hidden');
      $('otaDone').classList.remove('hidden');
      $('otaDone').textContent = 'Прошивка записана. Плата перезагружается…';
      otaShow('Прошивка записана', 'Плата перезагружается. Ждём восстановления связи…', 100, false, true);
      $('otaSpeed').textContent = '';
      otaWaitReboot();
    } else {
      var msg = xhr.responseText || ('HTTP ' + xhr.status);
      try { var j = JSON.parse(msg); msg = j.error || msg; } catch (e) {}
      otaFail('Плата отклонила обновление: ' + msg);
    }
  };
  xhr.onerror = function () {
    if (OTAUI.phase === 'error') return;
    otaFail('Связь с платой прервалась во время обновления. Возможно, плата перезагрузилась из‑за ошибки прошивки — после восстановления связи обновите страницу.');
  };
  xhr.onabort = function () {
    if (OTAUI.phase === 'error') return;
    otaFail('Загрузка прервана. Плата остаётся на текущей прошивке, если образ не успел записаться полностью.');
  };
  try { xhr.send(f); } catch (e) { otaFail('Не удалось начать загрузку: ' + e.message); }
}

function otaCancelClick() {
  if (OTAUI && OTAUI.phase === 'uploading') {
    if (!confirm('Прервать загрузку прошивки? Плата останется на текущей прошивке, если образ не успел записаться.')) return;
    OTAUI.aborted = true;
    try { OTAUI.xhr.abort(); } catch (e) {}
    return;
  }
  if (OTAUI && (OTAUI.phase === 'finalizing' || OTAUI.phase === 'finalizing' ||
      OTAUI.phase === 'rebooting' || OTAUI.phase === 'done')) return;
  otaCloseModal();
}

function otaUpload() {
  var inp = $('otaFile');
  var f = inp && inp.files && inp.files[0];
  if (!f) return;
  if (!/\.bin$/i.test(f.name)) {
    toast('Обновление прошивки', 'Нужен .bin-файл прошивки (' + f.name + ')', 'warn');
    if (inp) inp.value = '';
    return;
  }
  OTAUI.file = f;
  OTAUI.phase = 'ready';
  OTAUI.xhr = null;
  OTAUI.uptimeBefore = (S.status && Number(S.status.uptime)) || 0;
  $('otaFileMeta').textContent = f.name + ' · ' + otaKB(f.size);
  $('otaError').classList.add('hidden');
  $('otaError').textContent = '';
  $('otaDone').classList.add('hidden');
  $('otaDone').textContent = '';
  $('otaStart').classList.remove('hidden');
  $('otaStart').textContent = 'Прошить';
  $('otaStart').disabled = false;
  $('otaCancel').classList.remove('hidden');
  $('otaCancel').textContent = 'Отмена';
  $('otaCancel').disabled = false;
  $('otaBytes').textContent = '0 из ' + otaKB(f.size);
  $('otaSpeed').textContent = '';
  otaShow('Файл выбран', 'Файл выбран. Нажмите «Прошить»: плата запишет образ в резервный раздел и перезагрузится. Не выключайте питание.', 0, false, false);
  $('otaModal').classList.add('open');
  if (inp) inp.value = '';
}

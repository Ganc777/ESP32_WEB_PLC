/* tcalldash — «Система»: карточка «Резервное копирование».
 *
 * Чекбоксы (одни и те же в обе стороны):
 *   bkSec   — Пароли, ID и ключи
 *   bkIp    — IP адрес (настройки подключения)
 *   bkWifi  — Сеть WiFi
 *   bkTg    — Телеграм
 *   bkEm    — Почта
 *   bkMq    — MQTT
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
}

/* --- Обновление прошивки по воздуху (OTA) --------------------------------
 * Файл .bin отправляется на POST /api/ota телом (application/octet-stream).
 * Сервер пишет его в резервный OTA-раздел, проверяет образ и перезагружается.
 * При ошибке (не тот файл, обрыв) старая прошивка остаётся рабочей. */
function otaUpload() {
  var inp = $('otaFile');
  var f = inp && inp.files && inp.files[0];
  if (!f) return;
  if (!/\.bin$/i.test(f.name)) {
    toast('Обновление прошивки', 'Нужен .bin-файл прошивки (' + f.name + ')', 'warn');
    if (inp) inp.value = '';
    return;
  }
  if (!confirm('Обновить прошивку файлом «' + f.name + '» (' + Math.round(f.size / 1024) + ' КБ)? Плата перезагрузится. Не выключайте питание.')) {
    if (inp) inp.value = '';
    return;
  }
  var xhr = new XMLHttpRequest();
  xhr.open('POST', '/api/ota');
  xhr.setRequestHeader('Content-Type', 'application/octet-stream');
  xhr.upload.onprogress = function (ev) {
    if (ev.lengthComputable) {
      toast('Обновление прошивки', 'Загрузка: ' + Math.round(ev.loaded * 100 / ev.total) + '%', 'ok');
    }
  };
  xhr.onload = function () {
    var ok = false;
    try { ok = JSON.parse(xhr.responseText).ok === true; } catch (e) {}
    if (xhr.status === 200 && ok) {
      toast('Обновление прошивки', 'Прошивка загружена, плата перезагружается...', 'ok');
      setTimeout(function () { location.reload(); }, 6000);
    } else {
      var msg = xhr.responseText || ('HTTP ' + xhr.status);
      try { msg = JSON.parse(msg).error || msg; } catch (e) {}
      toast('Обновление не удалось', msg, 'bad');
    }
  };
  xhr.onerror = function () { toast('Обновление не удалось', 'ошибка сети', 'bad'); };
  xhr.send(f);
  if (inp) inp.value = '';
}

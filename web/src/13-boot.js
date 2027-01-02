/* sysdash — привязка обработчиков и последовательность загрузки. */
'use strict';

function bindUI() {
  document.querySelectorAll('.nav-item').forEach(function (item) {
    item.addEventListener('click', function () { setView(this.getAttribute('data-view')); });
  });

  if ($('addDevice')) $('addDevice').addEventListener('click', openAddDialog);
  if ($('modalClose')) $('modalClose').addEventListener('click', closeDialog);
  if ($('pickRefresh')) {
    $('pickRefresh').addEventListener('click', function () {
      var b = this;
      b.disabled = true;
      api('/api/bt/scan', { hold: 1 })
        .then(function () { return loadCandidates(true); })
        .catch(function () {})
        .then(function () { b.disabled = false; });
    });
  }
  if ($('mCancel')) $('mCancel').addEventListener('click', closeDialog);
  if ($('mSave')) $('mSave').addEventListener('click', saveDevice);
  if ($('mDelete')) $('mDelete').addEventListener('click', function () {
    if (S.dialog.addr) deleteDevice(S.dialog.addr);
  });
  /* Журнал событий одинаков на «Системе» и «Пултах» — кнопки во всех карточках. */
  var evClear = document.querySelectorAll('.event-clear');
  for (var ec = 0; ec < evClear.length; ec++) evClear[ec].addEventListener('click', clearEvents);
  var evDown = document.querySelectorAll('.event-download');
  for (var ed = 0; ed < evDown.length; ed++) evDown[ed].addEventListener('click', downloadEvents);
  if ($('learnOpen')) $('learnOpen').addEventListener('click', function () { learnCommand('mOpen', 'learnHintOpen'); });
  if ($('learnClose')) $('learnClose').addEventListener('click', function () { learnCommand('mClose', 'learnHintClose'); });
  if ($('learnStop')) $('learnStop').addEventListener('click', function () { learnCommand('mStop', 'learnHintStop'); });
  ['C1', 'C2', 'C3', 'C4'].forEach(function (k) {
    var btn = $('learn' + k);
    if (btn) btn.addEventListener('click', function () { learnCommand('m' + k, 'learnHint' + k); });
    var name = $('m' + k + 'Name');
    if (name) name.addEventListener('input', renderBtActionNames);
  });
  document.querySelectorAll('.clear-code').forEach(function (btn) {
    btn.addEventListener('click', function () {
      clearLearnedCode(this.getAttribute('data-field'), this.getAttribute('data-hint'));
    });
  });
  ALL_BUTTON_FIELDS.forEach(function (id) {
    if ($(id)) $(id).addEventListener('input', updateSaveState);
  });

  if ($('modal')) {
    $('modal').addEventListener('click', function (e) { if (e.target === $('modal')) closeDialog(); });
  }
  document.addEventListener('keydown', function (e) {
    if (e.key === 'Escape' && $('modal') && $('modal').classList.contains('open')) closeDialog();
  });

  if ($('setDhcp')) $('setDhcp').addEventListener('change', syncDhcpState);
  if ($('saveWifi')) $('saveWifi').addEventListener('click', saveWifi);
  if ($('resetWifi')) $('resetWifi').addEventListener('click', loadSettings);
  if ($('saveNtp')) $('saveNtp').addEventListener('click', saveNtp);
  if ($('syncNow')) $('syncNow').addEventListener('click', syncNow);
  if ($('timeSetManual')) $('timeSetManual').addEventListener('click', setTimeManual);
  if ($('factoryReset')) $('factoryReset').addEventListener('click', factoryReset);
  if ($('chipPower')) {
    $('chipPower').addEventListener('click', function () {
      if (!window.confirm('Выключить плату целиком?\n\nПитание платы будет снято. Включить обратно — кнопкой на плате (как обычно).')) {
        return;
      }
      api('/api/power/off').then(function () {
        toast('Питание платы', 'Плата выключается', 'warn');
      }).catch(function () {
        toast('Питание платы', 'Плата выключается — связь пропадёт', 'warn');
      });
    });
  }

  if ($('doReboot')) $('doReboot').addEventListener('click', doReboot);

  /* Показать/скрыть пароль (глаз). data-target — один id или список через
   * запятую (в карточках уведомлений глаз раскрывает все скрытые поля). */
  document.querySelectorAll('.pw-eye').forEach(function (b) {
    b.addEventListener('click', function () {
      var ids = (b.dataset.target || '').split(',');
      ids.forEach(function (id) {
        var t = document.getElementById(id.trim());
        if (t) t.type = (t.type === 'password') ? 'text' : 'password';
      });
      /* Кнопка-глаз подсвечена (как нажатая), пока поля открыты. */
      var shown = false;
      ids.forEach(function (id) {
        var t = document.getElementById(id.trim());
        if (t && t.type === 'text') shown = true;
      });
      b.classList.toggle('on', shown);
      b.setAttribute('aria-pressed', shown ? 'true' : 'false');
    });
  });

  /* Тема: светлая / тёмная / по системе. */
  function applyTheme(t) {
    if (t === 'dark' || t === 'light') {
      document.documentElement.setAttribute('data-theme', t);
    } else {
      document.documentElement.removeAttribute('data-theme');
    }
  }
  if ($('setTheme')) {
    var savedTheme = null;
    try { savedTheme = localStorage.getItem('tcalldash-theme'); } catch (e) {}
    if (savedTheme) $('setTheme').value = savedTheme;
    applyTheme(savedTheme || 'system');
    $('setTheme').addEventListener('change', function () {
      applyTheme(this.value);
      try { localStorage.setItem('tcalldash-theme', this.value); } catch (e) {}
    });
  }

  /* Сворачивание левого меню (по умолчанию — иконки, как в Keenetic). */
  if ($('navToggle')) {
    var collapsed = true;
    try { collapsed = localStorage.getItem('tcalldash-nav') !== '0'; } catch (e) {}
    function setNavCollapsed(c) {
      document.querySelector('.sidebar').classList.toggle('collapsed', c);
      var lbl = $('navToggleLabel');
      if (lbl) lbl.textContent = c ? 'Показать меню' : 'Скрыть меню';
    }
    setNavCollapsed(collapsed);
    $('navToggle').addEventListener('click', function () {
      var c = !document.querySelector('.sidebar').classList.contains('collapsed');
      setNavCollapsed(c);
      try { localStorage.setItem('tcalldash-nav', c ? '1' : '0'); } catch (e) {}
    });
  }

  /* часы тикают раз в секунду между опросами */
  setInterval(function () {
    if (!S.status) return;
    var clock = localClock(S.status);
    var chip = $('clock');
    if (chip) {
      chip.textContent = clock ? clock.hms : '--:--:--';
      /* Зелёный, когда у платы есть корректное время NTP, оранжевый, когда нет:
       * та же цветовая логика, что и в таблице событий. */
      var valid = !!(S.status.time && S.status.time.valid);
      chip.className = 'chip mono ' + (valid ? 'ok' : 'warn');
    }
    if (clock && $('kpiTime')) $('kpiTime').textContent = clock.hms;
    if (clock && $('timeLocal')) $('timeLocal').textContent = clock.hms;
  }, 1000);
}

function boot() {
  bindUI();
  if (typeof journalLoadPending === 'function') {
    journalLoadPending();
    flushJournalQueue();
  }
  window.addEventListener('online', function () {
    if (typeof flushJournalQueue === 'function') flushJournalQueue();
  });
  if (typeof bindBackup === 'function') bindBackup();
  initModalDrag();
  var hash = (location.hash || '').replace('#', '');
  if (hash === 'add') {
    /* Глубокая ссылка для поддержки и скриншотов: открывает диалог «Добавить устройство». */
    setView('bluetooth');
    setTimeout(openAddDialog, 300);
  } else if (hash === 'bt' || hash === 'bluetooth') {
    setView('bluetooth');
  } else if (VIEWS.indexOf(hash) >= 0) {
    /* #sim / #gpio / #logic — после перезагрузки/открытия ссылки остаёмся на
     * своей странице (раньше сбрасывало на «Систему»). */
    setView(hash);
  } else {
    setView('system');   /* также загружает карточки настроек на странице «Система» */
  }

  /* Журнал нужен и на «Системе», а не только после входа на «Пульты». */
  if (typeof loadEvents === 'function') {
    S.eventsLoaded = true;
    loadEvents();
  }
  pollAll();
  setInterval(pollStatus, UI_LIVE_PERIOD_MS);
  setInterval(watchConnection, 500);
  /* Wi-Fi-карточка нужна только на «Системе»; на других вкладках
   * pollWifi() сразу выходит. Интервал 12 с вместо 8 с — за ночь это
   * заметно меньше запросов, а при входе на «Систему» данные обновляются
   * сразу через setView(). */
  setInterval(pollWifi, 12000);
  setInterval(pollDevices, 5000);
  /* Не отправляем все секундные запросы одним залпом: сначала status,
   * небольшой brief модема — со сдвигом 400 мс. Это снижает пик занятых
   * сокетов/буферов Wi-Fi, не меняя период обновления 1 с. */
  setTimeout(function () {
    pollSimChip();
    setInterval(pollSimChip, UI_LIVE_PERIOD_MS);
  }, 400);
  /* Скрытая вкладка не опрашивает плату; при возврате сразу обновляем экран и
   * не даём watchConnection пометить плату отключённой из-за старой метки. */
  document.addEventListener('visibilitychange', function () {
    if (!document.hidden) {
      S.lastPoll = Date.now();
      S.lastPollAttempt = S.lastPoll;
      pollStatus();
      pollWifi();
      pollDevices();
      pollTime();
      pollSimChip();
    }
  });
  /* Если пропал сам Wi‑Fi ПК (роутер выключил радио), браузер узнаёт об этом
   * раньше HTTP-таймаута. Сразу показываем «нет связи с платой»; после
   * возврата сети обычный опрос быстро вернёт зелёный статус. */
  window.addEventListener('offline', function () {
    if (S.status) setConnection(false);
  });
  window.addEventListener('online', function () {
    S.lastPoll = Date.now();
    S.lastPollAttempt = S.lastPoll;
  });
}

/* Перетаскивание диалога за заголовок. Работает мышью и пальцем;
 * панель удерживается внутри области просмотра, чтобы её нельзя было выбросить за экран. */
function initModalDrag() {
  var panel = document.querySelector('#modal .modal');
  var handle = panel && panel.querySelector('header');
  if (!panel || !handle) return;

  var active = false;
  var pointerId = null;
  var startX = 0, startY = 0;
  var baseLeft = 0, baseTop = 0, baseW = 0, baseH = 0;

  handle.addEventListener('pointerdown', function (e) {
    if (e.target.closest('button')) return;   /* не перехватываем кнопку закрытия */
    var r = panel.getBoundingClientRect();
    active = true;
    pointerId = e.pointerId;
    startX = e.clientX;
    startY = e.clientY;
    baseLeft = r.left;
    baseTop = r.top;
    baseW = r.width;
    baseH = r.height;
    panel.classList.add('dragging');
    try { handle.setPointerCapture(pointerId); } catch (err) {}
    e.preventDefault();
  });

  handle.addEventListener('pointermove', function (e) {
    if (!active || e.pointerId !== pointerId) return;
    var vw = window.innerWidth, vh = window.innerHeight;
    var maxX = Math.max(8, vw - baseW - 8);
    var maxY = Math.max(8, vh - Math.min(baseH, vh) - 8);
    var nx = Math.min(Math.max(8, baseLeft + (e.clientX - startX)), maxX);
    var ny = Math.min(Math.max(8, baseTop + (e.clientY - startY)), maxY);
    panel.style.transform = 'translate(' + (nx - baseLeft) + 'px,' + (ny - baseTop) + 'px)';
  });

  function stop(e) {
    if (!active) return;
    active = false;
    pointerId = null;
    panel.classList.remove('dragging');
    try { handle.releasePointerCapture(e.pointerId); } catch (err) {}
  }
  handle.addEventListener('pointerup', stop);
  handle.addEventListener('pointercancel', stop);

  /* После поворота телефона или изменения размера окна панель могла бы оказаться за пределами экрана. */
  window.addEventListener('resize', function () { panel.style.transform = ''; });
  window.addEventListener('hashchange', function () { panel.style.transform = ''; });
}

document.addEventListener('DOMContentLoaded', boot);

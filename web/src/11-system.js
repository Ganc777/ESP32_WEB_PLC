/* sysdash — страница «Система»: плитки KPI, карточка часов, графики, карточки оборудования. */
'use strict';

function syncMinLabel(min) {
  if (min >= 1440) return 'раз в сутки';
  if (min === 60) return 'каждый час';
  if (min > 60) return 'каждые ' + (min / 60) + ' часа';
  return 'каждые ' + min + ' минут';
}

function setBar(barId, value, warnAt, badAt) {
  var bar = $(barId);
  if (!bar) return;
  var span = bar.firstElementChild;
  span.style.width = clamp(value, 0, 100) + '%';
  bar.classList.toggle('warn', value >= warnAt && value < badAt);
  bar.classList.toggle('bad', value >= badAt);
}

function setMini(barId, value) {
  var el = $(barId);
  if (el) el.style.width = clamp(value, 0, 100) + '%';
}

/* Локальные часы по времени SNTP платы; ход часов отсчитывает браузер. */
function localClock(st) {
  if (!st.time || !st.time.valid) return null;
  var secs = st.time.hms + Math.floor((Date.now() - S.lastPoll) / 1000);
  var day = st.time.year * 10000 + st.time.month * 100 + st.time.day;
  if (secs >= 86400) {
    secs -= 86400;
    day = nextDay(st.time.year, st.time.month, st.time.day);
  }
  return {
    hms: fmtHms(secs),
    date: String(Math.floor(day / 10000)) + '-' + pad2(Math.floor(day / 100) % 100) + '-' + pad2(day % 100)
  };
}

function nextDay(y, m, d) {
  var t = new Date(Date.UTC(y, m - 1, d));
  t.setUTCDate(t.getUTCDate() + 1);
  return t.getUTCFullYear() * 10000 + (t.getUTCMonth() + 1) * 100 + t.getUTCDate();
}

function renderTimeCard(st) {
  var t = st.time || {};
  var clock = localClock(st);
  var status = $('timeStatus');
  /* «Ручной ввод» (source 3): часы идут, но время не синхронизировано, поэтому
   * плашка не должна говорить «синхронизировано». */
  var manual = (t.source === 3);
  if (t.valid && clock) {
    $('kpiTime').textContent = clock.hms;
    $('kpiTimeHint').innerHTML = '<b>' + fmtTz(t.tz) + '</b> · ' + clock.date;
    if (manual) {
      status.className = 'pill warn';
      status.textContent = 'не синхронизировано';
    } else if (t.stale) {
      status.className = 'pill warn';
      status.textContent = 'устарело (>72 ч)';
    } else {
      status.className = 'pill ok';
      status.textContent = 'синхронизировано';
    }
    $('timeLocal').textContent = clock.hms;   /* у часового пояса своё отдельное поле */
  } else {
    $('kpiTime').textContent = '—';
    $('kpiTimeHint').textContent = fmtTz(t.tz || 0) + ' · ожидание NTP';
    status.className = 'pill warn';
    status.textContent = 'не синхронизировано';
    $('timeLocal').textContent = '—';
  }
  /* Один и тот же «источник последней синхронизации» в обеих карточках. */
  var srcTxt = t.source === 1 ? 'NTP'
             : t.source === 3 ? 'Ручной ввод'
             : '—';
  var srcCls = 'v' + (t.source === 1 ? ' ok' : '');
  ['lastSyncSource', 'timeLastSource'].forEach(function (id) {
    var el = $(id);
    if (el) { el.textContent = srcTxt; el.className = srcCls; }
  });
  var srvEl = $('setNtpServer');
  if (srvEl && document.activeElement !== srvEl && t.server && srvEl.value !== t.server) {
    srvEl.value = t.server;
  }
  var up = st.uptime + Math.floor((Date.now() - S.lastPoll) / 1000);
  $('timeLast').textContent = t.lastSync ? fmtUptime(Math.max(0, up - t.lastSync)) + ' назад' : 'ещё не было';
  var ntpOn = (S.settings && S.settings.ntp) ? S.settings.ntp.enabled : true;
  var syncMin = (S.settings && S.settings.ntp) ? (S.settings.ntp.syncMin || 60) : 60;
  $('timeNext').textContent = t.nextSync ? 'через ' + fmtUptime(Math.max(0, t.nextSync - up))
                                           : (ntpOn ? syncMinLabel(syncMin) : '—');
  $('timeTz').textContent = fmtTz(t.tz || 0);
  $('timeServer').textContent = (S.timeInfo && S.timeInfo.server) ? S.timeInfo.server :
    ((S.settings && S.settings.ntp) ? S.settings.ntp.server : '—');
}

function renderSystem(st) {
  var up = st.uptime + Math.floor((Date.now() - S.lastPoll) / 1000);
  renderEventLists();
  S.primaryNet = (st.net && st.net.primary) || 'none';

  $('kpiCpu').innerHTML = st.cpu.load.toFixed(0) + '<small> %</small>';
  setBar('kpiCpuBar', st.cpu.load, 65, 85);
  $('kpiCpuHint').innerHTML = st.cpu.cores + ' ядра · ' + st.cpu.mhz + ' МГц';

  var ramTotal = st.mem.inner.total, ramFree = st.mem.inner.free;
  var ramUsedPct = pct(ramTotal - ramFree, ramTotal);
  $('kpiRam').innerHTML = fmtKB(ramFree) + '<small> своб.</small>';
  setBar('kpiRamBar', ramUsedPct, 70, 88);
  $('kpiRamHint').innerHTML = '<b>' + ramUsedPct.toFixed(0) + '%</b> из ' + fmtKB(ramTotal);

  var psramPct = pct(st.mem.psram.total - st.mem.psram.free, st.mem.psram.total);
  if (st.mem.psram.total > 0) {
    $('kpiPsram').innerHTML = fmtMB(st.mem.psram.free, 2) + '<small> своб.</small>';
    /* «PSRAM всего» — это доступная куча (heap) (ESP32 адресует не более 4 МБ PSRAM,
     * часть занята статикой). Физический объём чипа показываем рядом. */
    $('kpiPsramHint').innerHTML = 'из <b>' + fmtMB(st.mem.psram.total, 2) + '</b> heap' +
      (st.mem.psram.chip ? ' · чип <b>' + fmtMB(st.mem.psram.chip, 0) + '</b>' : '');
  } else {
    $('kpiPsram').textContent = '—';
    $('kpiPsramHint').textContent = 'PSRAM не обнаружена';
  }
  setBar('kpiPsramBar', psramPct, 70, 90);

  if (st.temp.valid) {
    $('kpiTemp').innerHTML = st.temp.cpu.toFixed(1) + '<small> °C</small>';
    setBar('kpiTempBar', clamp((st.temp.cpu - 20) / 60 * 100, 0, 100), 60, 85);
    $('kpiTempHint').textContent = 'встроенный датчик';
  } else {
    $('kpiTemp').textContent = '—';
    setBar('kpiTempBar', 0, 101, 102);
    $('kpiTempHint').textContent = 'датчик недоступен';
  }

  $('kpiUptime').textContent = fmtUptime(up);
  $('kpiUptimeHint').innerHTML = 'загрузок: <b>' + st.boots + '</b> · ' + (RESET_NAMES[st.reset] || '—');

  renderTimeCard(st);

  $('cpuMhz').textContent = st.cpu.mhz + ' МГц';
  $('cpuCores').textContent = String(st.cpu.cores);
  $('cpu0').textContent = st.cpu.core[0].toFixed(0) + '%';
  setMini('cpu0Bar', st.cpu.core[0]);
  $('cpu1').textContent = st.cpu.cores > 1 ? st.cpu.core[1].toFixed(0) + '%' : '—';
  setMini('cpu1Bar', st.cpu.cores > 1 ? st.cpu.core[1] : 0);
  $('cpuTasks').textContent = st.tasks.total + ' (' + st.tasks.running + ' активных)';
  /* Температура находится в карточке CPU: на этой плате нет монитора питания,
   * поэтому отдельного раздела «Питание и температура» больше нет. */
  $('cpuTemp').textContent = st.temp.valid ? st.temp.cpu.toFixed(1) + ' °C' : '—';

  $('memTotal').textContent = fmtKB(st.mem.total);
  $('memFree').textContent = fmtKB(st.mem.free);
  $('memMin').textContent = fmtKB(st.mem.minFree);
  $('memLargest').textContent = fmtKB(st.mem.inner.largest);
  $('memFrag').textContent = st.mem.frag.toFixed(1) + ' %';
  $('memPsramTotal').textContent = st.mem.psram.total ? fmtMB(st.mem.psram.total, 2) : '—';
  $('memPsramFree').textContent = st.mem.psram.total ? fmtMB(st.mem.psram.free, 2) : '—';
  if ($('memPsramChip')) {
    $('memPsramChip').textContent = st.mem.psram.chip ? fmtMB(st.mem.psram.chip, 0) : '—';
  }

  $('btState').textContent = BT_STATE_NAMES[st.bt.state] || String(st.bt.state);
  var bs = S.btStatus || {};
  $('btName').textContent = bs.name || '—';
  $('btAddr').textContent = bs.addr || '—';
  $('btBonded').textContent = (bs.bonded !== undefined ? bs.bonded : 0) + ' устройств';
  $('btLinks').textContent = String(st.bt.links);
  $('btSubs').textContent = String(st.bt.subs);

  $('fwVer').textContent = st.flash.version;
  $('fwIdf').textContent = st.flash.idf;
  $('fwFlash').textContent = (st.flash.size / (1024 * 1024)).toFixed(0) + ' МБ';
  $('fwAsset').textContent = S.assetSize ? fmtBytes(S.assetSize) + ' gzip' : '—';
  $('fwReset').textContent = RESET_NAMES[st.reset] || String(st.reset);
  $('fwBoots').textContent = String(st.boots);

  /* Питание: делитель напряжения батареи T-Call, а не INA226. */
  var pw = st.power || {};
  var ip = st.ip5306 || {};
  /* У IP5306 нет бита «батарея присутствует»: без элемента вывод BAT находится
   * под напряжением подзаряда (~4.2 В), и 0x70.3/0x71.3/0x78 читаются
   * так же, как у полностью заряженного элемента. Поэтому мы всегда показываем
   * напряжение шины, а источник (USB или батарея) определяем только по битам заряда. */
  var pwOk = !!pw.valid && Number(pw.mv || 0) > 0;
  $('pwVolt').textContent = pwOk ? (Number(pw.mv) / 1000).toFixed(2) + ' В' : '—';
  $('pwPct').textContent = pwOk ? String(pw.pct) + ' %' : '—';
  /* IP5306: present = USB (заряд идёт ИЛИ завершён), chg = 0x70.3, full = 0x71.3. */
  var ipHex = (ip.ctl0 !== undefined && ip.ctl0 >= 0) ? ('0x' + ('0' + (ip.ctl0 & 255).toString(16).toUpperCase()).slice(-2)) : '—';
  $('pwIp').textContent = ip.present ? ipHex : 'нет';
  $('pwBoost').textContent = ip.boost === 1 ? 'включён' : (ip.boost === 0 ? 'ВЫКЛЮЧЕН' : '—');
  $('pwKeep').textContent = ip.keep === 1 ? 'включён' : (ip.keep === 0 ? 'ВЫКЛЮЧЕН' : '—');
  $('pwBoost').className = 'v' + (ip.boost === 1 ? ' ok' : (ip.boost === 0 ? ' bad' : ''));
  $('pwKeep').className = 'v' + (ip.keep === 1 ? ' ok' : (ip.keep === 0 ? ' bad' : ''));
  /* Источник: USB или батарея. */
  var srcEl = $('pwSrc');
  /* Источник: USB присутствует = заряд идёт (0x70.3) ИЛИ заряд завершён (0x71.3). Учтите: ip.present
   * означает «чип найден на I2C», а не «USB подключён», поэтому usb вычисляется из chg/full. */
  var usb = (ip.chg === 1 || ip.full === 1);
  srcEl.textContent = ip.present === 1 ? (usb ? 'USB (внешний)' : 'от АКБ') : '—';
  srcEl.className = 'v' + (usb ? ' ok' : '');
  /* Заряд: идёт / завершён / отсутствует. */
  var chgEl = $('pwCharge');
  if (ip.chg === 1) {
    chgEl.textContent = 'идёт заряд';
    chgEl.className = 'v ok';
  } else if (ip.full === 1) {
    chgEl.textContent = 'заряд завершён';
    chgEl.className = 'v';
  } else if (!usb) {
    chgEl.textContent = 'нет (от АКБ)';
    chgEl.className = 'v';
  } else {
    chgEl.textContent = '—';
    chgEl.className = 'v';
  }
  /* Здесь плохой случай — низкий заряд, поэтому пороги KPI-функции setBar()
   * (высокое значение = плохо) не подходят: ширину и цвета задаём явно. */
  var pwBar = $('pwBar');
  if (pwBar && pwBar.firstElementChild) {
    var pctValue = pwOk ? clamp(Number(pw.pct), 0, 100) : 0;
    pwBar.firstElementChild.style.width = pctValue + '%';
    pwBar.classList.toggle('warn', pwOk && pctValue < 40);
    pwBar.classList.toggle('bad', pwOk && pctValue < 20);
  }

  renderWifiChip({ connected: st.wifi.connected, ssid: st.wifi.ssid, rssi: st.wifi.rssi });
  applyInternetMarker();
}

function renderWifiChip(w) {
  var chip = $('chipWifi');
  var txt = $('chipWifiText');
  var dot = $('chipWifiDot');
  if (!chip || !txt) return;
  if (w.connected) {
    /* Полоски сигнала рядом с уровнем, точно как в таблице устройств BLE; значение
     * в дБм убрано из бара — достаточно уровня делениями (оно в подсказке). */
    var level = rssiLevel(w.rssi);
    txt.innerHTML = esc(w.ssid || 'Wi-Fi') + ' · ' +
      '<span class="signal" data-level="' + level + '"><i></i><i></i><i></i><i></i></span>';
    chip.title = 'Сеть Wi-Fi: ' + (w.ssid || '—') +
      ((w.rssi && w.rssi > -127) ? ' · ' + w.rssi + ' dBm' : '');
    chip.className = 'chip ' + (level >= 3 ? 'ok' : 'warn');
    if (dot) dot.className = 'dot ' + (level >= 3 ? 'ok' : 'warn');
    applyInternetMarker();
  } else {
    txt.textContent = 'Wi-Fi: ' + (WIFI_STATE_NAMES[w.state] || 'нет');
    chip.className = 'chip bad';
    if (dot) dot.className = 'dot bad';
    applyInternetMarker();
  }
}

function renderWifiCard(w) {
  if (!w || !w.ssid) return;
  $('wfSsid').textContent = w.ssid + (w.staticIp ? ' · статический' : ' · DHCP');
  $('wfIp').textContent = w.ip || '—';
  $('wfGw').textContent = w.gw || '—';
  $('wfBssid').textContent = w.bssid || '—';
  $('wfCh').textContent = String(w.channel || '—');
  $('wfMac').textContent = w.mac || '—';
  $('wfCounts').textContent = (w.connects || 0) + ' / ' + (w.disconnects || 0);
  /* Точка доступа: показываем SSID и IP, чтобы с телефона знали, куда заходить
   * (подключившись к TCALL-AP, открывать http://192.168.4.1, а не адрес STA). */
  var apRow = $('wfApRow');
  if (apRow) {
    if (w.apEnabled) {
      apRow.style.display = '';
      if ($('wfAp')) $('wfAp').textContent = (w.apSsid || 'TCALL-AP') + ' · ' + (w.apIp || '192.168.4.1');
    } else {
      apRow.style.display = 'none';
    }
  }
}

/* ---------- история и графики ---------- */
function pushSample(st) {
  S.history.push({
    t: Date.now(),
    cpu: st.cpu.load,
    ram: pct(st.mem.psram.total - st.mem.psram.free, st.mem.psram.total),
    heap: pct(st.mem.inner.total - st.mem.inner.free, st.mem.inner.total),
    rssi: st.wifi.connected ? st.wifi.rssi : null,
    temp: st.temp.valid ? st.temp.cpu : null
  });
  while (S.history.length > HISTORY_MAX) S.history.shift();
  if (S.view === 'system') drawCharts();
}

function setupCanvas(canvas) {
  var dpr = window.devicePixelRatio || 1;
  var rect = canvas.getBoundingClientRect();
  var w = Math.max(120, rect.width);
  var h = Math.max(80, rect.height || 168);
  if (canvas.width !== Math.round(w * dpr) || canvas.height !== Math.round(h * dpr)) {
    canvas.width = Math.round(w * dpr);
    canvas.height = Math.round(h * dpr);
  }
  var ctx = canvas.getContext('2d');
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  return { ctx: ctx, w: w, h: h };
}

function cssVar(name, fallback) {
  var v = getComputedStyle(document.documentElement).getPropertyValue(name);
  return (v && v.trim()) || fallback;
}

function drawGrid(ctx, w, h, pad, rows, cols) {
  ctx.strokeStyle = cssVar('--line', '#e2e7ee');
  ctx.lineWidth = 1;
  for (var r = 0; r <= rows; r++) {
    var y = pad.t + (h - pad.t - pad.b) * r / rows;
    ctx.beginPath();
    ctx.moveTo(pad.l, y + .5);
    ctx.lineTo(w - pad.r, y + .5);
    ctx.stroke();
  }
  for (var c = 0; c <= cols; c++) {
    var x = pad.l + (w - pad.l - pad.r) * c / cols;
    ctx.beginPath();
    ctx.moveTo(x + .5, pad.t);
    ctx.lineTo(x + .5, h - pad.b);
    ctx.stroke();
  }
}

function drawSeries(ctx, data, mapX, mapY, color, fill, w, h, pad) {
  if (!data.length) return;
  ctx.save();
  ctx.beginPath();
  var started = false;
  for (var i = 0; i < data.length; i++) {
    if (data[i].v === null || data[i].v === undefined) { started = false; continue; }
    var x = mapX(data[i].i);
    var y = mapY(data[i].v);
    if (!started) { ctx.moveTo(x, y); started = true; } else { ctx.lineTo(x, y); }
  }
  ctx.strokeStyle = color;
  ctx.lineWidth = 1.8;
  ctx.lineJoin = 'round';
  ctx.stroke();

  if (fill) {
    var lastX = null, firstX = null;
    ctx.beginPath();
    var open = false;
    for (var j = 0; j < data.length; j++) {
      if (data[j].v === null || data[j].v === undefined) continue;
      var xx = mapX(data[j].i), yy = mapY(data[j].v);
      if (!open) { ctx.moveTo(xx, yy); open = true; if (firstX === null) firstX = xx; }
      else ctx.lineTo(xx, yy);
      lastX = xx;
    }
    if (open && firstX !== null) {
      ctx.lineTo(lastX, h - pad.b);
      ctx.lineTo(firstX, h - pad.b);
      ctx.closePath();
      var g = ctx.createLinearGradient(0, pad.t, 0, h - pad.b);
      g.addColorStop(0, fill);
      g.addColorStop(1, 'transparent');
      ctx.fillStyle = g;
      ctx.fill();
    }
  }
  ctx.restore();
}

function drawCharts() {
  drawTempChart();
}

/* Температура и нагрузка CPU делят один холст: °C на левой оси, % на
 * правой. Два отдельных графика делали страницу выше, не добавляя информации. */
function drawTempChart() {
  var canvas = $('chartTemp');
  if (!canvas) return;
  var s = setupCanvas(canvas);
  var ctx = s.ctx, w = s.w, h = s.h;
  var pad = { l: 36, r: 40, t: 10, b: 18 };
  ctx.clearRect(0, 0, w, h);
  drawGrid(ctx, w, h, pad, 4, 6);

  var vals = [];
  for (var i = 0; i < S.history.length; i++) {
    var v = S.history[i].temp;
    if (v !== null && v !== undefined) vals.push(v);
  }
  var lo = vals.length ? Math.min.apply(null, vals) : 20;
  var hi = vals.length ? Math.max.apply(null, vals) : 60;
  lo = Math.floor(Math.min(lo, 30) / 5) * 5 - 5;
  hi = Math.ceil(Math.max(hi, 50) / 5) * 5 + 5;
  if (hi - lo < 20) hi = lo + 20;

  var n = S.history.length;
  var offset = HISTORY_MAX - n;
  var plotH = h - pad.t - pad.b;
  var mapX = function (i) { return pad.l + (w - pad.l - pad.r) * (i / Math.max(1, HISTORY_MAX - 1)); };
  var mapTemp = function (t) { return pad.t + plotH * (1 - (clamp(t, lo, hi) - lo) / (hi - lo)); };
  var mapPct = function (p) { return pad.t + plotH * (1 - clamp(p, 0, 100) / 100); };

  function series(key) {
    var out = [];
    for (var j = 0; j < n; j++) {
      var val = S.history[j][key];
      out.push({ i: offset + j, v: val === null || val === undefined ? null : val });
    }
    return out;
  }

  /* Сначала нагрузка CPU, чтобы линия температуры оставалась сверху. */
  drawSeries(ctx, series('cpu'), mapX, mapPct, 'rgba(10,103,194,.95)', 'rgba(10,103,194,.13)', w, h, pad);
  drawSeries(ctx, series('temp'), mapX, mapTemp, 'rgba(217,134,0,1)', 'rgba(217,134,0,.12)', w, h, pad);

  ctx.font = '10px ' + cssVar('--mono', 'monospace');
  ctx.textBaseline = 'middle';

  /* Слева: температура, °C — того же цвета, что и её линия. */
  ctx.fillStyle = 'rgba(217,134,0,.95)';
  ctx.textAlign = 'right';
  for (var r = 0; r <= 4; r++) {
    ctx.fillText(Math.round(hi - (hi - lo) * r / 4) + '°', pad.l - 6, pad.t + plotH * r / 4);
  }

  /* Справа: то же вертикальное пространство, но в процентах. */
  ctx.fillStyle = 'rgba(10,103,194,.85)';
  ctx.textAlign = 'left';
  for (var q = 0; q <= 4; q++) {
    ctx.fillText((100 - q * 25) + '%', w - pad.r + 6, pad.t + plotH * q / 4);
  }

  ctx.fillStyle = cssVar('--text-3', '#8a97a8');
  ctx.textAlign = 'center';
  ctx.textBaseline = 'top';
  ctx.fillText('-' + Math.round(HISTORY_MAX / 60) + ' мин', pad.l + 18, h - pad.b + 4);
  ctx.fillText('сейчас', w - pad.r - 22, h - pad.b + 4);
}

window.addEventListener('resize', function () {
  if (S.view === 'system') drawCharts();
});

/* Журнал событий выводится общим renderEventLists() (12-bluetooth.js) —
 * одинаково на страницах «Система» и «Пульты». */

/* ============================================================================
 * Эмулятор платы для АВТОНОМНОЙ демо-страницы (docs/index.html).
 * ----------------------------------------------------------------------------
 * Этот файл НЕ входит в прошивку (build-web.ps1 его не знает). Он подменяет
 * window.fetch и отвечает на /api/* локальной симуляцией: системные карточки,
 * настройки, Bluetooth, SIM-модуль, пины и — главное — страница «Логика»
 * с настоящим мини-движком, который выполняет добавленные блоки в браузере.
 *
 * Персональных данных нет: SSID, пароль, телефоны и APN — заглушки.
 * ========================================================================== */
(function () {
  'use strict';

  var T0 = Date.now();
  function uptimeSec() { return Math.floor((Date.now() - T0) / 1000); }
  function pad2(n) { return (n < 10 ? '0' : '') + n; }

  /* ---------- настройки-заглушки ---------- */
  var SETTINGS = {
    wifi: {
      ssid: 'DEMO-WIFI', pass: 'demo-password',
      dhcp: true, ip: '', mask: '', gw: '', dns: '',
      ap: { enabled: true, ssid: 'TCALL-DEMO', pass: 'demo12345', ip: '192.168.4.1' }
    },
    ntp: { enabled: true, server: 'pool.ntp.org', tz: 180, syncMin: 60 },
    httpTime: '',
    speedUrl: 'http://example.com/',
    gprsCheckMin: 5,
  loopR: 30,
    defaults: {
      wifi: { ssid: 'DEMO-WIFI', dhcp: true, ip: '' },
      ntp: { server: 'pool.ntp.org', tz: 180, syncMin: 60 }
    }
  };
  var INPUTS = { dial: '+7 900 000-00-00', ussd: '*100#', smsTo: '+7 900 000-00-00' };
  var APN = { apn: 'internet', user: '', pass: '', factory: { apn: 'internet' } };
  /* Уведомления (заглушки для демо: каналы не настроены). */
  var NOTIFY_STATUS = {
    tg: { state: 0, text: 'не настроено' },
    em: { state: 0, text: 'не настроено' },
    mq: { state: 0, text: 'не настроено' },
    proxy: { state: 0, text: 'Выключен', ok: 0, fail: 0, ms: 0 }
  };
  var NOTIFY = {
    tg: { enable: 0, link: 0, period: 0, events: 0, token: '', chat: '' },
    proxy: { mode: 0, type: 0, tls: 0, host: '', port: 1080, user: '', pass: '' },
    em: { enable: 0, link: 0, period: 0, events: 0, host: '', port: 465,
          user: '', pass: '', from: '', to: '' },
    mq: { enable: 0, link: 0, events: 0, period_s: 60, host: '', port: 1883,
          user: '', pass: '', client: 'tcalldash', base: 'tcalldash' },
    temp: { high: 75, low: 70 },
    status: NOTIFY_STATUS
  };

  /* ---------- события ---------- */
  var events = [];
  var eventId = 1;
  function pushEvent(kind, message, device) {
    var e = { id: eventId++, kind: kind, device: device || '', message: message || '',
              uptime: uptimeSec() };
    events.push(e);
    if (events.length > 200) events.shift();
    return e;
  }
  pushEvent('connect', 'демо-режим: плата эмулируется в браузере');
  pushEvent('connect', 'Wi-Fi DEMO-WIFI · 192.168.1.100');

  /* ---------- логический движок ---------- */
  var LG = {
    INPUT:0, OUTPUT:1, CONST:2, AND:3, OR:4, NOT:5, XOR:6, NAND:7, NOR:8,
    DELAY:9, SR:10, COUNTER:11, GENERATOR:12, SEQUENCER:13, REMOTE:14,
    SMS_IN:15, SMS_OUT:16, CALL_IN:17, CALL_OUT:18, ADC_IN:19, COMP:20,
    ANALOG_OUT:21, DAC8:22, ANALOG_CONST:23, ANALOG_RAW:24, ANALOG_MATH:25,
    CONST_DEC:26, PID:27, CALENDAR:28, DELAY_TIMER:29, EVENT:30, GRAPH:31,
    SCOPE:32, PID_A:33, LPF:34, ANALYZER:35, TG_OUT:36, EML_OUT:37, SWITCH:38, SWITCH_D:39,
    REMOTE_TG:40, REMOTE_EM:41, INDICATOR:42
  };
  var LG_IN = [1,1,0,2,2,1,2,2,2,1,2,2,2,1,0,0,3,0,1,0,1,1,8,0,1,2,0,1,0,1,0,1,2,1,1,4,3,3,2,3,0,0,1];
  var LG_OUT = [1,1,1,1,1,1,1,1,1,1,1,1,1,4,1,1,1,1,1,1,1,1,1,1,1,1,1,3,3,1,1,2,0,3,1,0,3,3,1,1,2,2,0];

  var ENG = {
    blocks: [],
    wires: [],
    running: false,
    demo: false
  };

  /* Демо-программа: генератор -> осциллограф/анализатор/счётчик,
   * АЦП (симуляция) -> фильтр -> 2-й вход осциллографа. */
  function makeDemo() {
    function blk(type, x, y, a, b, c, d, e, s1, s2) {
      var txt = type === LG.SMS_OUT || type === LG.TG_OUT || type === LG.EML_OUT;
      var sms = type === LG.SMS_OUT;
      return { type: type, x: x, y: y, a: a || 0, b: b || 0, c: c || 0, d: d || 0,
               e: e || 0, name: '', s1: s1 || '', s2: s2 || '',
               s3: txt ? (sms ? 'Yes' : 'ДА') : '', s4: txt ? (sms ? 'No' : 'НЕТ') : '' };
    }
    var blocks = [
      blk(LG.GENERATOR, 30, 30, 2000, 1000, 0, 0),   /* 0: 1 с вкл / 1 с выкл — на месте */
      blk(LG.SCOPE, 625, 286, 0, 0, 5, 0, 0, '', '3300,3300,0,0'), /* 1: под анализатором, 5 с/дел, оба канала 0..3300 мВ */
      blk(LG.ANALYZER, 620, 30, 0, 0, 5),            /* 2: анализатор, 5 с/дел — на месте */
      blk(LG.ADC_IN, 24, 214, 34, 0, 0, 0, 1000),    /* 3: «датчик» (симуляция) */
      blk(LG.LPF, 301, 351, 6000),                   /* 4: фильтр 6 с */
      blk(LG.COUNTER, 325, 137, 5),                  /* 5: счётчик до 5 — справа от генератора */
      blk(LG.PID_A, 272, 480, 2000, 5, 6, 10, 0)     /* 6: ПИ аналоговый */
    ];
    var wires = [
      { from: 3, fromPort: 0, to: 1, toPort: 0 },   /* АЦП -> осц. канал 1 */
      { from: 3, fromPort: 0, to: 4, toPort: 0 },   /* АЦП -> фильтр */
      { from: 4, fromPort: 0, to: 1, toPort: 1 },   /* фильтр -> осц. канал 2 */
      { from: 0, fromPort: 0, to: 2, toPort: 0 },   /* генератор -> анализатор канал 1 */
      { from: 0, fromPort: 0, to: 5, toPort: 0 },   /* генератор -> счётчик */
      { from: 5, fromPort: 0, to: 2, toPort: 1 },   /* счётчик -> анализатор канал 2 */
      { from: 3, fromPort: 0, to: 6, toPort: 0 }    /* АЦП -> вход ПИ */
    ];
    return { blocks: blocks, wires: wires };
  }

  function ensureBlocks() {
    if (!ENG.demo) {
      ENG.demo = true;
      var d = makeDemo();
      ENG.blocks = d.blocks;
      ENG.wires = d.wires;
    }
    for (var i = 0; i < ENG.blocks.length; i++) {
      var b = ENG.blocks[i];
      if (!b.out) b.out = [0, 0, 0, 0];
      if (!b.mv) b.mv = [0, 0, 0, 0];
      if (!b.pk) b.pk = [0, 0, 0, 0];
    }
  }

  function dIn(i, p) {
    for (var k = 0; k < ENG.wires.length; k++) {
      var w = ENG.wires[k];
      if (w.to === i && w.toPort === p) {
        var s = ENG.blocks[w.from];
        return s && s.out ? (s.out[w.fromPort] ? 1 : 0) : 0;
      }
    }
    return 0;
  }
  function hasWire(i, p) {
    for (var k = 0; k < ENG.wires.length; k++) {
      if (ENG.wires[k].to === i && ENG.wires[k].toPort === p) return true;
    }
    return false;
  }
  function aIn(i, p) {
    for (var k = 0; k < ENG.wires.length; k++) {
      var w = ENG.wires[k];
      if (w.to === i && w.toPort === p) {
        var s = ENG.blocks[w.from];
        return s && s.mv ? (s.mv[w.fromPort] || 0) : 0;
      }
    }
    return 0;
  }
  function edge(prev, now) { return (!prev && now) ? 1 : 0; }

  var SIM_T = 0;   /* фаза симулированного АЦП, мс */

  function engTick() {
    if (!ENG.running) return;
    ensureBlocks();
    SIM_T += 50;
    var now = Date.now();
    for (var i = 0; i < ENG.blocks.length; i++) {
      var b = ENG.blocks[i];
      var st = b._st || (b._st = {});
      var t = b.type;
      if (!b.out) b.out = [0, 0, 0, 0];
      if (!b.mv) b.mv = [0, 0, 0, 0];
      switch (t) {
        case LG.CONST: b.out[0] = b.a ? 1 : 0; break;
        case LG.CONST_DEC: b.mv[0] = Math.max(0, b.a | 0); break;
        case LG.AND: b.out[0] = (dIn(i, 0) && dIn(i, 1)) ? 1 : 0; break;
        case LG.OR: b.out[0] = (dIn(i, 0) || dIn(i, 1)) ? 1 : 0; break;
        case LG.NOT: b.out[0] = dIn(i, 0) ? 0 : 1; break;
        case LG.XOR: b.out[0] = (dIn(i, 0) !== dIn(i, 1)) ? 1 : 0; break;
        case LG.NAND: b.out[0] = (dIn(i, 0) && dIn(i, 1)) ? 0 : 1; break;
        case LG.NOR: b.out[0] = (dIn(i, 0) || dIn(i, 1)) ? 0 : 1; break;
        case LG.INPUT: case LG.OUTPUT: case LG.SMS_OUT: case LG.CALL_OUT:
          b.out[0] = dIn(i, 0); break;
        case LG.DELAY: {
          /* задержка по фронту на `a` тиков (50 мс/тик) */
          var q = st.q || (st.q = 0);
          var want = Math.max(1, Math.round((b.a || 100) / 50));
          var hist = st.hist || (st.hist = []);
          hist.push(dIn(i, 0) ? 1 : 0);
          if (hist.length > want) hist.shift();
          b.out[0] = hist.length >= want ? hist[0] : 0;
          st.q = q;
          break;
        }
        case LG.GENERATOR: {
          var period = Math.max(50, b.a || 1000);
          var pulse = b.b > 0 ? b.b : period / 2;
          if (pulse > period) pulse = period;
          var run = hasWire(i, 0) ? dIn(i, 0) : 1;   /* без входа — работает */
          if (!run) { st.phase = 0; b.out[0] = 0; break; }
          st.phase = (st.phase || 0) + 50;
          if (st.phase >= period) st.phase -= period;
          b.out[0] = (st.phase < pulse) ? 1 : 0;
          break;
        }
        case LG.SR:
          if (dIn(i, 1)) st.q = 0; else if (dIn(i, 0)) st.q = 1;
          b.out[0] = st.q ? 1 : 0; break;
        case LG.COUNTER:
          if (dIn(i, 1)) st.n = 0;
          else if (edge(st.prev, dIn(i, 0))) st.n = (st.n || 0) + 1;
          st.prev = dIn(i, 0);
          b.out[0] = ((b.a > 0) && (st.n || 0) >= b.a) ? 1 : 0;
          break;
        case LG.ADC_IN: {
          /* симуляция «датчика»: медленная синусоида 0..3300 мВ + шум */
          var v = Math.round(1650 + 900 * Math.sin(SIM_T / 2600) + (Math.random() * 8 - 4));
          if (v < 0) v = 0; if (v > 3300) v = 3300;
          b.mv[0] = v; b.out[0] = 0;
          break;
        }
        case LG.COMP: {
          var lo = b.a | 0, hi = b.b | 0;
          if (hi === 0) hi = lo;            /* введён только «Нижний» */
          if (lo === 0) lo = hi;            /* введён только «Верхний» */
          var mv = aIn(i, 0);
          if (lo > hi) { if (mv > lo) st.c = 1; else if (mv < hi) st.c = 0; }        /* обратные — охлаждение */
          else { if (mv > hi) st.c = 0; else if (mv < lo) st.c = 1; }                /* прямое направление (нагрев) */
          b.out[0] = st.c ? 1 : 0; b.mv[0] = mv;
          break;
        }
        case LG.ANALOG_CONST: b.mv[0] = Math.max(0, b.a | 0); break;
        case LG.ANALOG_MATH: {
          var x = aIn(i, 0), y = aIn(i, 1), op = b.a | 0;
          var r = op === 0 ? x + y : (op === 1 ? x - y : (op === 2 ? (x * y) / 1000 : (y ? x / y * 1000 : 0)));
          b.mv[0] = Math.max(0, Math.round(r)); break;
        }
        case LG.SWITCH: {
          var sx = aIn(i, 0), sy = aIn(i, 1);
          b.mv[0] = (b.a | 0) === 1 ? Math.min(sx, sy) : Math.max(sx, sy);
          break;
        }
        case LG.SWITCH_D: {
          b.mv[0] = dIn(i, 2) ? aIn(i, 1) : aIn(i, 0);
          break;
        }
        case LG.PID: {
          var sp = b.a | 0, hyst = b.b | 0, half = Math.floor(hyst / 2), x2 = aIn(i, 0);
          var cool = (b.e | 0) === 1;
          var err = cool ? x2 - sp : sp - x2;
          if (err > 0) st.rem = 1; else if (err < 0) st.rem = 0;
          b.out[0] = st.rem ? 1 : 0;
          var bal = (err >= -half && err <= half);
          if (bal) st.errCnt = 0; else st.errCnt = (st.errCnt || 0) + 1;
          b.out[1] = (st.errCnt > 120) ? 1 : 0;
          b.out[2] = bal ? 1 : 0;
          b.mv[0] = x2;
          break;
        }
        case LG.PID_A: {
          var spA = b.a | 0, dead = b.b | 0, settle = b.c > 0 ? b.c : 6;
          var kp = b.d > 0 ? b.d : 10, full = 3300, half2 = dead / 2;
          var xa = aIn(i, 0), coolA = (b.e | 0) === 1;
          var er = coolA ? xa - spA : spA - xa;
          var e = er;
          if (e > half2) e -= half2; else if (e < -half2) e += half2; else e = 0;
          var P = e * kp;
          st.I = (st.I || 0) + e;
          var I = st.I * kp / (settle * 40);
          var out = P + I;
          if (out < 0) out = 0; if (out > full) out = full;
          b.mv[0] = Math.round(out);
          var balA = (err2(xa, spA, half2));
          b.out[2] = balA ? 1 : 0;
          break;
        }
        case LG.LPF: {
          var tau = Math.max(1, (b.a | 0) / 5);
          var y = st.y === undefined ? aIn(i, 0) : st.y;
          y = y + (aIn(i, 0) - y) * 50 / (tau + 50);
          st.y = y;
          b.mv[0] = Math.round(y);
          break;
        }
        case LG.GRAPH: {
          var pts = (b.s2 || '').split(';').filter(function (s) { return s; }).map(function (s) {
            var p = s.split(','); return { x: Number(p[0]) || 0, y: Number(p[1]) || 0 };
          });
          var xx = aIn(i, 0), yy = 0, ok = false;
          for (var k = 0; k < pts.length; k++) {
            if (pts[k].x <= xx) { yy = pts[k].y; ok = true; }
          }
          if (!ok && pts.length) yy = pts[0].y;
          b.mv[0] = Math.max(0, Math.round(yy));
          b.out[1] = (pts.length < 2) ? 1 : 0;
          break;
        }
        default: break;
      }
      /* пиковая защёлка, чтобы короткий импульс был виден (как в прошивке) */
      for (var p = 0; p < 4; p++) {
        if (b.out[p]) b.pk[p] = 1;
      }
    }
  }
  function err2(v, sp, half) { return Math.abs(sp - v) <= half; }

  setInterval(engTick, 50);

  /* ---------- вспомогательные ответы ---------- */
  function resp(obj, ok) {
    return Promise.resolve({
      ok: ok !== false, status: ok === false ? 400 : 200,
      json: function () { return Promise.resolve(obj); },
      text: function () { return Promise.resolve(JSON.stringify(obj)); },
      arrayBuffer: function () { return Promise.resolve(new ArrayBuffer(0)); }
    });
  }
  function fail(msg) { return resp({ ok: false, error: msg || 'демо: действие недоступно' }, false); }

  /* ---------- данные страниц ---------- */
  function buildStatus() {
    var up = uptimeSec();
    var t = new Date();
    var hms = t.getHours() * 3600 + t.getMinutes() * 60 + t.getSeconds();
    var temp = 42 + 1.5 * Math.sin(up / 90);
    var cpu = 12 + 6 * Math.sin(up / 13) + 3 * Math.sin(up / 3.7);
    return {
      uptime: up,
      boots: 1,
      reset: 1,
      cpu: {
        load: cpu, cores: 2, mhz: 240, core: [cpu * 0.9, cpu * 1.1],
        tasks: 14
      },
      tasks: { total: 14, running: 6 },
      mem: {
        total: 327680, free: 204800, minFree: 198000,
        inner: { total: 327680, free: 204800, largest: 110592 },
        psram: { total: 2518912, free: 2275932, chip: 8388608 },
        frag: 5.2
      },
      temp: { valid: true, cpu: temp },
      flash: { version: '2.16.1-demo', idf: 'v5.5.1', size: 8388608 },
      power: { valid: true, mv: 4050, pct: 80 },
      ip5306: { present: 1, ctl0: 0x37, boost: 1, keep: 1, chg: 1, full: 0 },
      wifi: { connected: true, ssid: 'DEMO-WIFI', rssi: -55, state: 2, ip: '192.168.1.100' },
      bt: { state: 3, links: 0, subs: 0 },
      time: {
        valid: true, tz: 180, hms: hms,
        year: t.getFullYear(), month: t.getMonth() + 1, day: t.getDate(),
        lastSync: Math.max(0, up - 20), nextSync: up + 3580,
        source: 1, stale: false, server: 'pool.ntp.org'
      },
      events: events.slice(-30),
      light: { seq: 0, action: -1, at: 0, hold: 0 }
    };
  }

  function buildWifi() {
    return {
      connected: true, ssid: 'DEMO-WIFI', ip: '192.168.1.100',
      gw: '192.168.1.1', bssid: 'AA:BB:CC:DD:EE:FF', channel: 6,
      mac: '24:0A:C4:00:00:01', staticIp: !SETTINGS.wifi.dhcp,
      connects: 1, disconnects: 0, rssi: -55, state: 2,
      apEnabled: SETTINGS.wifi.ap.enabled ? 1 : 0,
      apSsid: SETTINGS.wifi.ap.ssid, apIp: '192.168.4.1'
    };
  }

  function buildTime() {
    return { valid: true, source: 1, server: 'pool.ntp.org', httpTime: '' };
  }

  function buildDevices() {
    return {
      name: 'TCALL-DEMO', addr: '24:0A:C4:00:00:01', bonded: 0,
      enabled: true, scanning: false, scanAge: null, heard: 0,
      devices: [
        { addr: 'AA:BB:CC:00:00:01', name: 'Пульт-демо 1', saved: true,
          connected: false, lastSeen: uptimeSec() - 30, rssi: -62,
          commands: 12, battery: null }
      ]
    };
  }

  function buildModem() {
    return {
      state: 3, stateText: 'готов', powered: true, busy: false,
      sim: { ready: true, pin: '—', imei: '000000000000000', imsi: '000000000000000',
             iccid: '00000000000000000000' },
      net: { csq: 20, dbm: -73, ber: 0, bars: 4, operator: 'DEMO OPERATOR',
             regText: 'зарегистрирован', roaming: false, tech: '2G',
             lac: '0000', cid: '0000', attached: true },
      hw: {}, pins: { tx: 27, rx: 26, power: 23, pwrkey: 4, rst: 5, bat: 35, baud: 115200 },
      bat: { valid: true, mv: 4050, pct: 80 },
      counters: { cmds: 0, errors: 0, timeouts: 0, restarts: 0 },
      sms: { state: 2, stateText: 'загружены', unread: 1, used: 1, total: 20, keep: 13, items: [
        { index: 1, from: '+7 900 123-45-67', ts: '14:20', text: 'Демо-сообщение от телефона', status: 'REC UNREAD' }
      ] },
      calls: [
        { number: '+7 900 123-45-67', dir: 1, dur: 42, ts: '2026-12-13 14:18' },
        { number: '+7 900 765-43-21', dir: 0, dur: 8, ts: '2026-12-13 13:02' }
      ],
      log: [], gprs: { connected: false, ip: '—', attached: false },
      ussd: { text: '—' }
    };
  }

  function buildGpio() {
    var pins = [];
    [2, 4, 5, 13, 14, 15, 16, 17, 18, 19, 21, 22, 23, 25, 26, 27, 32, 33].forEach(function (p) {
      pins.push({ pin: p, name: 'GPIO' + p, level: 0, out: (p === 2 || p === 4 || p === 5 || p === 13 || p === 23), in: false });
    });
    return { pins: pins, ip5306: { present: 1, ctl0: 0x37, boost: 1, keep: 1, chg: 1, full: 0 },
             battery: { valid: true, mv: 4050, pct: 80 } };
  }

  /* Трасса для демо: 20 мс/отсчёт, как в прошивке (LG_TRACE_MS).
   * Осциллограф — две синусоиды, анализатор — 4 меандра разной частоты. */
  function buildTrace(idx, n) {
    var type = ENG.blocks[idx] ? ENG.blocks[idx].type : LG.SCOPE;
    var buf, dv, k, tt, t0 = Date.now() / 1000;
    if (type === LG.ANALYZER) {
      buf = new ArrayBuffer(2 + n);
      dv = new DataView(buf);
      dv.setUint16(0, n, true);
      for (k = 0; k < n; k++) {
        tt = t0 - (n - k) * 0.04;
        var v = 0;
        if (Math.sin(tt * Math.PI) > 0) v |= 1;              /* 1: период 2 с */
        if (Math.sin(tt * 0.5) > 0) v |= 2;                  /* 2: период 4 с */
        if ((Math.floor(tt * 2) % 5) === 0) v |= 4;          /* 3: редкие импульсы */
        if (Math.sin(tt * 3) > 0) v |= 8;                    /* 4: быстрый */
        dv.setUint8(2 + k, v);
      }
    } else {
      buf = new ArrayBuffer(2 + n * 4);
      dv = new DataView(buf);
      dv.setUint16(0, n, true);
      for (k = 0; k < n; k++) {
        tt = t0 - (n - k) * 0.04;
        var s1 = Math.round(1650 + 900 * Math.sin(tt / 2.6));
        var s2 = Math.round(1650 + 450 * Math.sin(tt / 2.6));
        dv.setInt16(2 + k * 2, s1, true);
        dv.setInt16(2 + n * 2 + k * 2, s2, true);
      }
    }
    return buf;
  }

  /* ---------- перехват fetch ---------- */
  var origFetch = window.fetch;
  window.fetch = function (url, opts) {
    var u = String(url);
    if (u.indexOf('/api/') !== 0) return origFetch ? origFetch(url, opts) : Promise.reject(new Error('offline'));
    var method = (opts && opts.method) || 'GET';
    var body = null;
    if (opts && opts.body) {
      try { body = JSON.parse(opts.body); } catch (e) { body = null; }
    }
    var path = u.split('?')[0];

    /* ЛОГИКА */
    if (path === '/api/logic/trace') {
      var mB = /(?:^|&)b=(\d+)/.exec(u.split('?')[1] || '');
      var mN = /(?:^|&)n=(\d+)/.exec(u.split('?')[1] || '');
      var ti = mB ? Number(mB[1]) : -1;
      var tn = mN ? Number(mN[1]) : 0;
      if (ti < 0 || tn <= 0) return fail('нужен b и n');
      ensureBlocks();
      if (ti >= ENG.blocks.length) return fail('нет такого блока');
      if (tn > 6000) tn = 6000;
      var tr = buildTrace(ti, tn);
      return Promise.resolve({
        ok: true, status: 200,
        json: function () { return Promise.resolve({ ok: true }); },
        text: function () { return Promise.resolve(''); },
        arrayBuffer: function () { return Promise.resolve(tr); }
      });
    }
    if (path === '/api/logic') {
      if (method === 'POST') {
        if (body && body.blocks) {
          ENG.blocks = body.blocks.map(function (b) {
            return { type: b.type, x: b.x, y: b.y, a: b.a, b: b.b, c: b.c, d: b.d, e: b.e,
                     name: b.name || '', s1: b.s1 || '', s2: b.s2 || '', s3: b.s3 || '', s4: b.s4 || '',
                     out: [0, 0, 0, 0], mv: [0, 0, 0, 0], pk: [0, 0, 0, 0] };
          });
          ENG.wires = (body.wires || []).map(function (w) {
            return { from: w.from, fromPort: w.fromPort, to: w.to, toPort: w.toPort };
          });
          ENG.running = !!body.running;
        }
        return resp({ ok: true });
      }
      ensureBlocks();
      var snap = ENG.blocks.map(function (b) {
        return { type: b.type, x: b.x, y: b.y, a: b.a, b: b.b, c: b.c, d: b.d, e: b.e,
                 name: b.name || '', s1: b.s1 || '', s2: b.s2 || '', s3: b.s3 || '', s4: b.s4 || '',
                 out: (b.out || [0, 0, 0, 0]).slice(),
                 mv: (b.mv || [0, 0, 0, 0]).slice(),
                 pk: (b.pk || [0, 0, 0, 0]).slice() };
      });
      /* Как в прошивке (logic_snapshot): отдали пики — сбросили их к текущим. */
      ENG.blocks.forEach(function (b) { b.pk = (b.out || [0, 0, 0, 0]).slice(); });
      return resp({
        blocks: snap,
        wires: ENG.wires,
        running: ENG.running,
        eval_us: 180
      });
    }
    if (path === '/api/logic/live') {
      /* Живая правка: как в прошивке — тип/пин/подтяжку менять нельзя. */
      ensureBlocks();
      var lv = (body && body.blocks) || [];
      for (var lvi = 0; lvi < lv.length; lvi++) {
        var lvB = lv[lvi], lvi2 = Number(lvB.id);
        if (lvi2 < 0 || lvi2 >= ENG.blocks.length) return fail('неверный блок');
        var lvC = ENG.blocks[lvi2];
        if (lvB.type !== lvC.type) return fail('на ходу нельзя менять тип блока');
        if (((lvC.type === LG.INPUT || lvC.type === LG.OUTPUT || lvC.type === LG.ADC_IN ||
              lvC.type === LG.ANALOG_OUT || lvC.type === LG.DAC8 || lvC.type === LG.ANALOG_RAW) &&
             Number(lvB.a) !== Number(lvC.a)) ||
            (lvC.type === LG.INPUT && Number(lvB.b) !== Number(lvC.b))) {
          return fail('на ходу нельзя менять пин или подтяжку');
        }
      }
      for (var lvj = 0; lvj < lv.length; lvj++) {
        var lvU = lv[lvj], lvD = ENG.blocks[Number(lvU.id)];
        lvD.x = lvU.x; lvD.y = lvU.y; lvD.a = lvU.a; lvD.b = lvU.b; lvD.c = lvU.c;
        lvD.d = lvU.d; lvD.e = lvU.e; lvD.name = lvU.name || '';
        lvD.s1 = lvU.s1 || ''; lvD.s2 = lvU.s2 || ''; lvD.s3 = lvU.s3 || ''; lvD.s4 = lvU.s4 || '';
      }
      return resp({ ok: true });
    }
    if (path === '/api/logic/run') { ENG.running = true; pushEvent('логика', 'программа запущена'); return resp({ ok: true }); }
    if (path === '/api/logic/stop') { ENG.running = false; return resp({ ok: true }); }
    if (path === '/api/logic/reset') {
      /* Сброс рабочих состояний (как в прошивке): выходы, мВ и пики в ноль. */
      ensureBlocks();
      ENG.blocks.forEach(function (b) {
        b.out = [0, 0, 0, 0]; b.mv = [0, 0, 0, 0]; b.pk = [0, 0, 0, 0];
      });
      return resp({ ok: true });
    }
    if (path === '/api/logic/clear') {
      ENG.blocks = []; ENG.wires = []; ENG.running = false; ENG.demo = true;
      return resp({ ok: true });
    }

    /* СИСТЕМА */
    if (path === '/api/status') {
      var stt = buildStatus();
      stt.notify = NOTIFY_STATUS;
      return resp(stt);
    }
    if (path === '/api/wifi') return resp(buildWifi());
    if (path === '/api/time') return resp(buildTime());
    if (path === '/api/events') return resp({ items: events.slice(-1000) });
    if (path === '/api/events/clear') { events = []; return resp({ ok: true }); }
    if (path === '/api/logs') return resp({ text: '[demo] журнал эмулятора пуст\n' });
    if (path === '/api/settings') return resp(SETTINGS);
    if (path === '/api/settings/inputs') return resp(INPUTS);
    if (path === '/api/settings/apn') return resp(APN);
    if (path === '/api/settings/wifi') {
      SETTINGS.wifi.ssid = (body && body.ssid) || SETTINGS.wifi.ssid;
      SETTINGS.wifi.dhcp = !!(body && (body.dhcp === '1' || body.dhcp === 1));
      if (body) {
        if (body.apEnabled !== undefined) SETTINGS.wifi.ap.enabled = body.apEnabled === '1' || body.apEnabled === 1;
        if (body.apSsid) SETTINGS.wifi.ap.ssid = body.apSsid;
        if (body.apPass) SETTINGS.wifi.ap.pass = body.apPass;
        if (body.apIp) SETTINGS.wifi.ap.ip = body.apIp;
      }
      pushEvent('настройки', 'Wi-Fi сохранён (демо)');
      return resp({ ok: true });
    }
    if (path === '/api/settings/ntp') {
      if (body) {
        SETTINGS.ntp.enabled = body.enabled === '1' || body.enabled === 1;
        SETTINGS.ntp.server = body.server || SETTINGS.ntp.server;
        SETTINGS.ntp.tz = Number(body.tz) || 0;
        SETTINGS.ntp.syncMin = Number(body.syncMin) || 60;
      }
      pushEvent('настройки', 'NTP сохранён (демо)');
      return resp({ ok: true });
    }
    if (path === '/api/settings/httptime') { if (body) SETTINGS.httpTime = body.url || ''; return resp({ ok: true }); }
    if (path === '/api/settings/speedurl') {
      if (method === 'POST') {
        var spQs = u.split('?')[1] || '';
        var spM = /(?:^|&)url=([^&]*)/.exec(spQs);
        if (spM) {
          try { SETTINGS.speedUrl = decodeURIComponent(spM[1].replace(/\+/g, ' ')) || 'http://example.com/'; } catch (e) {}
        }
        pushEvent('настройки', 'Ссылка замера сохранена (демо)');
        return resp({ ok: true });
      }
      return resp({ url: SETTINGS.speedUrl || 'http://example.com/', factory: 'http://example.com/' });
    }
    if (path === '/api/settings/gprs') {
      if (method === 'POST') {
        var gQs = u.split('?')[1] || '';
        var gM = /(?:^|&)checkMin=([^&]*)/.exec(gQs);
        if (gM) SETTINGS.gprsCheckMin = Number(decodeURIComponent(gM[1])) || 5;
        pushEvent('настройки', 'Период проверки GPRS сохранён (демо)');
        return resp({ ok: true });
      }
      return resp({ checkMin: SETTINGS.gprsCheckMin || 5, min: 1, max: 1440 });
    }
    if (path === '/api/settings/ui') {
    if (method === 'POST') {
      var rM = /(?:^|&)loopR=([^&]*)/.exec(u.split('?')[1] || '');
      var rv = rM ? Number(decodeURIComponent(rM[1])) : SETTINGS.loopR;
      if (rv >= 5 && rv <= 200) SETTINGS.loopR = Math.round(rv);
      return resp({ ok: true });
    }
    return resp({ loopR: SETTINGS.loopR || 30, min: 5, max: 200, def: 30 });
  }
  if (path === '/api/settings/reset') { SETTINGS = (function () { return JSON.parse(JSON.stringify(SETTINGS)); })(); SETTINGS.loopR = 30; pushEvent('настройки', 'заводской сброс (демо)'); return resp({ ok: true }); }
    if (path === '/api/reboot') { pushEvent('система', 'перезагрузка (демо)'); return resp({ ok: true }); }
    if (path === '/api/power/off') { pushEvent('система', 'выключение (демо)'); return resp({ ok: true }); }
    if (path === '/api/time/sync') { pushEvent('время', 'запрошена синхронизация NTP (демо)'); return resp({ ok: true }); }
    if (path === '/api/time/http') return fail('в демо HTTP-время недоступно');

    /* BLUETOOTH */
    if (path === '/api/bt/devices') return resp(buildDevices());
    if (path === '/api/bt/candidates') return resp({ devices: [] });
    if (path === '/api/bt/last') return resp({ at: 0, action: -1, addr: '' });
    if (path === '/api/bt/seen') return resp({ devices: [] });
    if (path === '/api/bt/scan') return resp({ ok: true });
    if (path === '/api/bt/pair') return resp({ ok: true });
    if (path === '/api/bt/connect') return resp({ ok: true });
    if (path === '/api/bt/delete') return resp({ ok: true });
    if (path === '/api/bt/save') return resp({ ok: true });
    if (path === '/api/bt/enable') return resp({ ok: true });

    /* МОДЕМ */
    if (path === '/api/modem') return resp(buildModem());
    if (path.indexOf('/api/modem/') === 0) return resp({ ok: true });

    /* ПИНЫ */
    if (path === '/api/gpio') return resp(buildGpio());
    if (path.indexOf('/api/gpio/') === 0) return resp({ ok: true });

    /* УВЕДОМЛЕНИЯ / РЕЗЕРВНОЕ КОПИРОВАНИЕ / OTA (демо) */
    if (path === '/api/notify') {
      if (method === 'POST') {
        pushEvent('уведомления', 'настройки уведомлений сохранены (демо)');
        return resp({ ok: true });
      }
      return resp(NOTIFY);
    }
    if (path === '/api/notify/test') return fail('в демо отправка уведомлений недоступна');
    if (path === '/api/notify/proxytest') return fail('в демо проверка прокси недоступна');
    if (path === '/api/backup') return fail('в демо резервное копирование недоступно');
    if (path === '/api/ota') return fail('в демо обновление прошивки недоступно');

    return resp({ ok: true });
  };

  /* Пометка «демо-режим» в шапке страницы. */
  var bt = document.getElementById('brandTitle');
  if (bt) bt.textContent = 'ESP32 WEB PLC · ДЕМО';
})();
